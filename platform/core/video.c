#include "video.h"
#include "start_layout.h"

#include "config.h"
#include "hd_movie.h"
#include "font8x8.h"
#include "hw/gpu2d.h"
#include "log.h"
#include "menubg.h"
#include "paths.h"
#include "threadstat.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <vitaGL.h>

#define DISPLAY_W 960
#define DISPLAY_H 544

/* The two DS screens' 2D, several textures each used in turn: a texture the GPU may still be
 * reading for a frame not yet shown is not written. vitaGL copies a texture whole (read back
 * from video memory, slow for the CPU) before a glTexSubImage2D when it was drawn in the last
 * 4 frames (FRAME_PURGE_FREQ): with 3 a screen, every upload paid that copy. With 6, the
 * texture written was last drawn at least 6 frames before. */
#define TEX_RING 6
static GLuint s_tex_ring[2][TEX_RING], s_overlay_ring[TEX_RING];
static int s_overlay_at;
#define s_overlay_tex (s_overlay_ring[s_overlay_at])
static int s_tex_at[2];
#define s_tex_cur(i) (s_tex_ring[i][s_tex_at[i]])
/* the last video_present's time in its uploads and in vglSwapBuffers (us), for the log */
static uint32_t s_upload_us, s_swap_us;
static uint64_t s_swap_cpu_total, s_swap_wall_total; /* for video_take_swap_cpu */
static uint64_t s_upload_total;
/* video_present's wall time by step (video_take_segments) */
static uint64_t s_seg_total[VIDEO_SEGMENTS];
static uint64_t s_seg_at;
static void seg_mark(int i)
{
    const uint64_t now = sceKernelGetProcessTimeWide();
    s_seg_total[i] += now - s_seg_at;
    s_seg_at = now;
}
/* With the detailed log, one frame a second is drawn alone: the GPU is drained before it
 * (video_gpu_probe_begin) and waited for before its swap, which gives that frame's own GPU time.
 * 0.1.0 only waited at the swap, which also counted the frames queued for display. */
static uint32_t s_gpu_total, s_gpu_max, s_gpu_n;
static int s_gpu_probing;
volatile int video_gpu_test;

int video_gpu_probe_begin(void)
{
    static uint32_t n;
    /* with the detailed log (config debug): once a second. Draining the GPU costs that frame
     * (game.c leaves it out of the late-frame count); the logs of 0.1.x showed lower frame
     * rates with it, so it ran with debug = 2 only until 0.5.8 */
    s_gpu_probing = kh_config.debug >= 1 && ++n % 60 == 0;
    if (s_gpu_probing)
        glFinish();
    return s_gpu_probing;
}
static const uint32_t *s_overlay;
static ScreenLayout s_layout = LAYOUT_TOP_MAIN;
static ScreenRect s_rect[2];
static int s_inset = -1; /* the screen drawn small over the other one, -1 for none */
static volatile int s_pending = -1; /* a layout asked for from another thread (input) */
static GLuint s_compose, s_compose_vbo, s_overlay_prog;
static GLint s_overlay_opacity;
/* The composition shader in four builds, each with only what its passes use: the screens
 * (covering the whole display every frame), the screens with the HUD blocks masked, the panels
 * and HUD blocks, the display captures. One build with everything cost the GPU frames (0.1.8). */
enum { PROG_SCREEN, PROG_PANEL, PROG_CAP, PROG_SCREEN_PRO, PROGS };
typedef struct {
    GLuint id;
    GLint vs, c2d, c3d, bright, hofs, blend, backdrop, prev, cap, flip, fx, filt, panel, panel_rect, hole[VIDEO_HOLES];
} ComposeProg;
static ComposeProg s_progs[PROGS];
static int s_hud_shrink, s_hud_coliseum; /* gpu2d marks the pixels for the corner passes */
/* the panel being drawn (draw_panels): style, radius, width, height; its texture rectangle */
static float s_panel[4], s_panel_rect[4];
static float s_hud_scale = 1.0f; /* < 1: the 2D kept 4:3 over a widescreen 3D (config hud) */
static float s_pause_dim;
/* single screen in the field: khdays-port's HUD pieces over the top screen (video_set_field_hud),
 * the top screen's 2D left out where they come from (holes, normalised x0 y0 x1 y1), the
 * hearts' corner not drawn again smaller, config panels left out (a bit each) */
static VideoPiece s_pieces[VIDEO_PIECES];
static int s_npieces, s_hearts_moved;
static unsigned s_panels_off;
static float s_holes[VIDEO_HOLES][4];
static int s_holes_on; /* the pass drawing the top screen leaves the holes out */
/* the pieces' program (shape_init) */
static struct {
    GLuint id;
    GLint tex, rect, mode, key[VIDEO_PIECE_KEYS], see, fade, size, weight, bright, blend, filt;
} s_shape;
static GLuint s_shape_vbo;

/* The display capture on the GPU (platform/hw/capture.c): two targets used in turn, the newest
 * one holding the last capture (GL orientation, row 0 the bottom); the graphics screen to
 * capture, source B when it is not the last capture, and a clear texture for "no 3D". */
/* one target per VRAM bank A-D that can receive a capture, plus a spare drawn into and then
 * traded with the bank's (a capture can blend the bank's last one in) */
/* banks 4 and 5 are not VRAM: the last picture engine A gave the top and the bottom screen
 * (VIDEO_SCREEN_MEMORY), for the dual-3D scenes */
static GLuint s_cap_tex[7], s_cap_fbo[7], s_cap_gfx, s_cap_srcb, s_clear_tex;
static int s_bank_slot[6] = { 0, 1, 2, 3, 4, 5 }, s_spare_slot = 6, s_bank_valid[6];
static int s_cap_w, s_cap_h;
static struct {
    int pending, src3d, dest, srcb_bank;
    const uint32_t *gfx, *srcb;
    unsigned tex3d;
    float ka, kb;
} s_cap;
static int s_show_bank[2] = { -1, -1 }; /* per screen: the bank whose capture it shows */
static uint16_t s_show_bright[2];
static uint16_t s_3d_bldalpha, s_3d_backdrop;
static float s_3d_hofs;
static int s_3d_screen = -1;
static GLuint s_3d_tex;
static uint16_t s_3d_bright;

/* engine A's 2D pixels (alpha = gpu2d.h code) with the 3D layer laid in, then master
 * brightness; positions in NDC, uv with 0 at the top of the screen */
/* The 2D's and the 3D's texture coordinates come from here, ready: the fragment shader reads
 * both without working them out first, which the Vita's GPU does far faster (a read at a
 * computed coordinate waits for the computation; 0.6.1). uVs: x flips the 2D vertically, y the
 * 2D's width kept 4:3 in a wide 3D (config hud), z BG0HOFS's scroll of the 3D layer. */
static const char s_compose_vs[] =
    "void main(float2 aPos, float2 aUv, uniform float4 uVs,\n"
    "          out float4 vPos : POSITION, out float2 vUv : TEXCOORD0,\n"
    "          out float2 v2d : TEXCOORD1, out float2 v3d : TEXCOORD2)\n"
    "{\n"
    "    vPos = float4(aPos, 0.0, 1.0);\n"
    "    vUv = aUv;\n"
    "    v2d = float2((aUv.x - 0.5) / uVs.y + 0.5, uVs.x > 0.5 ? 1.0 - aUv.y : aUv.y);\n"
    "    v3d = float2(aUv.x + uVs.z, 1.0 - aUv.y);\n"
    "}\n";
static const char s_compose_fs[] =
    /* The 2D scaled up (config filter_2d, uFilt.x): 1 sharp, the DS's square pixels with
     * their edges smoothed over uFilt.y (Vita pixels per DS pixel) to one Vita pixel; 2 smooth,
     * bilinear. Only 2D texels take part: the 3D-coded ones hold the colour under the 3D. */
    "float3 smooth2d(sampler2D s, float2 uv, float2 filt)\n"
    "{\n"
    "    float2 p = uv * float2(256.0, 192.0) - 0.5;\n"
    "    float2 i = floor(p);\n"
    "    float2 f = p - i;\n"
    "    if (filt.x < 1.5)\n"
    "        f = saturate((f - 0.5) * filt.y + 0.5);\n"
    "    float2 t0 = (i + 0.5) / float2(256.0, 192.0);\n"
    "    float2 t1 = t0 + float2(1.0 / 256.0, 1.0 / 192.0);\n"
    "    float4 a = tex2D(s, t0), b = tex2D(s, float2(t1.x, t0.y));\n"
    "    float4 c = tex2D(s, float2(t0.x, t1.y)), d = tex2D(s, t1);\n"
    "    float wa = (1.0 - f.x) * (1.0 - f.y) * step(0.999, a.a);\n"
    "    float wb = f.x * (1.0 - f.y) * step(0.999, b.a);\n"
    "    float wc = (1.0 - f.x) * f.y * step(0.999, c.a);\n"
    "    float wd = f.x * f.y * step(0.999, d.a);\n"
    "    return (a.rgb * wa + b.rgb * wb + c.rgb * wc + d.rgb * wd) / max(wa + wb + wc + wd, 0.0001);\n"
    "}\n"
    "\n"
    "float inside(float2 p, float4 r)\n"
    "{\n"
    "    return step(r.x, p.x) * step(p.x, r.z) * step(r.y, p.y) * step(p.y, r.w);\n"
    "}\n"
    "\n"
    "float4 main(float2 vUv : TEXCOORD0, float2 v2d : TEXCOORD1, float2 v3d : TEXCOORD2,\n"
    "            uniform sampler2D u2d, uniform sampler2D u3d,\n"
    "            uniform float2 uBright, uniform float2 uBlend,\n"
    "            uniform float3 uBackdrop, uniform sampler2D uPrev, uniform float4 uCap,\n"
    "            uniform float4 uFx, uniform float2 uFilt,\n"
    "            uniform float4 uPanel, uniform float4 uPanelRect, uniform float4 uHole0,\n"
    "            uniform float4 uHole1, uniform float4 uHole2, uniform float4 uHole3) : COLOR\n"
    "{\n"
    /* the 2D (HUD) kept 4:3 in the middle of a widescreen 3D: beside it, the 3D */
    "    float4 b = tex2D(u2d, v2d);\n"
    "    float4 t = tex2D(u3d, v3d);\n"
    "#ifdef PANEL\n"
    "    if (uPanel.x > 7.5) {\n"
    "        float selected = step(8.5, uPanel.x);\n"
    "        float2 p = vUv * uPanel.zw;\n"
    "        float2 e = min(p, uPanel.zw - p);\n"
    "        float d = min(min(e.x, e.y), (e.x + e.y - 4.0) * 0.7071);\n"
    "        float3 lead = lerp(float3(0.26, 0.27, 0.30), float3(0.79, 0.29, 0.09), selected);\n"
    "        float3 end = lerp(float3(0.42, 0.43, 0.46), float3(0.68, 0.45, 0.13), selected);\n"
    "        float3 ink = lerp(lead, end, vUv.x) + 0.025 * (0.5 - vUv.y);\n"
    "        if (uBright.x > 1.5) ink *= 1.0 - uBright.y;\n"
    "        else if (uBright.x > 0.5) ink += (1.0 - ink) * uBright.y;\n"
    "        return float4(ink, saturate(d + 0.5));\n"
    "    }\n"
    "    if (uPanel.x > 6.5) {\n"
    "        float3 ink = b.rgb;\n"
    "        if (uBright.x > 1.5) ink *= 1.0 - uBright.y;\n"
    "        else if (uBright.x > 0.5) ink += (1.0 - ink) * uBright.y;\n"
    "        return float4(ink, b.a);\n"
    "    }\n"
    "    if (uPanel.x > 5.5) {\n"
    "        float3 model = t.rgb / max(t.a, 0.001);\n"
    "        if (uBright.x > 1.5) model *= 1.0 - uBright.y;\n"
    "        return float4(model, t.a * step(0.0, v3d.x) * step(v3d.x, 1.0));\n"
    "    }\n"
    "    if (uPanel.x > 3.5) {\n"
    "        float2 p = vUv * uPanel.zw;\n"
    "        float2 e = min(p, uPanel.zw - p);\n"
    "        float d = min(min(e.x, e.y), (e.x + e.y - uPanel.y) * 0.7071);\n"
    "        float active = step(4.5, uPanel.x);\n"
    "        float3 fill = lerp(float3(0.052, 0.087, 0.126), float3(0.031, 0.235, 0.74), active);\n"
    "        float3 edge = lerp(float3(0.19, 0.41, 0.57), float3(0.05, 0.85, 1.0), active);\n"
    "        return float4(lerp(edge, fill, saturate(d - 0.85)), saturate(d + 0.5));\n"
    "    }\n"
    "#endif\n"
    "    if (v2d.x < 0.0 || v2d.x > 1.0)\n"
    /* Outside the 4:3 HUD there is no 2D texel to carry BG0's brightness code.
     * Recreate that code during pause; the centre already carries it and must not
     * be darkened twice. uFx.w is zero for captures and panel passes. */
    "        b = float4(0.0, 0.0, 0.0, uFx.w > 0.0 ? (128.0 + uFx.w) / 255.0 : 0.0);\n"
    /* the single screen's field HUD drawn elsewhere (uHole0-3, the 2D's own coordinates): its
     * 2D left out here, the 3D over the backdrop in its place */
    "#if !defined(PANEL) && !defined(SIMPLE_SCREEN)\n"
    "    else if (inside(v2d, uHole0) + inside(v2d, uHole1) + inside(v2d, uHole2) + inside(v2d, uHole3) > 0.5)\n"
    "        b = float4(uBackdrop, 0.0);\n"
    "#endif\n"
    /* Masked texels are discarded: do not pay for their four-tap smoothing first. */
    "    else if (uFilt.x > 0.5 && b.a > 0.999)\n"
    "        b.rgb = smooth2d(u2d, v2d, uFilt);\n"
    /* the HUD size's codes (gpu2d hud_codes): left out here, drawn again smaller in the
     * corners (a PANEL pass); the 3D over the backdrop in their place */
    "#ifndef PANEL\n"
    "    {\n"
    "        float hc0 = floor(b.a * 255.0 + 0.5);\n"
    "        if (hc0 == 254.0 || hc0 == 225.0 || (hc0 > 160.5 && hc0 < 176.5))\n"
    "            b = float4(uBackdrop, 0.0);\n"
    "    }\n"
    "#endif\n"
    /* config hud_size: the four HUD blocks are drawn again smaller in their corners (a later
     * pass); here their 2D pixels give way to the 3D over the backdrop */
    "    float3 c = b.rgb;\n"
    "    if (v3d.x < 0.0 || v3d.x > 1.0)\n"
    "        t = float4(0.0, 0.0, 0.0, 0.0);\n"
    /* uCap.z: a capture of the 3D layer alone */
    "#ifdef CAP\n"
    "    if (uCap.z > 0.5) {\n"
    "        c = t.rgb;\n"
    "    } else\n"
    "#endif\n"
    "    if (b.a < 0.99) {\n"
    "        float code = floor(b.a * 255.0 + 0.5);\n"
    /* a 2D layer blended over the 3D one (gpu2d.h OVER_3D / BLEND_3D): b is the 2D colour,
     * the 3D layer over the backdrop the second target */
    "        if (code >= 192.0) {\n"
    "            float2 ev = uBlend;\n"
    "            if (code < 224.0)\n"
    "                ev = float2((code - 192.0) / 16.0, 1.0 - (code - 192.0) / 16.0);\n"
    "            float3 under = t.rgb + uBackdrop * (1.0 - t.a);\n"
    "            c = min(b.rgb * ev.x + under * ev.y, 1.0);\n"
    "        } else {\n"
    /* the 3D layer's brightness effect touches its own pixels only (t is premultiplied);
     * where it is clear, the layer behind shows as gpu2d left it */
    "            if (code >= 128.0)\n"
    "                t.rgb = t.rgb - t.rgb * ((code - 128.0) / 16.0);\n"
    "            else if (code >= 64.0)\n"
    "                t.rgb = t.rgb + (t.aaa - t.rgb) * ((code - 64.0) / 16.0);\n"
    "            c = t.rgb + b.rgb * (1.0 - t.a);\n"
    "        }\n"
    "    }\n"
    /* a display capture: this picture times EVA plus the source B picture times EVB */
    "#ifdef CAP\n"
    "    if (uCap.w > 0.5)\n"
    "        c = min(c * uCap.x + tex2D(uPrev, float2(vUv.x, 1.0 - vUv.y)).rgb * uCap.y, 1.0);\n"
    "#endif\n"
    "    if (uBright.x > 0.5 && uBright.x < 1.5)\n"
    "        c = c + (1.0 - c) * uBright.y;\n"
    "    else if (uBright.x > 1.5)\n"
    "        c = c - c * uBright.y;\n"
    /* uFx.x: the screen effect, on the DS's own pixel grid: 1 scanlines, 2 LCD grid */
    "    if (uFx.x > 0.5) {\n"
    "        float2 p = frac(vUv * float2(256.0, 192.0));\n"
    "        if (uFx.x < 1.5) {\n"
    "            if (p.y > 0.5)\n"
    "                c = c * 0.72;\n"
    "        } else if (p.x < 0.16 || p.y < 0.16) {\n"
    "            c = c * 0.7;\n"
    "        }\n"
    "    }\n"
    /* a single-screen panel (uPanel: style, corner radius, size in Vita pixels; uPanelRect its
     * texture rectangle): its colours, then its rounded corners */
    "    float a = uFx.z;\n"
    "#ifdef PANEL\n"
    "    if (uPanel.x > 2.5) {\n"
    /* a HUD block: its 2D pixels, and its pixels blended over the 3D blended over what is
     * already there with their weight (the 3D under the block's new place) */
    "        float hc = floor(b.a * 255.0 + 0.5);\n"
    "        c = b.rgb;\n"
    "        if (hc == 225.0)\n"
    "            a = a * uBlend.x;\n"
    "        else if (hc > 160.5 && hc < 176.5)\n"
    "            a = a * (hc - 160.0) / 16.0;\n"
    "        else if (hc != 254.0)\n"
    "            a = 0.0;\n"
    "    } else if (uPanel.x > 1.5) {\n"
    "        if (max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b)) < 0.1)\n"
    "            c = 1.0 - c;\n"
    "    } else if (uPanel.x > 0.5) {\n"
    "        if (min(c.r, min(c.g, c.b)) > 0.85)\n"
    "            c = float3(0.0, 0.0, 0.0);\n"
    "    }\n"
    "    if (uPanel.y > 0.5) {\n"
    "        float2 lp = (vUv - uPanelRect.xy) / (uPanelRect.zw - uPanelRect.xy) * uPanel.zw;\n"
    "        float2 q = abs(lp - uPanel.zw * 0.5) - (uPanel.zw * 0.5 - uPanel.y);\n"
    "        float d = length(max(q, float2(0.0, 0.0))) - uPanel.y;\n"
    "        a = a * saturate(0.5 - d);\n"
    "    }\n"
    "#endif\n"
    "    return float4(c, a);\n"
    "}\n";

