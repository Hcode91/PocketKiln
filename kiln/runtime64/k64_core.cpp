// PocketKiln 64-bit runtime - core: loading the game's image, the process and thread environment
// (PEB, TEB, TLS), host thunks and imports, and calls between game code and the host.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include "kiln/pe64.h"
#include "kiln/modules64.h"
#include "kiln/gm.h"
#include "platform.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <sys/stat.h>
#include <cstdlib>
#include <mutex>
#include <cerrno>
#include <csignal>
#include <setjmp.h>
#include <ctime>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <ucontext.h>
#include <unwind.h>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>
#include <unistd.h>
#include <unordered_map>

#ifdef __ANDROID__
#include <android/log.h>
#endif

// the recompiled game: address -> function, sorted (k64_funcs / k64_nfuncs in the game's library), and one table
// more for each of its DLLs (k64_modules.c)
struct K64FuncEntry { uint64_t va; K64Func fn; };
struct K64Table { const K64FuncEntry* f; uint64_t n; };
static K64Table g_tables[64];
static int g_ntables;
static uint64_t k64_nfuncs;
extern "C" void k64_set_function_table(const void* table, uint64_t count) {
    g_tables[0] = {(const K64FuncEntry*)table, count};
    if (!g_ntables) g_ntables = 1;
    k64_nfuncs = 0;
    for (int k = 0; k < g_ntables; ++k) k64_nfuncs += g_tables[k].n;
}
extern "C" void k64_add_function_table(const void* table, uint64_t count) {
    if (g_ntables == 0) g_ntables = 1;     // slot 0 is the exe's
    if (g_ntables < 64) g_tables[g_ntables++] = {(const K64FuncEntry*)table, count};
    k64_nfuncs += count;
}

namespace k64 {

Process g_proc;
int g_trace_imports = 0;

// ---------------------------------------------------------------- logging
static FILE* g_log_file;
static std::mutex g_log_mu;
void log_set_file(const char* path) { g_log_file = std::fopen(path, "w"); }
void log(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mu);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "%s", buf);
#else
    std::fprintf(stderr, "[kiln64] %s\n", buf);
#endif
    if (g_log_file) { std::fprintf(g_log_file, "%s\n", buf); std::fflush(g_log_file); }
}
void fatal(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    std::_Exit(3);
}

// ---------------------------------------------------------------- host thunks
// Addresses in a reserved, inaccessible region stand for host functions: game code can hold them in
// function pointers and the IAT, and k64_call recognises them.
static uint64_t g_thunk_base;
static constexpr uint64_t THUNK_MAX = 1 << 16;
static std::vector<HostFn> g_thunk_fn;
static std::vector<std::string> g_thunk_name;
static std::mutex g_thunk_mu;

static void thunks_init() {
    void* p = mmap(nullptr, THUNK_MAX * 16, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) fatal("can't reserve the thunk region");
    g_thunk_base = (uint64_t)p;
}
uint64_t make_thunk(const std::string& name, HostFn fn) {
    std::lock_guard<std::mutex> lk(g_thunk_mu);
    if (g_thunk_fn.size() >= THUNK_MAX) fatal("too many host thunks");
    g_thunk_fn.push_back(fn);
    g_thunk_name.push_back(name);
    return g_thunk_base + (g_thunk_fn.size() - 1) * 16;
}
bool g_ps5 = false;   // a PS5 game (eboot.bin): SysV calls, PS5 TLS, functions linked by NID
static int import_enter(int i);   // the thread's current host function, for the stall report
static void import_leave(int prev);
bool is_thunk(uint64_t a) { return a >= g_thunk_base && a < g_thunk_base + THUNK_MAX * 16; }
static inline void run_thunk(K64* c, uint64_t a) {
    size_t i = (a - g_thunk_base) / 16;
    if (i >= g_thunk_fn.size()) fatal("call to an unused thunk %#llx", (unsigned long long)a);
    if (g_thunk_name[i].size() > 10 && g_thunk_name[i].compare(g_thunk_name[i].size() - 9, 9, "(missing)") == 0) {
        static std::unordered_map<size_t, int> seen;
        static std::mutex mu;
        std::lock_guard<std::mutex> lk(mu);
        if (seen[i]++ < 3) log("called %s, which isn't implemented: returning 0", g_thunk_name[i].c_str());
    }
    if (g_trace_imports) {
        int a0 = g_ps5 ? 7 : 1, a1 = g_ps5 ? 6 : 2, a2 = g_ps5 ? 2 : 8, a3 = g_ps5 ? 1 : 9;   // SysV or Windows argument order
        log("-> %s(%#llx, %#llx, %#llx, %#llx)", g_thunk_name[i].c_str(), (unsigned long long)c->r[a0], (unsigned long long)c->r[a1],
            (unsigned long long)c->r[a2], (unsigned long long)c->r[a3]);
    }
    int prev = import_enter((int)i);
    g_thunk_fn[i](c);
    import_leave(prev);
    c->r[4] += 8;   // pop the return address the caller pushed
}

// ---------------------------------------------------------------- imports
static std::unordered_map<std::string, HostFn> g_imports;
static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
void reg_import(const char* dll, const char* name, HostFn fn) { g_imports[lower(dll) + "!" + name] = fn; }
HostFn find_import(const std::string& dll, const std::string& name) {
    std::string dl = lower(dll);
    auto it = g_imports.find(dl + "!" + name);
    if (it != g_imports.end()) return it->second;
    if (dl == "kernelbase.dll" || dl.rfind("api-ms-win-core-", 0) == 0) {
        it = g_imports.find("kernel32.dll!" + name);
        if (it != g_imports.end()) return it->second;
    } else if (dl.rfind("api-ms-win-security-", 0) == 0) {
        it = g_imports.find("advapi32.dll!" + name);
        if (it != g_imports.end()) return it->second;
    } else if (dl == "steam_api64.dll") {
        // imported directly (IL2CPP's Steamworks), the same as what GetProcAddress hands out for the name
        if (HostFn f = steam_api_function(name)) return f;
    }
    return nullptr;
}

static std::vector<uint64_t> g_import_thunks;   // per import of the game's modules, in order: a thunk or a function

static void dispatch(K64* c, uint64_t t, const char* how);
extern "C" void k64_import(K64* c, uint32_t index) {
    if (index >= g_import_thunks.size()) fatal("bad import index %u", index);
    uint64_t t = g_import_thunks[index];
    if (is_thunk(t)) run_thunk(c, t);
    else dispatch(c, t, "call to another module");
}

// ---------------------------------------------------------------- function lookup and dispatch
static K64Func find_func(uint64_t va) {
    for (int t = 0; t < g_ntables; ++t) {
        const K64FuncEntry* f = g_tables[t].f;
        size_t n = g_tables[t].n;
        if (!n || va < f[0].va || va > f[n - 1].va) continue;
        size_t lo = 0, hi = n;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (f[mid].va < va) lo = mid + 1;
            else hi = mid;
        }
        if (lo < n && f[lo].va == va) return f[lo].fn;
    }
    return nullptr;
}

static constexpr uint64_t RET_MAGIC = 0xFEEDFACEDEADBEEFull;   // return address of host -> guest calls

// k64_interp.cpp: code the game makes as it runs (Mono's JIT); off unless the game has Mono among its modules
void interp_enable();
void interp_run(K64* c, uint64_t rip);
K64Func find_function(uint64_t va) { return find_func(va); }

static void dispatch(K64* c, uint64_t t, const char* how) {
    if (is_thunk(t)) { run_thunk(c, t); return; }
    if (K64Func f = find_func(t)) { f(c); return; }
    if (dxvk_owns(t)) { dxvk_call(c, t); c->r[4] += 8; return; }   // a DXVK object's method: as a host function
    if (g_runtime_code && t >= 0x10000 && t != RET_MAGIC && !game_module_at(t)) { interp_run(c, t); return; }
    fatal("%s to %#llx, which isn't a known function (return address %#llx)", how, (unsigned long long)t,
          (unsigned long long)m64(c->r[4]));
}
extern "C" void k64_call(K64* c, uint64_t t) { dispatch(c, t, "call"); }
extern "C" void k64_jump(K64* c, uint64_t t) { dispatch(c, t, "jump"); }
// a function left out of a selective build (kiln-recomp64 --only): noted in KILN_NOT_BUILT's file, to be built next
extern "C" void k64_not_built(K64* c, uint64_t va) {
    if (const char* path = std::getenv("KILN_NOT_BUILT"))
        if (FILE* f = std::fopen(path, "a")) { std::fprintf(f, "%llx\n", (unsigned long long)va); std::fclose(f); }
    fatal("function %#llx isn't built yet (return address %#llx)", (unsigned long long)va, (unsigned long long)m64(c->r[4]));
}
extern "C" void k64_unimpl(K64* c, uint64_t va, const char* what) {
    (void)c;
    fatal("instruction %s at %#llx isn't supported", what, (unsigned long long)va);
}
extern "C" void k64_fault(K64* c, uint64_t va, const char* what) {
    fatal("%s at %#llx (rsp %#llx, return %#llx)", what, (unsigned long long)va, (unsigned long long)c->r[4],
          (unsigned long long)m64(c->r[4]));
}

