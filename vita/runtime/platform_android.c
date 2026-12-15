#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime's phone platform layer: GLES 3.2 on VitaGameActivity's SurfaceView (EGL, on
 * the runtime's render thread), the Vita's buttons and sticks and its front touch panel from the activity, and
 * the JNI the activity starts the game with. The picture keeps the Vita's 16:9 (gxm.cpp letterboxes it). */
#include "vrt.h"
#include <EGL/egl.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int vita_start(const char *game_so, const char *elf, const char *game_dir, const char *save_dir);
extern FILE *rt_log_file;
extern int screen_w, screen_h;   /* the window gxm.cpp presents to */

static EGLDisplay dpy = EGL_NO_DISPLAY;
static EGLContext ctx = EGL_NO_CONTEXT;
static EGLSurface surf = EGL_NO_SURFACE;
static EGLConfig cfg;
static ANativeWindow *window, *pending_window;
static int window_changed;
static pthread_mutex_t win_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t win_cv = PTHREAD_COND_INITIALIZER;
static volatile int paused;
static int frames;
/* Vulkan (VITA_RENDERER=vulkan): no EGL; gxm_vk.inc makes its own surface on the window */
static int use_vk(void) { static int v = -1; if (v < 0) { const char *r = getenv("VITA_RENDERER"); v = r && !strcmp(r, "vulkan"); } return v; }

/* input from the activity */
static volatile uint32_t pad_buttons;
static volatile uint8_t pad_sticks[4] = {128, 128, 128, 128};
#define MAX_TOUCH 6
static struct { int id, x, y; } touches[MAX_TOUCH];   /* in the Vita front panel's units (1920x1088) */
static int touch_count;
static pthread_mutex_t touch_lock = PTHREAD_MUTEX_INITIALIZER;

double platform_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
void *platform_gl_proc(const char *name) { return (void *)eglGetProcAddress(name); }

/* on the render thread: a surface for the window the activity gave (waits while there's none) */
static void take_window(void) {
    pthread_mutex_lock(&win_lock);
    while (!pending_window || paused) pthread_cond_wait(&win_cv, &win_lock);
    if (surf != EGL_NO_SURFACE) { eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE; }
    if (window) ANativeWindow_release(window);
    window = pending_window;
    ANativeWindow_acquire(window);
    window_changed = 0;
    pthread_mutex_unlock(&win_lock);
    if (use_vk()) {
        screen_w = ANativeWindow_getWidth(window); screen_h = ANativeWindow_getHeight(window);
        rt_log("[phone] drawing to the screen at %dx%d (Vulkan)", screen_w, screen_h);
        return;
    }
    surf = eglCreateWindowSurface(dpy, cfg, window, NULL);
    if (surf == EGL_NO_SURFACE) rt_fatal(NULL, "[phone] eglCreateWindowSurface: %#x", eglGetError());
    eglMakeCurrent(dpy, surf, surf, ctx);
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    if (w > 0 && h > 0) { screen_w = w; screen_h = h; }
    eglSwapInterval(dpy, 1);
    rt_log("[phone] drawing to the screen at %dx%d", screen_w, screen_h);
}

void platform_init(int width, int height) {
    (void)width; (void)height;
    if (use_vk()) { take_window(); return; }
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, NULL, NULL)) rt_fatal(NULL, "[phone] no EGL display");
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */,
                     EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(dpy, attr, &cfg, 1, &n) || !n) rt_fatal(NULL, "[phone] no EGL config for GLES 3");
    EGLint ca[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ca);
    if (ctx == EGL_NO_CONTEXT) rt_fatal(NULL, "[phone] this phone has no OpenGL ES 3.2 (%#x)", eglGetError());
    take_window();
}
void platform_make_current(void) { eglMakeCurrent(dpy, surf, surf, ctx); }
/* a GL context sharing objects with the render thread's, current on the calling thread (for building shaders):
   without a surface (EGL_KHR_surfaceless_context), else a 1x1 one */
int platform_shared_context(void) {
    EGLint ca[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext c2 = eglCreateContext(dpy, cfg, ctx, ca);
    if (c2 == EGL_NO_CONTEXT) return 0;
    if (eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c2)) return 1;
    EGLint attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig pc; EGLint n = 0;
    if (eglChooseConfig(dpy, attr, &pc, 1, &n) && n) {
        EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLSurface s2 = eglCreatePbufferSurface(dpy, pc, pb);
        if (s2 != EGL_NO_SURFACE && eglMakeCurrent(dpy, s2, s2, c2)) return 1;
    }
    eglDestroyContext(dpy, c2);
    return 0;
}

/* shows the frame (GL; Vulkan presents it itself); returns 2 when there's a new window (Vulkan makes a new
   surface for it) */
int platform_frame(void) {
    if (!use_vk()) eglSwapBuffers(dpy, surf);
    frames++;
    pthread_mutex_lock(&win_lock);
    int again = window_changed || paused;
    pthread_mutex_unlock(&win_lock);
    if (again) { take_window(); return 2; }   /* a new window, or back from the background */
    return 1;
}
void *platform_window(void) { return window; }
void platform_window_size(int *w, int *h) {
    *w = window ? ANativeWindow_getWidth(window) : 0;
    *h = window ? ANativeWindow_getHeight(window) : 0;
}
int platform_frame_number(void) { return frames; }

