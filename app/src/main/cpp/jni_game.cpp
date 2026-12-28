// PocketKiln - JNI bridge for running a recompiled game.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <pthread.h>

#include <string>
#include <vector>

#include "kiln_start.h"

namespace kplat {
void android_set_window(ANativeWindow* w);
void android_set_pad(uint32_t buttons, int lx, int ly, int rx, int ry, int lt, int rt);
void android_set_key(int vk, bool down);
void android_type(uint32_t v);
void android_mouse_move(int dx, int dy);
void android_mouse_to(float x, float y);
void android_mouse_button(int i, bool down);
void android_mouse_wheel(int clicks);
void android_quit();
void android_pause(bool p);
void android_frame_limit(int fps);
void android_perf_flags(uint32_t f);
}

extern "C" void pocketkiln_install_crash_handler(const char* path);
extern "C" void pocketkiln_thread_altstack();

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "PocketKiln", __VA_ARGS__)

namespace krt { void log(const char* fmt, ...); void d3d10_capture(const char* dir); void set_achievement_names(const std::vector<std::string>& names);
                void warp_request(const std::string& writes, const std::string& when);
                std::string cheat_table_json(); std::string cheat_table_set(int idx, const std::string& value, int hold); }
#define krt_log_c(...) krt::log(__VA_ARGS__)

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

struct StartArgs { KilnStartInfo si; std::string lib; };

void* game_thread(void* p) {
    StartArgs* a = (StartArgs*)p;
    pocketkiln_thread_altstack();
    void* h = dlopen(a->lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) { krt_log_c("could not load the game library %s: %s", a->lib.c_str(), dlerror()); return nullptr; }
    const void* table = dlsym(h, "kiln_funcs");
    const unsigned* count = (const unsigned*)dlsym(h, "kiln_func_count");
    if (!table || !count) { krt_log_c("game library has no function table"); return nullptr; }
    kiln_set_function_table(table, *count);
    krt_log_c("game library loaded: %u functions", *count);
    // a game split over DLLs: their tables (k_modules.c)
    typedef void (*RegisterModules)(void (*)(const void*, unsigned));
    if (auto reg = (RegisterModules)dlsym(h, "kiln_register_modules")) reg(kiln_add_function_table);
    int rc = kiln_start(a->si);
    krt_log_c("game exited with %d", rc);
    return nullptr;
}
} // namespace

