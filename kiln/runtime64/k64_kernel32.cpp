// PocketKiln 64-bit runtime - KERNEL32 (and the few ntdll Rtl* functions it forwards to): memory, files,
// threads and synchronisation, time, locale and strings, as the game and its statically linked C
// runtime use them.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <map>
#include <mutex>
#include <sched.h>
#include <shared_mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace k64 {

#define A(n) arg(c, n)
// 32-bit parameters (DWORD, UINT, BOOL, int): the top half of their slot is undefined in the Win64 ABI
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define AI(n) ((int64_t)(int32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t INVALID_HANDLE = ~0ull;
static constexpr uint32_t ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3, ERROR_ACCESS_DENIED = 5,
                          ERROR_INVALID_HANDLE = 6, ERROR_NO_MORE_FILES = 18, ERROR_FILE_EXISTS = 80,
                          ERROR_INSUFFICIENT_BUFFER = 122, ERROR_ALREADY_EXISTS = 183, ERROR_ENVVAR_NOT_FOUND = 203,
                          ERROR_NOT_SUPPORTED = 50, ERROR_INVALID_PARAMETER = 87, ERROR_MOD_NOT_FOUND = 126,
                          ERROR_PROC_NOT_FOUND = 127, ERROR_CALL_NOT_IMPLEMENTED = 120;

static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

// ================================================================ paths
// The game sees itself installed in C:\Game. Reads come from the game's folder; anything written goes to
// the save folder, which shadows the game folder. Other C:\ paths live under save_dir/drive_c.
static std::string g_cwd = "C:\\Game";
static std::mutex g_fs_mu;
static const char* GAME_ROOT = "C:\\Game";

std::string win_cwd() { return g_cwd; }

static std::vector<std::string> split_win(const std::string& in) {
    std::string p = in;
    for (auto& ch : p) if (ch == '/') ch = '\\';
    if (p.rfind("\\\\?\\", 0) == 0) p = p.substr(4);
    std::string full;
    if (p.size() >= 2 && p[1] == ':') full = p;
    else if (!p.empty() && p[0] == '\\') full = "C:" + p;
    else full = g_cwd + "\\" + p;
    std::vector<std::string> parts;
    parts.push_back(std::string(1, (char)toupper((unsigned char)full[0])) + ":");
    size_t i = 3;
    while (i <= full.size()) {
        size_t j = full.find('\\', i);
        if (j == std::string::npos) j = full.size();
        std::string seg = full.substr(i, j - i);
        if (seg == "..") { if (parts.size() > 1) parts.pop_back(); }
        else if (!seg.empty() && seg != ".") parts.push_back(seg);
        i = j + 1;
    }
    return parts;
}
static std::string join_win(const std::vector<std::string>& parts) {
    std::string r = parts[0] + "\\";
    for (size_t k = 1; k < parts.size(); ++k) { r += parts[k]; if (k + 1 < parts.size()) r += "\\"; }
    return r;
}

static std::string resolve_ci(const std::string& root, const std::string& rel, bool allow_missing_last) {
    std::string cur = root;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string seg = rel.substr(i, j - i);
        bool last = j == rel.size();
        if (seg.empty()) { i = j + 1; continue; }
        std::string cand = cur + "/" + seg;
        struct stat st;
        if (stat(cand.c_str(), &st) == 0) { cur = cand; i = j + 1; continue; }
        std::string found;
        if (DIR* d = opendir(cur.c_str())) {
            std::string ls = lower(seg);
            while (dirent* e = readdir(d))
                if (lower(e->d_name) == ls) { found = e->d_name; break; }
            closedir(d);
        }
        if (found.empty()) return last && allow_missing_last ? cand : "";
        cur += "/" + found;
        i = j + 1;
    }
    return cur;
}

static void mkdirs(const std::string& root, const std::string& rel) {
    std::string full = root;
    size_t i = 0;
    while (true) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) break;
        full += "/" + rel.substr(i, j - i);
        mkdir(full.c_str(), 0755);
        i = j + 1;
    }
}

std::string host_path(const std::string& winpath, bool for_create) {
    std::lock_guard<std::mutex> lk(g_fs_mu);
    auto parts = split_win(winpath);
    bool in_game = parts.size() >= 2 && parts[0] == "C:" && lower(parts[1]) == "game";
    std::string rel;
    size_t from = in_game ? 2 : 0;
    for (size_t k = from; k < parts.size(); ++k) {
        std::string seg = (k == 0) ? "drive_" + lower(parts[0].substr(0, 1)) : parts[k];
        if (!rel.empty()) rel += "/";
        rel += seg;
    }
    std::string save = g_proc.save_dir;
    std::string s = resolve_ci(save, rel, false);
    if (!s.empty()) return s;
    if (in_game) {
        std::string g = resolve_ci(g_proc.game_dir, rel, false);
        if (!g.empty() && !for_create) return g;
    }
    if (for_create) {
        mkdirs(save, rel);
        std::string parent = rel.find('/') == std::string::npos ? save : resolve_ci(save, rel.substr(0, rel.rfind('/')), true);
        return (parent.empty() ? save + "/" + rel.substr(0, rel.rfind('/')) : parent) + "/" + rel.substr(rel.rfind('/') + 1);
    }
    return in_game ? resolve_ci(g_proc.game_dir, rel, false) : "";
}

// ================================================================ heap
// Blocks carry a 16-byte header with the requested size, so HeapSize is exact and alignment stays 16.
static uint64_t heap_alloc(uint64_t size, bool zero) {
    void* p = nullptr;
    if (posix_memalign(&p, 16, size + 16) != 0 || !p) return 0;
    *(uint64_t*)p = size;
    if (zero) std::memset((char*)p + 16, 0, size);
    return (uint64_t)p + 16;
}
static void heap_free(uint64_t a) { if (a) std::free((void*)(uintptr_t)(a - 16)); }
static uint64_t heap_size(uint64_t a) { return a ? *(uint64_t*)(uintptr_t)(a - 16) : 0; }
static uint64_t heap_realloc(uint64_t a, uint64_t size, bool zero) {
    if (!a) return heap_alloc(size, zero);
    uint64_t old = heap_size(a);
    uint64_t n = heap_alloc(size, false);
    if (!n) return 0;
    std::memcpy((void*)(uintptr_t)n, (void*)(uintptr_t)a, std::min(old, size));
    if (zero && size > old) std::memset((void*)(uintptr_t)(n + old), 0, size - old);
    heap_free(a);
    return n;
}

FN(GetProcessHeap) { ret(c, 0x500000); }
FN(HeapAlloc) { uint64_t p = heap_alloc(A(2), A32(1) & 8); if (!p) set_last_error(8); ret(c, p); }
FN(HeapFree) { heap_free(A(2)); ret(c, 1); }
FN(HeapReAlloc) {
    if (A32(1) & 0x10) { ret(c, heap_size(A(2)) >= A(3) ? A(2) : 0); return; }   // HEAP_REALLOC_IN_PLACE_ONLY
    ret(c, heap_realloc(A(2), A(3), A32(1) & 8));
}
FN(HeapSize) { ret(c, A(2) ? heap_size(A(2)) : ~0ull); }
FN(HeapValidate) { ret(c, 1); }
FN(HeapWalk) { set_last_error(ERROR_NO_MORE_FILES); ret(c, 0); }
FN(LocalFree) { heap_free(A(0)); ret(c, 0); }
FN(GlobalAlloc) { ret(c, heap_alloc(A(1) ? A(1) : 1, A32(0) & 0x40)); }
FN(GlobalLock) { ret(c, A(0)); }
FN(GlobalUnlock) { ret(c, 1); }
FN(GlobalFree) { heap_free(A(0)); ret(c, 0); }

FN(VirtualQuery) {
    // MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
    uint64_t a = A(0), mbi = A(1);
    if (!mbi || A(2) < 48) { ret(c, 0); return; }
    std::memset((void*)(uintptr_t)mbi, 0, 48);
    uint64_t base = a & ~4095ull;
    uint64_t alloc_base = base;
    if (a >= g_proc.image_base && a < g_proc.image_base + g_proc.image_size) alloc_base = g_proc.image_base;
    w64(mbi, base);
    w64(mbi + 8, alloc_base);
    w32(mbi + 16, 0x04);
    w64(mbi + 24, 4096);
    w32(mbi + 32, 0x1000);       // MEM_COMMIT
    w32(mbi + 36, 0x04);         // PAGE_READWRITE
    w32(mbi + 40, alloc_base == g_proc.image_base ? 0x1000000 : 0x20000);   // MEM_IMAGE / MEM_PRIVATE
    ret(c, 48);
}

// ================================================================ kernel objects
struct FileObj : KObject {
    int fd = -1;
    int std_kind = 0;     // 1 in, 2 out, 3 err
    std::string path;
    bool is_dir = false;
    ~FileObj() override { if (fd >= 0 && !std_kind) ::close(fd); }
};
struct EventObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    bool manual = false, state = false;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto pred = [&] { return state; };
        bool ok = ms == 0xFFFFFFFFu ? (cv.wait(lk, pred), true) : cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
        if (ok && !manual) state = false;
        return ok;
    }
    void set() { { std::lock_guard<std::mutex> lk(mu); state = true; } if (manual) cv.notify_all(); else cv.notify_one(); }
    void reset() { std::lock_guard<std::mutex> lk(mu); state = false; }
};
// for host code that signals a game's event (the audio device's period tick)
void event_set(uint64_t h) { if (auto* e = handle_as<EventObj>(h)) e->set(); }
struct SemObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    int64_t count = 0, max = 0;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto pred = [&] { return count > 0; };
        bool ok = ms == 0xFFFFFFFFu ? (cv.wait(lk, pred), true) : cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
        if (ok) count--;
        return ok;
    }
};
struct ThreadObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false, suspended = false;
    uint32_t code = 259, tid = 0;    // STILL_ACTIVE
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto pred = [&] { return done; };
        return ms == 0xFFFFFFFFu ? (cv.wait(lk, pred), true) : cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
    }
};
struct TimerObj : EventObj {};
struct MappingObj : KObject { int fd = -1; uint64_t size = 0; };
struct FindObj : KObject {
    std::vector<std::string> names;
    std::vector<bool> dirs;
    std::vector<uint64_t> sizes;
    size_t pos = 0;
};

