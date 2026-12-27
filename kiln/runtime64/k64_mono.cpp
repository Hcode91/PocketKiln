// PocketKiln 64-bit runtime - Windows functions first needed by Unity games whose scripts run on Mono.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace k64 {

#define A(n) arg(c, n)
#define FN(name) static void name(K64* c)

// Mono takes hardware faults (a null object used by managed code) through a vectored handler; k64_interp.cpp gives it
// those of the code it runs. The handle is the handler's own address.
static std::vector<uint64_t> g_vectored;
const std::vector<uint64_t>& vectored_handlers() { return g_vectored; }
FN(AddVectoredExceptionHandler) {   // (first, handler)
    if ((uint32_t)A(0)) g_vectored.insert(g_vectored.begin(), A(1));
    else g_vectored.push_back(A(1));
    ret(c, A(1));
}
FN(RemoveVectoredExceptionHandler) {
    for (size_t k = 0; k < g_vectored.size(); ++k)
        if (g_vectored[k] == A(0)) { g_vectored.erase(g_vectored.begin() + (long)k); ret(c, 1); return; }
    ret(c, 0);
}

template <uint64_t V> static void answer(K64* c) { ret(c, V); }

FN(CryptAcquireContextW) { if (A(0)) w64(A(0), 0xC0DE); ret(c, 1); }    // (as the A one: for random numbers)
// (process, creation, exit, kernel, user): how long the process has run, as user time
FN(GetProcessTimes) {
    timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
    for (int k = 1; k <= 4; ++k) if (A(k)) w64(A(k), k == 4 ? now : k == 1 ? 133500000000000000ull : 0);
    ret(c, 1);
}
FN(GetProcessWorkingSetSize) { if (A(1)) w64(A(1), 200 * 4096); if (A(2)) w64(A(2), 1380 * 4096); ret(c, 1); }
FN(SignalObjectAndWait) {   // (to signal, to wait on, ms, alertable)
    uint64_t sig = A(0), wait = A(1), ms = A(2);
    HostFn set = find_import("kernel32.dll", "SetEvent"), w = find_import("kernel32.dll", "WaitForSingleObject");
    c->r[1] = sig;
    set(c);
    c->r[1] = wait; c->r[2] = ms;
    w(c);
}

FN(PathFileExistsW) {
    struct stat st;
    std::string p = A(0) ? host_path(gwstr8(A(0))) : std::string();
    ret(c, !p.empty() && stat(p.c_str(), &st) == 0);
}
FN(GetTempFileNameW) {   // (folder, prefix, number, out)
    static std::atomic<uint32_t> next{(uint32_t)getpid() * 16};
    uint32_t n = (uint32_t)A(2) ? (uint32_t)A(2) : ++next;
    char tail[24];
    std::string dir = gwstr8(A(0)), pre = gwstr8(A(1)).substr(0, 3);
    std::snprintf(tail, sizeof tail, "%X.tmp", n & 0xFFFF);
    std::string p = dir + (dir.empty() || dir.back() == '\\' ? "" : "\\") + pre + tail;
    if (!(uint32_t)A(2)) if (FILE* f = std::fopen(host_path(p, true).c_str(), "wb")) std::fclose(f);
    put_wstr(A(3), 260, utf8_to_utf16(p));
    ret(c, n & 0xFFFF);
}
FN(MoveFileW) { c->r[8] = 0; find_import("kernel32.dll", "MoveFileExW")(c); }
FN(GetAncestor) { ret(c, A(0)); }

void register_mono() {
    reg_import("kernel32.dll", "GetUserDefaultUILanguage", answer<0x409>);
    reg_import("shlwapi.dll", "PathFileExistsW", PathFileExistsW);
    reg_import("user32.dll", "GetAncestor", GetAncestor);
    reg_import("kernel32.dll", "GetTempFileNameW", GetTempFileNameW);
    reg_import("kernel32.dll", "MoveFileW", MoveFileW);
    // unwind information for code made at run time: only a debugger or an exception thrown through it would ask
    reg_import("kernel32.dll", "RtlInstallFunctionTableCallback", answer<1>);
    reg_import("kernel32.dll", "RtlAddFunctionTable", answer<1>);
    reg_import("kernel32.dll", "RtlDeleteFunctionTable", answer<1>);
    reg_import("kernel32.dll", "GetPriorityClass", answer<0x20>);
    reg_import("kernel32.dll", "SetProcessWorkingSetSize", answer<1>);
    reg_import("kernel32.dll", "QueueUserAPC", answer<1>);
    reg_import("kernel32.dll", "LockFile", answer<1>);
    reg_import("kernel32.dll", "UnlockFile", answer<1>);
    reg_import("kernel32.dll", "GetConsoleCP", answer<65001>);
    reg_import("kernel32.dll", "SetConsoleMode", answer<1>);
    reg_import("advapi32.dll", "CryptAcquireContextW", CryptAcquireContextW);
#define R(name) reg_import("kernel32.dll", #name, name)
    R(AddVectoredExceptionHandler); R(RemoveVectoredExceptionHandler); R(GetProcessTimes);
    R(GetProcessWorkingSetSize); R(SignalObjectAndWait);
#undef R
}

} // namespace k64