// ---------------------------------------------------------------- threads, TEB, TLS
struct ThreadInfo {
    K64 cpu{};
    uint64_t teb = 0, stack = 0, stack_size = 0;
    uint32_t tid = 0;
    pthread_t pt{};
    std::atomic<int> suspends{0};    // SuspendThread count
    std::atomic<int> parked{0};      // 1 while the thread waits in the suspend signal handler
    std::atomic<int> in_import{-1};  // the host function (thunk index) it's in, for the stall report
    std::atomic<int64_t> import_since{0};   // when it went in (steady clock, ms), for how long it's been waiting
    char name[64] = {};              // its name (SetThreadDescription), such as Unity's "Loading.AsyncRead"
    std::atomic<int> os_tid{0};      // its Linux thread id, for its CPU time in thread reports
    uintptr_t bt[32] = {};           // its native call stack, taken for the stall report
    std::atomic<uintptr_t> nstack_lo{0}, nstack_hi{0};   // its native stack, so walking it never reads outside
    int bt_n = 0;
    std::atomic<int> bt_done{0};
};
static thread_local ThreadInfo* t_self;
static int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static int import_enter(int i) {
    if (!t_self) return -1;
    t_self->import_since.store(steady_ms(), std::memory_order_relaxed);
    return t_self->in_import.exchange(i, std::memory_order_relaxed);
}
static void import_leave(int prev) { if (t_self) t_self->in_import.store(prev, std::memory_order_relaxed); }
// RtlUnwindEx doesn't return: it jumps back into the game's code (a catch block's continuation), so the thread is no
// longer in it. Without this the thread report kept showing the main thread "in RtlUnwindEx" long after the last
// exception, hiding what it was really doing.
void k64_import_jumped_out() { if (t_self) t_self->in_import.store(-1, std::memory_order_relaxed); }