void thread_finished(ThreadObj* obj, uint32_t code) {
    if (!obj) return;
    { std::lock_guard<std::mutex> lk(obj->mu); obj->done = true; obj->code = code; }
    obj->cv.notify_all();
    if (--obj->refs == 0) delete obj;
}
void thread_wait_resume(ThreadObj* obj) {
    if (!obj) return;
    std::unique_lock<std::mutex> lk(obj->mu);
    obj->cv.wait(lk, [&] { return !obj->suspended; });
}

static KObject* object_for(uint64_t h);
FN(CloseHandle) { handle_close(A(0)); ret(c, 1); }

static uint32_t wait_one(uint64_t h, uint32_t ms) {
    KObject* o = object_for(h);
    if (!o) { set_last_error(ERROR_INVALID_HANDLE); return 0xFFFFFFFFu; }
    return o->wait(ms) ? 0 : 0x102;
}
FN(WaitForSingleObject) { ret(c, wait_one(A(0), (uint32_t)A(1))); }
FN(WaitForSingleObjectEx) { ret(c, wait_one(A(0), (uint32_t)A(1))); }

static uint64_t new_event(bool manual, bool initial) {
    auto* e = new EventObj;
    e->manual = manual;
    e->state = initial;
    return handle_new(e);
}
FN(CreateEventW) { ret(c, new_event(A32(1), A32(2))); }
FN(CreateEventExW) { ret(c, new_event(A32(2) & 1, A32(2) & 2)); }   // CREATE_EVENT_MANUAL_RESET 1, INITIAL_SET 2
FN(CreateEventExA) { ret(c, new_event(A32(2) & 1, A32(2) & 2)); }
FN(SetEvent) { if (auto* e = handle_as<EventObj>(A(0))) e->set(); ret(c, 1); }
FN(ResetEvent) { if (auto* e = handle_as<EventObj>(A(0))) e->reset(); ret(c, 1); }
FN(CreateSemaphoreExW) {
    auto* s = new SemObj;
    s->count = (int32_t)A(1);
    s->max = (int32_t)A(2);
    ret(c, handle_new(s));
}
FN(CreateWaitableTimerW) { auto* t = new TimerObj; t->manual = A32(1); ret(c, handle_new(t)); }
FN(SetWaitableTimer) {
    auto* t = handle_as<TimerObj>(A(0));
    if (!t) { ret(c, 0); return; }
    int64_t due = (int64_t)m64(A(1));    // 100 ns units; negative = relative
    int64_t ms = due < 0 ? -due / 10000 : 0;
    t->reset();
    t->refs++;
    std::thread([t, ms] { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); t->set(); if (--t->refs == 0) delete t; }).detach();
    ret(c, 1);
}

// ================================================================ threads
static constexpr uint64_t CURRENT_PROCESS = ~0ull, CURRENT_THREAD = ~1ull;
struct SelfObj : KObject {};   // GetCurrentThread / GetCurrentProcess pseudo handles never wait

static KObject* object_for(uint64_t h) {
    if (h == CURRENT_PROCESS || h == CURRENT_THREAD) { static SelfObj self; return &self; }
    return handle_get(h);
}

FN(CreateThread) {
    uint64_t fn = A(2), param = A(3), flags = A32(4), tid_out = A(5);
    auto* t = new ThreadObj;
    t->suspended = flags & 4;       // CREATE_SUSPENDED
    t->refs++;                      // one for the handle, one for the running thread
    uint64_t h = handle_new(t);
    t->tid = start_thread(fn, param, t->suspended, t);
    if (tid_out) w32(tid_out, t->tid);
    ret(c, h);
}
FN(ResumeThread) {
    auto* t = handle_as<ThreadObj>(A(0));
    if (t) { { std::lock_guard<std::mutex> lk(t->mu); t->suspended = false; } t->cv.notify_all(); }
    ret(c, t ? 1 : ~0ull);
}
FN(GetExitCodeThread) {
    auto* t = handle_as<ThreadObj>(A(0));
    if (!t) { ret(c, 0); return; }
    std::lock_guard<std::mutex> lk(t->mu);
    w32(A(1), t->done ? t->code : 259);
    ret(c, 1);
}
FN(ExitThread) {
    log("ExitThread(%llu) isn't supported: the thread keeps running its caller", (unsigned long long)A(0));
    ret(c, 0);
}
FN(FreeLibraryAndExitThread) { ExitThread(c); }
FN(SetThreadPriority) { ret(c, 1); }
FN(SetPriorityClass) { ret(c, 1); }
FN(SetProcessInformation) { ret(c, 1); }   // power throttling hints
// Memory protection isn't enforced (all guest memory stays readable and writable): report success.
FN(VirtualProtect) {
    if (A(3)) w32(A(3), 0x04);   // PAGE_READWRITE
    ret(c, 1);
}
// PathCchCombine(out, cch, a, b): b if it's absolute, otherwise a\b
FN(PathCchCombine) {
    std::u16string a = A(2) ? gwstr(A(2)) : u"", b = A(3) ? gwstr(A(3)) : u"", r;
    bool abs = (b.size() >= 2 && b[1] == u':') || (!b.empty() && (b[0] == u'\\' || b[0] == u'/'));
    if (abs || a.empty()) r = b;
    else if (b.empty()) r = a;
    else r = a + ((a.back() == u'\\' || a.back() == u'/') ? u"" : u"\\") + b;
    if (r.size() + 1 > A32(1)) { ret(c, 0x8007007A); return; }   // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
    put_wstr(A(0), A32(1), r);
    ret(c, 0);
}
FN(GetCurrentThread) { ret(c, CURRENT_THREAD); }
FN(GetCurrentThreadId) { ret(c, current_tid()); }
FN(GetCurrentProcess) { ret(c, CURRENT_PROCESS); }
FN(GetCurrentProcessId) { ret(c, (uint64_t)getpid()); }
FN(GetCurrentProcessorNumber) { ret(c, (uint64_t)std::max(0, sched_getcpu())); }
FN(FlushProcessWriteBuffers) { __atomic_thread_fence(__ATOMIC_SEQ_CST); ret(c, 0); }
FN(Sleep) { std::this_thread::sleep_for(std::chrono::milliseconds(A32(0))); ret(c, 0); }
FN(SwitchToThread) { std::this_thread::yield(); ret(c, 1); }
FN(ExitProcess) { log("ExitProcess(%llu)", (unsigned long long)A32(0)); std::_Exit((int)A32(0)); }
FN(TerminateProcess) { log("TerminateProcess(%llu)", (unsigned long long)A32(1)); std::_Exit((int)A32(1)); }
FN(CreateProcessW) { log("CreateProcessW(%s) isn't supported", gwstr8(A(1)).c_str()); set_last_error(ERROR_NOT_SUPPORTED); ret(c, 0); }

// TLS slots (TlsAlloc) and fiber-local storage (FlsAlloc; this runtime has no fibers, so it's TLS too)
static std::mutex g_tls_mu;
static uint64_t g_tls_used = 0;     // bitmap of 64 slots
static thread_local uint64_t t_tls[128];
static std::vector<uint64_t> g_fls_callbacks;
FN(TlsAlloc) {
    std::lock_guard<std::mutex> lk(g_tls_mu);
    for (int k = 0; k < 64; ++k)
        if (!(g_tls_used >> k & 1)) { g_tls_used |= 1ull << k; ret(c, k); return; }
    ret(c, 0xFFFFFFFFu);
}
FN(TlsFree) { std::lock_guard<std::mutex> lk(g_tls_mu); g_tls_used &= ~(1ull << (A(0) & 63)); ret(c, 1); }
FN(TlsSetValue) {
    uint32_t i = (uint32_t)A32(0);
    if (i < 64) { t_tls[i] = A(1); w64(teb_of_current() + 0x1480 + 8 * i, A(1)); }
    ret(c, i < 64);
}
FN(TlsGetValue) { uint32_t i = (uint32_t)A32(0); set_last_error(0); ret(c, i < 64 ? t_tls[i] : 0); }
FN(FlsAlloc) {
    std::lock_guard<std::mutex> lk(g_tls_mu);
    g_fls_callbacks.push_back(A(0));
    ret(c, 64 + g_fls_callbacks.size() - 1);
}
FN(FlsFree) { ret(c, 1); }
FN(FlsSetValue) { uint32_t i = (uint32_t)A32(0); if (i >= 64 && i < 128) t_tls[i] = A(1); ret(c, i >= 64 && i < 128); }
FN(FlsGetValue) { uint32_t i = (uint32_t)A32(0); ret(c, i >= 64 && i < 128 ? t_tls[i] : 0); }

// ================================================================ synchronisation
// CRITICAL_SECTION, SRWLOCK and CONDITION_VARIABLE live in game memory; each address maps to a host object.
// Memory gets reused: initialising one gives a fresh object (the old one is left alone, in case something still holds
// it), so a lock made where an old one was never inherits that one's state.
template <typename T> struct AddrMap {
    std::mutex mu;
    std::unordered_map<uint64_t, T*> m;
    T* get(uint64_t a) {
        std::lock_guard<std::mutex> lk(mu);
        auto& p = m[a];
        if (!p) p = new T;
        return p;
    }
    void fresh(uint64_t a) { std::lock_guard<std::mutex> lk(mu); m[a] = new T; }
    void forget(uint64_t a) { std::lock_guard<std::mutex> lk(mu); m.erase(a); }
};
static AddrMap<std::recursive_mutex> g_cs;
static AddrMap<std::shared_mutex> g_srw;
static AddrMap<std::condition_variable_any> g_cv;

