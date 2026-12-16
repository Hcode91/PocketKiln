// PocketKiln - Android platform layer: EGL on the game SurfaceView, AAudio output, touch/gamepad input.
// SPDX-License-Identifier: MIT
#include "platform.h"
#include "perf_flags.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "PocketKiln", __VA_ARGS__)

namespace kplat {

// --- state shared with the JNI side ---
static std::mutex g_win_mu;
static std::condition_variable g_win_cv;
static ANativeWindow* g_window = nullptr;
static bool g_window_changed = false;
static std::atomic<uint32_t> g_pad_buttons{0};
static std::atomic<int32_t> g_lx{0}, g_ly{0}, g_rx{0}, g_ry{0}, g_lt{0}, g_rt{0};
static std::atomic<bool> g_keys[256];
static std::atomic<int32_t> g_mdx{0}, g_mdy{0}, g_mwheel{0};
static std::atomic<uint32_t> g_mbuttons{0};
static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_paused{false};
static std::atomic<int64_t> g_frame_ns{0};   // the shortest time between frames shown (0: as fast as the screen)

void android_set_window(ANativeWindow* w) {
    std::lock_guard<std::mutex> lk(g_win_mu);
    if (g_window) ANativeWindow_release(g_window);
    g_window = w;
    g_window_changed = true;
    g_win_cv.notify_all();
}
void android_set_pad(uint32_t buttons, int lx, int ly, int rx, int ry, int lt, int rt) {
    g_pad_buttons = buttons; g_lx = lx; g_ly = ly; g_rx = rx; g_ry = ry; g_lt = lt; g_rt = rt;
}
void android_set_key(int vk, bool down) { if (vk >= 0 && vk < 256) g_keys[vk] = down; }
// the on-screen keyboard's text, waiting for the game's message loop (see platform.h: text_take)
static std::mutex g_text_mu;
static std::deque<uint32_t> g_text;
void android_type(uint32_t v) { std::lock_guard<std::mutex> lk(g_text_mu); if (g_text.size() < 4096) g_text.push_back(v); }
void android_mouse_move(int dx, int dy) { g_mdx += dx; g_mdy += dy; }
static std::atomic<bool> g_mabs{false};
static std::atomic<float> g_max{0}, g_may{0};
void android_mouse_to(float x, float y) { g_max = x; g_may = y; g_mabs = true; }
void android_mouse_button(int i, bool down) {
    if (i < 0 || i > 2) return;
    if (down) g_mbuttons |= 1u << i; else g_mbuttons &= ~(1u << i);
}
void android_mouse_wheel(int clicks) { g_mwheel += clicks; }
void android_quit() { g_quit = true; }
void android_pause(bool p) { g_paused = p; }
void android_frame_limit(int fps) { g_frame_ns = fps > 0 ? 1000000000LL / fps : 0; }
// the game's "Performance (testing)" switches (perf_flags.h), set before the game starts
static std::atomic<uint32_t> g_perf_flags{0};
void android_perf_flags(uint32_t f) {
    g_perf_flags = f;
    if (f) LOGI("performance switches on: %#x", f);
}
uint32_t perf_flags() { return g_perf_flags.load(std::memory_order_relaxed); }

// --- EGL ---
static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLConfig g_cfg = nullptr;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static int g_w = 0, g_h = 0;

static bool make_surface() {
    std::unique_lock<std::mutex> lk(g_win_mu);
    g_win_cv.wait(lk, [] { return g_window != nullptr || g_quit; });
    if (!g_window) return false;
    if (g_surf != EGL_NO_SURFACE) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(g_dpy, g_surf);
    }
    g_surf = eglCreateWindowSurface(g_dpy, g_cfg, g_window, nullptr);
    g_window_changed = false;
    if (g_surf == EGL_NO_SURFACE) { LOGI("eglCreateWindowSurface failed %x", eglGetError()); return false; }
    eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx);
    eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &g_w);
    eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &g_h);
    eglSwapInterval(g_dpy, 1);
    LOGI("surface %dx%d", g_w, g_h);
    return true;
}

bool gl_init(int, int) {
    if (g_ctx != EGL_NO_CONTEXT) return true;
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(g_dpy, nullptr, nullptr);
    EGLint attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8,
                     EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, attr, &g_cfg, 1, &n) || n == 0) { LOGI("no EGL config"); return false; }
    EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, cattr);
    if (g_ctx == EGL_NO_CONTEXT) { LOGI("eglCreateContext failed"); return false; }
    return make_surface();
}

void gl_release() {
    if (g_dpy != EGL_NO_DISPLAY) eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}
bool gl_acquire() {
    return g_dpy != EGL_NO_DISPLAY && g_ctx != EGL_NO_CONTEXT && g_surf != EGL_NO_SURFACE &&
           eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx) == EGL_TRUE;
}
bool gl_acquire_shared() {
    if (g_dpy == EGL_NO_DISPLAY || g_ctx == EGL_NO_CONTEXT) return false;
    EGLint cattr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext sctx = eglCreateContext(g_dpy, g_cfg, g_ctx, cattr);
    if (sctx == EGL_NO_CONTEXT) return false;
    if (eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, sctx) == EGL_TRUE) return true;
    EGLint pb_cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                            EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig pb_cfg = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, pb_cfg_attr, &pb_cfg, 1, &n) || n == 0) return false;
    EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface ssurf = eglCreatePbufferSurface(g_dpy, pb_cfg, pb);
    return ssurf != EGL_NO_SURFACE && eglMakeCurrent(g_dpy, ssurf, ssurf, sctx) == EGL_TRUE;
}

