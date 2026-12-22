// PocketKiln PS2 runtime - the EE kernel: threads, semaphores, interrupt handlers, alarms and the system calls.
//
// Each guest thread runs on a host thread of its own, but only one runs at a time (the PS2 has one core and the
// kernel switches only at system calls and interrupts): the thread holding the baton runs, the rest wait on
// their condition variables. Interrupts are delivered at the points generated code checks in (backward branches)
// and while every thread waits; their handlers run on the current host thread with a context of their own.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace ps2 {

bool run_pending();

namespace {

using Clock = std::chrono::steady_clock;

enum { TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8, TS_WAITSUSPEND = 12, TS_DORMANT = 16 };
enum { WAIT_NONE = 0, WAIT_SLEEP = 1, WAIT_SEMA = 2 };

struct GThread {
    int id = 0;
    int status = TS_DORMANT, wait = WAIT_NONE, wait_sema = -1;
    int prio = 0, init_prio = 0;
    uint64_t seq = 0;                      // order among threads of the same priority
    uint32_t entry = 0, stack = 0, stack_size = 0, gp = 0, attr = 0, option = 0, arg = 0;
    int wakeups = 0;
    Ee ctx{};
    std::thread host;
    std::condition_variable cv;
    bool started_host = false;
};

struct GSema { int count = 0, max = 0, init = 0; uint32_t attr = 0, option = 0; std::deque<int> waiters; };
struct Handler { int id; uint32_t fn, arg, gp; bool enabled = true; };
struct Alarm { int id; uint64_t due_hsync; uint32_t fn, arg, gp; };

std::mutex g_mu;
std::map<int, GThread*> g_threads;
std::map<int, GSema> g_semas;
int g_next_thread = 1, g_next_sema = 1, g_next_handler = 1, g_next_alarm = 1;
uint64_t g_seq = 0;
int g_cur = 0;                         // the thread holding the baton
bool g_dispatch_off = false;
std::map<int, std::vector<Handler>> g_intc_handlers, g_dmac_handlers;
std::vector<Alarm> g_alarms;
bool g_resched = false;
int g_in_handler = 0;
uint32_t g_heap_start = 0, g_heap_end = 0;
uint32_t g_args = 0;
std::string g_argv0;
uint32_t g_osd_config = (1u << 13) | (1u << 16);   // config version 1, English, 4:3
constexpr uint32_t SYSCALL_TABLE = 0x00011000;   // the kernel's table of system call handlers, in kernel memory

Clock::time_point g_boot;
uint64_t g_vsync_count = 0;
double g_frame_s = 1.0 / 50.0;           // PAL
bool g_vblank_in = false;
Clock::time_point g_next_vstart, g_next_vend;

Ee g_ictx;                               // the context interrupt handlers run in
constexpr uint32_t ISTACK_TOP = 0x00078000;

GThread* cur() { return g_threads.count(g_cur) ? g_threads[g_cur] : nullptr; }

int sx(uint64_t v) { return (int)(int32_t)(uint32_t)v; }

// the best ready thread (lowest priority number, then oldest)
GThread* pick() {
    GThread* best = nullptr;
    for (auto& [id, t] : g_threads)
        if (t->status == TS_READY || t->status == TS_RUN)
            if (!best || t->prio < best->prio || (t->prio == best->prio && t->seq < best->seq)) best = t;
    return best;
}

void run_handlers(std::vector<Handler>& hs, int cause) {
    for (auto& h : hs) {
        if (!h.enabled) continue;
        Ee saved = g_ictx;
        g_ictx = Ee{};
        g_ictx.id = -1;
        g_ictx.r[4].d[0] = (uint64_t)cause;
        g_ictx.r[5].d[0] = h.arg;
        g_ictx.r[28].d[0] = SX32(h.gp);
        g_ictx.r[29].d[0] = ISTACK_TOP - 0x100 - 0x2000 * (uint32_t)g_in_handler;
        g_ictx.r[31].d[0] = EXIT_MAGIC;
        g_ictx.budget = 1 << 30;
        g_in_handler++;
        if (g_trace >= 2) log("handler %08X (cause %d)", h.fn, cause);
        run_at(&g_ictx, h.fn);
        g_in_handler--;
        g_ictx = saved;
    }
}

uint64_t hsyncs() {   // PAL: 15625 a second
    return (uint64_t)(std::chrono::duration<double>(Clock::now() - g_boot).count() * 15625.0);
}

// interrupts whose time has come; true if any handler ran
bool deliver() {
    bool ran = false;
    if (g_gs_irq.load(std::memory_order_relaxed) && g_gs_irq.exchange(false)) raise_intc(0);
    auto now = Clock::now();
    if (!g_vblank_in && now >= g_next_vstart) {
        g_vblank_in = true;
        g_vsync_count++;
        hw_vsync(true);
        pad_vsync();
        mt_present();
        g_next_vend = g_next_vstart + std::chrono::microseconds((int)(g_frame_s * 1e6 * 0.08));
        g_next_vstart += std::chrono::microseconds((int)(g_frame_s * 1e6));
        if (now > g_next_vstart + std::chrono::milliseconds(200)) g_next_vstart = now;   // fell far behind: don't run a backlog
        raise_intc(2);
        ran = true;
        if (g_trace >= 1 && g_vsync_count % 500 == 0) {   // the threads' states, now and then
            std::string h;
            for (auto& [id, t] : g_threads) {
                char b[64];
                snprintf(b, sizeof b, " %d:%s%d/p%d/w%d", id, t->status == TS_RUN ? "run" : t->status == TS_READY ? "ready" : t->status == TS_WAIT ? (t->wait == WAIT_SEMA ? "sema" : "sleep") : "other", t->wait == WAIT_SEMA ? t->wait_sema : t->status, t->prio, t->wakeups);
                h += b;
            }
            log("threads:%s", h.c_str());
        }
    }
    if (g_vblank_in && now >= g_next_vend) {
        g_vblank_in = false;
        hw_vsync(false);
        raise_intc(3);
        ran = true;
    }
    iop_poll();
    timers_poll();
    if (run_pending()) ran = true;
    if (!g_alarms.empty()) {
        uint64_t h = hsyncs();
        for (size_t i = 0; i < g_alarms.size();) {
            if (g_alarms[i].due_hsync <= h) {
                Alarm a = g_alarms[i];
                g_alarms.erase(g_alarms.begin() + (long)i);
                Handler hd{a.id, a.fn, a.arg, a.gp};
                std::vector<Handler> one{hd};
                // alarm handlers: (alarm id, scheduled time, arg)
                Ee saved = g_ictx;
                g_ictx = Ee{};
                g_ictx.id = -1;
                g_ictx.r[4].d[0] = (uint64_t)a.id;
                g_ictx.r[5].d[0] = (uint16_t)a.due_hsync;
                g_ictx.r[6].d[0] = a.arg;
                g_ictx.r[28].d[0] = SX32(a.gp);
                g_ictx.r[29].d[0] = ISTACK_TOP - 0x100;
                g_ictx.r[31].d[0] = EXIT_MAGIC;
                g_ictx.budget = 1 << 30;
                g_in_handler++;
                run_at(&g_ictx, a.fn);
                g_in_handler--;
                g_ictx = saved;
                ran = true;
            } else {
                ++i;
            }
        }
    }
    return ran;
}

// hand the baton to the best thread; returns when the caller (self) runs again
void reschedule(std::unique_lock<std::mutex>& lk) {
    GThread* self = cur();
    for (;;) {
        GThread* next = pick();
        if (!next) {
            // nothing to run: wait for the next interrupt and deliver it
            lk.unlock();
            auto until = g_vblank_in ? g_next_vend : g_next_vstart;
            std::this_thread::sleep_until(std::min(until, Clock::now() + std::chrono::milliseconds(2)));
            deliver();
            lk.lock();
            continue;
        }
        if (self && self->status == TS_RUN && next != self) self->status = TS_READY;
        next->status = TS_RUN;
        if (next == self) return;
        g_cur = next->id;
        if (!next->started_host) {
            next->started_host = true;
            GThread* t = next;
            t->host = std::thread([t] {
                {
                    std::unique_lock<std::mutex> l(g_mu);
                    t->cv.wait(l, [t] { return g_cur == t->id; });
                }
                Ee* c = &t->ctx;
                run_at(c, t->entry);
                syscall(&t->ctx, 0x23);   // returned from its entry: ExitThread
            });
            t->host.detach();
        }
        next->cv.notify_all();
        if (!self) return;
        self->cv.wait(lk, [self] { return g_cur == self->id; });
        return;
    }
}

void wait_here(GThread* t, int why, int sema = -1) {
    std::unique_lock<std::mutex> lk(g_mu);
    t->status = TS_WAIT;
    t->wait = why;
    t->wait_sema = sema;
    reschedule(lk);
}

void make_ready(GThread* t) {
    t->status = (t->status & TS_SUSPEND) ? TS_SUSPEND : TS_READY;
    t->wait = WAIT_NONE;
    t->seq = ++g_seq;
    GThread* c = cur();
    if (c && t->prio < c->prio) g_resched = true;
}

void maybe_preempt() {
    if (!g_resched || g_in_handler || g_dispatch_off) return;
    g_resched = false;
    std::unique_lock<std::mutex> lk(g_mu);
    GThread* c = cur();
    if (c) { c->status = TS_READY; c->seq = 0; }   // keeps its place at the front of its priority
    reschedule(lk);
}

int sema_signal(int id) {
    auto it = g_semas.find(id);
    if (it == g_semas.end()) return -1;
    GSema& s = it->second;
    if (!s.waiters.empty()) {
        int tid = s.waiters.front();
        s.waiters.pop_front();
        if (g_threads.count(tid)) make_ready(g_threads[tid]);
    } else {
        s.count++;
    }
    return id;
}

} // namespace

