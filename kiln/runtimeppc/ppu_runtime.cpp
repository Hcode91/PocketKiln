// PocketKiln PS3 runtime - guest memory, the PPU services recompiled code calls (indirect calls, reservations,
// SPRs, traps), PPU threads and LV2 synchronisation objects.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"
#include <unistd.h>
#include <sys/syscall.h>

#include <algorithm>
#include <chrono>
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <pthread.h>
#include <thread>
#include <unordered_map>

uint8_t* PPUMEM = nullptr;
int ppu_trace_flag = 0;

namespace ps3 {

Process g_proc;
int g_trace = 0;
static std::mutex g_log_m;

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> g(g_log_m);
    Thread* t = cur();
    std::fprintf(stderr, "[ps3 %s] %s\n", t ? t->name.c_str() : "host", buf);
}

uint64_t now_us() {
    static const auto t0 = std::chrono::steady_clock::now();
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
}

// ---------------------------------------------------------------- memory
static std::mutex g_mem_m;
static std::map<uint32_t, uint32_t> g_user_blocks;   // address -> size (allocated)
static uint32_t g_hle_top = MEM_HLE, g_stack_top = MEM_STACK;

void mem_init() {
    void* p = mmap(nullptr, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { std::fprintf(stderr, "ps3: can't reserve 4 GB of guest memory\n"); std::exit(1); }
    PPUMEM = (uint8_t*)p;
}

uint32_t mem_alloc_user(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> g(g_mem_m);
    if (align < 0x10000) align = 0x10000;
    size = (size + 0xFFFF) & ~0xFFFFu;
    uint32_t a = MEM_USER;
    for (auto& [addr, sz] : g_user_blocks) {
        a = (a + align - 1) & ~(align - 1);
        if (a + size <= addr) break;
        a = addr + sz;
    }
    a = (a + align - 1) & ~(align - 1);
    if ((uint64_t)a + size > (uint64_t)MEM_USER + MEM_USER_SIZE) return 0;
    g_user_blocks[a] = size;
    memset(PPUMEM + a, 0, size);
    return a;
}
void mem_free_user(uint32_t addr) {
    std::lock_guard<std::mutex> g(g_mem_m);
    auto it = g_user_blocks.find(addr);
    if (it != g_user_blocks.end()) {
        madvise(PPUMEM + addr, it->second, MADV_DONTNEED);
        g_user_blocks.erase(it);
    }
}
uint64_t mem_user_used() {
    std::lock_guard<std::mutex> g(g_mem_m);
    uint64_t n = 0;
    for (auto& b : g_user_blocks) n += b.second;
    return n;
}
uint32_t mem_alloc_hle(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> g(g_mem_m);
    g_hle_top = (g_hle_top + align - 1) & ~(align - 1);
    uint32_t a = g_hle_top;
    g_hle_top += size;
    if (g_hle_top > MEM_HLE + MEM_HLE_SIZE) { std::fprintf(stderr, "ps3: runtime memory full\n"); std::abort(); }
    memset(PPUMEM + a, 0, size);
    return a;
}
uint32_t mem_alloc_stack(uint32_t size) {
    std::lock_guard<std::mutex> g(g_mem_m);
    size = (size + 0xFFFF) & ~0xFFFFu;
    uint32_t a = g_stack_top + 0x10000;   // a gap below each stack
    g_stack_top = a + size;
    return a;
}

// ---------------------------------------------------------------- calls
// the game's functions by guest address: the desktop runner links the game in, the phone's player finds the table
// in the game's library (ps3_boot)
const PpuTableEntry* g_ppu_table = nullptr;
unsigned g_ppu_table_n = 0;
static std::unordered_map<uint32_t, PPUFunc>& table() {
    static std::unordered_map<uint32_t, PPUFunc> t = [] {
        std::unordered_map<uint32_t, PPUFunc> m;
        m.reserve(g_ppu_table_n * 2);
        for (unsigned i = 0; i < g_ppu_table_n; ++i) m[g_ppu_table[i].addr] = g_ppu_table[i].fn;
        return m;
    }();
    return t;
}

extern "C" void ppu_call(PPU* c, uint32_t addr) {
    if (addr >= HLE_CODE && addr < HLE_OPD) { hle_dispatch(c, addr); return; }
    auto& t = table();
    auto it = t.find(addr);
    if (it == t.end()) {
        log("call to %08X: no recompiled function there (LR %08llX)", addr, (unsigned long long)c->lr);
        if (ppu_trace_flag) dump_threads("bad call");
        std::fflush(stderr);
        std::abort();
    }
    if (g_trace >= 2) log("call %08X", addr);
    c->pc = addr;
    it->second(c);
}
extern "C" void ppu_jump(PPU* c, uint32_t addr) { ppu_call(c, addr); }

extern "C" void ppu_trace_enter(PPU* c, uint32_t addr) {
    Thread* t = cur();
    if (!t) return;
    uint32_t n = t->ftrace_n.load(std::memory_order_relaxed);
    uint32_t prev = t->ftrace[(n - 1) & 255].addr;
    if (prev == addr) return;   // (loops calling one function)
    t->ftrace[n & 255] = {addr, (uint32_t)c->r[3]};
    t->ftrace_n.store(n + 1, std::memory_order_release);
}

extern "C" void ppu_syscall(PPU* c) {
    Thread* t = cur();
    uint32_t was = 0, was_arg = 0;
    if (t) { was = t->in_sys.exchange((uint32_t)c->r[11]); was_arg = t->in_arg.exchange((uint32_t)c->r[3]); }
    c->r[3] = lv2_syscall(c, (uint32_t)c->r[11]);
    if (t) { t->in_sys = was; t->in_arg = was_arg; }
}

extern "C" void ppu_trap(PPU* c, uint32_t at) {
    log("trap at %08X (r3 %llX, LR %08llX)", at, (unsigned long long)c->r[3], (unsigned long long)c->lr);
    std::fflush(stderr);
    std::abort();
}
extern "C" void ppu_unimpl(PPU* c, uint32_t at, const char* what) {
    log("unimplemented instruction %s at %08X", what, at);
    (void)c;
    std::fflush(stderr);
    std::abort();
}
extern "C" uint64_t ppu_mftb(void) { return now_us() * 79800 / 1000; }   // 79.8 MHz
extern "C" uint64_t ppu_mfspr(PPU* c, uint32_t spr, uint32_t at) {
    switch (spr) {
    case 1: return ((uint64_t)c->so << 31) | ((uint64_t)c->ov << 30) | ((uint64_t)c->ca << 29) | c->xer_bytes;
    case 8: return c->lr;
    case 9: return c->ctr;
    case 256: return 0;   // VRSAVE
    case 268: case 269: { uint64_t t = ppu_mftb(); return spr == 268 ? t : t >> 32; }
    }
    log("mfspr %u at %08X", spr, at);
    return 0;
}
extern "C" void ppu_mtspr(PPU* c, uint32_t spr, uint64_t v, uint32_t at) {
    switch (spr) {
    case 1: c->so = (v >> 31) & 1; c->ov = (v >> 30) & 1; c->ca = (v >> 29) & 1; c->xer_bytes = v & 0x7F; return;
    case 8: c->lr = v; return;
    case 9: c->ctr = v; return;
    case 256: return;
    }
    log("mtspr %u at %08X", spr, at);
}

// Reservations: lwarx/stwcx. as compare-and-swap on the reserved value. That gives the right result for every
// lock and counter pattern the SDK uses (an ABA change in between is not detected, as on most emulators).
extern "C" uint32_t ppu_lwarx(PPU* c, uint32_t a) {
    uint32_t v = __atomic_load_n((uint32_t*)(PPUMEM + a), __ATOMIC_SEQ_CST);
    c->reserve_addr = a | 1;
    c->reserve_val = v;
    return __builtin_bswap32(v);
}
extern "C" uint64_t ppu_ldarx(PPU* c, uint32_t a) {
    uint64_t v = __atomic_load_n((uint64_t*)(PPUMEM + a), __ATOMIC_SEQ_CST);
    c->reserve_addr = a | 1;
    c->reserve_val = v;
    return __builtin_bswap64(v);
}
extern "C" int ppu_stcx32(PPU* c, uint32_t a, uint32_t v) {
    if (c->reserve_addr != (a | 1)) return 0;
    c->reserve_addr = 0;
    uint32_t expect = (uint32_t)c->reserve_val;
    LineLock g(a);   // (an SPU's PUTLLC on this line is all before or all after)
    return __atomic_compare_exchange_n((uint32_t*)(PPUMEM + a), &expect, __builtin_bswap32(v), false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}
extern "C" int ppu_stcx64(PPU* c, uint32_t a, uint64_t v) {
    if (c->reserve_addr != (a | 1)) return 0;
    c->reserve_addr = 0;
    uint64_t expect = c->reserve_val;
    LineLock g(a);
    return __atomic_compare_exchange_n((uint64_t*)(PPUMEM + a), &expect, __builtin_bswap64(v), false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
}
extern "C" void ppu_vmx(PPU* c, uint32_t insn, uint32_t at) {
    (void)insn;
    ppu_unimpl(c, at, "vmx");
}
extern "C" void ppu_dcbz(uint32_t a) { memset(PPUMEM + (a & ~127u), 0, 128); }

// ---------------------------------------------------------------- threads
static thread_local Thread* t_cur = nullptr;
static std::mutex g_settle_m;
static std::condition_variable g_settle_cv;
static std::mutex g_threads_m;
static std::map<uint32_t, std::shared_ptr<Thread>> g_threads;
static std::atomic<uint32_t> g_next_tid{0x01000000};

Thread* cur() { return t_cur; }

// The game has shown no frame for a while: each thread and what it is in (a system call or an import it hasn't come
// back from is what it waits on), so a log from a phone says where a game stuck.
void stuck_report() {
    std::lock_guard<std::mutex> g(g_threads_m);
    log("no frames for 10 seconds; the threads:");
    for (auto& [id, t] : g_threads) {
        if (t->finished) continue;
        uint32_t sys = t->in_sys.load(), h = t->in_hle.load(), a = t->in_arg.load();
        if (!sys && !h && !t->c.pc) continue;   // the runtime's own threads
        std::string in = sys ? "in system call " + std::to_string(sys) : h ? "in " + hle_name(h - 1) : std::string("running its own code");
        log("  thread %X '%s': %s (first argument %08X), last function %08X, return address %08llX", id, t->name.c_str(), in.c_str(), a,
            (uint32_t)t->c.pc, (unsigned long long)t->c.lr);
    }
}

void dump_threads(const char* why) {
    std::lock_guard<std::mutex> g(g_threads_m);
    std::fprintf(stderr, "==== threads (%s)\n", why);
    for (auto& [id, t] : g_threads) {
        uint32_t n = t->ftrace_n.load();
        std::fprintf(stderr, "-- %X '%s'%s: last calls (oldest first):\n", id, t->name.c_str(), t->finished ? " (finished)" : "");
        uint32_t k = n > 48 ? n - 48 : 0;
        std::string line;
        for (; k < n; ++k) {
            char b[32];
            snprintf(b, sizeof b, " %X(%X)", t->ftrace[k & 255].addr, t->ftrace[k & 255].r3);
            line += b;
            if (line.size() > 150) { std::fprintf(stderr, "  %s\n", line.c_str()); line.clear(); }
        }
        if (!line.empty()) std::fprintf(stderr, "  %s\n", line.c_str());
    }
    std::fflush(stderr);
}

uint32_t tls_alloc() {
    if (!g_proc.tls_memsz) return 0;
    uint32_t size = g_proc.tls_memsz + 0x30;
    uint32_t a = mem_alloc_hle(size, 0x80);
    memcpy(PPUMEM + a + 0x30, PPUMEM + g_proc.tls_va, g_proc.tls_filesz);
    return a + 0x7030;
}

void run_guest(PPU* c, uint32_t opd) {
    uint32_t code = r32(opd), toc = r32(opd + 4);
    c->r[2] = toc;
    ppu_call(c, code);
}

uint64_t call_guest(uint32_t opd, std::initializer_list<uint64_t> args) {
    Thread* t = cur();
    PPU saved = t->c;
    int i = 3;
    for (uint64_t a : args) t->c.r[i++] = a;
    t->c.r[1] = (t->c.r[1] - 0x100) & ~15ull;   // keep the caller's frame intact
    run_guest(&t->c, opd);
    uint64_t r = t->c.r[3];
    t->c = saved;
    return r;
}

// The host thread carries the guest thread's name (15 characters), for profilers and crash reports, and is noted for
// cpu_report: where the processor time of a frame goes, thread by thread.
struct HostThread { int tid; std::string name; uint64_t last = 0; };
static std::mutex g_host_threads_m;
static std::vector<HostThread> g_host_threads;
static void name_host_thread(const std::string& n, bool rename = true) {
    if (rename) pthread_setname_np(pthread_self(), n.substr(0, 15).c_str());
    // A sleep ends up to 50 us late unless the thread says otherwise, and games wait for their SPU jobs in sleeps of 1 us,
    // again and again, many times a frame
    prctl(PR_SET_TIMERSLACK, 5000ul, 0, 0, 0);
    std::lock_guard<std::mutex> g(g_host_threads_m);
    g_host_threads.push_back(HostThread{(int)syscall(SYS_gettid), n});
}
// "main 120, rsx 80, spu0 60 ..." (ms of processor time for each frame shown since the last call; threads under 2 ms
// left out, ended ones dropped)
std::string cpu_report(uint64_t frames) {
    std::lock_guard<std::mutex> g(g_host_threads_m);
    std::vector<std::pair<double, std::string>> rows;
    const double tick_ms = 1000.0 / (double)sysconf(_SC_CLK_TCK);
    for (auto it = g_host_threads.begin(); it != g_host_threads.end();) {
        char path[64], buf[512];
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", it->tid);
        FILE* f = fopen(path, "r");
        if (!f) { it = g_host_threads.erase(it); continue; }
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        // (the name, in brackets, can hold spaces: the numbers are counted from the last bracket)
        const char* q = strrchr(buf, ')');
        unsigned long long ut = 0, st = 0;
        if (q && sscanf(q + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2) {
            uint64_t now = ut + st;
            if (it->last && frames) rows.push_back({(double)(now - it->last) * tick_ms / (double)frames, it->name});
            it->last = now;
        }
        ++it;
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string o;
    for (auto& r : rows) {
        if (r.first < 2) break;
        char b[64];
        snprintf(b, sizeof b, "%s%s %.0f", o.empty() ? "" : ", ", r.second.c_str(), r.first);
        o += b;
    }
    return o;
}

static void thread_main(std::shared_ptr<Thread> t) {
    t_cur = t.get();
    name_host_thread(t->name.empty() ? "ppu" : t->name);
    jmp_buf jb;
    t->jmp = &jb;
    if (!setjmp(jb)) {
        PPU* c = &t->c;
        c->r[1] = (t->stack_addr + t->stack_size - 0x70) & ~15u;
        c->r[3] = t->arg;
        c->r[13] = tls_alloc();
        c->id = t->id;
        c->lr = 0;
        run_guest(c, t->entry_opd);
        t->exit_value = c->r[3];
    }
    {
        std::lock_guard<std::mutex> g(t->m);
        t->finished = true;
    }
    t->cv.notify_all();
    t->blocked_once = true;
    { std::lock_guard<std::mutex> g(g_settle_m); g_settle_cv.notify_all(); }
    if (g_trace) log("thread exits (%llX)", (unsigned long long)t->exit_value);
    if (!t->joinable) {
        std::lock_guard<std::mutex> g(g_threads_m);
        g_threads.erase(t->id);
    }
}

uint32_t thread_create(uint32_t entry_opd, uint64_t arg, uint32_t prio, uint32_t stack_size, bool joinable,
                       const std::string& name, bool start) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_tid++;
    t->entry_opd = entry_opd;
    t->arg = arg;
    t->prio = prio;
    t->stack_size = stack_size < 0x4000 ? 0x4000 : (stack_size + 0xFFF) & ~0xFFFu;
    t->stack_addr = mem_alloc_stack(t->stack_size);
    t->joinable = joinable;
    t->name = name.empty() ? "ppu" : name;
    {
        std::lock_guard<std::mutex> g(g_threads_m);
        g_threads[t->id] = t;
    }
    if (g_trace) log("thread %X '%s' entry %08X stack %X", t->id, t->name.c_str(), r32(entry_opd), t->stack_size);
    if (start) thread_start(t->id);
    return t->id;
}

void thread_blocking() {
    Thread* t = cur();
    if (!t || t->blocked_once.exchange(true)) return;
    std::lock_guard<std::mutex> g(g_settle_m);
    g_settle_cv.notify_all();
}

void thread_start(uint32_t id) {
    std::shared_ptr<Thread> t;
    {
        std::lock_guard<std::mutex> g(g_threads_m);
        auto it = g_threads.find(id);
        if (it == g_threads.end()) return;
        t = it->second;
    }
    // generated code runs on the host stack and recurses as deeply as the game does: give host threads 16 MB
    auto* hold = new std::shared_ptr<Thread>(t);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    pthread_create(&th, &at, [](void* p) -> void* {
        auto* h = (std::shared_ptr<Thread>*)p;
        std::shared_ptr<Thread> t = *h;
        delete h;
        thread_main(t);
        return nullptr;
    }, hold);
    pthread_attr_destroy(&at);
    // On the PS3 a new thread of higher priority (a lower number) runs at once and the creator only goes on
    // when it blocks. Games rely on that (a thread is waiting before anyone signals it): do the same.
    Thread* me = cur();
    if (me && t->prio < me->prio) {
        std::unique_lock<std::mutex> lk(g_settle_m);
        g_settle_cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return t->blocked_once.load() || t->finished; });
    }
}

void thread_exit(uint64_t value) {
    Thread* t = cur();
    t->exit_value = value;
    std::longjmp(*(jmp_buf*)t->jmp, 1);
}

uint32_t thread_join(uint32_t id, uint64_t* value) {
    std::shared_ptr<Thread> t;
    {
        std::lock_guard<std::mutex> g(g_threads_m);
        auto it = g_threads.find(id);
        if (it == g_threads.end()) return CELL_ESRCH;
        t = it->second;
    }
    if (t.get() == cur()) return CELL_EDEADLK;
    std::unique_lock<std::mutex> lk(t->m);
    if (!t->finished) thread_blocking();
    t->cv.wait(lk, [&] { return t->finished; });
    if (value) *value = t->exit_value;
    lk.unlock();
    std::lock_guard<std::mutex> g(g_threads_m);
    g_threads.erase(id);
    return CELL_OK;
}

// a host thread (RSX, audio, vblank) that needs to call guest code: give it a PPU context, stack and TLS
Thread* adopt_host_thread(const char* name) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_tid++;
    t->name = name;
    name_host_thread(t->name);
    t->stack_size = 0x40000;
    t->stack_addr = mem_alloc_stack(t->stack_size);
    t->c.id = t->id;
    t->c.r[1] = (t->stack_addr + t->stack_size - 0x70) & ~15u;
    t->c.r[13] = tls_alloc();
    t->c.r[2] = g_proc.toc;
    {
        std::lock_guard<std::mutex> g(g_threads_m);
        g_threads[t->id] = t;
    }
    t_cur = t.get();
    return t.get();
}

// the primary thread runs on the calling host thread (main)
void run_primary(uint32_t argv, uint32_t envp, int argc) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_tid++;
    t->name = "main";
    name_host_thread("main", false);   // (the process's own first thread keeps its name)
    t->prio = g_proc.primary_prio;
    t->stack_size = g_proc.primary_stack ? g_proc.primary_stack : 0x100000;
    if (t->stack_size < 0x100000) t->stack_size = 0x100000;   // the host side of HLE calls needs room too
    t->stack_addr = mem_alloc_stack(t->stack_size);
    t->entry_opd = g_proc.entry_opd;
    {
        std::lock_guard<std::mutex> g(g_threads_m);
        g_threads[t->id] = t;
    }
    t_cur = t.get();
    jmp_buf jb;
    t->jmp = &jb;
    if (!setjmp(jb)) {
        PPU* c = &t->c;
        c->id = t->id;
        c->r[1] = (t->stack_addr + t->stack_size - 0x70) & ~15u;
        c->r[3] = argc;
        c->r[4] = argv;
        c->r[5] = envp;
        c->r[6] = 0;
        c->r[7] = t->id;
        c->r[8] = g_proc.tls_va;
        c->r[9] = g_proc.tls_filesz;
        c->r[10] = g_proc.tls_memsz;
        c->r[11] = g_proc.entry_opd;
        c->r[12] = g_proc.malloc_pagesize;
        run_guest(c, g_proc.entry_opd);
        log("main returned %llX", (unsigned long long)c->r[3]);
    }
}