/* Compiled shaders are kept in ux0:data/khrecoded/shaders, named by a hash of their source: the
 * CG compiler (libshacccg) took seconds of every boot. A cached binary that does not load or
 * link is dropped and the source compiled again. */
#define SHADER_DIR KH_DATA_DIR "/shaders"

static uint32_t source_hash(const char *src, GLenum type)
{
    /* ^ 0x0601: compiled with 0.6.1's compiler settings (video_init) */
    uint32_t h = (2166136261u ^ 0x0601u) ^ (uint32_t)type;
    while (*src)
        h = (h ^ (uint8_t)*src++) * 16777619u;
    return h;
}

static void shader_path(char *out, size_t n, uint32_t h)
{
    snprintf(out, n, SHADER_DIR "/%08x.gxp", (unsigned)h);
}

/* the shader from the cache; 0 when it is not there */
static GLuint shader_cached(GLenum type, uint32_t h)
{
    char path[96];
    SceUID fd;
    SceIoStat st;
    void *bin;
    GLuint sh;
    shader_path(path, sizeof(path), h);
    if (sceIoGetstat(path, &st) < 0 || st.st_size <= 0 || st.st_size > 256 * 1024)
        return 0;
    fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return 0;
    bin = malloc((size_t)st.st_size);
    if (!bin || sceIoRead(fd, bin, (SceSize)st.st_size) != (int)st.st_size) {
        sceIoClose(fd);
        free(bin);
        return 0;
    }
    sceIoClose(fd);
    sh = glCreateShader(type);
    glShaderBinary(1, &sh, 0, bin, (GLsizei)st.st_size);
    free(bin);
    return sh;
}

static GLuint shader_compiled(GLenum type, const char *src, uint32_t h, const char *what)
{
    GLuint sh = glCreateShader(type);
    GLint ok = 0, len;
    char msg[512] = "";
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glGetShaderInfoLog(sh, sizeof(msg), &len, msg);
        LOG("video: %s shader: %s", what, msg);
        glDeleteShader(sh);
        return 0;
    }
    {
        static uint8_t bin[256 * 1024];
        GLsizei n = 0;
        vglGetShaderBinary(sh, sizeof(bin), &n, bin);
        if (n > 0) {
            char path[96];
            SceUID fd;
            sceIoMkdir(SHADER_DIR, 0777);
            shader_path(path, sizeof(path), h);
            fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
            if (fd >= 0) {
                sceIoWrite(fd, bin, (SceSize)n);
                sceIoClose(fd);
            }
        }
    }
    return sh;
}

