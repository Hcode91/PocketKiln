// PocketKiln - the PS3 player on Android (libkilnps3.so): the PS3 runtime (kiln/runtimeppc) with the phone's side of
// it for Ps3GameActivity: the game's library loaded and started on a thread of its own, each flipped frame drawn on
// the activity's Surface (drawn with OpenGL ES by the GPU renderer, else copied in), cellAudio's mix played through AAudio, and the pad from the on-screen buttons or a controller.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ppu_host.h"
#include "spu_core.h"

namespace ps3 { extern void (*g_audio_sink)(const float* stereo, int frames); }
using namespace ps3;

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

// ---------------------------------------------------------------- picture
std::mutex g_win_m;
ANativeWindow* g_win = nullptr;
uint32_t g_win_w = 0, g_win_h = 0;
std::atomic<bool> g_paused{false};

// X8R8G8B8, big-endian in guest memory (bytes X R G B), into the window's RGBA rows
void present(const uint8_t* px, uint32_t w, uint32_t h, uint32_t pitch) {
    std::lock_guard<std::mutex> g(g_win_m);
    if (!g_win || g_paused) return;
    if (g_win_w != w || g_win_h != h) {
        ANativeWindow_setBuffersGeometry(g_win, (int32_t)w, (int32_t)h, WINDOW_FORMAT_RGBA_8888);
        g_win_w = w; g_win_h = h;
    }
    ANativeWindow_Buffer b;
    if (ANativeWindow_lock(g_win, &b, nullptr) != 0) return;
    uint32_t rows = std::min<uint32_t>(h, (uint32_t)b.height), cols = std::min<uint32_t>(w, (uint32_t)b.width);
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* s = px + (size_t)y * pitch;
        uint8_t* d = (uint8_t*)b.bits + (size_t)y * b.stride * 4;
        for (uint32_t x = 0; x < cols; ++x) {
            d[4 * x] = s[4 * x + 1];
            d[4 * x + 1] = s[4 * x + 2];
            d[4 * x + 2] = s[4 * x + 3];
            d[4 * x + 3] = 255;
        }
    }
    ANativeWindow_unlockAndPost(g_win);
}

// ---------------------------------------------------------------- the GPU renderer's GL (on the RSX thread)
// The window can come and go (the activity's surface): a pbuffer stands in while there's none. The surface the
// renderer draws to follows g_win at the start of each frame; when the activity loses its surface it waits (a
// little) for the renderer to let go of it.
EGLDisplay g_dpy = EGL_NO_DISPLAY;
EGLConfig g_cfg = nullptr;
EGLContext g_ctx = EGL_NO_CONTEXT;
EGLSurface g_pb = EGL_NO_SURFACE, g_ws = EGL_NO_SURFACE;
ANativeWindow* g_ws_win = nullptr;   // the window g_ws draws to
std::atomic<bool> g_gl_up{false};
std::condition_variable g_win_cv;

bool gl_init() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g_dpy, nullptr, nullptr)) return false;
    EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                     EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, attr, &g_cfg, 1, &n) || n == 0) return false;
    EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, cattr);
    if (g_ctx == EGL_NO_CONTEXT) return false;
    EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    g_pb = eglCreatePbufferSurface(g_dpy, g_cfg, pb);
    if (g_pb == EGL_NO_SURFACE || !eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx)) return false;
    g_gl_up = true;
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS3: drawing with OpenGL ES");
    return true;
}

void gl_drop_window() {   // (g_win_m held)
    if (g_ws == EGL_NO_SURFACE) return;
    eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx);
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
    if (!eglMakeCurrent(g_dpy, g_ws, g_ws, g_ctx)) { gl_drop_window(); return false; }
    eglSwapInterval(g_dpy, 0);   // the game paces itself (and the RSX thread mustn't wait on the display)
    EGLint ww = 0, wh = 0;
    eglQuerySurface(g_dpy, g_ws, EGL_WIDTH, &ww);
    eglQuerySurface(g_dpy, g_ws, EGL_HEIGHT, &wh);
    *w = ww; *h = wh;
    return ww > 0 && wh > 0;
}

void gl_end() {
    std::lock_guard<std::mutex> g(g_win_m);
    if (g_ws != EGL_NO_SURFACE && !eglSwapBuffers(g_dpy, g_ws)) gl_drop_window();
    if (g_ws != EGL_NO_SURFACE) eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx);   // off the window between frames
}

const GlHost g_android_gl = {gl_init, gl_begin, gl_end};

// ---------------------------------------------------------------- sound: a ring of 48 kHz stereo floats
constexpr size_t RING = 48000;   // a second
std::vector<float> g_ring(RING * 2);
std::atomic<size_t> g_rd{0}, g_wr{0};
AAudioStream* g_stream = nullptr;

