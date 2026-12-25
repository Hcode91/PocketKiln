// PocketKiln - desktop test harness platform layer (headless EGL pbuffer, scripted input, PNG frame dumps).
// SPDX-License-Identifier: MIT
//
// Environment:
//   KILN_SHOT_DIR     folder for screenshots (default ./shots)
//   KILN_SHOT_EVERY   screenshot every N frames (default 60, 0 = off)
//   KILN_KEYS_AT      "seconds:vk:down,..." keys by the clock (a game waiting for a key shows no frames)
//   KILN_SKIP_DRAW    1 = only draw the frames that get screenshotted (runs much faster)
//   KILN_MAX_FRAMES   exit after N frames (default 0 = never)
//   KILN_QUIT_FRAME   ask the game to quit at that frame, as the Quit button does on the phone
//   KILN_INPUT        "frame:BUTTON:1,frame:BUTTON:0,..."  BUTTON = A B X Y START BACK UP DOWN LEFT RIGHT LB RB, LX LY RX RY (-100..100), LT RT (0..100) or vk<num>
//   KILN_CONTROL      a file checked every frame for commands while the game runs (it's removed once read), one a line:
//                     click X Y (surface pixels), rclick X Y, point X Y, move DX DY, rdown/rup BUTTON, key VK, type TEXT, tap VK (typed key), shot (writes <shot dir>/now.png), report (thread report)
#include "../runtime/platform.h"
#include "../runtime/perf_flags.h"

// 32-bit runtime hooks; the 64-bit runner (which shares this file) has none of them
namespace krt {
__attribute__((weak)) void warp_request(const std::string& writes, const std::string& when);
__attribute__((weak)) uint32_t peek_guest(uint32_t a, uint32_t size);
__attribute__((weak)) void dump_guest_ring();
}

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
extern "C" void kiln_prof_dump() __attribute__((weak));
extern "C" volatile int kiln_prof_enabled __attribute__((weak));
extern "C" void kiln_protect_now() __attribute__((weak));
extern "C" int kiln_cursor_shown() __attribute__((weak));   // asked each frame, as the phone's touch controls do

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../../third_party/stb/stb_image_write.h"

#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#include <atomic>
#include <deque>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" int kiln_menu_tap(float, float);
namespace kplat {

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static int g_w = 640, g_h = 480;
static Pad g_pad;
static bool g_keys[256];
static int g_frame = 0;
static double g_audio_t0 = 0;
static std::atomic<long long> g_audio_written{0};

struct Ev { int frame; std::string what; int down; bool used = false; };
static std::vector<Ev> g_events;

static double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void parse_input() {
    const char* s = getenv("KILN_INPUT");
    if (!s) return;
    std::string all = s;
    size_t i = 0;
    while (i < all.size()) {
        size_t j = all.find(',', i);
        if (j == std::string::npos) j = all.size();
        std::string e = all.substr(i, j - i);
        size_t a = e.find(':'), b = e.rfind(':');
        if (a != std::string::npos && b != a) g_events.push_back({atoi(e.c_str()), e.substr(a + 1, b - a - 1), atoi(e.c_str() + b + 1)});
        i = j + 1;
    }
}

bool gl_init(int want_w, int want_h) {
    if (g_ctx != EGL_NO_CONTEXT) return true;
    g_w = want_w; g_h = want_h;
    auto getPlatformDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (getPlatformDisplay) g_dpy = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (g_dpy == EGL_NO_DISPLAY) g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(g_dpy, &maj, &min)) { fprintf(stderr, "eglInitialize failed\n"); return false; }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                         EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE};
    static EGLConfig g_cfg_saved = nullptr;
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &n) || n == 0) { fprintf(stderr, "no EGL config\n"); return false; }
    g_cfg_saved = cfg;
    (void)g_cfg_saved;
    EGLint pb[] = {EGL_WIDTH, g_w, EGL_HEIGHT, g_h, EGL_NONE};
    g_surf = eglCreatePbufferSurface(g_dpy, cfg, pb);
    EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT) { fprintf(stderr, "eglCreateContext failed %x\n", eglGetError()); return false; }
    eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx);
    parse_input();
    return true;
}

