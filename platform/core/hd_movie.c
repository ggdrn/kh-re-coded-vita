#include "hd_movie.h"

#include "config.h"
#include "log.h"
#include "audio/audio_out.h"
#include "stb_image.h"

#include <ctype.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <vitaGL.h>

#define PATH_SIZE 128
#define MAX_CLIPS 8
#define VIDEO_BUFFERS 5
#define START_TIMEOUT_US 5000000

enum { IDLE, PREPARING, QUEUED, FINISHED };
enum { CLIP_FAILED, CLIP_ENDED, CLIP_CANCELLED, CLIP_SKIPPED };
enum MovieMode { MOVIE_NATIVE, MOVIE_STORY, MOVIE_THEATER };
static int s_request;
static int s_cancel;
static int s_theater_active;
static struct {
    char paths[MAX_CLIPS][PATH_SIZE];
    int count;
    enum MovieMode mode;
    int completed;
} s_course;

static void free_subtitles(MovieSubtitles *subtitles)
{
    if (subtitles->texture)
        glDeleteTextures(1, &subtitles->texture);
    free(subtitles->lines);
    *subtitles = (MovieSubtitles){0};
}

#define SUBTITLE_DIR KH_MOVIE_DIR "/subtitles"

static int load_subtitle_language(const char *movie, const char *language, MovieSubtitles *subtitles)
{
    const char *stem = strrchr(movie, '/') + 1;
    size_t stem_len = strcspn(stem, "_.");
    if (strncmp(stem + stem_len, "_plus", 5) == 0)
        stem_len += 5;
    char path[PATH_SIZE];
    snprintf(path, sizeof(path), SUBTITLE_DIR "/%s/%.*s.txt", language, (int)stem_len, stem);
    FILE *manifest = fopen(path, "r");
    if (!manifest)
        return 0;

    /* The converter names an excerpt <stem>_<start>_<end> and uses p for the decimal point. */
    if (stem[stem_len] == '_') {
        char seconds[16];
        const char *start = stem + stem_len + 1;
        const size_t len = strcspn(start, "_");
        if (len < sizeof(seconds) && start[len] == '_') {
            memcpy(seconds, start, len);
            seconds[len] = '\0';
            char *decimal = strchr(seconds, 'p');
            if (decimal)
                *decimal = '.';
            subtitles->start_ms = (uint64_t)(strtod(seconds, NULL) * 1000.0 + 0.5);
        }
    }

    size_t capacity = 0;
    char buffer[256], atlas[64] = "";
    while (fgets(buffer, sizeof(buffer), manifest)) {
        if (sscanf(buffer, "picture %d %d", &subtitles->picture_w, &subtitles->picture_h) == 2 ||
            sscanf(buffer, "rate %d", &subtitles->rate) == 1 ||
            sscanf(buffer, "atlas %63s", atlas) == 1)
            continue;
        MovieSubtitleLine line = {0};
        const int fields = sscanf(buffer, "line %d %d %d %d %d %d %d %d %d %d",
                                  &line.first, &line.end, &line.x, &line.y, &line.u, &line.v,
                                  &line.w, &line.h, &line.fade_in, &line.fade_out);
        if ((fields != 8 && fields != 10) || line.first < 0 || line.end <= line.first ||
            line.u < 0 || line.v < 0 || line.w <= 0 || line.h <= 0)
            continue;
        if (subtitles->count == capacity) {
            capacity = capacity ? 2 * capacity : 32;
            MovieSubtitleLine *lines = realloc(subtitles->lines, capacity * sizeof(*lines));
            if (!lines) {
                free_subtitles(subtitles);
                break;
            }
            subtitles->lines = lines;
        }
        subtitles->lines[subtitles->count++] = line;
    }
    fclose(manifest);

    if (subtitles->count && subtitles->picture_w > 0 && subtitles->picture_h > 0 &&
        subtitles->rate > 0 && subtitles->rate <= 120 && atlas[0] && !strpbrk(atlas, "/\\:")) {
        snprintf(path, sizeof(path), SUBTITLE_DIR "/%s/%s", language, atlas);
        int w, h;
        if (stbi_info(path, &w, &h, NULL) && w > 0 && h > 0 && w <= 2048 && h <= 2048) {
            unsigned char *rgba = stbi_load(path, &w, &h, NULL, 4);
            if (rgba) {
                subtitles->atlas_w = w;
                subtitles->atlas_h = h;
                glActiveTexture(GL_TEXTURE0);
                glGenTextures(1, &subtitles->texture);
                if (subtitles->texture) {
                    glBindTexture(GL_TEXTURE_2D, subtitles->texture);
                    glGetError();
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                    if (glGetError() != GL_NO_ERROR)
                        free_subtitles(subtitles);
                    else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    }
                }
                stbi_image_free(rgba);
            }
        }
    }
    if (subtitles->texture) {
        LOG("movie: %u %s subtitle lines from %s", (unsigned)subtitles->count, language, path);
        return 1;
    } else {
        LOG("movie: could not load %s subtitles for %s", language, movie);
        free_subtitles(subtitles);
        return 0;
    }
}

