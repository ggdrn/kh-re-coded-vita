#include "audio_out.h"

#include "audio/snd7.h"
#include "log.h"
#include "nitro/arm7.h"
#include "threadstat.h"

#include <psp2/audioout.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#ifdef KH_AUDIO_DIAGNOSTICS
#include <stdio.h>
#endif

/* 320 frames at 32 kHz (10 ms, about two driver frames); 512 at 48 kHz (10.7 ms) */
#define GRAIN_32K 320
#define GRAIN_48K 512
static int s_grain = GRAIN_48K;

static int s_port = -1;
static int s_mute_movie;
static const int16_t s_silence[GRAIN_48K * 2];

void audio_out_mute_movie(int muted)
{
    __atomic_store_n(&s_mute_movie, muted, __ATOMIC_RELAXED);
}

static void to_arm9(uint32_t word)
{
    kh_arm7_reply(7, word, 0); /* an alarm: the ARM9's PxiFifoCallback hands it to its handler */
}

#ifdef KH_AUDIO_DIAGNOSTICS
/* Drain on the game thread so a full file buffer cannot stall audio submission. */
#define AUDIO_TRACE_CAPACITY 2048
static struct {
    uint64_t time_us;
    char text[176];
} s_trace[AUDIO_TRACE_CAPACITY];
static unsigned s_trace_head, s_trace_tail, s_trace_lost;
static SceUID s_trace_thread;

static void trace_flush(void)
{
    unsigned tail = s_trace_tail;
    unsigned head = __atomic_load_n(&s_trace_head, __ATOMIC_ACQUIRE);
    while (tail != head) {
        unsigned i = tail++ % AUDIO_TRACE_CAPACITY;
        LOG("audio-diag @%llu us: %s", (unsigned long long)s_trace[i].time_us, s_trace[i].text);
    }
    __atomic_store_n(&s_trace_tail, tail, __ATOMIC_RELEASE);
    unsigned lost = __atomic_exchange_n(&s_trace_lost, 0, __ATOMIC_RELAXED);
    if (lost)
        LOG("audio-diag: %u trace records dropped", lost);
}
#endif

static void log_line(const char *line)
{
#ifdef KH_AUDIO_DIAGNOSTICS
    if (sceKernelGetThreadId() == __atomic_load_n(&s_trace_thread, __ATOMIC_RELAXED)) {
        unsigned head = s_trace_head;
        if (head - __atomic_load_n(&s_trace_tail, __ATOMIC_ACQUIRE) >= AUDIO_TRACE_CAPACITY) {
            __atomic_add_fetch(&s_trace_lost, 1, __ATOMIC_RELAXED);
            return;
        }
        unsigned i = head % AUDIO_TRACE_CAPACITY;
        s_trace[i].time_us = sceKernelGetProcessTimeWide();
        snprintf(s_trace[i].text, sizeof(s_trace[i].text), "%s", line);
        __atomic_store_n(&s_trace_head, head + 1, __ATOMIC_RELEASE);
        return;
    }
#endif
    LOG("%s", line);
}

static uint64_t clock_us(void)
{
    return sceKernelGetProcessTimeWide();
}

/* the thread's own run time inside sceAudioOutOutput (us): with the rest of its run time,
 * what the render costs and what the output does (audio_out_take_stats) */
static volatile uint32_t s_output_run_us, s_output_wall_us;