void platform_buttons(uint32_t *buttons, uint8_t sticks[4]) {
    *buttons = pad_buttons;
    for (int i = 0; i < 4; i++) sticks[i] = pad_sticks[i];
}
int platform_touch(int port, int *x, int *y, int max) {
    if (port != 0) return 0;   /* the rear panel isn't on the phone */
    pthread_mutex_lock(&touch_lock);
    int n = touch_count < max ? touch_count : max;
    for (int i = 0; i < n; i++) { x[i] = touches[i].x; y[i] = touches[i].y; }
    pthread_mutex_unlock(&touch_lock);
    return n;
}

/* ------------------------------------------------------------------ JNI (VitaGameActivity) */
#define JNIFN(name) Java_com_hcode91_pocketkiln_VitaGameActivity_##name
static char *s_so, *s_elf, *s_game, *s_save;
static void *game_thread(void *p) {
    (void)p;
    int r = vita_start(s_so, s_elf, s_game, s_save);
    rt_log("[phone] the game ended (%d)", r);
    if (rt_log_file) fflush(rt_log_file);
    _exit(0);   /* the activity's process goes with it, as the Vita closes a game */
    return NULL;
}
static char *jdup(JNIEnv *env, jstring s) {
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    char *d = strdup(c ? c : "");
    if (c) (*env)->ReleaseStringUTFChars(env, s, c);
    return d;
}
JNIEXPORT void JNICALL JNIFN(nativeStart)(JNIEnv *env, jobject self, jstring so, jstring elf, jstring game, jstring save, jstring log,
                                          jstring renderer) {
    (void)self;
    static int started;
    if (started) return;
    started = 1;
    char *rend = jdup(env, renderer);
    if (!strcmp(rend, "vulkan")) setenv("VITA_RENDERER", "vulkan", 1);   /* (before anything reads it) */
    free(rend);
    char *logp = jdup(env, log);
    rt_log_file = fopen(logp, "w");
    free(logp);
    s_so = jdup(env, so); s_elf = jdup(env, elf); s_game = jdup(env, game); s_save = jdup(env, save);
    pthread_t t;
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
    pthread_create(&t, &at, game_thread, NULL);
    pthread_attr_destroy(&at);
}
JNIEXPORT void JNICALL JNIFN(nativeSurface)(JNIEnv *env, jobject self, jobject surface) {
    (void)self;
    pthread_mutex_lock(&win_lock);
    if (pending_window) ANativeWindow_release(pending_window);
    pending_window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    window_changed = 1;
    pthread_cond_broadcast(&win_cv);
    pthread_mutex_unlock(&win_lock);
}
JNIEXPORT void JNICALL JNIFN(nativePause)(JNIEnv *env, jobject self, jboolean p) {
    (void)env; (void)self;
    pthread_mutex_lock(&win_lock);
    paused = p;
    pthread_cond_broadcast(&win_cv);
    pthread_mutex_unlock(&win_lock);
}
/* buttons: SCE_CTRL_* bits; sticks 0-255 (128 is the middle): left x, y, right x, y */
JNIEXPORT void JNICALL JNIFN(nativePad)(JNIEnv *env, jobject self, jint buttons, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)self;
    pad_buttons = (uint32_t)buttons;
    pad_sticks[0] = (uint8_t)lx; pad_sticks[1] = (uint8_t)ly; pad_sticks[2] = (uint8_t)rx; pad_sticks[3] = (uint8_t)ry;
}
/* the front panel: every finger that's on the game's picture, in screen pixels (xs/ys), as a list */
JNIEXPORT void JNICALL JNIFN(nativeTouches)(JNIEnv *env, jobject self, jintArray ids, jfloatArray xs, jfloatArray ys, jint n) {
    (void)self;
    jint id[MAX_TOUCH]; jfloat x[MAX_TOUCH], y[MAX_TOUCH];
    if (n > MAX_TOUCH) n = MAX_TOUCH;
    if (n > 0) {
        (*env)->GetIntArrayRegion(env, ids, 0, n, id);
        (*env)->GetFloatArrayRegion(env, xs, 0, n, x);
        (*env)->GetFloatArrayRegion(env, ys, 0, n, y);
    }
    /* the picture: 16:9 in the middle of the window (as gxm.cpp's present draws it) */
    int vw = screen_w, vh = screen_w * 544 / 960;
    if (vh > screen_h) { vh = screen_h; vw = screen_h * 960 / 544; }
    float ox = (screen_w - vw) / 2.0f, oy = (screen_h - vh) / 2.0f;
    pthread_mutex_lock(&touch_lock);
    touch_count = 0;
    for (int i = 0; i < n; i++) {
        float u = (x[i] - ox) / vw, v = (y[i] - oy) / vh;
        if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
        touches[touch_count].id = id[i];
        touches[touch_count].x = (int)(u * 1920);
        touches[touch_count].y = (int)(v * 1088);
        touch_count++;
    }
    pthread_mutex_unlock(&touch_lock);
}