// ---------------------------------------------------------------- suspending threads (SuspendThread / GetThreadContext)
// A garbage collector (Unity's IL2CPP) stops the other threads to read their registers and stacks. A suspended thread
// waits in a signal handler; its guest registers are in its K64, which the recompiled code keeps up to date.
static std::mutex g_threads_mu;
static std::unordered_map<uint32_t, ThreadInfo*> g_threads;
static constexpr int SUSPEND_SIGNAL = SIGUSR2;
static void suspend_handler(int) {
    ThreadInfo* t = t_self;
    if (!t) return;
    int saved = errno;
    t->parked.store(1);
    timespec ts{0, 100000};
    while (t->suspends.load() > 0) nanosleep(&ts, nullptr);
    t->parked.store(0);
    errno = saved;
}
static void threads_add(ThreadInfo* t) {
    t->pt = pthread_self();
    std::lock_guard<std::mutex> lk(g_threads_mu);
    g_threads[t->tid] = t;
}
static void threads_remove(ThreadInfo* t) {
    std::lock_guard<std::mutex> lk(g_threads_mu);
    g_threads.erase(t->tid);
}
static ThreadInfo* thread_by_tid(uint32_t tid) {
    std::lock_guard<std::mutex> lk(g_threads_mu);
    auto it = g_threads.find(tid);
    return it == g_threads.end() ? nullptr : it->second;
}
// returns the previous suspend count, or -1 if there's no such thread
int thread_suspend(uint32_t tid) {
    ThreadInfo* t = thread_by_tid(tid);
    if (!t) return -1;
    if (t == t_self) { log("a thread tried to suspend itself"); return t->suspends.load(); }
    int prev = t->suspends.fetch_add(1);
    if (prev == 0) {
        pthread_kill(t->pt, SUSPEND_SIGNAL);
        // Windows suspends at once; wait until the thread is parked (its registers are then settled)
        for (int k = 0; k < 200000 && !t->parked.load(); ++k) sched_yield();
        if (!t->parked.load()) log("thread %u didn't stop when suspended", tid);
    }
    return prev;
}
int thread_resume(uint32_t tid) {
    ThreadInfo* t = thread_by_tid(tid);
    if (!t) return -1;
    int prev = t->suspends.load();
    if (prev > 0) t->suspends.fetch_sub(1);
    return prev;
}
K64* thread_cpu(uint32_t tid) {
    ThreadInfo* t = thread_by_tid(tid);
    return t ? &t->cpu : nullptr;
}
// ---------------------------------------------------------------- stall report
// When the game shows no new frame for 8 seconds (and the app isn't in the background), what each game thread is
// doing goes in the log once: the host function it's in, if any, and its native call stack with recompiled code
// named by the game function it's in. A frame count goes in the log every 30 seconds too.
static std::atomic<uint64_t> g_frames_shown{0};
static uint32_t g_main_tid = 0;
// For the crash report: what each game thread was doing when the app crashed (the host function it was in, such as a
// Direct3D call), even when the crash itself is on another thread (a graphics driver's own worker, say). Called from a
// signal handler, so it never waits for the lock.
extern "C" void k64_crash_threads(void (*line)(const char*)) {
    std::unique_lock<std::mutex> lk(g_threads_mu, std::try_to_lock);
    if (!lk.owns_lock()) { line("game threads: (busy, not listed)\n"); return; }
    if (g_threads.empty()) return;
    line("game threads (Windows thread id: what it was in):\n");
    char buf[200];
    for (auto& [tid, t] : g_threads) {
        int i = t->in_import.load(std::memory_order_relaxed);
        const char* what = i >= 0 && (size_t)i < g_thunk_name.size() ? g_thunk_name[i].c_str() : "game code";
        std::snprintf(buf, sizeof buf, "  %u%s: %s\n", tid, tid == g_main_tid ? " (main)" : "", what);
        line(buf);
    }
}
static std::string module_addr(uint64_t va);   // "UnityPlayer.dll+0x1234" for a game address, "" otherwise
void frame_shown() { g_frames_shown.fetch_add(1, std::memory_order_relaxed); }
static int stack_signal() { return SIGRTMIN + 7; }
// The thread's native call stack, from inside a signal on it: by following frame pointers from the interrupted
// registers, only within its own stack. (_Unwind_Backtrace here crashed the game when taken many times in a row: the
// unwinder isn't safe to run on a thread stopped anywhere, inside libc's pthread_mutex_unlock for one.)
static void note_native_stack() {
    if (!t_self) return;
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) != 0) return;
    void* lo = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&a, &lo, &size) == 0 && lo) {
        t_self->nstack_lo.store((uintptr_t)lo);
        t_self->nstack_hi.store((uintptr_t)lo + size);
    }
    pthread_attr_destroy(&a);
}
static void stack_handler(int, siginfo_t*, void* ucv) {
    ThreadInfo* t = t_self;
    if (!t) return;
    int saved = errno;
    auto* uc = (ucontext_t*)ucv;
    uintptr_t pc = 0, fp = 0, lr = 0;
#if defined(__aarch64__)
    pc = uc->uc_mcontext.pc;
    fp = uc->uc_mcontext.regs[29];
    lr = uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
    pc = uc->uc_mcontext.gregs[REG_RIP];
    fp = uc->uc_mcontext.gregs[REG_RBP];
#endif
    const int max = (int)(sizeof t->bt / sizeof t->bt[0]);
    int n = 0;
    if (pc) t->bt[n++] = pc;
    if (lr && n < max) t->bt[n++] = lr;   // a leaf function may not have saved it in a frame yet
    uintptr_t lo = t->nstack_lo.load(), hi = t->nstack_hi.load();
    while (lo && n < max && fp >= lo && fp + 16 <= hi && (fp & 7) == 0) {
        uintptr_t next = ((uintptr_t*)fp)[0], ret = ((uintptr_t*)fp)[1];
        if (ret && ret != t->bt[n - 1]) t->bt[n++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    t->bt_n = n;
    t->bt_done.store(1);
    errno = saved;
}
// a code address as "f_<game address>+offset" (recompiled code), "symbol" or "library+offset"
static std::string code_name(uintptr_t pc) {
    static std::vector<std::pair<uintptr_t, uint64_t>> by_host;   // host function -> game address, sorted
    static const void* game_lib = nullptr;
    if (by_host.empty()) {
        for (int t = 0; t < g_ntables; ++t)
            for (uint64_t k = 0; k < g_tables[t].n; ++k) by_host.push_back({(uintptr_t)g_tables[t].f[k].fn, g_tables[t].f[k].va});
        std::sort(by_host.begin(), by_host.end());
        Dl_info gi{};
        if (!by_host.empty() && dladdr((void*)by_host[0].first, &gi)) game_lib = gi.dli_fbase;
    }
    char buf[160];
    Dl_info di{};
    if (dladdr((void*)pc, &di) && di.dli_fbase) {
        if (di.dli_fbase == game_lib && !by_host.empty()) {
            auto it = std::upper_bound(by_host.begin(), by_host.end(), std::pair<uintptr_t, uint64_t>(pc, ~(uint64_t)0));
            if (it != by_host.begin()) {
                --it;
                std::snprintf(buf, sizeof buf, "f_%llX+%#llx", (unsigned long long)it->second, (unsigned long long)(pc - it->first));
                return buf;
            }
        }
        if (di.dli_sname) {
            std::snprintf(buf, sizeof buf, "%s+%#llx", di.dli_sname, (unsigned long long)(pc - (uintptr_t)di.dli_saddr));
            return buf;
        }
        const char* f = di.dli_fname ? std::strrchr(di.dli_fname, '/') : nullptr;
        std::snprintf(buf, sizeof buf, "%s+%#llx", f ? f + 1 : (di.dli_fname ? di.dli_fname : "?"), (unsigned long long)(pc - (uintptr_t)di.dli_fbase));
        return buf;
    }
    std::snprintf(buf, sizeof buf, "%#llx", (unsigned long long)pc);
    return buf;
}
static void report_threads() {
    std::vector<ThreadInfo*> ts;
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        for (auto& [tid, t] : g_threads) ts.push_back(t);
    }
    for (ThreadInfo* t : ts) {
        t->bt_done.store(0);
        t->bt_n = 0;
        pthread_kill(t->pt, stack_signal());
    }
    timespec ts10{0, 10000000};
    for (int k = 0; k < 50; ++k) {
        bool all = true;
        for (ThreadInfo* t : ts) if (!t->bt_done.load()) all = false;
        if (all) break;
        nanosleep(&ts10, nullptr);
    }
    // per thread: the host function it's in (with what it waits for), where in the game it was called from, and the
    // game addresses further up its stack (return addresses, found by looking for code addresses on the game's stack)
    for (ThreadInfo* t : ts) {
        int imp = t->in_import.load();
        std::string name;
        {
            std::lock_guard<std::mutex> lk(g_thunk_mu);
            if (imp >= 0 && (size_t)imp < g_thunk_name.size()) name = g_thunk_name[imp];
        }
        const K64& cpu = t->cpu;
        std::string line = name.empty() ? "in game code" : "in " + name;
        if (name.find("WaitForSingleObject") != std::string::npos) line += " on " + describe_handle(cpu.r[1]);
        else if (name.find("WaitForMultipleObjects") != std::string::npos) {
            uint32_t n = (uint32_t)cpu.r[1];
            line += " on " + std::to_string(n) + " (" + (cpu.r[8] & 0xffffffff ? "all" : "any") + "):";
            for (uint32_t k = 0; k < n && k < 4; ++k) line += " " + describe_handle(m64(cpu.r[2] + 8 * k)) + (k + 1 < n ? "," : "");
        }
        if (t->suspends.load() > 0) line += " (suspended)";
        uint64_t sp = cpu.r[4], top = t->stack + t->stack_size;
        std::string up;
        int found = 0;
        if (sp >= t->stack && sp < top) {
            if (!name.empty()) {
                std::string m = module_addr(m64(sp));
                if (!m.empty()) { up = m; found = 1; sp += 8; }
            }
            for (uint64_t a = sp; a + 8 <= top && a < sp + 0x4000 && found < 8; a += 8) {
                std::string m = module_addr(m64(a));
                if (!m.empty()) { up += (found++ ? " <- " : "") + m; }
            }
        }
        line += up.empty() ? ", no game addresses on its stack" : (name.empty() ? ", on its stack: " : ", called from ") + up;
        if (name.empty() && t->bt_done.load()) {
            std::string game;
            int shown = 0;
            for (int k = 0; k < t->bt_n && shown < 12; ++k) {
                std::string n = code_name(t->bt[k] - (k ? 1 : 0));
                if (n.rfind("f_", 0) == 0) game += (shown++ ? " <- " : "") + n;
            }
            if (!game.empty()) line += "; recompiled code: " + game;
        }
        // how much CPU it has used in all (a thread busy in game code the whole time shows here)
        if (int ot = t->os_tid.load()) {
            char path[64], buf[512];
            std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", ot);
            if (FILE* f = std::fopen(path, "r")) {
                size_t n = std::fread(buf, 1, sizeof buf - 1, f);
                std::fclose(f);
                buf[n] = 0;
                if (const char* p = std::strrchr(buf, ')')) {
                    unsigned long long ut = 0, st = 0;
                    // after the name: state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
                    if (std::sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2)
                        line += ", " + std::to_string((ut + st) / (unsigned long long)sysconf(_SC_CLK_TCK)) + " s of CPU so far";
                }
            }
        }
        if (!name.empty()) {
            int64_t secs = (steady_ms() - t->import_since.load()) / 1000;
            if (secs >= 1) line += " (" + std::to_string(secs) + " s in this call)";
        }
        log("  thread %#x%s%s%s %s", t->tid, t->tid == g_main_tid ? " (main)" : "", t->name[0] ? " " : "", t->name, line.c_str());
    }
}
// A snapshot of a busy thread is one moment of a frame. For the main thread, take its stack 150 times over about three
// seconds and count, for each game function, how many samples it was on the stack for (and how many it was the
// innermost game function in): a loading screen that waits for something shows what it checks every frame.
static void sample_main_thread() {
    ThreadInfo* m = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        auto it = g_threads.find(g_main_tid);
        if (it != g_threads.end()) m = it->second;
    }
    if (!m) return;
    std::unordered_map<uint64_t, int> on_stack, innermost;
    int samples = 0, in_host = 0;
    timespec ts1{0, 1000000}, ts20{0, 20000000};
    for (int s = 0; s < 150; ++s) {
        m->bt_done.store(0);
        m->bt_n = 0;
        pthread_kill(m->pt, stack_signal());
        for (int k = 0; k < 100 && !m->bt_done.load(); ++k) nanosleep(&ts1, nullptr);
        if (m->bt_done.load()) {
            ++samples;
            if (m->in_import.load() >= 0) ++in_host;
            std::vector<uint64_t> seen;
            for (int k = 0; k < m->bt_n; ++k) {
                std::string n = code_name(m->bt[k] - (k ? 1 : 0));
                if (n.rfind("f_", 0) != 0) continue;
                uint64_t va = std::strtoull(n.c_str() + 2, nullptr, 16);
                if (seen.empty()) ++innermost[va];
                if (std::find(seen.begin(), seen.end(), va) == seen.end()) { seen.push_back(va); ++on_stack[va]; }
            }
        }
        nanosleep(&ts20, nullptr);
    }
    if (!samples) return;
    log("main thread, %d samples (%d of them inside a host function such as a Direct3D call):", samples, in_host);
    auto top = [&](std::unordered_map<uint64_t, int>& h, const char* what, size_t n) {
        std::vector<std::pair<int, uint64_t>> v;
        for (auto& [va, k] : h) v.push_back({k, va});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string line;
        for (size_t k = 0; k < v.size() && k < n; ++k) {
            std::string ma = module_addr(v[k].second);
            char b[96];
            std::snprintf(b, sizeof b, "%s%s %d", k ? ", " : "", ma.empty() ? "?" : ma.c_str(), v[k].first);
            line += b;
            if (k % 6 == 5) { log("  %s %s", what, line.c_str()); line.clear(); }
        }
        if (!line.empty()) log("  %s %s", what, line.c_str());
    };
    top(innermost, "innermost:", 18);
    top(on_stack, "on stack:", 60);
}
// Names a game thread (SetThreadDescription), for the thread reports
void set_thread_name(uint32_t tid, const std::string& name) {
    std::lock_guard<std::mutex> lk(g_threads_mu);
    auto it = g_threads.find(tid);
    if (it == g_threads.end()) return;
    std::snprintf(it->second->name, sizeof it->second->name, "\"%s\"", name.c_str());
}
// On request (the Paused menu): every game thread, its name, what it's in and for how long, into the log
static std::string unity_splash_describe();   // Unity's splash screen state, for the thread report
extern "C" void k64_report_threads() {
    {
        std::lock_guard<std::mutex> lk(g_threads_mu);
        if (g_threads.empty()) return;
    }
    log("what the game's threads are doing (asked for from the Paused menu):");
    std::string splash = unity_splash_describe();
    if (!splash.empty()) log("%s", splash.c_str());
    report_threads();
    sample_main_thread();
}
static void watchdog() {
    uint64_t last = g_frames_shown.load(), at30 = last;
    int still = 0, tick = 0;
    bool told = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        uint64_t now = g_frames_shown.load();
        if (++tick % 30 == 0) {
            std::string where = d3d_perf_take();
            uint64_t ex = g_exceptions_raised.exchange(0);
            std::string thrown = ex ? "; " + std::to_string(ex) + " exceptions raised" : "";
            log("running: %llu frames shown, %llu in the last 30 s%s%s%s", (unsigned long long)now, (unsigned long long)(now - at30),
                where.empty() ? "" : "; time in ", where.c_str(), thrown.c_str());
            at30 = now;
        }
        if (tick == 15 && now == 0) { log("still starting after 15 s (0 frames); the game's threads:"); report_threads(); }
        if (now != last || kplat::paused() || now == 0) {
            if (told && now != last) log("frames are being shown again (%llu)", (unsigned long long)now);
            told = false;
            still = 0;
        } else if (++still == 8 && !told) {
            told = true;
            log("no new frame for 8 seconds (%llu shown so far); the game's threads:", (unsigned long long)now);
            report_threads();
        }
        last = now;
    }
}

