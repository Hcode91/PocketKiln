// PocketKiln - native crash reporter.
// On SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT writes a crash report (signal, registers, backtrace with
// library offsets) to a file, then hands the signal on so Android's normal crash handling still runs.
// SPDX-License-Identifier: MIT
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/system_properties.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <cstdarg>
#include <cstdio>
#include <cstdint>

namespace {

char g_path[1024];
struct sigaction g_old[32];
const int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
volatile sig_atomic_t g_in_handler = 0;

int g_fd = -1;
void out(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    if (g_fd >= 0) (void)!write(g_fd, buf, n);
    __android_log_write(ANDROID_LOG_ERROR, "PocketKiln", buf);
}

void describe(uintptr_t pc, const char* label) {
    Dl_info di{};
    if (dladdr((void*)pc, &di) && di.dli_fname) {
        const char* lib = strrchr(di.dli_fname, '/');
        lib = lib ? lib + 1 : di.dli_fname;
        uintptr_t off = pc - (uintptr_t)di.dli_fbase;
        if (di.dli_sname)
            out("  %s %016lx  %s+0x%lx  (%s+0x%lx)\n", label, (unsigned long)pc, lib, (unsigned long)off, di.dli_sname,
                (unsigned long)(pc - (uintptr_t)di.dli_saddr));
        else
            out("  %s %016lx  %s+0x%lx\n", label, (unsigned long)pc, lib, (unsigned long)off);
    } else {
        out("  %s %016lx  ?\n", label, (unsigned long)pc);
    }
}

struct BtState { int n; };
_Unwind_Reason_Code bt_step(_Unwind_Context* ctx, void* arg) {
    BtState* st = (BtState*)arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc) return _URC_END_OF_STACK;
    char label[16];
    snprintf(label, sizeof label, "#%02d", st->n);
    describe(pc, label);
    if (++st->n >= 64) return _URC_END_OF_STACK;
    return _URC_NO_REASON;
}

const char* signame(int s) {
    switch (s) {
    case SIGSEGV: return "SIGSEGV (bad memory access)";
    case SIGBUS: return "SIGBUS (misaligned/bad bus access)";
    case SIGILL: return "SIGILL (illegal instruction)";
    case SIGFPE: return "SIGFPE (arithmetic error)";
    case SIGABRT: return "SIGABRT (abort)";
    default: return "signal";
    }
}

} // namespace
extern "C" void k64_crash_threads(void (*line)(const char*));   // the 64-bit runtime's game threads (k64_core.cpp)
extern "C" const char* k64_last_upload();                       // its last texture upload (k64_d3d11.cpp)
namespace {

void handler(int sig, siginfo_t* si, void* uc_) {
    if (!g_in_handler) {
        g_in_handler = 1;
        g_fd = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        out("=== PocketKiln native crash ===\n");
        out("signal %d: %s, code %d, fault address %p\n", sig, signame(sig), si ? si->si_code : 0, si ? si->si_addr : nullptr);
        out("thread %d\n", gettid());
#if defined(__aarch64__)
        ucontext_t* uc = (ucontext_t*)uc_;
        if (uc) {
            const mcontext_t& m = uc->uc_mcontext;
            describe(m.pc, "pc ");
            describe(m.regs[30], "lr ");
            out("  sp %016llx\n", (unsigned long long)m.sp);
            for (int i = 0; i < 29; i += 4)
                out("  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i, (unsigned long long)m.regs[i],
                    i + 1, (unsigned long long)m.regs[i + 1], i + 2, (unsigned long long)m.regs[i + 2], i + 3,
                    (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
        }
#elif defined(__x86_64__)
        ucontext_t* uc = (ucontext_t*)uc_;
        if (uc) describe(uc->uc_mcontext.gregs[REG_RIP], "pc ");
#endif
        out("backtrace:\n");
        BtState st{0};
        _Unwind_Backtrace(bt_step, &st);
        k64_crash_threads([](const char* l) { out("%s", l); });
        if (const char* u = k64_last_upload(); u && *u) out("last texture upload: %s\n", u);
        out("=== end ===\n");
        if (g_fd >= 0) { fsync(g_fd); close(g_fd); g_fd = -1; }
    }
    // Hand on to the previous handler (Android's debuggerd), or the default action.
    struct sigaction& old = g_old[sig];
    if (old.sa_flags & SA_SIGINFO) {
        if (old.sa_sigaction) { old.sa_sigaction(sig, si, uc_); return; }
    } else if (old.sa_handler != SIG_IGN && old.sa_handler != SIG_DFL && old.sa_handler) {
        old.sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

} // namespace

extern "C" void pocketkiln_install_crash_handler(const char* path) {
    snprintf(g_path, sizeof g_path, "%s", path);
    static bool done = false;
    if (done) return;
    done = true;
    stack_t ss{};
    ss.ss_size = 256 * 1024;
    ss.ss_sp = new char[ss.ss_size];
    sigaltstack(&ss, nullptr);
    for (int s : kSignals) {
        struct sigaction sa{};
        sa.sa_sigaction = handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(s, &sa, &g_old[s]);
    }
}

// The game runs on its own thread, which needs its own alternate signal stack.
extern "C" void pocketkiln_thread_altstack() {
    stack_t ss{};
    ss.ss_size = 256 * 1024;
    ss.ss_sp = new char[ss.ss_size];
    sigaltstack(&ss, nullptr);
}