static void load_subtitles(const char *movie, MovieSubtitles *subtitles)
{
    static const char *const languages[] = {"en", "fr", "de", "it", "es"};
    if (load_subtitle_language(movie, "pt-br", subtitles))
        return;

    int language = kh_config.language - 1;
    if (language < 0 || language >= (int)(sizeof(languages) / sizeof(languages[0])))
        language = 0;
    FILE *selection = fopen(SUBTITLE_DIR "/official-language.txt", "r");
    if (selection) {
        char code[16];
        if (fscanf(selection, "%15s", code) == 1)
            for (int i = 0; i < (int)(sizeof(languages) / sizeof(languages[0])); ++i)
                if (strcmp(code, languages[i]) == 0)
                    language = i;
        fclose(selection);
    }
    load_subtitle_language(movie, languages[language], subtitles);
}

/* Each filename is a stem selected by the extractor, with a baked-in time range when needed. */
static int movie_path(char path[PATH_SIZE], const char *stem)
{
    SceIoStat stat;
    if (!*stem)
        return 0;
    for (const unsigned char *c = (const unsigned char *)stem; *c; ++c)
        if (!isalnum(*c) && *c != '_')
            return 0;
    const int length = snprintf(path, PATH_SIZE, KH_MOVIE_DIR "/%s.mp4", stem);
    return length > 0 && length < PATH_SIZE && sceIoGetstat(path, &stat) >= 0 &&
           SCE_S_ISREG(stat.st_mode) && stat.st_size > 0;
}

int kh_hd_movie_available(const char *stem)
{
    char path[PATH_SIZE];
    return movie_path(path, stem);
}

