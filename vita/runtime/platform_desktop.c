#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime's desktop platform layer: an off-screen GLES 3 context (EGL, no window;
 * Mesa's llvmpipe works), frames saved as pictures, input from the environment, a time limit. */
#include "vrt.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static EGLDisplay dpy;
static EGLContext ctx;
static EGLSurface surf;
static EGLConfig cfg_used;
static int frames;
static double quit_at = -1;

double platform_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
/* VITA_RENDERER=vulkan: no EGL (gxm_vk.inc draws off screen) */
static int use_vk(void) { const char *r = getenv("VITA_RENDERER"); return r && !strcmp(r, "vulkan"); }
void *platform_window(void) { return NULL; }
void platform_window_size(int *w, int *h) { *w = *h = 0; }

void platform_init(int width, int height) {
    if (getenv("VITA_SECONDS")) quit_at = platform_time() + atof(getenv("VITA_SECONDS"));
    if (use_vk()) { rt_log("[desktop] Vulkan, off screen %dx%d", width, height); return; }
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, NULL, NULL)) {
        PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (gpd) dpy = gpd(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */, EGL_DEFAULT_DISPLAY, NULL);
        if (!eglInitialize(dpy, NULL, NULL)) rt_fatal(NULL, "[desktop] no EGL display");
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLConfig cfg; EGLint n = 0;
    eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n);
    if (!n) rt_fatal(NULL, "[desktop] no EGL config");
    cfg_used = cfg;
    EGLint pb[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
    surf = eglCreatePbufferSurface(dpy, cfg, pb);
    EGLint ca[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ca);
    if (!ctx) { EGLint ca0[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE}; ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ca0); }
    if (!ctx) rt_fatal(NULL, "[desktop] eglCreateContext: %#x", eglGetError());
    eglMakeCurrent(dpy, surf, surf, ctx);
    rt_log("[desktop] GLES context %dx%d", width, height);
}
void platform_make_current(void) { eglMakeCurrent(dpy, surf, surf, ctx); }
/* a GL context sharing objects with the render thread's, current on the calling thread (for building shaders) */
int platform_shared_context(void) {
    EGLint ca[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext c2 = eglCreateContext(dpy, cfg_used, ctx, ca);
    if (c2 == EGL_NO_CONTEXT) return 0;
    if (eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c2)) return 1;
    EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface s2 = eglCreatePbufferSurface(dpy, cfg_used, pb);
    if (s2 != EGL_NO_SURFACE && eglMakeCurrent(dpy, s2, s2, c2)) return 1;
    eglDestroyContext(dpy, c2);
    return 0;
}

void *platform_gl_proc(const char *name) { return (void *)eglGetProcAddress(name); }

int platform_frame(void) {
    if (!use_vk()) eglSwapBuffers(dpy, surf);
    frames++;
    if (quit_at > 0 && platform_time() > quit_at) { rt_log("[desktop] time limit: %d frames", frames); fflush(NULL); _exit(0); }
    return 1;
}
int platform_frame_number(void) { return frames; }

/* VITA_BUTTONS="frame:mask,frame:mask..." presses buttons from a frame on (for testing menus) */
void platform_buttons(uint32_t *buttons, uint8_t sticks[4]) {
    static const char *spec = (const char *)1;
    if (spec == (const char *)1) spec = getenv("VITA_BUTTONS");
    *buttons = 0;
    sticks[0] = sticks[1] = sticks[2] = sticks[3] = 128;
    if (!spec) return;
    const char *p = spec;
    while (*p) {
        int f0 = 0, f1 = 0; unsigned mask = 0;
        if (sscanf(p, "%d-%d:%x", &f0, &f1, &mask) == 3) { if (frames >= f0 && frames <= f1) *buttons |= mask; }
        const char *comma = strchr(p, ',');
        if (!comma) break;
        p = comma + 1;
    }
}
int platform_touch(int port, int *x, int *y, int max) {
    static const char *spec = (const char *)1;
    if (spec == (const char *)1) spec = getenv("VITA_TOUCH");   /* "frame0-frame1:x,y;..." front panel */
    if (!spec || port != 0 || max < 1) return 0;
    const char *p = spec;
    while (*p) {
        int f0, f1, tx, ty;
        if (sscanf(p, "%d-%d:%d,%d", &f0, &f1, &tx, &ty) == 4 && frames >= f0 && frames <= f1) { x[0] = tx; y[0] = ty; return 1; }
        const char *semi = strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
    }
    return 0;
}
