// PocketKiln - the PS2 player on Android (libkilnps2.so): the PS2 runtime (kiln/runtimeps2) with the phone's side of
// it for Ps2GameActivity: the game's library loaded and started on a thread of its own, the GS drawn with
// OpenGL ES to the activity's Surface (or in software and copied to it, on a GPU without framebuffer fetch), and the pad from the on-screen buttons or a controller.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <aaudio/AAudio.h>
#include <EGL/egl.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "ee_internal.h"

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

std::mutex g_win_m;
ANativeWindow* g_win = nullptr;
int g_win_w = 0, g_win_h = 0;
std::atomic<bool> g_paused{false};

// ---- OpenGL ES for the GPU renderer (called on its thread) ----
// The window can come and go (the activity's surface): a pbuffer stands in while there's none. The surface follows
// g_win at the start of each frame; when the activity loses its surface it waits (a little) for the renderer to let go.
// While there is a window it stays the current surface: changing surfaces for every picture makes the driver finish
// everything it has been given each time.
EGLDisplay g_dpy = EGL_NO_DISPLAY;
EGLConfig g_cfg = nullptr;
EGLContext g_ctx = EGL_NO_CONTEXT;
EGLSurface g_pb = EGL_NO_SURFACE, g_ws = EGL_NO_SURFACE;
ANativeWindow* g_ws_win = nullptr;   // the window g_ws draws to
bool g_ws_current = false;           // g_ws is the current surface (else the pbuffer)
std::condition_variable g_win_cv;

bool gl_init() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g_dpy, nullptr, nullptr)) return false;
    const EGLint attr[] = {EGL_RENDERABLE_TYPE, 0x40 /* ES3 */, EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                           EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, attr, &g_cfg, 1, &n) || n == 0) return false;
    const EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, cattr);
    if (g_ctx == EGL_NO_CONTEXT) return false;
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    g_pb = eglCreatePbufferSurface(g_dpy, g_cfg, pb);
    return g_pb != EGL_NO_SURFACE && eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx);
}

void gl_drop_window() {   // (g_win_m held)
    if (g_ws == EGL_NO_SURFACE) return;
    eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx);
    g_ws_current = false;
    eglDestroySurface(g_dpy, g_ws);
    g_ws = EGL_NO_SURFACE;
    g_ws_win = nullptr;
    g_win_cv.notify_all();
}

bool gl_begin(int* w, int* h) {
    std::lock_guard<std::mutex> g(g_win_m);
    if (g_ws_win != g_win) gl_drop_window();
    if (!g_win || g_paused) return false;
    if (g_ws == EGL_NO_SURFACE) {
        g_ws = eglCreateWindowSurface(g_dpy, g_cfg, g_win, nullptr);
        if (g_ws == EGL_NO_SURFACE) return false;
        g_ws_win = g_win;
    }
    if (!g_ws_current) {
        if (!eglMakeCurrent(g_dpy, g_ws, g_ws, g_ctx)) { gl_drop_window(); return false; }
        g_ws_current = true;
        eglSwapInterval(g_dpy, 0);   // the game paces itself
    }
    EGLint ww = 0, wh = 0;
    eglQuerySurface(g_dpy, g_ws, EGL_WIDTH, &ww);
    eglQuerySurface(g_dpy, g_ws, EGL_HEIGHT, &wh);
    *w = ww; *h = wh;
    if (ww > 0 && wh > 0) return true;
    eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx);
    g_ws_current = false;
    return false;
}

void gl_end() {
    std::lock_guard<std::mutex> g(g_win_m);
    if (g_ws != EGL_NO_SURFACE && !eglSwapBuffers(g_dpy, g_ws)) gl_drop_window();
}

const ps2::GsGl g_android_gl = {gl_init, gl_begin, gl_end};

// a frame (RGBA8) into the window (the software renderer)
void present(const uint32_t* px, int w, int h) {
    std::lock_guard<std::mutex> g(g_win_m);
    if (!g_win || g_paused) return;
    if (g_win_w != w || g_win_h != h) {
        ANativeWindow_setBuffersGeometry(g_win, w, h, WINDOW_FORMAT_RGBA_8888);
        g_win_w = w; g_win_h = h;
    }
    ANativeWindow_Buffer b;
    if (ANativeWindow_lock(g_win, &b, nullptr) != 0) return;
    int rows = std::min(h, (int)b.height), cols = std::min(w, (int)b.width);
    for (int y = 0; y < rows; ++y) std::memcpy((uint8_t*)b.bits + (size_t)y * b.stride * 4, px + (size_t)y * w, (size_t)cols * 4);
    ANativeWindow_unlockAndPost(g_win);
}

