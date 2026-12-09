// PocketKiln - JNI bridge for iPhone games: the recompiler (kiln/src/ios_recomp.cpp).
// The player itself (libkilnios.so, ios/runtime) has its own JNI for IosGameActivity.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/ios_recomp.h"

extern "C" const char kiln_ios_cpu_header[];

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}
} // namespace

// Recompiles an iPhone game's executable to C in [outDir] (game.h, game_NNN.c, tables.c and cpu.h).
// Returns "" on success or an error message.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_iosRecompile(JNIEnv* env, jclass, jstring exePath, jstring outDir, jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    auto progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
        if (!onProgress) return;
        jstring p = env->NewStringUTF(phase);
        env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
        env->DeleteLocalRef(p);
    };
    std::string dir = jstr(env, outDir), err;
    kiln::ios::RecompResult r;
    if (!kiln::ios::recompile(jstr(env, exePath), dir, r, err, progress))
        return env->NewStringUTF(("Recompiling: " + err).c_str());
    FILE* f = std::fopen((dir + "/cpu.h").c_str(), "wb");
    if (!f) return env->NewStringUTF("Couldn't write cpu.h");
    std::fputs(kiln_ios_cpu_header, f);
    std::fclose(f);
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "iPhone: recompiled %llu functions into %llu files",
                        (unsigned long long)r.functions, (unsigned long long)r.files);
    for (auto& [what, n] : r.problems)
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "iPhone recompiler: %s: %llu", what.c_str(), (unsigned long long)n);
    return env->NewStringUTF("");
}

// Identifies the iPhone player's interface with game code (cpu.h): a game built against another must be rebuilt.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_iosRuntimeId(JNIEnv* env, jclass) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = kiln_ios_cpu_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return env->NewStringUTF(buf);
}
