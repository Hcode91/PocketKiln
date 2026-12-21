// PocketKiln - JNI bridge for PS2 games: the Emotion Engine recompiler (kiln/src/recomp_ee.cpp), run on the game's
// disc image. The player itself (libkilnps2.so, kiln/runtimeps2 with ps2_player.cpp) has its own JNI for
// Ps2GameActivity.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/recomp_ee.h"

extern "C" const char kiln_ps2_rt_header[];
extern "C" const char kiln_ps2_mmi_header[];

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    if (!s) return "";
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}
bool write_file(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
    return true;
}
} // namespace

// The executable a PS2 disc image boots ("SLES_544.89"), or "" when it isn't a PS2 disc.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_ps2DiscBoot(JNIEnv* env, jclass, jstring iso) {
    std::string err, b = kiln::ps2_iso_boot(jstr(env, iso), err);
    if (auto c = b.find(':'); c != std::string::npos) b = b.substr(c + 1);
    while (!b.empty() && (b[0] == '\\' || b[0] == '/')) b.erase(0, 1);
    if (auto c = b.find(';'); c != std::string::npos) b = b.substr(0, c);
    return env->NewStringUTF(b.c_str());
}

// Recompiles a PS2 game from its disc image to C in [outDir]: the executable SYSTEM.CNF boots, and the code
// overlays in [overlayPac] (Yuke's BIN.PAC, a path on the disc; "" for none) but those named in [skip]
// ("A,B"); [hle] ("ADDR=name,...") the functions the player may do itself. Writes ee_funcs_NNN.c, ee_table.c, ov_*.c, ee_overlays.c, ee_rt.h and ee_mmi.h. "" on success, else the error.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_ps2Recompile(JNIEnv* env, jclass, jstring jiso, jstring outDir, jstring jpac, jstring jskip, jstring jhle,
                                              jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    auto progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
        if (!onProgress) return;
        jstring p = env->NewStringUTF(phase);
        env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
        env->DeleteLocalRef(p);
    };
    std::string iso = jstr(env, jiso), dir = jstr(env, outDir), pac = jstr(env, jpac), skip = "," + jstr(env, jskip) + ",", err;
    progress("reading", 0, 1);
    std::string boot = kiln::ps2_iso_boot(iso, err);
    if (boot.empty()) return env->NewStringUTF(("Reading the disc: " + err).c_str());
    std::vector<uint8_t> elf_bytes;
    if (!kiln::ps2_iso_file(iso, boot, elf_bytes, err)) return env->NewStringUTF(("Reading the disc: " + err).c_str());
    kiln::Ps2Elf elf;
    if (!elf.load(elf_bytes, err)) return env->NewStringUTF(("Reading the game's executable: " + err).c_str());
    kiln::RecompEeOptions opt;
    opt.hle = kiln::parse_ee_hle(jstr(env, jhle));
    kiln::RecompEeStats st;
    progress("writing", 0, 2);
    if (!kiln::recomp_ee(elf, opt, dir, st, err)) return env->NewStringUTF(("Recompiling: " + err).c_str());
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS2: %s: %zu functions (%zu instructions) in %zu files", boot.c_str(), st.functions,
                        st.instructions, st.files);
    std::string list = "#include \"ee_rt.h\"\n", refs;
    if (!pac.empty()) {
        std::vector<uint8_t> d;
        if (!kiln::ps2_iso_file(iso, pac, d, err)) return env->NewStringUTF(("Reading the disc: " + err).c_str());
        std::vector<std::pair<std::string, std::vector<uint8_t>>> ovs;
        if (!kiln::yukes_overlays(d, ovs, err)) return env->NewStringUTF(("Reading the overlays: " + err).c_str());
        std::vector<std::string> names;
        for (auto& [name, file] : ovs) {
            if (skip.find("," + name + ",") != std::string::npos) continue;
            kiln::RecompEeStats os;
            if (!kiln::recomp_ee_overlay(name, file, dir, os, err)) return env->NewStringUTF(("Recompiling an overlay: " + err).c_str());
            __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS2: overlay %s: %zu functions (%zu instructions)", name.c_str(), os.functions, os.instructions);
            names.push_back(name);
        }
        for (auto& n : names) list += "extern const EeOverlay ov_" + n + "_desc;\n";
        for (auto& n : names) refs += "&ov_" + n + "_desc,";
    }
    list += "const EeOverlay* const ee_overlays[] = {" + refs + "0};\n";
    progress("writing", 2, 2);
    if (!write_file(dir + "/ee_overlays.c", list) || !write_file(dir + "/ee_rt.h", kiln_ps2_rt_header) ||
        !write_file(dir + "/ee_mmi.h", kiln_ps2_mmi_header))
        return env->NewStringUTF("Couldn't write the generated files");
    for (auto& [what, n] : st.unimplemented)
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS2 recompiler: not done yet: %s: %zu", what.c_str(), n);
    return env->NewStringUTF("");
}

// Identifies the PS2 player's interface with game code (ee_rt.h, ee_mmi.h): a game built against another must be rebuilt.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_ps2RuntimeId(JNIEnv* env, jclass) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = kiln_ps2_rt_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    for (const char* p = kiln_ps2_mmi_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return env->NewStringUTF(buf);
}
