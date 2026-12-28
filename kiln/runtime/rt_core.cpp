// PocketKiln runtime - guest memory, dispatcher, thunks, threads, CPU helpers.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"
#include "platform.h"

#include <sys/mman.h>
#include <dirent.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>

#ifdef __ANDROID__
#include <android/log.h>
#endif

struct KFuncEntry { uint32_t va; KFunc fn; };
// the recompiled functions: the exe's table, then one per DLL of a game split over modules (each sorted by address)
struct KFuncTable { const KFuncEntry* funcs; unsigned count; };
static std::vector<KFuncTable> g_tables;

static void watch_init();
extern "C" void kiln_set_function_table(const void* table, unsigned count) {
    watch_init();
    g_tables.clear();
    g_tables.push_back({(const KFuncEntry*)table, count});
}
extern "C" void kiln_add_function_table(const void* table, unsigned count) {
    if (count) g_tables.push_back({(const KFuncEntry*)table, count});
}

extern "C" {
__thread uint32_t kiln_ring[4096];
__thread uint32_t kiln_ring_i;
}

namespace krt {

int g_trace_imports = 0;

static void dump_ring() {
    if (const char* dm = kiln_switch("KILN_DUMP")) {
        std::string all = dm;
        size_t i = 0;
        while (i < all.size()) {
            size_t j = all.find(',', i);
            if (j == std::string::npos) j = all.size();
            uint32_t a = (uint32_t)strtoul(all.substr(i, j - i).c_str(), nullptr, 16);
            fprintf(stderr, "[kiln] mem %08X:", a);
            for (int k = 0; k < 8; ++k) fprintf(stderr, " %08X", rd32(a + 4 * k));
            fprintf(stderr, "\n");
            i = j + 1;
        }
    }
    if (!kiln_ring_i) return;
    static char buf[8192];
    int n = 0;
    uint32_t cnt = kiln_ring_i < 400 ? kiln_ring_i : 400;
    for (uint32_t k = 0; k < cnt; ++k) n += snprintf(buf + n, sizeof buf - n, "%08X ", kiln_ring[(kiln_ring_i - cnt + k) & 4095]);
    fprintf(stderr, "[kiln] last guest functions entered (oldest first): %s\n", buf);
}
void dump_guest_ring() { dump_ring(); }
Process g_proc;

// ------------------------------------------------------------------ logging
static std::mutex g_log_mu;
static FILE* g_log_file = nullptr;
static double g_log_t0 = -1;
} // namespace krt
extern "C" void kiln_log_set_file(const char* path) {
    std::lock_guard<std::mutex> lk(krt::g_log_mu);
    if (krt::g_log_file) { std::fclose(krt::g_log_file); krt::g_log_file = nullptr; }
    if (path && *path) krt::g_log_file = std::fopen(path, "w");
}
namespace krt {
void log(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mu);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "PocketKiln", buf);
#endif
    std::fprintf(stderr, "[kiln] %s\n", buf);
    if (g_log_file) {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        double t = ts.tv_sec + ts.tv_nsec * 1e-9;
        if (g_log_t0 < 0) g_log_t0 = t;
        std::fprintf(g_log_file, "[%9.3f] %s\n", t - g_log_t0, buf);
        std::fflush(g_log_file);
    }
}
void fatal(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    dump_ring();
    std::fflush(stderr);
    _exit(3);
}

double now_seconds() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

// ------------------------------------------------------------------ guest memory
static constexpr uint32_t HEAP_LO = 0x08000000u;
static constexpr uint32_t HEAP_HI = 0xF0000000u;
static std::mutex g_heap_mu;
static uint32_t g_heap_top = HEAP_LO;
} // namespace krt
extern "C" { uint32_t kiln_watch_addr = 0; }
static uint32_t g_watch_last = 0;
static int g_watch_hits = 0;
static uint32_t g_args_fn = 0;   // KILN_ARGS=<function>: log its stack arguments when it's entered (debug)
namespace krt { static KCpu* args_cpu(); }
using krt::args_cpu;
static void watch_init() {
    if (const char* w = kiln_switch("KILN_WATCH")) { kiln_watch_addr = (uint32_t)strtoul(w, nullptr, 16); g_watch_last = 0xDEADBEEFu; }
    if (const char* w = kiln_switch("KILN_ARGS")) {
        g_args_fn = (uint32_t)strtoul(w, nullptr, 16);
        if (!kiln_watch_addr) { kiln_watch_addr = 0x400000; g_watch_last = 0xDEADBEEFu; }
    }
}
extern "C" void kiln_watch_check(uint32_t va) {
    if (g_args_fn && va == g_args_fn) {
        static int n = 0;
        static uint32_t want_ret = kiln_switch("KILN_ARGS_RET") ? (uint32_t)strtoul(kiln_switch("KILN_ARGS_RET"), nullptr, 16) : 0;
        KCpu* c0 = args_cpu();
        uint32_t ra = 0; if (c0) memcpy(&ra, KMEM + c0->esp, 4);
        if (KCpu* c = c0; c && (!want_ret || ra == want_ret) && n++ < 40) {
            std::string a;
            for (int k = 0; k < 16; ++k) {
                uint32_t v; memcpy(&v, KMEM + c->esp + 4 * k, 4); float f; memcpy(&f, &v, 4);
                char b[40]; snprintf(b, sizeof b, " %08X(%g)", v, f); a += b;
            }
            krt::log("args %08X: eax %08X ecx %08X edx %08X ebx %08X esi %08X edi %08X ebp %08X esp %08X:%s", va, c->eax, c->ecx, c->edx, c->ebx, c->esi, c->edi, c->ebp, c->esp, a.c_str());
            for (const char* q = kiln_switch("KILN_ARGS_DEREF"); q && *q;) {   // 16 floats at those arguments
                int k = (int)strtol(q, (char**)&q, 10);
                uint32_t p; memcpy(&p, KMEM + c->esp + 4 * (k + 1), 4);
                std::string m;
                for (int j = 0; j < 16 && p > 0x10000 && p < 0xF0000000u; ++j) { float f; memcpy(&f, KMEM + p + 4 * j, 4); char b[20]; snprintf(b, sizeof b, " %g", f); m += b; }
                krt::log("  arg%d -> %08X:%s", k, p, m.c_str());
                if (*q == ',') ++q; else break;
            }
        }
    }
    if (kiln_watch_addr == 0x400000 && g_args_fn) return;
    uint32_t v;
    memcpy(&v, KMEM + kiln_watch_addr, 4);
    if (v == g_watch_last) return;
    uint32_t old = g_watch_last;
    g_watch_last = v;
    if (++g_watch_hits > 400) return;
    static int depth = kiln_switch("KILN_WATCH_DEPTH") ? atoi(kiln_switch("KILN_WATCH_DEPTH")) : 8;
    char buf[4096];
    int n = 0;
    for (uint32_t k = (uint32_t)depth; k >= 1; --k) n += snprintf(buf + n, sizeof buf - n, "%08X ", kiln_ring[(kiln_ring_i - 1 - k) & 4095]);
    float f;
    memcpy(&f, &v, 4);
    krt::log("watch %08X: %08X -> %08X (%g) before entering %08X; previous entries: %s", kiln_watch_addr, old, v, f, va, buf);
}
extern "C" uint32_t kiln_heap_top() { return krt::g_heap_top; }
namespace krt {
static std::unordered_map<uint32_t, uint32_t> g_blocks;     // ptr -> usable size
static std::unordered_map<uint32_t, uint32_t> g_requested;  // ptr -> the size asked for (HeapSize, _msize)
static std::map<uint32_t, std::vector<uint32_t>> g_free;     // size class -> free ptrs

static uint32_t size_class(uint32_t n) {
    if (n <= 16) return 16;
    if (n <= 1024) return (n + 15) & ~15u;
    uint32_t c = 2048;
    while (c < n && c < 0x80000000u) c <<= 1;
    return c;
}

bool interp_fault(uint32_t guest_addr, void* context);   // rt_x86interp.cpp
static void crash_context(void* uc);
static void on_segv(int sig, siginfo_t* si, void* uc) {
    uintptr_t a = (uintptr_t)si->si_addr;
    uintptr_t base = (uintptr_t)KMEM;
    if (a >= base && a < base + 0x100000000ull && interp_fault((uint32_t)(a - base), uc)) return;   // (it doesn't come back)
    if (a >= base && a < base + 0x100000000ull)
        log("SIGNAL %d: guest memory access at guest address 0x%08X", sig, (uint32_t)(a - base));
    else
        log("SIGNAL %d: host fault at %p", sig, si->si_addr);
    crash_context(uc);
    dump_ring();
    std::fflush(stderr);
    // KILN_CORE: let the fault happen again with the default action, so a core dump shows the host stack
    if (kiln_switch("KILN_CORE")) { signal(sig, SIG_DFL); return; }
    _exit(4);
}

bool mem_init() {
    void* want = KMEM;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void* p = mmap(want, 0x100000000ull, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p != want) {
        log("could not reserve guest address space at %p (got %p)", want, p);
        return false;
    }
    mprotect(p, 0x10000, PROT_NONE); // catch null pointer accesses
    static std::vector<uint8_t> altstack(1 << 16);
    stack_t ss {};
    ss.ss_sp = altstack.data();
    ss.ss_size = altstack.size();
    sigaltstack(&ss, nullptr);
    struct sigaction sa {};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    return true;
}

static std::vector<std::pair<uint32_t, uint32_t>> g_reserved;   // ranges the heap stays out of
void mem_reserve(uint32_t lo, uint32_t hi) {
    std::lock_guard<std::mutex> lk(g_heap_mu);
    g_reserved.push_back({lo, hi});
}
uint32_t galloc(uint32_t size, bool zero) {
    uint32_t sc = size_class(size ? size : 1);
    uint32_t p = 0;
    {
        std::lock_guard<std::mutex> lk(g_heap_mu);
        auto it = g_free.find(sc);
        if (it != g_free.end() && !it->second.empty()) {
            p = it->second.back();
            it->second.pop_back();
        } else {
            uint32_t align = sc >= 4096 ? 4096 : 16;
            uint32_t top = (g_heap_top + align - 1) & ~(align - 1);
            for (bool moved = true; moved;) {   // step over the game's modules
                moved = false;
                for (auto& [lo, hi] : g_reserved)
                    if ((uint64_t)top < hi && (uint64_t)top + sc > lo) { top = (hi + align - 1) & ~(align - 1); moved = true; }
            }
            if ((uint64_t)top + sc > HEAP_HI) return 0;
            p = top;
            g_heap_top = top + sc;
        }
        g_blocks[p] = sc;
        g_requested[p] = size;
    }
    if (zero) memset(KMEM + p, 0, sc);
    return p;
}
void gfree(uint32_t p) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_heap_mu);
    auto it = g_blocks.find(p);
    if (it == g_blocks.end()) return;
    g_free[it->second].push_back(p);
    g_blocks.erase(it);
    g_requested.erase(p);
}
uint32_t gsize_requested(uint32_t p) {
    std::lock_guard<std::mutex> lk(g_heap_mu);
    auto it = g_requested.find(p);
    return it == g_requested.end() ? 0 : it->second;
}
uint32_t gsize(uint32_t p) {
    std::lock_guard<std::mutex> lk(g_heap_mu);
    auto it = g_blocks.find(p);
    return it == g_blocks.end() ? 0 : it->second;
}
uint32_t grealloc(uint32_t p, uint32_t size) {
    if (!p) return galloc(size);
    uint32_t old = gsize(p);
    if (size <= old) { std::lock_guard<std::mutex> lk(g_heap_mu); g_requested[p] = size; return p; }
    uint32_t n = galloc(size);
    if (!n) return 0;
    memcpy(KMEM + n, KMEM + p, old);
    gfree(p);
    return n;
}

