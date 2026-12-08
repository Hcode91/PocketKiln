// PocketKiln - JNI bridge
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/analyse.h"
#include "kiln/pe.h"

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