void gl_release() {
    if (g_dpy != EGL_NO_DISPLAY) eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}
bool gl_acquire() {
    return g_dpy != EGL_NO_DISPLAY && g_ctx != EGL_NO_CONTEXT && eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx) == EGL_TRUE;
}
bool gl_acquire_shared() {
    if (g_dpy == EGL_NO_DISPLAY || g_ctx == EGL_NO_CONTEXT) return false;
    EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                         EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &n) || n == 0) return false;
    EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    EGLContext sctx = eglCreateContext(g_dpy, cfg, g_ctx, ctx_attr);
    if (sctx == EGL_NO_CONTEXT) return false;
    if (eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, sctx) == EGL_TRUE) return true;
    EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface ssurf = eglCreatePbufferSurface(g_dpy, cfg, pb);
    return ssurf != EGL_NO_SURFACE && eglMakeCurrent(g_dpy, ssurf, ssurf, sctx) == EGL_TRUE;
}

void gl_swap() { eglSwapBuffers(g_dpy, g_surf); }
int surface_width() { return g_w; }
int surface_height() { return g_h; }

static Mouse g_mouse;
extern "C" void k64_report_threads() __attribute__((weak));
static std::deque<uint32_t> g_typed;
static bool g_shot_now = false;
// KILN_CONTROL: commands from a file, for driving a running game from outside
static void poll_control() {
    static const char* path = getenv("KILN_CONTROL");
    static int click_up = -1, key_up = -1, key_vk = 0;
    if (click_up == g_frame) g_mouse.buttons &= ~3u;
    if (key_up == g_frame) g_keys[key_vk & 255] = false;
    if (!path) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    std::string taken = std::string(path) + ".taken";
    fclose(f);
    if (rename(path, taken.c_str()) != 0) return;
    f = fopen(taken.c_str(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        float x, y;
        int vk;
        if (sscanf(l.c_str(), "click %f %f", &x, &y) == 2) {
            g_mouse.abs = true; g_mouse.ax = x; g_mouse.ay = y; g_mouse.buttons |= 1u; click_up = g_frame + 3;
        } else if (sscanf(l.c_str(), "rclick %f %f", &x, &y) == 2) {
            g_mouse.abs = true; g_mouse.ax = x; g_mouse.ay = y; g_mouse.buttons |= 2u; click_up = g_frame + 3;
        } else if (sscanf(l.c_str(), "point %f %f", &x, &y) == 2) {
            g_mouse.abs = true; g_mouse.ax = x; g_mouse.ay = y;
        } else if (sscanf(l.c_str(), "key %d", &vk) == 1) {
            g_keys[vk & 255] = true; key_vk = vk; key_up = g_frame + 3;
        } else if (sscanf(l.c_str(), "move %f %f", &x, &y) == 2) {   // the mouse moved by (x, y), as a drag to look
            g_mouse.dx += (int)x; g_mouse.dy += (int)y;
        } else if (sscanf(l.c_str(), "rdown %d", &vk) == 1) {         // a mouse button held (1 left, 2 right) until "rup"
            g_mouse.buttons |= 1u << (vk - 1);
        } else if (sscanf(l.c_str(), "rup %d", &vk) == 1) {
            g_mouse.buttons &= ~(1u << (vk - 1));
        } else if (sscanf(l.c_str(), "hold %d", &vk) == 1) {      // a key held until "release"
            g_keys[vk & 255] = true;
        } else if (sscanf(l.c_str(), "release %d", &vk) == 1) {
            g_keys[vk & 255] = false;
        } else if (l.rfind("type ", 0) == 0) {
            for (size_t k = 5; k < l.size(); ++k) g_typed.push_back((unsigned char)l[k]);
        } else if (sscanf(l.c_str(), "tap %d", &vk) == 1) {   // a key tapped through the typing queue (13 = Enter)
            g_typed.push_back(0x80000000u | (uint32_t)vk);
        } else if (l == "shot") {
            g_shot_now = true;
        } else if (l == "funcs") {   // the guest functions entered most recently, to the log (where a game is looping)
            if (krt::dump_guest_ring) krt::dump_guest_ring();
        } else if (l.rfind("peek ", 0) == 0) {   // peek ADDR SIZE ...: guest memory values to the log
            std::string out;
            const char* q = l.c_str() + 5;
            unsigned long a, sz;
            int n;
            while (sscanf(q, "%li %lu%n", (long*)&a, &sz, &n) == 2) {
                char b[48];
                snprintf(b, sizeof b, " %08lX=%u", a, krt::peek_guest ? krt::peek_guest((uint32_t)a, (uint32_t)sz) : 0);
                out += b;
                q += n;
            }
            fprintf(stderr, "[host] peek:%s\n", out.c_str());
        } else if (l.rfind("warp ", 0) == 0) {   // warp <writes> [when]: a one-shot write (level select)
            std::string rest = l.substr(5), when;
            size_t sp = rest.find(' ');
            if (sp != std::string::npos) { when = rest.substr(sp + 1); rest = rest.substr(0, sp); }
            if (krt::warp_request) krt::warp_request(rest, when);
        } else if (l.rfind("env ", 0) == 0 && l.find(' ', 4) != std::string::npos) {   // env NAME VALUE
            size_t sp = l.find(' ', 4);
            setenv(l.substr(4, sp - 4).c_str(), l.substr(sp + 1).c_str(), 1);
        } else if (l == "report" && k64_report_threads) {
            std::thread([] { k64_report_threads(); }).detach();
        }
        fprintf(stderr, "[host] control: %s\n", l.c_str());
    }
    fclose(f);
    remove(taken.c_str());
}
void poll() {
    poll_control();
    if (kiln_cursor_shown) kiln_cursor_shown();
    for (auto& e : g_events) {
        if (e.frame != g_frame) continue;
        static const struct { const char* n; uint16_t bit; } map[] = {
            {"UP", 0x0001}, {"DOWN", 0x0002}, {"LEFT", 0x0004}, {"RIGHT", 0x0008}, {"START", 0x0010}, {"BACK", 0x0020},
            {"LB", 0x0100}, {"RB", 0x0200}, {"A", 0x1000}, {"B", 0x2000}, {"X", 0x4000}, {"Y", 0x8000}};
        bool done = false;
        for (auto& m : map)
            if (e.what == m.n) {
                if (e.down) g_pad.buttons |= m.bit; else g_pad.buttons &= (uint16_t)~m.bit;
                done = true;
            }
        if (!done && e.what.rfind("vk", 0) == 0) g_keys[atoi(e.what.c_str() + 2) & 255] = e.down != 0;
        // mouse: mdx / mdy move by that many pixels, mw turns the wheel, mb0..mb2 press (1) or release (0) a button
        if (!e.used && e.what == "mdx") g_mouse.dx += e.down;
        if (!e.used && e.what == "mdy") g_mouse.dy += e.down;
        if (!e.used && e.what == "mw") g_mouse.wheel += e.down;
        // max / may: put the pointer at that screen pixel, as a tap on the phone does
        if (!e.used && e.what == "max") { g_mouse.abs = true; g_mouse.ax = (float)e.down; }
        if (!e.used && e.what == "may") { g_mouse.abs = true; g_mouse.ay = (float)e.down; }
        e.used = true;
        if (e.what.size() == 3 && e.what.rfind("mb", 0) == 0) {
            int b = e.what[2] - '0';
            if (b >= 0 && b <= 2) { if (e.down) g_mouse.buttons |= 1u << b; else g_mouse.buttons &= ~(1u << b); }
        }
        if (e.what == "LX") g_pad.lx = (int16_t)(e.down * 327);
        if (e.what == "LY") g_pad.ly = (int16_t)(e.down * 327);
        if (e.what == "RX") g_pad.rx = (int16_t)(e.down * 327);
        if (e.what == "RY") g_pad.ry = (int16_t)(e.down * 327);
        if (e.what == "LT") g_pad.lt = (uint8_t)(e.down * 255 / 100);
        if (e.what == "RT") g_pad.rt = (uint8_t)(e.down * 255 / 100);
    }
}
Pad pad() { return g_pad; }
Mouse mouse_take() { Mouse m = g_mouse; g_mouse.dx = g_mouse.dy = g_mouse.wheel = 0; g_mouse.abs = false; return m; }
// KILN_KEYS_AT="seconds:vk:down,...": keys by the clock (from the first frames on), in order, for a game that waits for a key without showing frames
// (KILN_INPUT goes by frames shown)
static void timed_keys() {
    struct T { double at; int vk, down; };
    static std::vector<T> ev;
    static size_t next = 0;
    static double t0 = -1;
    if (t0 < 0) {
        if (g_frame < 2) return;   // the clock starts with the game's first frames
        t0 = now();
        if (const char* s = getenv("KILN_KEYS_AT"))
            for (const char* p = s; *p;) {
                double at = 0; int vk = 0, down = 0;
                if (sscanf(p, "%lf:%d:%d", &at, &vk, &down) == 3) ev.push_back({at, vk, down});
                p = strchr(p, ',');
                if (!p) break;
                ++p;
            }
    }
    while (next < ev.size() && now() - t0 >= ev[next].at) { g_keys[ev[next].vk & 255] = ev[next].down != 0; ++next; }
}
bool key_down(int vk) { timed_keys(); return vk >= 0 && vk < 256 && g_keys[vk]; }
void* native_window() { return nullptr; }
bool take_shot_request() { bool s = g_shot_now; g_shot_now = false; return s; }
uint32_t text_take() {
    if (g_typed.empty()) return 0;
    uint32_t c = g_typed.front();
    g_typed.pop_front();
    return c;
}
bool quit_requested() {
    static const int at = getenv("KILN_QUIT_FRAME") ? atoi(getenv("KILN_QUIT_FRAME")) : 0;
    return at > 0 && g_frame >= at;
}
bool paused() { return false; }
// KILN_DISPLAY=<w>x<h>: the display size to report (the phone's, for testing a game that fills the screen)
bool display_size(int* w, int* h) {
    const char* e = getenv("KILN_DISPLAY");
    return e && sscanf(e, "%dx%d", w, h) == 2 && *w > 0 && *h > 0;
}

void audio_init(int) { g_audio_t0 = now(); }
// KILN_WAV=<file>: also save the mixed output as a 44.1 kHz stereo WAV (header fixed up as it grows)
static FILE* g_wav = nullptr;
static uint32_t g_wav_bytes = 0;
static void wav_header() {
    uint32_t rate = 44100, byte_rate = rate * 4, riff = 36 + g_wav_bytes, fmt_len = 16;
    uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
    fseek(g_wav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, g_wav); fwrite(&riff, 4, 1, g_wav); fwrite("WAVEfmt ", 1, 8, g_wav);
    fwrite(&fmt_len, 4, 1, g_wav); fwrite(&pcm, 2, 1, g_wav); fwrite(&ch, 2, 1, g_wav); fwrite(&rate, 4, 1, g_wav);
    fwrite(&byte_rate, 4, 1, g_wav); fwrite(&align, 2, 1, g_wav); fwrite(&bits, 2, 1, g_wav);
    fwrite("data", 1, 4, g_wav); fwrite(&g_wav_bytes, 4, 1, g_wav);
    fseek(g_wav, 0, SEEK_END);
}
void audio_write(const int16_t* s, int frames) {
    g_audio_written += frames;
    static bool tried = false;
    if (!tried) { tried = true; if (const char* f = getenv("KILN_WAV")) { g_wav = fopen(f, "wb"); if (g_wav) wav_header(); } }
    if (g_wav) {
        fwrite(s, 4, frames, g_wav);
        g_wav_bytes += frames * 4;
        if ((g_wav_bytes & 0xFFFFF) < (uint32_t)frames * 4) { wav_header(); fflush(g_wav); }
    }
}
int audio_queued_frames() { return (int)(g_audio_written - (long long)((now() - g_audio_t0) * 44100.0)); }

// the per-game performance switches (perf_flags.h): KILN_PERF_FLAGS=<number>, 0 when unset
uint32_t perf_flags() {
    static uint32_t f = [] {
        const char* e = getenv("KILN_PERF_FLAGS");
        uint32_t v = e ? (uint32_t)strtoul(e, nullptr, 0) : 0;
        if (v) fprintf(stderr, "[host] performance switches on: %#x\n", v);
        return v;
    }();
    return f;
}
bool draw_enabled() {
    static bool skip = getenv("KILN_SKIP_DRAW") && atoi(getenv("KILN_SKIP_DRAW"));
    static int every = getenv("KILN_SHOT_EVERY") ? atoi(getenv("KILN_SHOT_EVERY")) : 60;
    // KILN_DRAW_FROM=<frame>: with KILN_SKIP_DRAW, draw every frame from then on (effects that build up over frames)
    static int from = getenv("KILN_DRAW_FROM") ? atoi(getenv("KILN_DRAW_FROM")) : -1;
    return !skip || (every > 0 && g_frame % every == 0) || (from >= 0 && g_frame >= from);
}

void on_frame(int idx) {
    static const int protect_at = getenv("KILN_PROTECT_FRAME") ? atoi(getenv("KILN_PROTECT_FRAME")) : 10;
    if (idx == protect_at && kiln_protect_now) kiln_protect_now();
    // KILN_TAP="frame:x:y,...": tap the screen (surface pixels) at those frames, as the phone's touch layer would
    static const char* taps = getenv("KILN_TAP");
    if (taps) {
        std::string all = std::string(",") + taps;
        std::string key = "," + std::to_string(idx) + ":";
        size_t at = all.find(key);
        if (at != std::string::npos) {
            float x = 0, y = 0;
            sscanf(all.c_str() + at + key.size(), "%f:%f", &x, &y);
            int r = kiln_menu_tap(x, y);
            fprintf(stderr, "[kiln] tap %d at %.0f,%.0f -> %d\n", idx, x, y, r);
        }
    }
    g_frame = idx + 1;
    static int every = getenv("KILN_SHOT_EVERY") ? atoi(getenv("KILN_SHOT_EVERY")) : 60;
    static int maxf = getenv("KILN_MAX_FRAMES") ? atoi(getenv("KILN_MAX_FRAMES")) : 0;
    static std::string dir = getenv("KILN_SHOT_DIR") ? getenv("KILN_SHOT_DIR") : "shots";
    static double t0 = now();
    static const int prof_from = getenv("KILN_PROF_FROM") ? atoi(getenv("KILN_PROF_FROM")) : 0;
    if (prof_from && &kiln_prof_enabled) kiln_prof_enabled = idx >= prof_from;
    if (idx % 60 == 0) fprintf(stderr, "[host] frame %d (%.1f fps avg)\n", idx, idx / std::max(1e-3, now() - t0));
    if ((every > 0 && idx % every == 0) || g_shot_now) {
        mkdir(dir.c_str(), 0755);
        std::vector<uint8_t> px((size_t)g_w * g_h * 4), flip(px.size());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        for (int y = 0; y < g_h; ++y) memcpy(&flip[(size_t)y * g_w * 4], &px[(size_t)(g_h - 1 - y) * g_w * 4], (size_t)g_w * 4);
        char name[512];
        if (g_shot_now) snprintf(name, sizeof name, "%s/now.png", dir.c_str());
        else snprintf(name, sizeof name, "%s/frame_%05d.png", dir.c_str(), idx);
        g_shot_now = false;
        stbi_write_png(name, g_w, g_h, 4, flip.data(), g_w * 4);
    }
    if (maxf && idx >= maxf) { fprintf(stderr, "[host] reached %d frames, exiting\n", maxf); fflush(stderr); if (kiln_prof_dump) kiln_prof_dump(); _exit(0); }
}

} // namespace kplat