std::string gstr(uint32_t a, size_t max) {
    std::string s;
    if (!a) return s;
    while (s.size() < max) {
        char ch = (char)KMEM[a + s.size()];
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}
std::u16string gwstr(uint32_t a, size_t max) {
    std::u16string s;
    if (!a) return s;
    while (s.size() < max) {
        char16_t ch = (char16_t)rd16(a + 2 * (uint32_t)s.size());
        if (!ch) break;
        s.push_back(ch);
    }
    return s;
}
std::string gwstr_utf8(uint32_t a, size_t max) {
    std::u16string w = gwstr(a, max);
    std::string o;
    for (char16_t ch : w) {
        if (ch < 0x80) o.push_back((char)ch);
        else if (ch < 0x800) { o.push_back((char)(0xC0 | (ch >> 6))); o.push_back((char)(0x80 | (ch & 0x3F))); }
        else { o.push_back((char)(0xE0 | (ch >> 12))); o.push_back((char)(0x80 | ((ch >> 6) & 0x3F))); o.push_back((char)(0x80 | (ch & 0x3F))); }
    }
    return o;
}
void gputs(uint32_t a, const std::string& s) { memcpy(KMEM + a, s.c_str(), s.size() + 1); }
void gputws(uint32_t a, const std::u16string& s) {
    for (size_t k = 0; k <= s.size(); ++k) wr16(a + 2 * (uint32_t)k, k < s.size() ? s[k] : 0);
}
uint32_t gstrdup(const std::string& s) {
    uint32_t p = galloc((uint32_t)s.size() + 1);
    gputs(p, s);
    return p;
}

// ------------------------------------------------------------------ thunks / imports
struct Thunk { std::string name; HostFn fn; uint8_t cat; double secs = 0; uint32_t calls = 0; bool cheap = false; };
// Tiny functions some games call tens of thousands of times a frame (MSVC's C runtime looks up its per-thread data
// through GetLastError / FlsGetValue / SetLastError on every errno or locale access): called without timing them.
static bool thunk_is_cheap(const std::string& name) {
    static const char* const names[] = {"GetLastError", "SetLastError", "TlsGetValue", "TlsSetValue", "FlsGetValue",
        "FlsSetValue", "GetCurrentThreadId", "GetCurrentThread", "InterlockedIncrement", "InterlockedDecrement",
        "InterlockedExchange", "InterlockedCompareExchange", "InterlockedExchangeAdd", "EnterCriticalSection",
        "LeaveCriticalSection", "timeGetTime", "GetTickCount", "QueryPerformanceCounter",
        "ID3DXMatrixStack::GetTop", "ID3DXEffect::SetInt", "ID3DXEffect::SetBool", "ID3DXEffect::SetFloat",
        "ID3DXEffect::SetVector", "ID3DXEffect::SetMatrix", "ID3DXEffect::SetTexture"};
    size_t bang = name.find('!');
    std::string fn = bang == std::string::npos ? name : name.substr(bang + 1);
    for (const char* n : names) if (fn == n) return true;
    return false;
}
static std::vector<Thunk> g_thunks;
static std::unordered_map<std::string, HostFn> g_imports; // "dll!name" (lowercase dll)
static std::mutex g_thunk_mu;
static thread_local uint32_t t_current_thunk = 0;

static std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

// timing buckets for runtime calls (see perf_take): 0 other, 1 rendering, 2 audio, 3 waiting
static uint8_t thunk_category(const std::string& n) {
    std::string l = lower(n);
    if (l.find("idirect3d") != std::string::npos || l.rfind("d3d9", 0) == 0 || l.rfind("d3dx9", 0) == 0 || l.find("id3dx") != std::string::npos) return 1;
    if (l.find("idirectsound") != std::string::npos || l.rfind("dsound", 0) == 0) return 2;
    if (l.find("!sleep") != std::string::npos || l.find("waitforsingleobject") != std::string::npos ||
        l.find("waitformultipleobjects") != std::string::npos || l.find("switchtothread") != std::string::npos)
        return 3;
    return 0;
}

uint32_t reg_thunk(const std::string& name, HostFn fn) {
    std::lock_guard<std::mutex> lk(g_thunk_mu);
    g_thunks.push_back({name, fn, thunk_category(name), 0, 0, thunk_is_cheap(name)});
    return KTHUNK_BASE + 4u * (uint32_t)(g_thunks.size() - 1);
}

void reg_import(const char* dll, const char* name, HostFn fn) { g_imports[lower(dll) + "!" + name] = fn; }
uint32_t make_stub(const std::string& name, int nargs, uint32_t def);
static std::unordered_map<std::string, std::pair<int, uint32_t>> g_import_stubs;   // "dll!name" -> (args, value)
void reg_import_stub(const char* dll, const char* name, int nargs, uint32_t value) {
    g_import_stubs[lower(dll) + "!" + name] = {nargs, value};
}

// Imports that are data, not functions (msvcrt's _adjust_fdiv): the import table points at zeroed guest memory
static std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> g_data_imports;   // "dll!name" -> (size, address)
void reg_data_import(const char* dll, const char* name, uint32_t size) { g_data_imports[lower(dll) + "!" + name] = {size, 0}; }
static uint32_t data_import(const std::string& key) {
    auto it = g_data_imports.find(key);
    if (it == g_data_imports.end()) return 0;
    if (!it->second.second) it->second.second = galloc(it->second.first < 16 ? 16 : it->second.first, true);
    return it->second.second;
}

static void missing_import(KCpu* c) {
    (void)c;
    fatal("called an unimplemented Windows function (see thunk name above)");
}

// The name a DLL's functions are registered under: lower case with ".dll". The D3DX 9 DLLs (d3dx9_24.dll to
// d3dx9_43.dll) share one set, registered as d3dx9_43.dll: a game calls only functions its version has, and those
// kept their arguments from version to version.
static std::string import_dll_key(const std::string& dll) {
    std::string d = lower(dll);
    if (d.size() < 4 || d.substr(d.size() - 4) != ".dll") d += ".dll";
    if (d.size() == 12 && d.compare(0, 6, "d3dx9_") == 0 && isdigit((unsigned char)d[6]) && isdigit((unsigned char)d[7])) d = "d3dx9_43.dll";
    // D3DX 8 (GameMaker 8's runner unpacks its own copy and loads it): the maths and texture helpers it shares with 9
    if (d == "d3dx8.dll" || (d.size() > 10 && d.compare(d.size() - 10, 10, "\\d3dx8.dll") == 0)) d = "d3dx9_43.dll";
    return d;
}

bool runtime_has_dll(const std::string& dll) {
    std::string d = import_dll_key(dll);
    d += "!";
    for (auto& [k, v] : g_imports) if (k.compare(0, d.size(), d) == 0) return true;
    for (auto& [k, v] : g_import_stubs) if (k.compare(0, d.size(), d) == 0) return true;
    return false;
}

bool import_is_failing_stub(const std::string& dll, const std::string& name) {
    std::string d = import_dll_key(dll);
    if (g_imports.count(d + "!" + name)) return false;
    auto s = g_import_stubs.find(d + "!" + name);
    return s != g_import_stubs.end() && (s->second.second & 0x80000000u);
}

uint32_t resolve_import_optional(const std::string& dll, const std::string& name) {
    std::string d = import_dll_key(dll);
    auto it = g_imports.find(d + "!" + name);
    if (it == g_imports.end()) {
        auto s = g_import_stubs.find(d + "!" + name);
        return s == g_import_stubs.end() ? 0 : make_stub(dll + "!" + name, s->second.first, s->second.second);
    }
    return reg_thunk(dll + "!" + name, it->second);
}

uint32_t resolve_import(const std::string& dll, const std::string& name) {
    std::string d = import_dll_key(dll);
    if (uint32_t a = data_import(d + "!" + name)) return a;
    auto it = g_imports.find(d + "!" + name);
    if (it != g_imports.end()) return reg_thunk(dll + "!" + name, it->second);
    auto s = g_import_stubs.find(d + "!" + name);
    if (s != g_import_stubs.end()) return make_stub(dll + "!" + name, s->second.first, s->second.second);
    log("import not implemented: %s!%s", dll.c_str(), name.c_str());
    return reg_thunk("MISSING " + dll + "!" + name, missing_import);
}

// ------------------------------------------------------------------ menu detection for touch controls
static uint32_t g_mode_addr = 0;
static std::vector<uint32_t> g_play_modes;
static uint32_t g_mode_size = 2;
void touch_modes_configure(uint32_t addr, const std::vector<uint32_t>& play, uint32_t size) { g_mode_addr = addr; g_play_modes = play; g_mode_size = size; }
// 1: title screen / menu / movie, 0: gameplay, -1: this game doesn't say
extern "C" int kiln_in_menu() {
    if (!g_mode_addr) return -1;
    uint32_t m = g_mode_size == 4 ? rd32(g_mode_addr) : rd16(g_mode_addr);
    for (uint32_t p : g_play_modes) if (p == m) return 0;
    return 1;
}

static uint32_t g_pause_addr = 0;
void pause_configure(uint32_t addr) { g_pause_addr = addr; }
extern "C" int kiln_is_paused() { return g_pause_addr && rd32(g_pause_addr) ? 1 : 0; }

// ------------------------------------------------------------------ cheats (values held every frame)
struct CheatW { uint32_t addr, size, value; };
static std::vector<CheatW> g_cheats;
void cheat_add(uint32_t addr, uint32_t size, uint32_t value) { g_cheats.push_back({addr, size, value}); }
// one-shot writes (a level select): made at the start of a frame once the condition holds ("addr:size:value", or
// none), from any thread
static std::mutex g_warp_mu;
static std::vector<CheatW> g_warp_writes;
static CheatW g_warp_when{0, 0, 0};
static bool g_warp_pending = false;
static bool parse_writes(const std::string& spec, std::vector<CheatW>& out) {
    size_t a = 0;
    while (a < spec.size()) {
        size_t b = spec.find(',', a);
        if (b == std::string::npos) b = spec.size();
        std::string w = spec.substr(a, b - a);
        unsigned long ad = 0, sz = 0, v = 0;
        if (sscanf(w.c_str(), "%li:%lu:%li", (long*)&ad, &sz, (long*)&v) == 3 && (sz == 1 || sz == 2 || sz == 4))
            out.push_back({(uint32_t)ad, (uint32_t)sz, (uint32_t)v});
        a = b + 1;
    }
    return !out.empty();
}
void warp_request(const std::string& writes, const std::string& when) {
    std::vector<CheatW> w, c;
    if (!parse_writes(writes, w)) { log("warp: nothing to write in \"%s\"", writes.c_str()); return; }
    parse_writes(when, c);
    std::lock_guard<std::mutex> lk(g_warp_mu);
    g_warp_writes = w;
    g_warp_when = c.empty() ? CheatW{0, 0, 0} : c[0];
    g_warp_pending = true;
    log("warp: %zu writes queued%s", w.size(), c.empty() ? "" : " (waiting for the game to be ready)");
}
static uint32_t rd_size(uint32_t a, uint32_t size) { return size == 1 ? rd8(a) : size == 2 ? rd16(a) : rd32(a); }
uint32_t peek_guest(uint32_t a, uint32_t size) { return rd_size(a, size); }
static void warp_apply() {
    std::lock_guard<std::mutex> lk(g_warp_mu);
    if (!g_warp_pending) return;
    if (g_warp_when.size && rd_size(g_warp_when.addr, g_warp_when.size) != g_warp_when.value) return;
    for (auto& w : g_warp_writes) {
        if (w.size == 1) wr8(w.addr, (uint8_t)w.value);
        else if (w.size == 2) wr16(w.addr, (uint16_t)w.value);
        else wr32(w.addr, w.value);
    }
    g_warp_pending = false;
    log("warp: done");
}
void cheats_apply() {
    warp_apply();
    for (auto& w : g_cheats) {
        if (w.size == 1) wr8(w.addr, (uint8_t)w.value);
        else if (w.size == 2) wr16(w.addr, (uint16_t)w.value);
        else wr32(w.addr, w.value);
    }
    cheat_table_apply();
}

// ------------------------------------------------------------------ dispatcher
static KFunc find_func(uint32_t va) {
    for (const auto& t : g_tables) {
        if (!t.count || va < t.funcs[0].va || va > t.funcs[t.count - 1].va) continue;
        size_t lo = 0, hi = t.count;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (t.funcs[mid].va < va) lo = mid + 1;
            else hi = mid;
        }
        if (lo < t.count && t.funcs[lo].va == va) return t.funcs[lo].fn;
    }
    return nullptr;
}