static void cs_init(uint64_t a) { std::memset((void*)(uintptr_t)a, 0, 40); w32(a + 4, 0xFFFFFFFFu); g_cs.fresh(a); }
FN(InitializeCriticalSection) { cs_init(A(0)); ret(c, 0); }
FN(InitializeCriticalSectionAndSpinCount) { cs_init(A(0)); ret(c, 1); }
FN(InitializeCriticalSectionEx) { cs_init(A(0)); ret(c, 1); }
FN(EnterCriticalSection) { g_cs.get(A(0))->lock(); ret(c, 0); }
FN(TryEnterCriticalSection) { ret(c, g_cs.get(A(0))->try_lock() ? 1 : 0); }
FN(LeaveCriticalSection) { g_cs.get(A(0))->unlock(); ret(c, 0); }
FN(DeleteCriticalSection) { g_cs.forget(A(0)); ret(c, 0); }
FN(InitializeSRWLock) { w64(A(0), 0); g_srw.fresh(A(0)); ret(c, 0); }
FN(AcquireSRWLockExclusive) { g_srw.get(A(0))->lock(); ret(c, 0); }
FN(ReleaseSRWLockExclusive) { g_srw.get(A(0))->unlock(); ret(c, 0); }
FN(InitializeConditionVariable) { w64(A(0), 0); g_cv.fresh(A(0)); ret(c, 0); }
FN(WakeConditionVariable) { g_cv.get(A(0))->notify_one(); ret(c, 0); }
FN(WakeAllConditionVariable) { g_cv.get(A(0))->notify_all(); ret(c, 0); }
template <typename L> static bool cv_wait(std::condition_variable_any* cv, L& lk, uint32_t ms) {
    if (ms == 0xFFFFFFFFu) { cv->wait(lk); return true; }
    return cv->wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::no_timeout;
}
FN(SleepConditionVariableSRW) {
    auto* m = g_srw.get(A(1));
    bool shared = A(3) & 1;   // CONDITION_VARIABLE_LOCKMODE_SHARED
    bool ok;
    if (shared) { std::shared_lock<std::shared_mutex> lk(*m, std::adopt_lock); ok = cv_wait(g_cv.get(A(0)), lk, (uint32_t)A(2)); lk.release(); }
    else { std::unique_lock<std::shared_mutex> lk(*m, std::adopt_lock); ok = cv_wait(g_cv.get(A(0)), lk, (uint32_t)A(2)); lk.release(); }
    if (!ok) set_last_error(1460);   // ERROR_TIMEOUT
    ret(c, ok);
}
FN(SleepConditionVariableCS) {
    auto* m = g_cs.get(A(1));
    std::unique_lock<std::recursive_mutex> lk(*m, std::adopt_lock);
    bool ok = cv_wait(g_cv.get(A(0)), lk, (uint32_t)A(2));
    lk.release();
    if (!ok) set_last_error(1460);
    ret(c, ok);
}
// INIT_ONCE keeps its state in game memory, as on Windows: 0 not done yet, low bits 2 done (the rest is the context the
// function returned). Fresh memory is therefore always "not done", and a function that fails can be tried again.
static std::recursive_mutex g_once_mu;
FN(InitOnceExecuteOnce) {
    uint64_t once = A(0), fn = A(1), param = A(2), ctx = A(3);
    std::lock_guard<std::recursive_mutex> lk(g_once_mu);
    uint64_t st = m64(once);
    if ((st & 3) == 2) { if (ctx) w64(ctx, st & ~3ull); ret(c, 1); return; }
    uint64_t got = 0;
    // the function's context comes back through its third argument: give it a slot of our own
    uint64_t slot = vmalloc(8);
    w64(slot, 0);
    uint64_t ok = call_guest(fn, {once, param, slot}) & 0xFFFFFFFF;
    got = m64(slot);
    if (!ok) { ret(c, 0); return; }
    w64(once, (got & ~3ull) | 2);
    if (ctx) w64(ctx, got & ~3ull);
    ret(c, 1);
}
// interlocked singly linked lists: SLIST_HEADER is 16 bytes; first qword: the next pointer (low bits = depth)
static std::mutex g_slist_mu;
FN(InitializeSListHead) { w64(A(0), 0); w64(A(0) + 8, 0); ret(c, 0); }
FN(InterlockedPushEntrySList) {
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint64_t head = A(0), e = A(1), old = m64(head + 8);
    w64(e, old);
    w64(head + 8, e);
    w64(head, m64(head) + 1);
    ret(c, old);
}
FN(InterlockedFlushSList) {
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint64_t head = A(0), first = m64(head + 8);
    w64(head + 8, 0);
    w64(head, 0);
    ret(c, first);
}

// ================================================================ thread pool (one host thread per item)
struct TpWork { uint64_t fn, ctx, self; };
FN(CreateThreadpoolWork) { auto* w = new TpWork{A(0), A(1), 0}; w->self = (uint64_t)w; ret(c, (uint64_t)w); }
FN(SubmitThreadpoolWork) {
    auto* w = (TpWork*)(uintptr_t)A(0);
    TpWork copy = *w;
    start_host_thread([copy] { call_guest(copy.fn, {0, copy.ctx, copy.self}); });
    ret(c, 0);
}
FN(CloseThreadpoolWork) { ret(c, 0); }
struct TpTimer { uint64_t fn, ctx, self; std::atomic<uint64_t> gen{0}; };
FN(CreateThreadpoolTimer) { auto* t = new TpTimer; t->fn = A(0); t->ctx = A(1); t->self = (uint64_t)t; ret(c, (uint64_t)t); }
FN(SetThreadpoolTimer) {
    auto* t = (TpTimer*)(uintptr_t)A(0);
    uint64_t g = ++t->gen;
    if (!A(1)) { ret(c, 0); return; }
    int64_t due = (int64_t)m64(A(1));
    int64_t ms = due < 0 ? -due / 10000 : 0;
    uint32_t period = (uint32_t)A(2);
    start_host_thread([t, g, ms, period] {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        while (t->gen == g) {
            call_guest(t->fn, {0, t->ctx, t->self});
            if (!period) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(period));
        }
    });
    ret(c, 0);
}
FN(WaitForThreadpoolTimerCallbacks) { ret(c, 0); }
FN(CloseThreadpoolTimer) { auto* t = (TpTimer*)(uintptr_t)A(0); ++t->gen; ret(c, 0); }
struct TpWait { uint64_t fn, ctx, self; std::atomic<uint64_t> gen{0}; };
FN(CreateThreadpoolWait) { auto* w = new TpWait; w->fn = A(0); w->ctx = A(1); w->self = (uint64_t)w; ret(c, (uint64_t)w); }
FN(SetThreadpoolWait) {
    auto* w = (TpWait*)(uintptr_t)A(0);
    uint64_t g = ++w->gen, h = A(1);
    if (!h) { ret(c, 0); return; }
    start_host_thread([w, g, h] {
        uint32_t r = wait_one(h, 0xFFFFFFFFu);
        if (w->gen == g) call_guest(w->fn, {0, w->ctx, w->self, r});
    });
    ret(c, 0);
}
FN(CloseThreadpoolWait) { auto* w = (TpWait*)(uintptr_t)A(0); ++w->gen; ret(c, 0); }
FN(FreeLibraryWhenCallbackReturns) { ret(c, 0); }