static GLuint link_program(GLuint vs, GLuint fs, const char *const *attribs, int nattribs)
{
    GLuint prog = glCreateProgram();
    GLint ok = 0;
    int i;
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    for (i = 0; i < nattribs; i++)
        glBindAttribLocation(prog, (GLuint)i, attribs[i]);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

unsigned video_build_program(const char *vs_src, const char *fs_src, const char *const *attribs,
                             int nattribs)
{
    /* the CG types: vitaGL takes GL_VERTEX_SHADER/GL_FRAGMENT_SHADER source as GLSL and runs
     * it through its translator (0.0.31 crashed in glLinkProgram on that) */
    const uint32_t hv = source_hash(vs_src, GL_CG_VERTEX_SHADER_EXT);
    const uint32_t hf = source_hash(fs_src, GL_CG_FRAGMENT_SHADER_EXT);
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    GLuint vs = shader_cached(GL_CG_VERTEX_SHADER_EXT, hv);
    GLuint fs = shader_cached(GL_CG_FRAGMENT_SHADER_EXT, hf);
    GLuint prog = 0;
    const int cached = vs && fs;

    if (cached)
        prog = link_program(vs, fs, attribs, nattribs);
    if (!prog) {
        char path[96];
        if (cached) {
            LOG("video: cached shaders %08x/%08x did not link, compiling", (unsigned)hv, (unsigned)hf);
            shader_path(path, sizeof(path), hv);
            sceIoRemove(path);
            shader_path(path, sizeof(path), hf);
            sceIoRemove(path);
        }
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        vs = shader_compiled(GL_CG_VERTEX_SHADER_EXT, vs_src, hv, "vertex");
        fs = vs ? shader_compiled(GL_CG_FRAGMENT_SHADER_EXT, fs_src, hf, "fragment") : 0;
        if (!vs || !fs)
            return 0;
        prog = link_program(vs, fs, attribs, nattribs);
        if (!prog) {
            LOG("video: program link failed");
            return 0;
        }
    }
    LOG("video: shaders %08x/%08x %s in %u ms", (unsigned)hv, (unsigned)hf,
        prog && cached ? "from the cache" : "compiled",
        (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
    return prog;
}

static void compose_init(void)
{
    static const char *const attribs[] = { "aPos", "aUv" };
    static const char *const defines[PROGS] = {
        "#define SIMPLE_SCREEN\n", "#define PANEL\n", "#define CAP\n#define SIMPLE_SCREEN\n", ""
    };
    int k;
    for (k = 0; k < PROGS; k++) {
        ComposeProg *g = &s_progs[k];
        const size_t n = strlen(defines[k]) + sizeof(s_compose_fs);
        char *src = malloc(n);
        if (!src)
            return;
        snprintf(src, n, "%s%s", defines[k], s_compose_fs);
        g->id = video_build_program(s_compose_vs, src, attribs, 2);
        free(src);
        if (!g->id) {
            LOG("video: composition shader %d did not build: the 3D layer will not show", k);
            return;
        }
        g->vs = glGetUniformLocation(g->id, "uVs");
        g->c2d = glGetUniformLocation(g->id, "u2d");
        g->c3d = glGetUniformLocation(g->id, "u3d");
        g->bright = glGetUniformLocation(g->id, "uBright");
        g->hofs = glGetUniformLocation(g->id, "uHofs");
        g->blend = glGetUniformLocation(g->id, "uBlend");
        g->backdrop = glGetUniformLocation(g->id, "uBackdrop");
        g->prev = glGetUniformLocation(g->id, "uPrev");
        g->cap = glGetUniformLocation(g->id, "uCap");
        g->flip = glGetUniformLocation(g->id, "uFlip");
        g->fx = glGetUniformLocation(g->id, "uFx");
        g->filt = glGetUniformLocation(g->id, "uFilt");
        g->panel = glGetUniformLocation(g->id, "uPanel");
        g->panel_rect = glGetUniformLocation(g->id, "uPanelRect");
        {
            static const char *const holes[VIDEO_HOLES] = { "uHole0", "uHole1", "uHole2", "uHole3" };
            int h;
            for (h = 0; h < VIDEO_HOLES; h++)
                g->hole[h] = glGetUniformLocation(g->id, holes[h]);
        }

    }
    s_compose = s_progs[PROG_SCREEN].id;
    glGenBuffers(1, &s_compose_vbo);
    {
        /* the overlay (frame-rate counter, port menu): a texture over the display. Drawn
         * through vitaGL's fixed-function path, that one quad took about 11 ms of this
         * thread's time a frame (0.1.26's log), most of the display thread's load */
        static const char vs[] =
            "void main(float2 aPos, float2 aUv, out float4 vPos : POSITION,\n"
            "          out float2 vUv : TEXCOORD0)\n"
            "{\n"
            "    vPos = float4(aPos, 0.0, 1.0);\n"
            "    vUv = aUv;\n"
            "}\n";
        static const char fs[] =
            "float4 main(float2 vUv : TEXCOORD0, uniform sampler2D uTex, uniform float uOpacity) : COLOR\n"
            "{\n"
            "    float4 color = tex2D(uTex, vUv);\n"
            "    return float4(color.rgb, color.a * uOpacity);\n"
            "}\n";
        s_overlay_prog = video_build_program(vs, fs, attribs, 2);
        if (s_overlay_prog) {
            glUseProgram(s_overlay_prog);
            glUniform1i(glGetUniformLocation(s_overlay_prog, "uTex"), 0);
            s_overlay_opacity = glGetUniformLocation(s_overlay_prog, "uOpacity");
            glUniform1f(s_overlay_opacity, 1.0f);
            glUseProgram(0);
        }
    }
}

/* A piece of the single screen's field HUD (video_set_field_hud): a rectangle of a screen's 2D
 * placed on the display, after khdays-port's one-screen pass (its gfx/onescreen.h, MIT). aSrc is
 * the source position in DS pixels from the piece's own corner, aDst the display pixels from
 * it. The pieces are drawn last first, each over what is under it, so the first one listed that
 * shows a pixel is the one seen. */
static const char s_shape_vs[] =
    "void main(float2 aPos, float2 aSrc, float2 aDst,\n"
    "          out float4 vPos : POSITION, out float2 vSrc : TEXCOORD0, out float2 vDst : TEXCOORD1)\n"
    "{\n"
    "    vPos = float4(aPos, 0.0, 1.0);\n"
    "    vSrc = aSrc;\n"
    "    vDst = aDst;\n"
    "}\n";
static const char s_shape_fs[] =
    "float3 smooth2d(sampler2D s, float2 uv, float2 filt)\n"
    "{\n"
    "    float2 p = uv * float2(256.0, 192.0) - 0.5;\n"
    "    float2 i = floor(p);\n"
    "    float2 f = p - i;\n"
    "    if (filt.x < 1.5)\n"
    "        f = saturate((f - 0.5) * filt.y + 0.5);\n"
    "    float2 t0 = (i + 0.5) / float2(256.0, 192.0);\n"
    "    float2 t1 = t0 + float2(1.0 / 256.0, 1.0 / 192.0);\n"
    "    float4 a = tex2D(s, t0), b = tex2D(s, float2(t1.x, t0.y));\n"
    "    float4 c = tex2D(s, float2(t0.x, t1.y)), d = tex2D(s, t1);\n"
    "    float wa = (1.0 - f.x) * (1.0 - f.y) * step(0.99, a.a);\n"
    "    float wb = f.x * (1.0 - f.y) * step(0.99, b.a);\n"
    "    float wc = (1.0 - f.x) * f.y * step(0.99, c.a);\n"
    "    float wd = f.x * f.y * step(0.99, d.a);\n"
    "    return (a.rgb * wa + b.rgb * wb + c.rgb * wc + d.rgb * wd) / max(wa + wb + wc + wd, 0.0001);\n"
    "}\n"
    "\n"
    "float keyed(float3 k, float4 key)\n"
    "{\n"
    "    return key.w > 0.5 && all(abs(k - key.rgb) < 0.5) ? 1.0 : 0.0;\n"
    "}\n"
    "\n"
    /* uRect: the source rectangle (DS dots); uMode: repeat x, repeat y, force, a capture (flipped,
     * no codes); uKey0-3: colours made transparent (5 bits a channel, w 1 when used); uSee: the
     * colour drawn see-through and its opacity (w < 0: none); uFade: left, top, right, bottom
     * (display pixels); uSize: the piece's size, its corners' radius (display pixels), its dim;
     * uWeight: its opacity, mirror x, mirror y; uBright: its screen's master brightness when
     * the 2D does not carry it (the 3D's screen: mode, factor) */
    "float4 main(float2 vSrc : TEXCOORD0, float2 vDst : TEXCOORD1,\n"
    "            uniform sampler2D u2d, uniform float4 uRect, uniform float4 uMode,\n"
    "            uniform float4 uKey0, uniform float4 uKey1, uniform float4 uKey2, uniform float4 uKey3,\n"
    "            uniform float4 uSee, uniform float4 uFade, uniform float4 uSize, uniform float4 uWeight,\n"
    "            uniform float2 uBright, uniform float2 uBlend, uniform float2 uFilt) : COLOR\n"
    "{\n"
    "    float2 f = vSrc;\n"
    "    if (uMode.x > 0.5)\n"
    "        f.x = f.x - uRect.z * floor(f.x / uRect.z);\n"
    "    if (uMode.y > 0.5)\n"
    "        f.y = f.y - uRect.w * floor(f.y / uRect.w);\n"
    "    if (uWeight.y > 0.5)\n"
    "        f.x = uRect.z - f.x;\n"
    "    if (uWeight.z > 0.5)\n"
    "        f.y = uRect.w - f.y;\n"
    "    f = clamp(f, float2(0.0, 0.0), uRect.zw - 0.01);\n"
    "    float2 uv = (uRect.xy + f) / float2(256.0, 192.0);\n"
    "    if (uMode.w > 0.5)\n"
    "        uv.y = 1.0 - uv.y;\n"
    "    float4 b = tex2D(u2d, uv);\n"
    "    float code = floor(b.a * 255.0 + 0.5);\n"
    "    float a = 1.0;\n"
    /* the 2D's codes (hw/gpu2d.h): a 2D texel shows; one blended over the 3D at its weight; a
     * 3D one does not (the shape takes the 2D apart from the 3D) */
    "    if (uMode.z < 0.5 && uMode.w < 0.5) {\n"
    "        if (code > 253.5)\n"
    "            a = 1.0;\n"
    "        else if (code >= 224.0)\n"
    "            a = uBlend.x;\n"
    "        else if (code >= 192.0)\n"
    "            a = (code - 192.0) / 16.0;\n"
    /* the HUD size's codes (gpu2d hud_codes: its sprites blended over the 3D) */
    "        else if (code > 160.5 && code < 176.5)\n"
    "            a = (code - 160.0) / 16.0;\n"
    "        else\n"
    "            a = 0.0;\n"
    "    }\n"
    "    float3 k = floor(b.rgb * 31.0 + 0.5);\n"
    "    a = a * (1.0 - keyed(k, uKey0)) * (1.0 - keyed(k, uKey1)) * (1.0 - keyed(k, uKey2)) *\n"
    "        (1.0 - keyed(k, uKey3));\n"
    "    float3 c = b.rgb;\n"
    "    if (uSee.w >= 0.0 && all(abs(k - uSee.rgb) < 0.5))\n"
    "        a = a * uSee.w;\n"
    "    if (uFilt.x > 0.5 && uMode.w < 0.5 && b.a > 0.99)\n"
    "        c = smooth2d(u2d, uv, uFilt);\n"
    "    c = c * uSize.w;\n"
    "    if (uBright.x > 0.5 && uBright.x < 1.5)\n"
    "        c = c + (1.0 - c) * uBright.y;\n"
    "    else if (uBright.x > 1.5)\n"
    "        c = c - c * uBright.y;\n"
    "    float4 ramp = float4(vDst.x, vDst.y, uSize.x - vDst.x, uSize.y - vDst.y) / max(uFade, 0.0001);\n"
    "    ramp = lerp(float4(1.0, 1.0, 1.0, 1.0), saturate(ramp), step(0.0001, uFade));\n"
    "    a = a * uWeight.x * min(ramp.x, ramp.z) * min(ramp.y, ramp.w);\n"
    "    if (uSize.z > 0.0) {\n"
    "        float2 q = abs(vDst - uSize.xy * 0.5) - (uSize.xy * 0.5 - uSize.z);\n"
    "        float d = length(max(q, float2(0.0, 0.0))) - uSize.z;\n"
    "        a = a * saturate(0.5 - d);\n"
    "    }\n"
    "    return float4(c, a);\n"
    "}\n";

static void shape_init(void)
{
    static const char *const attribs[] = { "aPos", "aSrc", "aDst" };
    static const char *const keys[VIDEO_PIECE_KEYS] = { "uKey0", "uKey1", "uKey2", "uKey3" };
    int i;
    s_shape.id = video_build_program(s_shape_vs, s_shape_fs, attribs, 3);
    if (!s_shape.id) {
        LOG("video: the field HUD pieces' shader did not build: the panels only");
        return;
    }
    s_shape.tex = glGetUniformLocation(s_shape.id, "u2d");
    s_shape.rect = glGetUniformLocation(s_shape.id, "uRect");
    s_shape.mode = glGetUniformLocation(s_shape.id, "uMode");
    for (i = 0; i < VIDEO_PIECE_KEYS; i++)
        s_shape.key[i] = glGetUniformLocation(s_shape.id, keys[i]);
    s_shape.see = glGetUniformLocation(s_shape.id, "uSee");
    s_shape.fade = glGetUniformLocation(s_shape.id, "uFade");
    s_shape.size = glGetUniformLocation(s_shape.id, "uSize");
    s_shape.weight = glGetUniformLocation(s_shape.id, "uWeight");
    s_shape.bright = glGetUniformLocation(s_shape.id, "uBright");
    s_shape.blend = glGetUniformLocation(s_shape.id, "uBlend");
    s_shape.filt = glGetUniformLocation(s_shape.id, "uFilt");
    glGenBuffers(1, &s_shape_vbo);
}

/* The dual-3D cutscenes (video_set_dual_keep): each screen keeps the last picture engine A gave
 * it -- its 2D (the screen's last upload), its 3D (its own gpu3d target) and the composition's
 * settings -- and is drawn from them like a live screen, both screens the same way at every
 * toggle. Until 0.8.4 the screen engine A had left showed a copy of its picture made on the
 * GPU at each toggle: some 50 ms of GPU each at 4x (22 at 1x), the scene at 18 toggles a
 * second of the DS's 60 and the 3D held at 1.5x; and the screens went from live to copy and
 * back, the dialogue box shaking. */
typedef struct {
    int valid;
    GLuint tex3d;
    uint16_t bright, bldalpha, backdrop;
    float hofs;
    float hud; /* s_hud_scale for it: each screen its own (a widescreen top, a 4:3 bottom) */
} KeptScreen;
static KeptScreen s_keep[2];
static int s_keep_on;

void video_log_memory(void)
{
    LOG("video: free memory: video %u KB, RAM %u KB", (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024),
        (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024));
}

void video_set_dual_keep(int on)
{
    on = on != 0;
    if (on != s_keep_on)
        memset(s_keep, 0, sizeof(s_keep));
    s_keep_on = on;
}

void video_keep_screen(int screen, unsigned tex3d, uint16_t master_bright, int hofs,
                       uint16_t bldalpha, uint16_t backdrop)
{
    KeptScreen *k = &s_keep[screen & 1];
    k->valid = 1;
    k->tex3d = tex3d;
    k->bright = master_bright;
    k->hofs = (float)hofs / 256.0f;
    k->bldalpha = bldalpha;
    k->backdrop = backdrop;
    k->hud = s_hud_scale;
}

void video_keep_drop(int screen)
{
    s_keep[screen & 1].valid = 0;
}

int video_kept(int screen)
{
    return s_keep_on && s_keep[screen & 1].valid;
}

void video_set_3d(int screen, unsigned tex, uint16_t master_bright, int hofs, uint16_t bldalpha,
                  uint16_t backdrop)
{
    s_3d_bldalpha = bldalpha;
    s_3d_backdrop = backdrop;
    s_3d_hofs = (float)hofs / 256.0f;
    s_3d_screen = (s_compose && tex) ? screen : -1;
    s_3d_tex = tex;
    s_3d_bright = master_bright;
}

/* One pass of the composition shader over the NDC rectangle v (x, y, u, v per corner).
 * cap: 0 to the screen; 1 a capture pass (no master brightness, source B blended in).
 * filter: how tex2d is read: FILTER_TEXEL texel by texel, FILTER_LINEAR bilinear (a capture,
 * already at the 3D's resolution), FILTER_2D a DS screen, through config filter_2d. */
enum { FILTER_TEXEL, FILTER_LINEAR, FILTER_2D };

static void compose_pass(const float *v, GLuint tex2d, int flip2d, GLuint tex3d, uint16_t bright,
                         int cap, float hud, float alpha, int filter)
{
    const int linear = filter == FILTER_LINEAR;
    const int mode = (bright >> 14) & 3;
    int f = bright & 31;

    if (f > 16)
        f = 16;
    const ComposeProg *g = &s_progs[cap ? PROG_CAP
                                    : (s_panel[0] > 0.5f || s_panel[1] > 0.5f) ? PROG_PANEL
                                    : s_holes_on ? PROG_SCREEN_PRO
                                    : PROG_SCREEN];
/* a uniform the build leaves out (not used there) has no location */
#define SET(loc, call) do { if ((loc) >= 0) call; } while (0)
    glUseProgram(g->id);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D,
                  !cap ? s_clear_tex
                  : s_cap.srcb ? s_cap_srcb
                  : s_cap.srcb_bank >= 0 && s_bank_valid[s_cap.srcb_bank]
                      ? s_cap_tex[s_bank_slot[s_cap.srcb_bank]] : s_clear_tex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, tex3d ? tex3d : s_clear_tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex2d);
    /* a picture with 3D codes in its alpha is read texel by texel; a plain one smoothly */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    SET(g->c2d, glUniform1i(g->c2d, 0));
    SET(g->c3d, glUniform1i(g->c3d, 1));
    SET(g->prev, glUniform1i(g->prev, 2));
    SET(g->vs, glUniform4f(g->vs, flip2d ? 1.0f : 0.0f, hud, s_3d_hofs, 0.0f));
    SET(g->fx, glUniform4f(g->fx, cap ? 0.0f : (float)kh_config.screen_effect, hud, alpha,
                           (g == &s_progs[PROG_SCREEN] || g == &s_progs[PROG_SCREEN_PRO]) &&
                           tex3d && hud < 0.999f ? s_pause_dim : 0.0f));
    {
        int h;
        for (h = 0; h < VIDEO_HOLES; h++) {
            const float *r = s_holes[h];
            if (s_holes_on && h < VIDEO_HOLES)
                SET(g->hole[h], glUniform4f(g->hole[h], r[0], r[1], r[2], r[3]));
            else
                SET(g->hole[h], glUniform4f(g->hole[h], 2.0f, 2.0f, 2.0f, 2.0f));
        }
    }
    /* Vita pixels per DS pixel, from the quad's height */
    SET(g->filt, glUniform2f(g->filt, filter == FILTER_2D && !(video_gpu_test & 1)
                                          ? (float)kh_config.filter_2d : 0.0f,
                             fabsf(v[1] - v[9]) * (DISPLAY_H / 2.0f) / 192.0f));
    SET(g->panel, glUniform4f(g->panel, s_panel[0], s_panel[1], s_panel[2], s_panel[3]));
    SET(g->panel_rect, glUniform4f(g->panel_rect, s_panel_rect[0], s_panel_rect[1],
                                   s_panel_rect[2], s_panel_rect[3]));
    if (alpha < 0.999f || s_panel[1] > 0.5f || s_panel[0] > 2.5f) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }
    if (cap)
        SET(g->cap, glUniform4f(g->cap, s_cap.ka, s_cap.kb, s_cap.src3d ? 1.0f : 0.0f, 1.0f));
    else
        SET(g->cap, glUniform4f(g->cap, 1.0f, 0.0f, 0.0f, 0.0f));
    {
        float eva = (float)(s_3d_bldalpha & 31), evb = (float)((s_3d_bldalpha >> 8) & 31);
        const uint16_t bd = s_3d_backdrop;
        SET(g->blend, glUniform2f(g->blend, (eva > 16 ? 16 : eva) / 16.0f,
                                  (evb > 16 ? 16 : evb) / 16.0f));
        SET(g->backdrop, glUniform3f(g->backdrop, (float)(bd & 31) / 31.0f,
                                     (float)((bd >> 5) & 31) / 31.0f,
                                     (float)((bd >> 10) & 31) / 31.0f));
    }
    SET(g->bright, glUniform2f(g->bright, (!cap && (mode == 1 || mode == 2)) ? (float)mode : 0.0f,
                               (float)f / 16.0f));
#undef SET
    glBindBuffer(GL_ARRAY_BUFFER, s_compose_vbo);
    glBufferData(GL_ARRAY_BUFFER, 16 * sizeof(float), v, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glUseProgram(0);
    glDisable(GL_BLEND);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

static void screen_quad(int screen, float *v)
{
    const ScreenRect *r = &s_rect[screen];
    const float x0 = r->x / (DISPLAY_W / 2.0f) - 1.0f, x1 = (r->x + r->w) / (DISPLAY_W / 2.0f) - 1.0f;
    const float y0 = 1.0f - r->y / (DISPLAY_H / 2.0f), y1 = 1.0f - (r->y + r->h) / (DISPLAY_H / 2.0f);
    const float q[] = { x0, y0, 0, 0, x1, y0, 1, 0, x0, y1, 0, 1, x1, y1, 1, 1 };
    memcpy(v, q, sizeof(q));
}

static int s_scene, s_select, s_stretch_layout;
/* config single_screen in a scene (s_scene): the bottom screen while it shows something (a
 * scene of its own: Sora, a video), in the middle of the display over the widescreen top one,
 * 70 % of the display's height and half see-through; faded in and out over some 8 frames
 * (s_scene_level, 0 to 1). game.c says when. */
static int s_scene_bottom;
static float s_scene_level;
#define SCENE_BOTTOM_H (DISPLAY_H * 70 / 100)
#define SCENE_BOTTOM_OPACITY 0.5f

static float screen_alpha(int screen)
{
    if (screen == 1 && !s_stretch_layout && s_scene && !s_select)
        return SCENE_BOTTOM_OPACITY * s_scene_level;
    return screen == s_inset ? (float)kh_config.inset_opacity / 100.0f : 1.0f;
}

/* Per corner: the box the HUD fills there (x1 <= x0 means empty). */
static int s_hud_box[KH_FIELD_HUD_BOX_COUNT][4];

void video_set_hud_boxes(const int boxes[][4])
{
    memcpy(s_hud_box, boxes, sizeof(s_hud_box));
}

void video_set_hud_shrink(int on, int coliseum)
{
    s_hud_shrink = on != 0;
    s_hud_coliseum = coliseum != 0;
}

static int s_single;
static int s_wide_field;
static unsigned s_field_panel = VIDEO_FIELD_MODE_MASK;
static int s_field_panel_ready;
static unsigned s_field_touch;
static unsigned s_tab_request = VIDEO_FIELD_MODE_MASK;
static unsigned s_field_tab_mode = VIDEO_FIELD_MODE_MASK;
static GLuint s_field_tab_tex[2], s_tree_description_tex;
static int s_field_tab_native[2];
static int field_panel_bottom(void);

unsigned video_take_field_tab_request(void)
{
    return __atomic_exchange_n(&s_tab_request, VIDEO_FIELD_MODE_MASK, __ATOMIC_ACQ_REL);
}

static void publish_field_touch(void)
{
    const unsigned panel = s_field_panel_ready ||
                           (s_field_panel & VIDEO_FIELD_CONTENT_HIDDEN) ?
                           s_field_panel : VIDEO_FIELD_MODE_MASK;
    __atomic_store_n(&s_field_touch, panel, __ATOMIC_RELEASE);
}

static void draw_composed(int screen)
{
    float v[16];
    const float hud = s_hud_scale;
    const int edges = video_hud_edges();
    const int shrink = s_hud_shrink && (kh_config.hud_size < 100 || edges);
    screen_quad(screen, v);
    compose_pass(v, s_tex_cur(screen), 0, s_3d_tex, s_3d_bright, 0, hud, screen_alpha(screen),
                 FILTER_2D);
    if (shrink) {
        /* each block again, smaller, held to its corner of the screen */
        const ScreenRect *r = &s_rect[screen];
        int b;
        for (b = 0; b < KH_FIELD_HUD_BOX_COUNT; b++) {
            if (s_hud_coliseum && b != KH_HUD_COMMANDS && b != KH_HUD_PLAYER_HP)
                continue;
            const int *q = s_hud_coliseum ? kh_coliseum_hud_zone(b) : kh_field_hud_zone(b);
            const int *bx = s_hud_box[b];
            const float k = b == 1 ? 1.0f : (float)kh_config.hud_size / 100.0f;
            if ((b == 0 && s_hearts_moved) || bx[2] <= bx[0] || bx[3] <= bx[1])
                continue;
            /* the corner shrunk to its own edges, then only the box the HUD fills in it */
            /* at the edges, each corner moved out by the width the 3D has beside the 4:3 2D */
            const int right = b != KH_FIELD_HUD_COMBO_LIMIT && (b & 1);
            const float shift = edges ? (1.0f - hud) * 0.5f * r->w * (right ? 1.0f : -1.0f) : 0.0f;
            const float zx0 = r->x + (((float)q[0] / DS_SCREEN_W - 0.5f) * hud + 0.5f) * r->w + shift;
            const float zx1 = r->x + (((float)q[2] / DS_SCREEN_W - 0.5f) * hud + 0.5f) * r->w + shift;
            const float zy0 = r->y + (float)q[1] / DS_SCREEN_H * r->h;
            const float zy1 = r->y + (float)q[3] / DS_SCREEN_H * r->h;
            const float sx = (zx1 - zx0) / (q[2] - q[0]) * k, sy = (zy1 - zy0) / (q[3] - q[1]) * k;
            const float ox = right ? zx1 - (q[2] - q[0]) * sx : zx0;
            float oy = (b == 2 || b == 3) ? zy1 - (q[3] - q[1]) * sy : zy0;
            if ((b == KH_HUD_ITEM_NOTICE || b == KH_FIELD_HUD_TREE_NOTICE) && s_single) {
                const int panel_bottom = field_panel_bottom();
                if (panel_bottom && oy < panel_bottom + 8)
                    oy = panel_bottom + 8;
            }
            const float u0 = (float)bx[0] / DS_SCREEN_W, u1 = (float)bx[2] / DS_SCREEN_W;
            const float v0 = (float)bx[1] / DS_SCREEN_H, v1 = (float)bx[3] / DS_SCREEN_H;
            const float X0 = ox + (bx[0] - q[0]) * sx, X1 = ox + (bx[2] - q[0]) * sx;
            const float Y0 = oy + (bx[1] - q[1]) * sy, Y1 = oy + (bx[3] - q[1]) * sy;
            {
                const float x0 = X0 / (DISPLAY_W / 2.0f) - 1.0f, x1 = X1 / (DISPLAY_W / 2.0f) - 1.0f;
                const float y0 = 1.0f - Y0 / (DISPLAY_H / 2.0f), y1 = 1.0f - Y1 / (DISPLAY_H / 2.0f);
                const float vq[16] = { x0, y0, u0, v0, x1, y0, u1, v0,
                                       x0, y1, u0, v1, x1, y1, u1, v1 };
                s_panel[0] = 3.0f; /* the block's 2D pixels only */
                /* the same picture, its HUD codes only */
                compose_pass(vq, s_tex_cur(screen), 0, 0, s_3d_bright, 0, 1.0f,
                             screen_alpha(screen), FILTER_TEXEL);
                s_panel[0] = 0.0f;
            }
        }
    }
}

void video_set_hud_scale(float scale)
{
    s_hud_scale = scale;
}

void video_set_pause_dim(int paused, uint16_t bldcnt, uint16_t bldy)
{
    /* Mission and cutscene PauseMenu_Open select BG0 brightness decrease, 8/16.
     * Follow the actual registers so resume and scene transitions clear it. */
    const int strength = bldy & 31;
    s_pause_dim = paused && (bldcnt & 0xc1) == 0xc1 ?
                      (float)(strength > 16 ? 16 : strength) : 0.0f;
}

int video_hud_edges(void)
{
    return s_hud_scale < 0.999f;
}

static GLuint new_texture(int w, int h, GLint filter)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

static void init_field_panels(void)
{
    enum { W = 40, H = 16 };
    static const char *const labels[] = { "TREE", "MAP" };
    static const uint32_t description_color = 0xff201812u;
    uint32_t pixels[W * H];
    s_tree_description_tex = new_texture(1, 1, GL_NEAREST);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &description_color);
    for (unsigned tab = 0; tab < sizeof(labels) / sizeof(labels[0]); tab++) {
        const char *label = labels[tab];
        const int label_x = (W - (int)strlen(label) * 8) / 2;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                pixels[y * W + x] = (y == 0 || x == 0 || y == H - 1 || x == W - 1) ?
                                    0xffabc4ddu : 0xff2d1c16u;
        for (int i = 0; label[i]; i++) {
            const uint8_t *glyph = font8x8_basic[label[i] - ' '];
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                    if (glyph[y] & (1 << x))
                        pixels[(y + 4) * W + label_x + i * 8 + x] = 0xfff4f8ffu;
        }
        s_field_tab_tex[tab] = new_texture(W, H, GL_NEAREST);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
}

void video_set_native_field_tab(unsigned tab, const uint32_t *pixels)
{
    uint32_t rgba[VIDEO_FIELD_TAB_WIDTH * VIDEO_FIELD_TAB_HEIGHT];
    /* Match the alpha encoding of an isolated 2D layer in the panel shader. */
    for (unsigned i = 0; i < sizeof(rgba) / sizeof(rgba[0]); i++)
        rgba[i] = pixels[i] ? (pixels[i] & 0xffffffu) | 0xfe000000u : 0;
    glBindTexture(GL_TEXTURE_2D, s_field_tab_tex[tab]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VIDEO_FIELD_TAB_WIDTH, VIDEO_FIELD_TAB_HEIGHT,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    s_field_tab_native[tab] = 1;
}

/* a dual-3D scene running (video_set_capture_dual) */
static int s_cap_dual;

/* The copies' size, in quarters of the DS's: render_scale, but at most 2x in the dual-3D
 * scenes, where every toggle makes one (engine A's picture kept for its screen) and the 3D
 * itself runs at 1.5x to 2.5x (game.c dual_resolution). At 4x (1024x768) each copy cost the
 * GPU some 50 ms, the scene ran at 18 toggles a second of the DS's 60; at 1x, 22 ms and 40
 * toggles, as many as with no copy at all (0.8.4's tests). */
static int capture_quarters(void)
{
    const int q = kh_config.render_scale * 4;
    /* 2x, not 1.5x: a whole number of copy pixels to the DS pixel, the 2D (dialogue text) not
     * resampled unevenly */
    return s_cap_dual && q > 8 ? 8 : q;
}

void video_set_capture_dual(int dual)
{
    s_cap_dual = dual;
}

/* The copies in two sets, made once each and kept: render_scale's, and 2x for the dual-3D
 * fights (capture_quarters). 0.8.4 deleted and made the seven again (21 MB at 4x) at every such
 * fight's start and end. */
typedef struct {
    GLuint tex[7], fbo[7];
    int w, h, made;
} CapSet;
static CapSet s_capset[2];
static int s_capset_cur;

static void capset_make(CapSet *c, int q)
{
    int i;
    c->w = DS_SCREEN_W * q / 4;
    c->h = DS_SCREEN_H * q / 4;
    for (i = 0; i < 7; i++) {
        c->tex[i] = new_texture(c->w, c->h, GL_LINEAR);
        glGenFramebuffers(1, &c->fbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, c->fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex[i], 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    c->made = 1;
}

static void capset_use(int k)
{
    const CapSet *c = &s_capset[k];
    memcpy(s_cap_tex, c->tex, sizeof(s_cap_tex));
    memcpy(s_cap_fbo, c->fbo, sizeof(s_cap_fbo));
    s_cap_w = c->w;
    s_cap_h = c->h;
    s_capset_cur = k;
}

/* the set capture_quarters wants: 1 when smaller than render_scale's */
static int capset_wanted(int q)
{
    return q < kh_config.render_scale * 4 ? 1 : 0;
}

static void capture_targets(void)
{
    const int q = capture_quarters(), k = capset_wanted(q);
    capset_make(&s_capset[k], q);
    capset_use(k);
}

/* a dual-3D fight starting or ending (or render_scale changed): the other set of copies, every
 * one held dropped (a dual-3D scene drops its screen memories as it starts anyway) */
static void capture_check_size(void)
{
    const int q = capture_quarters(), k = capset_wanted(q);
    CapSet *c = &s_capset[k];
    int i;
    if (!s_cap_w || (k == s_capset_cur && c->w == DS_SCREEN_W * q / 4))
        return;
    if (c->made && c->w != DS_SCREEN_W * q / 4) {
        glDeleteFramebuffers(7, c->fbo);
        glDeleteTextures(7, c->tex);
        c->made = 0;
    }
    if (!c->made)
        capset_make(c, q);
    capset_use(k);
    for (i = 0; i < 6; i++)
        s_bank_valid[i] = 0;
    for (i = 0; i < 2; i++)
        s_show_bank[i] = -1;
    LOG("video: screen copies now %dx%d", s_cap_w, s_cap_h);
}

static void capture_init(void)
{
    static const uint32_t clear = 0;
    capture_targets();
    s_cap_gfx = new_texture(DS_SCREEN_W, DS_SCREEN_H, GL_NEAREST);
    s_cap_srcb = new_texture(DS_SCREEN_W, DS_SCREEN_H, GL_NEAREST);
    s_clear_tex = new_texture(1, 1, GL_NEAREST);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &clear);
}

void video_capture(const uint32_t *gfx, int src3d, unsigned tex3d, float ka, float kb,
                   const uint32_t *srcb, int srcb_bank, int dest)
{
    s_cap.dest = dest >= 0 && dest < 6 ? dest : (dest & 3);
    s_cap.srcb_bank = srcb_bank;
    s_cap.gfx = gfx;
    s_cap.src3d = src3d;
    s_cap.tex3d = tex3d;
    s_cap.ka = ka;
    s_cap.kb = kb;
    s_cap.srcb = srcb;
    s_cap.pending = 1;
}

int video_shown_bank(int screen)
{
    return s_show_bank[screen & 1];
}

static uint16_t s_memory_bright[2];

void video_forget_screen_memory(void)
{
    s_bank_valid[VIDEO_SCREEN_MEMORY] = s_bank_valid[VIDEO_SCREEN_MEMORY + 1] = 0;
}

int video_screen_memory_valid(int screen)
{
    return s_bank_valid[VIDEO_SCREEN_MEMORY + (screen & 1)];
}

void video_screen_memory_bright(int screen, uint16_t master_bright)
{
    s_memory_bright[screen & 1] = master_bright;
}

void video_show_capture(int screen, int bank, uint16_t master_bright)
{
    if (bank >= VIDEO_SCREEN_MEMORY && bank < VIDEO_SCREEN_MEMORY + 2)
        master_bright = s_memory_bright[bank - VIDEO_SCREEN_MEMORY];
    s_show_bank[screen & 1] = bank >= 0 && bank < 6 && s_bank_valid[bank] ? bank : -1;
    s_show_bright[screen & 1] = master_bright;
}

static void run_capture(void)
{
    static const float full[] = { -1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1, 1, -1, 1, 1 };
    const int next = s_spare_slot;
    s_cap.pending = 0;
    if (!s_compose)
        return;
    if (s_cap.gfx) {
        glBindTexture(GL_TEXTURE_2D, s_cap_gfx);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, DS_SCREEN_W, DS_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE,
                        s_cap.gfx);
    }
    if (s_cap.srcb) {
        glBindTexture(GL_TEXTURE_2D, s_cap_srcb);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, DS_SCREEN_W, DS_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE,
                        s_cap.srcb);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_cap_fbo[next]);
    glViewport(0, 0, s_cap_w, s_cap_h);
    compose_pass(full, s_cap.gfx ? s_cap_gfx : s_clear_tex, 0, s_cap.tex3d, 0, 1, 1.0f, 1.0f,
                 FILTER_TEXEL);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    /* the spare now holds the bank's capture: trade the two */
    s_spare_slot = s_bank_slot[s_cap.dest];
    s_bank_slot[s_cap.dest] = next;
    s_bank_valid[s_cap.dest] = 1;
}

/* The small screen: 4:3, inset_width wide, in the corner config inset_corner names. */
/* Experimental single screen (config single_screen, game.c decides when): the top screen alone
 * over the display, and the config's panels -- rectangles of the bottom screen -- over it. */
static int s_title_mode, s_title_screen, s_title_sprites;
static unsigned s_title_menu_state;
static GLuint s_title_marker[2], s_title_labels[4];
enum { TITLE_LABEL_W = 160, TITLE_LABEL_H = 10 };
static uint16_t s_title_brightness;
static int s_start_layout;
static int s_movie_screen = -1;
static int s_movie_input_screen = -1;
static const ScreenRect movie_rect = { 0, 0, DISPLAY_W, DISPLAY_H };
static unsigned s_start_selection;
static int s_status_view;
static int s_status_column_touch;
enum { START_INPUT_LAYOUT_MASK = 255, START_INPUT_STATUS_TOUCH = 256, START_INPUT_STATUS_VIEW_SHIFT = 9 };
static int s_start_input_layout;
static int s_start_row;
/* config single_screen out of the field's action (game.c decides when): a scene whose bottom
 * screen stays black (a dialogue) with the top screen alone over the display (s_scene), and
 * the world / mission selection with the top screen over the display and the bottom one (the
 * list) beside the world, on the right (s_select) */
/* (s_scene, s_select, s_scene_bottom, s_scene_level: declared above screen_alpha) */
#define SELECT_W 320
#define SELECT_H 240
#define SELECT_MARGIN 16
static GLuint s_menubg_tex, s_menu_logo_tex;
static int s_menu_logo_w, s_menu_logo_h, s_menubg_tried;
/* the bottom screen is all black (the field's conversations): as the small screen, not shown */
static int s_inset_blank;
static int s_tutorial; /* the bottom screen holds a tutorial page: shown whole, in the middle */
/* the tutorial page: the whole bottom screen, two Vita pixels per DS pixel, centred */
static const int s_tutorial_panel[KH_PANEL_FIELDS] = { 0, 0, 256, 192, KH_PANEL_TOP_CENTER, 0, 80,
                                                       200, KH_STYLE_PLAIN, 12, 0 };
static float s_panel_vis[KH_PANELS] = { 1, 1, 1, 1 }; /* 0 hidden .. 1 shown (autohide panels) */

void video_set_tutorial(int on)
{
    s_tutorial = on != 0;
}

void video_set_panel_visibility(int i, float vis)
{
    if (i >= 0 && i < KH_PANELS)
        s_panel_vis[i] = vis < 0 ? 0 : vis > 1 ? 1 : vis;
}

static ScreenRect panel_rect(const int *p);
static int piece_map(int px, int py, int *x, int *y);

/* panels placed by the single screen's field HUD (video_set_panel_place): w 0 none */
static ScreenRect s_panel_place[KH_PANELS];

void video_set_panel_place(int i, const ScreenRect *r)
{
    if (i < 0 || i >= KH_PANELS)
        return;
    if (r)
        s_panel_place[i] = *r;
    else
        s_panel_place[i].w = s_panel_place[i].h = 0;
}

/* where panel i is now: an autohide one slides in from the edge it is anchored to */
static ScreenRect panel_rect_now(int i)
{
    const int *p = kh_config.panel[i];
    ScreenRect r = s_panel_place[i].w > 0 && s_panel_place[i].h > 0 ? s_panel_place[i] : panel_rect(p);
    if (p[KH_PANEL_AUTOHIDE]) {
        const float t = s_panel_vis[i], e = t * t * (3.0f - 2.0f * t); /* eased */
        const int bottom = p[KH_PANEL_ANCHOR] == KH_PANEL_BOTTOM_LEFT ||
                           p[KH_PANEL_ANCHOR] == KH_PANEL_BOTTOM_RIGHT ||
                           p[KH_PANEL_ANCHOR] == KH_PANEL_BOTTOM_CENTER;
        const int away = bottom ? DISPLAY_H - r.y : r.y + r.h;
        r.y += (int)((1.0f - e) * (float)away) * (bottom ? 1 : -1);
        if (t <= 0.0f)
            r.w = r.h = 0;
    }
    return r;
}

static ScreenRect panel_rect(const int *p)
{
    /* the panels always on screen (the map, the target) follow config hud_size, as the HUD */
    const int hud = p != s_tutorial_panel && (p[KH_PANEL_AUTOHIDE] == KH_SHOW_ALWAYS ||
                                              p[KH_PANEL_AUTOHIDE] == KH_SHOW_ON_RED)
                        ? kh_config.hud_size : 100;
    const int w = p[KH_PANEL_SW] * p[KH_PANEL_SCALE] / 100 * hud / 100;
    const int h = p[KH_PANEL_SH] * p[KH_PANEL_SCALE] / 100 * hud / 100;
    const int dx = p[KH_PANEL_DX] * hud / 100, dy = p[KH_PANEL_DY];
    switch (p[KH_PANEL_ANCHOR]) {
    case KH_PANEL_TOP_RIGHT: return (ScreenRect){ DISPLAY_W - w - dx, dy, w, h };
    case KH_PANEL_BOTTOM_LEFT: return (ScreenRect){ dx, DISPLAY_H - h - dy, w, h };
    case KH_PANEL_BOTTOM_RIGHT: return (ScreenRect){ DISPLAY_W - w - dx, DISPLAY_H - h - dy, w, h };
    case KH_PANEL_TOP_CENTER: return (ScreenRect){ (DISPLAY_W - w) / 2 + dx, dy, w, h };
    case KH_PANEL_BOTTOM_CENTER: return (ScreenRect){ (DISPLAY_W - w) / 2 + dx, DISPLAY_H - h - dy, w, h };
    default: return (ScreenRect){ dx, dy, w, h };
    }
}

static ScreenRect inset_rect(void)
{
    const int w = kh_config.inset_width, h = s_stretch_layout ? w * 9 / 16 : w * 3 / 4;
    const int margin = 4;
    const int right = !(kh_config.inset_corner & 1), bottom = kh_config.inset_corner >= 2;
    return (ScreenRect){ right ? DISPLAY_W - w - margin : margin,
                         bottom ? DISPLAY_H - h - margin : margin, w, h };
}

static void compute_layout(void)
{
    switch (s_layout) {
    case LAYOUT_TOP_MAIN:
        /* the top screen over the whole display (16:9), or in its own 4:3 (config aspect),
         * the touch screen small */
        s_rect[0] = !s_wide_field && !s_stretch_layout && kh_config.aspect == KH_ASPECT_4_3
                        ? (ScreenRect){ (DISPLAY_W - 725) / 2, 0, 725, 544 }
                        : (ScreenRect){ 0, 0, DISPLAY_W, DISPLAY_H };
        s_rect[1] = inset_rect();
        s_inset = 1;
        break;
    case LAYOUT_BOTTOM_MAIN:
        /* the touch screen large in its own 4:3, the top screen small */
        s_rect[1] = s_stretch_layout ? (ScreenRect){ 0, 0, DISPLAY_W, DISPLAY_H }
                                     : (ScreenRect){ (DISPLAY_W - 725) / 2, 0, 725, 544 };
        s_rect[0] = inset_rect();
        s_inset = 0;
        break;
    case LAYOUT_LEFT_TOP:
    case LAYOUT_LEFT_BOTTOM: {
        /* one screen 4:3 on the left, the display's height (725x544); the other in the strip
         * beside it (235 wide), as wide as it fits, in its middle */
        const int big = s_layout == LAYOUT_LEFT_TOP ? 0 : 1, sw = DISPLAY_W - 725 - 8;
        const int sh = sw * 3 / 4;
        const int big_h = s_stretch_layout ? 725 * 9 / 16 : DISPLAY_H;
        const int small_h = s_stretch_layout ? sw * 9 / 16 : sh;
        s_rect[big] = (ScreenRect){ 0, (DISPLAY_H - big_h) / 2, 725, big_h };
        s_rect[!big] = (ScreenRect){ 725 + 4, (DISPLAY_H - small_h) / 2, sw, small_h };
        s_inset = !big;
        break;
    }
    default: {
        const int height = s_stretch_layout ? 270 : 360;
        s_rect[0] = (ScreenRect){ 0, (DISPLAY_H - height) / 2, DISPLAY_W / 2, height };
        s_rect[1] = (ScreenRect){ DISPLAY_W / 2, (DISPLAY_H - height) / 2, DISPLAY_W / 2, height };
        s_inset = -1;
        break;
    }
    }
    if (s_single) {
        const int height = DISPLAY_W * 9 / 16;
        s_rect[0] = (ScreenRect){ 0, (DISPLAY_H - height) / 2, DISPLAY_W, height };
        s_rect[1] = (ScreenRect){ 0, 0, 0, 0 };
        s_inset = -1;
    } else if (s_wide_field) {
        /* Widen only the game's 3D pane in the user's two-screen arrangement. */
        ScreenRect *r = &s_rect[0];
        const int width = r->w / 16 * 16;
        const int height = width * 9 / 16;
        if (s_inset == 0) {
            if (!(kh_config.inset_corner & 1))
                r->x += r->w - width;
            if (kh_config.inset_corner >= 2)
                r->y += r->h - height;
        } else {
            r->x += (r->w - width) / 2;
            r->y += (r->h - height) / 2;
        }
        r->w = width;
        r->h = height;
    } else if (!s_stretch_layout && (s_scene || s_select)) {
        /* the top screen as in the top-main layout; the bottom one only through its panels
         * (s_single), not at all (s_scene), or as the list beside the world (s_select) */
        s_rect[0] = !s_single && kh_config.aspect == KH_ASPECT_4_3
                        ? (ScreenRect){ (DISPLAY_W - 725) / 2, 0, 725, 544 }
                        : (ScreenRect){ 0, 0, DISPLAY_W, DISPLAY_H };
        s_rect[1] = s_single ? (ScreenRect){ 0, 0, DISPLAY_W, DISPLAY_H }
                    : s_select ? (ScreenRect){ DISPLAY_W - SELECT_W - SELECT_MARGIN,
                                               (DISPLAY_H - SELECT_H) / 2, SELECT_W, SELECT_H }
                    : (s_scene_bottom || s_scene_level > 0.0f)
                        ? (ScreenRect){ (DISPLAY_W - SCENE_BOTTOM_H * 4 / 3) / 2,
                                        (DISPLAY_H - SCENE_BOTTOM_H) / 2, SCENE_BOTTOM_H * 4 / 3,
                                        SCENE_BOTTOM_H }
                        : (ScreenRect){ 0, 0, 0, 0 };
        s_inset = -1;
    }
}

void video_set_scene_bottom(int on)
{
    on = on != 0;
    if (on == s_scene_bottom)
        return;
    s_scene_bottom = on;
    LOG("video: single screen scene, the bottom screen %s", on ? "over it" : "gone");
    compute_layout();
}

/* s_scene_level a step towards s_scene_bottom, once a display frame */
static void scene_bottom_step(void)
{
    const float target = s_scene && s_scene_bottom ? 1.0f : 0.0f;
    const float was = s_scene_level;
    if (s_scene_level < target)
        s_scene_level = s_scene_level + 0.125f > target ? target : s_scene_level + 0.125f;
    else if (s_scene_level > target)
        s_scene_level = s_scene_level - 0.125f < target ? target : s_scene_level - 0.125f;
    if (was > 0.0f && s_scene_level <= 0.0f)
        compute_layout(); /* faded out: its rectangle goes */
}

void video_set_single_scene(int on)
{
    on = 0; /* Re:coded always keeps both DS screens. */
    on = on != 0;
    if (on == s_scene)
        return;
    s_scene = on;
    LOG("video: single screen, %s", on ? "a scene: its top screen over the display"
                                       : "the scene's own layout back");
    compute_layout();
}

void video_set_single_select(int on)
{
    on = 0; /* Re:coded always keeps both DS screens. */
    on = on != 0;
    if (on == s_select)
        return;
    s_select = on;
    LOG("video: single screen, %s", on ? "the world over the display, the list beside it"
                                       : "the selection over");
    compute_layout();
}

void video_set_title_marker(const uint32_t *pixels)
{
    uint32_t neutral[VIDEO_TITLE_MARKER_SIZE * VIDEO_TITLE_MARKER_SIZE];
    for (unsigned i = 0; i < sizeof(neutral) / sizeof(neutral[0]); i++) {
        const unsigned rgba = pixels[i];
        const unsigned shade = ((rgba & 255u) + ((rgba >> 8) & 255u) + ((rgba >> 16) & 255u)) / 3;
        neutral[i] = (rgba & 0xff000000u) | shade * 0x010101u;
    }
    for (int active = 0; active < 2; active++) {
        s_title_marker[active] = new_texture(VIDEO_TITLE_MARKER_SIZE, VIDEO_TITLE_MARKER_SIZE, GL_NEAREST);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, VIDEO_TITLE_MARKER_SIZE, VIDEO_TITLE_MARKER_SIZE,
                        GL_RGBA, GL_UNSIGNED_BYTE, active ? pixels : neutral);
    }
}

static void init_title_labels(void)
{
    static const char *const localized[5][4] = {
        { "NEW GAME", "CONTINUE", "AVATAR MENU", "THEATER" },
        { "NOUVELLE PARTIE", "CHARGER UNE PARTIE", "MENU AVATAR", "FILMS" },
        { "NEUES SPIEL", "LADEN", "AVATAR-MENU", "KINO" },
        { "NUOVO GIOCO", "CARICA I DATI", "MENU AVATAR", "RASSEGNA" },
        { "NUEVA PARTIDA", "CARGAR", "MENU AVATAR", "REPRODUCTOR" },
    };
    const int locale = kh_config.language >= 1 && kh_config.language <= 5 ? kh_config.language - 1 : 0;
    for (int row = 0; row < 4; row++) {
        uint32_t pixels[TITLE_LABEL_W * TITLE_LABEL_H] = { 0 };
        const char *text = localized[locale][row];
        for (int i = 0; text[i]; i++) {
            const uint8_t *glyph = font8x8_basic[(unsigned char)text[i] - ' '];
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                    if (glyph[y] & (1u << x)) {
                        pixels[(y + 1) * TITLE_LABEL_W + i * 8 + x + 1] = 0xd0202730u;
                        pixels[y * TITLE_LABEL_W + i * 8 + x] = 0xfff9fbffu;
                    }
        }
        s_title_labels[row] = new_texture(TITLE_LABEL_W, TITLE_LABEL_H, GL_NEAREST);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, TITLE_LABEL_W, TITLE_LABEL_H,
                        GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
}

int video_set_title_display(int mode, int screen, uint16_t brightness, unsigned menu_state)
{
    if (mode == VIDEO_TITLE_MENU && !s_menubg_tried) {
        s_menubg_tried = 1;
        init_title_labels();
        uint32_t *bg = menubg_load(DISPLAY_W, DISPLAY_H);
        if (bg) {
            s_menubg_tex = new_texture(DISPLAY_W, DISPLAY_H, GL_LINEAR);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, DISPLAY_W, DISPLAY_H, GL_RGBA, GL_UNSIGNED_BYTE, bg);
            free(bg);
        }
        uint8_t *logo = menu_logo_load(&s_menu_logo_w, &s_menu_logo_h);
        if (logo) {
            s_menu_logo_tex = new_texture(s_menu_logo_w, s_menu_logo_h, GL_LINEAR);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s_menu_logo_w, s_menu_logo_h, GL_RGBA,
                            GL_UNSIGNED_BYTE, logo);
            free(logo);
        }
    }
    s_title_mode = s_compose ? mode : VIDEO_TITLE_OFF;
    s_title_screen = screen;
    s_title_brightness = brightness;
    s_title_menu_state = menu_state;
    s_title_sprites = s_title_mode == VIDEO_TITLE_MENU && s_menubg_tex && s_menu_logo_tex &&
                      s_progs[PROG_PANEL].id;
    return s_title_sprites;
}

void video_set_single_screen(int on)
{
    static int last_requested = -1;
    on = on != 0;
    if (on == s_single && last_requested == kh_config.single_screen)
        return;
    last_requested = kh_config.single_screen;
    __atomic_store_n(&s_single, on, __ATOMIC_RELEASE);
    compute_layout();
    LOG("video: one-screen active=%d requested=%s top=%dx%d layout=%d scale=%d filter2d=%d hud=%d/%d",
        s_single, config_single_screen_name(kh_config.single_screen), s_rect[0].w, s_rect[0].h, s_layout,
        kh_config.render_scale, kh_config.filter_2d, kh_config.hud, kh_config.hud_size);
}

void video_set_field_display(int widescreen, int single, int stretch, unsigned panel)
{
    if (widescreen != s_wide_field || stretch != s_stretch_layout) {
        if (single && stretch)
            LOG("video: single-screen scene, stretched native picture");
        s_wide_field = widescreen;
        s_stretch_layout = stretch;
        compute_layout();
    }
    if (panel != s_field_panel || !single || stretch)
        s_field_panel_ready = 0;
    s_field_panel = panel;
    const unsigned mode = panel & VIDEO_FIELD_MODE_MASK;
    if (!single || stretch || (panel & VIDEO_FIELD_PANEL_HIDDEN))
        s_field_tab_mode = VIDEO_FIELD_MODE_MASK;
    else if (mode <= VIDEO_FIELD_TREE)
        s_field_tab_mode = mode;
    publish_field_touch();
    video_set_single_screen(single);
}

int video_single_screen(void)
{
    return __atomic_load_n(&s_single, __ATOMIC_ACQUIRE);
}

int video_single_scene(void)
{
    return s_scene;
}

void video_relayout(void)
{
    video_set_layout(video_layout());
}

float video_screen_aspect(int screen)
{
    const ScreenRect *r = &s_rect[screen & 1];
    return r->h ? (float)r->w / (float)r->h : 4.0f / 3.0f;
}

int video_inset_screen(void)
{
    return s_inset;
}

void video_swap_screens(void)
{
    const ScreenLayout l = video_layout();
    video_set_layout(l == LAYOUT_LEFT_TOP      ? LAYOUT_LEFT_BOTTOM
                     : l == LAYOUT_LEFT_BOTTOM ? LAYOUT_LEFT_TOP
                     : l == LAYOUT_TOP_MAIN    ? LAYOUT_BOTTOM_MAIN
                                               : LAYOUT_TOP_MAIN);
}

void video_set_inset_blank(int blank)
{
    s_inset_blank = blank != 0;
}

int video_map_top(int px, int py, int *x, int *y)
{
    const ScreenRect *r = &s_rect[0];
    float u;
    if (!r->w || !r->h || px < r->x || px >= r->x + r->w || py < r->y || py >= r->y + r->h)
        return 0;
    if (s_inset == 0 && video_on_inset(px, py))
        return 0;
    /* the 2D kept 4:3 in the middle of a wide 3D (config hud); with the HUD's corners at the
     * edges (config hud 2, while they are drawn there), each half of the display reads the 4:3
     * picture held to its own edge */
    u = ((float)(px - r->x) / (float)r->w - 0.5f) / s_hud_scale + 0.5f;
    if (s_hud_shrink && video_hud_edges()) {
        const float f = (float)(px - r->x) / (float)r->w;
        u = f < 0.5f ? f / s_hud_scale : 1.0f - (1.0f - f) / s_hud_scale;
    }
    if (u < 0.0f || u >= 1.0f)
        return 0;
    *x = (int)(u * DS_SCREEN_W);
    *y = (py - r->y) * DS_SCREEN_H / r->h;
    return 1;
}

int video_on_inset(int px, int py)
{
    const ScreenRect *r;
    if (__atomic_load_n(&s_movie_input_screen, __ATOMIC_ACQUIRE) >= 0)
        return 0;
    if (s_inset < 0 || s_pending >= 0 || (s_inset == 1 && s_inset_blank))
        return 0;
    r = &s_rect[s_inset];
    return px >= r->x && px < r->x + r->w && py >= r->y && py < r->y + r->h;
}

/* Maps and the interactive Tree share the upper-left anchor in One Screen. */
/* The sector's FLOOR/ENEMIES header is shorter than the normal map's
 * LOCATION header. Both frames end just above INFORMATION. */
static const ScreenRect s_map_src = { 3, 28, 250, 128 };
static const ScreenRect s_board_src = { 3, 20, 250, 136 };
static const ScreenRect s_tree_src = { 0, 16, DS_SCREEN_W, DS_SCREEN_H - 16 };
/* The native tab's open end meets the edge of the display. */
static const ScreenRect s_toggle_dst = { DISPLAY_W - 80, 76, 80, 35 };

static ScreenRect field_panel_rect(ScreenRect src, int scale)
{
    const int w = src.w * scale / 100, h = src.h * scale / 100;
    return (ScreenRect){ 8, 82, w, h };
}

static ScreenRect field_tree_rect(void)
{
    return field_panel_rect(s_tree_src, kh_config.one_screen_tree_size);
}

static ScreenRect active_field_panel_source(void)
{
    if (!s_field_panel_ready || (s_field_panel & VIDEO_FIELD_CONTENT_HIDDEN))
        return (ScreenRect){ 0, 0, 0, 0 };
    const unsigned mode = s_field_panel & VIDEO_FIELD_MODE_MASK;
    if (mode == VIDEO_FIELD_TREE)
        return s_tree_src;
    if (s_field_panel & VIDEO_FIELD_MAP_VISIBLE)
        return mode == VIDEO_FIELD_BOARD ? s_board_src : s_map_src;
    return (ScreenRect){ 0, 0, 0, 0 };
}

static ScreenRect active_field_panel_rect(ScreenRect src)
{
    return (s_field_panel & VIDEO_FIELD_MODE_MASK) == VIDEO_FIELD_TREE ?
           field_tree_rect() : field_panel_rect(src, kh_config.one_screen_map_size);
}

static int field_panel_bottom(void)
{
    const ScreenRect src = active_field_panel_source();
    if (!src.h)
        return 0;
    const ScreenRect dst = active_field_panel_rect(src);
    return dst.y + dst.h;
}

static int in_rect(ScreenRect r, int x, int y)
{
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

int video_map_field_touch(int px, int py, int first, int *x, int *y)
{
    static int gesture;
    static unsigned gesture_panel;
    static ScreenRect tree;
    const unsigned panel = __atomic_load_n(&s_field_touch, __ATOMIC_ACQUIRE);
    const unsigned mode = panel & VIDEO_FIELD_MODE_MASK;
    if (first) {
        gesture = 0;
        gesture_panel = panel;
        if (mode <= VIDEO_FIELD_TREE && in_rect(s_toggle_dst, px, py)) {
            __atomic_store_n(&s_tab_request, mode, __ATOMIC_RELEASE);
        } else if (mode == VIDEO_FIELD_TREE && !(panel & VIDEO_FIELD_CONTENT_HIDDEN)) {
            tree = field_tree_rect();
            gesture = in_rect(tree, px, py);
        }
    }
    if (panel != gesture_panel) {
        gesture = 0;
        return 0;
    }
    if (gesture == 1) {
        const int u = px - tree.x, v = py - tree.y;
        const int dx = u < 0 ? 0 : u >= tree.w ? tree.w - 1 : u;
        const int dy = v < 0 ? 0 : v >= tree.h ? tree.h - 1 : v;
        *x = s_tree_src.x + dx * s_tree_src.w / tree.w;
        *y = s_tree_src.y + dy * s_tree_src.h / tree.h;
        return 1;
    }
    return 0;
}

void video_set_start_layout(int layout, unsigned selection, int status_view, int status_touch)
{
    s_start_layout = layout;
    s_start_selection = selection;
    s_status_view = status_view;
    s_status_column_touch = status_touch;
}

void video_set_movie_screen(int screen)
{
    s_movie_screen = screen;
}

int video_start_layout_active(void)
{
    return __atomic_load_n(&s_start_input_layout, __ATOMIC_ACQUIRE) & START_INPUT_LAYOUT_MASK;
}

int video_take_start_row(void)
{
    return __atomic_exchange_n(&s_start_row, 0, __ATOMIC_ACQ_REL);
}

static const StartRegion *status_touch_region(int view, int px, int py)
{
    if (view == VIDEO_STATUS_FULL)
        return &full_menu_status;
    if (view == VIDEO_STATUS_COMMANDS || view == VIDEO_STATUS_OVERCLOCKS) {
        if (start_region_contains(&matrix_status_body[view], px, py))
            return &matrix_status_body[view];
        if (start_region_contains(&status_widgets[STATUS_FOOTER], px, py))
            return &status_widgets[STATUS_FOOTER];
    }
    return &status_widgets[STATUS_HEADING];
}

int video_map_start_touch(int px, int py, int first, int *x, int *y)
{
    static int gesture_layout;
    static const StartRegion *gesture_region;
    const int input_layout = __atomic_load_n(&s_start_input_layout, __ATOMIC_ACQUIRE);
    const int layout = input_layout & START_INPUT_LAYOUT_MASK;
    if (first) {
        gesture_layout = input_layout;
        gesture_region = NULL;
        const StartRegion *menu_touch = NULL;
        if (video_start_has_status_column(layout)) {
            if (input_layout & START_INPUT_STATUS_TOUCH)
                menu_touch = status_touch_region(input_layout >> START_INPUT_STATUS_VIEW_SHIFT, px, py);
            else
                menu_touch = layout == VIDEO_START_MATRIX_COLUMN ? &wide_matrix_content : &wide_status_content;
        } else if (layout == VIDEO_START_MATRIX) {
            menu_touch = &matrix_regions[1];
        } else if (layout == VIDEO_START_BOSS_REWARD) {
            if (!(input_layout & START_INPUT_STATUS_TOUCH))
                menu_touch = &boss_reward;
        } else if (layout == VIDEO_START_SECTOR_REWARDS) {
            menu_touch = input_layout & START_INPUT_STATUS_TOUCH ? &sector_rewards_map : &wide_menu_content;
        } else if (layout == VIDEO_START_SHOP) {
            if (input_layout & START_INPUT_STATUS_TOUCH) {
                for (unsigned i = 0; i < sizeof(shop_widgets) / sizeof(shop_widgets[0]); i++) {
                    if (start_region_contains(&shop_widgets[i], px, py)) {
                        menu_touch = &shop_widgets[i];
                        break;
                    }
                }
            } else {
                menu_touch = &wide_menu_content;
            }
        }
        if (menu_touch && start_region_contains(menu_touch, px, py))
            gesture_region = menu_touch;
        if (layout == VIDEO_START_ROOT) {
            for (int region = START_TABS; region <= START_STATUS; region++)
                if (start_region_contains(&start_regions[region], px, py)) {
                    gesture_region = &start_regions[region];
                    break;
                }
        }
        if (layout == VIDEO_START_ROOT && start_region_contains(&start_regions[START_OPTIONS], px, py)) {
            start_region_touch(&start_regions[START_OPTIONS], px, py, x, y);
            __atomic_store_n(&s_start_row, (*y - 24) / 16 + 1, __ATOMIC_RELEASE);
        }
    }
    if (input_layout != gesture_layout)
        gesture_region = NULL;
    if (!gesture_region)
        return 0;
    start_region_touch(gesture_region, px, py, x, y);
    return 1;
}

int video_map_touch(int px, int py, int *x, int *y)
{
    const int movie_screen = __atomic_load_n(&s_movie_input_screen, __ATOMIC_ACQUIRE);
    const ScreenRect *r = movie_screen == 1 ? &movie_rect : &s_rect[1];
    if (movie_screen == 0 || s_single)
        return 0; /* field gestures use video_map_field_touch */
    if (movie_screen < 0 && s_inset >= 0 && video_on_inset(px, py))
        return 0; /* the small screen is a button (it swaps the screens), not the DS's */
    if (px < r->x || px >= r->x + r->w || py < r->y || py >= r->y + r->h)
        return 0;
    *x = (px - r->x) * DS_SCREEN_W / r->w;
    *y = (py - r->y) * DS_SCREEN_H / r->h;
    return 1;
}

static void draw_overlay_texture(GLuint texture, const float v[16], float opacity);

static void draw_movie_subtitles(const MovieSubtitles *subtitles, uint64_t time_ms)
{
    if (!subtitles->texture)
        return;

    /* The extractor encodes at 30000/1001 fps. Count frames from the uncut movie's start. */
    const uint64_t frame = ((time_ms + subtitles->start_ms) * subtitles->rate + 500) / 1001;
    const float sx = 2.0f / subtitles->picture_w, sy = 2.0f / subtitles->picture_h;
    const float su = 1.0f / subtitles->atlas_w, sv = 1.0f / subtitles->atlas_h;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (size_t i = 0; i < subtitles->count; ++i) {
        const MovieSubtitleLine *line = &subtitles->lines[i];
        if (frame < (uint64_t)line->first || frame >= (uint64_t)line->end ||
            line->u > subtitles->atlas_w - line->w || line->v > subtitles->atlas_h - line->h)
            continue;
        const float x0 = line->x * sx - 1.0f, x1 = x0 + line->w * sx;
        const float y0 = 1.0f - line->y * sy, y1 = y0 - line->h * sy;
        const float u0 = line->u * su, u1 = (line->u + line->w) * su;
        const float v0 = line->v * sv, v1 = (line->v + line->h) * sv;
        const float quad[] = { x0, y0, u0, v0, x1, y0, u1, v0, x0, y1, u0, v1, x1, y1, u1, v1 };
        const int elapsed = (int)frame - line->first;
        const int remaining = line->end - (int)frame;
        float opacity = 1.0f;
        if (elapsed < line->fade_in)
            opacity = (elapsed + 1.0f) / (line->fade_in + 1.0f);
        if (remaining <= line->fade_out)
            opacity = fminf(opacity, remaining / (line->fade_out + 1.0f));
        draw_overlay_texture(subtitles->texture, quad, opacity);
    }
    glDisable(GL_BLEND);
}

void video_draw_movie(const void *pixels, unsigned width, unsigned height,
                      const MovieSubtitles *subtitles, uint64_t time_ms)
{
    enum { MOVIE_TEXTURES = 5 };
    static GLuint textures[MOVIE_TEXTURES];
    static unsigned slot;
    const float quad[16] = { -1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1, 1, -1, 1, 1 };
    glViewport(0, 0, DISPLAY_W, DISPLAY_H);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (pixels && s_overlay_prog) {
        if (!textures[0]) {
            glGenTextures(MOVIE_TEXTURES, textures);
            for (unsigned i = 0; i < MOVIE_TEXTURES; ++i) {
                glBindTexture(GL_TEXTURE_2D, textures[i]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            }
        }
        const GLuint tex = textures[slot++ % MOVIE_TEXTURES];
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        SceGxmTexture *gxm = vglGetGxmTexture(GL_TEXTURE_2D);
        if (gxm && sceGxmTextureInitLinear(gxm, pixels, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1,
                                           width, height, 0) >= 0) {
            sceGxmTextureSetMinFilter(gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
            draw_overlay_texture(tex, quad, 1.0f);
            draw_movie_subtitles(subtitles, time_ms);
        }
    }
    vglSwapBuffers(GL_FALSE);
}

static void draw_overlay_texture(GLuint texture, const float v[16], float opacity)
{
    glBindTexture(GL_TEXTURE_2D, texture);
    glUseProgram(s_overlay_prog);
    if (opacity != 1.0f)
        glUniform1f(s_overlay_opacity, opacity);
    glBindBuffer(GL_ARRAY_BUFFER, s_compose_vbo);
    glBufferData(GL_ARRAY_BUFFER, 16 * sizeof(float), v, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (opacity != 1.0f)
        glUniform1f(s_overlay_opacity, 1.0f);
    glUseProgram(0);
}

void video_init(void)
{
    int i;

    /* A GPU pool > 0 is required; vitaGL's defaults for the rest. */
    {
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        /* the shader compiler's O3 and fast maths (not its lower precision: the 3D's texture
         * coordinates need all of theirs); the cache's names change with it (source_hash) */
        vglSetupRuntimeShaderCompiler(SHARK_OPT_FAST, 1, 0, 0);
        SceIoStat movie_dir;
        const int movie_reserve = sceIoGetstat(KH_MOVIE_DIR, &movie_dir) >= 0 &&
                                  SCE_S_ISDIR(movie_dir.st_mode) ? 24 * 1024 * 1024 : 0;
        /* AvPlayer requests separate physically contiguous blocks for its frames. */
        vglInitWithCustomThreshold(0, DISPLAY_W, DISPLAY_H, 16 * 1024 * 1024, 0,
                                   movie_reserve, 0x8c6000, SCE_GXM_MULTISAMPLE_NONE);
        LOG("video: vitaGL initialised in %u ms",
            (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
        if (movie_reserve) {
            SceKernelFreeMemorySizeInfo memory = { .size = sizeof(memory) };
            if (sceKernelGetFreeMemorySize(&memory) >= 0)
                LOG("movie: %u KiB of contiguous memory free after vitaGL initialization",
                    (unsigned)(memory.size_phycont >> 10));
        }
    }

    for (i = 0; i < 2 * TEX_RING; i++) {
        GLuint *t = &s_tex_ring[i / TEX_RING][i % TEX_RING];
        glGenTextures(1, t);
        glBindTexture(GL_TEXTURE_2D, *t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, DS_SCREEN_W, DS_SCREEN_H, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    glGenTextures(TEX_RING, s_overlay_ring);
    for (i = 0; i < TEX_RING; i++) {
        glBindTexture(GL_TEXTURE_2D, s_overlay_ring[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VIDEO_OVERLAY_W, VIDEO_OVERLAY_H, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, DISPLAY_W, DISPLAY_H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_TEXTURE_2D);

    s_layout = (ScreenLayout)(kh_config.layout % LAYOUT_COUNT);
    compute_layout();
    compose_init();
    init_field_panels();
    capture_init();
    LOG("video: vitaGL up, layout %d", s_layout);
}

/* applied by video_present, on the thread that draws */
void video_set_layout(ScreenLayout layout)
{
    s_pending = (int)(layout % LAYOUT_COUNT);
}

ScreenLayout video_layout(void)
{
    int p = s_pending;
    return p >= 0 ? (ScreenLayout)p : s_layout;
}

static volatile int s_overlay_dirty;

void video_overlay_changed(void)
{
    s_overlay_dirty = 1;
}

void video_set_overlay(const uint32_t *pixels)
{
    if (pixels != s_overlay)
        s_overlay_dirty = 1;
    s_overlay = pixels;
}

ScreenRect video_bottom_rect(void)
{
    return s_rect[1];
}

static void draw_quad(const ScreenRect *r)
{
    const float x0 = r->x, y0 = r->y, x1 = r->x + r->w, y1 = r->y + r->h;
    const float pos[] = { x0, y0, x1, y0, x0, y1, x1, y1 };
    const float uv[] = { 0, 0, 1, 0, 0, 1, 1, 1 };

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, pos);
    glTexCoordPointer(2, GL_FLOAT, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* the single-screen panels: each its rectangle of the bottom screen, over the top one */
static void draw_panels(void)
{
    const float alpha = (float)kh_config.panel_opacity / 100.0f;
    int i;
    for (i = 0; i < KH_PANELS; i++) {
        const int *p = s_tutorial ? s_tutorial_panel : kh_config.panel[i];
        const ScreenRect q = s_tutorial ? panel_rect(p) : panel_rect_now(i);
        float x0, x1, y0, y1, u0, u1, v0, v1;
        if (s_tutorial && i)
            break; /* the tutorial page alone */
        if (!s_tutorial && (s_panels_off >> i & 1))
            continue; /* replaced by the field HUD's pieces */
        if (!p[KH_PANEL_SW] || !p[KH_PANEL_SH] || q.w <= 0 || q.h <= 0)
            continue;
        x0 = q.x / (DISPLAY_W / 2.0f) - 1.0f, x1 = (q.x + q.w) / (DISPLAY_W / 2.0f) - 1.0f;
        y0 = 1.0f - q.y / (DISPLAY_H / 2.0f), y1 = 1.0f - (q.y + q.h) / (DISPLAY_H / 2.0f);
        u0 = (float)p[KH_PANEL_SX] / DS_SCREEN_W, u1 = (float)(p[KH_PANEL_SX] + p[KH_PANEL_SW]) / DS_SCREEN_W;
        v0 = (float)p[KH_PANEL_SY] / DS_SCREEN_H, v1 = (float)(p[KH_PANEL_SY] + p[KH_PANEL_SH]) / DS_SCREEN_H;
        {
            const float v[16] = { x0, y0, u0, v0, x1, y0, u1, v0, x0, y1, u0, v1, x1, y1, u1, v1 };
            s_panel[0] = (float)p[KH_PANEL_STYLE];
            s_panel[1] = (float)p[KH_PANEL_RADIUS];
            s_panel[2] = (float)q.w, s_panel[3] = (float)q.h;
            s_panel_rect[0] = u0, s_panel_rect[1] = v0, s_panel_rect[2] = u1, s_panel_rect[3] = v1;
            compose_pass(v, s_tex_cur(1), 0, 0, 0, 0, 1.0f, alpha, FILTER_2D);
            memset(s_panel, 0, sizeof(s_panel));
        }
    }
}

static void draw_screen_region(GLuint tex, ScreenRect dst, float u0, float v0, float u1, float v1,
                               GLuint tex3d, uint16_t brightness, float alpha, int filter)
{
    const float x0 = dst.x / (DISPLAY_W / 2.0f) - 1.0f;
    const float x1 = (dst.x + dst.w) / (DISPLAY_W / 2.0f) - 1.0f;
    const float y0 = 1.0f - dst.y / (DISPLAY_H / 2.0f);
    const float y1 = 1.0f - (dst.y + dst.h) / (DISPLAY_H / 2.0f);
    const float quad[16] = { x0, y0, u0, v0, x1, y0, u1, v0,
                             x0, y1, u0, v1, x1, y1, u1, v1 };
    compose_pass(quad, tex, 0, tex3d, brightness, 0, 1.0f, alpha, filter);
}

static void draw_field_quad(GLuint tex, ScreenRect dst, float u0, float v0, float u1, float v1,
                            float alpha, int filter)
{
    draw_screen_region(tex, dst, u0, v0, u1, v1, 0, 0, alpha, filter);
}

static void draw_start_region(const StartRegion *region, int isolated)
{
    const ScreenRect src = region->source;
    const int model = isolated && region == &start_regions[START_MODEL];
    const int has_3d = region->screen == s_3d_screen && (!isolated || model);
    if (model && !has_3d)
        return;
    if (isolated)
        s_panel[0] = model ? 6.0f : 3.0f;
    draw_screen_region(s_tex_cur(region->screen), region->display,
                       (float)src.x / DS_SCREEN_W, (float)src.y / DS_SCREEN_H,
                       (float)(src.x + src.w) / DS_SCREEN_W, (float)(src.y + src.h) / DS_SCREEN_H,
                       has_3d ? s_3d_tex : 0, has_3d ? s_3d_bright : 0, 1.0f, FILTER_2D);
    s_panel[0] = 0.0f;
}

static void draw_title(void)
{
    const ScreenRect full = { 0, 0, DISPLAY_W, DISPLAY_H };
    const ScreenRect centered = { (DISPLAY_W - 724) / 2, 0, 724, DISPLAY_H };
    const GLuint screen = s_tex_cur(s_title_screen);
    const GLuint model = s_title_screen == s_3d_screen ? s_3d_tex : 0;
    if (s_title_mode != VIDEO_TITLE_MENU || !s_title_sprites) {
        draw_screen_region(screen, centered, 0, 0, 1, 1, model,
                           model ? s_3d_bright : 0, 1.0f, FILTER_2D);
        if (s_title_mode == VIDEO_TITLE_MENU)
            draw_screen_region(s_tex_cur(1 - s_title_screen), (ScreenRect){ 20, 12, 280, 182 },
                               0.05f, 0.14f, 0.95f, 0.86f, 0, 0, 1.0f, FILTER_2D);
        return;
    }

    draw_screen_region(s_menubg_tex, full, 0, 0, 1, 1, 0, s_title_brightness, 1.0f, FILTER_LINEAR);
    const int logo_w = 320;
    const int logo_h = logo_w * s_menu_logo_h / s_menu_logo_w;
    s_panel[0] = 7.0f; /* PNG alpha is literal, not a DS composition code. */
    draw_screen_region(s_menu_logo_tex, (ScreenRect){ 30, 12, logo_w, logo_h },
                       0, 0, 1, 1, 0, s_title_brightness, 1.0f, FILTER_LINEAR);
    /* Anchor the last available option to the lower part of the title screen. */
    enum { BUTTON_HEIGHT = 34, BUTTON_STEP = 42, MENU_BOTTOM_MARGIN = 66 };
    int last_row = 3;
    while (last_row > 0 && !(s_title_menu_state & (1u << last_row)))
        last_row--;
    const int last_top = DISPLAY_H - MENU_BOTTOM_MARGIN - BUTTON_HEIGHT;
    for (int row = 0; row <= last_row; row++) {
        if (!(s_title_menu_state & (1u << row)))
            continue;
        const int active = (int)((s_title_menu_state >> 4) & 3) == row;
        const ScreenRect button = { 44, last_top - (last_row - row) * BUTTON_STEP, 304, BUTTON_HEIGHT };
        s_panel[0] = active ? 9.0f : 8.0f;
        s_panel[2] = (float)button.w;
        s_panel[3] = (float)button.h;
        draw_screen_region(s_clear_tex, button, 0, 0, 1, 1, 0, s_title_brightness, 1, FILTER_TEXEL);
        s_panel[0] = 7.0f;
        if (s_title_marker[active])
            draw_screen_region(s_title_marker[active], (ScreenRect){ button.x + 10, button.y + 9, 16, 16 },
                               0, 0, 1, 1, 0, s_title_brightness, 1, FILTER_TEXEL);
        draw_screen_region(s_title_labels[row], (ScreenRect){ button.x + 36, button.y + 8, 258, 18 },
                           0, 0, 1, 1, 0, s_title_brightness, 1, FILTER_TEXEL);
    }
    memset(s_panel, 0, sizeof(s_panel));
    s_panel[0] = 3.0f; /* Only the native copyright strip uses the live OBJ layer. */
    draw_field_quad(screen, (ScreenRect){ 530, 513, 420, 26 }, 0, 0.927f, 1, 1, 1.0f, FILTER_2D);
    s_panel[0] = 0.0f;
}

static void draw_start_frame(ScreenRect dst, int selected)
{
    s_panel[0] = selected ? 5.0f : 4.0f;
    s_panel[1] = 9.0f;
    s_panel[2] = (float)dst.w;
    s_panel[3] = (float)dst.h;
    draw_field_quad(s_clear_tex, dst, 0, 0, 1, 1, 1.0f, FILTER_TEXEL);
    memset(s_panel, 0, sizeof(s_panel));
}

static void draw_status_layout_region(StartRegion region, int isolated)
{
    /* The native Toggle screens action changes which engine accepts input.
     * Keep the menu content and status anchored in their Vita columns. */
    region.screen ^= s_status_column_touch;
    draw_start_region(&region, isolated);
}

static void draw_wide_menu_content(const StartRegion *region)
{
    const ScreenRect content = region->display;
    draw_start_frame((ScreenRect){ content.x - 8, content.y - 8, content.w + 16, content.h + 16 }, 0);
    draw_status_layout_region(*region, 0);
}

static void draw_shop(void)
{
    draw_wide_menu_content(&wide_menu_content);
    draw_start_frame((ScreenRect){ 676,  56, 272,  97 }, 0);
    draw_start_frame((ScreenRect){ 676, 155, 272, 162 }, 0);
    draw_start_frame((ScreenRect){ 676, 326, 272, 102 }, 0);
    for (unsigned i = 0; i < sizeof(shop_widgets) / sizeof(shop_widgets[0]); i++)
        draw_status_layout_region(shop_widgets[i], 1);
}

static void draw_menu_with_status(int layout)
{
    const StartRegion *main = layout == VIDEO_START_MATRIX_COLUMN ? &wide_matrix_content : &wide_status_content;
    draw_wide_menu_content(main);

    if (s_status_view == VIDEO_STATUS_FULL) {
        const ScreenRect status = full_menu_status.display;
        draw_start_frame((ScreenRect){ status.x - 8, status.y - 8, status.w + 16, status.h + 16 }, 0);
        draw_status_layout_region(full_menu_status, 0);
        return;
    }
    draw_start_frame((ScreenRect){ 548, 471, 400, 73 }, 0);

    if (s_status_view == VIDEO_STATUS_COMMANDS || s_status_view == VIDEO_STATUS_OVERCLOCKS) {
        draw_start_frame((ScreenRect){ 676, 24, 272, 38 }, 0);
        draw_start_frame((ScreenRect){ 676, 68, 272, 196 }, 0);
        draw_status_layout_region(status_widgets[STATUS_HEADING], 1);
        draw_status_layout_region(matrix_status_body[s_status_view], 1);
        draw_status_layout_region(status_widgets[STATUS_FOOTER], 1);
        return;
    }

    draw_start_frame((ScreenRect){ 676, 24, 272, 146 }, 0);
    for (unsigned i = 0; i < sizeof(status_widgets) / sizeof(status_widgets[0]); i++)
        draw_status_layout_region(status_widgets[i], 1);

    /* ov073 puts LV/HP in a short block below the portrait, with the
     * remaining six rows on its right. Use the original text and value
     * pixels at the same scale, with the numbers on a common right edge. */
    for (int row = 0; row < 8; row++) {
        const int y = 180 + row * 29;
        draw_start_frame((ScreenRect){ 676, y, 272, 26 }, 0);
        if (row < 2) {
            const int source_y = 104 + row * 16;
            const StartRegion label = { 0, { 18, source_y, 22, 16 }, { 714, y + 1, 33, 24 } };
            const StartRegion value = { 0, { 40, source_y, 56, 16 }, { 842, y + 1, 84, 24 } };
            draw_status_layout_region(label, 1);
            draw_status_layout_region(value, 1);
        } else {
            const int source_y = row < 6 ? 24 + (row - 2) * 16 : 104 + (row - 6) * 16;
            const StartRegion stat = { 0, { 96, source_y, 144, 16 }, { 710, y + 1, 216, 24 } };
            draw_status_layout_region(stat, 1);
        }
    }
}

static void draw_start_menu(void)
{
    const StartRegion *options = &start_regions[START_OPTIONS];
    const unsigned count = s_start_selection >> 8;
    const unsigned cursor = s_start_selection & 255;
    const ScreenRect list = options->display;
    for (unsigned row = 0; row < count && row < 7; row++) {
        const int top = (int)row * 16 * list.h / options->source.h;
        const int bottom = (int)(row + 1) * 16 * list.h / options->source.h;
        draw_start_frame((ScreenRect){ list.x, list.y + top, list.w, bottom - top - 3 }, row == cursor);
    }
    draw_start_frame((ScreenRect){ 12, 12, 936, 46 }, 0);
    draw_start_frame((ScreenRect){ 288, 76, 252, 294 }, 0);
    draw_start_frame((ScreenRect){ 552, 76, 396, 49 }, 0);
    draw_start_frame((ScreenRect){ 552, 133, 396, 237 }, 0);
    draw_start_frame((ScreenRect){ 12, 394, 936, 79 }, 0);
    for (unsigned i = 0; i < sizeof(start_regions) / sizeof(start_regions[0]); i++)
        draw_start_region(&start_regions[i], 1);
}

static void draw_field_panel(GLuint tex, ScreenRect src, ScreenRect dst)
{
    draw_field_quad(tex, dst, (float)src.x / DS_SCREEN_W, (float)src.y / DS_SCREEN_H,
                    (float)(src.x + src.w) / DS_SCREEN_W, (float)(src.y + src.h) / DS_SCREEN_H,
                    1.0f, FILTER_2D);
}

enum { FIELD_PANEL_RADIUS = 5 };

static void draw_tree_description_background(ScreenRect src, ScreenRect dst)
{
    /* ov025 uses three tile rows starting at row 21 for the description. */
    const int text_top = 21 * 8 - 2;
    const int top = dst.y + (text_top - src.y) * dst.h / src.h;
    const ScreenRect box = { dst.x, top, dst.w, dst.y + dst.h - top };
    s_panel[1] = FIELD_PANEL_RADIUS;
    s_panel[2] = (float)box.w;
    s_panel[3] = (float)box.h;
    s_panel_rect[0] = s_panel_rect[1] = 0.0f;
    s_panel_rect[2] = s_panel_rect[3] = 1.0f;
    draw_field_quad(s_tree_description_tex, box, 0, 0, 1, 1, 0.88f, FILTER_TEXEL);
}

static void draw_field_panels(void)
{
    const ScreenRect src = active_field_panel_source();
    if (src.h) {
        const GLuint bottom = s_tex_cur(1);
        const ScreenRect dst = active_field_panel_rect(src);
        if ((s_field_panel & VIDEO_FIELD_MODE_MASK) == VIDEO_FIELD_TREE) {
            draw_tree_description_background(src, dst);
            s_panel[1] = 0.0f;
            s_panel[0] = 3.0f; /* Tree artwork and text with transparent gaps */
        } else {
            s_panel[1] = FIELD_PANEL_RADIUS;
        }
        s_panel[2] = (float)dst.w, s_panel[3] = (float)dst.h;
        s_panel_rect[0] = (float)src.x / DS_SCREEN_W;
        s_panel_rect[1] = (float)src.y / DS_SCREEN_H;
        s_panel_rect[2] = (float)(src.x + src.w) / DS_SCREEN_W;
        s_panel_rect[3] = (float)(src.y + src.h) / DS_SCREEN_H;
        draw_field_panel(bottom, src, dst);
        memset(s_panel, 0, sizeof(s_panel));
    }
    if (s_field_tab_mode <= VIDEO_FIELD_TREE) {
        const unsigned tab = s_field_tab_mode == VIDEO_FIELD_TREE;
        if (s_field_tab_native[tab])
            s_panel[0] = 3.0f;
        draw_field_quad(s_field_tab_tex[tab], s_toggle_dst, 0, 0, 1, 1, 1.0f, FILTER_TEXEL);
        s_panel[0] = 0.0f;
    }
}

/* One screen in its rectangle */
static void draw_screen(int i)
{
    glBindTexture(GL_TEXTURE_2D, s_tex_cur(i));
    if (i == s_inset && i == 1 && s_inset_blank)
        return; /* the small screen is the bottom one, all black: not shown */
    if (i == 1 && s_single) {
        if (s_compose)
            draw_field_panels();
        return;
    }
    if (i == 1 && !s_stretch_layout && s_scene && !s_select && s_scene_level <= 0.0f)
        return; /* a scene's black bottom screen: not shown */
    if (video_gpu_test & 2) {
        draw_quad(&s_rect[i]); /* the GPU test's plain screens */
    } else if (s_show_bank[i] >= 0 && s_compose) {
        /* the screen shows a VRAM bank a capture went to (engine A's VRAM display, or
         * engine B's bitmap BG or sprites in the dual-3D scenes) */
        float v[16];
        screen_quad(i, v);
        compose_pass(v, s_cap_tex[s_bank_slot[s_show_bank[i]]], 1, 0, s_show_bright[i], 0,
                     1.0f, screen_alpha(i), FILTER_LINEAR);
    } else if (s_keep_on && s_keep[i].valid && s_compose) {
        /* a dual-3D cutscene's screen, from what it keeps (video_keep_screen) */
        const KeptScreen *k = &s_keep[i];
        const GLuint tex = s_3d_tex;
        const uint16_t bright = s_3d_bright, bldalpha = s_3d_bldalpha, backdrop = s_3d_backdrop;
        const float hofs = s_3d_hofs, hud = s_hud_scale;
        s_3d_tex = k->tex3d, s_3d_bright = k->bright, s_3d_bldalpha = k->bldalpha;
        s_3d_backdrop = k->backdrop, s_3d_hofs = k->hofs, s_hud_scale = k->hud;
        if (k->tex3d) {
            draw_composed(i);
        } else {
            float v[16];
            screen_quad(i, v);
            compose_pass(v, s_tex_cur(i), 0, 0, 0, 0, 1.0f, screen_alpha(i), FILTER_2D);
        }
        s_3d_tex = tex, s_3d_bright = bright, s_3d_bldalpha = bldalpha;
        s_3d_backdrop = backdrop, s_3d_hofs = hofs, s_hud_scale = hud;
    } else if (i == s_3d_screen) {
        draw_composed(i);
    } else if (s_compose) {
        /* a plain 2D screen, through the same pass for the effect and the opacity */
        float v[16];
        screen_quad(i, v);
        if (s_select && i == 1) {
            /* the title's menu over the picture, the mission list beside the world: a
             * window with rounded corners */
            s_panel[1] = 10.0f;
            s_panel[2] = (float)s_rect[i].w, s_panel[3] = (float)s_rect[i].h;
            s_panel_rect[0] = 0, s_panel_rect[1] = 0, s_panel_rect[2] = 1, s_panel_rect[3] = 1;
        }
        compose_pass(v, s_tex_cur(i), 0, 0, 0, 0, 1.0f, screen_alpha(i), FILTER_2D);
        memset(s_panel, 0, sizeof(s_panel));
    } else {
        draw_quad(&s_rect[i]);
    }
}

/* ---- single screen in the field: khdays-port's HUD pieces -------------------------------------- */

/* One piece: its rectangle of a screen's 2D at its place on the display, with its effects
 * (s_shape_fs) */
static void draw_piece(const VideoPiece *pc)
{
    const int screen = pc->lower ? 1 : 0;
    const int bank = s_show_bank[screen];
    const int capture = bank >= 0;
    const float x0 = pc->dst[0], y0 = pc->dst[1], x1 = pc->dst[2], y1 = pc->dst[3];
    const float sx = (x1 - x0) / pc->src[2], sy = (y1 - y0) / pc->src[3];
    float v[24];
    int i;
    uint16_t bright;
    if (!s_shape.id)
        shape_init(); /* legacy pieces are not used by the panel-only field layout */
    if (!s_shape.id || x1 <= x0 || y1 <= y0)
        return;
    {
        const float xs[4] = { x0, x1, x0, x1 }, ys[4] = { y0, y0, y1, y1 };
        for (i = 0; i < 4; i++) {
            v[i * 6] = xs[i] / (DISPLAY_W / 2.0f) - 1.0f;
            v[i * 6 + 1] = 1.0f - ys[i] / (DISPLAY_H / 2.0f);
            v[i * 6 + 2] = (xs[i] - x0) / sx;
            v[i * 6 + 3] = (ys[i] - y0) / sy;
            v[i * 6 + 4] = xs[i] - x0;
            v[i * 6 + 5] = ys[i] - y0;
        }
    }
    bright = capture ? s_show_bright[screen] : screen == s_3d_screen ? s_3d_bright : 0;
    glUseProgram(s_shape.id);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, capture ? s_cap_tex[s_bank_slot[bank]] : s_tex_cur(screen));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, capture ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, capture ? GL_LINEAR : GL_NEAREST);
    if (s_shape.tex >= 0)
        glUniform1i(s_shape.tex, 0);
    if (s_shape.rect >= 0)
        glUniform4f(s_shape.rect, pc->src[0], pc->src[1], pc->src[2], pc->src[3]);
    if (s_shape.mode >= 0)
        glUniform4f(s_shape.mode, 0.0f, 0.0f, 0.0f, capture ? 1.0f : 0.0f);
    for (i = 0; i < VIDEO_PIECE_KEYS; i++) {
        const unsigned c = pc->keys[i];
        if (s_shape.key[i] >= 0)
            glUniform4f(s_shape.key[i], (float)(c & 31), (float)((c >> 5) & 31), (float)((c >> 10) & 31),
                        i < pc->key_count ? 1.0f : 0.0f);
    }
    if (s_shape.see >= 0) {
        const unsigned c = pc->see_colour;
        glUniform4f(s_shape.see, (float)(c & 31), (float)((c >> 5) & 31), (float)((c >> 10) & 31),
                    pc->see ? pc->see_opacity : -1.0f);
    }
    if (s_shape.fade >= 0)
        glUniform4f(s_shape.fade, pc->fade[0], pc->fade[1], pc->fade[2], pc->fade[3]);
    if (s_shape.size >= 0)
        glUniform4f(s_shape.size, x1 - x0, y1 - y0, 0.0f, 1.0f);
    if (s_shape.weight >= 0)
        glUniform4f(s_shape.weight, 1.0f, 0.0f, pc->mirror_y ? 1.0f : 0.0f, 0.0f);
    {
        const int mode = (bright >> 14) & 3;
        const int f = (bright & 31) > 16 ? 16 : bright & 31;
        const float eva = (float)(s_3d_bldalpha & 31);
        if (s_shape.bright >= 0)
            glUniform2f(s_shape.bright, mode == 1 || mode == 2 ? (float)mode : 0.0f, (float)f / 16.0f);
        if (s_shape.blend >= 0)
            glUniform2f(s_shape.blend, (eva > 16 ? 16 : eva) / 16.0f, 0.0f);
    }
    if (s_shape.filt >= 0)
        glUniform2f(s_shape.filt, (video_gpu_test & 1) ? 0.0f : (float)kh_config.filter_2d, sy);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBindBuffer(GL_ARRAY_BUFFER, s_shape_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 24, (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 24, (void *)8);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 24, (void *)16);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glUseProgram(0);
    glDisable(GL_BLEND);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

void video_set_field_hud(const VideoPiece *pieces, int count, const float holes[][4], int nholes,
                         int hearts_moved, unsigned panels_off)
{
    int h;
    s_npieces = count < 0 ? 0 : count > VIDEO_PIECES ? VIDEO_PIECES : count;
    if (s_npieces)
        memcpy(s_pieces, pieces, sizeof(VideoPiece) * (size_t)s_npieces);
    for (h = 0; h < VIDEO_HOLES; h++) {
        /* the 2D's own coordinates (0-1); none: a rectangle nothing falls in */
        if (h < nholes) {
            s_holes[h][0] = holes[h][0] / DS_SCREEN_W, s_holes[h][1] = holes[h][1] / DS_SCREEN_H;
            s_holes[h][2] = holes[h][2] / DS_SCREEN_W, s_holes[h][3] = holes[h][3] / DS_SCREEN_H;
        } else {
            s_holes[h][0] = s_holes[h][1] = s_holes[h][2] = s_holes[h][3] = 2.0f;
        }
    }
    s_hearts_moved = hearts_moved != 0;
    s_panels_off = panels_off;
}

ScreenRect video_screen_rect(int screen)
{
    return s_rect[screen & 1];
}

/* A display pixel on a bottom-screen piece -> its DS pixel: the first piece that holds it (the
 * one on top), else 0. */
static int piece_map(int px, int py, int *x, int *y)
{
    int i;
    for (i = 0; i < s_npieces; i++) {
        const VideoPiece *pc = &s_pieces[i];
        float fx, fy;
        if (!pc->lower || px < pc->dst[0] || px >= pc->dst[2] || py < pc->dst[1] || py >= pc->dst[3])
            continue;
        fx = (px - pc->dst[0]) / (pc->dst[2] - pc->dst[0]) * pc->src[2];
        fy = (py - pc->dst[1]) / (pc->dst[3] - pc->dst[1]) * pc->src[3];
        if (pc->mirror_y)
            fy = pc->src[3] - fy;
        *x = (int)(pc->src[0] + fx), *y = (int)(pc->src[1] + fy);
        *x = *x < 0 ? 0 : *x > DS_SCREEN_W - 1 ? DS_SCREEN_W - 1 : *x;
        *y = *y < 0 ? 0 : *y > DS_SCREEN_H - 1 ? DS_SCREEN_H - 1 : *y;
        return 1;
    }
    return 0;
}

static void upload_screen(int i, const uint32_t *src)
{
    const uint64_t t = sceKernelGetProcessTimeWide();
    s_tex_at[i] = (s_tex_at[i] + 1) % TEX_RING;
    glBindTexture(GL_TEXTURE_2D, s_tex_cur(i));
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, DS_SCREEN_W, DS_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE,
                    src);
    s_upload_us += (uint32_t)(sceKernelGetProcessTimeWide() - t);
    s_upload_total += (uint32_t)(sceKernelGetProcessTimeWide() - t);
}

void video_set_swap_interval(int vblanks)
{
    static int current = 1;
    if (vblanks != current) {
        current = vblanks;
        eglSwapInterval(NULL, vblanks);
    }
}

void video_run_capture(const uint32_t *top, const uint32_t *bottom)
{
    capture_check_size();
    if (top)
        upload_screen(0, top);
    if (bottom)
        upload_screen(1, bottom);
    if (s_cap.pending)
        run_capture();
}

void video_present(const uint32_t *top, const uint32_t *bottom)
{
    const uint32_t *src[2] = { top, bottom };
    int k;
    uint64_t t_swap;

    s_upload_us = 0;
    s_seg_at = sceKernelGetProcessTimeWide();
    capture_check_size();
    scene_bottom_step();
    if (s_pending >= 0) {
        s_layout = (ScreenLayout)s_pending;
        s_pending = -1;
        compute_layout();
    }
    if (s_cap.pending)
        run_capture();
    if (s_single && bottom && (s_field_panel & VIDEO_FIELD_MODE_MASK) <= VIDEO_FIELD_TREE) {
        s_field_panel_ready = 1;
        publish_field_touch();
    }
    seg_mark(0);

    glViewport(0, 0, DISPLAY_W, DISPLAY_H);
    const int movie_screen = s_movie_screen;
    const int start_layout = movie_screen < 0 && s_compose ? s_start_layout : VIDEO_START_OFF;
    int start_input = start_layout;
    if (start_layout && s_status_column_touch)
        start_input |= START_INPUT_STATUS_TOUCH | (s_status_view << START_INPUT_STATUS_VIEW_SHIFT);
    if (start_layout != VIDEO_START_ROOT)
        __atomic_store_n(&s_start_row, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_start_input_layout, start_input, __ATOMIC_RELEASE);
    __atomic_store_n(&s_movie_input_screen, movie_screen, __ATOMIC_RELEASE);
    if (movie_screen < 0 && (s_title_mode == VIDEO_TITLE_CARD || s_title_mode == VIDEO_TITLE_MENU)) {
        const unsigned mode = s_title_brightness >> 14;
        const int level = (s_title_brightness & 31) > 16 ? 16 : s_title_brightness & 31;
        const float white = mode == 2 ? 1.0f - level / 16.0f : 1.0f;
        glClearColor(white, white, white, 1.0f);
    } else if (start_layout)
        glClearColor(0.025f, 0.045f, 0.075f, 1.0f);
    else
        glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    seg_mark(1);
    for (k = 0; k < 2; k++) {
        /* the large screen first, the inset over it */
        const int i = s_inset == 0 ? 1 - k : k;
        if (src[i])
            upload_screen(i, src[i]);
        if (movie_screen >= 0 || start_layout || s_title_mode)
            continue;
        /* the single screen's field HUD: the top screen's 2D left out where its pieces come from */
        s_holes_on = s_single && s_npieces && i == 0;
        draw_screen(i);
        s_holes_on = 0;
    }
    if (movie_screen >= 0) {
        if (s_compose) {
            draw_screen_region(s_tex_cur(movie_screen), movie_rect, 0, 0, 1, 1,
                               0, 0, 1.0f, FILTER_LINEAR);
        } else {
            glBindTexture(GL_TEXTURE_2D, s_tex_cur(movie_screen));
            draw_quad(&movie_rect);
        }
    } else if (s_title_mode) {
        draw_title();
    } else if (start_layout == VIDEO_START_ROOT) {
        draw_start_menu();
    } else if (start_layout == VIDEO_START_BOSS_REWARD) {
        draw_status_layout_region(boss_reward, 0);
    } else if (start_layout == VIDEO_START_SECTOR_REWARDS) {
        draw_wide_menu_content(&wide_menu_content);
        const ScreenRect map = sector_rewards_map.display;
        draw_start_frame((ScreenRect){ map.x - 8, map.y - 8, map.w + 16, map.h + 16 }, 0);
        draw_status_layout_region(sector_rewards_map, 0);
    } else if (start_layout == VIDEO_START_SHOP) {
        draw_shop();
    } else if (video_start_has_status_column(start_layout)) {
        draw_menu_with_status(start_layout);
    } else if (start_layout == VIDEO_START_MATRIX) {
        for (unsigned i = 0; i < sizeof(matrix_regions) / sizeof(matrix_regions[0]); i++)
            draw_start_region(&matrix_regions[i], 0);
    } else if (s_single && s_compose) {
        /* the field HUD's pieces, over the top screen and the panels: the first on top */
        for (k = s_npieces - 1; k >= 0; k--)
            draw_piece(&s_pieces[k]);
    }
    seg_mark(2);
    if (s_overlay) {
        /* only the overlay's drawn rows and columns: a frame-rate counter is a few dozen
         * pixels, and the whole display drawn over (and uploaded) for it cost the GPU about
         * as much as composing the screen once more (0.1.14) */
        static int bx0, by0, bx1, by1;
        if (s_overlay_dirty) {
            int x, y;
            s_overlay_dirty = 0;
            /* the next texture of the ring, last drawn frames ago (see TEX_RING) */
            s_overlay_at = (s_overlay_at + 1) % TEX_RING;
            glBindTexture(GL_TEXTURE_2D, s_overlay_tex);
            bx0 = VIDEO_OVERLAY_W, by0 = VIDEO_OVERLAY_H, bx1 = by1 = 0;
            for (y = 0; y < VIDEO_OVERLAY_H; y++)
                for (x = 0; x < VIDEO_OVERLAY_W; x++)
                    if (s_overlay[y * VIDEO_OVERLAY_W + x] >> 24) {
                        if (x < bx0) bx0 = x;
                        if (x >= bx1) bx1 = x + 1;
                        if (y < by0) by0 = y;
                        if (y >= by1) by1 = y + 1;
                    }
            if (by1 > by0)
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, by0, VIDEO_OVERLAY_W, by1 - by0, GL_RGBA,
                                GL_UNSIGNED_BYTE, s_overlay + by0 * VIDEO_OVERLAY_W);
        }
        glBindTexture(GL_TEXTURE_2D, s_overlay_tex);
        if (bx1 > bx0 && by1 > by0) {
            const float sx = (float)DISPLAY_W / VIDEO_OVERLAY_W, sy = (float)DISPLAY_H / VIDEO_OVERLAY_H;
            const float x0 = bx0 * sx, y0 = by0 * sy, x1 = bx1 * sx, y1 = by1 * sy;
            const float pos[] = { x0, y0, x1, y0, x0, y1, x1, y1 };
            const float u0 = (float)bx0 / VIDEO_OVERLAY_W, u1 = (float)bx1 / VIDEO_OVERLAY_W;
            const float v0 = (float)by0 / VIDEO_OVERLAY_H, v1 = (float)by1 / VIDEO_OVERLAY_H;
            const float uv[] = { u0, v0, u1, v0, u0, v1, u1, v1 };
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            if (s_overlay_prog) {
                /* position (NDC) and texture coordinates interleaved, as compose_pass */
                float v[16];
                int k;
                for (k = 0; k < 4; k++) {
                    v[k * 4] = pos[k * 2] / (DISPLAY_W / 2.0f) - 1.0f;
                    v[k * 4 + 1] = 1.0f - pos[k * 2 + 1] / (DISPLAY_H / 2.0f);
                    v[k * 4 + 2] = uv[k * 2];
                    v[k * 4 + 3] = uv[k * 2 + 1];
                }
                glUseProgram(s_overlay_prog);
                glBindBuffer(GL_ARRAY_BUFFER, s_compose_vbo);
                glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_DYNAMIC_DRAW);
                glEnableVertexAttribArray(0);
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                glDisableVertexAttribArray(0);
                glDisableVertexAttribArray(1);
                glBindBuffer(GL_ARRAY_BUFFER, 0);
                glUseProgram(0);
            } else {
                glEnableClientState(GL_VERTEX_ARRAY);
                glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                glVertexPointer(2, GL_FLOAT, 0, pos);
                glTexCoordPointer(2, GL_FLOAT, 0, uv);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            glDisable(GL_BLEND);
        }
    }
    seg_mark(3);
    if (s_gpu_probing) {
        const uint64_t t = sceKernelGetProcessTimeWide();
        uint32_t d;
        glFinish();
        d = (uint32_t)(sceKernelGetProcessTimeWide() - t);
        s_gpu_total += d;
        s_gpu_n++;
        if (d > s_gpu_max)
            s_gpu_max = d;
        s_gpu_probing = 0;
    }
    {
        const uint64_t c = threadstat_self_us();
        t_swap = sceKernelGetProcessTimeWide();
        vglSwapBuffers(GL_FALSE);
        s_swap_us = (uint32_t)(sceKernelGetProcessTimeWide() - t_swap);
        s_swap_wall_total += s_swap_us;
        s_swap_cpu_total += threadstat_self_us() - c;
    }
    seg_mark(4);
}

void video_take_segments(uint64_t out[VIDEO_SEGMENTS])
{
    int i;
    for (i = 0; i < VIDEO_SEGMENTS; i++) {
        out[i] = s_seg_total[i];
        s_seg_total[i] = 0;
    }
}

void video_take_gpu_probe(uint32_t *avg_us, uint32_t *max_us)
{
    *avg_us = s_gpu_n ? s_gpu_total / s_gpu_n : 0;
    *max_us = s_gpu_max;
    s_gpu_total = s_gpu_max = s_gpu_n = 0;
}

void video_take_swap_cpu(uint64_t *cpu_us, uint64_t *wall_us, uint64_t *upload_us)
{
    *cpu_us = s_swap_cpu_total;
    *wall_us = s_swap_wall_total;
    *upload_us = s_upload_total;
    s_swap_cpu_total = s_swap_wall_total = s_upload_total = 0;
}

void video_present_times(uint32_t *upload_us, uint32_t *swap_us)
{
    *upload_us = s_upload_us;
    *swap_us = s_swap_us;
}