// Cheap timestamps for timing runtime calls: a few CPU cycles to read, where clock_gettime costs
// tens of nanoseconds, which adds up over ~60k calls a frame.
static inline uint64_t fast_ticks() {
#if defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return (uint64_t)(now_seconds() * 1e9);
#endif
}
static double tick_seconds() {
    static const double s = [] {
#if defined(__aarch64__)
        uint64_t f;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
        return f ? 1.0 / (double)f : 1e-9;
#elif defined(__x86_64__)
        double t0 = now_seconds();
        uint64_t c0 = fast_ticks();
        while (now_seconds() - t0 < 0.02) {}
        return (now_seconds() - t0) / (double)(fast_ticks() - c0);
#else
        return 1e-9;
#endif
    }();
    return s;
}

// per-thread time spent in runtime calls, by category (only the outermost call is timed)
static thread_local double t_perf[4];
static thread_local uint32_t t_perf_calls[4];
static thread_local int t_perf_depth;
void perf_take(double secs[4], uint32_t calls[4]) {
    for (int k = 0; k < 4; ++k) { secs[k] = t_perf[k]; calls[k] = t_perf_calls[k]; t_perf[k] = 0; t_perf_calls[k] = 0; }
}

// Which threads keep a processor busy (from /proc: CPU time since the last report, as % of one core), and the
// frame rate over that time: tells a game that's slow on its own code from one waiting on drawing. Game threads are
// named after their start address (g + hex), the drawing thread is the main one.
static void log_thread_cpu(uint32_t frames) {
    static std::map<int, uint64_t> last;
    static double last_t = 0;
    double now = now_seconds();
    double span = last_t ? now - last_t : 0;
    last_t = now;
    static const long hz = sysconf(_SC_CLK_TCK);
    std::vector<std::pair<double, std::string>> busy;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            int tid = atoi(e->d_name);
            if (tid <= 0) continue;
            char path[64], buf[512];
            snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
            FILE* f = fopen(path, "r");
            if (!f) continue;
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            char* lp = strchr(buf, '(');
            char* rp = strrchr(buf, ')');
            if (!lp || !rp) continue;
            std::string name(lp + 1, rp);
            // after ") ": state, then fields 4..; utime and stime are fields 14 and 15
            unsigned long long ut = 0, st = 0;
            char* q = rp + 2;
            for (int field = 3; field < 14 && q; ++field) { q = strchr(q, ' '); if (q) ++q; }
            if (!q || sscanf(q, "%llu %llu", &ut, &st) != 2) continue;
            uint64_t ticks = ut + st;
            auto it = last.find(tid);
            if (it != last.end() && span > 0) {
                double pct = (double)(ticks - it->second) / hz / span * 100.0;
                if (pct >= 5) busy.push_back({pct, name + "/" + std::to_string(tid)});
            }
            last[tid] = ticks;
        }
        closedir(d);
    }
    if (span <= 0) return;
    std::sort(busy.begin(), busy.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string out;
    char b[96];
    long rss_kb = 0;   // memory in use (resident), from /proc
    if (FILE* f = fopen("/proc/self/status", "r")) {
        char line[128];
        while (fgets(line, sizeof line, f)) if (!strncmp(line, "VmRSS:", 6)) { rss_kb = atol(line + 6); break; }
        fclose(f);
    }
    snprintf(b, sizeof b, "perf: %.1f fps over %.1f s, %ld MB in use; busy threads (%% of a core):", frames / span, span, rss_kb / 1024);
    out = b;
    for (size_t k = 0; k < busy.size() && k < 8; ++k) { snprintf(b, sizeof b, " %s %.0f", busy[k].second.c_str(), busy[k].first); out += b; }
    log("%s", out.c_str());
}

