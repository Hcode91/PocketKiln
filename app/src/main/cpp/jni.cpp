// PocketKiln - JNI bridge
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/analyse.h"
#include "kiln/config.h"
#include "kiln/modules.h"
#include "kiln/inno.h"
#include "kiln/is3.h"
#include "kiln/disc.h"
#include "kiln/redist.h"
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

    if (!gc.modules.empty()) {   // a game split over an exe and DLLs (the DLLs are read from the exe's folder)
        kiln::ModulesRecompStats mst;
        if (!kiln::recompile_game_modules(jstr(env, exePath), jstr(env, outDir), gc, progress, mst, err))
            return env->NewStringUTF(("Recompiling: " + err).c_str());
        if (!write_file(jstr(env, outDir) + "/kiln_rt.h", kiln_rt_header)) return env->NewStringUTF("Couldn't write kiln_rt.h");
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "recompiled %zu modules, %llu functions into %llu files", mst.modules,
                            (unsigned long long)mst.functions, (unsigned long long)mst.files);
        return env->NewStringUTF("");
    }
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

// A GOG (Inno Setup) installer: "<name>\t<Inno version>\t<files>\t<bytes>", or "!<error>".
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_innoInfo(JNIEnv* env, jclass, jstring setupPath) {
    kiln::InnoInfo info;
    std::string err;
    if (!kiln::inno_read_info(jstr(env, setupPath), info, err)) return env->NewStringUTF(("!" + err).c_str());
    std::string s = info.app_name + "\t" + info.version + "\t" + std::to_string(info.app_files) + "\t" + std::to_string(info.app_bytes);
    return env->NewStringUTF(s.c_str());
}

// Unpacks a GOG (Inno Setup) installer's game files into [outDir]. "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_innoExtract(JNIEnv* env, jclass, jstring setupPath, jstring outDir, jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    std::string err;
    bool ok = kiln::inno_extract(jstr(env, setupPath), jstr(env, outDir), err, [&](uint64_t done, uint64_t total, const std::string& file) {
        if (onProgress) {
            jstring p = env->NewStringUTF(file.c_str());
            env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
            env->DeleteLocalRef(p);
        }
        return true;
    });
    return env->NewStringUTF(ok ? "" : err.c_str());
}

// Only the files under one folder of a GOG installer's game ("__redist/") into [outDir]. "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_innoExtractFolder(JNIEnv* env, jclass, jstring setupPath, jstring outDir, jstring folder) {
    std::string err;
    bool ok = kiln::inno_extract_folder(jstr(env, setupPath), jstr(env, outDir), jstr(env, folder), err);
    return env->NewStringUTF(ok ? "" : err.c_str());
}

// A game's CD image (.ccd + .img, .cue + .bin, or .iso): its files into [outDir], and the audio tracks for CD music.
// "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_discExtract(JNIEnv* env, jclass, jstring imagePath, jstring outDir, jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    std::string err = kiln::disc_extract(jstr(env, imagePath), jstr(env, outDir), [&](uint64_t done, uint64_t total) {
        if (onProgress) {
            jstring p = env->NewStringUTF("CD");
            env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
            env->DeleteLocalRef(p);
        }
    });
    return env->NewStringUTF(err.c_str());
}

// An InstallShield 3 installer (setup .exe from around 2000): "<files>\t<bytes>" then a line per file,
// "<group>\t<name>", or "!<error>".
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_is3List(JNIEnv* env, jclass, jstring setupPath) {
    std::vector<kiln::Is3File> files;
    std::string err;
    if (!kiln::is3_list(jstr(env, setupPath), files, err)) return env->NewStringUTF(("!" + err).c_str());
    uint64_t bytes = 0;
    std::string names;
    for (auto& f : files) { bytes += f.size; names += "\n" + f.group + "\t" + f.name; }
    return env->NewStringUTF((std::to_string(files.size()) + "\t" + std::to_string(bytes) + names).c_str());
}

// Unpacks an InstallShield 3 installer's game files into [outDir]. [groups]: "<group>=<folder>" lines (where each of
// the archive's groups goes); [keep]: lower-case patterns of files already there that it mustn't replace (a patch's
// cut-down videos). "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_is3Extract(JNIEnv* env, jclass, jstring setupPath, jstring outDir, jstring groupsSpec,
                                            jstring keepSpec, jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    std::map<std::string, std::string> groups;
    std::vector<std::string> keep;
    auto lines = [](const std::string& s, const std::function<void(const std::string&)>& f) {
        size_t a = 0;
        while (a <= s.size()) {
            size_t b = s.find('\n', a);
            if (b == std::string::npos) b = s.size();
            if (b > a) f(s.substr(a, b - a));
            a = b + 1;
        }
    };
    lines(jstr(env, groupsSpec), [&](const std::string& l) {
        size_t eq = l.find('=');
        if (eq != std::string::npos) groups[l.substr(0, eq)] = l.substr(eq + 1);
    });
    lines(jstr(env, keepSpec), [&](const std::string& l) { keep.push_back(l); });
    std::string err;
    bool ok = kiln::is3_extract(jstr(env, setupPath), jstr(env, outDir), groups, keep, err,
        [&](uint64_t done, uint64_t total, const std::string& file) {
            if (onProgress) {
                jstring p = env->NewStringUTF(file.c_str());
                env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
                env->DeleteLocalRef(p);
            }
            return true;
        });
    return env->NewStringUTF(ok ? "" : err.c_str());
}

// Takes the files with these SHA-1s (hex) out of a redistributable installer that came with the game, as these names
// in outDir (the Visual C++ 2005 runtime from a GOG game's __redist folder). "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_redistExtract(JNIEnv* env, jclass, jstring installer, jstring outDir, jobjectArray sha1s, jobjectArray names) {
    std::map<std::string, std::string> want;
    jsize n = env->GetArrayLength(sha1s);
    for (jsize i = 0; i < n && i < env->GetArrayLength(names); ++i) {
        jstring h = (jstring)env->GetObjectArrayElement(sha1s, i), nm = (jstring)env->GetObjectArrayElement(names, i);
        want[jstr(env, h)] = jstr(env, nm);
        env->DeleteLocalRef(h); env->DeleteLocalRef(nm);
    }
    std::string err;
    int got = kiln::redist_extract(jstr(env, installer), jstr(env, outDir), want, err);
    return env->NewStringUTF(got == (int)want.size() ? "" : (err.empty() ? "Not all of the files were found" : err).c_str());
}
