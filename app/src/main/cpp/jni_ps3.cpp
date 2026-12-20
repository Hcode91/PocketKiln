// PocketKiln - JNI bridge for PS3 games: the Cell PPU recompiler (kiln/src/recomp_ppu.cpp). The player itself
// (libkilnps3.so, kiln/runtimeppc with ps3_player.cpp) has its own JNI for Ps3GameActivity.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>

#include <cstdio>
#include <string>

#include "kiln/recomp_ppu.h"
#include "kiln/recomp_spu.h"

extern "C" const char kiln_ps3_rt_header[];
extern "C" const char kiln_ps3_vmx_header[];
extern "C" const char kiln_ps3_spu_header[];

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

// Recompiles a PS3 game's decrypted executable (EBOOT.elf) to C in [outDir] (ppu_funcs_NNN.c, ppu_table.c, the SPU
// programs inside it as spu_sNNN.c and spu_table.c, ppu_rt.h, ppu_vmx.h, spu_rec.h). Returns "" on success or an error message.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_ps3Recompile(JNIEnv* env, jclass, jstring elfPath, jstring outDir, jstring spuImages, jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    auto progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
        if (!onProgress) return;
        jstring p = env->NewStringUTF(phase);
        env->CallVoidMethod(listener, onProgress, p, (jlong)done, (jlong)total);
        env->DeleteLocalRef(p);
    };
    std::string dir = jstr(env, outDir), err;
    kiln::Ps3Elf elf;
    progress("reading", 0, 1);
    if (!elf.load(jstr(env, elfPath), err)) return env->NewStringUTF(("Reading the EBOOT: " + err).c_str());
    kiln::RecompPpuOptions opt;
    kiln::RecompPpuStats st;
    progress("writing", 0, 1);
    if (!kiln::recomp_ppu(elf, opt, dir, st, err)) return env->NewStringUTF(("Recompiling: " + err).c_str());
    kiln::RecompSpuStats sst;
    if (!kiln::recomp_spu(elf, dir, sst, err, kiln::parse_spu_images(jstr(env, spuImages)))) return env->NewStringUTF(("Recompiling the SPU programs: " + err).c_str());
    progress("writing", 1, 1);
    if (!write_file(dir + "/ppu_rt.h", kiln_ps3_rt_header) || !write_file(dir + "/ppu_vmx.h", kiln_ps3_vmx_header) ||
        !write_file(dir + "/spu_rec.h", kiln_ps3_spu_header))
        return env->NewStringUTF("Couldn't write the headers");
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS3: recompiled %zu functions (%zu instructions) into %zu files; %zu jump tables",
                        st.functions, st.instructions, st.files, st.jump_tables);
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS3: %zu SPU programs, %zu SPURS jobs, %zu more from the game's config; %zu code sections, %zu SPU instructions",
                        sst.programs, sst.jobs, sst.extra, sst.sections, sst.instructions);
    for (auto& [what, n] : st.unimplemented)
        __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "PS3 recompiler: not done yet: %s: %zu", what.c_str(), n);
    return env->NewStringUTF("");
}

// Identifies the PS3 player's interface with game code (ppu_rt.h, ppu_vmx.h and spu_rec.h): a game built against another
// must be rebuilt.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_ps3RuntimeId(JNIEnv* env, jclass) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = kiln_ps3_rt_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    for (const char* p = kiln_ps3_vmx_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    for (const char* p = kiln_ps3_spu_header; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; }
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return env->NewStringUTF(buf);
}
