// PocketKiln - JNI bridge
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/analyse.h"
#include "kiln/config.h"
#include "kiln/pe.h"
#include "kiln/recomp.h"

extern "C" const char kiln_rt_header[];

namespace {

std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

bool write_file(const std::string& path, const std::string& data) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return true;
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_analyse(JNIEnv* env, jclass, jstring exePath, jstring outDir, jobject listener) {
    kiln::PeImage pe;
    if (!pe.load(jstr(env, exePath))) {
        std::string err = "{\"error\": \"" + pe.error() + "\"}";
        return env->NewStringUTF(err.c_str());
    }

    jmethodID onProgress = nullptr;
    if (listener) {
        jclass cls = env->GetObjectClass(listener);
        onProgress = env->GetMethodID(cls, "onProgress", "(Ljava/lang/String;JJ)V");
    }

    kiln::Analyser a(pe);
    kiln::AnalysisOptions opt;
    if (onProgress) {
        opt.progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
            jstring p = env->NewStringUTF(phase);
            env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
            env->DeleteLocalRef(p);
        };
    }
    a.run(opt);

    std::string json = a.report_json();
    std::string dir = jstr(env, outDir);
    write_file(dir + "/report.json", json);

    std::string tsv = "start\tsize\tinsns\tblocks\torigin\n";
    static const char* on[] = {"entry", "call", "dataptr", "gap", "config"};
    char line[96];
    for (const auto& [va, fn] : a.functions()) {
        std::snprintf(line, sizeof line, "%08X\t%u\t%u\t%u\t%s\n", va, fn.end - fn.start, fn.insn_count,
                      fn.block_count, on[(int)fn.origin]);
        tsv += line;
    }
    write_file(dir + "/functions.tsv", tsv);

    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "analysed %zu functions", a.functions().size());
    return env->NewStringUTF(json.c_str());
}

// Recompiles the game to C in [outDir] (k_*.c and k_decls.h) for the phone's compiler. Returns "" on
// success or an error message.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_recompile(JNIEnv* env, jclass, jstring exePath, jstring configPath, jstring outDir, jobject listener) {
    kiln::PeImage pe;
    if (!pe.load(jstr(env, exePath))) return env->NewStringUTF(("Couldn't read the game: " + pe.error()).c_str());
    kiln::GameConfig gc;
    std::string err;
    if (!kiln::load_game_config(jstr(env, configPath), gc, err)) return env->NewStringUTF(("Game config: " + err).c_str());

    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    auto progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
        if (!onProgress) return;
        jstring p = env->NewStringUTF(phase);
        env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
        env->DeleteLocalRef(p);
    };

    kiln::Analyser a(pe);
    kiln::AnalysisOptions aopt;
    aopt.extra_entries = gc.extra_entries;
    for (auto& [va, n] : gc.hle) aopt.extra_entries.push_back(va);
    aopt.progress = progress;
    a.run(aopt);

    kiln::RecompOptions opt;
    opt.out_dir = jstr(env, outDir);
    opt.hle = gc.hle;
    opt.progress = progress;
    kiln::RecompStats st;
    if (!kiln::recompile(pe, a, opt, st, err)) return env->NewStringUTF(("Recompiling: " + err).c_str());
    if (!write_file(opt.out_dir + "/kiln_rt.h", kiln_rt_header)) return env->NewStringUTF("Couldn't write kiln_rt.h");
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "recompiled %llu functions into %llu files",
                        (unsigned long long)st.functions, (unsigned long long)st.files);
    return env->NewStringUTF("");
}

// Identifies the runtime's interface with game code: a game built against another one must be rebuilt.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_runtimeId(JNIEnv* env, jclass) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = kiln_rt_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return env->NewStringUTF(buf);
}
