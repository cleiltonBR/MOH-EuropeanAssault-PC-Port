/*
 * Android framebuffer adapter (Lote D: real presentation).
 *
 * Until Lote D this adapter never displayed anything: Present was a no-op
 * unless a capture env was set, and even then it only copied pixels to RAM.
 * The guest title does not call the host D3D8 device (it writes NV2A
 * pushbuffer commands; the executor flips here), and the render loop's
 * Clear/Present stops the moment entry() blocks that thread -- so the
 * screen kept the launcher's dark-blue clear (0xFF17365D) forever while
 * game_frames advanced. Now each flip copies the finished guest surface
 * and draws it as a fullscreen quad on the activity EGL surface.
 *
 * Threading: the flip runs on whichever guest thread kicked the
 * pushbuffer. native_entry releases the EGL context before entry() and
 * this adapter acquires it per present and releases it right after the
 * swap, so any guest thread can present and the render thread can take
 * the context back when entry() returns. Presents are serialized by a
 * mutex. RECOMP_ANDROID_PRESENT=0 restores the capture-only behaviour.
 *
 * Lote E (black screen with shown rising, present_fail=0): the hypothesis
 * "d3d8_gl renders to an FBO and guest RAM stays black" is FALSE here --
 * nv2a_gpu is D3D11/Windows-only (nv2a_gpu_enabled()==0 off Windows), no
 * Nv2aBackend is registered on Android, and the CPU rasteriser draws into
 * guest RAM, which is exactly what this adapter copies. The real bug was
 * leaked GL state: the launcher render loop's d3d8 Clear ends in
 * apply_render_states(), whose default D3DCULL_CCW leaves GL_CULL_FACE on
 * with glFrontFace(GL_CW); the present quad is CCW, so it was culled as a
 * back face and only the black clear reached the screen. The present now
 * disables cull/stencil explicitly (like android_screenfx_draw does) and
 * reports guest-pixel stats (px_nonzero/px_max) so a genuinely black
 * guest frame is distinguishable from a broken present in one log.
 */
#include "video_player.h"
#include "platform/xbox_winnt.h"

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define FB_W 640u
#define FB_H 480u

extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The pushbuffer executor's F9 capture request is shared with this adapter. */
volatile LONG g_fb_capture_request = 0;

static uint32_t *s_pixels;
static uint32_t s_px_nonzero, s_px_max; /* Lote E guest-pixel stats */
static uint32_t s_fb_va;
static uint32_t s_fb_pitch;
static uint32_t s_aa_sy = 1;
static int s_capture_enabled;
static uint64_t s_flips;
static uint32_t s_frame_draws;
static uint64_t s_gpu_shown_ms;
static uint16_t s_title[48];

static int env_enabled(const char *name)
{
    const char *v = getenv(name);
    return v && *v && *v != '0';
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

void xbox_FramebufferWindowSetAA(uint32_t sy)
{
    s_aa_sy = sy ? sy : 1;
}

void xbox_FramebufferWindowStart(void)
{
    /* Android has one activity-owned display surface, not a second desktop
     * framebuffer window. Enable the real guest-memory capture path only
     * when a capture/debug mode is requested. */
    s_capture_enabled = env_enabled("RECOMP_FB_WINDOW")
                     || env_enabled("RECOMP_FB_DUMP_FLIPS")
                     || env_enabled("RECOMP_FB_CAPTURE");
}

static int capture_guest_surface(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    uint32_t bpp, x, y;
    const size_t count = (size_t)FB_W * FB_H;

    if (!fb_va || !pitch)
        return -1;
    bpp = pitch / FB_W;
    if (bpp != 2 && bpp != 4 && bpp != 8)
        return -1;

    if (!s_pixels) {
        s_pixels = (uint32_t *)malloc(count * sizeof(*s_pixels));
        if (!s_pixels)
            return -1;
    }

    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < FB_H; y++) {
        const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_aa_sy : 1);
        uint32_t *dst = s_pixels + (size_t)y * FB_W;

        if (bpp == 4) {
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < FB_W; x++)
                dst[x] = 0xFF000000u | ((p[x] & 0xFFu) << 16) | (p[x] & 0xFF00u) | ((p[x] >> 16) & 0xFFu); /* ARGB -> RGBA bytes */
        } else if (bpp == 8) {
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < FB_W; x++)
                dst[x] = 0xFF000000u | ((p[x * 2] & 0xFFu) << 16) | (p[x * 2] & 0xFF00u) | ((p[x * 2] >> 16) & 0xFFu);
        } else {
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < FB_W; x++) {
                const uint16_t v = p[x];
                const uint32_t r = ((v >> 11) & 0x1Fu) * 255u / 31u;
                const uint32_t g = ((v >> 5) & 0x3Fu) * 255u / 63u;
                const uint32_t b = (v & 0x1Fu) * 255u / 31u;
                dst[x] = 0xFF000000u | (b << 16) | (g << 8) | r; /* RGBA bytes */
            }
        }
    }
    /* Lote E: prove what the guest surface actually contains. RGB only;
     * alpha is forced opaque above and would count every pixel. */
    {
        uint32_t nz = 0, mx = 0;
        size_t i;
        for (i = 0; i < count; i++) {
            uint32_t rgb = s_pixels[i] & 0x00FFFFFFu;
            if (rgb) {
                nz++;
                if (rgb > mx) mx = rgb;
            }
        }
        __atomic_store_n(&s_px_nonzero, nz, __ATOMIC_RELAXED);
        __atomic_store_n(&s_px_max, mx, __ATOMIC_RELAXED);
    }
    return 0;
}

