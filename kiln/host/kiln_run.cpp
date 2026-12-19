// PocketKiln - desktop test runner for a recompiled game.
// Usage: kiln-run <game.exe> <game_dir> <save_dir> [args]
// SPDX-License-Identifier: MIT
#include "../runtime/kiln_start.h"
#include "../runtime/rt_host.h"

#include <cstdio>
#include <cstdlib>

extern "C" const unsigned kiln_func_count;
extern "C" const char kiln_funcs[];
// the game's DLLs' function tables (k_modules.c), when the game is split over DLLs
extern "C" void kiln_register_modules(void (*add)(const void*, unsigned)) __attribute__((weak));

// KILN_PROF=<file>: sample the main thread's program counter 1000 times a second (CPU time) and
// write the raw addresses to <file> at exit, for offline symbolisation with nm.
#include <csignal>
#include <cstdint>
#include <string>
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <ucontext.h>
#include <vector>
static uint64_t* g_prof_buf;
static volatile size_t g_prof_n;
static const size_t k_prof_max = 4u << 20;
// KILN_PROF_FROM=<frame>: only sample from that frame on (set by the host's frame loop)
extern "C" volatile int kiln_prof_enabled;
volatile int kiln_prof_enabled = 1;
static void prof_handler(int, siginfo_t*, void* uc) {
    if (!kiln_prof_enabled) return;
#if defined(__x86_64__)
    uint64_t pc = (uint64_t)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
#else
    uint64_t pc = 0;
#endif
    size_t n = g_prof_n;
    if (n < k_prof_max) { g_prof_buf[n] = pc; g_prof_n = n + 1; }
}
static const char* g_prof_file;
extern "C" void kiln_prof_dump() {
    if (!g_prof_file) return;
    FILE* f = fopen(g_prof_file, "wb");
    if (!f) return;
    uint64_t anchor = (uint64_t)(uintptr_t)&kiln_prof_dump;  // lets nm offsets be rebased
    fwrite(&anchor, 8, 1, f);
    fwrite(g_prof_buf, 8, g_prof_n, f);
    fclose(f);
    std::string mp = std::string(g_prof_file) + ".maps";
    FILE* in = fopen("/proc/self/maps", "r");
    FILE* out = fopen(mp.c_str(), "w");
    char line[512];
    while (in && out && fgets(line, sizeof line, in)) fputs(line, out);
    if (in) fclose(in);
    if (out) fclose(out);
}
static void prof_start(const char* file) {
    g_prof_file = file;
    if (getenv("KILN_PROF_FROM")) kiln_prof_enabled = 0;
    g_prof_buf = new uint64_t[k_prof_max];
    struct sigaction sa {};
    sa.sa_sigaction = prof_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, nullptr);
    // CPU-time timer of this (the game's main) thread only, so GPU/driver worker threads don't count
    clockid_t cid;
    pthread_getcpuclockid(pthread_self(), &cid);
    sigevent sev {};
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGPROF;
    sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    timer_t tid;
    timer_create(cid, &sev, &tid);
    itimerspec its{{0, 1000000}, {0, 1000000}};
    timer_settime(tid, 0, &its, nullptr);
    atexit(kiln_prof_dump);
}

// KILN_PROTECT=<guest addr>: from frame 10, make that guest page read-only and report the host PC of
// the first write to it (symbolise with nm against kiln_prof_dump's printed address).
#include <sys/mman.h>
static void protect_segv(int, siginfo_t* si, void* uc) {
#if defined(__x86_64__)
    uint64_t pc = (uint64_t)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
#else
    uint64_t pc = 0;
#endif
    char buf[200];
    int n = snprintf(buf, sizeof buf, "PROTECT: write to %p from pc=%llx (kiln_prof_dump=%p)\n", si->si_addr, (unsigned long long)pc, (void*)&kiln_prof_dump);
    (void)!write(2, buf, n);
    if (KCpu* c = krt::cpu_current()) {
        n = snprintf(buf, sizeof buf, "PROTECT: guest eax=%08X ecx=%08X edx=%08X esi=%08X edi=%08X esp=%08X\nPROTECT: stack", c->eax, c->ecx, c->edx, c->esi, c->edi, c->esp);
        (void)!write(2, buf, n);
        for (int k = 0; k < 24; ++k) { n = snprintf(buf, sizeof buf, " %08X", rd32(c->esp + 4 * k)); (void)!write(2, buf, n); }
        (void)!write(2, "\n", 1);
    }
    _exit(3);
}
extern "C" void kiln_protect_now() {
    const char* a = getenv("KILN_PROTECT");
    if (!a) return;
    uint64_t g = strtoull(a, nullptr, 16);
    struct sigaction sa {};
    sa.sa_sigaction = protect_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    mprotect((void*)((0x2000000000ull + g) & ~0xFFFull), 4096, PROT_READ);
}

int main(int argc, char** argv) {
    if (getenv("KILN_PROF")) prof_start(getenv("KILN_PROF"));
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <game.exe> <game_dir> <save_dir> [args]\n", argv[0]);
        return 2;
    }
    KilnStartInfo si;
    si.exe_path = argv[1];
    si.game_dir = argv[2];
    si.save_dir = argv[3];
    if (argc > 4) si.args = argv[4];
    if (getenv("KILN_CONFIG")) si.config_path = getenv("KILN_CONFIG");
    si.trace_imports = getenv("KILN_TRACE") ? atoi(getenv("KILN_TRACE")) : 0;
    if (getenv("KILN_CHEATS")) si.cheats = getenv("KILN_CHEATS");
    if (getenv("KILN_CHEAT_TABLE")) si.cheat_table = getenv("KILN_CHEAT_TABLE");
    if (getenv("KILN_PERF")) si.perf_overlay = atoi(getenv("KILN_PERF"));
    kiln_set_function_table(kiln_funcs, kiln_func_count);
    if (kiln_register_modules) kiln_register_modules(kiln_add_function_table);   // a game split over DLLs
    return kiln_start(si);
}