// the game's sound: the phone's output asks the runtime's mixer for it as it plays (48 kHz stereo)
AAudioStream* g_stream = nullptr;
aaudio_data_callback_result_t audio_cb(AAudioStream*, void*, void* data, int32_t frames) {
    if (g_paused) std::memset(data, 0, (size_t)frames * 4);
    else ps2::audio_mix((int16_t*)data, frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
void start_audio() {
    AAudioStreamBuilder* b = nullptr;
    if (g_stream || AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    AAudioStreamBuilder_setDataCallback(b, audio_cb, nullptr);
    if (AAudioStreamBuilder_openStream(b, &g_stream) == AAUDIO_OK) AAudioStream_requestStart(g_stream);
    else { g_stream = nullptr; std::fprintf(stderr, "[ps2 host] no sound output\n"); }
    AAudioStreamBuilder_delete(b);
}
} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps2GameActivity_nativeStart(JNIEnv* env, jobject, jstring jlib, jstring jdisc, jstring jsave, jstring jlog) {
    std::string lib = jstr(env, jlib), disc = jstr(env, jdisc), save = jstr(env, jsave), logp = jstr(env, jlog);
    if (FILE* f = freopen(logp.c_str(), "w", stderr)) setvbuf(f, nullptr, _IOLBF, 0);
    std::thread([lib, disc, save] {
        void* h = dlopen(lib.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            std::fprintf(stderr, "[ps2 host] couldn't load the game's library: %s\n", dlerror());
            __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "PS2: couldn't load %s: %s", lib.c_str(), dlerror());
            return;
        }
        auto table = (const EeTableEntry*)dlsym(h, "ee_table");
        auto count = (const unsigned*)dlsym(h, "ee_table_n");
        auto overlays = (const EeOverlay* const*)dlsym(h, "ee_overlays");
        if (!table || !count) { std::fprintf(stderr, "[ps2 host] the game's library has no function table\n"); return; }
        ps2::g_gs_host.gl = &g_android_gl;
        if (!ps2::gs_use_gpu()) ps2::g_gs_host.frame = present;   // no framebuffer fetch: in software
        ps2::g_save_dir = save;
        start_audio();
        std::fprintf(stderr, "[ps2 host] %u functions; starting from %s\n", *count, disc.c_str());
        std::string err = ps2::boot("", disc, table, *count, overlays);
        std::fprintf(stderr, "[ps2 host] the game ended%s%s\n", err.empty() ? "" : ": ", err.c_str());
        std::fflush(stderr);
    }).detach();
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps2GameActivity_nativeSurface(JNIEnv* env, jobject, jobject surface) {
    std::unique_lock<std::mutex> g(g_win_m);
    if (g_win) ANativeWindow_release(g_win);
    g_win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    g_win_w = g_win_h = 0;
    // the GPU renderer still has the old window: give it a moment to let go (it does at its next frame)
    if (g_ws != EGL_NO_SURFACE && g_ws_win != g_win)
        g_win_cv.wait_for(g, std::chrono::milliseconds(250), [] { return g_ws == EGL_NO_SURFACE || g_ws_win == g_win; });
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps2GameActivity_nativePause(JNIEnv*, jobject, jboolean paused) { g_paused = paused; }

// buttons: the pad's two button bytes as pressed bits (SELECT 0x01 .. LEFT 0x80, L2 0x100 .. SQUARE 0x8000);
// sticks 0..255 (128 centred)
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps2GameActivity_nativePad(JNIEnv*, jobject, jint buttons, jint lx, jint ly, jint rx, jint ry) {
    ps2::g_pad_buttons = (uint16_t)~buttons;
    ps2::g_pad_axes[0] = (uint8_t)rx;
    ps2::g_pad_axes[1] = (uint8_t)ry;
    ps2::g_pad_axes[2] = (uint8_t)lx;
    ps2::g_pad_axes[3] = (uint8_t)ly;
}