static std::atomic<uint32_t> g_next_tid{0x1000};
K64* cur() { return t_self ? &t_self->cpu : nullptr; }
uint64_t teb_of_current() { return t_self ? t_self->teb : 0; }
uint32_t current_tid() { return t_self ? t_self->tid : 0; }
void set_last_error(uint32_t e) { if (t_self) w32(t_self->teb + 0x68, e); }
uint32_t last_error() { return t_self ? m32(t_self->teb + 0x68) : 0; }

uint64_t vmalloc(uint64_t size) {
    void* p = mmap(nullptr, (size + 4095) & ~4095ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? 0 : (uint64_t)p;
}
void vmfree(uint64_t p) { (void)p; /* sizes aren't tracked here; VirtualFree in kernel32 tracks them */ }

// the game's modules: the exe first, then its DLLs in the order the game's config lists them
struct GuestModule {
    std::string file, name;          // file as in the game folder; name lowercase, as LoadLibrary asks for it
    uint64_t base = 0, size = 0, entry = 0;
    bool dll = false;
    std::vector<std::string> deps;   // the other modules it imports from
    std::unordered_map<std::string, uint64_t> exports;   // name or "#ordinal" -> address
    // implicit TLS from its TLS directory: its slot in ThreadLocalStoragePointer
    uint64_t tls_start = 0, tls_end = 0, tls_zero = 0, tls_callbacks = 0;
    uint64_t pdata = 0;              // its RUNTIME_FUNCTION table, and how many
    uint32_t npdata = 0;
    int tls_slot = -1;
    std::atomic<int> state{0};       // 0 not loaded, 1 loading, 2 loaded
};
static std::vector<GuestModule*> g_mods;
// Unity's splash screen state (Unity games only). SplashScreen.isFinished is true once Unity's splash state reaches 3
// (finished); some games wait for it before anything else counts (PvZ Replanted's loading screen only starts its
// minimum-time timer then). Found from the engine's own table of script calls: the name
// "UnityEngine.Rendering.SplashScreen::get_isFinished" in UnityPlayer.dll, the code pointer at the same index in the
// table that follows the names, and in that code the global the state hangs off. 0 if this Unity build doesn't match.
static uint64_t unity_splash_global() {
    static uint64_t cached = ~0ull;
    if (cached != ~0ull) return cached;
    cached = 0;
    GuestModule* up = nullptr;
    for (GuestModule* m : g_mods)
        if (m->name == "unityplayer.dll") up = m;
    if (!up) return 0;
    const char want[] = "UnityEngine.Rendering.SplashScreen::get_isFinished";
    const uint8_t* img = (const uint8_t*)(uintptr_t)up->base;
    const uint8_t* s = (const uint8_t*)memmem(img, up->size, want, sizeof want);   // with its terminating 0
    if (!s) return 0;
    uint64_t sva = (uint64_t)(uintptr_t)s;
    const uint8_t* p = (const uint8_t*)memmem(img, up->size, &sva, 8);
    if (!p || ((uintptr_t)p & 7)) return 0;
    auto is_name = [&](uint64_t v) {
        if (v < up->base || v >= up->base + up->size - 4) return false;
        const char* t = (const char*)(uintptr_t)v;
        return memmem(t, strnlen(t, 256), "::", 2) != nullptr;
    };
    uint64_t at = (uint64_t)(uintptr_t)p, end = at;
    while (end + 8 <= up->base + up->size && is_name(m64(end))) end += 8;
    uint64_t fn = m64(end + (at - [&] { uint64_t a = at; while (a - 8 >= up->base && is_name(m64(a - 8))) a -= 8; return a; }()));
    if (fn < up->base || fn >= up->base + up->size) return 0;
    if (m8(fn) == 0xE9) fn = fn + 5 + (int32_t)m32(fn + 1);   // a jump to the real function
    // sub rsp, imm8; mov rax, [rip + disp32]
    if (!(m8(fn) == 0x48 && m8(fn + 1) == 0x83 && m8(fn + 2) == 0xEC && m8(fn + 4) == 0x48 && m8(fn + 5) == 0x8B && m8(fn + 6) == 0x05))
        return 0;
    cached = fn + 11 + (int32_t)m32(fn + 7);
    log("Unity splash screen state found at UnityPlayer.dll+%#llx", (unsigned long long)(cached - up->base));
    return cached;
}
static std::string unity_splash_describe() {
    uint64_t g = unity_splash_global();
    if (!g || !m64(g)) return "";
    uint64_t o = m64(g);
    char b[160];
    std::snprintf(b, sizeof b, "Unity splash screen: state %u (3 = finished), flags %u %u, stage length %.2f s", m32(o + 8), m8(o + 0x60),
                  m8(o + 0x61), *(double*)(uintptr_t)(o + 0x20));
    return b;
}
static std::string module_addr(uint64_t va) {
    for (GuestModule* m : g_mods)
        if (va >= m->base && va < m->base + m->size) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "%s+%#llx", m->file.c_str(), (unsigned long long)(va - m->base));
            return buf;
        }
    return "";
}
static std::recursive_mutex g_load_mu;

static void setup_tls(ThreadInfo* t) {
    uint64_t array = 0;
    for (GuestModule* m : g_mods) {
        if (m->tls_slot < 0) continue;
        if (!array) array = vmalloc(4096);
        uint64_t data = m->tls_end - m->tls_start, total = data + m->tls_zero;
        uint64_t block = vmalloc(total + 16);
        if (data) std::memcpy((void*)(uintptr_t)block, (const void*)(uintptr_t)m->tls_start, data);
        w64(array + 8 * m->tls_slot, block);
    }
    if (array) w64(t->teb + 0x58, array);     // ThreadLocalStoragePointer
}

// threads' guest stacks, for VirtualQuery: a guard page, then the stack (a garbage collector finds a stack's end by
// walking down until it meets the guard page, as on Windows)
struct StackRegion { uint64_t guard, lo, hi; };
static std::mutex g_stacks_mu;
static std::vector<StackRegion> g_stacks;
bool stack_region_at(uint64_t a, uint64_t* guard, uint64_t* lo, uint64_t* hi) {
    std::lock_guard<std::mutex> lk(g_stacks_mu);
    for (auto& r : g_stacks)
        if (a >= r.guard && a < r.hi) { *guard = r.guard; *lo = r.lo; *hi = r.hi; return true; }
    return false;
}

