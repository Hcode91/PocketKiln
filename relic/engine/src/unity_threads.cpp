// PocketKiln - threads, locks and signals for the Unity host (see unity_threads.h).
//
// Locks live in the game's own memory, as on Android, and wait on real futexes there. A signal for a thread that is
// running guest code stops its CPU between two instructions; one for a thread that is blocked interrupts the wait with
// a real (empty) signal. Either way the guest handler then runs on that thread, below its current stack frame, with
// the registers laid out in memory where a collector finds them.
#include "unity_threads.h"

#include "abi.h"

#include <cerrno>
#include <climits>
#include <csignal>
#include <ctime>
#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

namespace po {

namespace {
constexpr int kWakeSignal = SIGUSR2;
constexpr uint32_t kTlsWords = 256, kFirstKey = 16;
constexpr int kSigSegv = 11, kSigPwr = 30;

struct SigAction { gaddr handler = 0; uint32_t mask = 0, flags = 0; };
std::mutex g_sig_mx;
SigAction g_actions[33];

struct Key { bool used = false; gaddr dtor = 0; };
std::mutex g_key_mx;
Key g_keys[kTlsWords];

std::mutex g_threads_mx;
std::map<uint32_t, std::shared_ptr<GuestThread::State>> g_threads;
uint32_t g_next_id = 1;
}  // namespace

struct GuestThread::State {
    Runtime *rt = nullptr;
    uint32_t id = 0;
    std::string name;
    std::unique_ptr<Cpu> cpu;
    gaddr stack = 0, tls = 0;
    uint32_t stack_size = 0;
    pid_t host_tid = 0;
    std::atomic<uint32_t> pending{0};  // bit n-1 = signal n; also a futex for sigsuspend
    std::atomic<uint32_t> mask{0};
    std::atomic<bool> started{false};
    uint32_t result = 0;
    bool detached = false;
    std::atomic<uint32_t> done{0};  // futex for pthread_join
    int priority = 0;
};

namespace {
using State = GuestThread::State;
thread_local State *t_self = nullptr;

int futex(const void *addr, int op, uint32_t val, const struct timespec *ts = nullptr, uint32_t bits = 0) {
    return static_cast<int>(syscall(SYS_futex, addr, op | FUTEX_PRIVATE_FLAG, val, ts, nullptr, bits));
}
std::atomic<uint32_t> &word(Runtime &rt, gaddr a) { return *rt.mem.ptr<std::atomic<uint32_t>>(a); }

struct Deadline { bool set = false, realtime = false; struct timespec ts{}; };
bool expired(const Deadline &d) {
    struct timespec now;
    clock_gettime(d.realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
    return now.tv_sec > d.ts.tv_sec || (now.tv_sec == d.ts.tv_sec && now.tv_nsec >= d.ts.tv_nsec);
}
// Wait until *a != v (or a wake, a signal, the deadline). Returns ETIMEDOUT or 0. Signals are handled before returning.
int wait_word(Cpu &c, const std::atomic<uint32_t> *a, uint32_t v, const Deadline &d) {
    int r = futex(a, FUTEX_WAIT_BITSET | (d.realtime ? FUTEX_CLOCK_REALTIME : 0), v, d.set ? &d.ts : nullptr,
                  FUTEX_BITSET_MATCH_ANY);
    int e = r < 0 ? errno : 0;
    deliver_signals(c);
    return e == ETIMEDOUT ? ETIMEDOUT : 0;
}
Deadline abs_deadline(Runtime &rt, gaddr ts, bool realtime) {
    Deadline d;
    d.set = true;
    d.realtime = realtime;
    d.ts.tv_sec = static_cast<int32_t>(rt.mem.read32(ts));
    d.ts.tv_nsec = static_cast<int32_t>(rt.mem.read32(ts + 4));
    return d;
}

// ---- mutexes: Android's layout. Bits 0-1 state (0 free, 1 held, 2 held and wanted), 2-12 recursion, 14-15 type,
// 16-31 owner. The static initialisers (0, 0x4000, 0x8000) are then right as they are.
constexpr uint32_t kType = 0xC000, kRecursive = 0x4000, kErrorCheck = 0x8000;
int mutex_lock(Cpu &c, gaddr m, bool try_only, const Deadline &d) {
    auto &w = word(c.rt, m);
    uint32_t me = t_self->id & 0xffff;
    uint32_t v = w.load(std::memory_order_relaxed), type = v & kType;
    if (type && (v & 3) && (v >> 16) == me) {
        if (type == kErrorCheck) return try_only ? EBUSY : EDEADLK;
        w.fetch_add(4);
        return 0;
    }
    uint32_t mine = type | (type ? me << 16 : 0);
    bool waited = false;
    for (;;) {
        v = w.load(std::memory_order_relaxed);
        if ((v & 3) == 0) {
            if (w.compare_exchange_weak(v, mine | (waited ? 2 : 1), std::memory_order_acquire)) return 0;
            continue;
        }
        if (try_only) return EBUSY;
        if (c.rt.stop_reason != StopReason::None) return 0;
        if ((v & 3) == 1) {
            if (!w.compare_exchange_weak(v, (v & ~3u) | 2)) continue;
            v = (v & ~3u) | 2;
        }
        waited = true;
        if (wait_word(c, &w, v, d) == ETIMEDOUT) return ETIMEDOUT;
    }
}
int mutex_unlock(Runtime &rt, gaddr m) {
    auto &w = word(rt, m);
    uint32_t v = w.load(std::memory_order_relaxed), type = v & kType;
    if (type) {
        if (!(v & 3) || (v >> 16) != (t_self->id & 0xffff)) return EPERM;
        if (v & 0x1ffc) { w.fetch_sub(4); return 0; }
    }
    v = w.exchange(type, std::memory_order_release);
    if ((v & 3) == 2) futex(&w, FUTEX_WAKE, 1);
    return 0;
}

int cond_wait(Cpu &c, gaddr cond, gaddr mutex, const Deadline &d) {
    auto &w = word(c.rt, cond);
    uint32_t v = w.load();
    mutex_unlock(c.rt, mutex);
    int r = 0;
    while (w.load() == v && c.rt.stop_reason == StopReason::None) {
        r = wait_word(c, &w, v, d);
        if (r) break;
        if (d.set && w.load() == v && expired(d)) { r = ETIMEDOUT; break; }
    }
    mutex_lock(c, mutex, false, {});
    return r;
}
void cond_wake(Runtime &rt, gaddr cond, int n) {
    auto &w = word(rt, cond);
    w.fetch_add(1);
    futex(&w, FUTEX_WAKE, static_cast<uint32_t>(n));
}

bool sem_try(std::atomic<uint32_t> &w) {
    uint32_t v = w.load();
    while (static_cast<int32_t>(v) > 0)
        if (w.compare_exchange_weak(v, v - 1)) return true;
    return false;
}

// ---- signals
int send_signal(State &t, int sig) {
    if (sig == 0) return 0;
    if (sig < 1 || sig > 32) return EINVAL;
    uint32_t bit = 1u << (sig - 1);
    t.pending.fetch_or(bit);
    futex(&t.pending, FUTEX_WAKE, INT_MAX);
    if (&t == t_self) return 0;  // delivered when this host call returns
    // Keep knocking until the thread has taken it: it may be just about to block.
    for (int i = 0; i < 4000 && (t.pending.load() & bit) && !(t.mask.load() & bit) && !t.done.load(); i++) {
        if (t.cpu) t.cpu->interrupt();
        if (t.host_tid) syscall(SYS_tgkill, getpid(), t.host_tid, kWakeSignal);
        std::this_thread::sleep_for(std::chrono::microseconds(i < 20 ? 20 : 250));
    }
    return 0;
}

// Run one handler with a Linux/ARM signal frame (siginfo + ucontext) below the current stack pointer.
void run_handler(Cpu &c, int sig, const SigAction &a, gaddr fault_addr) {
    Runtime &rt = c.rt;
    State &t = *t_self;
    uint32_t regs[16];
    for (int i = 0; i < 16; i++) regs[i] = c.reg(i);
    uint32_t cpsr = c.cpsr();
    gaddr frame = (regs[13] - 1200) & ~7u;
    gaddr info = frame, uc = frame + 128;
    std::memset(rt.mem.host(frame), 0, 128 + 744);
    rt.mem.write32(info, static_cast<uint32_t>(sig));
    rt.mem.write32(info + 8, sig == kSigSegv ? 1 : 0);
    rt.mem.write32(info + 12, fault_addr);
    for (int i = 0; i < 16; i++) rt.mem.write32(uc + 32 + 4 * i, regs[i]);
    rt.mem.write32(uc + 96, cpsr);
    rt.mem.write32(uc + 100, fault_addr);
    uint32_t old_mask = t.mask.load();
    rt.mem.write32(uc + 104, old_mask);
    t.mask = old_mask | a.mask | (1u << (sig - 1));
    c.call_at(frame, a.handler, {static_cast<uint32_t>(sig), info, uc});
    t.mask = old_mask;
    if (c.unwinding) return;
    // The handler may have changed where the thread continues (Mono does, to throw an exception).
    for (int i = 0; i < 16; i++) c.reg(i) = rt.mem.read32(uc + 32 + 4 * i);
    c.set_cpsr(rt.mem.read32(uc + 96));
}

void host_wake(int) {}

void thread_exit_dtors(Cpu &c) {
    for (int round = 0; round < 4; round++) {
        bool any = false;
        for (uint32_t k = kFirstKey; k < kTlsWords; k++) {
            uint32_t v = c.rt.mem.read32(c.tls + 4 * k);
            gaddr d;
            { std::lock_guard<std::mutex> lk(g_key_mx); d = g_keys[k].used ? g_keys[k].dtor : 0; }
            if (!v || !d) continue;
            c.rt.mem.write32(c.tls + 4 * k, 0);
            c.call(d, {v});
            any = true;
        }
        if (!any) break;
    }
}

std::shared_ptr<State> new_state(Runtime &rt, const std::string &name, uint32_t stack_size, bool main) {
    auto st = std::make_shared<State>();
    st->rt = &rt;
    st->name = name;
    st->stack_size = (std::max(stack_size, 0x40000u) + 0xffff) & ~0xffffu;
    st->stack = rt.map_pages(st->stack_size);
    st->tls = rt.malloc(kTlsWords * 4);
    std::memset(rt.mem.host(st->tls), 0, kTlsWords * 4);
    std::lock_guard<std::mutex> lk(g_threads_mx);
    st->id = g_next_id++;
    (void)main;
    g_threads[st->id] = st;
    return st;
}
void bind_state(State &st) {
    st.cpu = std::make_unique<Cpu>(*st.rt, st.stack + st.stack_size - 16);
    st.cpu->tls = st.tls;
    st.rt->mem.write32(st.tls, st.tls);
    st.rt->mem.write32(st.tls + 4, st.id);
    st.host_tid = static_cast<pid_t>(syscall(SYS_gettid));
    t_self = &st;
    st.started = true;
}
void release_state(const std::shared_ptr<State> &st, bool forget) {
    st->rt->unmap_pages(st->stack, st->stack_size);
    st->rt->free(st->tls);
    t_self = nullptr;
    st->cpu.reset();
    if (forget) {
        std::lock_guard<std::mutex> lk(g_threads_mx);
        g_threads.erase(st->id);
    }
    st->done = 1;
    futex(&st->done, FUTEX_WAKE, INT_MAX);
}
std::shared_ptr<State> find(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_threads_mx);
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : it->second;
}
uint32_t tid_of(uint32_t id) { return id == 1 ? static_cast<uint32_t>(getpid()) : static_cast<uint32_t>(getpid()) + id; }
}  // namespace

uint32_t guest_tid() { return t_self ? tid_of(t_self->id) : static_cast<uint32_t>(getpid()); }

GuestThread::GuestThread(Runtime &rt, const char *name, uint32_t stack_size, bool main)
    : st_(new_state(rt, name, stack_size, main)) {
    bind_state(*st_);
}
GuestThread::~GuestThread() {
    if (st_->rt->stop_reason == StopReason::None) thread_exit_dtors(*st_->cpu);
    release_state(st_, true);
}
Cpu &GuestThread::cpu() { return *st_->cpu; }

void deliver_signals(Cpu &c) {
    if (!t_self) return;
    for (;;) {
        uint32_t ready = t_self->pending.load() & ~t_self->mask.load();
        if (!ready || c.rt.stop_reason != StopReason::None || c.unwinding) return;
        int sig = __builtin_ctz(ready) + 1;
        SigAction a;
        { std::lock_guard<std::mutex> lk(g_sig_mx); a = g_actions[sig]; }
        t_self->pending.fetch_and(~(1u << (sig - 1)));
        if (a.handler > 1) run_handler(c, sig, a, 0);
    }
}

void register_unity_threads(Runtime &rt) {
    struct sigaction sa{};
    sa.sa_handler = host_wake;  // no SA_RESTART: a blocking call returns EINTR
    sigaction(kWakeSignal, &sa, nullptr);

    rt.on_interrupt = [](Cpu &c) { deliver_signals(c); };
    rt.on_fault = [](Cpu &c, gaddr addr) {
        SigAction a;
        { std::lock_guard<std::mutex> lk(g_sig_mx); a = g_actions[kSigSegv]; }
        char where[96];
        std::snprintf(where, sizeof where, "game touched unmapped memory at 0x%08x (pc 0x%08x, lr 0x%08x)", addr, c.reg(15), c.reg(14));
        if (a.handler <= 1 || !t_self || (t_self->mask.load() & (1u << (kSigSegv - 1)))) {
            c.rt.stop(StopReason::BadMemory, where);
            return;
        }
        if (c.rt.trace_faults) c.rt.log("%s", where);
        run_handler(c, kSigSegv, a, addr);
    };

    auto ok = [](Cpu &c) { c.ret(0); };
    // attributes: {flags, stack_base, stack_size, guard_size, policy, priority}
    rt.def("pthread_attr_init", [&rt](Cpu &c) {
        uint32_t v[6] = {0, 0, 1 << 20, 4096, 0, 0};
        std::memcpy(rt.mem.host(c.arg(0)), v, sizeof v);
        c.ret(0);
    });
    rt.def("pthread_attr_destroy", ok);
    rt.def("pthread_attr_setstacksize", [&rt](Cpu &c) { rt.mem.write32(c.arg(0) + 8, c.arg(1)); c.ret(0); });
    rt.def("pthread_attr_getstacksize", [&rt](Cpu &c) { rt.mem.write32(c.arg(1), rt.mem.read32(c.arg(0) + 8)); c.ret(0); });
    rt.def("pthread_attr_getstack", [&rt](Cpu &c) {
        rt.mem.write32(c.arg(1), rt.mem.read32(c.arg(0) + 4));
        rt.mem.write32(c.arg(2), rt.mem.read32(c.arg(0) + 8));
        c.ret(0);
    });
    rt.def("pthread_attr_setdetachstate", [&rt](Cpu &c) { rt.mem.write32(c.arg(0), c.arg(1) ? 1 : 0); c.ret(0); });
    rt.def("pthread_attr_getdetachstate", [&rt](Cpu &c) { rt.mem.write32(c.arg(1), rt.mem.read32(c.arg(0)) & 1); c.ret(0); });
    rt.def("pthread_attr_setschedparam", ok);
    rt.def("pthread_attr_setschedpolicy", ok);
    rt.def("pthread_getattr_np", [&rt](Cpu &c) {
        auto t = find(c.arg(0));
        if (!t) { c.ret(ESRCH); return; }
        uint32_t v[6] = {t->detached ? 1u : 0u, t->stack, t->stack_size, 4096, 0, 0};
        std::memcpy(rt.mem.host(c.arg(1)), v, sizeof v);
        c.ret(0);
    });
    rt.def("pthread_getschedparam", [&rt](Cpu &c) { rt.mem.write32(c.arg(1), 0); rt.mem.write32(c.arg(2), 0); c.ret(0); });
    rt.def("pthread_setschedparam", ok);
    rt.def("sched_get_priority_max", ok);
    rt.def("sched_get_priority_min", ok);
    rt.def("getpriority", ok);
    rt.def("setpriority", ok);
    rt.def("pthread_setname_np", ok);

    rt.def("pthread_self", [](Cpu &c) { c.ret(t_self->id); });
    rt.def("pthread_equal", [](Cpu &c) { c.ret(c.arg(0) == c.arg(1)); });
    rt.def("gettid", [](Cpu &c) { c.ret(guest_tid()); });

    rt.def("pthread_create", [&rt](Cpu &c) {
        gaddr out = c.arg(0), attr = c.arg(1), fn = c.arg(2), argp = c.arg(3);
        uint32_t stack = attr ? rt.mem.read32(attr + 8) : 1 << 20;
        auto st = new_state(rt, "game thread", stack, false);
        if (!st->stack) { c.ret(EAGAIN); return; }
        st->detached = attr && (rt.mem.read32(attr) & 1);
        st->mask = t_self->mask.load();
        if (rt.trace_threads) rt.log("game started thread %u (entry 0x%08x, %u KB stack)", st->id, fn, st->stack_size >> 10);
        rt.mem.write32(out, st->id);
        pthread_attr_t ha;
        pthread_attr_init(&ha);
        pthread_attr_setstacksize(&ha, 2 << 20);  // the host side needs little
        pthread_attr_setdetachstate(&ha, PTHREAD_CREATE_DETACHED);
        struct Start { std::shared_ptr<State> st; gaddr fn, arg; };
        auto *s = new Start{st, fn, argp};
        pthread_t h;
        int r = pthread_create(&h, &ha, [](void *p) -> void * {
            std::unique_ptr<Start> s(static_cast<Start *>(p));
            State &st = *s->st;
            pthread_setname_np(pthread_self(), "UnityGuest");
            bind_state(st);
            uint32_t r = static_cast<uint32_t>(st.cpu->call(s->fn, {s->arg}));
            if (st.cpu->unwinding) st.cpu->unwinding = false;
            else st.result = r;
            if (st.rt->stop_reason == StopReason::None) thread_exit_dtors(*st.cpu);
            release_state(s->st, st.detached);
            return nullptr;
        }, s);
        pthread_attr_destroy(&ha);
        if (r) { delete s; c.ret(EAGAIN); return; }
        c.ret(0);
    });
    rt.def("pthread_exit", [](Cpu &c) { t_self->result = c.arg(0); c.unwind_thread(); });
    rt.def("pthread_join", [&rt](Cpu &c) {
        auto t = find(c.arg(0));
        if (!t) { c.ret(ESRCH); return; }
        while (!t->done.load() && rt.stop_reason == StopReason::None) {
            futex(&t->done, FUTEX_WAIT, 0);
            deliver_signals(c);
        }
        { std::lock_guard<std::mutex> lk(g_threads_mx); g_threads.erase(t->id); }
        if (c.arg(1)) rt.mem.write32(c.arg(1), t->result);
        c.ret(0);
    });
    rt.def("pthread_detach", [](Cpu &c) {
        auto t = find(c.arg(0));
        if (!t) { c.ret(ESRCH); return; }
        t->detached = true;
        if (t->done.load()) { std::lock_guard<std::mutex> lk(g_threads_mx); g_threads.erase(t->id); }
        c.ret(0);
    });

    rt.def("pthread_once", [&rt](Cpu &c) {  // 0 not run, 1 running, 2 done
        auto &w = word(rt, c.arg(0));
        uint32_t v = 0;
        if (w.compare_exchange_strong(v, 1)) {
            c.call(c.arg(1));
            w = 2;
            futex(&w, FUTEX_WAKE, INT_MAX);
        } else while ((v = w.load()) != 2 && rt.stop_reason == StopReason::None) wait_word(c, &w, v, {});
        c.ret(0);
    });

    // keys: slots of the thread's TLS block, where Android has them too
    rt.def("pthread_key_create", [&rt](Cpu &c) {
        std::lock_guard<std::mutex> lk(g_key_mx);
        for (uint32_t k = kFirstKey; k < kTlsWords; k++) {
            if (g_keys[k].used) continue;
            g_keys[k] = {true, c.arg(1)};
            rt.mem.write32(c.arg(0), k);
            c.ret(0);
            return;
        }
        c.ret(EAGAIN);
    });
    rt.def("pthread_key_delete", [](Cpu &c) {
        std::lock_guard<std::mutex> lk(g_key_mx);
        uint32_t k = c.arg(0);
        if (k < kFirstKey || k >= kTlsWords || !g_keys[k].used) { c.ret(EINVAL); return; }
        g_keys[k] = {};
        std::lock_guard<std::mutex> lk2(g_threads_mx);
        for (auto &t : g_threads) if (!t.second->done.load()) c.rt.mem.write32(t.second->tls + 4 * k, 0);
        c.ret(0);
    });
    rt.def("pthread_getspecific", [&rt](Cpu &c) { uint32_t k = c.arg(0); c.ret(k < kTlsWords ? rt.mem.read32(t_self->tls + 4 * k) : 0); });
    rt.def("pthread_setspecific", [&rt](Cpu &c) {
        uint32_t k = c.arg(0);
        if (k < kFirstKey || k >= kTlsWords) { c.ret(EINVAL); return; }
        rt.mem.write32(t_self->tls + 4 * k, c.arg(1));
        c.ret(0);
    });
    // cleanup handlers: {next, routine, arg} records kept by the caller
    rt.def("__pthread_cleanup_push", [&rt](Cpu &c) {
        gaddr r = c.arg(0);
        rt.mem.write32(r, rt.mem.read32(t_self->tls + 20));
        rt.mem.write32(r + 4, c.arg(1));
        rt.mem.write32(r + 8, c.arg(2));
        rt.mem.write32(t_self->tls + 20, r);
    });
    rt.def("__pthread_cleanup_pop", [&rt](Cpu &c) {
        gaddr r = c.arg(0);
        uint32_t run = c.arg(1);
        rt.mem.write32(t_self->tls + 20, rt.mem.read32(r));
        if (run) c.call(rt.mem.read32(r + 4), {rt.mem.read32(r + 8)});
    });

    rt.def("pthread_mutexattr_init", [&rt](Cpu &c) { rt.mem.write32(c.arg(0), 0); c.ret(0); });
    rt.def("pthread_mutexattr_destroy", ok);
    rt.def("pthread_mutexattr_settype", [&rt](Cpu &c) { rt.mem.write32(c.arg(0), c.arg(1)); c.ret(0); });
    rt.def("pthread_mutexattr_gettype", [&rt](Cpu &c) { rt.mem.write32(c.arg(1), rt.mem.read32(c.arg(0)) & 15); c.ret(0); });
    rt.def("pthread_mutexattr_setpshared", ok);
    rt.def("pthread_mutex_init", [&rt](Cpu &c) {
        uint32_t type = c.arg(1) ? rt.mem.read32(c.arg(1)) & 15 : 0;
        rt.mem.write32(c.arg(0), type == 1 ? kRecursive : type == 2 ? kErrorCheck : 0);
        c.ret(0);
    });
    rt.def("pthread_mutex_destroy", ok);
    rt.def("pthread_mutex_lock", [](Cpu &c) { c.ret(static_cast<uint32_t>(mutex_lock(c, c.arg(0), false, {}))); });
    rt.def("pthread_mutex_trylock", [](Cpu &c) { c.ret(static_cast<uint32_t>(mutex_lock(c, c.arg(0), true, {}))); });
    rt.def("pthread_mutex_unlock", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(mutex_unlock(rt, c.arg(0)))); });

    rt.def("pthread_cond_init", [&rt](Cpu &c) { rt.mem.write32(c.arg(0), 0); c.ret(0); });
    rt.def("pthread_cond_destroy", ok);
    rt.def("pthread_condattr_init", ok);
    rt.def("pthread_condattr_destroy", ok);
    rt.def("pthread_cond_signal", [&rt](Cpu &c) { cond_wake(rt, c.arg(0), 1); c.ret(0); });
    rt.def("pthread_cond_broadcast", [&rt](Cpu &c) { cond_wake(rt, c.arg(0), INT_MAX); c.ret(0); });
    rt.def("pthread_cond_wait", [](Cpu &c) { c.ret(static_cast<uint32_t>(cond_wait(c, c.arg(0), c.arg(1), {}))); });
    rt.def("pthread_cond_timedwait", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(cond_wait(c, c.arg(0), c.arg(1), abs_deadline(rt, c.arg(2), true)))); });
    auto mono = [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(cond_wait(c, c.arg(0), c.arg(1), abs_deadline(rt, c.arg(2), false)))); };
    rt.def("pthread_cond_timedwait_monotonic_np", mono);
    rt.def("pthread_cond_timedwait_monotonic", mono);
    rt.def("pthread_cond_timedwait_relative_np", [&rt](Cpu &c) {
        Deadline d = abs_deadline(rt, c.arg(2), false);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        d.ts.tv_sec += now.tv_sec;
        d.ts.tv_nsec += now.tv_nsec;
        if (d.ts.tv_nsec >= 1000000000) { d.ts.tv_nsec -= 1000000000; d.ts.tv_sec++; }
        c.ret(static_cast<uint32_t>(cond_wait(c, c.arg(0), c.arg(1), d)));
    });

    rt.def("sem_init", [&rt](Cpu &c) { rt.mem.write32(c.arg(0), c.arg(2)); c.ret(0); });
    rt.def("sem_destroy", ok);
    rt.def("sem_getvalue", [&rt](Cpu &c) { rt.mem.write32(c.arg(1), rt.mem.read32(c.arg(0))); c.ret(0); });
    rt.def("sem_post", [&rt](Cpu &c) {
        auto &w = word(rt, c.arg(0));
        w.fetch_add(1);
        futex(&w, FUTEX_WAKE, 1);
        c.ret(0);
    });
    rt.def("sem_wait", [&rt](Cpu &c) {
        auto &w = word(rt, c.arg(0));
        while (!sem_try(w) && rt.stop_reason == StopReason::None) wait_word(c, &w, 0, {});
        c.ret(0);
    });
    rt.def("sem_trywait", [&rt](Cpu &c) {
        if (sem_try(word(rt, c.arg(0)))) { c.ret(0); return; }
        c.set_errno(EAGAIN);
        c.ret(static_cast<uint32_t>(-1));
    });
    rt.def("sem_timedwait", [&rt](Cpu &c) {
        auto &w = word(rt, c.arg(0));
        Deadline d = abs_deadline(rt, c.arg(1), true);
        while (!sem_try(w)) {
            if (wait_word(c, &w, 0, d) == ETIMEDOUT || expired(d)) {
                c.set_errno(ETIMEDOUT);
                c.ret(static_cast<uint32_t>(-1));
                return;
            }
        }
        c.ret(0);
    });

    // ---- signals
    rt.def("sigaction", [&rt](Cpu &c) {
        uint32_t sig = c.arg(0);
        if (sig < 1 || sig > 32) { c.set_errno(EINVAL); c.ret(static_cast<uint32_t>(-1)); return; }
        std::lock_guard<std::mutex> lk(g_sig_mx);
        SigAction old = g_actions[sig];
        if (gaddr n = c.arg(1)) g_actions[sig] = {rt.mem.read32(n), rt.mem.read32(n + 4), rt.mem.read32(n + 8)};
        if (gaddr o = c.arg(2)) {
            rt.mem.write32(o, old.handler);
            rt.mem.write32(o + 4, old.mask);
            rt.mem.write32(o + 8, old.flags);
            rt.mem.write32(o + 12, 0);
        }
        c.ret(0);
    });
    auto signal_fn = [](Cpu &c) {
        uint32_t sig = c.arg(0);
        if (sig < 1 || sig > 32) { c.ret(static_cast<uint32_t>(-1)); return; }
        std::lock_guard<std::mutex> lk(g_sig_mx);
        gaddr old = g_actions[sig].handler;
        g_actions[sig] = {c.arg(1), 0, 0};
        c.ret(old);
    };
    rt.def("bsd_signal", signal_fn);
    rt.def("signal", signal_fn);
    auto procmask = [&rt](Cpu &c) {
        uint32_t old = t_self->mask.load();
        if (c.arg(1)) {
            uint32_t s = rt.mem.read32(c.arg(1));
            t_self->mask = c.arg(0) == 0 ? old | s : c.arg(0) == 1 ? old & ~s : s;
        }
        if (c.arg(2)) rt.mem.write32(c.arg(2), old);
        c.ret(0);
        deliver_signals(c);
    };
    rt.def("pthread_sigmask", procmask);
    rt.def("sigprocmask", procmask);
    rt.def("sigsuspend", [&rt](Cpu &c) {
        State &t = *t_self;
        uint32_t old = t.mask.load(), use = rt.mem.read32(c.arg(0));
        t.mask = use;
        for (;;) {
            uint32_t p = t.pending.load();
            if ((p & ~use) || rt.stop_reason != StopReason::None) break;
            futex(&t.pending, FUTEX_WAIT, p);
        }
        c.set_errno(EINTR);
        c.ret(static_cast<uint32_t>(-1));
        deliver_signals(c);
        t.mask = old;
    });
    rt.def("pthread_kill", [](Cpu &c) {
        auto t = find(c.arg(0));
        if (!t || t->done.load()) { c.ret(ESRCH); return; }
        c.ret(static_cast<uint32_t>(send_signal(*t, static_cast<int>(c.arg(1)))));
        deliver_signals(c);
    });
    auto tkill = [](Cpu &c, uint32_t tid, uint32_t sig) {
        uint32_t pid = static_cast<uint32_t>(getpid());
        auto t = find(tid == pid ? 1 : tid - pid);
        if (!t) { c.set_errno(ESRCH); c.ret(static_cast<uint32_t>(-1)); return; }
        c.ret(static_cast<uint32_t>(send_signal(*t, static_cast<int>(sig))));
        deliver_signals(c);
    };
    rt.def("tkill", [tkill](Cpu &c) { tkill(c, c.arg(0), c.arg(1)); });
    rt.def("kill", [tkill](Cpu &c) { tkill(c, guest_tid(), c.arg(1)); });
    rt.def("raise", [tkill](Cpu &c) { tkill(c, guest_tid(), c.arg(0)); });

    // sleeping, interruptible
    auto sleep_for = [&rt](Cpu &c, struct timespec ts) {
        while (rt.stop_reason == StopReason::None && nanosleep(&ts, &ts) != 0 && errno == EINTR) deliver_signals(c);
        deliver_signals(c);
    };
    rt.def("nanosleep", [&rt, sleep_for](Cpu &c) {
        struct timespec ts{static_cast<int32_t>(rt.mem.read32(c.arg(0))), static_cast<int32_t>(rt.mem.read32(c.arg(0) + 4))};
        c.ret(0);
        sleep_for(c, ts);
    });
    rt.def("usleep", [sleep_for](Cpu &c) {
        uint32_t us = c.arg(0);
        c.ret(0);
        sleep_for(c, {static_cast<time_t>(us / 1000000), static_cast<long>(us % 1000000) * 1000});
    });
    rt.def("sleep", [sleep_for](Cpu &c) { uint32_t s = c.arg(0); c.ret(0); sleep_for(c, {static_cast<time_t>(s), 0}); });
}

}  // namespace po