// ---------------------------------------------------------------- kernel objects
static std::mutex g_kobj_m;
static std::map<uint32_t, std::shared_ptr<KObj>> g_kobjs;
static uint32_t g_next_kid = 0x40000100;

uint32_t kobj_add(std::shared_ptr<KObj> o, uint32_t type) {
    std::lock_guard<std::mutex> g(g_kobj_m);
    o->type = type;
    uint32_t id = g_next_kid++;
    g_kobjs[id] = o;
    return id;
}
std::shared_ptr<KObj> kobj_find(uint32_t id) {
    std::lock_guard<std::mutex> g(g_kobj_m);
    auto it = g_kobjs.find(id);
    return it == g_kobjs.end() ? nullptr : it->second;
}
bool kobj_remove(uint32_t id) {
    std::lock_guard<std::mutex> g(g_kobj_m);
    return g_kobjs.erase(id) != 0;
}

template <class L, class P> static bool wait_for(std::condition_variable& cv, L& lk, uint64_t timeout_us, P pred) {
    if (!pred()) thread_blocking();
    if (!timeout_us) { cv.wait(lk, pred); return true; }
    return cv.wait_for(lk, std::chrono::microseconds(timeout_us), pred);
}

uint32_t KMutex::lock(uint32_t tid, uint64_t timeout_us) {
    std::unique_lock<std::mutex> lk(m);
    if (owner == tid) {
        if (!recursive) return CELL_EDEADLK;
        ++count;
        return CELL_OK;
    }
    if (!wait_for(cv, lk, timeout_us, [&] { return owner == 0; })) return CELL_ETIMEDOUT;
    owner = tid;
    count = 1;
    return CELL_OK;
}
uint32_t KMutex::trylock(uint32_t tid) {
    std::lock_guard<std::mutex> lk(m);
    if (owner == tid) {
        if (!recursive) return CELL_EDEADLK;
        ++count;
        return CELL_OK;
    }
    if (owner) return CELL_EBUSY;
    owner = tid;
    count = 1;
    return CELL_OK;
}
uint32_t KMutex::unlock(uint32_t tid) {
    std::lock_guard<std::mutex> lk(m);
    if (owner != tid) return CELL_EPERM;
    if (--count == 0) {
        owner = 0;
        cv.notify_one();
    }
    return CELL_OK;
}
uint32_t KCond::wait(uint32_t tid, uint64_t timeout_us) {
    std::unique_lock<std::mutex> lk(mx->m);
    if (mx->owner != tid) return CELL_EPERM;
    int saved = mx->count;
    mx->owner = 0;
    mx->count = 0;
    mx->cv.notify_one();
    bool woken = false;
    waiting.push_back(&woken);
    thread_blocking();
    uint32_t res = CELL_OK;
    if (!wait_for(cv, lk, timeout_us, [&] { return woken; })) {
        res = CELL_ETIMEDOUT;
        for (size_t i = 0; i < waiting.size(); ++i)
            if (waiting[i] == &woken) { waiting.erase(waiting.begin() + i); break; }
    }
    mx->cv.wait(lk, [&] { return mx->owner == 0; });
    mx->owner = tid;
    mx->count = saved;
    return res;
}
void KCond::signal(bool all) {
    std::lock_guard<std::mutex> lk(mx->m);
    if (waiting.empty()) return;
    if (all) {
        for (bool* w : waiting) *w = true;
        waiting.clear();
    } else {
        *waiting.front() = true;
        waiting.erase(waiting.begin());
    }
    cv.notify_all();
}
bool KEventQueue::push(const Event& e) {
    {
        std::lock_guard<std::mutex> g(m);
        if (q.size() >= size) return false;
        q.push_back(e);
    }
    cv.notify_one();
    return true;
}
static std::mutex g_eq_keys_m;
static std::map<uint64_t, std::weak_ptr<KEventQueue>> g_eq_keys;
void event_queue_register_key(uint64_t key, std::shared_ptr<KEventQueue> q) {
    std::lock_guard<std::mutex> g(g_eq_keys_m);
    g_eq_keys[key] = q;
}
std::shared_ptr<KEventQueue> event_queue_by_key(uint64_t key) {
    std::lock_guard<std::mutex> g(g_eq_keys_m);
    auto it = g_eq_keys.find(key);
    return it == g_eq_keys.end() ? nullptr : it->second.lock();
}