uint64_t ps5_tls_new();   // below
static ThreadInfo* new_thread_info(uint64_t stack_size) {
    auto* t = new ThreadInfo;
    t->tid = g_next_tid.fetch_add(4);
    t->stack_size = stack_size;
    uint64_t guard = vmalloc(stack_size + 4096);
    t->stack = guard + 4096;
    { std::lock_guard<std::mutex> lk(g_stacks_mu); g_stacks.push_back({guard, t->stack, t->stack + stack_size}); }
    t->teb = vmalloc(0x2000);
    uint64_t teb = t->teb;
    w64(teb + 0x08, t->stack + stack_size);    // StackBase
    w64(teb + 0x10, t->stack);                 // StackLimit
    w64(teb + 0x30, teb);                      // Self
    w64(teb + 0x40, (uint64_t)getpid());       // ClientId.UniqueProcess
    w64(teb + 0x48, t->tid);                   // ClientId.UniqueThread
    w64(teb + 0x60, g_proc.peb);               // ProcessEnvironmentBlock
    t->cpu.gs_base = teb;
    t->cpu.mxcsr = 0x1F80;
    t->cpu.fcw = 0x27F;
    t->cpu.thread_id = t->tid;
    t->cpu.r[4] = t->stack + stack_size - 0x100;
    t->cpu.host = t;
    if (g_ps5) t->cpu.fs_base = ps5_tls_new();
    else setup_tls(t);
    return t;
}

uint64_t call_guest(uint64_t fn, std::initializer_list<uint64_t> args) {
    K64* c = cur();
    if (!c) fatal("game code called from a thread that isn't a game thread");
    static const int regs[4] = {1, 2, 8, 9};
    uint64_t saved_rsp = c->r[4];
    size_t n = args.size();
    uint64_t sp = (c->r[4] - 0x80 - 8 * (n > 4 ? n : 4)) & ~15ull;
    size_t k = 0;
    for (uint64_t a : args) {
        if (k < 4) c->r[regs[k]] = a;
        w64(sp + 8 * k, a);             // home slots / stack arguments
        ++k;
    }
    c->r[4] = sp - 8;
    w64(c->r[4], RET_MAGIC);
    dispatch(c, fn, "callback");
    uint64_t r = c->r[0];
    c->r[4] = saved_rsp;
    return r;
}

// the same in the SysV order (PS5): rdi, rsi, rdx, rcx, r8, r9, then the stack; no home slots
uint64_t call_guest_sysv(uint64_t fn, std::initializer_list<uint64_t> args) {
    K64* c = cur();
    if (!c) fatal("game code called from a thread that isn't a game thread");
    static const int regs[6] = {7, 6, 2, 1, 8, 9};
    uint64_t saved_rsp = c->r[4];
    size_t n = args.size(), extra = n > 6 ? n - 6 : 0;
    uint64_t sp = (c->r[4] - 0x80 - 8 * extra) & ~15ull;
    size_t k = 0;
    for (uint64_t a : args) {
        if (k < 6) c->r[regs[k]] = a;
        else w64(sp + 8 * (k - 6), a);
        ++k;
    }
    c->r[4] = sp - 8;
    w64(c->r[4], RET_MAGIC);
    dispatch(c, fn, "callback");
    uint64_t r = c->r[0];
    c->r[4] = saved_rsp;
    return r;
}

static void run_tls_callbacks(GuestModule* m, uint64_t reason) {
    if (!m->tls_callbacks) return;
    for (uint64_t p = m->tls_callbacks; m64(p); p += 8) call_guest(m64(p), {m->base, reason, 0});
}
// a new thread: what Windows does for each loaded module (TLS callbacks, then a DLL's DllMain)
static void thread_attach() {
    for (GuestModule* m : g_mods) {
        if (m->state != 2) continue;
        run_tls_callbacks(m, 2);   // DLL_THREAD_ATTACH
        if (m->dll && m->entry) call_guest(m->entry, {m->base, 2, 0});
    }
}

struct ThreadStart { ThreadInfo* t; uint64_t fn, param; ThreadObj* obj; };
extern void thread_finished(ThreadObj* obj, uint32_t code);     // kernel32
extern void thread_wait_resume(ThreadObj* obj);                  // kernel32: blocks while created suspended

static thread_local bool t_can_exit = false;
static thread_local sigjmp_buf t_exit_jmp;
static thread_local uint64_t t_exit_code = 0;

[[noreturn]] void exit_current_thread(uint32_t code) { exit_current_thread64(code); }
[[noreturn]] void exit_current_thread64(uint64_t code) {
    if (t_can_exit) {
        t_exit_code = code;
        siglongjmp(t_exit_jmp, 1);
    }
    log("ExitThread(%u) on main thread", code);
    std::_Exit((int)code);
}

static void* thread_main(void* p) {
    auto* s = (ThreadStart*)p;
    t_self = s->t;
    t_self->os_tid.store((int)gettid());
    note_native_stack();
    threads_add(s->t);
    thread_wait_resume(s->obj);
    thread_attach();
    uint64_t code = 0;
    t_can_exit = true;
    if (sigsetjmp(t_exit_jmp, 1) == 0) code = call_guest(s->fn, {s->param});
    else code = t_exit_code;
    t_can_exit = false;
    threads_remove(s->t);
    thread_finished(s->obj, (uint32_t)code);
    delete s;
    return nullptr;
}

uint32_t start_thread(uint64_t fn, uint64_t param, bool suspended, ThreadObj* obj) {
    (void)suspended;
    ThreadInfo* t = new_thread_info(4 << 20);
    auto* s = new ThreadStart{t, fn, param, obj};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);    // host stack: recompiled code nests C calls as deep as the game does
    pthread_t th;
    if (pthread_create(&th, &at, thread_main, s) != 0) fatal("can't create a thread");
    pthread_detach(th);
    return t->tid;
}

// A PS5 game's thread: entry(arg) called the SysV way, on a guest stack of the given size; done(return value) when
// it returns or exits (pthread_exit), started() first thing on the new thread
struct SysvStart { ThreadInfo* t; uint64_t fn, arg; std::function<void()> started; std::function<void(uint64_t)> done; };
static void* sysv_thread_main(void* p) {
    auto* s = (SysvStart*)p;
    t_self = s->t;
    t_self->os_tid.store((int)gettid());
    note_native_stack();
    threads_add(s->t);
    if (s->started) s->started();
    uint64_t code = 0;
    t_can_exit = true;
    if (sigsetjmp(t_exit_jmp, 1) == 0) code = call_guest_sysv(s->fn, {s->arg});
    else code = t_exit_code;
    t_can_exit = false;
    threads_remove(s->t);
    if (s->done) s->done(code);
    delete s;
    return nullptr;
}
uint32_t start_thread_sysv(uint64_t fn, uint64_t arg, uint64_t stack_size, std::function<void()> started,
                           std::function<void(uint64_t)> done) {
    ThreadInfo* t = new_thread_info(std::max<uint64_t>(stack_size, 256 << 10));
    auto* s = new SysvStart{t, fn, arg, std::move(started), std::move(done)};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_t th;
    if (pthread_create(&th, &at, sysv_thread_main, s) != 0) fatal("can't create a thread");
    pthread_detach(th);
    return t->tid;
}

struct HostStart { ThreadInfo* t; std::function<void()> body; };
static void* host_thread_main(void* p) {
    auto* s = (HostStart*)p;
    t_self = s->t;
    t_self->os_tid.store((int)gettid());
    note_native_stack();
    threads_add(s->t);
    s->body();
    threads_remove(s->t);
    delete s;
    return nullptr;
}
void start_host_thread(std::function<void()> body) {
    ThreadInfo* t = new_thread_info(1 << 20);
    auto* s = new HostStart{t, std::move(body)};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_t th;
    if (pthread_create(&th, &at, host_thread_main, s) != 0) fatal("can't create a thread");
    pthread_detach(th);
}

// ---------------------------------------------------------------- strings
std::string gstr(uint64_t a, size_t max) {
    if (!a) return {};
    const char* p = (const char*)(uintptr_t)a;
    return std::string(p, strnlen(p, max));
}
std::u16string gwstr(uint64_t a, size_t max) {
    std::u16string s;
    if (!a) return s;
    for (size_t i = 0; i < max; ++i) {
        uint16_t ch = m16(a + 2 * i);
        if (!ch) break;
        s.push_back((char16_t)ch);
    }
    return s;
}
std::string utf16_to_utf8(const std::u16string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[++i] - 0xDC00);
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
        else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 63)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
    }
    return o;
}
std::u16string utf8_to_utf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = (uint8_t)s[i];
        int n = cp < 0x80 ? 1 : cp < 0xE0 ? 2 : cp < 0xF0 ? 3 : 4;
        if (n == 2) cp &= 0x1F; else if (n == 3) cp &= 0x0F; else if (n == 4) cp &= 0x07;
        for (int k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | ((uint8_t)s[i + k] & 63);
        i += n;
        if (cp >= 0x10000) { cp -= 0x10000; o += (char16_t)(0xD800 + (cp >> 10)); o += (char16_t)(0xDC00 + (cp & 0x3FF)); }
        else o += (char16_t)cp;
    }
    return o;
}
uint64_t put_str(uint64_t buf, uint64_t cap, const std::string& s) {
    if (!buf || cap <= s.size()) return s.size() + 1;
    std::memcpy((void*)(uintptr_t)buf, s.c_str(), s.size() + 1);
    return s.size();
}
uint64_t put_wstr(uint64_t buf, uint64_t cap, const std::u16string& s) {
    if (!buf || cap <= s.size()) return s.size() + 1;
    std::memcpy((void*)(uintptr_t)buf, s.c_str(), (s.size() + 1) * 2);
    return s.size();
}

