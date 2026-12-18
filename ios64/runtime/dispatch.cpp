// PocketKiln - 64-bit iPhone games: blocks (the Blocks runtime in libSystem) and a small libdispatch.
// Blocks follow the published Block ABI (clang's "Block Implementation Specification"). Dispatch queues are
// threads: the main queue is drained by the game's main loop (dispatch_drain_main), a serial queue has one worker,
// and the global and concurrent queues share a pool.
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ios64 {

// ------------------------------------------------------------------ blocks
struct BlockDesc { unsigned long reserved, size; void (*copy)(void*, const void*); void (*dispose)(const void*); };
struct Block { void* isa; int32_t flags, reserved; void (*invoke)(void*, ...); BlockDesc* desc; };
enum : int32_t {
    BLOCK_REFCOUNT_MASK = 0xFFFE, BLOCK_NEEDS_FREE = 1 << 24, BLOCK_HAS_COPY_DISPOSE = 1 << 25, BLOCK_IS_GLOBAL = 1 << 28,
};
// the classes blocks point at (isa): plain storage, which the Objective-C runtime fills in as classes
uint8_t g_block_global[256], g_block_stack[256], g_block_malloc[256];

void (*g_objc_retain)(void*) = nullptr;    // set by the Objective-C runtime
void (*g_objc_release)(void*) = nullptr;

extern "C" void* ios64_Block_copy(const void* arg) {
    if (!arg) return nullptr;
    Block* b = (Block*)arg;
    if (b->flags & BLOCK_IS_GLOBAL) return b;
    if (b->flags & BLOCK_NEEDS_FREE) { __atomic_add_fetch(&b->flags, 2, __ATOMIC_SEQ_CST); return b; }
    Block* c = (Block*)malloc(b->desc->size);
    memcpy(c, b, b->desc->size);
    c->isa = g_block_malloc;
    c->flags = (c->flags & ~BLOCK_REFCOUNT_MASK) | BLOCK_NEEDS_FREE | 2;
    if (b->flags & BLOCK_HAS_COPY_DISPOSE) b->desc->copy(c, b);
    return c;
}
extern "C" void ios64_Block_release(const void* arg) {
    if (!arg) return;
    Block* b = (Block*)arg;
    if (!(b->flags & BLOCK_NEEDS_FREE)) return;
    if ((__atomic_sub_fetch(&b->flags, 2, __ATOMIC_SEQ_CST) & BLOCK_REFCOUNT_MASK) != 0) return;
    if (b->flags & BLOCK_HAS_COPY_DISPOSE) b->desc->dispose(b);
    free(b);
}
// __block variables: { isa, forwarding, flags, size, [copy, dispose] ... }
struct Byref { void* isa; Byref* forwarding; int32_t flags; uint32_t size; void (*keep)(Byref*, Byref*); void (*destroy)(Byref*); };
enum { FIELD_IS_OBJECT = 3, FIELD_IS_BLOCK = 7, FIELD_IS_BYREF = 8, FIELD_IS_WEAK = 16, BYREF_CALLER = 128 };
extern "C" void ios64_Block_object_assign(void* dst, const void* obj, int flags) {
    void** d = (void**)dst;
    if (flags & BYREF_CALLER) { *d = (void*)obj; return; }
    switch (flags & 0x1F) {
    case FIELD_IS_OBJECT: if (g_objc_retain && obj) g_objc_retain((void*)obj); *d = (void*)obj; break;
    case FIELD_IS_BLOCK: *d = ios64_Block_copy(obj); break;
    case FIELD_IS_BYREF: case FIELD_IS_BYREF | FIELD_IS_WEAK: {
        Byref* src = ((Byref*)obj)->forwarding;
        if (!(src->flags & BLOCK_NEEDS_FREE)) {
            Byref* copy = (Byref*)malloc(src->size);
            memcpy(copy, src, src->size);
            copy->flags = (src->flags & ~BLOCK_REFCOUNT_MASK) | BLOCK_NEEDS_FREE | 4;
            copy->forwarding = copy;
            src->forwarding = copy;
            if (src->flags & BLOCK_HAS_COPY_DISPOSE) copy->keep(copy, src);
            *d = copy;
        } else {
            __atomic_add_fetch(&src->flags, 2, __ATOMIC_SEQ_CST);
            *d = src;
        }
        break;
    }
    default: *d = (void*)obj; break;
    }
}
extern "C" void ios64_Block_object_dispose(const void* obj, int flags) {
    if (flags & BYREF_CALLER) return;
    switch (flags & 0x1F) {
    case FIELD_IS_OBJECT: if (g_objc_release && obj) g_objc_release((void*)obj); break;
    case FIELD_IS_BLOCK: ios64_Block_release(obj); break;
    case FIELD_IS_BYREF: case FIELD_IS_BYREF | FIELD_IS_WEAK: {
        Byref* b = ((Byref*)obj)->forwarding;
        if (!(b->flags & BLOCK_NEEDS_FREE)) break;
        if ((__atomic_sub_fetch(&b->flags, 2, __ATOMIC_SEQ_CST) & BLOCK_REFCOUNT_MASK) != 0) break;
        if (b->flags & BLOCK_HAS_COPY_DISPOSE) b->destroy(b);
        free(b);
        break;
    }
    default: break;
    }
}
static void call_block(void* b) { ((Block*)b)->invoke(b); }

// ------------------------------------------------------------------ queues
struct Queue {
    uint8_t header[64] = {};           // (the game sees a pointer only; room for an isa)
    std::string label;
    bool main = false, concurrent = false;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::function<void()>> tasks;
    bool worker = false;
};
// the main queue is the game's main thread: it's drained by the main loop
static Queue g_main_q_obj;
static const bool g_main_q_is_main = (g_main_q_obj.main = true);
static uint8_t g_attr_concurrent[64];
static uint8_t g_source_type_timer[64];
static Queue* g_global = nullptr;

static void pool_run(Queue* q) {
    for (;;) {
        std::function<void()> t;
        {
            std::unique_lock<std::mutex> lk(q->mu);
            q->cv.wait(lk, [&] { return !q->tasks.empty(); });
            t = std::move(q->tasks.front());
            q->tasks.pop_front();
        }
        t();
    }
}
static void enqueue(Queue* q, std::function<void()> t) {
    if (!q) q = &g_main_q_obj;
    std::lock_guard<std::mutex> lk(q->mu);
    q->tasks.push_back(std::move(t));
    if (!q->main && !q->worker) {
        q->worker = true;
        int n = q->concurrent ? std::max(2, (int)std::thread::hardware_concurrency()) : 1;
        for (int i = 0; i < n; ++i) std::thread(pool_run, q).detach();
    }
    q->cv.notify_one();
}
void dispatch_drain_main() {
    for (int i = 0; i < 64; ++i) {
        std::function<void()> t;
        {
            std::lock_guard<std::mutex> lk(g_main_q_obj.mu);
            if (g_main_q_obj.tasks.empty()) return;
            t = std::move(g_main_q_obj.tasks.front());
            g_main_q_obj.tasks.pop_front();
        }
        t();
    }
}

extern "C" void* ios64_dispatch_get_global_queue(long, unsigned long) {
    static std::once_flag f;
    std::call_once(f, [] { g_global = new Queue; g_global->label = "global"; g_global->concurrent = true; });
    return g_global;
}
extern "C" void* ios64_dispatch_queue_create(const char* label, void* attr) {
    Queue* q = new Queue;
    q->label = label ? label : "";
    q->concurrent = attr == g_attr_concurrent;
    return q;
}
extern "C" void ios64_dispatch_async(void* q, void* block) {
    void* b = ios64_Block_copy(block);
    enqueue((Queue*)q, [b] { call_block(b); ios64_Block_release(b); });
}
// dispatch_time_t: nanoseconds on the monotonic clock; 0 is now, ~0 forever
static uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
extern "C" uint64_t ios64_dispatch_time(uint64_t when, int64_t delta) {
    if (when == ~0ull) return when;
    uint64_t base = when ? when : now_ns();
    return base + (uint64_t)delta;
}
extern "C" void ios64_dispatch_after(uint64_t when, void* q, void* block) {
    void* b = ios64_Block_copy(block);
    std::thread([when, q, b] {
        uint64_t n = now_ns();
        if (when != ~0ull && when > n) std::this_thread::sleep_for(std::chrono::nanoseconds(when - n));
        enqueue((Queue*)q, [b] { call_block(b); ios64_Block_release(b); });
    }).detach();
}
extern "C" void ios64_dispatch_once(long* pred, void* block) {
    std::atomic<long>* p = (std::atomic<long>*)pred;
    if (p->load(std::memory_order_acquire) == ~0l) return;
    long zero = 0;
    if (p->compare_exchange_strong(zero, 1)) {
        call_block(block);
        p->store(~0l, std::memory_order_release);
        return;
    }
    while (p->load(std::memory_order_acquire) != ~0l) std::this_thread::yield();
}
extern "C" void ios64_dispatch_once_f(long* pred, void* ctx, void (*fn)(void*)) {
    std::atomic<long>* p = (std::atomic<long>*)pred;
    if (p->load(std::memory_order_acquire) == ~0l) return;
    long zero = 0;
    if (p->compare_exchange_strong(zero, 1)) {
        fn(ctx);
        p->store(~0l, std::memory_order_release);
        return;
    }
    while (p->load(std::memory_order_acquire) != ~0l) std::this_thread::yield();
}

// semaphores
struct Sema { uint8_t header[64] = {}; std::mutex mu; std::condition_variable cv; long value; };
extern "C" void* ios64_dispatch_semaphore_create(long v) { if (v < 0) return nullptr; Sema* s = new Sema; s->value = v; return s; }
extern "C" long ios64_dispatch_semaphore_signal(void* p) {
    Sema* s = (Sema*)p;
    std::lock_guard<std::mutex> lk(s->mu);
    ++s->value;
    s->cv.notify_one();
    return 1;
}
extern "C" long ios64_dispatch_semaphore_wait(void* p, uint64_t timeout) {
    Sema* s = (Sema*)p;
    std::unique_lock<std::mutex> lk(s->mu);
    if (timeout == ~0ull) s->cv.wait(lk, [&] { return s->value > 0; });
    else {
        uint64_t n = now_ns();
        auto dl = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout > n ? timeout - n : 0);
        if (!s->cv.wait_until(lk, dl, [&] { return s->value > 0; })) return 1;
    }
    --s->value;
    return 0;
}