uint64_t cycles() {
    return (uint64_t)(std::chrono::duration<double>(Clock::now() - g_boot).count() * 294912000.0);
}

int current_thread() { return g_cur; }
void request_reschedule() { g_resched = true; }

// interrupts are raised here and their handlers run at the next delivery point (not inside the hardware access
// that caused them, which may be in a section with interrupts off)
uint32_t g_pend_intc = 0, g_pend_dmac = 0;

void raise_intc(int line) {
    g_intc_stat |= 1u << line;
    g_pend_intc |= 1u << line;
}

void raise_dmac(int ch) {
    g_dmac_stat |= 1u << ch;
    g_pend_dmac |= 1u << ch;
}

// A line that is masked (or has no handler yet) keeps its interrupt: like the hardware's status bit, it fires once
// the line is enabled, unless the game acknowledges it in I_STAT / D_STAT first.
bool run_pending() {
    bool ran = false;
    for (;;) {
        bool any = false;
        for (int line = 0; line < 15; ++line) {
            if (!(g_pend_intc & (1u << line)) || !(g_intc_mask & (1u << line))) continue;
            auto it = g_intc_handlers.find(line);
            if (it == g_intc_handlers.end() || it->second.empty()) continue;
            g_pend_intc &= ~(1u << line);
            run_handlers(it->second, line);
            any = true;
        }
        for (int ch = 0; ch < 10; ++ch) {
            if (!(g_pend_dmac & (1u << ch)) || !(g_dmac_stat & (1u << (16 + ch)))) continue;
            auto it = g_dmac_handlers.find(ch);
            if (it == g_dmac_handlers.end() || it->second.empty()) continue;
            g_pend_dmac &= ~(1u << ch);
            run_handlers(it->second, ch);
            any = true;
        }
        if (!any) return ran;
        ran = true;
    }
}

