// PocketKiln - desktop runner for a recompiled PS3 game, linked with the game's code (kiln-recomp-ppu's output).
//   kiln-run-ps3 <EBOOT.elf> <game folder (holding PS3_GAME)> [save folder]
// Environment: KILN_PS3_TRACE=1..4, KILN_PS3_SECONDS=n (stop after n seconds), KILN_PS3_FTRACE (each thread's last
// calls when it stops), KILN_PS3_SHOTS=dir[,every] (flipped frames as PNGs), KILN_SPU_INTERP (no recompiled SPU code),
// KILN_RSX_SOFT (the software renderer instead of OpenGL ES)
// SPDX-License-Identifier: MIT
#include "../runtimeppc/ppu_host.h"
#include "../runtimeppc/spu_core.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <EGL/eglext.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>
#include <thread>
#include <unistd.h>

namespace ps3 { extern std::atomic<int> g_rsx_dump; extern void (*g_audio_sink)(const float* stereo, int frames); }
using namespace ps3;
// the GPU renderer's GL here: a headless EGL context (Mesa) on the RSX thread
static bool gl_init() {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    auto get_platform = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_platform) dpy = get_platform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (dpy == EGL_NO_DISPLAY) dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, nullptr, nullptr)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                         EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || !n) return false;
    EGLint pb[] = {EGL_WIDTH, 1280, EGL_HEIGHT, 720, EGL_NONE};
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb);
    EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    return ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, surf, surf, ctx);
}
static bool gl_begin(int* w, int* h) { *w = 1280; *h = 720; return true; }
// KILN_PS3_SCREEN=dir[,every]: what is shown (the window's picture), every n-th time, as PPMs
static void gl_end() {
    static const char* e = getenv("KILN_PS3_SCREEN");
    if (!e) return;
    static const std::string dir = std::string(e).substr(0, std::string(e).find(','));
    static const int every = strchr(e, ',') ? std::max(1, atoi(strchr(e, ',') + 1)) : 30;
    static int n = 0;
    if (++n % every) return;
    std::vector<uint8_t> px(1280 * 720 * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadPixels(0, 0, 1280, 720, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    char name[600];
    std::snprintf(name, sizeof name, "%s/screen%05d.ppm", dir.c_str(), n);
    if (FILE* f = std::fopen(name, "wb")) {
        std::fprintf(f, "P6\n1280 720\n255\n");
        for (int y = 719; y >= 0; --y) for (int x = 0; x < 1280; ++x) std::fwrite(&px[(y * 1280 + x) * 4], 1, 3, f);
        std::fclose(f);
    }
}
// KILN_PS3_WAV=file: the sound as it is heard (48 kHz stereo, 16 bits; the header is filled in as it grows)
static FILE* g_wav = nullptr;
static uint32_t g_wav_bytes = 0;
static void wav_header() {
    uint32_t rate = 48000, byte_rate = rate * 4, riff = 36 + g_wav_bytes, fmt_len = 16;
    uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
    std::fseek(g_wav, 0, SEEK_SET);
    std::fwrite("RIFF", 1, 4, g_wav); std::fwrite(&riff, 4, 1, g_wav); std::fwrite("WAVEfmt ", 1, 8, g_wav);
    std::fwrite(&fmt_len, 4, 1, g_wav); std::fwrite(&pcm, 2, 1, g_wav); std::fwrite(&ch, 2, 1, g_wav); std::fwrite(&rate, 4, 1, g_wav);
    std::fwrite(&byte_rate, 4, 1, g_wav); std::fwrite(&align, 2, 1, g_wav); std::fwrite(&bits, 2, 1, g_wav);
    std::fwrite("data", 1, 4, g_wav); std::fwrite(&g_wav_bytes, 4, 1, g_wav);
    std::fseek(g_wav, 0, SEEK_END);
}
static void wav_sink(const float* st, int frames) {
    for (int i = 0; i < frames * 2; ++i) {
        float v = st[i] * 32767.f;
        int16_t x = (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
        std::fwrite(&x, 2, 1, g_wav);
    }
    g_wav_bytes += frames * 4;
    if ((g_wav_bytes % 192000) < (uint32_t)frames * 4) { wav_header(); std::fflush(g_wav); }
}
static const GlHost g_desktop_gl = {gl_init, gl_begin, gl_end};

extern "C" const ps3::SpuSection spu_sections[];
extern "C" const unsigned spu_sections_n;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <EBOOT.elf> <game folder> [save folder]\n", argv[0]);
        return 2;
    }
    if (const char* t = getenv("KILN_PS3_TRACE")) g_trace = atoi(t);
    if (getenv("KILN_PS3_FTRACE")) ppu_trace_flag = 1;
    if (const char* s = getenv("KILN_PS3_SECONDS")) {
        int secs = atoi(s);
        std::thread([secs] {
            std::this_thread::sleep_for(std::chrono::seconds(secs));
            if (ppu_trace_flag) dump_threads("time's up");
            std::fprintf(stderr, "ps3: stopping after %d s\n", secs);
            std::fflush(stderr);
            _exit(0);
        }).detach();
    }
    // KILN_PS3_CONTROL=file: "buttons(hex) milliseconds" written there is pressed (digital1 << 8 | digital2), and the file emptied;
    // a third number (hex) is the sticks for as long: RX RY LX LY, a byte each, 80 the middle;
    // "0 0" writes the next frame out (rsx_gl.cpp, to KILN_RSX_DUMP_DIR)
    if (const char* cf = getenv("KILN_PS3_CONTROL")) {
        std::string f = cf;
        std::thread([f] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                unsigned b = 0, ms = 0, st = 0x80808080;
                if (FILE* h = std::fopen(f.c_str(), "r")) { int n = std::fscanf(h, "%x %u %x", &b, &ms, &st); std::fclose(h); if (n < 2) continue; }
                else continue;
                if (FILE* h = std::fopen(f.c_str(), "w")) std::fclose(h);
                if (!ms) { g_rsx_dump = 1; continue; }
                g_pad_buttons = b; g_pad_sticks = st;
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                g_pad_buttons = 0; g_pad_sticks = 0x80808080;
            }
        }).detach();
    }
    if (const char* w = getenv("KILN_PS3_WAV")) { g_wav = std::fopen(w, "wb"); if (g_wav) { wav_header(); g_audio_sink = wav_sink; } }
    g_ppu_table = ppu_table;
    g_ppu_table_n = ppu_table_n;
    if (!getenv("KILN_RSX_SOFT")) g_gl_host = &g_desktop_gl;
    g_spu_sections = spu_sections;
    g_spu_sections_n = spu_sections_n;
    std::string err = ps3_boot(argv[1], argv[2], argc > 3 ? argv[3] : std::string(argv[2]) + "/../ps3save");
    if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::fflush(stderr);
    return 0;
}