static int reserve_movie(void)
{
    int expected = IDLE;
    return __atomic_compare_exchange_n(&s_request, &expected, PREPARING, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static int queue_movie(int count, enum MovieMode mode)
{
    s_course.count = count;
    s_course.mode = mode;
    s_course.completed = 0;
    __atomic_store_n(&s_cancel, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_theater_active, count && mode == MOVIE_THEATER, __ATOMIC_RELEASE);
    __atomic_store_n(&s_request, count ? QUEUED : IDLE, __ATOMIC_RELEASE);
    return count > 0;
}

int kh_hd_movie_theater(const char *stem)
{
    if (!reserve_movie())
        return 0;
    return queue_movie(movie_path(s_course.paths[0], stem), MOVIE_THEATER);
}

int kh_hd_movie_theater_active(void)
{
    return __atomic_load_n(&s_theater_active, __ATOMIC_ACQUIRE);
}

static int find_course(const char *key, unsigned *resume)
{
    FILE *manifest = fopen(KH_MOVIE_DIR "/scenes.txt", "r");
    if (!manifest)
        return 0;
    int count = 0;
    char line[256];
    while (fgets(line, sizeof(line), manifest)) {
        char *save;
        const char *entry = strtok_r(line, " \t\r\n", &save);
        /* The DS names MODS files case-insensitively, including in script paths. */
        if (!entry || (resume ? strcmp(key, entry) : strcasecmp(key, entry)) != 0)
            continue;
        const char *stem = strtok_r(NULL, " \t\r\n", &save);
        if (stem && stem[0] == '@') {
            const char *offset = stem + 1;
            size_t length = strspn(offset, "0123456789abcdef");
            if (!resume || !length || length > 5 || offset[length] != '\0')
                break;
            *resume = (unsigned)strtoul(offset, NULL, 16);
            if (!*resume)
                break;
            stem = strtok_r(NULL, " \t\r\n", &save);
        }
        for (; stem; stem = strtok_r(NULL, " \t\r\n", &save)) {
            if (count == MAX_CLIPS || !movie_path(s_course.paths[count], stem)) {
                count = 0;
                break;
            }
            ++count;
        }
        break;
    }
    fclose(manifest);
    return count;
}

int kh_hd_movie_begin(const char *native_path)
{
    if (!native_path)
        return 0;
    const char *name = strrchr(native_path, '/');
    name = name ? name + 1 : native_path;
    const char *ext = strrchr(name, '.');
    if (!ext || strcasecmp(ext, ".mods") != 0 || ext - name > 32)
        return 0;
    char key[36];
    snprintf(key, sizeof(key), "mv_%.*s", (int)(ext - name), name);
    if (!reserve_movie()) {
        LOG("movie: DS fallback for %s, player busy", native_path);
        return 0;
    }
    const int count = find_course(key, NULL);
    if (count)
        LOG("movie: native %s mapped to %s", native_path, s_course.paths[0]);
    else
        LOG("movie: DS fallback for %s, no available HD clips", native_path);
    return queue_movie(count, MOVIE_NATIVE);
}

const uint8_t *kh_hd_movie_story(const char *key, const uint8_t *start,
                                 const uint8_t *command, const uint8_t *target)
{
    if (!reserve_movie())
        return NULL;
    unsigned resume = 0;
    int count = find_course(key, &resume);
    if (count && resume) {
        const size_t native_offset = target - start;
        size_t offset = command - start;
        if (resume <= offset || resume >= native_offset) {
            count = 0;
        } else {
            /* Only accept a resume point on an instruction boundary. */
            while (offset < resume && native_offset - offset >= 4) {
                const uint8_t *op = start + offset;
                const size_t length = ((op[2] | (op[3] << 8)) & 0x7ff) * 4;
                if (!length || length > native_offset - offset)
                    break;
                offset += length;
            }
            if (offset == resume)
                target = start + resume;
            else
                count = 0;
        }
    }
    if (!queue_movie(count, MOVIE_STORY))
        return NULL;

    while (__atomic_load_n(&s_request, __ATOMIC_ACQUIRE) == QUEUED)
        sceKernelDelayThread(1000);
    const int completed = s_course.completed;
    __atomic_store_n(&s_request, IDLE, __ATOMIC_RELEASE);
    return completed ? target : NULL;
}

void kh_hd_movie_stop(int cancel)
{
    if (cancel)
        __atomic_store_n(&s_cancel, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&s_request, __ATOMIC_ACQUIRE) == QUEUED)
        sceKernelDelayThread(1000);
    __atomic_store_n(&s_request, IDLE, __ATOMIC_RELEASE);
}

static void *alloc_cpu(void *ctx, uint32_t alignment, uint32_t size)
{
    (void)ctx;
    return memalign(alignment, size);
}

static void free_cpu(void *ctx, void *data)
{
    (void)ctx;
    free(data);
}

static void *alloc_frame(void *ctx, uint32_t alignment, uint32_t size)
{
    (void)ctx;
    (void)alignment;
    const uint32_t page = 1024 * 1024;
    size = (size + page - 1) & ~(page - 1);
    SceUID block = sceKernelAllocMemBlock("kh_movie_frame",
                                        SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                                        size, NULL);
    if (block < 0) {
        SceKernelFreeMemorySizeInfo memory = { .size = sizeof(memory) };
        sceKernelGetFreeMemorySize(&memory);
        LOG("movie: frame allocation of %u bytes failed (%08x), contiguous free %u KiB",
            (unsigned)size, block, (unsigned)(memory.size_phycont >> 10));
        return NULL;
    }
    void *base;
    if (sceKernelGetMemBlockBase(block, &base) < 0 ||
        sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_RW) < 0) {
        sceKernelFreeMemBlock(block);
        return NULL;
    }
    return base;
}