// Logs the runtime calls that took the most time since the last report, per frame, then resets.
void perf_log_top(uint32_t frames, int n) {
    if (!frames) frames = 1;
    std::vector<std::pair<double, size_t>> v;
    for (size_t i = 0; i < g_thunks.size(); ++i)
        if (g_thunks[i].calls) v.push_back({g_thunks[i].secs, i});
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string out = "perf top calls (ms/frame, calls/frame):";
    char buf[160];
    for (int k = 0; k < n && k < (int)v.size(); ++k) {
        const Thunk& t = g_thunks[v[k].second];
        snprintf(buf, sizeof buf, " %s %.2f/%u", t.name.c_str(), t.secs * 1000.0 / frames, t.calls / frames);
        out += buf;
    }
    for (auto& t : g_thunks) { t.secs = 0; t.calls = 0; }
    log("%s", out.c_str());
    log_thread_cpu(frames);
}

// indirect calls and jumps (virtual calls, function pointers): a per-thread cache of recent targets in front
// of the function tables' binary search. Unreal Engine games make thousands of distinct virtual calls a frame.
static constexpr uint32_t kCacheSlots = 16384;
static thread_local uint32_t t_cache_va[kCacheSlots];
static thread_local KFunc t_cache_fn[kCacheSlots];

// ------------------------------------------------------------------ stall reporter
// Each thread notes which Windows function it is in (or last called) and from where. If the game shows no new frame
// for a while, a watchdog writes that down for every thread: where a game that stopped is waiting.
struct ThreadWatch { std::atomic<uint32_t> tid{0}, thunk{0}, ret{0}; std::atomic<bool> inside{false}, used{false}; };
static constexpr int kWatchSlots = 64;
static ThreadWatch g_watch[kWatchSlots + 1];   // the last one is shared by threads past the first 64
static std::atomic<int> g_watch_n{0};
static thread_local ThreadWatch* t_watch = nullptr;
static inline ThreadWatch* watch_slot(KCpu* c) {
    if (!t_watch) {
        int i = g_watch_n.fetch_add(1);
        t_watch = &g_watch[i < kWatchSlots ? i : kWatchSlots];
        t_watch->tid.store(c->thread_id, std::memory_order_relaxed);
        t_watch->used.store(true, std::memory_order_relaxed);
    }
    return t_watch;
}
extern std::atomic<uint32_t> g_presents;   // rt_d3d9.cpp
void stall_watch_start() {
    std::thread([] {
        uint32_t last = g_presents.load();
        double since = now_seconds();
        bool reported = false;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            double now = now_seconds();
            uint32_t p = g_presents.load();
            if (p != last || kplat::paused()) { last = p; since = now; reported = false; continue; }
            if (p == 0 || reported || now - since < 5.0) continue;
            reported = true;
            log("stall: no new frame for %.0f s (after frame %u; a long load does this too). What each game thread is doing:", now - since, p);
            std::lock_guard<std::mutex> lk(g_thunk_mu);
            for (int k = 0; k <= kWatchSlots; ++k) {
                ThreadWatch& w = g_watch[k];
                if (!w.used.load()) continue;
                uint32_t idx = w.thunk.load();
                const char* name = idx < g_thunks.size() ? g_thunks[idx].name.c_str() : "?";
                log("  thread %u: %s %s (called from %08X)%s", w.tid.load(), w.inside.load() ? "in" : "running game code; last called", name,
                    w.ret.load(), k == kWatchSlots ? " [one of several threads]" : "");
            }
        }
    }).detach();
}