// ---------------------------------------------------------------- handles
static std::mutex g_handle_mu;
static std::unordered_map<uint64_t, KObject*> g_handles;
static uint64_t g_next_handle = 0x1000;
uint64_t handle_new(KObject* o) {
    std::lock_guard<std::mutex> lk(g_handle_mu);
    uint64_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = o;
    return h;
}
KObject* handle_get(uint64_t h) {
    std::lock_guard<std::mutex> lk(g_handle_mu);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}
void handle_close(uint64_t h) {
    KObject* o = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_handle_mu);
        auto it = g_handles.find(h);
        if (it == g_handles.end()) return;
        o = it->second;
        g_handles.erase(it);
    }
    if (--o->refs == 0) delete o;
}

// ---------------------------------------------------------------- COM
static std::mutex g_com_mu;
uint64_t com_vtable(const std::string& iface, std::initializer_list<std::pair<const char*, HostFn>> methods) {
    uint64_t vt = vmalloc(8 * methods.size() + 8);
    size_t k = 0;
    for (auto& [name, fn] : methods)
        w64(vt + 8 * k++, fn ? make_thunk(iface + "::" + name, fn)
                             : make_thunk(iface + "::" + name + " (missing)", [](K64* c) { ret(c, 0x80004001u); }));   // E_NOTIMPL
    return vt;
}
uint64_t com_new(uint64_t vtbl, void* host) {
    auto* o = new ComObj;
    o->vtbl = vtbl;
    o->host = host;
    o->refs = 1;
    return (uint64_t)o;
}
void com_addref(K64* c) { auto* o = (ComObj*)(uintptr_t)arg(c, 0); ret(c, ++o->refs); }
void com_release_noop(K64* c) { auto* o = (ComObj*)(uintptr_t)arg(c, 0); ret(c, o->refs > 1 ? --o->refs : 1u); }
uint32_t com_release(uint64_t obj) { auto* o = (ComObj*)(uintptr_t)obj; return o->refs > 1 ? --o->refs : 0; }

// ---------------------------------------------------------------- the game's modules
static std::vector<std::string> g_dlls;
void set_game_dlls(const std::vector<std::string>& dlls) { g_dlls = dlls; }

static std::string lower_name(std::string n) {
    for (auto& ch : n) ch = (char)tolower((unsigned char)ch);
    size_t slash = n.find_last_of("\\/");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (n.find('.') == std::string::npos) n += ".dll";
    return n;
}
static GuestModule* mod_by_name(const std::string& name) {
    std::string n = lower_name(name);
    if (n.rfind("api-ms-win-crt-", 0) == 0) n = "ucrtbase.dll";
    for (GuestModule* m : g_mods) if (m->name == n) return m;
    return nullptr;
}
static GuestModule* mod_by_base(uint64_t base) {
    for (GuestModule* m : g_mods) if (m->base == base) return m;
    return nullptr;
}
uint64_t game_module(const std::string& name) {
    GuestModule* m = mod_by_name(name);
    return m && m->state == 2 ? m->base : 0;
}
uint64_t game_module_at(uint64_t a) {
    for (GuestModule* m : g_mods) if (a >= m->base && a < m->base + m->size) return m->base;
    return 0;
}
std::string game_module_file(uint64_t base) {
    GuestModule* m = mod_by_base(base);
    return m ? m->file : std::string();
}
uint64_t game_module_size(uint64_t base) {
    GuestModule* m = mod_by_base(base);
    return m ? m->size : 0;
}
// RtlLookupFunctionEntry: the RUNTIME_FUNCTION covering [pc] (0 if none: a leaf function, or not the game's code)
uint64_t lookup_function_entry(uint64_t pc, uint64_t* image_base) {
    for (GuestModule* m : g_mods) {
        if (pc < m->base || pc >= m->base + m->size) continue;
        if (image_base) *image_base = m->base;
        uint32_t rva = (uint32_t)(pc - m->base);
        size_t lo = 0, hi = m->npdata;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            uint64_t rf = m->pdata + 12 * mid;
            if (rva < m32(rf)) hi = mid;
            else if (rva >= m32(rf + 4)) lo = mid + 1;
            else return rf;
        }
        return 0;
    }
    if (image_base) *image_base = 0;
    return 0;
}
uint64_t game_module_export(uint64_t base, const std::string& name) {
    GuestModule* m = mod_by_base(base);
    if (!m) return 0;
    auto it = m->exports.find(name);
    return it == m->exports.end() ? 0 : it->second;
}
// Runs a module's initialisation (its imports' first, as Windows does): TLS callbacks and DllMain(PROCESS_ATTACH).
static bool init_module(GuestModule* m) {
    std::lock_guard<std::recursive_mutex> lk(g_load_mu);
    if (m->state != 0) return true;     // loaded, or being loaded further up this chain
    m->state = 1;
    for (auto& d : m->deps)
        if (GuestModule* dm = mod_by_name(d)) init_module(dm);
    log("loading %s at %#llx", m->file.c_str(), (unsigned long long)m->base);
    run_tls_callbacks(m, 1);     // DLL_PROCESS_ATTACH
    if (m->dll && m->entry) {
        uint64_t ok = call_guest(m->entry, {m->base, 1, 0});
        if (!(uint32_t)ok) { log("%s: DllMain failed", m->file.c_str()); m->state = 0; return false; }
    }
    m->state = 2;
    return true;
}
uint64_t game_module_load(const std::string& name) {
    GuestModule* m = mod_by_name(name);
    if (!m) return 0;
    return init_module(m) ? m->base : 0;
}