void sink(const float* stereo, int frames) {
    size_t wr = g_wr.load(), rd = g_rd.load();
    for (int i = 0; i < frames; ++i) {
        if (wr - rd >= RING - 1) break;   // full: the player is behind, drop the rest
        size_t k = wr % RING;
        g_ring[2 * k] = stereo[2 * i];
        g_ring[2 * k + 1] = stereo[2 * i + 1];
        ++wr;
    }
    g_wr.store(wr);
}

aaudio_data_callback_result_t audio_cb(AAudioStream*, void*, void* data, int32_t frames) {
    float* out = (float*)data;
    size_t rd = g_rd.load(), wr = g_wr.load();
    for (int32_t i = 0; i < frames; ++i) {
        if (rd < wr && !g_paused) {
            size_t k = rd % RING;
            out[2 * i] = g_ring[2 * k];
            out[2 * i + 1] = g_ring[2 * k + 1];
            ++rd;
        } else {
            out[2 * i] = out[2 * i + 1] = 0;
        }
    }
    g_rd.store(rd);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void start_audio() {
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(b, audio_cb, nullptr);
    if (AAudioStreamBuilder_openStream(b, &g_stream) == AAUDIO_OK) AAudioStream_requestStart(g_stream);
    AAudioStreamBuilder_delete(b);
    g_audio_sink = sink;
}
} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps3GameActivity_nativeStart(JNIEnv* env, jobject, jstring jlib, jstring jeboot, jstring jgame, jstring jsave,
                                                         jstring jlog) {
    std::string lib = jstr(env, jlib), eboot = jstr(env, jeboot), game = jstr(env, jgame), save = jstr(env, jsave), logp = jstr(env, jlog);
    // the runtime logs to stderr: the game's log file
    if (FILE* f = freopen(logp.c_str(), "w", stderr)) setvbuf(f, nullptr, _IOLBF, 0);
    std::thread([lib, eboot, game, save] {
        void* h = dlopen(lib.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            std::fprintf(stderr, "[ps3 host] couldn't load the game's library: %s\n", dlerror());
            __android_log_print(ANDROID_LOG_ERROR, "PocketKiln", "PS3: couldn't load %s: %s", lib.c_str(), dlerror());
            return;
        }
        auto table = (const PpuTableEntry*)dlsym(h, "ppu_table");
        auto count = (const unsigned*)dlsym(h, "ppu_table_n");
        if (!table || !count) {
            std::fprintf(stderr, "[ps3 host] the game's library has no function table\n");
            return;
        }
        g_ppu_table = table;
        g_ppu_table_n = *count;
        // the SPU programs as native code (games built before there was any have none: the interpreter runs them)
        auto secs = (const SpuSection*)dlsym(h, "spu_sections");
        auto nsecs = (const unsigned*)dlsym(h, "spu_sections_n");
        if (secs && nsecs) { g_spu_sections = secs; g_spu_sections_n = *nsecs; }
        g_present = present;
        g_gl_host = &g_android_gl;
        start_audio();
        std::fprintf(stderr, "[ps3 host] %u functions, %u SPU code sections; starting %s from %s\n", g_ppu_table_n, g_spu_sections_n, eboot.c_str(),
                     game.c_str());
        std::string err = ps3_boot(eboot, game, save);
        std::fprintf(stderr, "[ps3 host] the game ended%s%s\n", err.empty() ? "" : ": ", err.c_str());
        std::fflush(stderr);
    }).detach();
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps3GameActivity_nativeSurface(JNIEnv* env, jobject, jobject surface) {
    std::unique_lock<std::mutex> g(g_win_m);
    if (g_win) ANativeWindow_release(g_win);
    g_win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    g_win_w = g_win_h = 0;
    // the GPU renderer still drawing to the old window: give it a moment to let go (it does at its next frame)
    if (g_gl_up && g_ws != EGL_NO_SURFACE && g_ws_win != g_win)
        g_win_cv.wait_for(g, std::chrono::milliseconds(250), [] { return g_ws == EGL_NO_SURFACE || g_ws_win == g_win; });
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps3GameActivity_nativePause(JNIEnv*, jobject, jboolean paused) { g_paused = paused; }

// The next trophy unlocked since the last one asked for (its place in the set), or -1
extern "C" JNIEXPORT jint JNICALL
Java_com_hcode91_pocketkiln_Ps3GameActivity_nativePollTrophy(JNIEnv*, jobject) { return trophy_poll(); }

// buttons: CELL_PAD digital1 << 8 | digital2; sticks 0..255 (128 centred)
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps3GameActivity_nativePad(JNIEnv*, jobject, jint buttons, jint lx, jint ly, jint rx, jint ry) {
    g_pad_buttons = (uint32_t)buttons;
    g_pad_sticks = (uint32_t)(rx & 255) << 24 | (uint32_t)(ry & 255) << 16 | (uint32_t)(lx & 255) << 8 | (uint32_t)(ly & 255);
}