// A Cheat Engine table for the next game started ("" for none), and the running game's table: its entries and setting them
static std::string g_cheat_table;
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setCheatTable(JNIEnv* env, jclass, jstring path) { g_cheat_table = jstr(env, path); }
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_cheatTableJson(JNIEnv* env, jclass) { return env->NewStringUTF(krt::cheat_table_json().c_str()); }
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_cheatTableSet(JNIEnv* env, jclass, jint idx, jstring value, jint hold) {
    return env->NewStringUTF(krt::cheat_table_set(idx, jstr(env, value), hold).c_str());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_startGame(JNIEnv* env, jclass, jstring lib, jstring exe, jstring gameDir, jstring saveDir, jstring config, jstring logDir, jstring cheats, jboolean perfOverlay) {
    std::string logs = jstr(env, logDir);
    if (!logs.empty()) {
        kiln_log_set_file((logs + "/game.log").c_str());
        pocketkiln_install_crash_handler((logs + "/crash.txt").c_str());
    }
    StartArgs* a = new StartArgs();
    a->lib = jstr(env, lib);
    a->si.exe_path = jstr(env, exe);
    a->si.game_dir = jstr(env, gameDir);
    a->si.save_dir = jstr(env, saveDir);
    a->si.config_path = jstr(env, config);
    a->si.cheats = jstr(env, cheats);
    a->si.cheat_table = g_cheat_table;
    a->si.perf_overlay = perfOverlay ? 1 : 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20); // deep recursion in recompiled code
    pthread_t th;
    bool ok = pthread_create(&th, &at, game_thread, a) == 0;
    if (ok) pthread_detach(th);
    return ok;
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setSurface(JNIEnv* env, jclass, jobject surface) {
    kplat::android_set_window(surface ? ANativeWindow_fromSurface(env, surface) : nullptr);
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setPad(JNIEnv*, jclass, jint buttons, jint lx, jint ly, jint rx, jint ry, jint lt, jint rt) {
    kplat::android_set_pad((uint32_t)buttons, lx, ly, rx, ry, lt, rt);
}

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setKey(JNIEnv*, jclass, jint vk, jboolean down) { kplat::android_set_key(vk, down); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_typeText(JNIEnv*, jclass, jint v) { kplat::android_type((uint32_t)v); }

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_mouseMove(JNIEnv*, jclass, jint dx, jint dy) { kplat::android_mouse_move(dx, dy); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_mouseTo(JNIEnv*, jclass, jfloat x, jfloat y) { kplat::android_mouse_to(x, y); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_mouseButton(JNIEnv*, jclass, jint i, jboolean down) { kplat::android_mouse_button(i, down); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_mouseWheel(JNIEnv*, jclass, jint clicks) { kplat::android_mouse_wheel(clicks); }

extern "C" int kiln_in_menu();
extern "C" int kiln_cursor_shown();
extern "C" int kiln_pointer_seen();
extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_pointerSeen(JNIEnv*, jclass) { return kiln_pointer_seen() ? JNI_TRUE : JNI_FALSE; }
extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_cursorShown(JNIEnv*, jclass) { return kiln_cursor_shown() ? JNI_TRUE : JNI_FALSE; }
extern "C" int kiln_menu_tap(float, float);
extern "C" int kiln_is_paused();
extern "C" int kiln_poll_achievement();
extern "C" int kiln_poll_achievement64();
namespace kxna { int poll_achievement(); }
extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_isPaused(JNIEnv*, jclass) { return kiln_is_paused() != 0; }
extern "C" JNIEXPORT jint JNICALL
Java_com_hcode91_pocketkiln_Kiln_pollAchievement(JNIEnv*, jclass) {
    int i = kiln_poll_achievement();   // only one of the runtimes runs a game
    if (i < 0) i = kiln_poll_achievement64();
    return i >= 0 ? i : kxna::poll_achievement();
}
// A 32-bit game's Steam achievement API names, in list order (rt_achieve.cpp); before startGame
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setAchievements(JNIEnv* env, jclass, jobjectArray names) {
    std::vector<std::string> v;
    jsize n = names ? env->GetArrayLength(names) : 0;
    for (jsize i = 0; i < n; i++) {
        auto s = (jstring)env->GetObjectArrayElement(names, i);
        v.push_back(jstr(env, s));
        env->DeleteLocalRef(s);
    }
    krt::set_achievement_names(v);
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_menuTap(JNIEnv*, jclass, jfloat x, jfloat y) { return kiln_menu_tap(x, y) != 0; }
extern "C" JNIEXPORT jint JNICALL
Java_com_hcode91_pocketkiln_Kiln_inMenu(JNIEnv*, jclass) { return kiln_in_menu(); }

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setPaused(JNIEnv*, jclass, jboolean p) { kplat::android_pause(p); }
// One-shot writes into the game's memory ("addr:size:value,..."), made once "addr:size:value" holds: a level select
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_warp(JNIEnv* env, jclass, jstring writes, jstring when) { krt::warp_request(jstr(env, writes), jstr(env, when)); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setFrameLimit(JNIEnv*, jclass, jint fps) { kplat::android_frame_limit(fps); }
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setPerfFlags(JNIEnv*, jclass, jint f) { kplat::android_perf_flags((uint32_t)f); }
// Traces the next frame of a Direct3D 10 game into dir (see rt_d3d10.cpp); done.txt appears there when it's finished
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_captureFrame(JNIEnv* env, jclass, jstring dir) { krt::d3d10_capture(jstr(env, dir).c_str()); }

// Asks the running game to quit (its window gets WM_CLOSE), so it can save first
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_quit(JNIEnv*, jclass) { kplat::android_pause(false); kplat::android_quit(); }
