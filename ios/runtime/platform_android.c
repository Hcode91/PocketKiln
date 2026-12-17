/* Android host: EGL + GLES 1 on the game activity's surface, touches and the accelerometer from Java,
 * the name prompt as a Java dialog. The game runs on its own thread (started by nativeStart). */
#include "rt.h"
#include <jni.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <android/native_window_jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>

int game_start(const char *game_so, const char *exe, const char *bundle, const char *documents);
void ui_touch(int id, int action, float x, float y);
void gl_set_surface(int w, int h);
void gl_to_logical(float x, float y, float *lx, float *ly);
extern float accel_x, accel_y, accel_z;

static JavaVM *jvm;
static jobject activity;
static ANativeWindow *window, *pending_window;
static EGLDisplay dpy = EGL_NO_DISPLAY; static EGLSurface surf = EGL_NO_SURFACE; static EGLContext ctx = EGL_NO_CONTEXT;
static EGLConfig cfg;
static pthread_t gl_thread; static int gl_thread_set;
static int W, H;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int paused, surface_changed, quitting;
static void *gles;

double platform_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
void platform_window_size(int *w, int *h) { *w = W; *h = H; }
unsigned platform_default_framebuffer(void) { return 0; }
void *platform_gl_proc(const char *name) {
    extern int gl_es2;
    if (!gles) gles = dlopen(gl_es2 ? "libGLESv2.so" : "libGLESv1_CM.so", RTLD_NOW);
    void *p = gles ? dlsym(gles, name) : NULL;
    if (!p) p = (void *)eglGetProcAddress(name);
    return p;
}

/* Another thread making GL calls (an EAGLContext from the same sharegroup made current there, as games that
   load textures in the background do): it gets its own context sharing textures and buffers with the game's, made
   current without a surface. */
static __thread EGLContext thread_ctx = EGL_NO_CONTEXT; static __thread EGLSurface thread_surf = EGL_NO_SURFACE;
int platform_gl_is_main_thread(void) { return !gl_thread_set || pthread_equal(pthread_self(), gl_thread); }
int platform_gl_thread_attach(void) {
    if (platform_gl_is_main_thread() || ctx == EGL_NO_CONTEXT) return 1;
    if (thread_ctx == EGL_NO_CONTEXT) {
        extern int gl_es2;
        EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, gl_es2 ? 3 : 1, EGL_NONE};
        thread_ctx = eglCreateContext(dpy, cfg, ctx, ca);
        if (thread_ctx == EGL_NO_CONTEXT) { rt_log("[gl] a context for another thread: eglCreateContext %#x", eglGetError()); return 0; }
    }
    if (eglMakeCurrent(dpy, thread_surf, thread_surf, thread_ctx)) return 1;
    if (thread_surf == EGL_NO_SURFACE) {   /* no surfaceless contexts here: a 1x1 pbuffer */
        EGLint pa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        thread_surf = eglCreatePbufferSurface(dpy, cfg, pa);
        if (thread_surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, thread_surf, thread_surf, thread_ctx)) return 1;
    }
    rt_log("[gl] a context for another thread: eglMakeCurrent %#x", eglGetError());
    return 0;
}
void platform_gl_thread_detach(void) {
    if (platform_gl_is_main_thread() || thread_ctx == EGL_NO_CONTEXT) return;
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}
/* A game that draws from a thread of its own (Gameloft's do: the main thread only runs the UI) takes the window's
   context over: the thread that had it lets it go at its next pump, then the drawing thread makes it current and is
   the GL thread from then on, also making the surface again after a pause (see platform_frame). */
