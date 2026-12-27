// PocketKiln 64-bit runtime - KERNEL32 (and the few ntdll Rtl* functions it forwards to): memory, files,
// threads and synchronisation, time, locale and strings, as the game and its statically linked C
// runtime use them.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <algorithm>
#include <cerrno>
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
// (a pointer that isn't a block's start is refused, as Windows' heap does: Unity 2019 frees its command line's array one
// entry in)
static void heap_free(uint64_t a) { if (a && !(a & 15)) std::free((void*)(uintptr_t)(a - 16)); }
uint64_t local_alloc(uint64_t size, bool zero) { return heap_alloc(size, zero); }   // for blocks freed with LocalFree / HeapFree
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

static bool vquery(uint64_t a, uint64_t mbi);
static std::mutex g_views_mu;
static std::map<uint64_t, uint64_t> g_views;     // MapViewOfFile: address -> length
FN(VirtualQuery) {
    // MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
    uint64_t a = A(0), mbi = A(1);
    if (!mbi || A(2) < 48) { ret(c, 0); return; }
    if (vquery(a, mbi)) { ret(c, 48); return; }
    std::memset((void*)(uintptr_t)mbi, 0, 48);
    uint64_t base = a & ~4095ull;
    uint64_t guard, lo, hi;
    if (stack_region_at(a, &guard, &lo, &hi)) {
        // a thread's stack: committed up to its top, with a guard page below
        bool in_guard = a < lo;
        w64(mbi, base);
        w64(mbi + 8, guard);
        w32(mbi + 16, 0x04);
        w64(mbi + 24, in_guard ? lo - base : hi - base);
        w32(mbi + 32, 0x1000);
        w32(mbi + 36, in_guard ? 0x104 : 0x04);    // PAGE_READWRITE | PAGE_GUARD
        w32(mbi + 40, 0x20000);
        ret(c, 48);
        return;
    }
    if (!game_module_at(a) && msync((void*)(uintptr_t)base, 4096, MS_ASYNC) != 0 && errno == ENOMEM) {
        // nothing there
        w64(mbi, base);
        w64(mbi + 24, 4096);
        w32(mbi + 32, 0x10000);      // MEM_FREE
        w32(mbi + 36, 0x01);         // PAGE_NOACCESS
        ret(c, 48);
        return;
    }
    uint64_t alloc_base = base;
    uint64_t mod = game_module_at(a);
    if (mod) alloc_base = mod;
    w64(mbi, base);
    w64(mbi + 8, alloc_base);
    w32(mbi + 16, 0x04);
    w64(mbi + 24, 4096);
    w32(mbi + 32, 0x1000);       // MEM_COMMIT
    w32(mbi + 36, 0x04);         // PAGE_READWRITE
    w32(mbi + 40, mod ? 0x1000000 : 0x20000);   // MEM_IMAGE / MEM_PRIVATE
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
struct TimerObj : EventObj { std::atomic<uint32_t> set_no{0}; };   // set_no: which SetWaitableTimer it follows
struct MappingObj : KObject { int fd = -1; uint64_t size = 0; };
struct FindObj : KObject {
    std::vector<std::string> names;
    std::vector<bool> dirs;
    std::vector<uint64_t> sizes;
    size_t pos = 0;
};

// running threads by id, for handles made from inside a thread or from its id (they end with it, as the first one does)
static std::mutex g_tobj_mu;
static std::unordered_map<uint32_t, ThreadObj*> g_tobj;
static ThreadObj* thread_object(uint32_t tid) {   // with a reference for the caller's new handle
    std::lock_guard<std::mutex> lk(g_tobj_mu);
    auto it = g_tobj.find(tid);
    if (it == g_tobj.end()) return nullptr;
    it->second->refs++;
    return it->second;
}
void thread_finished(ThreadObj* obj, uint32_t code) {
    if (!obj) return;
    { std::lock_guard<std::mutex> lk(g_tobj_mu); g_tobj.erase(current_tid()); }
    { std::lock_guard<std::mutex> lk(obj->mu); obj->done = true; obj->code = code; }
    obj->cv.notify_all();
    if (--obj->refs == 0) delete obj;
}
void thread_wait_resume(ThreadObj* obj) {
    if (!obj) return;
    { std::lock_guard<std::mutex> lk(g_tobj_mu); g_tobj[current_tid()] = obj; }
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
// (attributes, name, flags, access): flag 1 = manual reset; 2 = high resolution, which changes nothing here
FN(CreateWaitableTimerExW) { auto* t = new TimerObj; t->manual = A32(2) & 1; ret(c, handle_new(t)); }
FN(SetWaitableTimer) {
    auto* t = handle_as<TimerObj>(A(0));
    if (!t) { ret(c, 0); return; }
    int64_t due = (int64_t)m64(A(1));    // 100 ns units; negative = relative
    int64_t us = due < 0 ? -due / 10 : 0;
    const int64_t period = (int32_t)A(2);   // ms: goes off again and again (FMOD's mixer)
    t->reset();
    t->refs++;
    const uint32_t no = ++t->set_no;
    std::thread([t, us, period, no] {
        auto at = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
        for (;;) {
            std::this_thread::sleep_until(at);
            if (t->set_no.load() != no || t->refs.load() <= 1) break;   // set anew, cancelled, or closed
            t->set();
            if (period <= 0) break;
            at = std::max(at + std::chrono::milliseconds(period), std::chrono::steady_clock::now() - std::chrono::milliseconds(20));
        }
        if (--t->refs == 0) delete t;
    }).detach();
    ret(c, 1);
}
FN(CancelWaitableTimer) { if (auto* t = handle_as<TimerObj>(A(0))) ++t->set_no; ret(c, 1); }
// the same, with wake context and tolerable delay (ignored)
FN(SetWaitableTimerEx) { SetWaitableTimer(c); }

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
static uint32_t tid_of_handle(uint64_t h);
FN(ResumeThread) {
    auto* t = handle_as<ThreadObj>(A(0));
    if (t) {
        bool was;
        { std::lock_guard<std::mutex> lk(t->mu); was = t->suspended; t->suspended = false; }
        if (was) { t->cv.notify_all(); ret(c, 1); return; }    // created suspended: it starts now
    }
    uint32_t tid = tid_of_handle(A(0));
    int prev = tid ? thread_resume(tid) : -1;
    ret(c, prev < 0 ? (t ? 0 : ~0ull) : (uint64_t)prev);
}
FN(GetExitCodeThread) {
    auto* t = handle_as<ThreadObj>(A(0));
    if (!t) { ret(c, 0); return; }
    std::lock_guard<std::mutex> lk(t->mu);
    w32(A(1), t->done ? t->code : 259);
    ret(c, 1);
}
FN(ExitThread) { exit_current_thread((uint32_t)A32(0)); }
FN(FreeLibraryAndExitThread) { exit_current_thread((uint32_t)A32(1)); }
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
FN(ExitProcess) { log("ExitProcess(%llu) from %#llx", (unsigned long long)A32(0), (unsigned long long)m64(c->r[4])); std::_Exit((int)A32(0)); }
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
// The two-step form: Begin says whether this caller must run the initialisation (state 1 = running, owned by it) or it's
// done already; Complete records the result (or, with INIT_ONCE_INIT_FAILED, lets the next caller try again).
static std::condition_variable_any g_once_cv;
FN(InitOnceBeginInitialize) {
    uint64_t once = A(0), pending = A(2), ctx = A(3);
    uint32_t flags = (uint32_t)A(1);   // 1 INIT_ONCE_CHECK_ONLY, 2 INIT_ONCE_ASYNC (not supported: run as synchronous)
    std::unique_lock<std::recursive_mutex> lk(g_once_mu);
    while (true) {
        uint64_t st = m64(once);
        if ((st & 3) == 2) {
            if (pending) w32(pending, 0);
            if (ctx) w64(ctx, st & ~3ull);
            ret(c, 1);
            return;
        }
        if (flags & 1) { set_last_error(ERROR_INVALID_PARAMETER); ret(c, 0); return; }   // not done, and only asked
        if ((st & 3) == 0) {
            w64(once, 1);
            if (pending) w32(pending, 1);
            ret(c, 1);
            return;
        }
        g_once_cv.wait(lk);   // another thread is running it
    }
}
FN(InitOnceComplete) {
    uint64_t once = A(0), ctx = A(2);
    uint32_t flags = (uint32_t)A(1);   // 4 INIT_ONCE_INIT_FAILED
    {
        std::lock_guard<std::recursive_mutex> lk(g_once_mu);
        w64(once, (flags & 4) ? 0 : ((ctx & ~3ull) | 2));
    }
    g_once_cv.notify_all();
    ret(c, 1);
}

// WaitOnAddress: sleep while the value at an address still equals the caller's copy, until a WakeByAddress on that
// address (or the timeout). Waiters and wakers meet in one of 64 buckets by address; a wake wakes the whole bucket, and
// callers check the value again (Windows allows such early wakes).
struct AddrWaitBucket { std::mutex mu; std::condition_variable cv; };
static AddrWaitBucket g_addr_wait[64];
static AddrWaitBucket& addr_bucket(uint64_t a) { return g_addr_wait[(a >> 3) * 0x9E3779B97F4A7C15ull >> 58]; }
static bool addr_same(uint64_t a, uint64_t cmp, uint64_t size) {
    switch (size) {
    case 1: return m8(a) == m8(cmp);
    case 2: return m16(a) == m16(cmp);
    case 4: return m32(a) == m32(cmp);
    default: return m64(a) == m64(cmp);
    }
}
FN(WaitOnAddress) {
    uint64_t a = A(0), cmp = A(1), size = A(2);
    uint32_t ms = (uint32_t)A(3);
    AddrWaitBucket& b = addr_bucket(a);
    std::unique_lock<std::mutex> lk(b.mu);
    if (!addr_same(a, cmp, size)) { ret(c, 1); return; }
    if (ms == 0xFFFFFFFFu) { b.cv.wait(lk); ret(c, 1); return; }
    if (b.cv.wait_for(lk, std::chrono::milliseconds(ms)) == std::cv_status::timeout && addr_same(a, cmp, size)) {
        set_last_error(1460);   // ERROR_TIMEOUT
        ret(c, 0);
        return;
    }
    ret(c, 1);
}
static void addr_wake(uint64_t a) {
    AddrWaitBucket& b = addr_bucket(a);
    { std::lock_guard<std::mutex> lk(b.mu); }
    b.cv.notify_all();
}
FN(WakeByAddressSingle) { addr_wake(A(0)); ret(c, 0); }
FN(WakeByAddressAll) { addr_wake(A(0)); ret(c, 0); }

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
    if (n < 4) n = 4;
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
std::string vr_game_args();   // k64_openvr.cpp
static std::string command_line() { return "\"" + std::string(GAME_ROOT) + "\\" + g_proc.exe_rel + "\"" + vr_game_args(); }
FN(GetCommandLineW) {
    if (!g_cmdline_w) {
        auto w = utf8_to_utf16(command_line());
        g_cmdline_w = heap_alloc((w.size() + 1) * 2, true);
        put_wstr(g_cmdline_w, w.size() + 1, w);
    }
    ret(c, g_cmdline_w);
}
FN(GetCommandLineA) {
    if (!g_cmdline_a) {
        std::string s = command_line();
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
    if (uint64_t g = game_module(n)) return g;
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
// VR games' optional helpers (mixed-reality capture, haptic vests, a room acoustics effect): there, and doing nothing. A
// missing one throws an exception each frame it's asked for.
static bool vr_empty_dll(const std::string& n) {
    return g_vr && (n == "liv_mr.dll" || n == "haptic_library.dll" || n == "hardlight.dll" || n == "audiopluginresonanceaudio.dll" ||
                    n == "audiopluginoculusspatializer.dll");
}
// DLLs the game may load that have nothing here: LoadLibrary fails for them, as it would without the DLL
static bool known_dll(const std::string& n) {
    if (n == "openvr_api.dll") return g_vr;
    if (vr_empty_dll(n)) return true;
    static const char* const known[] = {"kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
        "shell32.dll", "ole32.dll", "oleaut32.dll", "d3d11.dll", "dxgi.dll", "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll",
        "winmm.dll", "ws2_32.dll", "wininet.dll", "dwmapi.dll", "imm32.dll", "version.dll", "comctl32.dll", "comdlg32.dll",
        "mfplat.dll", "mfreadwrite.dll", "propsys.dll", "iphlpapi.dll", "rpcrt4.dll", "dbghelp.dll", "gdiplus.dll", "shcore.dll",
        "d3dcompiler_47.dll", "steam_api64.dll", "steamworks_x64.dll", "uxtheme.dll", "powrprof.dll", "setupapi.dll", "hid.dll",
        "dinput8.dll", "xaudio2_9.dll", "dsound.dll", "msvcrt.dll", "api-ms-win-core-synch-l1-2-0.dll", "api-ms-win-core-fibers-l1-1-1.dll",
        "api-ms-win-core-localization-l1-2-1.dll", "api-ms-win-appmodel-runtime-l1-1-2.dll",
        "bcrypt.dll", "crypt32.dll", "winhttp.dll", "opengl32.dll", "libcef.dll", "kernel32", "user32"};
    for (auto* k : known) if (n == k) return true;
    return n.rfind("api-ms-win-", 0) == 0 || n.rfind("ext-ms-win-", 0) == 0;
}
static uint64_t load_library(const std::string& name) {
    std::string n = lower(name);
    size_t slash = n.find_last_of("\\/");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    if (n.find('.') == std::string::npos) n += ".dll";
    if (n == lower(g_proc.exe_name)) return g_proc.image_base;
    // one of the game's own DLLs, recompiled with it
    if (uint64_t g = game_module_load(n)) return g;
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
    if (uint64_t g = game_module(n)) { ret(c, g); return; }
    if (!known_dll(lower(n.find('.') == std::string::npos ? n + ".dll" : n)) && lower(n) != lower(g_proc.exe_name)) set_last_error(ERROR_MOD_NOT_FOUND);
    ret(c, known_dll(lower(n.find('.') == std::string::npos ? n + ".dll" : n)) || lower(n) == lower(g_proc.exe_name) ? module_for(n) : 0);
}
FN(GetModuleHandleA) {
    if (!A(0)) { ret(c, g_proc.image_base); return; }
    std::string n = gstr(A(0));
    if (uint64_t g = game_module(n)) { ret(c, g); return; }
    bool ok = known_dll(lower(n.find('.') == std::string::npos ? n + ".dll" : n)) || lower(n) == lower(g_proc.exe_name);
    if (!ok) set_last_error(ERROR_MOD_NOT_FOUND);
    ret(c, ok ? module_for(n) : 0);
}
FN(GetModuleHandleExW) {
    uint64_t flags = A32(0), out = A(2);
    uint64_t h = g_proc.image_base;
    if (flags & 4) {              // GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
        h = game_module_at(A(1));
        if (!h) { if (out) w64(out, 0); set_last_error(ERROR_MOD_NOT_FOUND); ret(c, 0); return; }
    } else if (A(1)) {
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
    if (game_module_at(h) == h && h) {
        uint64_t a = game_module_export(h, name);
        if (!a) set_last_error(ERROR_PROC_NOT_FOUND);
        ret(c, a);
        return;
    }
    std::string dll = h == g_proc.image_base ? lower(g_proc.exe_name) : module_name(h);
    HostFn fn = dll.empty() ? nullptr : find_import(dll, name);
    if (!fn && dll.rfind("api-ms-win-", 0) == 0) fn = find_import("kernel32.dll", name);
    bool stub = false;
    if (!fn && dll == "steam_api64.dll" && (game_module("unityplayer.dll") || game_module("ucrtbase.dll"))) {
        // Steamworks.NET / UE4 asks for each function as it's first called: every one is there (see k64_winmore.cpp)
        fn = steam_api_function(name);
        if (!fn && name.rfind("Steam", 0) == 0) { fn = [](K64* c) { ret(c, 0); }; stub = true; }
    }
    if (!fn && vr_empty_dll(dll)) fn = [](K64* c) { ret(c, 0); };
    if (!fn && dll == "libcef.dll" && name.rfind("cef_", 0) == 0) {
        if (name == "cef_api_hash") {
            fn = [](K64* c) {
                static uint64_t empty = 0;
                if (!empty) { empty = vmalloc(8); w8(empty, 0); }
                ret(c, empty);
            };
        } else {
            fn = [](K64* c) { ret(c, 0); };
        }
        stub = true;
    }
    if (!fn) {
        set_last_error(ERROR_PROC_NOT_FOUND);
        ret(c, 0);
        return;
    }
    std::lock_guard<std::mutex> lk(g_proc_mu);
    auto& t = g_proc_thunks[dll + "!" + name];
    if (!t) t = make_thunk(dll + "!" + name + (stub ? " (missing)" : ""), fn);
    ret(c, t);
}
static std::string module_path(uint64_t h) {
    if (!h || h == g_proc.image_base) return std::string(GAME_ROOT) + "\\" + g_proc.exe_rel;
    std::string f = game_module_file(h);
    if (!f.empty()) {
        for (auto& ch : f) if (ch == '/') ch = '\\';
        return std::string(GAME_ROOT) + "\\" + f;
    }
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
    uint64_t base = game_module_at(pc);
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

// What happens to files in a game's save folders (any path with "save" in it): writes, renames, deletes, folder
// searches, so a log shows whether a save was written and found again. The first 300.
static void file_trace(const char* what, const std::string& path, const std::string& path2, bool ok, uint64_t extra = 0) {
    std::string l = path + "|" + path2;
    for (auto& ch : l) ch = (char)std::tolower((unsigned char)ch);
    if (l.find("save") == std::string::npos) return;
    static std::atomic<int> n{0};
    if (n++ >= 300) return;
    log("file: %s %s%s%s -> %s%s", what, path.c_str(), path2.empty() ? "" : " to ", path2.c_str(), ok ? "ok" : "failed",
        extra ? (" (" + std::to_string(extra) + ")").c_str() : "");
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
FN(CreateFileW) {
    std::string name = gwstr8(A(0));
    uint32_t access = (uint32_t)A(1), disp = (uint32_t)A(4);
    uint64_t h = open_file(name, access, disp, (uint32_t)A(5));
    if (access & (0x40000000u | 0x10000000u)) file_trace("open for writing", name, "", h != INVALID_HANDLE, disp);
    ret(c, h);
}
static FileObj* fobj(uint64_t h) { return handle_as<FileObj>(h); }
FN(ReadFile) {
    FileObj* f = fobj(A(0));
    uint64_t ov = A(4);
    uint64_t n = 0;
    bool ok = false;
    if (f && f->fd >= 0) {
        ssize_t r;
        if (ov) {
            off_t off = (off_t)(((uint64_t)m32(ov + 0x14) << 32) | m32(ov + 0x10));
            r = ::pread(f->fd, (void*)(uintptr_t)A(1), (uint32_t)A(2), off);
        } else {
            r = ::read(f->fd, (void*)(uintptr_t)A(1), (uint32_t)A(2));
        }
        ok = r >= 0;
        n = ok ? (uint64_t)r : 0;
        if (ov && ok) {
            w64(ov + 0x00, 0);
            w64(ov + 0x08, n);
            if (uint64_t ev = m64(ov + 0x18)) event_set(ev);
        }
    }
    if (A(3)) w32(A(3), (uint32_t)n);
    if (!ok) set_last_error(ERROR_INVALID_HANDLE);
    ret(c, ok);
}
FN(WriteFile) {
    FileObj* f = fobj(A(0));
    uint32_t len = (uint32_t)A(2);
    uint64_t ov = A(4);
    uint64_t n = 0;
    bool ok = false;
    if (f && f->std_kind >= 2) {
        std::string s((const char*)(uintptr_t)A(1), len);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (!s.empty()) log("game: %s", s.c_str());
        n = len;
        ok = true;
    } else if (f && f->fd >= 0) {
        ssize_t r;
        if (ov) {
            off_t off = (off_t)(((uint64_t)m32(ov + 0x14) << 32) | m32(ov + 0x10));
            r = ::pwrite(f->fd, (const void*)(uintptr_t)A(1), len, off);
        } else {
            r = ::write(f->fd, (const void*)(uintptr_t)A(1), len);
        }
        ok = r >= 0;
        n = ok ? (uint64_t)r : 0;
        if (ov && ok) {
            w64(ov + 0x00, 0);
            w64(ov + 0x08, n);
            if (uint64_t ev = m64(ov + 0x18)) event_set(ev);
        }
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
    file_trace("delete", gwstr8(A(0)), "", ok);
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
FN(MoveFileExW) {
    bool ok = move_file(gwstr8(A(0)), gwstr8(A(1)), A32(2) & 1);
    file_trace("move", gwstr8(A(0)), gwstr8(A(1)), ok);
    ret(c, ok);
}
FN(MoveFileA) { ret(c, move_file(gstr(A(0)), gstr(A(1)), false)); }
static bool make_dir(const std::string& name) {
    std::string hp = host_path(name, true);
    struct stat st;
    if (stat(hp.c_str(), &st) == 0 || !host_path(name).empty()) { set_last_error(ERROR_ALREADY_EXISTS); return false; }
    if (::mkdir(hp.c_str(), 0755) != 0) { set_last_error(errno_to_win(errno)); return false; }
    return true;
}
FN(CreateDirectoryW) { bool ok = make_dir(gwstr8(A(0))); file_trace("make folder", gwstr8(A(0)), "", ok); ret(c, ok); }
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
static uint64_t find_traced(const std::string& pat, uint64_t fd) {
    uint64_t h = find_first(pat, fd);
    auto* f = h == INVALID_HANDLE ? nullptr : handle_as<FindObj>(h);
    file_trace("search", pat, "", h != INVALID_HANDLE, f ? f->names.size() : 0);
    return h;
}
FN(FindFirstFileW) { ret(c, find_traced(gwstr8(A(0)), A(1))); }
FN(FindFirstFileExW) { ret(c, find_traced(gwstr8(A(0)), A(2))); }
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
FN(CreateFileMappingA) { CreateFileMappingW(c); }
FN(GetUserPreferredUILanguages) {
    // (dwFlags, pulNumLanguages, pwszLanguagesBuffer, pcchLanguagesBuffer)
    uint64_t pnum = A(1), buf = A(2), plen = A(3);
    static const uint16_t en[] = {'e','n','-','U','S',0,0};
    if (pnum) w32(pnum, 1);
    if (!buf || !plen || m32(plen) < 7) {
        if (plen) w32(plen, 7);
        ret(c, buf ? 0 : 1);
        return;
    }
    std::memcpy((void*)(uintptr_t)buf, en, sizeof(en));
    w32(plen, 7);
    ret(c, 1);
}
FN(MapViewOfFile) {
    auto* m = handle_as<MappingObj>(A(0));
    if (!m) { ret(c, 0); return; }
    uint64_t off = (A32(2) << 32) | (uint32_t)A32(3), len = A(4) ? A(4) : m->size - off;
    void* p = m->fd >= 0 ? mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, m->fd, (off_t)off)
                         : mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) { std::lock_guard<std::mutex> lk(g_views_mu); g_views[(uint64_t)p] = len; }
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
FN(GetLocaleInfoA) {
    char wide[512] = {};
    int n = locale_info((uint32_t)A(1), (uint64_t)(uintptr_t)wide, 256);
    if (A32(1) & 0x20000000) {   // LOCALE_RETURN_NUMBER: the same four bytes either way
        if (A32(3) >= 4) std::memcpy((void*)(uintptr_t)A(2), wide, 4);
        ret(c, 4);
        return;
    }
    const int room = (int)A32(3);
    if (n > 0 && room && room < n) { ret(c, 0); return; }
    for (int k = 0; room && k < n; ++k) w8(A(2) + k, wide[2 * k + 1] ? '?' : (uint8_t)wide[2 * k]);
    ret(c, n);
}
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

// ================================================================ stack walking (exceptions: k64_seh.cpp)
FN(RtlCaptureStackBackTrace) { ret(c, 0); }


// ================================================================ more of KERNEL32 (Unity's player, IL2CPP and baselib)
// Virtual memory: reservations are inaccessible until committed, as on Windows; committing makes pages readable and
// writable, and decommitting gives them back zeroed. Each region keeps which of its pages are committed.
struct VRegion { uint64_t base, size; std::vector<uint8_t> committed; };
static std::mutex g_vm_mu;
static std::map<uint64_t, VRegion> g_vregions;
static constexpr uint64_t VPAGE = 4096;
static VRegion* vregion_at(uint64_t a) {
    auto it = g_vregions.upper_bound(a);
    if (it == g_vregions.begin()) return nullptr;
    --it;
    return a < it->first + it->second.size ? &it->second : nullptr;
}
static uint64_t vreserve(uint64_t want, uint64_t size) {
    void* p;
    if (want) {
        p = mmap((void*)(uintptr_t)want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED || (uint64_t)p != want) { if (p != MAP_FAILED) munmap(p, size); return 0; }
    } else {
        // 64 KB aligned, as Windows gives reservations
        p = mmap(nullptr, size + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return 0;
        uint64_t a = ((uint64_t)p + 0xFFFF) & ~0xFFFFull;
        if (a > (uint64_t)p) munmap(p, a - (uint64_t)p);
        uint64_t end = (uint64_t)p + size + 0x10000;
        if (end > a + size) munmap((void*)(uintptr_t)(a + size), end - (a + size));
        p = (void*)(uintptr_t)a;
    }
    VRegion r{(uint64_t)p, size, std::vector<uint8_t>(size / VPAGE, 0)};
    g_vregions[r.base] = std::move(r);
    return (uint64_t)p;
}
static bool vcommit(VRegion* r, uint64_t a, uint64_t size) {
    uint64_t lo = a & ~(VPAGE - 1), hi = (a + size + VPAGE - 1) & ~(VPAGE - 1);
    if (lo < r->base || hi > r->base + r->size) return false;
    // (on a phone with 16 KB pages the protection covers whole host pages: a neighbouring 4 KB page Windows would
    // keep reserved becomes usable too, which no game notices)
    static const uint64_t hp = (uint64_t)getpagesize();
    uint64_t hlo = lo & ~(hp - 1), hhi = (hi + hp - 1) & ~(hp - 1);
    if (mprotect((void*)(uintptr_t)hlo, hhi - hlo, PROT_READ | PROT_WRITE) != 0) return false;
    for (uint64_t p = lo; p < hi; p += VPAGE) r->committed[(p - r->base) / VPAGE] = 1;
    return true;
}
FN(VirtualAlloc) {
    uint64_t addr = A(0), size = A(1);
    uint32_t type = (uint32_t)A(2);
    std::lock_guard<std::mutex> lk(g_vm_mu);
    if (!size) { set_last_error(ERROR_INVALID_PARAMETER); ret(c, 0); return; }
    if (type & 0x80000) { ret(c, addr); return; }    // MEM_RESET: the contents may be dropped; keeping them is fine
    if (type & 0x2000) {                              // MEM_RESERVE (and maybe MEM_COMMIT with it)
        uint64_t base = addr & ~0xFFFFull;
        uint64_t sz = ((addr + size + VPAGE - 1) & ~(VPAGE - 1)) - (addr ? base : 0);
        if (!addr) sz = (size + VPAGE - 1) & ~(VPAGE - 1);
        uint64_t p = vreserve(base, sz);
        if (!p) { set_last_error(8); ret(c, 0); return; }   // ERROR_NOT_ENOUGH_MEMORY
        if (type & 0x1000) vcommit(&g_vregions[p], p, sz);
        ret(c, addr ? addr : p);
        return;
    }
    if (type & 0x1000) {                              // MEM_COMMIT alone: in a reservation, or a fresh one
        if (!addr) {
            uint64_t sz = (size + VPAGE - 1) & ~(VPAGE - 1);
            uint64_t p = vreserve(0, sz);
            if (!p) { set_last_error(8); ret(c, 0); return; }
            vcommit(&g_vregions[p], p, sz);
            ret(c, p);
            return;
        }
        VRegion* r = vregion_at(addr);
        if (!r || !vcommit(r, addr, size)) { set_last_error(487); ret(c, 0); return; }   // ERROR_INVALID_ADDRESS
        ret(c, addr & ~(VPAGE - 1));
        return;
    }
    set_last_error(ERROR_INVALID_PARAMETER);
    ret(c, 0);
}
FN(VirtualFree) {
    uint64_t addr = A(0), size = A(1);
    uint32_t type = (uint32_t)A(2);
    std::lock_guard<std::mutex> lk(g_vm_mu);
    VRegion* r = vregion_at(addr);
    if (!r) { set_last_error(487); ret(c, 0); return; }
    if (type & 0x8000) {                              // MEM_RELEASE: the whole reservation
        if (addr != r->base) { set_last_error(ERROR_INVALID_PARAMETER); ret(c, 0); return; }
        munmap((void*)(uintptr_t)r->base, r->size);
        g_vregions.erase(r->base);
        ret(c, 1);
        return;
    }
    if (type & 0x4000) {                              // MEM_DECOMMIT: back to reserved, and zeroed when committed again
        uint64_t lo = addr & ~(VPAGE - 1);
        uint64_t hi = size ? (addr + size + VPAGE - 1) & ~(VPAGE - 1) : r->base + r->size;
        hi = std::min(hi, r->base + r->size);
        // whole host pages are given back; 4 KB pages sharing a host page with others stay mapped, zeroed (16 KB pages)
        static const uint64_t hp = (uint64_t)getpagesize();
        uint64_t hlo = (lo + hp - 1) & ~(hp - 1), hhi = hi & ~(hp - 1);
        if (hhi > hlo) mmap((void*)(uintptr_t)hlo, hhi - hlo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        for (uint64_t p = lo; p < hi; p += VPAGE) {
            if ((p < hlo || p >= hhi) && r->committed[(p - r->base) / VPAGE]) memset((void*)(uintptr_t)p, 0, VPAGE);
            r->committed[(p - r->base) / VPAGE] = 0;
        }
        ret(c, 1);
        return;
    }
    set_last_error(ERROR_INVALID_PARAMETER);
    ret(c, 0);
}
// a VirtualAlloc region, for VirtualQuery: false if [a] isn't in one
static bool vquery(uint64_t a, uint64_t mbi) {
    std::lock_guard<std::mutex> lk(g_vm_mu);
    VRegion* r = vregion_at(a);
    if (!r) return false;
    uint64_t page = (a & ~(VPAGE - 1));
    size_t k = (page - r->base) / VPAGE, e = k;
    uint8_t st = r->committed[k];
    while (e < r->committed.size() && r->committed[e] == st) e++;
    std::memset((void*)(uintptr_t)mbi, 0, 48);
    w64(mbi, page);
    w64(mbi + 8, r->base);
    w32(mbi + 16, 0x04);
    w64(mbi + 24, (e - k) * VPAGE);
    w32(mbi + 32, st ? 0x1000 : 0x2000);      // MEM_COMMIT / MEM_RESERVE
    w32(mbi + 36, st ? 0x04 : 0);
    w32(mbi + 40, 0x20000);                   // MEM_PRIVATE
    return true;
}

// WaitForMultipleObjects: polls the objects (a wait of 0 takes an auto-reset event or a semaphore count, as a
// satisfied wait would)
static uint32_t wait_many(uint32_t n, uint64_t handles, bool all, uint32_t ms) {
    auto start = std::chrono::steady_clock::now();
    std::vector<bool> got(n, false);
    for (int spin = 0;; ++spin) {
        size_t have = 0;
        for (uint32_t k = 0; k < n; ++k) {
            if (got[k]) { have++; continue; }
            KObject* o = object_for(m64(handles + 8 * k));
            if (!o) { set_last_error(ERROR_INVALID_HANDLE); return 0xFFFFFFFFu; }
            if (o->wait(0)) {
                if (!all) return k;
                got[k] = true;
                have++;
            }
        }
        if (all && have == n) return 0;
        if (ms != 0xFFFFFFFFu && std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(ms)) return 0x102;
        if (spin < 50) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(spin < 200 ? 100 : 1000));
    }
}
FN(WaitForMultipleObjects) { ret(c, wait_many((uint32_t)A(0), A(1), A32(2), (uint32_t)A(3))); }
FN(WaitForMultipleObjectsEx) { ret(c, wait_many((uint32_t)A(0), A(1), A32(2), (uint32_t)A(3))); }
FN(CreateEventA) { ret(c, new_event(A32(1), A32(2))); }
FN(OpenEventA) { set_last_error(ERROR_FILE_NOT_FOUND); ret(c, 0); }
// mutexes: owned by one thread at a time, recursively; only the owner may release
struct MutexObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    uint32_t owner = 0;
    int count = 0;
    bool wait(uint32_t ms) override {
        uint32_t me = current_tid();
        std::unique_lock<std::mutex> lk(mu);
        if (owner == me) { count++; return true; }
        auto pred = [&] { return owner == 0; };
        bool ok = ms == 0xFFFFFFFFu ? (cv.wait(lk, pred), true) : cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
        if (ok) { owner = me; count = 1; }
        return ok;
    }
    bool release() {
        std::lock_guard<std::mutex> lk(mu);
        if (owner != current_tid()) return false;
        if (--count == 0) { owner = 0; cv.notify_one(); }
        return true;
    }
};
static std::mutex g_named_mu;
static std::map<std::string, uint64_t> g_named;     // named mutexes: the first handle made for each name
static uint64_t new_mutex(bool own, const std::string& name) {
    std::lock_guard<std::mutex> lk(g_named_mu);
    if (!name.empty()) {
        auto it = g_named.find(name);
        if (it != g_named.end()) {
            if (KObject* o = handle_get(it->second)) {
                o->refs++;
                set_last_error(ERROR_ALREADY_EXISTS);
                return handle_new(o);
            }
        }
    }
    auto* m = new MutexObj;
    if (own) m->wait(0xFFFFFFFFu);
    uint64_t h = handle_new(m);
    if (!name.empty()) g_named[name] = h;
    set_last_error(0);
    return h;
}
FN(CreateMutexA) { ret(c, new_mutex(A32(1), gstr(A(2)))); }
FN(CreateMutexW) { ret(c, new_mutex(A32(1), gwstr8(A(2)))); }
FN(CreateMutexExW) { ret(c, new_mutex(A32(2) & 1, gwstr8(A(1)))); }   // CREATE_MUTEX_INITIAL_OWNER
FN(ReleaseMutex) {
    auto* m = handle_as<MutexObj>(A(0));
    if (!m || !m->release()) { set_last_error(288); ret(c, 0); return; }   // ERROR_NOT_OWNER
    ret(c, 1);
}
FN(ReleaseSemaphore) {
    auto* s = handle_as<SemObj>(A(0));
    if (!s) { set_last_error(ERROR_INVALID_HANDLE); ret(c, 0); return; }
    int64_t n = (int32_t)A(1);
    {
        std::lock_guard<std::mutex> lk(s->mu);
        if (A(2)) w32(A(2), (uint32_t)s->count);
        if (s->max && s->count + n > s->max) { set_last_error(298); ret(c, 0); return; }   // ERROR_TOO_MANY_POSTS
        s->count += n;
    }
    for (int64_t k = 0; k < n; ++k) s->cv.notify_one();
    ret(c, 1);
}
FN(CreateSemaphoreW) {
    auto* s = new SemObj;
    s->count = (int32_t)A(1);
    s->max = (int32_t)A(2);
    ret(c, handle_new(s));
}
FN(AcquireSRWLockShared) { g_srw.get(A(0))->lock_shared(); ret(c, 0); }
FN(ReleaseSRWLockShared) { g_srw.get(A(0))->unlock_shared(); ret(c, 0); }
FN(TryAcquireSRWLockExclusive) { ret(c, g_srw.get(A(0))->try_lock() ? 1 : 0); }
FN(TryAcquireSRWLockShared) { ret(c, g_srw.get(A(0))->try_lock_shared() ? 1 : 0); }
FN(InterlockedPopEntrySList) {
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint64_t head = A(0), first = m64(head + 8);
    if (first) {
        w64(head + 8, m64(first));
        w64(head, m64(head) - 1);
    }
    ret(c, first);
}
FN(QueryDepthSList) { std::lock_guard<std::mutex> lk(g_slist_mu); ret(c, m64(A(0)) & 0xFFFF); }

FN(GetTickCount) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint32_t)((uint64_t)ts.tv_sec * 1000ull + ts.tv_nsec / 1000000));
}
FN(GetSystemTime) { put_systemtime(A(0), filetime_now(), false); ret(c, 0); }
FN(GetLocalTime) { put_systemtime(A(0), filetime_now(), true); ret(c, 0); }
FN(SystemTimeToFileTime) {
    uint64_t st = A(0);
    struct tm t{};
    t.tm_year = m16(st) - 1900; t.tm_mon = m16(st + 2) - 1; t.tm_mday = m16(st + 6);
    t.tm_hour = m16(st + 8); t.tm_min = m16(st + 10); t.tm_sec = m16(st + 12);
    time_t secs = timegm(&t);
    w64(A(1), ((uint64_t)secs + 11644473600ull) * 10000000ull + (uint64_t)m16(st + 14) * 10000ull);
    ret(c, 1);
}
FN(SleepEx) { std::this_thread::sleep_for(std::chrono::milliseconds(A32(0))); ret(c, 0); }
FN(GetEnvironmentVariableW) {
    std::lock_guard<std::mutex> lk(g_env_mu);
    std::string v = env_find(gwstr8(A(0)));
    if (v == std::string("\x01", 1)) { set_last_error(ERROR_ENVVAR_NOT_FOUND); ret(c, 0); return; }
    ret(c, put_wstr(A(1), A32(2), utf8_to_utf16(v)));
}
FN(GetModuleFileNameA) {
    std::string p = module_path(A(0));
    uint64_t cap = A32(2);
    if (cap <= p.size()) {
        if (cap) { std::memcpy((void*)(uintptr_t)A(1), p.data(), cap - 1); w8(A(1) + cap - 1, 0); }
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        ret(c, cap);
        return;
    }
    put_str(A(1), cap, p);
    ret(c, p.size());
}
FN(CreateFileA) { ret(c, open_file(gstr(A(0)), (uint32_t)A(1), (uint32_t)A(4), (uint32_t)A(5))); }
FN(GetFileAttributesA) {
    std::string hp = host_path(gstr(A(0)));
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0) { set_last_error(ERROR_FILE_NOT_FOUND); ret(c, 0xFFFFFFFFu); return; }
    ret(c, attrs_of(st));
}
FN(LocalAlloc) { ret(c, heap_alloc(A(1), A32(0) & 0x40)); }    // LMEM_ZEROINIT
FN(UnmapViewOfFile) {
    std::lock_guard<std::mutex> lk(g_views_mu);
    auto it = g_views.find(A(0));
    if (it != g_views.end()) { munmap((void*)(uintptr_t)it->first, it->second); g_views.erase(it); }
    ret(c, 1);
}
static int cpu_count() { long n = sysconf(_SC_NPROCESSORS_ONLN); return n < 4 ? 4 : n > 64 ? 64 : (int)n; }
static uint64_t cpu_mask() { int n = cpu_count(); return n >= 64 ? ~0ull : (1ull << n) - 1; }
FN(GetLogicalProcessorInformation) {
    // one core per processor (no hyperthreads), one package
    int n = cpu_count();
    uint64_t need = (uint64_t)(n + 1) * 32, len = m32(A(1));
    w32(A(1), (uint32_t)need);
    if (!A(0) || len < need) { set_last_error(ERROR_INSUFFICIENT_BUFFER); ret(c, 0); return; }
    std::memset((void*)(uintptr_t)A(0), 0, need);
    for (int k = 0; k < n; ++k) { w64(A(0) + 32 * k, 1ull << k); w32(A(0) + 32 * k + 8, 0); }   // RelationProcessorCore
    w64(A(0) + 32 * n, cpu_mask());
    w32(A(0) + 32 * n + 8, 3);                                                                  // RelationProcessorPackage
    ret(c, 1);
}
FN(GetLogicalProcessorInformationEx) {
    uint32_t want = (uint32_t)A(0);
    int n = cpu_count();
    bool cores = want == 0 || want == 0xFFFF, pkg = want == 3 || want == 0xFFFF;
    uint64_t need = (cores ? n * 48ull : 0) + (pkg ? 48ull : 0), len = m32(A(2));
    w32(A(2), (uint32_t)need);
    if (!A(1) || len < need) { set_last_error(ERROR_INSUFFICIENT_BUFFER); ret(c, 0); return; }
    uint64_t p = A(1);
    std::memset((void*)(uintptr_t)p, 0, need);
    auto entry = [&](uint32_t rel, uint64_t mask) {
        w32(p, rel); w32(p + 4, 48);
        w16(p + 8 + 22, 1);            // GroupCount
        w64(p + 8 + 24, mask);         // GroupMask[0].Mask (group 0)
        p += 48;
    };
    if (cores) for (int k = 0; k < n; ++k) entry(0, 1ull << k);
    if (pkg) entry(3, cpu_mask());
    ret(c, 1);
}
FN(GetProcessAffinityMask) { if (A(1)) w64(A(1), cpu_mask()); if (A(2)) w64(A(2), cpu_mask()); ret(c, 1); }
FN(SetThreadAffinityMask) { ret(c, cpu_mask()); }
FN(GetThreadPriority) { ret(c, 0); }
// a real handle for the calling thread (DuplicateHandle of GetCurrentThread()): it runs until the game ends
struct LiveThreadObj : KObject {
    uint32_t tid = 0;
    bool wait(uint32_t ms) override { if (ms && ms != 0xFFFFFFFFu) std::this_thread::sleep_for(std::chrono::milliseconds(ms)); return false; }
};
static uint64_t handle_of_tid(uint32_t tid) {
    if (ThreadObj* t = thread_object(tid)) return handle_new(t);
    if (!thread_cpu(tid)) return 0;
    auto* t = new LiveThreadObj;      // the main thread, or one of the runtime's
    t->tid = tid;
    return handle_new(t);
}
FN(DuplicateHandle) {
    uint64_t src = A(1), out = A(3);
    uint64_t h = 0;
    if (src == CURRENT_THREAD) h = handle_of_tid(current_tid());
    else if (src == CURRENT_PROCESS) h = CURRENT_PROCESS;
    else if (KObject* o = handle_get(src)) { o->refs++; h = handle_new(o); }
    else { set_last_error(ERROR_INVALID_HANDLE); ret(c, 0); return; }
    if (out) w64(out, h);
    if (A32(6) & 1) handle_close(src);    // DUPLICATE_CLOSE_SOURCE
    ret(c, 1);
}
// Thread names, for Kiln's thread reports (a game's loading thread stuck, say)
FN(SetThreadDescription) {
    uint64_t h = A(0);
    uint32_t tid = 0;
    if (h == CURRENT_THREAD) tid = current_tid();
    else if (auto* t = handle_as<ThreadObj>(h)) tid = t->tid;
    else if (auto* t = handle_as<LiveThreadObj>(h)) tid = t->tid;
    if (tid && A(1)) set_thread_name(tid, gwstr8(A(1)));
    ret(c, 0);   // S_OK
}
FN(GetThreadDescription) { if (A(1)) w64(A(1), 0); ret(c, 0x80004001u); }   // E_NOTIMPL

FN(GetThreadId) {
    uint64_t h = A(0);
    if (h == CURRENT_THREAD) { ret(c, current_tid()); return; }
    if (auto* t = handle_as<ThreadObj>(h)) { ret(c, t->tid); return; }
    if (auto* t = handle_as<LiveThreadObj>(h)) { ret(c, t->tid); return; }
    ret(c, 0);
}
FN(OpenThread) {   // (access, inherit, thread id)
    uint64_t h = handle_of_tid((uint32_t)A(2));
    if (!h) set_last_error(ERROR_INVALID_PARAMETER);
    ret(c, h);
}
static uint32_t tid_of_handle(uint64_t h) {
    if (h == CURRENT_THREAD) return current_tid();
    if (auto* t = handle_as<ThreadObj>(h)) return t->tid;
    if (auto* t = handle_as<LiveThreadObj>(h)) return t->tid;
    return 0;
}
FN(SuspendThread) {
    uint32_t tid = tid_of_handle(A(0));
    int prev = tid ? thread_suspend(tid) : -1;
    ret(c, prev < 0 ? ~0ull : (uint64_t)prev);
}
// CONTEXT (x64): the integer registers and the XMM registers, from the thread's guest CPU
FN(GetThreadContext) {
    uint32_t tid = tid_of_handle(A(0));
    K64* t = tid ? thread_cpu(tid) : nullptr;
    uint64_t ctx = A(1);
    if (!t || !ctx) { set_last_error(ERROR_INVALID_HANDLE); ret(c, 0); return; }
    for (int k = 0; k < 16; ++k) w64(ctx + 0x78 + 8 * k, t->r[k]);   // Rax..R15, in x86 order
    w64(ctx + 0xF8, 0);                                                // Rip: not known between instructions
    w32(ctx + 0x44, 0x202);                                            // EFlags
    w32(ctx + 0x34, t->mxcsr);
    for (int k = 0; k < 16; ++k) std::memcpy((void*)(uintptr_t)(ctx + 0x1A0 + 16 * k), &t->x[k], 16);
    ret(c, 1);
}
FN(GetThreadTimes) { for (int k = 1; k <= 4; ++k) if (A(k)) w64(A(k), 0); ret(c, 1); }
static uint64_t put_path_w(uint64_t buf, uint64_t cap, const std::string& s) {
    auto w = utf8_to_utf16(s);
    if (cap <= w.size()) return w.size() + 1;
    put_wstr(buf, cap, w);
    return w.size();
}
FN(GetSystemDirectoryW) { ret(c, put_path_w(A(0), A32(1), "C:\\Windows\\System32")); }
FN(GetSystemDirectoryA) { std::string s = "C:\\Windows\\System32"; ret(c, A32(1) > s.size() ? (put_str(A(0), A32(1), s), s.size()) : s.size() + 1); }
FN(GetWindowsDirectoryW) { ret(c, put_path_w(A(0), A32(1), "C:\\Windows")); }
FN(GetLongPathNameW) { ret(c, put_path_w(A(1), A32(2), gwstr8(A(0)))); }
FN(GetDiskFreeSpaceExW) {
    uint64_t free_ = 8ull << 30, total = 64ull << 30;
    if (A(1)) w64(A(1), free_);
    if (A(2)) w64(A(2), total);
    if (A(3)) w64(A(3), free_);
    ret(c, 1);
}
FN(GetUserDefaultLocaleName) { ret(c, put_wstr(A(0), A32(1), u"en-US") + 1); }
FN(GetThreadLocale) { ret(c, 0x409); }
FN(GetComputerNameW) {
    std::u16string n = u"POCKETKILN";
    uint32_t cap = m32(A(1));
    if (cap <= n.size()) { w32(A(1), (uint32_t)n.size() + 1); set_last_error(111); ret(c, 0); return; }   // ERROR_BUFFER_OVERFLOW
    put_wstr(A(0), cap, n);
    w32(A(1), (uint32_t)n.size());
    ret(c, 1);
}
FN(GetDynamicTimeZoneInformation) { std::memset((void*)(uintptr_t)A(0), 0, 432); ret(c, 0); }
FN(GetErrorMode) { ret(c, 0); }
FN(SetThreadErrorMode) { if (A(1)) w32(A(1), 0); ret(c, 1); }
FN(SetDllDirectoryW) { ret(c, 1); }
FN(GetStartupInfoA) { std::memset((void*)(uintptr_t)A(0), 0, 104); w32(A(0), 104); ret(c, 0); }
FN(HeapQueryInformation) { ret(c, 0); }
FN(GetSystemTimes) { for (int k = 0; k < 3; ++k) if (A(k)) w64(A(k), 0); ret(c, 1); }
FN(GetSystemPowerStatus) {
    uint64_t p = A(0);
    std::memset((void*)(uintptr_t)p, 0, 12);
    w8(p, 1);          // on mains power
    w8(p + 1, 128);    // no battery
    w8(p + 2, 255);
    w32(p + 4, 0xFFFFFFFFu);
    w32(p + 8, 0xFFFFFFFFu);
    ret(c, 1);
}
FN(GetNumaHighestNodeNumber) { if (A(0)) w32(A(0), 0); ret(c, 1); }
FN(GetProcessId) { ret(c, (uint64_t)getpid()); }
FN(GetExitCodeProcess) { if (A(1)) w32(A(1), 259); ret(c, 1); }
FN(AttachConsole) { ret(c, 0); }
FN(CancelIo) { ret(c, 1); }
FN(GetOverlappedResult) {
    uint64_t ov = A(1);
    if (!ov) { set_last_error(ERROR_INVALID_PARAMETER); ret(c, 0); return; }
    if (A(2)) w32(A(2), (uint32_t)m64(ov + 0x08));
    ret(c, 1);
}
FN(SetHandleInformation) { ret(c, 1); }
FN(GetLogicalDrives) { ret(c, 4); }    // C:
FN(DisableThreadLibraryCalls) { ret(c, 1); }
FN(IsWow64Process) { if (A(1)) w32(A(1), 0); ret(c, 1); }
FN(GetFileTime) { ret(c, 0); }
FN(SetFileTime) { ret(c, 1); }
FN(CopyFileW) {
    std::string from = host_path(gwstr8(A(0))), to = host_path(gwstr8(A(1)), true);
    FILE* a = from.empty() ? nullptr : std::fopen(from.c_str(), "rb");
    if (!a) { set_last_error(ERROR_FILE_NOT_FOUND); ret(c, 0); return; }
    FILE* b = std::fopen(to.c_str(), "wb");
    if (!b) { std::fclose(a); set_last_error(ERROR_ACCESS_DENIED); ret(c, 0); return; }
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, a)) > 0) std::fwrite(buf, 1, n, b);
    std::fclose(a);
    std::fclose(b);
    ret(c, 1);
}
FN(ReplaceFileW) {
    std::string to = host_path(gwstr8(A(0)), true), from = host_path(gwstr8(A(1)));
    bool ok = !from.empty() && ::rename(from.c_str(), to.c_str()) == 0;
    file_trace("replace", gwstr8(A(1)), gwstr8(A(0)), ok);
    ret(c, ok);
}

// ================================================================ registration
void register_kernel32() {
#define R(name) reg_import("kernel32.dll", #name, name)
    R(GetProcessHeap); R(HeapAlloc); R(HeapFree); R(HeapReAlloc); R(HeapSize); R(HeapValidate); R(HeapWalk); R(LocalFree);
    R(GlobalAlloc); R(GlobalLock); R(GlobalUnlock); R(GlobalFree); R(VirtualQuery);
    R(CloseHandle); R(WaitForSingleObject); R(WaitForSingleObjectEx); R(CreateEventW); R(CreateEventExW); R(CreateEventExA);
    R(SetEvent); R(ResetEvent); R(CreateSemaphoreExW); R(CreateWaitableTimerW); reg_import("kernel32.dll", "CreateWaitableTimerA", CreateWaitableTimerW); R(CreateWaitableTimerExW); R(SetWaitableTimer); R(SetWaitableTimerEx); R(CancelWaitableTimer);
    R(CreateThread); R(ResumeThread); R(GetExitCodeThread); R(ExitThread); R(FreeLibraryAndExitThread); R(SetThreadPriority); R(SetPriorityClass); R(SetProcessInformation); R(VirtualProtect);
    reg_import("api-ms-win-core-path-l1-1-0.dll", "PathCchCombine", PathCchCombine);
    R(GetCurrentThread); R(GetCurrentThreadId); R(GetCurrentProcess); R(GetCurrentProcessId); R(GetCurrentProcessorNumber);
    R(FlushProcessWriteBuffers); R(Sleep); R(SwitchToThread); R(ExitProcess); R(TerminateProcess); R(CreateProcessW);
    R(TlsAlloc); R(TlsFree); R(TlsSetValue); R(TlsGetValue); R(FlsAlloc); R(FlsFree); R(FlsSetValue); R(FlsGetValue);
    R(InitializeCriticalSection); R(InitializeCriticalSectionAndSpinCount); R(InitializeCriticalSectionEx);
    R(EnterCriticalSection); R(TryEnterCriticalSection); R(LeaveCriticalSection); R(DeleteCriticalSection);
    R(InitializeSRWLock); R(AcquireSRWLockExclusive); R(ReleaseSRWLockExclusive); R(InitializeConditionVariable);
    R(WakeConditionVariable); R(WakeAllConditionVariable); R(SleepConditionVariableSRW); R(SleepConditionVariableCS);
    R(InitOnceExecuteOnce); R(InitOnceBeginInitialize); R(InitOnceComplete); R(WaitOnAddress); R(WakeByAddressSingle); R(WakeByAddressAll); R(InitializeSListHead); R(InterlockedPushEntrySList); R(InterlockedFlushSList);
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
    R(LoadLibraryA); R(LoadLibraryW); R(LoadLibraryExW); R(LoadLibraryExA); R(FreeLibrary); R(GetModuleHandleW); R(GetModuleHandleA); R(GetModuleHandleExW);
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
    R(IsValidLocale); R(EnumSystemLocalesW); R(GetLocaleInfoW); R(GetLocaleInfoA); R(GetLocaleInfoEx); R(FormatMessageW); R(FormatMessageA);
    R(RtlCaptureStackBackTrace);
    R(VirtualAlloc); R(VirtualFree); R(WaitForMultipleObjects); R(WaitForMultipleObjectsEx); R(CreateEventA); R(OpenEventA);
    R(CreateMutexA); R(CreateMutexW); R(CreateMutexExW); R(ReleaseMutex); R(ReleaseSemaphore); R(CreateSemaphoreW);
    R(AcquireSRWLockShared); R(ReleaseSRWLockShared); R(TryAcquireSRWLockExclusive); R(TryAcquireSRWLockShared);
    R(InterlockedPopEntrySList); R(QueryDepthSList); R(GetTickCount); R(GetSystemTime); R(GetLocalTime); R(SystemTimeToFileTime);
    R(SleepEx); R(GetEnvironmentVariableW); R(GetModuleFileNameA); R(CreateFileA); R(GetFileAttributesA); R(LocalAlloc);
    R(UnmapViewOfFile); R(GetLogicalProcessorInformation); R(GetLogicalProcessorInformationEx); R(GetProcessAffinityMask);
    R(SetThreadAffinityMask); R(GetThreadPriority); R(DuplicateHandle); R(GetThreadId); R(SetThreadDescription); R(GetThreadDescription); R(OpenThread); R(SuspendThread);
    R(GetThreadContext); R(GetThreadTimes); R(GetSystemDirectoryW); R(GetSystemDirectoryA); R(GetWindowsDirectoryW);
    R(GetLongPathNameW); R(GetDiskFreeSpaceExW); R(GetUserDefaultLocaleName); R(GetThreadLocale); R(GetComputerNameW);
    R(GetDynamicTimeZoneInformation); R(GetErrorMode); R(SetThreadErrorMode); R(SetDllDirectoryW); R(GetStartupInfoA);
    R(HeapQueryInformation); R(GetSystemTimes); R(GetSystemPowerStatus); R(GetNumaHighestNodeNumber); R(GetProcessId);
    R(GetExitCodeProcess); R(AttachConsole); R(CancelIo); R(GetOverlappedResult); R(SetHandleInformation); R(GetLogicalDrives);
    R(DisableThreadLibraryCalls); R(IsWow64Process); R(GetFileTime); R(SetFileTime); R(CopyFileW); R(ReplaceFileW);
    R(CreateFileMappingA); R(GetUserPreferredUILanguages);
#undef R
}

// what a handle is and its state, for the stall report (the locks are only tried: the report never waits)
std::string describe_handle(uint64_t h) {
    KObject* o = handle_get(h);
    char buf[96];
    if (!o) { std::snprintf(buf, sizeof buf, "handle %#llx (not open)", (unsigned long long)h); return buf; }
    if (auto* e = dynamic_cast<EventObj*>(o)) {
        std::unique_lock<std::mutex> lk(e->mu, std::try_to_lock);
        std::snprintf(buf, sizeof buf, "%s %#llx (%s reset, %s)", dynamic_cast<TimerObj*>(o) ? "timer" : "event", (unsigned long long)h,
                      e->manual ? "manual" : "auto", !lk ? "busy" : e->state ? "set" : "not set");
        return buf;
    }
    if (auto* sm = dynamic_cast<SemObj*>(o)) {
        std::unique_lock<std::mutex> lk(sm->mu, std::try_to_lock);
        if (lk) std::snprintf(buf, sizeof buf, "semaphore %#llx (count %lld)", (unsigned long long)h, (long long)sm->count);
        else std::snprintf(buf, sizeof buf, "semaphore %#llx (busy)", (unsigned long long)h);
        return buf;
    }
    if (auto* t = dynamic_cast<ThreadObj*>(o)) {
        std::unique_lock<std::mutex> lk(t->mu, std::try_to_lock);
        std::snprintf(buf, sizeof buf, "thread %#x (%s)", t->tid, !lk ? "busy" : t->done ? "ended" : "running");
        return buf;
    }
    if (auto* m = dynamic_cast<MutexObj*>(o)) {
        std::unique_lock<std::mutex> lk(m->mu, std::try_to_lock);
        if (lk) std::snprintf(buf, sizeof buf, "mutex %#llx (owner thread %#x)", (unsigned long long)h, m->owner);
        else std::snprintf(buf, sizeof buf, "mutex %#llx (busy)", (unsigned long long)h);
        return buf;
    }
    if (auto* lt = dynamic_cast<LiveThreadObj*>(o)) { std::snprintf(buf, sizeof buf, "thread %#x (its own handle)", lt->tid); return buf; }
    std::snprintf(buf, sizeof buf, "handle %#llx", (unsigned long long)h);
    return buf;
}

} // namespace k64
