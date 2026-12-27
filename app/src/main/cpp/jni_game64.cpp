// PocketKiln - JNI bridge for 64-bit Windows games: the x86-64 recompiler (kiln/src/recomp64.cpp) and starting a
// recompiled game on the 64-bit runtime (kiln/runtime64). Surface, input and pausing share the platform layer with
// 32-bit games (jni_game.cpp).
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>

#include <cstdio>
#include <string>
#include <vector>

#include "kiln/pe64.h"
#include "kiln/recomp64.h"
#include "kiln/modules64.h"
#include "kiln/gm_native.h"

extern "C" const char kiln_k64_header[];
extern "C" void k64_set_function_table(const void* table, uint64_t count);
extern "C" void k64_add_function_table(const void* table, uint64_t count);
extern "C" void pocketkiln_install_crash_handler(const char* path);
extern "C" void pocketkiln_thread_altstack();

namespace k64 {
void log(const char* fmt, ...);
void log_set_file(const char* path);
int run_game(const std::string& exe, const std::string& game_dir, const std::string& save_dir);
void set_game_dlls(const std::vector<std::string>& dlls);
std::string gm_touch_tap(float x, float y);
void set_achievement_names(const std::vector<std::string>& names);
void gm_touch_ui(const std::vector<std::string>& prompts, const std::string& controls_sprite,
                 const std::vector<std::pair<std::string, std::string>>& lines);
void gm_touch_mode(bool on);
void window_input(int vk, int value, int x, int y);
void vr_tap(float x, float y);
}

// Bumped when the recompiler's output changes in a way that needs games rebuilt, beyond changes to k64_rt.h
static const char RECOMP64_VERSION[] = "recomp64-2 gm_native-1";

namespace {
std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

struct Start64 { std::string lib, exe, game_dir, save_dir; std::vector<std::string> dlls; };

void* game_thread(void* p) {
    Start64* a = (Start64*)p;
    pocketkiln_thread_altstack();
    void* h = dlopen(a->lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) { k64::log("could not load the game library %s: %s", a->lib.c_str(), dlerror()); return nullptr; }
    const void* table = dlsym(h, "k64_funcs");
    const uint64_t* count = (const uint64_t*)dlsym(h, "k64_nfuncs");
    if (!table || !count) { k64::log("the game library has no function table"); return nullptr; }
    k64_set_function_table(table, *count);
    // a game split over DLLs: their tables (k64_modules.c)
    if (auto reg = (void (*)(void (*)(const void*, uint64_t)))dlsym(h, "k64_register_modules")) reg(k64_add_function_table);
    k64::set_game_dlls(a->dlls);
    k64::log("game library loaded: %llu functions in the exe, %zu DLLs", (unsigned long long)*count, a->dlls.size());
    int rc = k64::run_game(a->exe, a->game_dir, a->save_dir);
    k64::log("game exited with %d", rc);
    return nullptr;
}
} // namespace

