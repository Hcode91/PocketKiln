// PocketKiln - the PS2 player on Android (libkilnps2.so): the PS2 runtime (kiln/runtimeps2) with the phone's side of
// it for Ps2GameActivity: the game's library loaded and started on a thread of its own, each frame the GS shows
// copied to the activity's Surface, and the pad from the on-screen buttons or a controller.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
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

// a frame (RGBA8) into the window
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
        ps2::g_gs_host.frame = present;
        ps2::g_save_dir = save;
        std::fprintf(stderr, "[ps2 host] %u functions; starting from %s\n", *count, disc.c_str());
        std::string err = ps2::boot("", disc, table, *count, overlays);
        std::fprintf(stderr, "[ps2 host] the game ended%s%s\n", err.empty() ? "" : ": ", err.c_str());
        std::fflush(stderr);
    }).detach();
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Ps2GameActivity_nativeSurface(JNIEnv* env, jobject, jobject surface) {
    std::lock_guard<std::mutex> g(g_win_m);
    if (g_win) ANativeWindow_release(g_win);
    g_win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    g_win_w = g_win_h = 0;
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