std::string host_path(const std::string& path) {
    std::string guest = path.empty() || path[0] != '/' ? "/app_home/" + path : path;   // relative: the game's folder
    auto starts = [&](const char* p) { return guest.compare(0, strlen(p), p) == 0; };
    if (starts("/dev_bdvd/")) return g_proc.root + "/" + guest.substr(10);
    if (starts("/app_home/")) return g_proc.root + "/PS3_GAME/USRDIR/" + guest.substr(10);
    if (starts("/host_root/")) return g_proc.root + "/PS3_GAME/USRDIR/" + guest.substr(11);
    if (starts("/dev_hdd0/") || starts("/dev_hdd1/")) {
        std::string h = g_proc.save_root + "/" + guest.substr(1);
        // a game's installed data that came with its folder (game/BLES00000/... beside PS3_GAME), when it isn't
        // in the save folder: read from there (it stays read-only, as the disc does)
        if (starts("/dev_hdd0/game/") && access(h.c_str(), F_OK) != 0) {
            std::string f = g_proc.root + "/game/" + guest.substr(15);
            if (access(f.c_str(), F_OK) == 0) return f;
        }
        return h;
    }
    if (guest == "/dev_bdvd" ) return g_proc.root;
    if (guest == "/app_home") return g_proc.root + "/PS3_GAME/USRDIR";
    return g_proc.save_root + "/other" + guest;
}

}  // namespace ps3
