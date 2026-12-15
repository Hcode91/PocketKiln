// PocketKiln - JNI bridge for PS Vita games: the recompiler (kiln/src/ios_recomp.cpp with kiln/src/vita_elf.inc).
// The player itself (libkilnvita.so, vita/runtime) has its own JNI for VitaGameActivity.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/ios_recomp.h"

extern "C" const char kiln_vita_cpu_header[];
extern "C" const char kiln_vita_abi_header[];

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}
bool write_file(const std::string& path, const char* text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fputs(text, f);
    std::fclose(f);
    return true;
}
} // namespace

// Recompiles a PS Vita game's decrypted executable (eboot.elf) to C in [outDir] (game.h, game_NNN.c, tables.c,
// vita.c, cpu.h and vita_abi.h). Returns "" on success or an error message.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_vitaRecompile(JNIEnv* env, jclass, jstring elfPath, jstring outDir, jobject listener) {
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
    if (!kiln::ios::recompile_vita(jstr(env, elfPath), dir, r, err, progress))
        return env->NewStringUTF(("Recompiling: " + err).c_str());
    if (!write_file(dir + "/cpu.h", kiln_vita_cpu_header) || !write_file(dir + "/vita_abi.h", kiln_vita_abi_header))
        return env->NewStringUTF("Couldn't write the headers");
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS Vita: recompiled %llu functions into %llu files",
                        (unsigned long long)r.functions, (unsigned long long)r.files);
    for (auto& [what, n] : r.problems)
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS Vita recompiler: %s: %llu", what.c_str(), (unsigned long long)n);
    return env->NewStringUTF("");
}

// Identifies the Vita player's interface with game code (cpu.h and vita_abi.h): a game built against another must
// be rebuilt.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_vitaRuntimeId(JNIEnv* env, jclass) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = kiln_vita_cpu_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    for (const char* p = kiln_vita_abi_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return env->NewStringUTF(buf);
}