// ================================================================ time
static uint64_t filetime_now() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + ts.tv_nsec / 100;
}
FN(QueryPerformanceCounter) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    w64(A(0), (uint64_t)ts.tv_sec * 10000000ull + ts.tv_nsec / 100);
    ret(c, 1);
}
FN(QueryPerformanceFrequency) { w64(A(0), 10000000ull); ret(c, 1); }
FN(GetTickCount64) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint64_t)ts.tv_sec * 1000ull + ts.tv_nsec / 1000000);
}
FN(GetSystemTimeAsFileTime) { w64(A(0), filetime_now()); ret(c, 0); }
static void put_systemtime(uint64_t p, uint64_t ft, bool local) {
    time_t t = (time_t)(ft / 10000000ull - 11644473600ull);
    tm b;
    if (local) localtime_r(&t, &b); else gmtime_r(&t, &b);
    uint16_t v[8] = {(uint16_t)(b.tm_year + 1900), (uint16_t)(b.tm_mon + 1), (uint16_t)b.tm_wday, (uint16_t)b.tm_mday,
                     (uint16_t)b.tm_hour, (uint16_t)b.tm_min, (uint16_t)b.tm_sec, (uint16_t)(ft / 10000 % 1000)};
    std::memcpy((void*)(uintptr_t)p, v, 16);
}
FN(FileTimeToSystemTime) { put_systemtime(A(1), m64(A(0)), false); ret(c, 1); }
FN(SystemTimeToTzSpecificLocalTime) { std::memcpy((void*)(uintptr_t)A(2), (void*)(uintptr_t)A(1), 16); ret(c, 1); }
FN(GetTimeZoneInformation) { std::memset((void*)(uintptr_t)A(0), 0, 172); ret(c, 0); }
static uint64_t format_dt(uint64_t buf, uint64_t cap, const std::string& s) {
    auto w = utf8_to_utf16(s);
    if (!cap) return w.size() + 1;
    if (cap <= w.size()) { set_last_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
    put_wstr(buf, cap, w);
    return w.size() + 1;
}
static void st_fields(uint64_t st, uint16_t v[8]) {
    if (st) std::memcpy(v, (void*)(uintptr_t)st, 16);
    else {
        uint64_t tmp = vmalloc(16);
        put_systemtime(tmp, filetime_now(), true);
        std::memcpy(v, (void*)(uintptr_t)tmp, 16);
    }
}
FN(GetDateFormatW) {
    uint16_t v[8];
    st_fields(A(2), v);
    char b[64];
    std::snprintf(b, sizeof b, "%02u/%02u/%04u", v[3], v[1], v[0]);
    ret(c, format_dt(A(4), A32(5), b));
}
FN(GetTimeFormatW) {
    uint16_t v[8];
    st_fields(A(2), v);
    char b[64];
    std::snprintf(b, sizeof b, "%02u:%02u:%02u", v[4], v[5], v[6]);
    ret(c, format_dt(A(4), A32(5), b));
}

// ================================================================ errors, debugging, system
FN(GetLastError) { ret(c, last_error()); }
FN(SetLastError) { set_last_error((uint32_t)A(0)); ret(c, 0); }
FN(SetErrorMode) { ret(c, 0); }
FN(IsDebuggerPresent) { ret(c, 0); }
FN(DebugBreak) { log("DebugBreak() called"); ret(c, 0); }
FN(OutputDebugStringA) { log("debug: %s", gstr(A(0)).c_str()); ret(c, 0); }
FN(OutputDebugStringW) { log("debug: %s", gwstr8(A(0)).c_str()); ret(c, 0); }
FN(IsProcessorFeaturePresent) {
    // 6 XMMI, 10 XMMI64 (SSE2), 13 SSE3, 23 FASTFAIL, 36 SSSE3, 37 SSE4.1
    uint64_t f = A32(0);
    ret(c, f == 6 || f == 10 || f == 13 || f == 36 || f == 37 || f == 3 || f == 12 ? 1 : 0);
}
static void system_info(uint64_t p) {
    std::memset((void*)(uintptr_t)p, 0, 48);
    w16(p, 9);                                   // PROCESSOR_ARCHITECTURE_AMD64
    w32(p + 4, 4096);
    w64(p + 8, 0x10000);
    w64(p + 16, 0x7FFFFFFEFFFFull);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 4;
    w64(p + 24, (n >= 64 ? ~0ull : (1ull << n) - 1));
    w32(p + 32, (uint32_t)n);
    w32(p + 36, 8664);
    w32(p + 40, 65536);
    w16(p + 44, 6);
}
FN(GetSystemInfo) { system_info(A(0)); ret(c, 0); }
FN(GetNativeSystemInfo) { system_info(A(0)); ret(c, 0); }
FN(GlobalMemoryStatusEx) {
    uint64_t p = A(0);
    long pages = sysconf(_SC_PHYS_PAGES), avail = sysconf(_SC_AVPHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    uint64_t total = (uint64_t)pages * ps, free_ = (uint64_t)avail * ps;
    w32(p + 4, total ? (uint32_t)(100 - free_ * 100 / total) : 50);
    w64(p + 8, total); w64(p + 16, free_); w64(p + 24, total); w64(p + 32, free_);
    w64(p + 40, 0x7FFFFFFE0000ull); w64(p + 48, 0x7FFF00000000ull); w64(p + 56, 0);
    ret(c, 1);
}
FN(K32GetProcessMemoryInfo) {
    uint64_t p = A(1);
    std::memset((void*)(uintptr_t)p, 0, std::min<uint64_t>(A(2), 80));
    w32(p, 80);
    long rss = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) { long a; if (std::fscanf(f, "%ld %ld", &a, &rss) != 2) rss = 0; std::fclose(f); }
    w64(p + 24, (uint64_t)rss * 4096);    // WorkingSetSize
    w64(p + 64, (uint64_t)rss * 4096);    // PagefileUsage
    ret(c, 1);
}
FN(GetVersion) { ret(c, (19045u << 16) | 10); }
FN(GetVersionExW) {
    uint64_t p = A(0);
    uint32_t size = m32(p);
    std::memset((void*)(uintptr_t)(p + 4), 0, size > 4 ? size - 4 : 0);
    w32(p + 4, 10); w32(p + 8, 0); w32(p + 12, 19045); w32(p + 16, 2);
    ret(c, 1);
}
FN(VerSetConditionMask) { ret(c, A(0) | ((A32(2) & 7) << (3 * __builtin_ctz((uint32_t)A32(1) | 0x100)))); }
FN(VerifyVersionInfoW) { ret(c, 1); }   // Windows 10: newer than anything a game checks for
FN(EncodePointer) { ret(c, A(0)); }
FN(DecodePointer) { ret(c, A(0)); }
static uint64_t g_unhandled_filter;
FN(SetUnhandledExceptionFilter) { uint64_t o = g_unhandled_filter; g_unhandled_filter = A(0); ret(c, o); }
FN(UnhandledExceptionFilter) { ret(c, 1); }
FN(SetConsoleCtrlHandler) { ret(c, 1); }
FN(GetStartupInfoW) { std::memset((void*)(uintptr_t)A(0), 0, 104); w32(A(0), 104); ret(c, 0); }

// ================================================================ command line, environment, modules
static uint64_t g_cmdline_w, g_cmdline_a;
static std::map<std::string, std::string> g_env = {
    {"ALLUSERSPROFILE", "C:\\ProgramData"}, {"APPDATA", "C:\\Users\\Player\\AppData\\Roaming"},
    {"LOCALAPPDATA", "C:\\Users\\Player\\AppData\\Local"}, {"USERPROFILE", "C:\\Users\\Player"},
    {"USERNAME", "Player"}, {"TEMP", "C:\\Users\\Player\\AppData\\Local\\Temp"}, {"TMP", "C:\\Users\\Player\\AppData\\Local\\Temp"},
    {"SystemRoot", "C:\\Windows"}, {"windir", "C:\\Windows"}, {"OS", "Windows_NT"}, {"PATH", "C:\\Windows\\system32;C:\\Windows"},
    {"NUMBER_OF_PROCESSORS", "8"}, {"PROCESSOR_ARCHITECTURE", "AMD64"}, {"HOMEDRIVE", "C:"}, {"HOMEPATH", "\\Users\\Player"},
    {"ProgramFiles", "C:\\Program Files"}, {"COMPUTERNAME", "POCKETKILN"}};
static std::mutex g_env_mu;
static std::string env_find(const std::string& name) {
    std::string ln = lower(name);
    for (auto& [k, v] : g_env) if (lower(k) == ln) return v;
    return std::string("\x01", 1);
}
static void env_set(const std::string& name, const std::string* v) {
    std::string ln = lower(name);
    for (auto it = g_env.begin(); it != g_env.end(); ++it)
        if (lower(it->first) == ln) { g_env.erase(it); break; }
    if (v) g_env[name] = *v;
}
FN(GetCommandLineW) {
    if (!g_cmdline_w) {
        auto w = utf8_to_utf16("\"" + std::string(GAME_ROOT) + "\\" + g_proc.exe_name + "\"");
        g_cmdline_w = heap_alloc((w.size() + 1) * 2, true);
        put_wstr(g_cmdline_w, w.size() + 1, w);
    }
    ret(c, g_cmdline_w);
}
FN(GetCommandLineA) {
    if (!g_cmdline_a) {
        std::string s = "\"" + std::string(GAME_ROOT) + "\\" + g_proc.exe_name + "\"";
        g_cmdline_a = heap_alloc(s.size() + 1, true);
        put_str(g_cmdline_a, s.size() + 1, s);
    }
    ret(c, g_cmdline_a);
}
FN(GetEnvironmentStringsW) {
    std::lock_guard<std::mutex> lk(g_env_mu);
    std::u16string block;
    for (auto& [k, v] : g_env) { block += utf8_to_utf16(k + "=" + v); block.push_back(0); }
    block.push_back(0);
    uint64_t p = heap_alloc(block.size() * 2, false);
    std::memcpy((void*)(uintptr_t)p, block.data(), block.size() * 2);
    ret(c, p);
}
FN(FreeEnvironmentStringsW) { heap_free(A(0)); ret(c, 1); }
FN(GetEnvironmentVariableA) {
    std::lock_guard<std::mutex> lk(g_env_mu);
    std::string v = env_find(gstr(A(0)));
    if (v == std::string("\x01", 1)) { set_last_error(ERROR_ENVVAR_NOT_FOUND); ret(c, 0); return; }
    ret(c, put_str(A(1), A32(2), v));
}
FN(SetEnvironmentVariableA) { std::lock_guard<std::mutex> lk(g_env_mu); std::string v = gstr(A(1)); env_set(gstr(A(0)), A(1) ? &v : nullptr); ret(c, 1); }
FN(SetEnvironmentVariableW) { std::lock_guard<std::mutex> lk(g_env_mu); std::string v = gwstr8(A(1)); env_set(gwstr8(A(0)), A(1) ? &v : nullptr); ret(c, 1); }
FN(ExpandEnvironmentStringsW) {
    std::string in = gwstr8(A(0)), out;
    for (size_t i = 0; i < in.size(); ++i) {
        size_t j;
        if (in[i] == '%' && (j = in.find('%', i + 1)) != std::string::npos) {
            std::string v = env_find(in.substr(i + 1, j - i - 1));
            if (v != std::string("\x01", 1)) { out += v; i = j; continue; }
        }
        out += in[i];
    }
    auto w = utf8_to_utf16(out);
    if (A32(2) > w.size()) put_wstr(A(1), A32(2), w);
    ret(c, w.size() + 1);
}

// modules: the exe, and stand-in handles for system DLLs (GetProcAddress looks in the import table)
static std::mutex g_mod_mu;
static std::vector<std::string> g_mod_names;
static constexpr uint64_t MOD_BASE = 0x7FFA00000000ull;
static uint64_t module_for(const std::string& name) {
    std::string n = lower(name);
    size_t slash = n.find_last_of("\\/");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (n.find('.') == std::string::npos) n += ".dll";
    if (n == lower(g_proc.exe_name)) return g_proc.image_base;
    std::lock_guard<std::mutex> lk(g_mod_mu);
    for (size_t k = 0; k < g_mod_names.size(); ++k) if (g_mod_names[k] == n) return MOD_BASE + k * 0x100000;
    g_mod_names.push_back(n);
    return MOD_BASE + (g_mod_names.size() - 1) * 0x100000;
}
static std::string module_name(uint64_t h) {
    std::lock_guard<std::mutex> lk(g_mod_mu);
    if (h >= MOD_BASE && (h - MOD_BASE) / 0x100000 < g_mod_names.size()) return g_mod_names[(h - MOD_BASE) / 0x100000];
    return {};
}
// DLLs the game may load that have nothing here: LoadLibrary fails for them, as it would without the DLL
static bool known_dll(const std::string& n) {
    static const char* const known[] = {"kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
        "shell32.dll", "ole32.dll", "oleaut32.dll", "d3d11.dll", "dxgi.dll", "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll",
        "winmm.dll", "ws2_32.dll", "wininet.dll", "dwmapi.dll", "imm32.dll", "version.dll", "comctl32.dll", "comdlg32.dll",
        "mfplat.dll", "mfreadwrite.dll", "propsys.dll", "iphlpapi.dll", "rpcrt4.dll", "dbghelp.dll", "gdiplus.dll", "shcore.dll",
        "d3dcompiler_47.dll", "steam_api64.dll", "steamworks_x64.dll", "uxtheme.dll", "powrprof.dll", "setupapi.dll", "hid.dll",
        "dinput8.dll", "xaudio2_9.dll", "dsound.dll", "msvcrt.dll", "api-ms-win-core-synch-l1-2-0.dll", "api-ms-win-core-fibers-l1-1-1.dll",
        "api-ms-win-core-localization-l1-2-1.dll", "api-ms-win-appmodel-runtime-l1-1-2.dll"};
    for (auto* k : known) if (n == k) return true;
    return n.rfind("api-ms-win-", 0) == 0 || n.rfind("ext-ms-win-", 0) == 0;
}
static uint64_t load_library(const std::string& name) {
    std::string n = lower(name);
    size_t slash = n.find_last_of("\\/");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (n.find('.') == std::string::npos) n += ".dll";
    if (!known_dll(n)) {
        log("LoadLibrary(%s): not available", name.c_str());
        set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    return module_for(n);
}
FN(LoadLibraryA) { ret(c, load_library(gstr(A(0)))); }
FN(LoadLibraryW) { ret(c, load_library(gwstr8(A(0)))); }
FN(LoadLibraryExW) { ret(c, load_library(gwstr8(A(0)))); }
FN(LoadLibraryExA) { ret(c, load_library(gstr(A(0)))); }
FN(FreeLibrary) { ret(c, 1); }
FN(GetModuleHandleW) {
    if (!A(0)) { ret(c, g_proc.image_base); return; }
    std::string n = gwstr8(A(0));
    ret(c, known_dll(lower(n.find('.') == std::string::npos ? n + ".dll" : n)) || lower(n) == lower(g_proc.exe_name) ? module_for(n) : 0);
}
FN(GetModuleHandleExW) {
    uint64_t flags = A32(0), out = A(2);
    uint64_t h = g_proc.image_base;
    if (!(flags & 4) && A(1)) {   // not GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
        std::string n = gwstr8(A(1));
        h = module_for(n);
    }
    if (out) w64(out, h);
    ret(c, 1);
}
static std::mutex g_proc_mu;
static std::unordered_map<std::string, uint64_t> g_proc_thunks;
FN(GetProcAddress) {
    uint64_t h = A(0), nm = A(1);
    std::string name = nm < 0x10000 ? "#" + std::to_string(nm) : gstr(nm);
    std::string dll = h == g_proc.image_base ? lower(g_proc.exe_name) : module_name(h);
    HostFn fn = dll.empty() ? nullptr : find_import(dll, name);
    if (!fn && dll.rfind("api-ms-win-", 0) == 0) fn = find_import("kernel32.dll", name);
    if (!fn) {
        set_last_error(ERROR_PROC_NOT_FOUND);
        ret(c, 0);
        return;
    }
    std::lock_guard<std::mutex> lk(g_proc_mu);
    auto& t = g_proc_thunks[dll + "!" + name];
    if (!t) t = make_thunk(dll + "!" + name, fn);
    ret(c, t);
}
static std::string module_path(uint64_t h) {
    if (!h || h == g_proc.image_base) return std::string(GAME_ROOT) + "\\" + g_proc.exe_name;
    std::string n = module_name(h);
    return n.empty() ? "" : "C:\\Windows\\System32\\" + n;
}
FN(GetModuleFileNameW) {
    std::string p = module_path(A(0));
    auto w = utf8_to_utf16(p);
    uint64_t cap = A32(2);
    if (cap <= w.size()) {
        if (cap) { std::memcpy((void*)(uintptr_t)A(1), w.data(), (cap - 1) * 2); w16(A(1) + (cap - 1) * 2, 0); }
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        ret(c, cap);
        return;
    }
    put_wstr(A(1), cap, w);
    ret(c, w.size());
}
FN(RtlPcToFileHeader) {
    uint64_t pc = A(0);
    uint64_t base = pc >= g_proc.image_base && pc < g_proc.image_base + g_proc.image_size ? g_proc.image_base : 0;
    w64(A(1), base);
    ret(c, base);
}

// ================================================================ files
static uint64_t new_file_handle(int fd, const std::string& path, int std_kind = 0) {
    auto* f = new FileObj;
    f->fd = fd;
    f->path = path;
    f->std_kind = std_kind;
    return handle_new(f);
}
static uint64_t g_std[3];
static void std_init() {
    if (g_std[0]) return;
    g_std[0] = new_file_handle(0, "<stdin>", 1);
    g_std[1] = new_file_handle(1, "<stdout>", 2);
    g_std[2] = new_file_handle(2, "<stderr>", 3);
}
FN(GetStdHandle) {
    std_init();
    int32_t n = (int32_t)A(0);
    ret(c, n == -10 ? g_std[0] : n == -11 ? g_std[1] : n == -12 ? g_std[2] : INVALID_HANDLE);
}
FN(SetStdHandle) { ret(c, 1); }

static uint32_t errno_to_win(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    default: return ERROR_ACCESS_DENIED;
    }
}

static uint64_t open_file(const std::string& name, uint32_t access, uint32_t disp, uint32_t flags) {
    bool write = access & (0x40000000u | 0x10000000u);   // GENERIC_WRITE / GENERIC_ALL
    bool create = disp == 1 || disp == 2 || disp == 4;   // CREATE_NEW, CREATE_ALWAYS, OPEN_ALWAYS
    std::string hp = host_path(name, write || create);
    if (hp.empty()) { set_last_error(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE; }
    struct stat st;
    bool exists = stat(hp.c_str(), &st) == 0;
    // writing a file that's only in the game folder: copy it into the save folder first
    if (write && exists && hp.rfind(g_proc.game_dir, 0) == 0 && hp.rfind(g_proc.save_dir, 0) != 0) {
        std::string dst = host_path(name, true);
        if (disp != 2 && disp != 5) {
            FILE* in = std::fopen(hp.c_str(), "rb");
            FILE* out = std::fopen(dst.c_str(), "wb");
            char buf[65536];
            size_t n;
            while (in && out && (n = std::fread(buf, 1, sizeof buf, in)) > 0) std::fwrite(buf, 1, n, out);
            if (in) std::fclose(in);
            if (out) std::fclose(out);
        }
        hp = dst;
        exists = stat(hp.c_str(), &st) == 0;
    }
    if (exists && S_ISDIR(st.st_mode)) {
        if (!(flags & 0x02000000)) { set_last_error(ERROR_ACCESS_DENIED); return INVALID_HANDLE; }   // FILE_FLAG_BACKUP_SEMANTICS
        auto* f = new FileObj;
        f->path = hp;
        f->is_dir = true;
        return handle_new(f);
    }
    int of = write ? O_RDWR : O_RDONLY;
    switch (disp) {
    case 1: if (exists) { set_last_error(ERROR_FILE_EXISTS); return INVALID_HANDLE; } of |= O_CREAT; break;   // CREATE_NEW
    case 2: of |= O_CREAT | O_TRUNC; break;                                                                      // CREATE_ALWAYS
    case 3: if (!exists) { set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } break;                 // OPEN_EXISTING
    case 4: of |= O_CREAT; break;                                                                                // OPEN_ALWAYS
    case 5: if (!exists) { set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; } of |= O_TRUNC; break;  // TRUNCATE_EXISTING
    }
    int fd = ::open(hp.c_str(), of, 0644);
    if (fd < 0) { set_last_error(errno_to_win(errno)); return INVALID_HANDLE; }
    set_last_error((disp == 2 || disp == 4) && exists ? ERROR_ALREADY_EXISTS : 0);
    return new_file_handle(fd, hp);
}
FN(CreateFileW) { ret(c, open_file(gwstr8(A(0)), (uint32_t)A(1), (uint32_t)A(4), (uint32_t)A(5))); }
static FileObj* fobj(uint64_t h) { return handle_as<FileObj>(h); }
FN(ReadFile) {
    FileObj* f = fobj(A(0));
    uint64_t n = 0;
    bool ok = false;
    if (f && f->fd >= 0) {
        ssize_t r = ::read(f->fd, (void*)(uintptr_t)A(1), (uint32_t)A(2));
        ok = r >= 0;
        n = ok ? (uint64_t)r : 0;
    }
    if (A(3)) w32(A(3), (uint32_t)n);
    if (!ok) set_last_error(ERROR_INVALID_HANDLE);
    ret(c, ok);
}
FN(WriteFile) {
    FileObj* f = fobj(A(0));
    uint32_t len = (uint32_t)A(2);
    uint64_t n = 0;
    bool ok = false;
    if (f && f->std_kind >= 2) {
        std::string s((const char*)(uintptr_t)A(1), len);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (!s.empty()) log("game: %s", s.c_str());
        n = len;
        ok = true;
    } else if (f && f->fd >= 0) {
        ssize_t r = ::write(f->fd, (const void*)(uintptr_t)A(1), len);
        ok = r >= 0;
        n = ok ? (uint64_t)r : 0;
    }
    if (A(3)) w32(A(3), (uint32_t)n);
    ret(c, ok);
}
FN(WriteConsoleW) {
    std::string s = utf16_to_utf8(std::u16string((const char16_t*)(uintptr_t)A(1), (uint32_t)A(2)));
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!s.empty()) log("game: %s", s.c_str());
    if (A(3)) w32(A(3), (uint32_t)A(2));
    ret(c, 1);
}
FN(ReadConsoleW) { if (A(3)) w32(A(3), 0); ret(c, 1); }
FN(GetConsoleMode) { ret(c, 0); }
FN(GetConsoleOutputCP) { ret(c, 65001); }
FN(GetConsoleWindow) { ret(c, 0); }
FN(PeekNamedPipe) { ret(c, 0); }
FN(SetFilePointer) {
    FileObj* f = fobj(A(0));
    if (!f || f->fd < 0) { ret(c, 0xFFFFFFFFu); return; }
    int64_t dist = (int32_t)A(1);
    if (A(2)) dist = (int64_t)(((uint64_t)m32(A(2)) << 32) | (uint32_t)A(1));
    off_t r = lseek(f->fd, dist, (int)A32(3));
    if (r < 0) { set_last_error(131); ret(c, 0xFFFFFFFFu); return; }   // ERROR_NEGATIVE_SEEK
    if (A(2)) w32(A(2), (uint32_t)((uint64_t)r >> 32));
    set_last_error(0);
    ret(c, (uint32_t)r);
}
FN(SetFilePointerEx) {
    FileObj* f = fobj(A(0));
    if (!f || f->fd < 0) { ret(c, 0); return; }
    off_t r = lseek(f->fd, (int64_t)A(1), (int)A32(3));
    if (r < 0) { ret(c, 0); return; }
    if (A(2)) w64(A(2), (uint64_t)r);
    ret(c, 1);
}
static int64_t fsize(FileObj* f) { struct stat st; return f && f->fd >= 0 && fstat(f->fd, &st) == 0 ? st.st_size : -1; }
FN(GetFileSize) {
    int64_t s = fsize(fobj(A(0)));
    if (s < 0) { ret(c, 0xFFFFFFFFu); return; }
    if (A(1)) w32(A(1), (uint32_t)((uint64_t)s >> 32));
    ret(c, (uint32_t)s);
}
FN(GetFileSizeEx) { int64_t s = fsize(fobj(A(0))); if (s < 0) { ret(c, 0); return; } w64(A(1), (uint64_t)s); ret(c, 1); }
FN(GetFileType) {
    FileObj* f = fobj(A(0));
    ret(c, !f ? 0 : f->std_kind ? 2 : 1);   // FILE_TYPE_CHAR / FILE_TYPE_DISK
}
FN(FlushFileBuffers) { ret(c, 1); }
FN(SetEndOfFile) {
    FileObj* f = fobj(A(0));
    if (!f || f->fd < 0) { ret(c, 0); return; }
    off_t pos = lseek(f->fd, 0, SEEK_CUR);
    ret(c, ftruncate(f->fd, pos) == 0);
}
static uint32_t attrs_of(const struct stat& st) { return S_ISDIR(st.st_mode) ? 0x10 : 0x80; }   // DIRECTORY / NORMAL
static uint64_t ft_of(time_t t) { return ((uint64_t)t + 11644473600ull) * 10000000ull; }
FN(GetFileInformationByHandle) {
    FileObj* f = fobj(A(0));
    struct stat st;
    if (!f || (f->fd >= 0 ? fstat(f->fd, &st) : stat(f->path.c_str(), &st)) != 0) { ret(c, 0); return; }
    uint64_t p = A(1);
    std::memset((void*)(uintptr_t)p, 0, 52);
    w32(p, attrs_of(st));
    w64(p + 4, ft_of(st.st_ctime)); w64(p + 12, ft_of(st.st_atime)); w64(p + 20, ft_of(st.st_mtime));
    w32(p + 28, 0x4B494C4E);
    w32(p + 32, (uint32_t)((uint64_t)st.st_size >> 32)); w32(p + 36, (uint32_t)st.st_size);
    w32(p + 40, 1);
    w32(p + 44, (uint32_t)(st.st_ino >> 32)); w32(p + 48, (uint32_t)st.st_ino);
    ret(c, 1);
}
FN(GetFileInformationByHandleEx) {
    FileObj* f = fobj(A(0));
    struct stat st;
    if (!f || (f->fd >= 0 ? fstat(f->fd, &st) : stat(f->path.c_str(), &st)) != 0) { ret(c, 0); return; }
    uint64_t p = A(2);
    switch (A32(1)) {
    case 0:   // FileBasicInfo
        w64(p, ft_of(st.st_ctime)); w64(p + 8, ft_of(st.st_atime)); w64(p + 16, ft_of(st.st_mtime)); w64(p + 24, ft_of(st.st_mtime));
        w32(p + 32, attrs_of(st));
        ret(c, 1);
        return;
    case 1:   // FileStandardInfo
        w64(p, (uint64_t)st.st_size); w64(p + 8, (uint64_t)st.st_size); w32(p + 16, 1); w8(p + 20, 0); w8(p + 21, S_ISDIR(st.st_mode));
        ret(c, 1);
        return;
    default:
        set_last_error(ERROR_INVALID_PARAMETER);
        ret(c, 0);
    }
}
FN(SetFileInformationByHandle) {
    FileObj* f = fobj(A(0));
    if (f && f->fd >= 0 && A32(1) == 6) { ret(c, ftruncate(f->fd, (off_t)m64(A(2))) == 0); return; }   // FileEndOfFileInfo
    if (f && A32(1) == 4 && m8(A(2))) { ::unlink(f->path.c_str()); ret(c, 1); return; }               // FileDispositionInfo
    ret(c, 1);
}
FN(GetFinalPathNameByHandleW) {
    FileObj* f = fobj(A(0));
    if (!f) { ret(c, 0); return; }
    // report the Windows view of the path: the game folder is C:\Game
    std::string p = f->path, w;
    if (p.rfind(g_proc.game_dir, 0) == 0) w = std::string(GAME_ROOT) + p.substr(g_proc.game_dir.size());
    else if (p.rfind(g_proc.save_dir, 0) == 0) w = std::string(GAME_ROOT) + p.substr(g_proc.save_dir.size());
    else w = p;
    for (auto& ch : w) if (ch == '/') ch = '\\';
    w = "\\\\?\\" + w;
    auto ws = utf8_to_utf16(w);
    if (A32(2) <= ws.size()) { ret(c, ws.size() + 1); return; }
    put_wstr(A(1), A32(2), ws);
    ret(c, ws.size());
}
FN(DeleteFileW) {
    std::string hp = host_path(gwstr8(A(0)));
    bool ok = !hp.empty() && hp.rfind(g_proc.save_dir, 0) == 0 && ::unlink(hp.c_str()) == 0;
    if (!ok) set_last_error(ERROR_FILE_NOT_FOUND);
    ret(c, ok);
}
static bool move_file(const std::string& from, const std::string& to, bool replace) {
    std::string a = host_path(from), b = host_path(to, true);
    if (a.empty()) { set_last_error(ERROR_FILE_NOT_FOUND); return false; }
    struct stat st;
    if (!replace && stat(b.c_str(), &st) == 0) { set_last_error(ERROR_ALREADY_EXISTS); return false; }
    if (::rename(a.c_str(), b.c_str()) != 0) { set_last_error(errno_to_win(errno)); return false; }
    return true;
}
FN(MoveFileExW) { ret(c, move_file(gwstr8(A(0)), gwstr8(A(1)), A32(2) & 1)); }
FN(MoveFileA) { ret(c, move_file(gstr(A(0)), gstr(A(1)), false)); }
static bool make_dir(const std::string& name) {
    std::string hp = host_path(name, true);
    struct stat st;
    if (stat(hp.c_str(), &st) == 0 || !host_path(name).empty()) { set_last_error(ERROR_ALREADY_EXISTS); return false; }
    if (::mkdir(hp.c_str(), 0755) != 0) { set_last_error(errno_to_win(errno)); return false; }
    return true;
}
FN(CreateDirectoryW) { ret(c, make_dir(gwstr8(A(0)))); }
FN(CreateDirectoryA) { ret(c, make_dir(gstr(A(0)))); }
FN(RemoveDirectoryW) {
    std::string hp = host_path(gwstr8(A(0)));
    ret(c, !hp.empty() && hp.rfind(g_proc.save_dir, 0) == 0 && ::rmdir(hp.c_str()) == 0);
}
FN(CreateSymbolicLinkW) { set_last_error(ERROR_NOT_SUPPORTED); ret(c, 0); }
FN(GetFileAttributesW) {
    std::string hp = host_path(gwstr8(A(0)));
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0) { set_last_error(ERROR_FILE_NOT_FOUND); ret(c, 0xFFFFFFFFu); return; }
    ret(c, attrs_of(st));
}
FN(GetFileAttributesExW) {
    std::string hp = host_path(gwstr8(A(0)));
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0) { set_last_error(ERROR_FILE_NOT_FOUND); ret(c, 0); return; }
    uint64_t p = A(2);
    w32(p, attrs_of(st));
    w64(p + 4, ft_of(st.st_ctime)); w64(p + 12, ft_of(st.st_atime)); w64(p + 20, ft_of(st.st_mtime));
    w32(p + 28, (uint32_t)((uint64_t)st.st_size >> 32)); w32(p + 32, (uint32_t)st.st_size);
    ret(c, 1);
}
FN(SetFileAttributesW) { ret(c, 1); }
FN(GetDriveTypeW) { ret(c, 3); }   // DRIVE_FIXED