// ---------------------------------------------------------------- loading and running the game
static int run_ps5(const std::string& game_dir, const std::string& save_dir);
int run_game(const std::string& exe, const std::string& game_dir, const std::string& save_dir) {
    g_trace_imports = std::getenv("KILN_TRACE") ? 1 : 0;
    {
        std::string low = exe;
        for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
        if (low.size() >= 9 && low.compare(low.size() - 9, 9, "eboot.bin") == 0) return run_ps5(game_dir, save_dir);
    }
    g_proc.exe_path = exe;
    g_proc.game_dir = game_dir;
    g_proc.save_dir = save_dir;
    // the save folder (everything the game writes, under its Windows paths) may not exist yet: without it nothing
    // could be written (King of Retail's settings and saves all failed)
    for (size_t k = 1; k <= save_dir.size(); ++k)
        if (k == save_dir.size() || save_dir[k] == '/') ::mkdir(save_dir.substr(0, k).c_str(), 0755);
    g_proc.exe_name = exe.substr(exe.find_last_of('/') + 1);
    std::string gd = game_dir;
    while (!gd.empty() && gd.back() == '/') gd.pop_back();
    if (!gd.empty() && exe.size() > gd.size() + 1 && exe.compare(0, gd.size(), gd) == 0 && exe[gd.size()] == '/') {
        g_proc.exe_rel = exe.substr(gd.size() + 1);
        for (auto& ch : g_proc.exe_rel) if (ch == '/') ch = '\\';
    } else {
        g_proc.exe_rel = g_proc.exe_name;
    }
    std::vector<kiln::GameModule64> loaded;
    std::string err;
    if (!kiln::load_game_modules64(exe, g_dlls, loaded, err)) fatal("can't load the game: %s", err.c_str());
    const kiln::Pe64Image& pe = *loaded[0].pe;
    g_proc.image_base = pe.image_base();
    g_proc.image_size = pe.size_of_image();
    g_proc.entry = pe.entry_va();

    // each image at its own address (code is never run from it, so it only needs to be readable and writable)
    for (auto& lm : loaded) {
        void* want = (void*)(uintptr_t)lm.pe->image_base();
        size_t size = ((uint64_t)lm.pe->size_of_image() + 0xFFFF) & ~0xFFFFull;
        void* got = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (got != want) fatal("can't map %s at %#llx (got %p)", lm.file.c_str(), (unsigned long long)lm.pe->image_base(), got);
        std::memcpy(got, lm.pe->mapped(), lm.pe->size_of_image());
        auto* m = new GuestModule;
        m->file = lm.file;
        m->name = lm.name;
        m->base = lm.pe->image_base();
        m->size = lm.pe->size_of_image();
        m->entry = lm.pe->has_entry() ? lm.pe->entry_va() : 0;
        m->dll = &lm != &loaded[0];
        if (lm.pe->pdata_rva()) { m->pdata = m->base + lm.pe->pdata_rva(); m->npdata = lm.pe->pdata_size() / 12; }
        for (const auto& e : lm.pe->exports()) {
            if (!e.rva) continue;
            if (!e.name.empty()) m->exports[e.name] = m->base + e.rva;
            m->exports["#" + std::to_string(e.ordinal)] = m->base + e.rva;
        }
        g_mods.push_back(m);
    }

    thunks_init();
    register_kernel32();
    register_user32();
    register_misc();
    register_d3d11();
    register_winmore();
    register_seh();
    register_mono();
    register_openvr();
    seh_enable(g_mods.size() > 1);
    register_steam(save_dir);
    // a GameMaker game: its sprites, so taps can be matched to what's drawn under them
    {
        std::vector<kiln::gm::SpriteFrame> frames;
        std::string why;
        std::string dw = game_dir + "/data.win";
        if (access(dw.c_str(), R_OK) == 0 && !std::getenv("KILN_NO_TOUCH")) {   // (KILN_NO_TOUCH: for comparing)
            if (kiln::gm::sprite_frames(dw, frames, why)) gm_touch_load(frames);
            else log("touch: couldn't read the sprites (%s)", why.c_str());
        }
    }

    // Unity's player reads the mouse from window messages
    if (mod_by_name("unityplayer.dll")) set_mouse_messages(true);
    // so does Unreal Engine 4 (FWindowsApplication), and its keyboard too: WM_KEYDOWN / WM_KEYUP / WM_CHAR
    {
        std::string low = g_proc.exe_path;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        if (low.find("-win64-shipping.exe") != std::string::npos) { set_mouse_messages(true); set_key_messages(true); }
    }

    // imports: each IAT slot gets a thunk address, or the function when another of the game's modules exports it;
    // k64_import uses the same targets by number (numbered across the modules, as the recompiler numbered them)
    std::unordered_map<std::string, int> missing;
    for (size_t k = 0; k < loaded.size(); ++k) {
        GuestModule* m = g_mods[k];
        if (g_import_thunks.size() != loaded[k].import_base) fatal("import numbering is off for %s", m->file.c_str());
        for (const auto& im : loaded[k].pe->imports()) {
            std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
            uint64_t th = 0;
            if (GuestModule* other = mod_by_name(im.dll)) {
                if (std::find(m->deps.begin(), m->deps.end(), other->name) == m->deps.end()) m->deps.push_back(other->name);
                auto it = other->exports.find(name);
                if (it != other->exports.end()) th = it->second;
                else {
                    missing[im.dll + "!" + name]++;
                    th = make_thunk(im.dll + "!" + name + " (missing)", [](K64* c) { ret(c, 0); });
                }
            } else if (HostFn fn = find_import(im.dll, name)) th = make_thunk(im.dll + "!" + name, fn);
            else {
                missing[im.dll + "!" + name]++;
                th = make_thunk(im.dll + "!" + name + " (missing)", [](K64* c) { ret(c, 0); });
            }
            g_import_thunks.push_back(th);
            w64(im.iat_va, th);
        }
    }
    if (!missing.empty()) {
        std::vector<std::string> sorted;
        for (const auto& m : missing) sorted.push_back(m.first);
        std::sort(sorted.begin(), sorted.end());
        log("%zu imports not implemented yet:", sorted.size());
        std::string line;
        for (const auto& n : sorted) {      // in lines that fit the log
            if (line.size() + n.size() > 1500) { log("  %s", line.c_str()); line.clear(); }
            line += (line.empty() ? "" : ", ") + n;
        }
        if (!line.empty()) log("  %s", line.c_str());
    }

    // PEB
    g_proc.peb = vmalloc(0x1000);
    w64(g_proc.peb + 0x10, g_proc.image_base);   // ImageBaseAddress
    w64(g_proc.peb + 0x30, 0x0000000000500000);  // ProcessHeap (a token; HeapAlloc ignores the handle)
    w32(g_proc.peb + 0x118, 10);                 // OSMajorVersion
    w32(g_proc.peb + 0x120, 19045);              // OSBuildNumber
    // RTL_USER_PROCESS_PARAMETERS, which C runtimes read directly: its image path and command line
    {
        uint64_t pp = vmalloc(0x1000);
        w32(pp, 0x400);                          // MaximumLength
        w32(pp + 4, 0x400);                      // Length
        w32(pp + 8, 1);                          // Flags: RTL_USER_PROC_PARAMS_NORMALIZED
        std::u16string path = utf8_to_utf16("C:\\Game\\" + g_proc.exe_rel), cmd = u"\"" + path + u"\"";
        auto ustr = [&](uint64_t at, const std::u16string& v, uint64_t buf) {
            put_wstr(buf, v.size() + 1, v);
            w16(at, (uint16_t)(v.size() * 2));
            w16(at + 2, (uint16_t)(v.size() * 2 + 2));
            w64(at + 8, buf);
        };
        ustr(pp + 0x60, path, pp + 0x400);       // ImagePathName
        ustr(pp + 0x70, cmd, pp + 0x800);        // CommandLine
        w64(g_proc.peb + 0x20, pp);
    }

    // TLS directories: each module with one gets a slot, written to its TLS index
    int slots = 0;
    for (size_t k = 0; k < loaded.size(); ++k) {
        GuestModule* m = g_mods[k];
        if (!loaded[k].pe->tls_rva()) continue;
        uint64_t d = m->base + loaded[k].pe->tls_rva();
        m->tls_start = m64(d);
        m->tls_end = m64(d + 8);
        uint64_t index_addr = m64(d + 16);
        m->tls_callbacks = m64(d + 24);
        m->tls_zero = m32(d + 32);
        m->tls_slot = slots++;
        if (index_addr) w32(index_addr, (uint32_t)m->tls_slot);
    }

    // the main thread runs on this host thread
    ThreadInfo* t = new_thread_info(16 << 20);
    t_self = t;
    t_self->os_tid.store((int)gettid());
    note_native_stack();
    threads_add(t);
    g_main_tid = t->tid;
    {
        struct sigaction sa{};
        sa.sa_handler = suspend_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SUSPEND_SIGNAL, &sa, nullptr);
        struct sigaction sb{};
        sb.sa_sigaction = stack_handler;
        sigemptyset(&sb.sa_mask);
        sb.sa_flags = SA_RESTART | SA_SIGINFO;
        sigaction(stack_signal(), &sb, nullptr);
        std::thread(watchdog).detach();
    }
    log("%s: image %#llx-%#llx, entry %#llx, %zu modules, %llu functions", g_proc.exe_name.c_str(), (unsigned long long)g_proc.image_base,
        (unsigned long long)(g_proc.image_base + g_proc.image_size), (unsigned long long)g_proc.entry, g_mods.size(),
        (unsigned long long)k64_nfuncs);
    for (GuestModule* m : g_mods) if (lower(m->file).find("mono-2.0") != std::string::npos && !g_runtime_code) interp_enable();
    // the exe's DLLs (what it imports, and theirs), then the exe's own TLS callbacks
    for (auto& d : g_mods[0]->deps)
        if (GuestModule* dm = mod_by_name(d)) if (!init_module(dm)) fatal("%s failed to load", dm->file.c_str());
    run_tls_callbacks(g_mods[0], 1);    // DLL_PROCESS_ATTACH
    g_mods[0]->state = 2;
    uint64_t code = call_guest(g_proc.entry, {});
    log("the game's entry point returned %llu", (unsigned long long)code);
    return (int)code;
}


// ---------------------------------------------------------------- PS5 games
// The modules (load_ps5_modules: the eboot, then the game's .prx) mapped at their places; imports bound to another
// module's export of the same library and NID, else to a host function registered for that NID (k64_ps5.cpp), else
// to a stand-in that logs and returns 0. Static TLS, variant II as on FreeBSD: each module's block below the thread
// pointer (fs:0, which points to itself). Then each module's entry (module_start), then the eboot's.
struct Ps5Tls { uint64_t image = 0, filesz = 0, memsz = 0, off = 0; };
static std::vector<Ps5Tls> g_ps5_tls;     // by TLS module id - 1
static uint64_t g_ps5_tls_size = 0;       // all blocks, 64-byte aligned
static std::unordered_map<std::string, HostFn> g_ps5_fns;   // "lib:NID" and "NID"
static uint64_t g_ps5_proc_param = 0;