// ---- threads another thread can stop ("stop_threads" in the game's config) ----
// Mono's garbage collector suspends every other thread (SuspendThread), reads where its stack is (GetThreadContext)
// and scans it. A thread here is stopped where its state is whole: it parks when it next passes a safe point (a call
// through the dispatcher, the interpreter's loop, coming back from a Windows function), and one inside a Windows
// function counts as stopped already, parking as it comes out. At those points every guest register is in its KCpu.
struct Stop {
    std::atomic<int> req{0};            // suspensions asked for and not yet undone
    std::atomic<bool> in_guest{false};  // running the game's code (not inside the runtime's)
    std::atomic<bool> parked{false};
    std::atomic<bool> exited{false};
    KCpu* cpu = nullptr;
    std::mutex m;
    std::condition_variable cv;
};
bool g_stop_threads = false;
static std::mutex g_stops_m;
static std::unordered_map<uint32_t, Stop*> g_stops;   // by thread id (kept after the thread ends: handles may outlive it)
struct StopOwner {
    Stop* s = nullptr;
    ~StopOwner() { if (s) { s->exited.store(true); s->in_guest.store(false); } }
};
static thread_local StopOwner t_stop;
static void stop_register(KCpu* c, bool in_guest) {
    if (!g_stop_threads || t_stop.s) return;
    Stop* s = new Stop();
    s->cpu = c;
    s->in_guest.store(in_guest);
    t_stop.s = s;
    std::lock_guard<std::mutex> lk(g_stops_m);
    g_stops[c->thread_id] = s;
}
static void stop_park(Stop* s) {
    std::unique_lock<std::mutex> lk(s->m);
    s->parked.store(true);
    s->cv.wait(lk, [&] { return s->req.load() <= 0; });
    s->parked.store(false);
}
static inline void stop_point() { Stop* s = t_stop.s; if (s && s->req.load(std::memory_order_relaxed) > 0) stop_park(s); }
void interp_stop_point() { stop_point(); }   // (rt_x86interp.cpp's loop)
// entering or leaving the runtime's own code; the value to give back to stop_host_leave
static inline bool stop_host_enter() { Stop* s = t_stop.s; return s ? s->in_guest.exchange(false) : false; }
static inline void stop_host_leave(bool was) { Stop* s = t_stop.s; if (s && was) { s->in_guest.store(true); stop_point(); } }
static Stop* stop_of(uint32_t tid) {
    std::lock_guard<std::mutex> lk(g_stops_m);
    auto it = g_stops.find(tid);
    return it == g_stops.end() ? nullptr : it->second;
}
// SuspendThread / ResumeThread on another thread (by id): the count before, or -1
static uint32_t stop_suspend(uint32_t tid) {
    Stop* s = stop_of(tid);
    if (!s) return 0xFFFFFFFFu;
    int prev = s->req.fetch_add(1);
    if (s == t_stop.s) { stop_park(s); return (uint32_t)prev; }   // (itself: until another thread resumes it)
    for (int spins = 0; !(s->parked.load() || !s->in_guest.load() || s->exited.load()); ++spins) {
        if (spins > 40000) { log("SuspendThread: thread %u didn't reach a point where it can stop; going on", tid); break; }   // (2 s)
        usleep(50);
    }
    return (uint32_t)prev;
}
static uint32_t stop_resume(uint32_t tid) {
    Stop* s = stop_of(tid);
    if (!s) return 0xFFFFFFFFu;
    int prev = s->req.load();
    if (prev > 0) { std::lock_guard<std::mutex> lk(s->m); s->req.fetch_sub(1); }
    s->cv.notify_all();
    return (uint32_t)prev;
}

void seh_try_resume_any(KCpu* c, uint32_t t);
void interp_run(KCpu* c, uint32_t eip);   // rt_x86interp.cpp
// the game makes code as it runs (its config's "runtime_code": true): unknown addresses are interpreted, not an error
bool g_runtime_code = false;
static inline bool interp_wanted() { return g_runtime_code; }
bool d3d_thread_check(const char* name);   // rt_d3d9.cpp: true on a thread other than the device's
void d3d_thread_done();
static inline void dispatch(KCpu* c, uint32_t t, const char* how) {
    if (t >= KTHUNK_BASE) {
        uint32_t idx = (t - KTHUNK_BASE) / 4;
        if (idx >= g_thunks.size()) fatal("%s to bad thunk 0x%08X", how, t);
        struct InHost { bool was = stop_host_enter(); ~InHost() { stop_host_leave(was); } } in_host;   // (see Stop)
        ThreadWatch* w = watch_slot(c);
        w->thunk.store(idx, std::memory_order_relaxed);
        w->ret.store(rd32(c->esp), std::memory_order_relaxed);
        w->inside.store(true, std::memory_order_relaxed);
        const bool other_gl = g_thunks[idx].cat == 1 && d3d_thread_check(g_thunks[idx].name.c_str());
        if (other_gl) {   // Direct3D from a second thread (a loading screen's): on a context of its own, then flushed
            g_thunks[idx].fn(c);
            d3d_thread_done();
            w->inside.store(false, std::memory_order_relaxed);
            return;
        }
        if (g_thunks[idx].cheap && !g_trace_imports) {
            t_current_thunk = t;
            g_thunks[idx].fn(c);
            w->inside.store(false, std::memory_order_relaxed);
            return;
        }
        if (g_trace_imports) log("-> %s (esp=%08X ret=%08X)", g_thunks[idx].name.c_str(), c->esp, rd32(c->esp));
        if (g_thunks[idx].fn == missing_import) log("missing: %s", g_thunks[idx].name.c_str());
        t_current_thunk = t;
        if (t_perf_depth++ == 0) {
            uint64_t t0 = fast_ticks();
            g_thunks[idx].fn(c);
            double dt = (double)(fast_ticks() - t0) * tick_seconds();
            t_perf[g_thunks[idx].cat] += dt;
            t_perf_calls[g_thunks[idx].cat]++;
            g_thunks[idx].secs += dt;  // profiling only: unsynchronised across threads
            g_thunks[idx].calls++;
        } else {
            g_thunks[idx].fn(c);
        }
        --t_perf_depth;
        w->inside.store(false, std::memory_order_relaxed);
        return;
    }
    // KILN_DBG_WSTR=<addr>: log the wide string in the first (or, for methods, second) stack argument whenever that
    // function is called indirectly (an error device's Serialize, say)
    static const uint32_t dbg_wstr = kiln_switch("KILN_DBG_WSTR") ? (uint32_t)strtoul(kiln_switch("KILN_DBG_WSTR"), nullptr, 16) : 0;
    if (dbg_wstr && t == dbg_wstr)
        log("%08X(\"%s\" / \"%s\")", t, gwstr_utf8(rd32(c->esp + 4), 400).c_str(), gwstr_utf8(rd32(c->esp + 8), 400).c_str());
    stop_point();
    uint32_t slot = ((t >> 2) ^ (t >> 14)) & (kCacheSlots - 1);
    KFunc f;
    if (t_cache_va[slot] == t && t_cache_fn[slot]) f = t_cache_fn[slot];
    else {
        f = find_func(t);
        if (!f && how[0] == 'j') seh_try_resume_any(c, t);   // a longjmp to a setjmp call's return address
        // A routine that takes its return address off the stack, drops a variable number of arguments and jumps to
        // it (Delphi's string concatenation helpers): that jump is its return. The caller's compiled code goes on
        // from there when this routine's returns.
        if (!f && how[0] == 'j' && t >= 0x10005 && rd8(t - 5) == 0xE8 && find_func(t - 5 + 5 + rd32(t - 4))) return;
        // Delphi's MakeObjectInstance: a window procedure that is a few bytes written at run time, "call <block>"
        // with the object's method after it, where <block> is "pop ecx; jmp StdWndProc". Done here: ecx gets the
        // address after the call and the routine it jumps to is entered.
        if (!f && t >= 0x10000 && t < 0xFFE00000u && rd8(t) == 0xE8) {
            uint32_t blk = t + 5 + rd32(t + 1);
            if (blk >= 0x10000 && blk < 0xFFE00000u && rd8(blk) == 0x59 && rd8(blk + 1) == 0xE9) {
                uint32_t to = blk + 6 + rd32(blk + 2);
                if (KFunc g = find_func(to)) {
                    c->ecx = t + 5;
                    g(c);
                    return;
                }
            }
        }
        // code that wasn't in the game's files when it was recompiled (made as the game runs: a JIT's): interpreted
        if (!f && t >= 0x10000 && t < 0xFFE00000u && interp_wanted()) { interp_run(c, t); return; }
        if (!f) {
            log("regs eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X ebp=%08X", c->eax, c->ecx, c->edx, c->ebx, c->esi, c->edi, c->ebp);
            log("thread %u esp=%08X stack: %08X %08X %08X %08X %08X %08X %08X %08X", c->thread_id, c->esp, rd32(c->esp), rd32(c->esp + 4),
                rd32(c->esp + 8), rd32(c->esp + 12), rd32(c->esp + 16), rd32(c->esp + 20), rd32(c->esp + 24), rd32(c->esp + 28));
            fatal("%s to unknown guest address 0x%08X (add it to the game config's extra_entries)", how, t);
        }
        t_cache_va[slot] = t;
        t_cache_fn[slot] = f;
    }
    f(c);
}

} // namespace krt