// timer sources
struct Source {
    uint8_t header[64] = {};
    Queue* q = nullptr;
    void* handler = nullptr;
    uint64_t start = 0, interval = 0;
    std::atomic<bool> cancelled{false}, running{false};
};
extern "C" void* ios64_dispatch_source_create(void* type, uintptr_t, unsigned long, void* q) {
    if (type != g_source_type_timer) { log("dispatch_source_create: only timers are supported"); return nullptr; }
    Source* s = new Source;
    s->q = (Queue*)q;
    return s;
}
extern "C" void ios64_dispatch_source_set_timer(void* p, uint64_t start, uint64_t interval, uint64_t) {
    Source* s = (Source*)p;
    s->start = start;
    s->interval = interval;
}
extern "C" void ios64_dispatch_source_set_event_handler(void* p, void* block) {
    Source* s = (Source*)p;
    if (s->handler) ios64_Block_release(s->handler);
    s->handler = block ? ios64_Block_copy(block) : nullptr;
}
extern "C" void ios64_dispatch_source_cancel(void* p) { ((Source*)p)->cancelled = true; }
static void start_source(Source* s) {
    if (s->running.exchange(true)) return;
    std::thread([s] {
        uint64_t next = s->start == ~0ull ? ~0ull : (s->start ? s->start : now_ns());
        while (!s->cancelled) {
            if (next == ~0ull) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); continue; }
            uint64_t n = now_ns();
            if (next > n) std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(next - n, 50000000)));
            if (now_ns() < next) continue;
            if (s->cancelled) break;
            if (void* h = s->handler) { void* b = ios64_Block_copy(h); enqueue(s->q, [b] { call_block(b); ios64_Block_release(b); }); }
            if (s->interval == ~0ull || !s->interval) next = ~0ull;
            else next += s->interval;
        }
    }).detach();
}
extern "C" void ios64_dispatch_resume(void* p) {
    // only sources are created suspended (queues are never suspended here)
    if (p && p != &g_main_q_obj && p != g_global) {
        Source* s = (Source*)p;
        if (s->q || s->handler) start_source(s);
    }
}
extern "C" void ios64_dispatch_release(void*) {}
struct Data { uint8_t header[64] = {}; std::vector<uint8_t> bytes; };
extern "C" void* ios64_dispatch_data_create(const void* buf, size_t n, void*, void*) {
    Data* d = new Data;
    d->bytes.assign((const uint8_t*)buf, (const uint8_t*)buf + n);
    return d;
}