void tick(Ee* c) {
    c->budget = 20000;
    if (g_in_handler || !g_eie) return;
    deliver();
    maybe_preempt();
}

void wait_events() {
    if (g_in_handler) return;
    std::unique_lock<std::mutex> lk(g_mu);
    lk.unlock();
    auto until = g_vblank_in ? g_next_vend : g_next_vstart;
    std::this_thread::sleep_until(std::min(until, Clock::now() + std::chrono::milliseconds(2)));
    deliver();
    maybe_preempt();
}

void kernel_init(uint32_t entry, uint32_t gp, const std::string& argv0) {
    g_boot = Clock::now();
    g_next_vstart = g_boot + std::chrono::milliseconds(20);
    g_argv0 = argv0;
    GThread* t = new GThread;
    t->id = g_next_thread++;
    t->status = TS_RUN;
    t->prio = t->init_prio = 0;
    t->entry = entry;
    t->gp = gp;
    t->ctx.id = t->id;
    t->ctx.budget = 20000;
    t->started_host = true;
    g_threads[t->id] = t;
    g_cur = t->id;
}

void kernel_run() {
    GThread* t = g_threads[1];
    run_at(&t->ctx, t->entry);
    log("the main thread returned");
}

void syscall(Ee* c, int n) {
    auto A = [&](int i) { return (uint32_t)c->r[4 + i].d[0]; };
    auto ret = [&](int64_t v) { c->r[2].d[0] = (uint64_t)v; };
    GThread* me = cur();
    int an = n < 0 ? -n : n;   // the i- forms (called from handlers) do the same here
    // handlers the game installed (SetSyscall, or written into the table in kernel memory as games do)
    if (uint32_t us = n >= 0 && n < 256 ? r32(SYSCALL_TABLE + 4 * (uint32_t)n) : 0) {
        if (g_trace >= 2) log("game system call %X -> %08X", n, us);
        uint32_t ra = (uint32_t)c->r[31].d[0];
        ee_call(c, us);
        c->r[31].d[0] = SX32(ra);
        return;
    }
    if (g_trace >= 1 && an != 0x7A && an != 0x76 && an != 0x2F && an != 0x7C) log("syscall %s%02X (%08X, %08X, %08X, %08X) thread %d", n < 0 ? "-" : "", an, A(0), A(1), A(2), A(3), c->id);
    switch (an) {
    case 0x02:                                                        // SetGsCrt(interlace, mode, ffmd): SMODE2
        mt_write_priv(0x12000020, (c->r[4].d[0] & 1) | (c->r[6].d[0] & 1) << 1);
        ret(0);
        return;
    case 0x04: log("Exit(%d)", (int)A(0)); std::fflush(stderr); std::_Exit(0);
    case 0x06: case 0x07: fatal("LoadExecPS2 / ExecPS2: %s", A(0) ? cstr(A(0)).c_str() : "?");
    case 0x10: case 0x12: {                                           // AddIntcHandler / AddDmacHandler(cause, fn, next, arg)
        Handler h{g_next_handler++, A(1), A(3), (uint32_t)c->r[28].d[0]};
        auto& m = an == 0x10 ? g_intc_handlers : g_dmac_handlers;
        if ((int)A(2) < 0) m[(int)A(0)].push_back(h); else m[(int)A(0)].insert(m[(int)A(0)].begin(), h);
        ret(h.id);
        return;
    }
    case 0x11: case 0x13: {                                           // Remove*Handler(cause, id)
        auto& v = (an == 0x11 ? g_intc_handlers : g_dmac_handlers)[(int)A(0)];
        for (size_t i = 0; i < v.size(); ++i) if (v[i].id == (int)A(1)) { v.erase(v.begin() + (long)i); break; }
        ret(0);
        return;
    }
    case 0x14: g_intc_mask |= 1u << A(0); ret(1); return;           // _EnableIntc
    case 0x15: g_intc_mask &= ~(1u << A(0)); ret(1); return;
    case 0x16: g_dmac_stat |= 1u << (16 + A(0)); ret(1); return;    // _EnableDmac
    case 0x17: g_dmac_stat &= ~(1u << (16 + A(0))); ret(1); return;
    case 0x18: {                                                      // SetAlarm(time, fn, arg)
        Alarm a{g_next_alarm++, hsyncs() + (uint16_t)A(0), A(1), A(2), (uint32_t)c->r[28].d[0]};
        g_alarms.push_back(a);
        ret(a.id);
        return;
    }
    case 0x19: case 0x1F: {                                           // ReleaseAlarm
        for (size_t i = 0; i < g_alarms.size(); ++i) if (g_alarms[i].id == (int)A(0)) { g_alarms.erase(g_alarms.begin() + (long)i); break; }
        ret(0);
        return;
    }
    case 0x20: {                                                      // CreateThread(param)
        uint32_t p = A(0);
        GThread* t = new GThread;
        t->id = g_next_thread++;
        t->status = TS_DORMANT;
        t->attr = r32(p);
        t->entry = r32(p + 4);
        t->stack = r32(p + 8);
        t->stack_size = r32(p + 12);
        t->gp = r32(p + 16);
        t->prio = t->init_prio = (int)r32(p + 20);
        t->option = r32(p + 24);
        g_threads[t->id] = t;
        if (g_trace >= 1) log("  thread %d: entry %08X stack %08X+%X prio %d", t->id, t->entry, t->stack, t->stack_size, t->prio);
        ret(t->id);
        return;
    }
    case 0x21: {                                                      // DeleteThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end() || it->second->status != TS_DORMANT) { ret(-1); return; }
        g_threads.erase(it);   // its host thread (if any) has finished
        ret(A(0));
        return;
    }
    case 0x22: {                                                      // StartThread(id, arg)
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end() || it->second->status != TS_DORMANT) { ret(-1); return; }
        GThread* t = it->second;
        t->ctx = Ee{};
        t->ctx.id = t->id;
        t->ctx.budget = 20000;
        t->ctx.r[4].d[0] = A(1);
        t->ctx.r[28].d[0] = SX32(t->gp);
        t->ctx.r[29].d[0] = SX32(t->stack + t->stack_size - 0x2A0);
        t->ctx.r[31].d[0] = EXIT_MAGIC;
        t->prio = t->init_prio;
        t->wakeups = 0;
        t->started_host = false;
        make_ready(t);
        ret(t->id);
        maybe_preempt();
        return;
    }
    case 0x23: case 0x24: {                                           // ExitThread / ExitDeleteThread
        int id = me ? me->id : 0;
        if (g_trace >= 1) log("thread %d exits", id);
        std::unique_lock<std::mutex> lk(g_mu);
        if (me) {
            me->status = TS_DORMANT;
            if (an == 0x24) g_threads.erase(id);
        }
        // hand on the baton; this host thread then parks for good (a new StartThread makes a new one)
        g_cur = 0;
        reschedule(lk);
        if (id == 1) log("the main thread exited");
        std::condition_variable never;
        never.wait(lk, [] { return false; });
        return;
    }
    case 0x25: case 0x26: {                                           // TerminateThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end() || it->second == me) { ret(-1); return; }
        GThread* t = it->second;
        if (t->wait == WAIT_SEMA && g_semas.count(t->wait_sema)) {
            auto& w = g_semas[t->wait_sema].waiters;
            for (size_t i = 0; i < w.size(); ++i) if (w[i] == t->id) { w.erase(w.begin() + (long)i); break; }
        }
        t->status = TS_DORMANT;
        t->wait = WAIT_NONE;
        // its host thread stays parked on its condition variable; a new start makes a new one
        ret(A(0));
        return;
    }
    case 0x27: g_dispatch_off = true; ret(0); return;
    case 0x28: g_dispatch_off = false; ret(0); maybe_preempt(); return;
    case 0x29: case 0x2A: {                                           // ChangeThreadPriority(id, prio)
        int id = A(0) ? (int)A(0) : g_cur;
        auto it = g_threads.find(id);
        if (it == g_threads.end()) { ret(-1); return; }
        int old = it->second->prio;
        it->second->prio = (int)A(1);
        if (it->second->status == TS_READY) it->second->seq = ++g_seq;
        ret(old);
        if (it->second == me) { if (me->prio > old) g_resched = true; } else if (it->second->status == TS_READY && me && (int)A(1) < me->prio) g_resched = true;
        if (n > 0) maybe_preempt();
        return;
    }
    case 0x2B: case 0x2C: {                                           // RotateThreadReadyQueue(prio)
        int p = (int)A(0);
        for (auto& [id, t] : g_threads) if ((t->status == TS_READY || t->status == TS_RUN) && t->prio == p) t->seq = ++g_seq;
        ret(0);
        if (n > 0 && me && me->prio == p) {
            std::unique_lock<std::mutex> lk(g_mu);
            me->status = TS_READY;
            reschedule(lk);
        }
        return;
    }
    case 0x2D: case 0x2E: {                                           // ReleaseWaitThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end() || it->second->status != TS_WAIT) { ret(-1); return; }
        GThread* t = it->second;
        if (t->wait == WAIT_SEMA && g_semas.count(t->wait_sema)) {
            auto& w = g_semas[t->wait_sema].waiters;
            for (size_t i = 0; i < w.size(); ++i) if (w[i] == t->id) { w.erase(w.begin() + (long)i); break; }
        }
        t->ctx.r[2].d[0] = (uint64_t)-1;
        make_ready(t);
        ret(A(0));
        if (n > 0) maybe_preempt();
        return;
    }
    case 0x2F: ret(g_cur); return;                                    // GetThreadId
    case 0x30: case 0x31: {                                           // ReferThreadStatus(id, info)
        int id = A(0) ? (int)A(0) : g_cur;
        auto it = g_threads.find(id);
        if (it == g_threads.end()) { ret(-1); return; }
        GThread* t = it->second;
        uint32_t p = A(1);
        if (p) {
            w32(p, (uint32_t)t->status);
            w32(p + 4, t->entry);
            w32(p + 8, t->stack);
            w32(p + 12, t->stack_size);
            w32(p + 16, t->gp);
            w32(p + 20, (uint32_t)t->init_prio);
            w32(p + 24, (uint32_t)t->prio);
            w32(p + 28, t->attr);
            w32(p + 32, t->option);
            w32(p + 36, (uint32_t)t->wait);
            w32(p + 40, (uint32_t)t->wait_sema);
            w32(p + 44, (uint32_t)t->wakeups);
        }
        ret(t->status);
        return;
    }
    case 0x32: {                                                      // SleepThread
        if (me->wakeups > 0) { me->wakeups--; ret(g_cur); return; }
        wait_here(me, WAIT_SLEEP);
        ret(g_cur);
        return;
    }
    case 0x33: case 0x34: {                                           // WakeupThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end()) { ret(-1); return; }
        GThread* t = it->second;
        if ((t->status & TS_WAIT) && t->wait == WAIT_SLEEP) make_ready(t);   // a suspended sleeper stops sleeping, stays suspended
        else t->wakeups++;
        ret(A(0));
        if (n > 0) maybe_preempt();
        return;
    }
    case 0x35: case 0x36: {                                           // CancelWakeupThread
        int id = A(0) ? (int)A(0) : g_cur;
        auto it = g_threads.find(id);
        if (it == g_threads.end()) { ret(-1); return; }
        ret(it->second->wakeups);
        it->second->wakeups = 0;
        return;
    }
    case 0x37: case 0x38: {                                           // SuspendThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end() || it->second == me) { ret(-1); return; }
        it->second->status |= TS_SUSPEND;
        if (it->second->status == (TS_READY | TS_SUSPEND)) it->second->status = TS_SUSPEND;
        ret(A(0));
        return;
    }
    case 0x39: case 0x3A: {                                           // ResumeThread
        auto it = g_threads.find((int)A(0));
        if (it == g_threads.end()) { ret(-1); return; }
        GThread* t = it->second;
        if (t->status == TS_SUSPEND) { t->status = TS_READY; make_ready(t); }   // (make_ready keeps a suspension)
        else if (t->status == TS_WAITSUSPEND) t->status = TS_WAIT;
        ret(A(0));
        if (n > 0) maybe_preempt();
        return;
    }
    case 0x3C: {                                                      // SetupThread(gp, stack, size, args, root)
        uint32_t stack = A(1), size = A(2), args = A(3);
        if (stack == 0xFFFFFFFFu) stack = 0x02000000 - size;
        me->stack = stack;
        me->stack_size = size;
        me->gp = A(0);
        g_args = args;
        if (args) {
            // argc, argv[]: the strings after the pointers
            w32(args, 1);
            w32(args + 4, args + 16);
            w32(args + 8, 0);
            std::memcpy(ram(args + 16), g_argv0.c_str(), g_argv0.size() + 1);
        }
        ret(SX32(stack + size - 0x2A0));
        return;
    }
    case 0x3D: g_heap_start = A(0); g_heap_end = (int)A(1) == -1 ? me->stack : A(0) + A(1); ret(SX32(g_heap_end)); return;   // SetupHeap
    case 0x3E: ret(SX32(g_heap_end)); return;                         // EndOfHeap
    case 0x40: {                                                      // CreateSema(param)
        uint32_t p = A(0);
        GSema s;
        s.count = (int)r32(p);
        s.max = (int)r32(p + 4);
        s.init = (int)r32(p + 8);
        s.attr = r32(p + 16);
        s.option = r32(p + 20);
        s.count = s.init;
        int id = g_next_sema++;
        g_semas[id] = s;
        ret(id);
        return;
    }
    case 0x41: {                                                      // DeleteSema: waiters wake with an error
        auto it = g_semas.find((int)A(0));
        if (it == g_semas.end()) { ret(-1); return; }
        for (int tid : it->second.waiters) if (g_threads.count(tid)) { g_threads[tid]->ctx.r[2].d[0] = (uint64_t)-1; make_ready(g_threads[tid]); }
        g_semas.erase(it);
        ret(A(0));
        if (n > 0) maybe_preempt();
        return;
    }
    case 0x42: case 0x43: ret(sema_signal((int)A(0))); if (n > 0) maybe_preempt(); return;   // SignalSema
    case 0x44: {                                                      // WaitSema
        auto it = g_semas.find((int)A(0));
        if (it == g_semas.end()) { ret(-1); return; }
        if (it->second.count > 0) { it->second.count--; ret(A(0)); return; }
        if (g_in_handler) { ret(-1); return; }
        it->second.waiters.push_back(me->id);
        c->r[2].d[0] = A(0);
        wait_here(me, WAIT_SEMA, (int)A(0));
        return;   // v0 set before waiting (or -1 by a delete / release)
    }
    case 0x45: case 0x46: {                                           // PollSema
        auto it = g_semas.find((int)A(0));
        if (it == g_semas.end() || it->second.count <= 0) { ret(-1); return; }
        it->second.count--;
        ret(A(0));
        return;
    }
    case 0x47: case 0x48: {                                           // ReferSemaStatus(id, info)
        auto it = g_semas.find((int)A(0));
        if (it == g_semas.end()) { ret(-1); return; }
        uint32_t p = A(1);
        w32(p, (uint32_t)it->second.count);
        w32(p + 4, (uint32_t)it->second.max);
        w32(p + 8, (uint32_t)it->second.init);
        w32(p + 12, (uint32_t)it->second.waiters.size());
        w32(p + 16, it->second.attr);
        w32(p + 20, it->second.option);
        ret(A(0));
        return;
    }
    case 0x4B: w32(A(0), g_osd_config); ret(0); return;              // GetOsdConfigParam
    case 0x4A: g_osd_config = r32(A(0)); ret(0); return;             // SetOsdConfigParam (kept: a newer kernel's)
    case 0x4C: case 0x4D: ret(0); return;
    case 0x64: case 0x68: ret(0); return;                             // FlushCache / ...
    case 0x70: ret(0); return;                                        // GsGetIMR
    case 0x71: ret(0); return;                                        // GsPutIMR
    case 0x73: ret(0); return;                                        // SetVSyncFlag
    case 0x74:   // SetSyscall: a handler of the game's (kernel mode). Code the game's library copies into kernel
                 // memory (patches for older kernels) isn't taken: what it adds is done here.
        if (!(A(1) & 0x80000000u)) w32(SYSCALL_TABLE + 4 * (A(0) & 0xFF), A(1));
        else if (g_trace >= 1) log("  (kernel patch for system call %X left out)", A(0));
        ret(0);
        return;
    case 0x5B: ret(0); return;   // the game's kernel-patch helper (see SetSyscall)
    case 0x76: ret(-1); return;                                       // SifDmaStat: done (negative)
    case 0x77: ret(sif_set_dma(A(0), (int)A(1))); return;             // SifSetDma
    case 0x78: ret(0); return;                                        // SifSetDChain
    case 0x79: sif_set_reg(A(0), A(1)); ret(1); return;
    case 0x7A: ret(SX32(sif_get_reg(A(0)))); return;
    case 0x7C:                                                        // Deci2Call: the debug link
        if (A(0) == 0x10) {   // kputs: the game's debug output
            std::string t = cstr(r32(A(1)), 4096);
            while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
            if (!t.empty()) log("game: %s", t.c_str());
            ret(0);
            return;
        }
        ret(-1);   // no debugger: opening a link fails, so the game's library writes with kputs or not at all
        return;
    case 0x7D: ret(0); return;                                        // PSMode
    case 0x7E: ret(0); return;                                        // MachineType
    case 0x7F: ret(0x02000000); return;                               // GetMemorySize
    case 0x01: case 0x03: ret(0); return;
    case 0x05: ret(0); return;
    case 0x1A: g_intc_mask |= 1u << A(0); ret(1); return;            // iEnableIntc
    case 0x1B: g_intc_mask &= ~(1u << A(0)); ret(1); return;
    case 0x1C: g_dmac_stat |= 1u << (16 + A(0)); ret(1); return;
    case 0x1D: g_dmac_stat &= ~(1u << (16 + A(0))); ret(1); return;
    default:
        log("system call %s%02X not done yet (a0 %08X) thread %d", n < 0 ? "-" : "", an, A(0), c->id);
        ret(0);
        return;
    }
}

} // namespace ps2
