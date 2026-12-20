// PocketKiln - desktop runner for a recompiled PS3 game, linked with the game's code (kiln-recomp-ppu's output).
//   kiln-run-ps3 <EBOOT.elf> <game folder (holding PS3_GAME)> [save folder]
// Environment: KILN_PS3_TRACE=1..4, KILN_PS3_SECONDS=n (stop after n seconds), KILN_PS3_FTRACE (each thread's last
// calls when it stops), KILN_PS3_SHOTS=dir[,every] (flipped frames as PNGs), KILN_SPU_INTERP (no recompiled SPU code),
// KILN_RSX_SOFT (the software renderer instead of OpenGL ES)
// SPDX-License-Identifier: MIT
#include "../runtimeppc/ppu_host.h"
#include "../runtimeppc/spu_core.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>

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
static void gl_end() {}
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