static pthread_mutex_t hand_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t hand_cond = PTHREAD_COND_INITIALIZER;
static volatile int hand_req, hand_done, gl_moved;
int platform_gl_take_over(void) {
    if (platform_gl_is_main_thread()) return 1;
    pthread_mutex_lock(&hand_lock);
    hand_req = 1; hand_done = 0;
    while (!hand_done) pthread_cond_wait(&hand_cond, &hand_lock);
    hand_req = 0;
    pthread_mutex_unlock(&hand_lock);
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) { rt_log("[gl] taking the context over: eglMakeCurrent %#x", eglGetError()); return 0; }
    gl_thread = pthread_self(); gl_moved = 1;
    rt_log("[gl] the game draws from its own thread: the context moved there");
    return 1;
}
static void hand_over_if_asked(void) {
    if (!hand_req || !platform_gl_is_main_thread()) return;
    pthread_mutex_lock(&hand_lock);
    if (hand_req && !hand_done) { eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); hand_done = 1; pthread_cond_broadcast(&hand_cond); }
    pthread_mutex_unlock(&hand_lock);
}
static void make_surface(void) {
    if (surf != EGL_NO_SURFACE) { eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); eglDestroySurface(dpy, surf); surf = EGL_NO_SURFACE; }
    if (!window) return;
    surf = eglCreateWindowSurface(dpy, cfg, window, NULL);
    if (!ctx) {
        extern int gl_es2;
        EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, gl_es2 ? 3 : 1, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ca);
        gl_thread = pthread_self(); gl_thread_set = 1;
    }
    eglMakeCurrent(dpy, surf, surf, ctx);
    eglQuerySurface(dpy, surf, EGL_WIDTH, &W);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &H);
    eglSwapInterval(dpy, 1);
    gl_set_surface(W, H);
    rt_log("[android] surface %dx%d", W, H);
}

static void egl_init(void) {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, NULL, NULL);
    extern int gl_es2;
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, gl_es2 ? 0x40 /* EGL_OPENGL_ES3_BIT */ : EGL_OPENGL_ES_BIT,
                      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLint n;
    if (!eglChooseConfig(dpy, attrs, &cfg, 1, &n) || !n) {
        EGLint a2[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, gl_es2 ? 0x40 : EGL_OPENGL_ES_BIT, EGL_DEPTH_SIZE, 16, EGL_NONE};
        eglChooseConfig(dpy, a2, &cfg, 1, &n);
    }
    make_surface();
}

/* waits while paused or without a window; picks up a new window */
static void wait_for_surface(void) {
    pthread_mutex_lock(&lock);
    while ((paused || !pending_window) && !quitting) pthread_cond_wait(&cond, &lock);
    if (surface_changed && gl_moved && !platform_gl_is_main_thread()) {   /* the drawing thread makes it */
        pthread_mutex_unlock(&lock);
        return;
    }
    if (surface_changed && platform_gl_is_main_thread()) {   /* only the thread that has the context makes it again */
        surface_changed = 0;
        window = pending_window;
        pthread_mutex_unlock(&lock);
        make_surface();
        return;
    }
    pthread_mutex_unlock(&lock);
}

int platform_frame(void) {
    eglSwapBuffers(dpy, surf);
    if (gl_moved) wait_for_surface();   /* the drawing thread: waits while paused, makes a new window's surface */
    /* black bars: the game clears only its own area */
    glDisable(GL_SCISSOR_TEST);
    GLfloat old[4]; glGetFloatv(GL_COLOR_CLEAR_VALUE, old);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(old[0], old[1], old[2], old[3]);
    return 1;
}

int platform_pump(void) {
    hand_over_if_asked();
    wait_for_surface();
    return !quitting;
}

/* ------------------------------------------------------------------ text prompt */
static pthread_mutex_t text_lock = PTHREAD_MUTEX_INITIALIZER;
static int text_state;     /* 0 none, 1 waiting, 2 answered ok, 3 cancelled */
static char text_answer[256];

