// PocketKiln - JNI bridge for running a recompiled game.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <pthread.h>

#include <string>

#include "kiln_start.h"

namespace kplat {
void android_set_window(ANativeWindow* w);
void android_set_pad(uint32_t buttons, int lx, int ly, int rx, int ry, int lt, int rt);
void android_set_key(int vk, bool down);
void android_quit();
void android_pause(bool p);
}

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "PocketKiln", __VA_ARGS__)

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
    void* h = dlopen(a->lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) { LOGI("dlopen %s failed: %s", a->lib.c_str(), dlerror()); return nullptr; }
    const void* table = dlsym(h, "kiln_funcs");
    const unsigned* count = (const unsigned*)dlsym(h, "kiln_func_count");
    if (!table || !count) { LOGI("game library has no function table"); return nullptr; }
    kiln_set_function_table(table, *count);
    LOGI("game library loaded: %u functions", *count);
    int rc = kiln_start(a->si);
    LOGI("game exited with %d", rc);
    return nullptr;
}
} // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_startGame(JNIEnv* env, jclass, jstring lib, jstring exe, jstring gameDir, jstring saveDir, jstring config) {
    StartArgs* a = new StartArgs();
    a->lib = jstr(env, lib);
    a->si.exe_path = jstr(env, exe);
    a->si.game_dir = jstr(env, gameDir);
    a->si.save_dir = jstr(env, saveDir);
    a->si.config_path = jstr(env, config);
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
Java_com_hcode91_pocketkiln_Kiln_setPaused(JNIEnv*, jclass, jboolean p) { kplat::android_pause(p); }