// FindFirstFile: the directory listing merges the save folder over the game folder
static bool wild_match(const char* p, const char* s) {
    if (*p == 0) return *s == 0;
    if (*p == '*') return wild_match(p + 1, s) || (*s && wild_match(p, s + 1));
    if (*s && (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s))) return wild_match(p + 1, s + 1);
    return false;
}
static void fill_find(uint64_t fd, FindObj* f) {
    std::memset((void*)(uintptr_t)fd, 0, 592);
    size_t i = f->pos;
    w32(fd, f->dirs[i] ? 0x10 : 0x80);
    w32(fd + 28, (uint32_t)(f->sizes[i] >> 32));
    w32(fd + 32, (uint32_t)f->sizes[i]);
    auto w = utf8_to_utf16(f->names[i]);
    put_wstr(fd + 44, 260, w.substr(0, 259));
}
static uint64_t find_first(const std::string& pattern_path, uint64_t fd) {
    std::string pat = pattern_path;
    for (auto& ch : pat) if (ch == '/') ch = '\\';
    size_t slash = pat.find_last_of('\\');
    std::string dir = slash == std::string::npos ? "." : pat.substr(0, slash);
    std::string pattern = slash == std::string::npos ? pat : pat.substr(slash + 1);
    if (pattern == "*.*") pattern = "*";
    auto* f = new FindObj;
    std::map<std::string, std::pair<bool, uint64_t>> seen;
    auto scan = [&](const std::string& hd) {
        if (hd.empty()) return;
        DIR* d = opendir(hd.c_str());
        if (!d) return;
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (!wild_match(pattern.c_str(), n.c_str())) continue;
            if (seen.count(lower(n))) continue;
            struct stat st;
            stat((hd + "/" + n).c_str(), &st);
            seen[lower(n)] = {S_ISDIR(st.st_mode), (uint64_t)st.st_size};
            f->names.push_back(n);
            f->dirs.push_back(S_ISDIR(st.st_mode));
            f->sizes.push_back((uint64_t)st.st_size);
        }
        closedir(d);
    };
    // both the save folder's and the game folder's version of the directory
    auto parts = split_win(dir);
    scan(host_path(join_win(parts)));
    {
        std::string gp = host_path(join_win(parts), false);
        (void)gp;
    }
    bool in_game = parts.size() >= 2 && parts[0] == "C:" && lower(parts[1]) == "game";
    if (in_game) {
        std::string rel;
        for (size_t k = 2; k < parts.size(); ++k) rel += (rel.empty() ? "" : "/") + parts[k];
        scan(resolve_ci(g_proc.game_dir, rel, false));
    }
    if (f->names.empty()) { delete f; set_last_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    fill_find(fd, f);
    return handle_new(f);
}
FN(FindFirstFileW) { ret(c, find_first(gwstr8(A(0)), A(1))); }
FN(FindFirstFileExW) { ret(c, find_first(gwstr8(A(0)), A(2))); }
FN(FindNextFileW) {
    auto* f = handle_as<FindObj>(A(0));
    if (!f || f->pos + 1 >= f->names.size()) { set_last_error(ERROR_NO_MORE_FILES); ret(c, 0); return; }
    f->pos++;
    fill_find(A(1), f);
    ret(c, 1);
}
FN(FindClose) { handle_close(A(0)); ret(c, 1); }
FN(GetFullPathNameW) {
    std::string full = join_win(split_win(gwstr8(A(0))));
    auto w = utf8_to_utf16(full);
    if (A32(1) <= w.size()) { ret(c, w.size() + 1); return; }
    put_wstr(A(2), A32(1), w);
    if (A(3)) {
        size_t slash = full.find_last_of('\\');
        w64(A(3), A(2) + 2 * (slash + 1));
    }
    ret(c, w.size());
}
FN(GetCurrentDirectoryW) { auto w = utf8_to_utf16(g_cwd); ret(c, A32(0) > w.size() ? (put_wstr(A(1), A32(0), w), w.size()) : w.size() + 1); }
FN(GetCurrentDirectoryA) { ret(c, A32(0) > g_cwd.size() ? (put_str(A(1), A32(0), g_cwd), g_cwd.size()) : g_cwd.size() + 1); }
static bool set_cwd(const std::string& p) {
    std::string full = join_win(split_win(p));
    std::string hp = host_path(full);
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        // the game folder itself always exists
        if (lower(full) != lower(GAME_ROOT)) { set_last_error(ERROR_PATH_NOT_FOUND); return false; }
    }
    if (full.size() > 3 && full.back() == '\\') full.pop_back();
    g_cwd = full;
    return true;
}
FN(SetCurrentDirectoryW) { ret(c, set_cwd(gwstr8(A(0)))); }
FN(SetCurrentDirectoryA) { ret(c, set_cwd(gstr(A(0)))); }
static const std::string TEMP_DIR = "C:\\Users\\Player\\AppData\\Local\\Temp\\";
FN(GetTempPathW) { host_path(TEMP_DIR + "x", true); auto w = utf8_to_utf16(TEMP_DIR); ret(c, A32(0) > w.size() ? (put_wstr(A(1), A32(0), w), w.size()) : w.size() + 1); }
FN(GetTempPathA) { host_path(TEMP_DIR + "x", true); ret(c, A32(0) > TEMP_DIR.size() ? (put_str(A(1), A32(0), TEMP_DIR), TEMP_DIR.size()) : TEMP_DIR.size() + 1); }