uint64_t ps5_tls_new() {
    uint64_t block = vmalloc(g_ps5_tls_size + 0x400), tp = block + g_ps5_tls_size;
    for (const auto& t : g_ps5_tls)
        if (t.filesz) std::memcpy((void*)(uintptr_t)(tp - t.off), (const void*)(uintptr_t)t.image, t.filesz);
    w64(tp, tp);   // the TCB's self pointer (fs:0)
    return tp;
}
uint64_t ps5_proc_param() { return g_ps5_proc_param; }

void reg_ps5(const char* lib, const char* nid, HostFn fn) {
    g_ps5_fns[std::string(lib) + ":" + nid] = fn;
    g_ps5_fns.emplace(nid, fn);
}

static void ps5_tls_get_addr(K64* c) {   // __tls_get_addr(tls_index { module, offset })
    uint64_t ti = c->r[7], mod = m64(ti), off = m64(ti + 8);
    if (mod == 0 || mod > g_ps5_tls.size()) fatal("__tls_get_addr: module %llu", (unsigned long long)mod);
    ret(c, c->fs_base - g_ps5_tls[mod - 1].off + off);
}
static void ps5_exit(K64* c) {
    log("the game called its exit function (%llu)", (unsigned long long)c->r[7]);
    std::_Exit((int)c->r[7]);
}

void register_ps5();   // k64_ps5.cpp
static int run_ps5(const std::string& game_dir, const std::string& save_dir) {
    g_ps5 = true;
    g_proc.game_dir = game_dir;
    g_proc.save_dir = save_dir;
    for (size_t k = 1; k <= save_dir.size(); ++k)
        if (k == save_dir.size() || save_dir[k] == '/') ::mkdir(save_dir.substr(0, k).c_str(), 0755);
    g_proc.exe_name = g_proc.exe_rel = "eboot.bin";
    g_proc.exe_path = game_dir + "/eboot.bin";
    std::vector<kiln::GameModule64> loaded;
    std::string err;
    if (!kiln::load_ps5_modules(game_dir, loaded, err)) fatal("can't load the game: %s", err.c_str());
    g_proc.image_base = loaded[0].pe->image_base();
    g_proc.image_size = loaded[0].pe->size_of_image();
    g_proc.entry = loaded[0].pe->entry_va();
    thunks_init();
    register_ps5();

    std::unordered_map<std::string, uint64_t> exports;   // "lib:NID" -> address, every module's
    for (auto& lm : loaded) {
        void* want = (void*)(uintptr_t)lm.pe->image_base();
        size_t size = ((uint64_t)lm.pe->size_of_image() + 0xFFFF) & ~0xFFFFull;
        void* got = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (got != want) fatal("can't map %s at %#llx (got %p)", lm.file.c_str(), (unsigned long long)lm.pe->image_base(), got);
        std::memcpy(got, lm.pe->mapped(), lm.pe->size_of_image());
        auto* m = new GuestModule;
        m->file = lm.file;
        m->name = lm.name;
        m->base = lm.pe->image_base();
        m->size = lm.pe->size_of_image();
        m->entry = lm.pe->entry_va();
        m->dll = &lm != &loaded[0];
        g_mods.push_back(m);
        for (const auto& e : lm.pe->exports()) exports.emplace(e.name, m->base + e.rva);
        const auto& p = lm.pe->ps5();
        if (p.proc_param_va && !g_ps5_proc_param) g_ps5_proc_param = p.proc_param_va;
    }
    // TLS layout: module ids in load order of those that have TLS
    std::vector<int> tls_id(loaded.size(), 0);
    for (size_t k = 0; k < loaded.size(); ++k) {
        const auto& p = loaded[k].pe->ps5();
        if (!p.tls_memsz) continue;
        uint64_t al = std::max<uint64_t>(p.tls_align, 16);
        g_ps5_tls_size = (g_ps5_tls_size + p.tls_memsz + al - 1) & ~(al - 1);
        g_ps5_tls.push_back({p.tls_va, p.tls_filesz, p.tls_memsz, g_ps5_tls_size});
        tls_id[k] = (int)g_ps5_tls.size();
    }
    g_ps5_tls_size = (g_ps5_tls_size + 63) & ~63ull;
    for (size_t k = 0; k < loaded.size(); ++k)
        for (const auto& t : loaded[k].pe->ps5().tls_relocs) {
            uint64_t at = loaded[k].pe->image_base() + t.rva;
            if (!t.lib.empty()) { log("%s: thread-local %s:%s from another module isn't supported", loaded[k].file.c_str(), t.lib.c_str(), t.nid.c_str()); continue; }
            int id = tls_id[k];
            if (!id) { log("%s: TLS relocation without a TLS segment", loaded[k].file.c_str()); continue; }
            if (t.type == 16) w64(at, (uint64_t)id);
            else if (t.type == 17) w64(at, t.value);
            else w64(at, t.value - g_ps5_tls[id - 1].off);   // TPOFF64: from the thread pointer, negative
        }
    reg_ps5("libkernel", "vNe1w4diLCs", ps5_tls_get_addr);   // __tls_get_addr

    // imports
    std::unordered_map<std::string, int> missing;
    for (size_t k = 0; k < loaded.size(); ++k) {
        if (g_import_thunks.size() != loaded[k].import_base) fatal("import numbering is off for %s", loaded[k].file.c_str());
        for (const auto& im : loaded[k].pe->imports()) {
            std::string key = im.dll + ":" + im.name;
            uint64_t th = 0;
            auto ex = exports.find(key);
            if (ex != exports.end()) th = ex->second + (uint64_t)im.addend;
            else if (im.data) {
                missing[key + " (data)"]++;
                static std::unordered_map<std::string, uint64_t> blocks;   // one zeroed block per missing data symbol
                uint64_t& b = blocks[key];
                if (!b) b = vmalloc(0x10000);
                th = b + (uint64_t)im.addend;
            } else {
                auto f = g_ps5_fns.find(key);
                if (f == g_ps5_fns.end()) f = g_ps5_fns.find(im.name);
                if (f != g_ps5_fns.end()) th = make_thunk(key, f->second);
                else {
                    missing[key]++;
                    th = make_thunk(key + " (missing)", [](K64* c) { ret(c, 0); });
                }
            }
            g_import_thunks.push_back(th);
            w64(im.iat_va, th);
        }
    }
    if (!missing.empty()) {
        log("%zu PS5 functions not implemented yet (library:NID):", missing.size());
        std::string line;
        for (const auto& [n, cnt] : missing) {
            if (line.size() + n.size() > 1500) { log("  %s", line.c_str()); line.clear(); }
            line += (line.empty() ? "" : ", ") + n;
        }
        if (!line.empty()) log("  %s", line.c_str());
    }

    ThreadInfo* t = new_thread_info(16 << 20);
    t_self = t;
    t_self->os_tid.store((int)gettid());
    note_native_stack();
    threads_add(t);
    g_main_tid = t->tid;
    log("PS5 game: %zu modules, eboot at %#llx, entry %#llx, %llu functions, TLS %llu bytes", loaded.size(),
        (unsigned long long)g_proc.image_base, (unsigned long long)g_proc.entry, (unsigned long long)k64_nfuncs,
        (unsigned long long)g_ps5_tls_size);
    // the modules' initialisers, then the eboot's entry: _start(params { argc, pad, argv[] }, exit function)
    // a .prx has no ELF entry: its DT_INIT runs its constructors and starts it (the eboot's _start does its own)
    for (size_t k = 1; k < loaded.size(); ++k) {
        uint64_t init = loaded[k].pe->ps5().init_va;
        if (!init) continue;
        log("starting %s", loaded[k].file.c_str());
        uint64_t r = call_guest_sysv(init, {0, 0, 0});
        log("%s started (%lld)", loaded[k].file.c_str(), (long long)(int32_t)r);
        if (std::getenv("KILN_PS5_MODULES_ONLY") && k + 1 == loaded.size()) { log("KILN_PS5_MODULES_ONLY: stopping"); return 0; }
    }
    uint64_t params = vmalloc(0x1000), name = params + 0x800;
    put_str(name, 64, "eboot.bin");
    w32(params, 1);
    w64(params + 8, name);
    uint64_t exitfn = make_thunk("exit", ps5_exit);
    uint64_t code = call_guest_sysv(g_proc.entry, {params, exitfn});
    log("the game's entry point returned %llu", (unsigned long long)code);
    return (int)code;
}

} // namespace k64