static JNIEnv *env_for_thread(void) {
    JNIEnv *env;
    if ((*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) (*jvm)->AttachCurrentThread(jvm, &env, NULL);
    return env;
}

void platform_text_prompt(const char *initial) {
    pthread_mutex_lock(&text_lock); text_state = 1; pthread_mutex_unlock(&text_lock);
    JNIEnv *env = env_for_thread();
    jclass k = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetMethodID(env, k, "showTextPrompt", "(Ljava/lang/String;)V");
    jstring s = (*env)->NewStringUTF(env, initial);
    (*env)->CallVoidMethod(env, activity, m, s);
    (*env)->DeleteLocalRef(env, s);
    (*env)->DeleteLocalRef(env, k);
}

int platform_text_poll(char *buf, size_t n) {
    int r = 0;
    pthread_mutex_lock(&text_lock);
    if (text_state == 2) { snprintf(buf, n, "%s", text_answer); r = 1; text_state = 0; }
    else if (text_state == 3) { r = -1; text_state = 0; }
    pthread_mutex_unlock(&text_lock);
    return r;
}

/* ------------------------------------------------------------------ JNI */
static char so_path[1024], exe_path[1024], bundle_path[1024], docs_path[1024];

static void *game_thread(void *p) {
    (void)p;
    extern int gl_es2; extern int game_uses_es2_exe(const char *, const char *);
    gl_es2 = game_uses_es2_exe(so_path, exe_path);
    egl_init();
    game_start(so_path, exe_path, bundle_path, docs_path);
    return NULL;
}

#define JNIFN(name) Java_com_hcode91_pocketkiln_IosGameActivity_##name

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *r) { (void)r; jvm = vm; return JNI_VERSION_1_6; }

extern FILE *rt_log_file;

JNIEXPORT void JNICALL JNIFN(nativeStart)(JNIEnv *env, jobject self, jstring so, jstring exe, jstring bundle, jstring docs,
                                          jstring log) {
    activity = (*env)->NewGlobalRef(env, self);
    const char *l = (*env)->GetStringUTFChars(env, log, NULL);
    rt_log_file = fopen(l, "w");
    (*env)->ReleaseStringUTFChars(env, log, l);
    if (rt_log_file) fputs("[pocketkiln] log: iPhone player\n", rt_log_file);
    const char *g = (*env)->GetStringUTFChars(env, so, NULL);
    snprintf(so_path, sizeof so_path, "%s", g);
    (*env)->ReleaseStringUTFChars(env, so, g);
    const char *e = (*env)->GetStringUTFChars(env, exe, NULL), *b = (*env)->GetStringUTFChars(env, bundle, NULL),
               *d = (*env)->GetStringUTFChars(env, docs, NULL);
    snprintf(exe_path, sizeof exe_path, "%s", e); snprintf(bundle_path, sizeof bundle_path, "%s", b);
    snprintf(docs_path, sizeof docs_path, "%s", d);
    (*env)->ReleaseStringUTFChars(env, exe, e); (*env)->ReleaseStringUTFChars(env, bundle, b);
    (*env)->ReleaseStringUTFChars(env, docs, d);
    mkdir(docs_path, 0755);
    pthread_mutex_lock(&lock);
    while (!pending_window) pthread_cond_wait(&cond, &lock);   /* the surface first */
    window = pending_window; surface_changed = 0;
    pthread_mutex_unlock(&lock);
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16 << 20);
    pthread_create(&t, &at, game_thread, NULL);
}

JNIEXPORT void JNICALL JNIFN(nativeSurface)(JNIEnv *env, jobject self, jobject surface) {
    (void)self;
    pthread_mutex_lock(&lock);
    pending_window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    surface_changed = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
}

JNIEXPORT void JNICALL JNIFN(nativePause)(JNIEnv *env, jobject self, jboolean p) {
    (void)env; (void)self;
    pthread_mutex_lock(&lock); paused = p; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    al_pause(p);
}

JNIEXPORT void JNICALL JNIFN(nativeTouch)(JNIEnv *env, jobject self, jint id, jint action, jfloat x, jfloat y) {
    (void)env; (void)self;
    float lx, ly; gl_to_logical(x, y, &lx, &ly);
    ui_touch(id + 1, action, lx, ly);
}