/* ---- Lote D: EGL presentation of the finished guest surface ---- */
extern void moh_android_log(const char *message);

static pthread_mutex_t s_present_mutex = PTHREAD_MUTEX_INITIALIZER;
static EGLDisplay s_egl_display = EGL_NO_DISPLAY;
static EGLSurface s_egl_surface = EGL_NO_SURFACE;
static EGLContext s_egl_context = EGL_NO_CONTEXT;
static uint64_t s_presents, s_shown, s_present_fail;
static uint32_t s_last_fb_va, s_last_pitch;
static uint64_t s_last_shown_ms;
static int s_present_logged, s_present_fail_logged, s_px_logged;

void xbox_FramebufferAndroidSetEgl(void *display, void *surface,
                                   void *context)
{
    pthread_mutex_lock(&s_present_mutex);
    s_egl_display = (EGLDisplay)display;
    s_egl_surface = (EGLSurface)surface;
    s_egl_context = (EGLContext)context;
    pthread_mutex_unlock(&s_present_mutex);
}

void xbox_FramebufferPresentStats(uint64_t *flips, uint64_t *presents,
                                  uint64_t *shown, uint64_t *fail,
                                  uint32_t *draws, uint32_t *fb_va,
                                  uint32_t *pitch, int64_t *age_ms,
                                  uint32_t *px_nonzero, uint32_t *px_max)
{
    if (flips) *flips = __atomic_load_n(&s_flips, __ATOMIC_RELAXED);
    if (presents) *presents = __atomic_load_n(&s_presents, __ATOMIC_RELAXED);
    if (shown) *shown = __atomic_load_n(&s_shown, __ATOMIC_RELAXED);
    if (fail) *fail = __atomic_load_n(&s_present_fail, __ATOMIC_RELAXED);
    if (draws) *draws = __atomic_load_n(&s_frame_draws, __ATOMIC_RELAXED);
    if (fb_va) *fb_va = __atomic_load_n(&s_last_fb_va, __ATOMIC_RELAXED);
    if (pitch) *pitch = __atomic_load_n(&s_last_pitch, __ATOMIC_RELAXED);
    if (age_ms) {
        uint64_t last = __atomic_load_n(&s_last_shown_ms, __ATOMIC_RELAXED);
        *age_ms = last ? (int64_t)(now_ms() - last) : -1;
    }
    if (px_nonzero) *px_nonzero = __atomic_load_n(&s_px_nonzero, __ATOMIC_RELAXED);
    if (px_max) *px_max = __atomic_load_n(&s_px_max, __ATOMIC_RELAXED);
}

static int present_enabled(void)
{
    const char *v = getenv("RECOMP_ANDROID_PRESENT");
    return !(v && *v == '0');
}

static GLuint s_gl_prog, s_gl_tex, s_gl_vao, s_gl_vbo;
static EGLContext s_gl_context = EGL_NO_CONTEXT;

static GLuint compile_shader(GLenum type, const char *src)
{
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) { glDeleteShader(sh); return 0; }
    return sh;
}

