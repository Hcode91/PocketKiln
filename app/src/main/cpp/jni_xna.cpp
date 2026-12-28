// JNI for XNA games: starts the .NET runtime with the game (kiln/runtimexna/xna_host.cpp) on a thread of its own.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#include <string>

#include "xna_host.h"

extern "C" void pocketkiln_install_crash_handler(const char* path);
extern "C" void pocketkiln_thread_altstack();

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}
void* game_thread(void* p) {
    auto* o = (kxna::Options*)p;
    pocketkiln_thread_altstack();
    kxna::run(*o);
    // the game has ended (its own Exit, or the player's): its process with it, back to the library
    _exit(0);
}
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_startXna(JNIEnv* env, jclass, jstring native, jstring libs, jstring exe, jstring gameDir, jstring saveDir,
                                          jstring logDir, jboolean trial, jobjectArray achievements) {
    const std::string logs = jstr(env, logDir);
    if (!logs.empty()) {
        kxna::log_set_file((logs + "/game.log").c_str());
        pocketkiln_install_crash_handler((logs + "/crash.txt").c_str());
    }
    auto* o = new kxna::Options;
    o->native = jstr(env, native);
    o->runtime = o->native + "/libmonosgen-2.0.so";
    o->libs = jstr(env, libs);
    o->exe = jstr(env, exe);
    o->game_dir = jstr(env, gameDir);
    o->save_dir = jstr(env, saveDir);
    o->trial = trial;
    for (jsize i = 0, n = env->GetArrayLength(achievements); i < n; i++) {
        auto s = (jstring)env->GetObjectArrayElement(achievements, i);
        o->achievements.push_back(jstr(env, s));
        env->DeleteLocalRef(s);
    }
    setenv("HOME", o->save_dir.c_str(), 0);   // (.NET looks for a home folder)
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);
    pthread_t th;
    const bool ok = pthread_create(&th, &at, game_thread, o) == 0;
    if (ok) pthread_detach(th);
    return ok;
}
