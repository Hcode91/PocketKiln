// PocketKiln PS3 runtime - LV2 system calls (the `sc` instruction, number in r11, arguments r3-r10).
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <chrono>
#include <cstdio>
#include <thread>
#include <unistd.h>

namespace ps3 {

void event_queue_register_key(uint64_t key, std::shared_ptr<KEventQueue> q);
uint64_t fs_syscall(PPU* c, uint32_t num, bool& handled);

enum { KT_MUTEX = 0x85, KT_COND = 0x86, KT_SEMA = 0x96, KT_EFLAG = 0x98, KT_EQUEUE = 0x8D, KT_EPORT = 0x0E,
       KT_LWMUTEX = 0x95, KT_LWCOND = 0x97, KT_TIMER = 0x11, KT_RWLOCK = 0x88, KT_MEMCONT = 0x3F, KT_SHMEM = 0x08 };

static uint32_t tid() { return cur()->id; }

// event flag wait modes
enum { EF_AND = 1, EF_OR = 2, EF_CLEAR = 0x10, EF_CLEAR_ALL = 0x20 };

struct KShm : KObj { uint32_t size = 0, addr = 0; };
struct KTimer : KObj {
    std::shared_ptr<KEventQueue> q;
    uint64_t name = 0, d1 = 0, d2 = 0, next = 0, period = 0;
    bool running = false;
};
// sys_timer: a timer connected to an event queue sends it an event at a set time, or every so often (inFAMOUS's sound
// engine runs on one). One thread serves them all.
static std::mutex g_timer_m;
static std::condition_variable g_timer_cv;
static std::vector<std::shared_ptr<KTimer>> g_timers;   // the running ones
static void timer_thread() {
    adopt_host_thread("timers");
    std::unique_lock<std::mutex> lk(g_timer_m);
    for (;;) {
        uint64_t now = now_us(), first = ~0ull;
        for (size_t i = 0; i < g_timers.size();) {
            KTimer& t = *g_timers[i];
            if (t.running && t.next <= now) {
                if (t.q) t.q->push({t.name, t.d1, t.d2, t.next});
                if (t.period) {
                    t.next += t.period;
                    if (t.next + 100000 < now) t.next = now + t.period;   // (far behind: the missed ones aren't made up)
                } else t.running = false;
            }
            if (!t.running) { g_timers.erase(g_timers.begin() + (ptrdiff_t)i); continue; }
            first = std::min(first, t.next);
            ++i;
        }
        if (first == ~0ull) g_timer_cv.wait(lk);
        else if (first > now) g_timer_cv.wait_for(lk, std::chrono::microseconds(first - now));
    }
}
static void timer_stop(const std::shared_ptr<KTimer>& t) {
    std::lock_guard<std::mutex> g(g_timer_m);
    t->running = false;
    for (size_t i = 0; i < g_timers.size(); ++i) if (g_timers[i] == t) { g_timers.erase(g_timers.begin() + (ptrdiff_t)i); break; }
}
static std::mutex g_mmap_m;
static uint32_t g_mmap_next = MEM_MMAP;

static uint64_t lv2_syscall_impl(PPU* c, uint32_t num) {
    uint64_t* r = c->r;
    auto a = [&](int i) { return r[3 + i]; };
    if (g_trace) log("syscall %u (%llX, %llX, %llX, %llX)", num, (unsigned long long)a(0), (unsigned long long)a(1),
                     (unsigned long long)a(2), (unsigned long long)a(3));
    switch (num) {
    // ---- process ----
    case 1: return 1;   // sys_process_getpid
    case 14: return 0;  // sys_process_is_spu_lock_line_reservation_address
    case 22: log("sys_process_exit(%lld)", (long long)a(0)); std::fflush(stderr); _exit((int)a(0));
    case 25: w32((uint32_t)a(1), g_proc.sdk_version); return CELL_OK;   // sys_process_get_sdk_version
    case 30: return CELL_ENOENT;   // _sys_process_get_paramsfo
    case 18: return 1;   // sys_process_getppid

    // ---- PPU threads ----
    case 41: thread_exit(a(0));
    case 43: thread_blocking(); std::this_thread::yield(); return CELL_OK;
    case 44: { uint64_t v = 0; uint32_t e = thread_join((uint32_t)a(0), &v); if (!e && a(1)) w64((uint32_t)a(1), v); return e; }
    case 45: return CELL_OK;   // detach
    case 46: w32((uint32_t)a(0), cur()->joinable ? 1 : 0); return CELL_OK;
    case 47: return CELL_OK;   // set priority
    case 48: w32((uint32_t)a(1), cur()->prio); return CELL_OK;
    case 49: { Thread* t = cur(); w32((uint32_t)a(0), t->stack_addr); w32((uint32_t)a(0) + 4, t->stack_size); return CELL_OK; }
    case 52: {   // _sys_ppu_thread_create(id*, param{entry opd, tls}, arg, unk, prio, stack, flags, name)
        uint32_t param = (uint32_t)a(1);
        uint32_t id = thread_create(r32(param), a(2), (uint32_t)a(4), (uint32_t)a(5), (a(6) & 1) != 0,
                                    rstr((uint32_t)a(7), 27), false);
        w64((uint32_t)a(0), id);
        return CELL_OK;
    }
    case 53: thread_start((uint32_t)a(0)); return CELL_OK;
    case 56: return CELL_OK;   // rename
    case 57: return CELL_OK;   // recover page fault
    case 58: return CELL_OK;

    // ---- timers and time ----
    case 141: thread_blocking(); std::this_thread::sleep_for(std::chrono::microseconds(a(0))); return CELL_OK;
    case 142: thread_blocking(); std::this_thread::sleep_for(std::chrono::seconds(a(0))); return CELL_OK;
    case 145: {   // sys_time_get_current_time(sec*, nsec*)
        auto t = std::chrono::system_clock::now().time_since_epoch();
        uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t).count();
        w64((uint32_t)a(0), ns / 1000000000ull);
        w64((uint32_t)a(1), ns % 1000000000ull);
        return CELL_OK;
    }
    case 146: return now_us();
    case 147: return 79800000;
    case 144: w32((uint32_t)a(0), 0); w32((uint32_t)a(1), 0); return CELL_OK;   // timezone
    case 70: {   // sys_timer_create
        auto t = std::make_shared<KTimer>();
        w32((uint32_t)a(0), kobj_add(t, KT_TIMER));
        return CELL_OK;
    }
    case 71: {
        if (auto t = kobj_get<KTimer>((uint32_t)a(0))) timer_stop(t);
        return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    }
    case 72: {   // get_information(id, info*{s64 next expiry, u64 period, u32 state})
        auto t = kobj_get<KTimer>((uint32_t)a(0));
        if (!t) return CELL_ESRCH;
        std::lock_guard<std::mutex> g(g_timer_m);
        uint32_t p = (uint32_t)a(1);
        w64(p, t->next); w64(p + 8, t->period); w32(p + 16, t->running ? 1 : 0); w32(p + 20, 0);
        return CELL_OK;
    }
    case 73: {   // start(id, first time (0: a period from now), period in us (0: once))
        auto t = kobj_get<KTimer>((uint32_t)a(0));
        if (!t) return CELL_ESRCH;
        if (!a(1) && !a(2)) return CELL_EINVAL;
        std::lock_guard<std::mutex> g(g_timer_m);
        if (t->running) return CELL_EBUSY;
        if (!t->q) return CELL_ENOTCONN;
        t->period = a(2) ? std::max<uint64_t>(a(2), 100) : 0;
        t->next = a(1) ? a(1) : now_us() + t->period;
        t->running = true;
        g_timers.push_back(t);
        static bool started = false;
        if (!started) { started = true; std::thread(timer_thread).detach(); }
        g_timer_cv.notify_all();
        return CELL_OK;
    }
    case 74: {
        auto t = kobj_get<KTimer>((uint32_t)a(0));
        if (!t) return CELL_ESRCH;
        timer_stop(t);
        return CELL_OK;
    }
    case 75: {   // connect_event_queue(id, queue, name, data1, data2)
        auto t = kobj_get<KTimer>((uint32_t)a(0));
        auto q = kobj_get<KEventQueue>((uint32_t)a(1));
        if (!t || !q) return CELL_ESRCH;
        std::lock_guard<std::mutex> g(g_timer_m);
        if (t->q) return CELL_EISCONN;
        t->q = q;
        t->name = a(2) ? a(2) : ((uint64_t)1 << 32 | (uint32_t)a(0));
        t->d1 = a(3); t->d2 = a(4);
        log("timer %X connected to event queue %X", (uint32_t)a(0), (uint32_t)a(1));
        return CELL_OK;
    }
    case 76: {
        auto t = kobj_get<KTimer>((uint32_t)a(0));
        if (!t) return CELL_ESRCH;
        timer_stop(t);
        std::lock_guard<std::mutex> g(g_timer_m);
        if (!t->q) return CELL_ENOTCONN;
        t->q.reset();
        return CELL_OK;
    }

    // ---- lwmutex (kernel side of sysPrxForUser's; also used when the game calls the syscalls itself) ----
    case 95: {   // _sys_lwmutex_create(id*, protocol, control, has_name, name)
        auto m = std::make_shared<KMutex>();
        w32((uint32_t)a(0), kobj_add(m, KT_LWMUTEX));
        return CELL_OK;
    }
    case 96: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 97: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->lock(tid(), a(1)) : CELL_ESRCH; }
    case 98: case 99: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? (num == 98 ? m->unlock(tid()) : m->trylock(tid())) : CELL_ESRCH; }

    // ---- mutex / cond ----
    case 100: {   // sys_mutex_create(id*, attr*)
        auto m = std::make_shared<KMutex>();
        m->recursive = (r32((uint32_t)a(1) + 4) & 0xF0) == 0x10;
        w32((uint32_t)a(0), kobj_add(m, KT_MUTEX));
        return CELL_OK;
    }
    case 101: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 102: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->lock(tid(), a(1)) : CELL_ESRCH; }
    case 103: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->trylock(tid()) : CELL_ESRCH; }
    case 104: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->unlock(tid()) : CELL_ESRCH; }
    case 105: {   // sys_cond_create(id*, mutex, attr*)
        auto m = kobj_get<KMutex>((uint32_t)a(1));
        if (!m) return CELL_ESRCH;
        auto cv = std::make_shared<KCond>();
        cv->mx = m;
        w32((uint32_t)a(0), kobj_add(cv, KT_COND));
        return CELL_OK;
    }
    case 106: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 107: { auto cv = kobj_get<KCond>((uint32_t)a(0)); return cv ? cv->wait(tid(), a(1)) : CELL_ESRCH; }
    case 108: case 109: case 110: { auto cv = kobj_get<KCond>((uint32_t)a(0)); if (!cv) return CELL_ESRCH; cv->signal(num == 109); return CELL_OK; }

    // ---- semaphores ----
    case 90: {   // sys_semaphore_create(id*, attr*, initial, max)
        auto s = std::make_shared<KSema>();
        s->val = (int32_t)a(2);
        s->max = (int32_t)a(3);
        w32((uint32_t)a(0), kobj_add(s, KT_SEMA));
        return CELL_OK;
    }
    case 91: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 92: case 93: {   // wait(id, timeout) / trywait(id)
        auto s = kobj_get<KSema>((uint32_t)a(0));
        if (!s) return CELL_ESRCH;
        std::unique_lock<std::mutex> lk(s->m);
        if (num == 92 && s->val <= 0) thread_blocking();
        if (num == 93) {
            if (s->val <= 0) return CELL_EBUSY;
        } else if (a(1)) {
            if (!s->cv.wait_for(lk, std::chrono::microseconds(a(1)), [&] { return s->val > 0; })) return CELL_ETIMEDOUT;
        } else {
            s->cv.wait(lk, [&] { return s->val > 0; });
        }
        --s->val;
        return CELL_OK;
    }
    case 94: {   // post(id, count)
        auto s = kobj_get<KSema>((uint32_t)a(0));
        if (!s) return CELL_ESRCH;
        {
            std::lock_guard<std::mutex> lk(s->m);
            if (s->val + (int32_t)a(1) > s->max) return CELL_EBUSY;
            s->val += (int32_t)a(1);
        }
        s->cv.notify_all();
        return CELL_OK;
    }
    case 114: {   // get value(id, *val)
        auto s = kobj_get<KSema>((uint32_t)a(0));
        if (!s) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(s->m);
        w32((uint32_t)a(1), (uint32_t)s->val);
        return CELL_OK;
    }

    // ---- event flags ----
    case 82: {   // sys_event_flag_create(id*, attr*, init)
        auto f = std::make_shared<KEventFlag>();
        f->bits = a(2);
        w32((uint32_t)a(0), kobj_add(f, KT_EFLAG));
        return CELL_OK;
    }
    case 83: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 85: case 86: {   // wait(id, bits, mode, *result, timeout) / trywait(id, bits, mode, *result)
        auto f = kobj_get<KEventFlag>((uint32_t)a(0));
        if (!f) return CELL_ESRCH;
        uint64_t want = a(1);
        uint32_t mode = (uint32_t)a(2);
        auto ok = [&] { return (mode & EF_OR) ? (f->bits & want) != 0 : (f->bits & want) == want; };
        std::unique_lock<std::mutex> lk(f->m);
        if (num == 85 && !ok()) thread_blocking();
        if (num == 86) {
            if (!ok()) return CELL_EBUSY;
        } else if (a(4)) {
            if (!f->cv.wait_for(lk, std::chrono::microseconds(a(4)), ok)) return CELL_ETIMEDOUT;
        } else {
            f->cv.wait(lk, ok);
        }
        if (a(3)) w64((uint32_t)a(3), f->bits);
        if (mode & EF_CLEAR) f->bits &= ~want;
        if (mode & EF_CLEAR_ALL) f->bits = 0;
        return CELL_OK;
    }
    case 87: {   // set(id, bits)
        auto f = kobj_get<KEventFlag>((uint32_t)a(0));
        if (!f) return CELL_ESRCH;
        { std::lock_guard<std::mutex> lk(f->m); f->bits |= a(1); }
        f->cv.notify_all();
        return CELL_OK;
    }
    case 118: {   // clear(id, bits): bits &= mask
        auto f = kobj_get<KEventFlag>((uint32_t)a(0));
        if (!f) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(f->m);
        f->bits &= a(1);
        return CELL_OK;
    }
    case 139: {   // get(id, *bits)
        auto f = kobj_get<KEventFlag>((uint32_t)a(0));
        if (!f) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(f->m);
        w64((uint32_t)a(1), f->bits);
        return CELL_OK;
    }

    // ---- event queues / ports ----
    case 128: {   // sys_event_queue_create(id*, attr*, key, size)
        auto q = std::make_shared<KEventQueue>();
        q->key = a(2);
        q->size = a(3) ? (uint32_t)a(3) : 127;
        uint32_t id = kobj_add(q, KT_EQUEUE);
        if (q->key) event_queue_register_key(q->key, q);
        w32((uint32_t)a(0), id);
        return CELL_OK;
    }
    case 129: {
        auto q = kobj_get<KEventQueue>((uint32_t)a(0));
        if (!q) return CELL_ESRCH;
        { std::lock_guard<std::mutex> g(q->m); q->destroyed = true; }
        q->cv.notify_all();
        kobj_remove((uint32_t)a(0));
        return CELL_OK;
    }
    case 130: {   // receive(id, *event (unused on PS3: r4-r7 get the event), timeout)
        auto q = kobj_get<KEventQueue>((uint32_t)a(0));
        if (!q) return CELL_ESRCH;
        std::unique_lock<std::mutex> lk(q->m);
        auto ready = [&] { return !q->q.empty() || q->destroyed; };
        if (!ready()) thread_blocking();
        if (a(2)) {
            if (!q->cv.wait_for(lk, std::chrono::microseconds(a(2)), ready)) return CELL_ETIMEDOUT;
        } else {
            q->cv.wait(lk, ready);
        }
        if (q->destroyed) return CELL_ECANCELED;
        Event e = q->q.front();
        q->q.erase(q->q.begin());
        r[4] = e.source; r[5] = e.d1; r[6] = e.d2; r[7] = e.d3;
        return CELL_OK;
    }
    case 131: {   // tryreceive(id, event_array*, size, *number)
        auto q = kobj_get<KEventQueue>((uint32_t)a(0));
        if (!q) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(q->m);
        uint32_t n = 0, arr = (uint32_t)a(1);
        while (n < a(2) && !q->q.empty()) {
            Event e = q->q.front();
            q->q.erase(q->q.begin());
            w64(arr + n * 32, e.source); w64(arr + n * 32 + 8, e.d1); w64(arr + n * 32 + 16, e.d2); w64(arr + n * 32 + 24, e.d3);
            ++n;
        }
        w32((uint32_t)a(3), n);
        return CELL_OK;
    }
    case 133: {
        auto q = kobj_get<KEventQueue>((uint32_t)a(0));
        if (!q) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(q->m);
        q->q.clear();
        return CELL_OK;
    }
    case 134: {   // sys_event_port_create(id*, type, name)
        auto p = std::make_shared<KEventPort>();
        p->name = a(2);
        w32((uint32_t)a(0), kobj_add(p, KT_EPORT));
        return CELL_OK;
    }
    case 135: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 136: {   // connect_local(port, queue)
        auto p = kobj_get<KEventPort>((uint32_t)a(0));
        auto q = kobj_get<KEventQueue>((uint32_t)a(1));
        if (!p || !q) return CELL_ESRCH;
        p->queue = q;
        return CELL_OK;
    }
    case 137: { auto p = kobj_get<KEventPort>((uint32_t)a(0)); if (!p) return CELL_ESRCH; p->queue.reset(); return CELL_OK; }
    case 138: {   // send(port, d1, d2, d3)
        auto p = kobj_get<KEventPort>((uint32_t)a(0));
        if (!p) return CELL_ESRCH;
        if (!p->queue) return CELL_ENOTCONN;
        return p->queue->push({p->name ? p->name : ((uint64_t)1 << 32 | (uint32_t)a(0)), a(1), a(2), a(3)}) ? CELL_OK : CELL_EBUSY;
    }

    // ---- lwcond (kernel side) ----
    case 111: {   // _sys_lwcond_create(id*, lwmutex id, control, name)
        auto m = kobj_get<KMutex>((uint32_t)a(1));
        auto cv = std::make_shared<KCond>();
        cv->mx = m ? m : std::make_shared<KMutex>();
        w32((uint32_t)a(0), kobj_add(cv, KT_LWCOND));
        return CELL_OK;
    }
    case 112: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;

    // ---- rwlock (as a mutex: correct, if less parallel) ----
    case 120: { auto m = std::make_shared<KMutex>(); m->recursive = true; w32((uint32_t)a(0), kobj_add(m, KT_RWLOCK)); return CELL_OK; }
    case 121: return kobj_remove((uint32_t)a(0)) ? CELL_OK : CELL_ESRCH;
    case 122: case 125: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->lock(tid(), a(1)) : CELL_ESRCH; }
    case 123: case 126: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->trylock(tid()) : CELL_ESRCH; }
    case 124: case 127: { auto m = kobj_get<KMutex>((uint32_t)a(0)); return m ? m->unlock(tid()) : CELL_ESRCH; }

    // ---- memory ----
    case 348: {   // sys_memory_allocate(size, flags, *addr)
        uint32_t align = a(1) == 0x400 ? 0x100000 : 0x10000;   // SYS_MEMORY_PAGE_SIZE_1M / 64K
        uint32_t addr = mem_alloc_user((uint32_t)a(0), align);
        if (!addr) return CELL_ENOMEM;
        w32((uint32_t)a(2), addr);
        return CELL_OK;
    }
    case 350: {   // sys_memory_allocate_from_container(size, cid, flags, *addr)
        uint32_t addr = mem_alloc_user((uint32_t)a(0), a(2) == 0x400 ? 0x100000 : 0x10000);
        if (!addr) return CELL_ENOMEM;
        w32((uint32_t)a(3), addr);
        return CELL_OK;
    }
    case 349: mem_free_user((uint32_t)a(0)); return CELL_OK;
    case 351: {   // sys_memory_get_page_attribute(addr, attr*)
        w64((uint32_t)a(1), 0x40000ull);   // read/write
        w32((uint32_t)a(1) + 8, 0x10000);
        w32((uint32_t)a(1) + 12, 0);
        return CELL_OK;
    }
    case 352: {   // sys_memory_get_user_memory_size(info*): {total, available}
        w32((uint32_t)a(0), 213u << 20);
        w32((uint32_t)a(0) + 4, (uint32_t)((213ull << 20) - mem_user_used()));
        return CELL_OK;
    }
    case 324: case 341: {   // sys_memory_container_create(cid*, size)
        auto o = std::make_shared<KObj>();
        w32((uint32_t)a(0), kobj_add(o, KT_MEMCONT));
        return CELL_OK;
    }
    case 325: case 342: kobj_remove((uint32_t)a(0)); return CELL_OK;
    case 343: {   // sys_memory_container_get_size(info*, cid)
        w32((uint32_t)a(0), 64u << 20);
        w32((uint32_t)a(0) + 4, 64u << 20);
        return CELL_OK;
    }
    case 330: {   // sys_mmapper_allocate_address(size, flags, alignment, *addr)
        std::lock_guard<std::mutex> g(g_mmap_m);
        uint32_t al = a(2) ? (uint32_t)a(2) : 0x10000000;
        uint32_t addr = (g_mmap_next + al - 1) & ~(al - 1);
        if ((uint64_t)addr + a(0) > MEM_MMAP_END) return CELL_ENOMEM;
        g_mmap_next = addr + (uint32_t)a(0);
        w32((uint32_t)a(3), addr);
        return CELL_OK;
    }
    case 331: return CELL_OK;
    case 332: case 333: {   // sys_mmapper_allocate_shared_memory(ipc_key, size, flags, *mem_id) / _from_container
        auto s = std::make_shared<KShm>();
        s->size = (uint32_t)a(1);
        w32((uint32_t)(num == 332 ? a(3) : a(4)), kobj_add(s, KT_SHMEM));
        return CELL_OK;
    }
    case 337: case 334: {   // search_and_map(start, mem_id, flags, *addr) / map(addr, mem_id, flags)
        auto s = kobj_get<KShm>((uint32_t)a(1));
        if (!s) return CELL_ESRCH;
        std::lock_guard<std::mutex> g(g_mmap_m);
        uint32_t addr = num == 334 ? (uint32_t)a(0) : (g_mmap_next + 0xFFFF) & ~0xFFFFu;
        if (num == 337) g_mmap_next = addr + s->size;
        s->addr = addr;
        memset(PPUMEM + addr, 0, s->size);
        if (num == 337) w32((uint32_t)a(3), addr);
        return CELL_OK;
    }
    case 335: case 336: return CELL_OK;   // unmap, free shared memory

    // ---- TTY ----
    case 403: {   // sys_tty_write(ch, buf, len, *written)
        std::string s((const char*)mem((uint32_t)a(1)), (size_t)a(2));
        std::fprintf(stderr, "%s", s.c_str());
        if (a(3)) w32((uint32_t)a(3), (uint32_t)a(2));
        return CELL_OK;
    }
    case 402: if (a(3)) w32((uint32_t)a(3), 0); return CELL_OK;

    // ---- PRX: the EBOOT's own libraries were already linked by the loader ----
    case 461: case 486: case 484: return CELL_OK;
    case 480: case 481: case 482: case 483: log("PRX module syscall %u ignored", num); return CELL_ENOENT;

    // ---- misc ----
    case 988: case 989: return CELL_OK;   // sys_dbg_*
    case 871: return CELL_OK;
    case 32: return CELL_OK;   // sys_process_wait_for_child?
    }
    if (num >= 800 && num < 880) {
        bool handled = false;
        uint64_t v = fs_syscall(c, num, handled);
        if (handled) return v;
    }
    if (num >= 150 && num < 260) {
        bool handled = false;
        uint64_t v = spu_syscall(c, num, handled);
        if (handled) return v;
    }
    log("unhandled syscall %u (%llX, %llX, %llX)", num, (unsigned long long)a(0), (unsigned long long)a(1), (unsigned long long)a(2));
    return CELL_ENOSYS;
}

}  // namespace ps3

namespace ps3 {
// KILN_PS3_SYSLOG=n,n,...: those system calls logged with their arguments and results (desktop checks)
uint64_t lv2_syscall(PPU* c, uint32_t num) {
    static const char* list = getenv("KILN_PS3_SYSLOG");
    if (!list) return lv2_syscall_impl(c, num);
    bool on = false;
    for (const char* q = list; *q;) {
        if ((uint32_t)strtoul(q, (char**)&q, 10) == num) on = true;
        if (*q == ',') ++q; else break;
    }
    if (!on) return lv2_syscall_impl(c, num);
    uint64_t a0 = c->r[3], a1 = c->r[4], a2 = c->r[5], a3 = c->r[6];
    uint64_t r = lv2_syscall_impl(c, num);
    log("syscall %u (%llX, %llX, %llX, %llX) -> %llX", num, (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2,
        (unsigned long long)a3, (unsigned long long)r);
    return r;
}
}  // namespace ps3