using namespace krt;

extern "C" void kiln_call(KCpu* c, uint32_t t) { dispatch(c, t, "call"); }
// ------------------------------------------------------------------ exception continuations
static thread_local KSehRec* kiln_seh_head = nullptr;
extern "C" void kiln_seh_push(KCpu* c, KSehRec* r, const uint32_t* k, uint32_t n) {
    r->prev = kiln_seh_head; r->conts = k; r->n = n; r->entry_esp = c->esp; r->target = 0; kiln_seh_head = r;
}
extern "C" void kiln_seh_pop(KSehRec* r) { kiln_seh_head = r->prev; }
namespace krt {
bool interp_compiled(uint32_t va) { return find_func(va) != nullptr; }   // (for rt_x86interp.cpp)
void* interp_seh_get() { return kiln_seh_head; }
void interp_seh_set(void* head) { kiln_seh_head = (KSehRec*)head; }
}
#if defined(__ANDROID__) && defined(__aarch64__)
// game code built on the phone declares the jump buffer itself (kiln_rt.h, KILN_FREESTANDING)
static_assert(sizeof(long[33]) == sizeof(sigjmp_buf), "bionic's sigjmp_buf changed size; update kiln_rt.h");
#endif
static thread_local int t_seh_depth = 0;       // > 0 while RaiseException is running the guest's handlers
static thread_local int t_seh_perf_depth = 0;  // profiling depth to restore when a continuation is taken
namespace krt {
void seh_dispatch_begin() { if (t_seh_depth++ == 0) t_seh_perf_depth = t_perf_depth > 0 ? t_perf_depth - 1 : 0; }
void seh_dispatch_end() { if (t_seh_depth > 0) --t_seh_depth; }
}
// The guest's exception handler has finished a catch block and jumps to the continuation with esp/ebp set to the
// catching function's frame. Find that function's landing point on the host stack (innermost one owning the
// address whose frame lies above the new esp) and unwind the host stack to it.
static void seh_try_resume(KCpu* c, uint32_t t) {
    const bool in_dispatch = t_seh_depth != 0;
    for (KSehRec* r = kiln_seh_head; r; r = r->prev) {
        if (r->entry_esp <= c->esp) continue;
        for (uint32_t k = 0; k < r->n; ++k) {
            if (r->conts[k] != t) continue;
            if (g_trace_imports) log("exception continues at %08X (esp=%08X)", t, c->esp);
            r->target = t;
            kiln_seh_head = r;
            t_seh_depth = 0;
            if (in_dispatch) t_perf_depth = t_seh_perf_depth;
            siglongjmp(r->jb, 1);
        }
    }
    if (g_trace_imports) {
        std::string recs;
        for (KSehRec* r = kiln_seh_head; r; r = r->prev) { char b[48]; snprintf(b, sizeof b, " [esp %08X, %u]", r->entry_esp, r->n); recs += b; }
        log("exception continuation %08X (esp=%08X) has no landing point:%s", t, c->esp, recs.c_str());
    }
}
namespace krt { void seh_try_resume_any(KCpu* c, uint32_t t) { seh_try_resume(c, t); } }
extern "C" void kiln_jump(KCpu* c, uint32_t t) {
    if (__builtin_expect(t_seh_depth != 0, 0)) seh_try_resume(c, t);
    dispatch(c, t, "jump");
}
extern "C" void kiln_unimpl(KCpu* c, uint32_t va, const char* what) {
    fatal("unimplemented instruction '%s' at 0x%08X (esp=%08X)", what, va, c->esp);
}
extern "C" void kiln_fault(KCpu* c, uint32_t va, const char* what) {
    fatal("guest fault '%s' at 0x%08X (eax=%08X ecx=%08X edx=%08X esp=%08X)", what, va, c->eax, c->ecx, c->edx, c->esp);
}

namespace krt {

// ------------------------------------------------------------------ COM objects
static std::mutex g_com_mu;
static std::unordered_map<uint32_t, void*> g_com_host;
static std::unordered_map<uint32_t, uint32_t> g_com_refs;

uint32_t make_stub(const std::string& name, int nargs, uint32_t def);

uint32_t com_new(ComClass& cls, void* host, uint32_t extra) {
    if (!cls.vtbl) {
        uint32_t n = (uint32_t)cls.methods.size();
        cls.vtbl = galloc(4 * n, true);
        for (uint32_t k = 0; k < n; ++k) {
            auto& m = cls.methods[k];
            uint32_t t;
            if (m.fn) {
                t = reg_thunk(cls.name + "::" + m.name, m.fn);
            } else {
                t = make_stub(cls.name + "::" + m.name, m.nargs, m.def);
            }
            wr32(cls.vtbl + 4 * k, t);
        }
    }
    uint32_t obj = galloc(8 + extra, true);
    wr32(obj, cls.vtbl);
    std::lock_guard<std::mutex> lk(g_com_mu);
    g_com_host[obj] = host;
    g_com_refs[obj] = 1;
    return obj;
}
void* com_host(uint32_t obj) {
    std::lock_guard<std::mutex> lk(g_com_mu);
    auto it = g_com_host.find(obj);
    return it == g_com_host.end() ? nullptr : it->second;
}
void com_set_host(uint32_t obj, void* host) {
    std::lock_guard<std::mutex> lk(g_com_mu);
    g_com_host[obj] = host;
}
uint32_t com_refcount(uint32_t obj) {
    std::lock_guard<std::mutex> lk(g_com_mu);
    return g_com_refs[obj];
}
void com_addref(KCpu* c) {
    uint32_t obj = arg(c, 0);
    uint32_t r;
    { std::lock_guard<std::mutex> lk(g_com_mu); r = ++g_com_refs[obj]; }
    ret(c, 1, r);
}
void com_release(KCpu* c) {
    uint32_t obj = arg(c, 0);
    uint32_t r;
    { std::lock_guard<std::mutex> lk(g_com_mu); r = g_com_refs[obj] ? --g_com_refs[obj] : 0; }
    ret(c, 1, r);
}

// Stubs: one thunk per (name, nargs, default). The thunk index identifies the stub.
struct StubInfo { std::string name; int nargs; uint32_t def; };
static std::unordered_map<uint32_t, StubInfo> g_stubs; // thunk addr -> info
static void stub_entry(KCpu* c);

uint32_t make_stub(const std::string& name, int nargs, uint32_t def) {
    uint32_t t = reg_thunk(name, stub_entry);
    std::lock_guard<std::mutex> lk(g_thunk_mu);
    g_stubs[t] = {name, nargs, def};
    return t;
}

} // namespace krt