FN(CreateFileMappingW) {
    FileObj* f = fobj(A(0));
    auto* m = new MappingObj;
    m->fd = f ? dup(f->fd) : -1;
    m->size = (A32(3) << 32) | (uint32_t)A32(4);
    if (!m->size && m->fd >= 0) { struct stat st; fstat(m->fd, &st); m->size = st.st_size; }
    ret(c, handle_new(m));
}
FN(MapViewOfFile) {
    auto* m = handle_as<MappingObj>(A(0));
    if (!m) { ret(c, 0); return; }
    uint64_t off = (A32(2) << 32) | (uint32_t)A32(3), len = A(4) ? A(4) : m->size - off;
    void* p = m->fd >= 0 ? mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, m->fd, (off_t)off)
                         : mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ret(c, p == MAP_FAILED ? 0 : (uint64_t)p);
}

// ================================================================ code pages and strings
FN(GetACP) { ret(c, 1252); }
FN(GetOEMCP) { ret(c, 437); }
FN(IsValidCodePage) { uint64_t cp = A32(0); ret(c, cp == 1252 || cp == 437 || cp == 65001 || cp == 20127 || cp == 28591); }
FN(GetCPInfo) {
    uint64_t p = A(1);
    std::memset((void*)(uintptr_t)p, 0, 20);
    w32(p, A32(0) == 65001 ? 4 : 1);
    w8(p + 4, '?');
    ret(c, 1);
}
static bool utf8_cp(uint64_t cp) { return cp == 65001; }
FN(MultiByteToWideChar) {
    uint64_t cp = A32(0), src = A(2), dst = A(4), cap = AI(5);
    int64_t len = (int32_t)A(3);
    std::string in = len < 0 ? gstr(src) + std::string(1, '\0') : std::string((const char*)(uintptr_t)src, (size_t)len);
    std::u16string out;
    if (utf8_cp(cp)) out = utf8_to_utf16(in);
    else for (unsigned char ch : in) out.push_back((char16_t)ch);   // Windows-1252 as Latin-1
    if (!cap) { ret(c, out.size()); return; }
    if (cap < out.size()) { set_last_error(ERROR_INSUFFICIENT_BUFFER); ret(c, 0); return; }
    std::memcpy((void*)(uintptr_t)dst, out.data(), out.size() * 2);
    ret(c, out.size());
}
FN(WideCharToMultiByte) {
    uint64_t cp = A32(0), src = A(2), dst = A(4), cap = AI(5);
    int64_t len = (int32_t)A(3);
    std::u16string in = len < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(uintptr_t)src, (size_t)len);
    std::string out;
    if (utf8_cp(cp)) out = utf16_to_utf8(in);
    else for (char16_t ch : in) out.push_back(ch < 256 ? (char)ch : '?');
    if (A(7)) w32(A(7), 0);
    if (!cap) { ret(c, out.size()); return; }
    if (cap < out.size()) { set_last_error(ERROR_INSUFFICIENT_BUFFER); ret(c, 0); return; }
    std::memcpy((void*)(uintptr_t)dst, out.data(), out.size());
    ret(c, out.size());
}
FN(lstrlenA) { ret(c, A(0) ? gstr(A(0)).size() : 0); }
static char16_t wlower(char16_t ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) ? ch + 32 : ch; }
static char16_t wupper(char16_t ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) ? ch - 32 : ch; }
static uint64_t lcmap(uint32_t flags, uint64_t src, int64_t len, uint64_t dst, uint64_t cap) {
    std::u16string in = len < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(uintptr_t)src, (size_t)len);
    if (flags & 0x400) {   // LCMAP_SORTKEY: bytes of the upper-cased string
        std::string key;
        for (char16_t ch : in) { char16_t u = wupper(ch); key.push_back((char)(u >> 8)); key.push_back((char)u); }
        if (!cap) return key.size();
        std::memcpy((void*)(uintptr_t)dst, key.data(), std::min<uint64_t>(cap, key.size()));
        return key.size();
    }
    for (auto& ch : in) ch = (flags & 0x100) ? wlower(ch) : (flags & 0x200) ? wupper(ch) : ch;
    if (!cap) return in.size();
    if (cap < in.size()) { set_last_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
    std::memcpy((void*)(uintptr_t)dst, in.data(), in.size() * 2);
    return in.size();
}
FN(LCMapStringW) { ret(c, lcmap((uint32_t)A(1), A(2), (int32_t)A(3), A(4), (int32_t)A(5))); }
FN(LCMapStringEx) { ret(c, lcmap((uint32_t)A(1), A(2), (int32_t)A(3), A(4), (int32_t)A(5))); }
static uint64_t compare(uint32_t flags, uint64_t a, int64_t la, uint64_t b, int64_t lb) {
    std::u16string x = la < 0 ? gwstr(a) : std::u16string((const char16_t*)(uintptr_t)a, (size_t)la);
    std::u16string y = lb < 0 ? gwstr(b) : std::u16string((const char16_t*)(uintptr_t)b, (size_t)lb);
    if (flags & 1) { for (auto& ch : x) ch = wlower(ch); for (auto& ch : y) ch = wlower(ch); }   // NORM_IGNORECASE
    int r = x.compare(y);
    return r < 0 ? 1 : r == 0 ? 2 : 3;
}
FN(CompareStringW) { ret(c, compare((uint32_t)A(1), A(2), (int32_t)A(3), A(4), (int32_t)A(5))); }
FN(CompareStringEx) { ret(c, compare((uint32_t)A(1), A(2), (int32_t)A(3), A(4), (int32_t)A(5))); }
FN(GetStringTypeW) {
    uint64_t src = A(1), out = A(3);
    int64_t len = (int32_t)A(2);
    std::u16string in = len < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(uintptr_t)src, (size_t)len);
    for (size_t i = 0; i < in.size(); ++i) {
        char16_t ch = in[i];
        uint16_t t = 0x200;   // C1_DEFINED
        if (ch < 128) {
            if (isupper(ch)) t |= 0x1 | 0x100;
            if (islower(ch)) t |= 0x2 | 0x100;
            if (isdigit(ch)) t |= 0x4;
            if (isspace(ch)) t |= 0x8;
            if (ispunct(ch)) t |= 0x10;
            if (iscntrl(ch)) t |= 0x20;
            if (ch == ' ' || ch == '\t') t |= 0x40;
            if (isxdigit(ch)) t |= 0x80;
        } else if (wlower(ch) != ch) t |= 0x1 | 0x100;
        else if (wupper(ch) != ch) t |= 0x2 | 0x100;
        else if (ch >= 0xC0) t |= 0x100;
        w16(out + 2 * i, t);
    }
    ret(c, 1);
}
FN(GetUserDefaultLCID) { ret(c, 0x0809); }   // en-GB
FN(IsValidLocale) { ret(c, 1); }
FN(EnumSystemLocalesW) { ret(c, 1); }
static uint64_t locale_info(uint32_t type, uint64_t buf, uint64_t cap) {
    type &= ~0x80000000u;   // LOCALE_NOUSEROVERRIDE
    std::string v;
    switch (type) {
    case 0x01: v = "0809"; break;            // LOCALE_ILANGUAGE
    case 0x02: case 0x1001: v = "English"; break;
    case 0x0B: case 0x1004: v = "1252"; break;   // LOCALE_IDEFAULTANSICODEPAGE
    case 0x0C: v = "850"; break;
    case 0x0E: v = "."; break;               // LOCALE_SDECIMAL
    case 0x0F: v = ","; break;               // LOCALE_STHOUSAND
    case 0x10: v = "3;0"; break;
    case 0x14: v = "£"; break;
    case 0x59: v = "en"; break;              // LOCALE_SISO639LANGNAME
    case 0x5A: v = "GB"; break;              // LOCALE_SISO3166CTRYNAME
    case 0x5C: v = "en-GB"; break;           // LOCALE_SNAME
    case 0x20000001: return buf && cap >= 2 ? (w32(buf, 1252), 2) : 2;   // LOCALE_RETURN_NUMBER | IDEFAULTANSICODEPAGE
    default: v = ""; break;
    }
    auto w = utf8_to_utf16(v);
    if (!cap) return w.size() + 1;
    if (cap <= w.size()) { set_last_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
    put_wstr(buf, cap, w);
    return w.size() + 1;
}
FN(GetLocaleInfoW) { ret(c, locale_info((uint32_t)A(1), A(2), (uint32_t)A(3))); }
FN(GetLocaleInfoEx) { ret(c, locale_info((uint32_t)A(1), A(2), (uint32_t)A(3))); }
FN(FormatMessageW) {
    uint32_t flags = (uint32_t)A(0), id = (uint32_t)A(2);
    std::string msg = "Error " + std::to_string(id);
    auto w = utf8_to_utf16(msg);
    if (flags & 0x100) {   // FORMAT_MESSAGE_ALLOCATE_BUFFER: the buffer argument receives a pointer
        uint64_t p = heap_alloc((w.size() + 1) * 2, true);
        put_wstr(p, w.size() + 1, w);
        w64(A(4), p);
    } else if (A32(5) > w.size()) put_wstr(A(4), A32(5), w);
    else { ret(c, 0); return; }
    ret(c, w.size());
}
FN(FormatMessageA) {
    uint32_t flags = (uint32_t)A(0), id = (uint32_t)A(2);
    std::string msg = "Error " + std::to_string(id);
    if (flags & 0x100) { uint64_t p = heap_alloc(msg.size() + 1, true); put_str(p, msg.size() + 1, msg); w64(A(4), p); }
    else if (A32(5) > msg.size()) put_str(A(4), A32(5), msg);
    else { ret(c, 0); return; }
    ret(c, msg.size());
}

// ================================================================ exceptions and stack walking
// C++ exceptions aren't supported yet: a throw ends the game with a log line (the GameMaker runner throws
// only on errors it would show in a message box).
FN(RaiseException) {
    log("RaiseException(code %#x, flags %#x, %llu args) from %#llx: exceptions aren't supported yet", (uint32_t)A(0),
        (uint32_t)A(1), (unsigned long long)A32(2), (unsigned long long)m64(c->r[4]));
    if (A32(2) >= 2 && (uint32_t)A(0) == 0xE06D7363) log("  (a C++ throw: object %#llx, type info %#llx)", (unsigned long long)m64(A(3) + 8),
                                                        (unsigned long long)m64(A(3) + 16));
    fatal("unhandled exception");
}
FN(RtlUnwind) { fatal("RtlUnwind isn't supported"); }
FN(RtlUnwindEx) { fatal("RtlUnwindEx isn't supported"); }
FN(RtlCaptureContext) { std::memset((void*)(uintptr_t)A(0), 0, 1232); ret(c, 0); }
FN(RtlLookupFunctionEntry) {
    uint64_t pc = A(0);
    bool in = pc >= g_proc.image_base && pc < g_proc.image_base + g_proc.image_size;
    if (A(1)) w64(A(1), in ? g_proc.image_base : 0);
    ret(c, 0);   // no RUNTIME_FUNCTION: callers treat the frame as a leaf
}
FN(RtlVirtualUnwind) { ret(c, 0); }
FN(RtlCaptureStackBackTrace) { ret(c, 0); }

// ================================================================ registration
void register_kernel32() {
#define R(name) reg_import("kernel32.dll", #name, name)
    R(GetProcessHeap); R(HeapAlloc); R(HeapFree); R(HeapReAlloc); R(HeapSize); R(HeapValidate); R(HeapWalk); R(LocalFree);
    R(GlobalAlloc); R(GlobalLock); R(GlobalUnlock); R(GlobalFree); R(VirtualQuery);
    R(CloseHandle); R(WaitForSingleObject); R(WaitForSingleObjectEx); R(CreateEventW); R(CreateEventExW); R(CreateEventExA);
    R(SetEvent); R(ResetEvent); R(CreateSemaphoreExW); R(CreateWaitableTimerW); R(SetWaitableTimer);
    R(CreateThread); R(ResumeThread); R(GetExitCodeThread); R(ExitThread); R(FreeLibraryAndExitThread); R(SetThreadPriority); R(SetPriorityClass); R(SetProcessInformation); R(VirtualProtect);
    reg_import("api-ms-win-core-path-l1-1-0.dll", "PathCchCombine", PathCchCombine);
    R(GetCurrentThread); R(GetCurrentThreadId); R(GetCurrentProcess); R(GetCurrentProcessId); R(GetCurrentProcessorNumber);
    R(FlushProcessWriteBuffers); R(Sleep); R(SwitchToThread); R(ExitProcess); R(TerminateProcess); R(CreateProcessW);
    R(TlsAlloc); R(TlsFree); R(TlsSetValue); R(TlsGetValue); R(FlsAlloc); R(FlsFree); R(FlsSetValue); R(FlsGetValue);
    R(InitializeCriticalSection); R(InitializeCriticalSectionAndSpinCount); R(InitializeCriticalSectionEx);
    R(EnterCriticalSection); R(TryEnterCriticalSection); R(LeaveCriticalSection); R(DeleteCriticalSection);
    R(InitializeSRWLock); R(AcquireSRWLockExclusive); R(ReleaseSRWLockExclusive); R(InitializeConditionVariable);
    R(WakeConditionVariable); R(WakeAllConditionVariable); R(SleepConditionVariableSRW); R(SleepConditionVariableCS);
    R(InitOnceExecuteOnce); R(InitializeSListHead); R(InterlockedPushEntrySList); R(InterlockedFlushSList);
    R(CreateThreadpoolWork); R(SubmitThreadpoolWork); R(CloseThreadpoolWork); R(CreateThreadpoolTimer); R(SetThreadpoolTimer);
    R(WaitForThreadpoolTimerCallbacks); R(CloseThreadpoolTimer); R(CreateThreadpoolWait); R(SetThreadpoolWait);
    R(CloseThreadpoolWait); R(FreeLibraryWhenCallbackReturns);
    R(QueryPerformanceCounter); R(QueryPerformanceFrequency); R(GetTickCount64); R(GetSystemTimeAsFileTime);
    R(FileTimeToSystemTime); R(SystemTimeToTzSpecificLocalTime); R(GetTimeZoneInformation); R(GetDateFormatW); R(GetTimeFormatW);
    R(GetLastError); R(SetLastError); R(SetErrorMode); R(IsDebuggerPresent); R(DebugBreak); R(OutputDebugStringA);
    R(OutputDebugStringW); R(IsProcessorFeaturePresent); R(GetSystemInfo); R(GetNativeSystemInfo); R(GlobalMemoryStatusEx);
    R(K32GetProcessMemoryInfo); R(GetVersion); R(GetVersionExW); R(VerSetConditionMask); R(VerifyVersionInfoW);
    R(EncodePointer); R(DecodePointer); R(SetUnhandledExceptionFilter); R(UnhandledExceptionFilter); R(SetConsoleCtrlHandler);
    R(GetStartupInfoW); R(GetCommandLineW); R(GetCommandLineA); R(GetEnvironmentStringsW); R(FreeEnvironmentStringsW);
    R(GetEnvironmentVariableA); R(SetEnvironmentVariableA); R(SetEnvironmentVariableW); R(ExpandEnvironmentStringsW);
    R(LoadLibraryA); R(LoadLibraryW); R(LoadLibraryExW); R(LoadLibraryExA); R(FreeLibrary); R(GetModuleHandleW); R(GetModuleHandleExW);
    R(GetProcAddress); R(GetModuleFileNameW); R(RtlPcToFileHeader);
    R(GetStdHandle); R(SetStdHandle); R(CreateFileW); R(ReadFile); R(WriteFile); R(WriteConsoleW); R(ReadConsoleW);
    R(GetConsoleMode); R(GetConsoleOutputCP); R(GetConsoleWindow); R(PeekNamedPipe); R(SetFilePointer); R(SetFilePointerEx);
    R(GetFileSize); R(GetFileSizeEx); R(GetFileType); R(FlushFileBuffers); R(SetEndOfFile); R(GetFileInformationByHandle);
    R(GetFileInformationByHandleEx); R(SetFileInformationByHandle); R(GetFinalPathNameByHandleW); R(DeleteFileW);
    R(MoveFileExW); R(MoveFileA); R(CreateDirectoryW); R(CreateDirectoryA); R(RemoveDirectoryW); R(CreateSymbolicLinkW);
    R(GetFileAttributesW); R(GetFileAttributesExW); R(SetFileAttributesW); R(GetDriveTypeW); R(FindFirstFileW);
    R(FindFirstFileExW); R(FindNextFileW); R(FindClose); R(GetFullPathNameW); R(GetCurrentDirectoryW); R(GetCurrentDirectoryA);
    R(SetCurrentDirectoryW); R(SetCurrentDirectoryA); R(GetTempPathW); R(GetTempPathA); R(CreateFileMappingW); R(MapViewOfFile);
    R(GetACP); R(GetOEMCP); R(IsValidCodePage); R(GetCPInfo); R(MultiByteToWideChar); R(WideCharToMultiByte); R(lstrlenA);
    R(LCMapStringW); R(LCMapStringEx); R(CompareStringW); R(CompareStringEx); R(GetStringTypeW); R(GetUserDefaultLCID);
    R(IsValidLocale); R(EnumSystemLocalesW); R(GetLocaleInfoW); R(GetLocaleInfoEx); R(FormatMessageW); R(FormatMessageA);
    R(RaiseException); R(RtlUnwind); R(RtlUnwindEx); R(RtlCaptureContext); R(RtlLookupFunctionEntry); R(RtlVirtualUnwind);
    R(RtlCaptureStackBackTrace);
#undef R
}

} // namespace k64