static int gl_init_locked(void)
{
    if (s_gl_context == s_egl_context && s_gl_prog)
        return 1;
    static const char *vs =
        "#version 300 es\n"
        "layout(location=0) in vec2 a_pos;\n"
        "layout(location=1) in vec2 a_uv;\n"
        "out vec2 v_uv;\n"
        "void main(){ v_uv=a_uv; gl_Position=vec4(a_pos,0.0,1.0); }\n";
    static const char *fs =
        "#version 300 es\n"
        "precision mediump float;\n"
        "uniform sampler2D u_tex;\n"
        "in vec2 v_uv; out vec4 o;\n"
        "void main(){ o=texture(u_tex,v_uv); }\n";
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    s_gl_prog = glCreateProgram();
    glAttachShader(s_gl_prog, v);
    glAttachShader(s_gl_prog, f);
    glLinkProgram(s_gl_prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(s_gl_prog, GL_LINK_STATUS, &ok);
    if (!ok) { s_gl_prog = 0; return 0; }
    /* Guest FB row 0 is the top; v=0 must sample it at NDC y=+1. */
    static const float quad[] = {
        -1, -1, 0, 1,   1, -1, 1, 1,   -1, 1, 0, 0,   1, 1, 1, 0,
    };
    glGenVertexArrays(1, &s_gl_vao);
    glBindVertexArray(s_gl_vao);
    glGenBuffers(1, &s_gl_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_gl_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glGenTextures(1, &s_gl_tex);
    glBindTexture(GL_TEXTURE_2D, s_gl_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FB_W, FB_H, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    s_gl_context = s_egl_context;
    return 1;
}

/* Caller holds s_present_mutex. Returns 1 when a frame reached the screen. */
static int gl_present_locked(void)
{
    if (s_egl_display == EGL_NO_DISPLAY || s_egl_surface == EGL_NO_SURFACE ||
        s_egl_context == EGL_NO_CONTEXT)
        return 0;
    if (!eglMakeCurrent(s_egl_display, s_egl_surface, s_egl_surface,
                        s_egl_context))
        return 0;
    int shown = 0;
    if (gl_init_locked()) {
        EGLint w = 0, h = 0;
        eglQuerySurface(s_egl_display, s_egl_surface, EGL_WIDTH, &w);
        eglQuerySurface(s_egl_display, s_egl_surface, EGL_HEIGHT, &h);
        if (w > 0 && h > 0) {
            /* Letterbox the 4:3 guest frame inside the surface. */
            int vw = w, vh = w * 3 / 4;
            if (vh > h) { vh = h; vw = h * 4 / 3; }
            glViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_BLEND);
            glDisable(GL_SCISSOR_TEST);
            /* Lote E: d3d8_gl's Clear leaves GL_CULL_FACE on with
             * glFrontFace(GL_CW) (default D3DCULL_CCW); this CCW quad was
             * culled and only the black clear showed. Own the state. */
            glDisable(GL_CULL_FACE);
            glDisable(GL_STENCIL_TEST);
            glColorMask(1, 1, 1, 1);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glUseProgram(s_gl_prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, s_gl_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FB_W, FB_H,
                            GL_RGBA, GL_UNSIGNED_BYTE, s_pixels);
            glBindVertexArray(s_gl_vao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            shown = eglSwapBuffers(s_egl_display, s_egl_surface) ? 1 : 0;
        }
    }
    /* Release so the next flip (possibly another guest thread) and the
     * render thread after entry() can acquire the context. */
    eglMakeCurrent(s_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    return shown;
}

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    if (!fb_va)
        fb_va = s_fb_va;
    if (!pitch)
        pitch = s_fb_pitch;
    __atomic_add_fetch(&s_presents, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_last_fb_va, fb_va, __ATOMIC_RELAXED);
    __atomic_store_n(&s_last_pitch, pitch, __ATOMIC_RELAXED);
    if (!present_enabled()) {
        if (s_capture_enabled)
            (void)capture_guest_surface(fb_va, pitch);
        return;
    }
    pthread_mutex_lock(&s_present_mutex);
    int shown = 0;
    if (capture_guest_surface(fb_va, pitch) == 0)
        shown = gl_present_locked();
    pthread_mutex_unlock(&s_present_mutex);
    if (shown) {
        uint64_t n = __atomic_add_fetch(&s_shown, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s_last_shown_ms, now_ms(), __ATOMIC_RELAXED);
        if (!s_present_logged) {
            s_present_logged = 1;
            char line[160];
            snprintf(line, sizeof(line),
                     "[PRESENT] first guest frame shown (Lote E): fb=0x%08X pitch=%u shown=%llu px_nonzero=%u px_max=0x%06X",
                     fb_va, pitch, (unsigned long long)n,
                     __atomic_load_n(&s_px_nonzero, __ATOMIC_RELAXED),
                     __atomic_load_n(&s_px_max, __ATOMIC_RELAXED));
            moh_android_log(line);
        }
        if (!s_px_logged &&
            __atomic_load_n(&s_px_nonzero, __ATOMIC_RELAXED) > 0) {
            s_px_logged = 1;
            char line[160];
            snprintf(line, sizeof(line),
                     "[PRESENT] first non-black guest frame: shown=%llu px_nonzero=%u px_max=0x%06X (guest RAM has pixels; black screen after this = present/GL, not guest)",
                     (unsigned long long)n,
                     __atomic_load_n(&s_px_nonzero, __ATOMIC_RELAXED),
                     __atomic_load_n(&s_px_max, __ATOMIC_RELAXED));
            moh_android_log(line);
        }
    } else {
        __atomic_add_fetch(&s_present_fail, 1, __ATOMIC_RELAXED);
        if (!s_present_fail_logged) {
            s_present_fail_logged = 1;
            char line[192];
            snprintf(line, sizeof(line),
                     "[PRESENT] flip did NOT reach screen: fb=0x%08X pitch=%u egl=%d/%d/%d (heartbeat present_* names it)",
                     fb_va, pitch,
                     s_egl_display != EGL_NO_DISPLAY,
                     s_egl_surface != EGL_NO_SURFACE,
                     s_egl_context != EGL_NO_CONTEXT);
            moh_android_log(line);
        }
    }
}

int xbox_FramebufferDumpBmp(const char *path)
{
    uint8_t header[54] = {0};
    uint8_t *row;
    const uint32_t row_bytes = FB_W * 3u;
    const uint32_t padded = (row_bytes + 3u) & ~3u;
    const uint32_t image_bytes = padded * FB_H;
    FILE *f;

    if (!path || !*path || !s_pixels)
        return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;

    header[0] = 'B'; header[1] = 'M';
    header[2] = (uint8_t)(54u + image_bytes);
    header[3] = (uint8_t)((54u + image_bytes) >> 8);
    header[4] = (uint8_t)((54u + image_bytes) >> 16);
    header[5] = (uint8_t)((54u + image_bytes) >> 24);
    header[10] = 54;
    header[14] = 40;
    header[18] = (uint8_t)FB_W;
    header[19] = (uint8_t)(FB_W >> 8);
    header[20] = (uint8_t)(FB_W >> 16);
    header[21] = (uint8_t)(FB_W >> 24);
    header[22] = (uint8_t)FB_H;
    header[23] = (uint8_t)(FB_H >> 8);
    header[24] = (uint8_t)(FB_H >> 16);
    header[25] = (uint8_t)(FB_H >> 24);
    header[26] = 1;
    header[28] = 24;
    header[34] = (uint8_t)image_bytes;
    header[35] = (uint8_t)(image_bytes >> 8);
    header[36] = (uint8_t)(image_bytes >> 16);
    header[37] = (uint8_t)(image_bytes >> 24);

    row = (uint8_t *)calloc(1, padded);
    if (!row) {
        fclose(f);
        return -1;
    }
    if (fwrite(header, 1, sizeof(header), f) != sizeof(header)) {
        free(row);
        fclose(f);
        return -1;
    }
    for (uint32_t y = 0; y < FB_H; y++) {
        const uint32_t *src = s_pixels + (size_t)(FB_H - 1u - y) * FB_W;
        for (uint32_t x = 0; x < FB_W; x++) {
            const uint32_t px = src[x];
            row[x * 3u + 0u] = (uint8_t)(px >> 16);
            row[x * 3u + 1u] = (uint8_t)(px >> 8);
            row[x * 3u + 2u] = (uint8_t)px;
        }
        if (fwrite(row, 1, padded, f) != padded) {
            free(row);
            fclose(f);
            return -1;
        }
    }
    free(row);
    if (fclose(f) != 0)
        return -1;
    return 0;
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;
    if (!name || max_chars <= 0)
        return;
    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = name[i];
    s_title[i] = 0;
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    __atomic_add_fetch(&s_flips, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_frame_draws, draws, __ATOMIC_RELAXED);
}

/* Android has no Win32 HWND or secondary GPU-present window. The main game
 * image is presented by the D3D8/GLES device on the activity's EGL surface. */
void *xbox_FramebufferWindowHwnd(void)
{
    return NULL;
}

void xbox_FramebufferWindowLogicalSize(uint32_t *w, uint32_t *h)
{
    if (w) *w = FB_W;
    if (h) *h = FB_H;
}

void xbox_FramebufferWindowGpuShown(void)
{
    s_gpu_shown_ms = now_ms();
}

int xbox_FramebufferWindowPvideoActive(void)
{
    /* There is no secondary GPU window to suppress while PVIDEO is active. */
    return 0;
}

/* The Android activity already owns the render thread and its lifecycle. */
int xbox_HostWindowMain(int (*guest_main)(void))
{
    return guest_main ? guest_main() : -1;
}