// Recompiles a 64-bit Windows executable to C in [outDir] (k64_decls.h, k64_funcs_NNN.c, k64_table.c and
// k64_rt.h). With [dataWin] (a GameMaker game) the game's bytecode becomes C too (gm_native_*.c), run by the
// recompiled runner's interpreter loop. Returns "" on success or an error message.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_recompile64(JNIEnv* env, jclass, jstring exePath, jstring dataWin, jstring outDir, jobjectArray dllArr,
                                              jobject listener) {
    jmethodID onProgress = nullptr;
    if (listener) onProgress = env->GetMethodID(env->GetObjectClass(listener), "onProgress", "(Ljava/lang/String;JJ)V");
    kiln::Pe64Image pe;
    if (!pe.load(jstr(env, exePath))) return env->NewStringUTF(("Reading the game: " + pe.error()).c_str());
    kiln::Recomp64Options opt;
    opt.out_dir = jstr(env, outDir);
    opt.progress = [env, listener, onProgress](const char* phase, uint64_t done, uint64_t total) {
        if (!onProgress) return;
        jstring ph = env->NewStringUTF(phase);
        env->CallVoidMethod(listener, onProgress, ph, (jlong)done, (jlong)total);
        env->DeleteLocalRef(ph);
    };
    kiln::Recomp64Stats st;
    std::string err;
    std::string dw_path = jstr(env, dataWin);
    if (!dw_path.empty()) {
        kiln::gm::DataWin dw;
        kiln::gm::GmVm vm;
        std::string why;
        if (!dw.load(dw_path)) return env->NewStringUTF(("Reading data.win: " + dw.error()).c_str());
        if (!kiln::gm::gm_find_vm(pe, vm, why)) {
            // an unfamiliar runner: the game still runs, with its bytecode interpreted
            __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "GameMaker interpreter not recognised (%s): bytecode stays interpreted", why.c_str());
        } else {
            if (opt.progress) opt.progress("bytecode", 0, 0);
            kiln::gm::GmNativeStats gs;
            if (!kiln::gm::gm_native(dw, vm, opt.out_dir, gs, err)) return env->NewStringUTF(("Translating data.win: " + err).c_str());
            for (auto& [va, code] : kiln::gm::gm_hooks(vm)) opt.hooks[va] = code;
            opt.extra_decls += kiln::gm::gm_hook_decls();
            __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "data.win: %llu blobs (%llu distinct), %llu instructions as C",
                                (unsigned long long)gs.blobs, (unsigned long long)gs.unique, (unsigned long long)gs.instructions);
        }
    }
    std::vector<std::string> dlls;
    for (jsize i = 0, n = dllArr ? env->GetArrayLength(dllArr) : 0; i < n; i++) {
        auto s = (jstring)env->GetObjectArrayElement(dllArr, i);
        dlls.push_back(jstr(env, s));
        env->DeleteLocalRef(s);
    }
    if (!dlls.empty()) {
        // a game split over an exe and DLLs (Unity): each recompiled, and k64_modules.c listing the DLLs' tables
        kiln::Modules64Stats ms;
        if (!kiln::recompile_game_modules64(jstr(env, exePath), dlls, opt, ms, err)) return env->NewStringUTF(("Recompiling: " + err).c_str());
        st = ms.total;
    } else if (!kiln::recompile64(pe, opt, st, err)) return env->NewStringUTF(("Recompiling: " + err).c_str());
    FILE* f = std::fopen((opt.out_dir + "/k64_rt.h").c_str(), "wb");
    if (!f) return env->NewStringUTF("Couldn't write k64_rt.h");
    std::fputs(kiln_k64_header, f);
    std::fclose(f);
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "64-bit: recompiled %llu functions, %llu instructions into %llu files",
                        (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files);
    return env->NewStringUTF("");
}

// Identifies the 64-bit runtime's interface with game code: a game built against another must be rebuilt.
static std::string runtime64_id(const std::string& header) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const char* p) { for (; *p; ++p) { h ^= (unsigned char)*p; h *= 1099511628211ull; } };
    mix(header.c_str());
    mix(RECOMP64_VERSION);
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return buf;
}
extern "C" void k64_report_threads();
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_reportThreads64(JNIEnv*, jclass) { k64_report_threads(); }

extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_runtime64Id(JNIEnv* env, jclass) {
    return env->NewStringUTF(runtime64_id(kiln_k64_header).c_str());
}

// The runtime id that 64-bit games built before game code kept x86's memory order were made for. That change was
// only to how game code reads and writes memory (k64_rt.h's memory section), so those builds still run with this
// runtime as they did; the app decides which games may keep them. This is that section as it was.
static const char K64_MEMORY_BEFORE_ORDER[] = R"KILN(/* ---------- memory (identity-mapped) ---------- */
static inline uint8_t m8(uint64_t a) { return *(const volatile uint8_t*)(uintptr_t)a; }
static inline uint16_t m16(uint64_t a) { uint16_t v; memcpy(&v, (const void*)(uintptr_t)a, 2); return v; }
static inline uint32_t m32(uint64_t a) { uint32_t v; memcpy(&v, (const void*)(uintptr_t)a, 4); return v; }
static inline uint64_t m64(uint64_t a) { uint64_t v; memcpy(&v, (const void*)(uintptr_t)a, 8); return v; }
static inline float mf32(uint64_t a) { float v; memcpy(&v, (const void*)(uintptr_t)a, 4); return v; }
static inline double mf64(uint64_t a) { double v; memcpy(&v, (const void*)(uintptr_t)a, 8); return v; }
static inline void w8(uint64_t a, uint8_t v) { *(volatile uint8_t*)(uintptr_t)a = v; }
static inline void w16(uint64_t a, uint16_t v) { memcpy((void*)(uintptr_t)a, &v, 2); }
static inline void w32(uint64_t a, uint32_t v) { memcpy((void*)(uintptr_t)a, &v, 4); }
static inline void w64(uint64_t a, uint64_t v) { memcpy((void*)(uintptr_t)a, &v, 8); }
static inline void wf32(uint64_t a, float v) { memcpy((void*)(uintptr_t)a, &v, 4); }
static inline void wf64(uint64_t a, double v) { memcpy((void*)(uintptr_t)a, &v, 8); }
static inline void m128(uint64_t a, KX* x) { memcpy(x, (const void*)(uintptr_t)a, 16); }
static inline void w128(uint64_t a, const KX* x) { memcpy((void*)(uintptr_t)a, x, 16); }