static void free_frame(void *ctx, void *data)
{
    (void)ctx;
    SceUID block = sceKernelFindMemBlockByAddr(data, 0);
    sceGxmUnmapMemory(data);
    if (block >= 0)
        sceKernelFreeMemBlock(block);
}

typedef struct {
    SceAvPlayerHandle player;
    int port;
    int stop;
} MovieAudio;

static int movie_audio(SceSize args, void *arg)
{
    (void)args;
    MovieAudio *audio = *(MovieAudio **)arg;
    while (!__atomic_load_n(&audio->stop, __ATOMIC_ACQUIRE)) {
        SceAvPlayerFrameInfo frame;
        if (sceAvPlayerIsActive(audio->player) && sceAvPlayerGetAudioData(audio->player, &frame)) {
            if (frame.details.audio.size >= 1024 * 2 * sizeof(int16_t) &&
                frame.details.audio.channelCount == 2 && frame.details.audio.sampleRate == 48000)
                sceAudioOutOutput(audio->port, frame.pData);
        } else {
            sceKernelDelayThread(1000);
        }
    }
    return 0;
}

static unsigned theater_buttons(void)
{
    SceCtrlData pad = {0};
    sceCtrlPeekBufferPositive(0, &pad, 1);
    return pad.buttons;
}