namespace krt {
static void stub_entry(KCpu* c) {
    auto it = g_stubs.find(t_current_thunk);
    if (it == g_stubs.end()) fatal("stub without info");
    static std::mutex mu;
    static std::unordered_map<std::string, int> seen;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (seen[it->second.name]++ < 3) log("stub: %s -> 0x%X", it->second.name.c_str(), it->second.def);
    }
    ret(c, it->second.nargs, it->second.def);
}
} // namespace krt

// ------------------------------------------------------------------ handles
namespace krt {
static std::mutex g_h_mu;
static std::unordered_map<uint32_t, KObject*> g_handles;
static uint32_t g_next_handle = 0x1000;

uint32_t handle_new(KObject* o) {
    std::lock_guard<std::mutex> lk(g_h_mu);
    uint32_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = o;
    return h;
}
KObject* handle_get(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_h_mu);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}
void handle_close(uint32_t h) {
    KObject* o = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_h_mu);
        auto it = g_handles.find(h);
        if (it == g_handles.end()) return;
        o = it->second;
        g_handles.erase(it);
    }
    o->release();
}

// ------------------------------------------------------------------ threads
static thread_local KCpu* t_cpu = nullptr;
static thread_local uint32_t t_last_error = 0;
static std::atomic<uint32_t> g_next_tid{0x100};

void set_last_error(uint32_t e) {
    t_last_error = e;
    if (t_cpu && t_cpu->fs_base) wr32(t_cpu->fs_base + 0x34, e);
}
uint32_t get_last_error() { return t_cpu && t_cpu->fs_base ? rd32(t_cpu->fs_base + 0x34) : t_last_error; }

KCpu* cpu_current() { return t_cpu; }

// For a crash report (in the fault handler): the game function that was running (from the host program counter),
// the thread's registers, the Windows function it last called, and guest return addresses found on its stack.
static void crash_context(void* ucv) {
    uintptr_t pc = 0;
#if defined(__aarch64__)
    if (ucv) pc = (uintptr_t)((ucontext_t*)ucv)->uc_mcontext.pc;
#elif defined(__x86_64__)
    if (ucv) pc = (uintptr_t)((ucontext_t*)ucv)->uc_mcontext.gregs[REG_RIP];
#endif
    uint32_t best_va = 0;
    uintptr_t best_fn = 0;
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (auto& t : g_tables)
        for (unsigned k = 0; k < t.count; ++k) {
            uintptr_t f = (uintptr_t)t.funcs[k].fn;
            if (f <= pc && f > best_fn) { best_fn = f; best_va = t.funcs[k].va; }
            lo = std::min(lo, t.funcs[k].va);
            hi = std::max(hi, t.funcs[k].va);
        }
    if (best_fn) log("  in game function %08X (+%zu bytes of its compiled code)", best_va, (size_t)(pc - best_fn));
    KCpu* c = t_cpu;
    if (!c) return;
    log("  thread %u: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X", c->thread_id, c->eax, c->ecx,
        c->edx, c->ebx, c->esi, c->edi, c->ebp, c->esp);
    if (t_current_thunk >= KTHUNK_BASE) {
        uint32_t idx = (t_current_thunk - KTHUNK_BASE) / 4;
        if (idx < g_thunks.size()) log("  last Windows function it called: %s", g_thunks[idx].name.c_str());
    }
    std::string rets;
    int n = 0;
    for (uint32_t a = c->esp; a < c->esp + 4096 && n < 16; a += 4) {
        uint32_t v = rd32(a);
        if (v > lo && v < hi + 0x10000) { char b[12]; snprintf(b, sizeof b, " %08X", v); rets += b; ++n; }
    }
    if (n) log("  game code addresses on its stack:%s", rets.c_str());
}

// A game's static TLS (__declspec(thread) data, the exe's TLS directory): every thread gets its own copy of the
// template in a TLS slot kept for it, whose number goes in the game's _tls_index
static uint32_t g_stls_start = 0, g_stls_len = 0, g_stls_zero = 0;
static int g_stls_slot = -1;
void static_tls_configure(uint32_t start, uint32_t end, uint32_t zero_fill, uint32_t index_va) {
    if (end < start) return;
    g_stls_start = start; g_stls_len = end - start; g_stls_zero = zero_fill;
    g_stls_slot = tls_reserve_slot();
    wr32(index_va, (uint32_t)g_stls_slot);
    log("static TLS: %u bytes (+%u zeroed) in slot %d", g_stls_len, g_stls_zero, g_stls_slot);
}
static void static_tls_attach(uint32_t teb) {
    if (g_stls_slot < 0) return;
    uint32_t b = galloc(g_stls_len + g_stls_zero + 16, true);
    if (g_stls_len) memcpy(KMEM + b, KMEM + g_stls_start, g_stls_len);
    wr32(rd32(teb + 0x2C) + 4 * (uint32_t)g_stls_slot, b);
}

KCpu* cpu_new(uint32_t stack_size) {
    KCpu* c = new KCpu();
    memset(c, 0, sizeof *c);
    c->fcw = 0x27F;
    c->mxcsr = 0x1F80;
    uint32_t stack = galloc(stack_size, true);
    c->esp = stack + stack_size - 64;
    // TEB
    uint32_t teb = galloc(0x1000, true);
    wr32(teb + 0x00, 0xFFFFFFFFu);          // SEH chain end
    wr32(teb + 0x04, stack + stack_size);   // stack base
    wr32(teb + 0x08, stack);                // stack limit
    wr32(teb + 0x18, teb);                  // self
    wr32(teb + 0x20, 1);                    // process id
    c->thread_id = g_next_tid.fetch_add(4);
    wr32(teb + 0x24, c->thread_id);
    wr32(teb + 0x2C, galloc(64 * 4, true)); // TLS pointer array
    wr32(teb + 0x30, g_proc.peb);
    static_tls_attach(teb);
    c->fs_base = teb;
    return c;
}

static void bind_thread(KCpu* c) { t_cpu = c; }
static KCpu* args_cpu() { return t_cpu; }

uint32_t call_guest(KCpu* c, uint32_t fn, std::initializer_list<uint32_t> args, bool cdecl_) {
    uint32_t saved_esp = c->esp;
    std::vector<uint32_t> v(args);
    for (auto it = v.rbegin(); it != v.rend(); ++it) kpush(c, *it);
    kpush(c, KRET_MAGIC);
    {   // the game's code, called from the runtime's (see Stop)
        Stop* s = t_stop.s;
        bool was = s ? s->in_guest.exchange(true) : true;
        if (s && !was) stop_point();
        kiln_call(c, fn);
        if (s && !was) s->in_guest.store(false);
    }
    if (cdecl_) c->esp += 4u * (uint32_t)v.size();
    if (c->esp != saved_esp) {
        // stdcall callee popped a different amount; restore to be safe
        c->esp = saved_esp;
    }
    return c->eax;
}