static inline void kpush64(K64* c, uint64_t v) { RSP -= 8; w64(RSP, v); }
static inline uint64_t kpop64(K64* c) { uint64_t v = m64(RSP); RSP += 8; return v; }

)KILN";
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_runtime64IdBeforeMemoryOrder(JNIEnv* env, jclass) {
    std::string h = kiln_k64_header;
    size_t a = h.find("/* ---------- memory (identity-mapped) ---------- */"), b = h.find("/* ---------- runtime entry points ---------- */");
    if (a == std::string::npos || b == std::string::npos || b < a) return env->NewStringUTF("");
    return env->NewStringUTF(runtime64_id(h.substr(0, a) + K64_MEMORY_BEFORE_ORDER + h.substr(b)).c_str());
}

// The game's Steam achievement API names, in list order (k64_steam.cpp)
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setAchievements64(JNIEnv* env, jclass, jobjectArray names) {
    std::vector<std::string> v;
    jsize n = names ? env->GetArrayLength(names) : 0;
    for (jsize i = 0; i < n; i++) {
        auto s = (jstring)env->GetObjectArrayElement(names, i);
        v.push_back(jstr(env, s));
        env->DeleteLocalRef(s);
    }
    k64::set_achievement_names(v);
}

// Touch prompts (k64_d3d11.cpp): the prompt sprites, the controls screen's sprite, and the controls as "do\tdoes"
static std::vector<std::string> strings(JNIEnv* env, jobjectArray a) {
    std::vector<std::string> v;
    jsize n = a ? env->GetArrayLength(a) : 0;
    for (jsize i = 0; i < n; i++) {
        auto s = (jstring)env->GetObjectArrayElement(a, i);
        v.push_back(jstr(env, s));
        env->DeleteLocalRef(s);
    }
    return v;
}
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setTouchUi64(JNIEnv* env, jclass, jobjectArray prompts, jstring controls, jobjectArray lines) {
    std::vector<std::pair<std::string, std::string>> l;
    for (auto& s : strings(env, lines)) {
        size_t t = s.find('\t');
        l.push_back({s.substr(0, t), t == std::string::npos ? "" : s.substr(t + 1)});
    }
    k64::gm_touch_ui(strings(env, prompts), jstr(env, controls), l);
}
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_setTouchMode64(JNIEnv*, jclass, jboolean on) { k64::gm_touch_mode(on); }

extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_windowInput64(JNIEnv*, jclass, jint vk, jint value, jint x, jint y) {
    k64::window_input(vk, value, x, y);
}

// A VR game played without a headset (k64_vrhands.cpp): a tap at x, y of the picture (-1..1, y down): a hand goes there
extern "C" JNIEXPORT void JNICALL
Java_com_hcode91_pocketkiln_Kiln_vrTap64(JNIEnv*, jclass, jfloat x, jfloat y) { k64::vr_tap(x, y); }

// Loads the recompiled game library and runs the game on a native thread; logs and crash reports go to [logDir].
extern "C" JNIEXPORT jboolean JNICALL
Java_com_hcode91_pocketkiln_Kiln_startGame64(JNIEnv* env, jclass, jstring lib, jstring exe, jstring gameDir, jstring saveDir, jstring logDir,
                                             jobjectArray dlls) {
    std::string logs = jstr(env, logDir);
    if (!logs.empty()) {
        k64::log_set_file((logs + "/game.log").c_str());
        pocketkiln_install_crash_handler((logs + "/crash.txt").c_str());
    }
    auto* a = new Start64{jstr(env, lib), jstr(env, exe), jstr(env, gameDir), jstr(env, saveDir), strings(env, dlls)};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_t th;
    bool ok = pthread_create(&th, &at, game_thread, a) == 0;
    if (ok) pthread_detach(th);
    return ok;
}

// What a tap at screen pixel (x, y) presses in a GameMaker game, worked out from what's drawn there: L R U D for
// directions and A to confirm, in order; "" for nothing.
extern "C" JNIEXPORT jstring JNICALL
Java_com_hcode91_pocketkiln_Kiln_touchTap64(JNIEnv* env, jclass, jfloat x, jfloat y) {
    return env->NewStringUTF(k64::gm_touch_tap(x, y).c_str());
}