JNIEXPORT void JNICALL JNIFN(nativeTilt)(JNIEnv *env, jobject self, jfloat x, jfloat y, jfloat z) {
    (void)env; (void)self;
    accel_x = x; accel_y = y; accel_z = z;
}

JNIEXPORT void JNICALL JNIFN(nativeTextResult)(JNIEnv *env, jobject self, jboolean ok, jstring text) {
    (void)self;
    pthread_mutex_lock(&text_lock);
    if (ok && text) {
        const char *t = (*env)->GetStringUTFChars(env, text, NULL);
        snprintf(text_answer, sizeof text_answer, "%s", t);
        (*env)->ReleaseStringUTFChars(env, text, t);
        text_state = 2;
    } else text_state = 3;
    pthread_mutex_unlock(&text_lock);
}

void platform_init(int w, int h) { (void)w; (void)h; }

/* ------------------------------------------------------------------ AAC for audio queues: the phone's decoder
 * (MediaCodec), fed one packet at a time; the PCM it has ready comes back (it runs a packet or two behind) */
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <string.h>
typedef struct { AMediaCodec *mc; int rate, ch; int64_t pts; } AacDec;
void *platform_aac_open(const unsigned char *asc, int len, int rate, int channels) {
    AMediaCodec *mc = AMediaCodec_createDecoderByType("audio/mp4a-latm");
    if (!mc) return NULL;
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, rate > 0 ? rate : 44100);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, channels > 0 ? channels : 2);
    AMediaFormat_setInt32(f, "is-adts", 0);
    AMediaFormat_setBuffer(f, "csd-0", (void *)asc, (size_t)len);
    media_status_t st = AMediaCodec_configure(mc, f, NULL, NULL, 0);
    AMediaFormat_delete(f);
    if (st != AMEDIA_OK || AMediaCodec_start(mc) != AMEDIA_OK) { AMediaCodec_delete(mc); return NULL; }
    AacDec *d = calloc(1, sizeof *d);
    d->mc = mc; d->rate = rate > 0 ? rate : 44100; d->ch = channels > 0 ? channels : 2;
    rt_log("[audio] AAC through the phone's decoder (%d Hz, %d channel(s))", d->rate, d->ch);
    return d;
}
int platform_aac_decode(void *p, const unsigned char *pkt, int len, short *out, int max, int *rate, int *ch) {
    AacDec *d = p;
    ssize_t i = AMediaCodec_dequeueInputBuffer(d->mc, 20000);
    if (i >= 0) {
        size_t cap = 0;
        uint8_t *b = AMediaCodec_getInputBuffer(d->mc, (size_t)i, &cap);
        size_t n = (size_t)len < cap ? (size_t)len : cap;
        if (b) memcpy(b, pkt, n);
        AMediaCodec_queueInputBuffer(d->mc, (size_t)i, 0, n, (uint64_t)d->pts, 0);
        d->pts += 1024LL * 1000000 / d->rate;
    }
    int got = 0;
    for (;;) {
        AMediaCodecBufferInfo info;
        ssize_t o = AMediaCodec_dequeueOutputBuffer(d->mc, &info, got ? 0 : 3000);
        if (o >= 0) {
            size_t sz = 0;
            uint8_t *b = AMediaCodec_getOutputBuffer(d->mc, (size_t)o, &sz);
            int n = info.size / 2;
            if (n > max - got) n = max - got;
            if (b && n > 0) { memcpy(out + got, b + info.offset, (size_t)n * 2); got += n; }
            AMediaCodec_releaseOutputBuffer(d->mc, (size_t)o, false);
            continue;
        }
        if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *f = AMediaCodec_getOutputFormat(d->mc);
            int32_t v;
            if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &v)) d->rate = v;
            if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &v)) d->ch = v;
            AMediaFormat_delete(f);
            continue;
        }
        if (o == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        break;
    }
    *rate = d->rate; *ch = d->ch;
    return got;
}
void platform_aac_close(void *p) {
    AacDec *d = p;
    AMediaCodec_stop(d->mc);
    AMediaCodec_delete(d->mc);
    free(d);
}