struct Sym { const char* name; const void* addr; };
#define W(n, f) {n, (const void*)&f}
static const Sym k_dispatch[] = {
    W("__NSConcreteGlobalBlock", g_block_global), W("__NSConcreteStackBlock", g_block_stack), W("__NSConcreteMallocBlock", g_block_malloc),
    W("__Block_copy", ios64_Block_copy), W("__Block_release", ios64_Block_release),
    W("__Block_object_assign", ios64_Block_object_assign), W("__Block_object_dispose", ios64_Block_object_dispose),
    W("__dispatch_main_q", g_main_q_obj), W("__dispatch_queue_attr_concurrent", g_attr_concurrent),
    W("__dispatch_source_type_timer", g_source_type_timer),
    W("_dispatch_get_global_queue", ios64_dispatch_get_global_queue), W("_dispatch_queue_create", ios64_dispatch_queue_create),
    W("_dispatch_async", ios64_dispatch_async), W("_dispatch_after", ios64_dispatch_after), W("_dispatch_time", ios64_dispatch_time),
    W("_dispatch_once", ios64_dispatch_once), W("_dispatch_once_f", ios64_dispatch_once_f),
    W("_dispatch_semaphore_create", ios64_dispatch_semaphore_create), W("_dispatch_semaphore_signal", ios64_dispatch_semaphore_signal),
    W("_dispatch_semaphore_wait", ios64_dispatch_semaphore_wait), W("_dispatch_source_create", ios64_dispatch_source_create),
    W("_dispatch_source_set_timer", ios64_dispatch_source_set_timer),
    W("_dispatch_source_set_event_handler", ios64_dispatch_source_set_event_handler),
    W("_dispatch_source_cancel", ios64_dispatch_source_cancel), W("_dispatch_resume", ios64_dispatch_resume),
    W("_dispatch_release", ios64_dispatch_release), W("_dispatch_data_create", ios64_dispatch_data_create),
};
#undef W

uint64_t dispatch_lookup(const std::string& name) {
    for (auto& s : k_dispatch) if (name == s.name) return (uint64_t)(uintptr_t)s.addr;
    return 0;
}

} // namespace ios64