void gl_swap() {
    // the "Limit to 60 fps" option: a game that runs one step per frame shown runs at the speed it was made for on a
    // 120 Hz screen (the app also asks the screen for 60 Hz, which keeps the frames evenly spaced)
    if (int64_t step = g_frame_ns.load()) {
        using clk = std::chrono::steady_clock;
        static clk::time_point next{};
        clk::time_point now = clk::now();
        if (next.time_since_epoch().count() == 0 || now - next > std::chrono::milliseconds(100)) next = now;   // start, or fell behind
        if (next > now) std::this_thread::sleep_until(next);
        next += std::chrono::nanoseconds(step);
    }
    // "Tell the GPU depth isn't needed": the screen's depth and stencil are never read after the frame, so a
    // tile-based GPU (Mali) needn't write them out to memory
    if (perf_flags() & PERF_TILE_DISCARD) {
        GLint fb = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        const GLenum att[2] = {GL_DEPTH, GL_STENCIL};
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, att);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fb);
    }
    eglSwapBuffers(g_dpy, g_surf);
    while (g_paused && !g_quit) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    bool changed;
    { std::lock_guard<std::mutex> lk(g_win_mu); changed = g_window_changed; }
    if (changed) make_surface();
}
int surface_width() { return g_w; }
int surface_height() { return g_h; }

// --- input ---
void poll() {}
Pad pad() {
    Pad p;
    p.buttons = (uint16_t)g_pad_buttons.load();
    p.lx = (int16_t)g_lx.load(); p.ly = (int16_t)g_ly.load();
    p.rx = (int16_t)g_rx.load(); p.ry = (int16_t)g_ry.load();
    p.lt = (uint8_t)g_lt.load(); p.rt = (uint8_t)g_rt.load();
    return p;
}
bool key_down(int vk) { return vk >= 0 && vk < 256 && g_keys[vk]; }
uint32_t text_take() {
    std::lock_guard<std::mutex> lk(g_text_mu);
    if (g_text.empty()) return 0;
    uint32_t v = g_text.front();
    g_text.pop_front();
    return v;
}
Mouse mouse_take() {
    Mouse m;
    m.dx = g_mdx.exchange(0);
    m.dy = g_mdy.exchange(0);
    m.wheel = g_mwheel.exchange(0);
    m.buttons = g_mbuttons;
    if (g_mabs.exchange(false)) { m.abs = true; m.ax = g_max; m.ay = g_may; }
    return m;
}
bool quit_requested() { return g_quit; }
void* native_window() {
    std::unique_lock<std::mutex> lk(g_win_mu);
    g_win_cv.wait(lk, [] { return g_window != nullptr || g_quit; });
    return g_window;
}
bool take_shot_request() { return false; }
bool paused() { return g_paused; }
bool display_size(int* w, int* h) {
    std::unique_lock<std::mutex> lk(g_win_mu);
    g_win_cv.wait_for(lk, std::chrono::seconds(3), [] { return g_window != nullptr || g_quit; });
    if (!g_window) return false;
    int a = ANativeWindow_getWidth(g_window), b = ANativeWindow_getHeight(g_window);
    if (a <= 0 || b <= 0) return false;
    *w = std::max(a, b);
    *h = std::min(a, b);
    return true;
}

// --- audio (AAudio, blocking writes pace the mixer) ---
static AAudioStream* g_stream = nullptr;
static int g_audio_rate = 44100;
void audio_init(int rate) {
    g_audio_rate = rate;
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) { LOGI("audio: couldn't create an AAudio builder"); return; }
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setSampleRate(b, rate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &g_stream);
    if (r == AAUDIO_OK) {
        AAudioStream_setBufferSizeInFrames(g_stream, AAudioStream_getFramesPerBurst(g_stream) * 4);
        aaudio_result_t s = AAudioStream_requestStart(g_stream);
        LOGI("audio: stream open, %d Hz, burst %d, start %s", AAudioStream_getSampleRate(g_stream),
             AAudioStream_getFramesPerBurst(g_stream), AAudio_convertResultToText(s));
    } else {
        LOGI("audio: couldn't open the stream: %s", AAudio_convertResultToText(r));
        g_stream = nullptr;
    }
    AAudioStreamBuilder_delete(b);
}
void audio_write(const int16_t* s, int frames) {
    if (!g_stream) { std::this_thread::sleep_for(std::chrono::microseconds(frames * 1000000LL / 44100)); return; }
    aaudio_result_t r = AAudioStream_write(g_stream, s, frames, 200 * 1000000LL);
    if (r < 0) {
        static int errors = 0;
        if (errors++ < 20) LOGI("audio: write failed: %s", AAudio_convertResultToText(r));
        if (r == AAUDIO_ERROR_DISCONNECTED || r == AAUDIO_ERROR_INVALID_STATE) {
            // the output went away (headphones, Bluetooth, another app): open a new stream on the current output
            AAudioStream_close(g_stream);
            g_stream = nullptr;
            audio_init(g_audio_rate);
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(frames * 1000000LL / g_audio_rate));
        }
    }
}
int audio_queued_frames() { return 0; }

bool draw_enabled() { return true; }
void on_frame(int) {}

} // namespace kplat