static int audio_thread(SceSize args, void *argp)
{
    static int16_t buf[2][GRAIN_48K * 2];
    int k = 0;
#ifdef KH_AUDIO_DIAGNOSTICS
    const uint64_t grain_us = (uint64_t)s_grain * 1000000 / snd7_rate;
    uint64_t last_submit = 0, window_start = clock_us();
    unsigned max_gap = 0, max_render = 0, max_output = 0;
    unsigned late = 0, empty = 0, errors = 0, blocks = 0, silent = 0;
    int previous_mute = -1;
    __atomic_store_n(&s_trace_thread, sceKernelGetThreadId(), __ATOMIC_RELAXED);
#endif
    (void)args;
    (void)argp;
    for (;;) {
        uint64_t r, w;
#ifdef KH_AUDIO_DIAGNOSTICS
        uint64_t render_start = clock_us();
#endif
        snd7_render(buf[k], s_grain);
        r = threadstat_self_us();
        w = sceKernelGetProcessTimeWide();
#ifdef KH_AUDIO_DIAGNOSTICS
        int muted = __atomic_load_n(&s_mute_movie, __ATOMIC_RELAXED);
        unsigned gap = last_submit ? (unsigned)(w - last_submit) : 0;
        unsigned render = (unsigned)(w - render_start);
        int delayed = gap > grain_us + grain_us / 2;
        int remaining = delayed ? sceAudioOutGetRestSample(s_port) : -1;
        int result = sceAudioOutOutput(s_port, muted ? s_silence : buf[k]);
        unsigned output = (unsigned)(clock_us() - w);
        int sample = 0;
        while (sample < 2 * s_grain && !buf[k][sample])
            sample++;
        silent += !muted && sample == 2 * s_grain;
        char line[176];
        if ((delayed || result < 0 || muted != previous_mute) && late + errors < 12) {
            snprintf(line, sizeof(line),
                     "output submit=%llu gap=%u render=%u call=%u us queued=%d rc=%#x muted=%d",
                     (unsigned long long)w, gap, render, output, remaining, (unsigned)result, muted);
            log_line(line);
        }
        last_submit = w;
        previous_mute = muted;
        blocks++;
        late += delayed;
        empty += delayed && remaining == 0;
        errors += result < 0;
        if (gap > max_gap) max_gap = gap;
        if (render > max_render) max_render = render;
        if (output > max_output) max_output = output;
        if (w - window_start >= 1000000) {
            snprintf(line, sizeof(line),
                     "output window blocks=%u silent=%u late=%u late-empty=%u errors=%u max-gap=%u max-render=%u max-call=%u us",
                     blocks, silent, late, empty, errors, max_gap, max_render, max_output);
            log_line(line);
            window_start = w;
            blocks = silent = late = empty = errors = max_gap = max_render = max_output = 0;
        }
#else
        sceAudioOutOutput(s_port, __atomic_load_n(&s_mute_movie, __ATOMIC_RELAXED)
                                     ? s_silence : buf[k]);
#endif
        s_output_run_us += (uint32_t)(threadstat_self_us() - r);
        s_output_wall_us += (uint32_t)(sceKernelGetProcessTimeWide() - w);
        k ^= 1;
    }
    return 0;
}

void audio_out_take_stats(uint32_t *output_run_us, uint32_t *output_wall_us)
{
    *output_run_us = s_output_run_us;
    *output_wall_us = s_output_wall_us;
    s_output_run_us = s_output_wall_us = 0;
#ifdef KH_AUDIO_DIAGNOSTICS
    trace_flush();
#endif
}

void audio_out_init(void)
{
    SceUID th;
    snd7_send_to_arm9 = to_arm9;
    snd7_clock_us = clock_us;
    snd7_log = log_line;
    /* the DS's rate on the BGM port (the system resamples it), else 48 kHz on the main one */
    s_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, GRAIN_32K, 32000,
                                 SCE_AUDIO_OUT_MODE_STEREO);
    if (s_port >= 0) {
        snd7_rate = 32000;
        s_grain = GRAIN_32K;
    } else {
        LOG("audio: no 32 kHz BGM port (%08x), 48 kHz on the main one", s_port);
        s_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN_48K, 48000,
                                     SCE_AUDIO_OUT_MODE_STEREO);
        snd7_rate = 48000;
        s_grain = GRAIN_48K;
    }
    if (s_port < 0) {
        LOG("audio: no output port (%08x): silent", s_port);
        return;
    }
    {
        int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
        sceAudioOutSetVolume(s_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    }
    th = sceKernelCreateThread("kh_audio", audio_thread, 0x10000100 - 30, 0x8000, 0,
                               SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) {
        LOG("audio: no thread (%08x): silent", th);
        return;
    }
    threadstat_add("audio", th);
    snd7_set_running(1);
#ifdef KH_AUDIO_DIAGNOSTICS
    LOG("audio-diag: enabled, trace times use the Vita process clock");
#endif
    LOG("audio: %d Hz stereo, %d-frame grain, ARM7 sound driver on core 2", snd7_rate, s_grain);
}