static int play_clip(const char *path, enum MovieMode mode)
{
    const int theater = mode == MOVIE_THEATER;
    SceAvPlayerInitData init = {0};
    init.memoryReplacement.allocate = alloc_cpu;
    init.memoryReplacement.deallocate = free_cpu;
    init.memoryReplacement.allocateTexture = alloc_frame;
    init.memoryReplacement.deallocateTexture = free_frame;
    init.basePriority = 0xa0;
    init.numOutputVideoFrameBuffers = VIDEO_BUFFERS;
    init.autoStart = true;
    const SceAvPlayerHandle player = sceAvPlayerInit(&init);
    /* On the console this handle is a user-space pointer, even though VitaSDK
     * declares it as int. SCE status codes occupy a separate address range. */
    if (player == 0 || player == -1 || ((uint32_t)player >> 24) == 0x80) {
        LOG("movie: AvPlayer init failed (%08x)", player);
        return CLIP_FAILED;
    }

    MovieSubtitles subtitles = {0};
    load_subtitles(path, &subtitles);

    LOG("movie: opening %s (player %08x)", path, (unsigned)player);
    log_flush();
    int outcome = CLIP_FAILED;
    const int source = sceAvPlayerAddSource(player, path);
    if (source < 0) {
        LOG("movie: could not open %s (%08x)", path, source);
        free_subtitles(&subtitles);
        sceAvPlayerClose(player);
        return CLIP_FAILED;
    }

    MovieAudio audio = { .player = player };
    audio.port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 1024, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    SceUID thread = -1;
    if (audio.port >= 0) {
        int level = kh_config.volume * SCE_AUDIO_VOLUME_0DB / 100;
        int volume[2] = {level, level};
        sceAudioOutSetVolume(audio.port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, volume);
        thread = sceKernelCreateThread("kh_movie_audio", movie_audio, 0x10000100 - 18, 0x4000, 0,
                                      SCE_KERNEL_CPU_MASK_USER_2, NULL);
        MovieAudio *arg = &audio;
        if (thread >= 0 && sceKernelStartThread(thread, sizeof(arg), &arg) < 0) {
            sceKernelDeleteThread(thread);
            thread = -1;
        }
    }
    if (thread < 0)
        LOG("movie: audio output unavailable for %s", path);

    const uint64_t until = sceKernelGetProcessTimeWide() + START_TIMEOUT_US;
    SceAvPlayerFrameInfo picture = {0};
    unsigned old = mode != MOVIE_NATIVE ? theater_buttons() : 0;
    int paused = 0;
    for (;;) {
        if (__atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE)) {
            outcome = CLIP_CANCELLED;
            break;
        }
        if (mode != MOVIE_NATIVE) {
            const unsigned held = theater_buttons();
            const unsigned pressed = held & ~old;
            old = held;
            if (theater && (pressed & (SCE_CTRL_START | SCE_CTRL_CIRCLE))) {
                outcome = CLIP_CANCELLED;
                break;
            }
            if (mode == MOVIE_STORY && picture.pData && (pressed & SCE_CTRL_START)) {
                outcome = CLIP_SKIPPED;
                break;
            }
            if (theater && picture.pData && (pressed & SCE_CTRL_SELECT)) {
                const int status = paused ? sceAvPlayerResume(player) : sceAvPlayerPause(player);
                if (status >= 0)
                    paused = !paused;
            }
        }
        if (!paused) {
            const int active = sceAvPlayerIsActive(player);
            if (active) {
                SceAvPlayerFrameInfo frame;
                if (sceAvPlayerGetVideoData(player, &frame)) {
                    if (!picture.pData) {
                        audio_out_mute_movie(1);
                        LOG("movie: first frame %ux%u", (unsigned)frame.details.video.width,
                            (unsigned)frame.details.video.height);
                        log_flush();
                    }
                    picture = frame;
                }
            } else if (picture.pData) {
                outcome = CLIP_ENDED;
                break;
            }
        }
        if (!picture.pData && sceKernelGetProcessTimeWide() >= until)
            break;
        video_draw_movie(picture.pData, picture.details.video.width, picture.details.video.height,
                         &subtitles, picture.timeStamp);
        sceDisplayWaitVblankStart();
    }

    __atomic_store_n(&audio.stop, 1, __ATOMIC_RELEASE);
    if (thread >= 0) {
        sceKernelWaitThreadEnd(thread, NULL, NULL);
        sceKernelDeleteThread(thread);
    }
    if (audio.port >= 0)
        sceAudioOutReleasePort(audio.port);
    /* AvPlayer owns the frames submitted to GXM. */
    glFinish();
    free_subtitles(&subtitles);
    sceAvPlayerStop(player);
    sceAvPlayerClose(player);
    audio_out_mute_movie(0);
    LOG("movie: %s result %d", path, outcome);
    log_flush();
    return outcome;
}

void kh_hd_movie_service(void)
{
    if (__atomic_load_n(&s_request, __ATOMIC_ACQUIRE) != QUEUED)
        return;

    const enum MovieMode mode = s_course.mode;
    const int theater = mode == MOVIE_THEATER;
    static int module_loaded;
    if (!module_loaded) {
        const int status = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
        if (status < 0) {
            LOG("movie: AVPLAYER module unavailable (%08x)", status);
            goto done;
        }
        module_loaded = 1;
    }
    for (int i = 0; i < s_course.count; ++i) {
        if (__atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE))
            goto done;
        const int outcome = play_clip(s_course.paths[i], mode);
        if (outcome == CLIP_SKIPPED)
            break;
        if (outcome != CLIP_ENDED)
            goto done;
    }
    s_course.completed = 1;

done:
    if (theater)
        __atomic_store_n(&s_theater_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_request, theater ? IDLE : FINISHED, __ATOMIC_RELEASE);
}