struct ThreadObj : KObject {
    pthread_t th{};
    KCpu* cpu = nullptr;
    uint32_t start = 0, param = 0;
    std::mutex mu;
    std::condition_variable cv;
    bool started = false, done = false;
    bool closed = false;         // the game closed the handle (often straight after CreateThread)
    uint32_t suspend_count = 0;  // the thread runs only while this is 0 (Windows SuspendThread/ResumeThread)
    uint32_t exit_code = 0;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        if (ms == 0xFFFFFFFFu) { cv.wait(lk, [&] { return done; }); return true; }
        return cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return done; });
    }
    // a thread keeps running after its handle is closed, so it frees itself when it ends
    void release() override {
        {
            std::lock_guard<std::mutex> lk(mu);
            closed = true;
            if (!done) return;
        }
        delete this;
    }
};

void game_modules_thread(KCpu* c, uint32_t reason);   // rt_start.cpp
static thread_local ThreadObj* t_self_thread = nullptr;

// The thread that runs this has ended (its function returned, or it called ExitThread): whoever waits for it goes on.
static void thread_ended(ThreadObj* t, uint32_t code) {
    game_modules_thread(t->cpu, 3);
    bool free_it;
    {
        std::lock_guard<std::mutex> lk(t->mu);
        t->exit_code = code;
        t->done = true;
        t->cv.notify_all();
        free_it = t->closed;
    }
    t_self_thread = nullptr;
    if (free_it) delete t;
}
// ExitThread: the C library ends every thread it started this way
void exit_thread(uint32_t code) {
    if (t_self_thread) thread_ended(t_self_thread, code);
    pthread_exit(nullptr);
}

static void* thread_main(void* p) {
    ThreadObj* t = (ThreadObj*)p;
    t_self_thread = t;
    {
        std::unique_lock<std::mutex> lk(t->mu);
        t->cv.wait(lk, [&] { return t->suspend_count == 0; });
    }
    bind_thread(t->cpu);
    stop_register(t->cpu, false);
    game_modules_thread(t->cpu, 2);
    thread_ended(t, call_guest(t->cpu, t->start, {t->param}));
    return nullptr;
}

uint32_t create_thread(uint32_t start, uint32_t param, bool suspended, uint32_t* tid) {
    ThreadObj* t = new ThreadObj();
    t->cpu = cpu_new(1u << 20);
    t->start = start;
    t->param = param;
    t->suspend_count = suspended ? 1 : 0;
    if (tid) *tid = t->cpu->thread_id;
    uint32_t h = handle_new(t);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);
    pthread_create(&t->th, &at, thread_main, t);
    {   // named after its start address, for the perf report's busy threads
        char nm[16];
        snprintf(nm, sizeof nm, "g%06X", start & 0xFFFFFFu);
        pthread_setname_np(t->th, nm);
    }
    pthread_detach(t->th);
    log("CreateThread start=%08X param=%08X handle=%X%s", start, param, h, suspended ? " (suspended)" : "");
    return h;
}

// a second handle to a thread (DuplicateHandle of the "current thread" pseudo-handle), by the thread's id
struct ThreadRef : KObject { uint32_t tid = 0; };
// the id of the thread a handle is of, when threads can be stopped (0: not one, or they can't)
static uint32_t stop_tid(uint32_t h) {
    if (!g_stop_threads) return 0;
    if (h == 0xFFFFFFFEu) return t_cpu ? t_cpu->thread_id : 0;
    KObject* o = handle_get(h);
    if (auto* r = dynamic_cast<ThreadRef*>(o)) return r->tid;
    if (auto* t = dynamic_cast<ThreadObj*>(o)) return t->started || t->suspend_count == 0 ? t->cpu->thread_id : 0;
    return 0;
}
bool stop_threads_on() { return g_stop_threads; }
uint32_t thread_dup_current() {
    ThreadRef* r = new ThreadRef();
    r->tid = t_cpu ? t_cpu->thread_id : 0;
    return handle_new(r);
}
// GetExitCodeThread: false if the handle isn't a thread's
bool thread_exit_code(uint32_t h, uint32_t* code) {
    KObject* o = h == 0xFFFFFFFEu ? nullptr : handle_get(h);
    if (auto* t = dynamic_cast<ThreadObj*>(o)) { std::lock_guard<std::mutex> lk(t->mu); *code = t->done ? t->exit_code : 259; return true; }
    uint32_t tid = stop_tid(h);
    Stop* s = tid ? stop_of(tid) : nullptr;
    if (!s) return false;
    *code = s->exited.load() ? 0 : 259;   // STILL_ACTIVE
    return true;
}
// GetThreadContext of a stopped thread: its registers as its KCpu has them (CONTEXT, x86)
bool thread_context(uint32_t h, uint32_t ctx) {
    uint32_t tid = stop_tid(h);
    Stop* s = tid ? stop_of(tid) : nullptr;
    if (!s || !ctx) return false;
    const KCpu* k = s->cpu;
    wr32(ctx + 0x8C, 0x2B); wr32(ctx + 0x90, 0x53); wr32(ctx + 0x94, 0x2B); wr32(ctx + 0x98, 0x2B);
    wr32(ctx + 0x9C, k->edi); wr32(ctx + 0xA0, k->esi); wr32(ctx + 0xA4, k->ebx); wr32(ctx + 0xA8, k->edx); wr32(ctx + 0xAC, k->ecx);
    wr32(ctx + 0xB0, k->eax); wr32(ctx + 0xB4, k->ebp); wr32(ctx + 0xB8, 0); wr32(ctx + 0xBC, 0x23); wr32(ctx + 0xC0, 0x202);
    wr32(ctx + 0xC4, k->esp); wr32(ctx + 0xC8, 0x2B);
    return true;
}

uint32_t resume_thread(uint32_t h) {
    if (uint32_t tid = stop_tid(h)) {
        ThreadObj* started = dynamic_cast<ThreadObj*>(h == 0xFFFFFFFEu ? nullptr : handle_get(h));
        if (!started || started->suspend_count == 0) return stop_resume(tid);   // (one made suspended is started below)
    }
    ThreadObj* t = h == 0xFFFFFFFEu ? t_self_thread : dynamic_cast<ThreadObj*>(handle_get(h));
    if (!t) return 0xFFFFFFFFu;
    uint32_t prev;
    {
        std::lock_guard<std::mutex> lk(t->mu);
        prev = t->suspend_count;
        if (t->suspend_count) --t->suspend_count;
    }
    t->cv.notify_all();
    return prev;
}

// A thread can only really be stopped when it suspends itself (games use this to park worker
// threads until there is work); suspending another thread just counts, as it would have to be
// interrupted at an arbitrary point.
uint32_t suspend_thread(uint32_t h) {
    if (uint32_t tid = stop_tid(h)) return stop_suspend(tid);
    ThreadObj* t = h == 0xFFFFFFFEu ? t_self_thread : dynamic_cast<ThreadObj*>(handle_get(h));
    if (!t) return 0xFFFFFFFFu;
    std::unique_lock<std::mutex> lk(t->mu);
    uint32_t prev = t->suspend_count++;
    if (t == t_self_thread) t->cv.wait(lk, [&] { return t->suspend_count == 0; });
    return prev;
}

void bind_main_thread(KCpu* c) { bind_thread(c); stop_register(c, true); }

} // namespace krt

namespace krt {
void com_addref_obj(uint32_t obj) {
    std::lock_guard<std::mutex> lk(g_com_mu);
    ++g_com_refs[obj];
}
} // namespace krt
