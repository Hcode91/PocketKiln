/* Blocks (closures) and Grand Central Dispatch for newer games.
 *
 * Blocks are laid out by the compiler: {isa, flags, reserved, invoke, descriptor}, descriptor
 * {reserved, size, copy helper, dispose helper}. Copying a stack block moves it to the heap; __block
 * variables live in "byref" structs {isa, forwarding, flags, size, copy, dispose, ...}.
 *
 * Dispatch: work sent to the main queue from the main thread runs on the next pass of the run loop;
 * everything else runs straight away on the calling thread. That keeps order and avoids threads the
 * recompiled game didn't make; dispatch sources (timers, file reads) don't fire yet. */
#include "objc.h"

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }

#define BLOCK_REFCOUNT_MASK 0xfffe
#define BLOCK_NEEDS_FREE (1u << 24)
#define BLOCK_HAS_COPY_DISPOSE (1u << 25)
#define BLOCK_IS_GLOBAL (1u << 28)
#define BYREF_HAS_COPY_DISPOSE (1u << 25)
#define BYREF_NEEDS_FREE (1u << 24)

static uint32_t cls_global, cls_stack, cls_malloc;
static pthread_mutex_t block_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t block_copy(CPU *c, uint32_t b) {
    if (!b) return 0;
    uint32_t flags = LD32(b + 4);
    if (flags & BLOCK_IS_GLOBAL) return b;
    if (flags & BLOCK_NEEDS_FREE) {
        pthread_mutex_lock(&block_lock); ST32(b + 4, LD32(b + 4) + 2); pthread_mutex_unlock(&block_lock);
        return b;
    }
    uint32_t desc = LD32(b + 16), size = LD32(desc + 4);
    uint32_t h = gmalloc(size);
    memcpy(M + h, M + b, size);
    ST32(h, cls_malloc);
    ST32(h + 4, (flags & ~BLOCK_REFCOUNT_MASK) | BLOCK_NEEDS_FREE | 2);
    if (flags & BLOCK_HAS_COPY_DISPOSE) call_guest4(c, LD32(desc + 8), h, b, 0, 0);
    return h;
}
void block_release(CPU *c, uint32_t b) {
    if (!b) return;
    uint32_t flags = LD32(b + 4);
    if (!(flags & BLOCK_NEEDS_FREE)) return;
    pthread_mutex_lock(&block_lock);
    uint32_t f = LD32(b + 4), rc = f & BLOCK_REFCOUNT_MASK;
    if (rc > 2) { ST32(b + 4, f - 2); pthread_mutex_unlock(&block_lock); return; }
    pthread_mutex_unlock(&block_lock);
    uint32_t desc = LD32(b + 16);
    if (flags & BLOCK_HAS_COPY_DISPOSE) call_guest4(c, LD32(desc + 12), b, 0, 0, 0);
    gfree(b);
}
IMP(__Block_copy) { RET(c, block_copy(c, ARG(c, 0))); }
IMP(__Block_release) { block_release(c, ARG(c, 0)); }

/* _Block_object_assign(dest slot, object, flags) / _Block_object_dispose(object, flags) */
#define FIELD_IS_OBJECT 3
#define FIELD_IS_BLOCK 7
#define FIELD_IS_BYREF 8
#define FIELD_IS_WEAK 16
static uint32_t byref_copy(CPU *c, uint32_t r) {
    uint32_t fwd = LD32(r + 4);
    uint32_t flags = LD32(fwd + 8);
    if (flags & BYREF_NEEDS_FREE) { ST32(fwd + 8, flags + 2); return fwd; }
    uint32_t size = LD32(r + 12), h = gmalloc(size);
    memcpy(M + h, M + r, size);
    ST32(h + 8, (flags & ~BLOCK_REFCOUNT_MASK) | BYREF_NEEDS_FREE | 4);   /* one for the stack copy, one for the block */
    ST32(h + 4, h); ST32(r + 4, h);
    if (flags & BYREF_HAS_COPY_DISPOSE) call_guest4(c, LD32(r + 16), h, r, 0, 0);
    return h;
}
static void byref_release(CPU *c, uint32_t r) {
    r = LD32(r + 4);
    uint32_t flags = LD32(r + 8);
    if (!(flags & BYREF_NEEDS_FREE)) return;
    if ((flags & BLOCK_REFCOUNT_MASK) > 2) { ST32(r + 8, flags - 2); return; }
    if (flags & BYREF_HAS_COPY_DISPOSE) call_guest4(c, LD32(r + 20), r, 0, 0, 0);
    gfree(r);
}
IMP(__Block_object_assign) {
    uint32_t dest = ARG(c, 0), o = ARG(c, 1), f = ARG(c, 2);
    if (f & FIELD_IS_WEAK) { ST32(dest, o); return; }
    switch (f & 0xf) {
    case FIELD_IS_BYREF: ST32(dest, byref_copy(c, o)); break;
    case FIELD_IS_BLOCK: ST32(dest, block_copy(c, o)); break;
    case FIELD_IS_OBJECT: if (o) objc_send(c, o, S("retain"), 0); ST32(dest, o); break;
    default: ST32(dest, o);
    }
}
IMP(__Block_object_dispose) {
    uint32_t o = ARG(c, 0), f = ARG(c, 1);
    if (f & FIELD_IS_WEAK) return;
    switch (f & 0xf) {
    case FIELD_IS_BYREF: byref_release(c, o); break;
    case FIELD_IS_BLOCK: block_release(c, o); break;
    case FIELD_IS_OBJECT: if (o) objc_send(c, o, S("release"), 0); break;
    default: break;
    }
}
/* blocks as objects */
NM(blk_copy) { c->r[0] = block_copy(c, SELF); }
NM(blk_retain) { uint32_t b = SELF; if (LD32(b + 4) & BLOCK_NEEDS_FREE) block_copy(c, b); c->r[0] = b; }
NM(blk_release) { block_release(c, SELF); }
NM(blk_autorelease) { extern uint32_t autorelease(uint32_t); uint32_t b = SELF; if (LD32(b + 4) & BLOCK_NEEDS_FREE) autorelease(b); c->r[0] = b; }
NM(blk_self) { (void)c; }

void blocks_setup(void) {
    const char *names[3] = {"__NSGlobalBlock__", "__NSStackBlock__", "__NSMallocBlock__"};
    uint32_t *out[3] = {&cls_global, &cls_stack, &cls_malloc};
    for (int i = 0; i < 3; i++) {
        NClass *K = native_class(names[i], "NSObject", 20);
#define DEF(sel, fn) native_method(K, sel, fn)
        DEF("copy", blk_copy); DEF("retain", blk_retain); DEF("release", blk_release); DEF("autorelease", blk_autorelease);
        DEF("copyWithZone:", blk_copy);
#undef DEF
        *out[i] = native_class_addr(K);
    }
    (void)blk_self;
    rt_define_data("__NSConcreteGlobalBlock", cls_global);
    rt_define_data("__NSConcreteStackBlock", cls_stack);
    rt_define_data("__NSConcreteMallocBlock", cls_malloc);
}

/* calls a block with up to 3 word arguments */
static void call_block(CPU *c, uint32_t b, uint32_t a1, uint32_t a2) {
    if (b) call_guest4(c, LD32(b + 12), b, a1, a2, 0);
}

/* ------------------------------------------------------------------ dispatch objects
 * A queue / group / semaphore / source is a small guest object with a kind word. */
enum { K_QUEUE = 0x51554555, K_GROUP = 0x47525550, K_SEMA = 0x53454d41, K_SOURCE = 0x53524345, K_DATA = 0x44415441 };
static uint32_t main_queue, global_queue;
extern int rt_is_main_thread(void);
static uint32_t dobj(uint32_t kind, uint32_t extra) { uint32_t o = gcalloc(1, 16 + extra); ST32(o, kind); return o; }

/* main-queue work waiting for the run loop: {block or function, context, is function} */
typedef struct { uint32_t fn, ctx; int is_fn; double when; } Work;
static Work *pending; static uint32_t npending, cappending;
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void defer(uint32_t fn, uint32_t ctx, int is_fn, double when) {
    pthread_mutex_lock(&work_lock);
    if (npending == cappending) { cappending = cappending ? cappending * 2 : 64; pending = realloc(pending, cappending * sizeof *pending); }
    pending[npending++] = (Work){fn, ctx, is_fn, when};
    pthread_mutex_unlock(&work_lock);
}
static void run_work(CPU *c, uint32_t fn, uint32_t ctx, int is_fn) {
    extern void pool_push(void); extern void pool_pop(CPU *c);
    pool_push();
    if (is_fn) call_guest4(c, fn, ctx, 0, 0, 0); else call_block(c, fn, 0, 0);
    pool_pop(c);
    if (!is_fn) block_release(c, fn);
}
/* the run loop's turn: what's due on the main queue */
void dispatch_drain_main(CPU *c) {
    double t = now();
    for (;;) {
        Work w; int found = 0;
        pthread_mutex_lock(&work_lock);
        for (uint32_t i = 0; i < npending; i++) if (pending[i].when <= t) {
            w = pending[i]; memmove(pending + i, pending + i + 1, (npending - i - 1) * sizeof *pending); npending--; found = 1; break;
        }
        pthread_mutex_unlock(&work_lock);
        if (!found) return;
        run_work(c, w.fn, w.ctx, w.is_fn);
    }
}
static void submit(CPU *c, uint32_t q, uint32_t fn, uint32_t ctx, int is_fn, double delay) {
    if ((q == main_queue && rt_is_main_thread()) || delay > 0) {
        if (!is_fn) fn = block_copy(c, fn);
        defer(fn, ctx, is_fn, now() + delay);
        return;
    }
    static int told;
    if (q != main_queue && !told++) rt_log("[dispatch] background queue work runs on the calling thread");
    if (is_fn) call_guest4(c, fn, ctx, 0, 0, 0); else call_block(c, fn, 0, 0);
}

uint32_t dispatch_main_queue_obj(void) { return main_queue; }
void dispatch_setup(void) {
    main_queue = dobj(K_QUEUE, 64);
    global_queue = dobj(K_QUEUE, 64);
    blocks_setup();
    rt_define_data("__dispatch_main_q", main_queue);
    rt_define_data("__dispatch_source_type_timer", dobj(K_DATA, 0));
    rt_define_data("__dispatch_source_type_read", dobj(K_DATA, 0));
}

IMP(_dispatch_get_global_queue) { RET(c, global_queue); }
IMP(_dispatch_queue_create) { RET(c, dobj(K_QUEUE, 64)); }
IMP(_dispatch_queue_attr_make_with_qos_class) { RET(c, ARG(c, 0)); }
IMP(_dispatch_set_target_queue) { }
IMP(_dispatch_queue_set_specific) { }
IMP(_dispatch_release) { }
IMP(_dispatch_suspend) { }
IMP(_dispatch_resume) { }
IMP(_dispatch_async) { submit(c, ARG(c, 0), ARG(c, 1), 0, 0, 0); }
IMP(_dispatch_async_f) { submit(c, ARG(c, 0), ARG(c, 2), ARG(c, 1), 1, 0); }
IMP(_dispatch_barrier_async_f) { submit(c, ARG(c, 0), ARG(c, 2), ARG(c, 1), 1, 0); }
IMP(_dispatch_sync) { call_block(c, ARG(c, 1), 0, 0); }
IMP(_dispatch_sync_f) { call_guest4(c, ARG(c, 2), ARG(c, 1), 0, 0, 0); }
/* dispatch_time(when, delta ns) -> nanoseconds from boot here; DISPATCH_TIME_NOW is 0, FOREVER ~0 */
IMP(_dispatch_time) {
    uint64_t base = ARG64(c, 0), r;
    int64_t delta = (int64_t)ARG64(c, 2);
    if (base == ~0ull) { RET64(c, ~0ull); return; }
    if (!base) base = (uint64_t)(now() * 1e9);
    r = base + (uint64_t)delta;
    RET64(c, r);
}
IMP(_dispatch_after) {   /* (dispatch_time_t in r0:r1, queue, block) */
    uint64_t when = ARG64(c, 0);
    double delay = when == ~0ull ? 1e9 : (double)when / 1e9 - now();
    submit(c, ARG(c, 2), ARG(c, 3), 0, 0, delay > 0 ? delay : 0.0001);
}
IMP(_dispatch_once) {
    uint32_t pred = ARG(c, 0);
    if (LD32(pred) == 0xffffffffu) return;
    ST32(pred, 1);
    call_block(c, ARG(c, 1), 0, 0);
    ST32(pred, 0xffffffffu);
}
IMP(_dispatch_once_f) {
    uint32_t pred = ARG(c, 0);
    if (LD32(pred) == 0xffffffffu) return;
    ST32(pred, 1);
    call_guest4(c, ARG(c, 2), ARG(c, 1), 0, 0, 0);
    ST32(pred, 0xffffffffu);
}
/* groups: work runs straight away, so a group is never waiting on anything but enter/leave */
IMP(_dispatch_group_create) { RET(c, dobj(K_GROUP, 0)); }
IMP(_dispatch_group_enter) { uint32_t g = ARG(c, 0); ST32(g + 4, LD32(g + 4) + 1); }
IMP(_dispatch_group_leave) {
    uint32_t g = ARG(c, 0); uint32_t n = LD32(g + 4); if (n) ST32(g + 4, --n);
    if (!n && LD32(g + 8)) { uint32_t b = LD32(g + 8), q = LD32(g + 12); ST32(g + 8, 0); submit(c, q, b, 0, 0, 0); block_release(c, b); }
}
IMP(_dispatch_group_notify) {
    uint32_t g = ARG(c, 0);
    if (!LD32(g + 4)) { submit(c, ARG(c, 1), ARG(c, 2), 0, 0, 0); return; }
    ST32(g + 8, block_copy(c, ARG(c, 2))); ST32(g + 12, ARG(c, 1));
}
IMP(_dispatch_group_wait) { RET(c, LD32(ARG(c, 0) + 4) ? 1 : 0); }
/* semaphores: a host semaphore behind each */
#include <semaphore.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
typedef struct { sem_t s; } Sema;
IMP(_dispatch_semaphore_create) {
    uint32_t o = dobj(K_SEMA, 0);
    Sema *s = malloc(sizeof *s); sem_init(&s->s, 0, ARG(c, 0));
    set_native_state(o, s); RET(c, o);
}
IMP(_dispatch_semaphore_signal) { Sema *s = native_state(ARG(c, 0)); if (s) sem_post(&s->s); RET(c, 0); }
IMP(_dispatch_semaphore_wait) {   /* (sema, 64-bit timeout in r1:r2: Apple's ABI doesn't pair-align) */
    Sema *s = native_state(ARG(c, 0)); if (!s) { RET(c, 0); return; }
    uint64_t when = ARG64(c, 1);
    if (when == ~0ull) { while (sem_wait(&s->s) && errno == EINTR) {} RET(c, 0); return; }
    double until = when ? (double)when / 1e9 : now();
    for (;;) {
        if (!sem_trywait(&s->s)) { RET(c, 0); return; }
        if (now() >= until) { RET(c, 1); return; }
        usleep(1000);
    }
}
/* sources: made, never fired (logged once) */
IMP(_dispatch_source_create) { static int told; if (!told++) rt_log("[dispatch] dispatch sources (timers, reads) don't fire yet"); RET(c, dobj(K_SOURCE, 0)); }
IMP(_dispatch_source_set_timer) { }
IMP(_dispatch_source_set_event_handler) { }
IMP(_dispatch_source_set_cancel_handler) { }
IMP(_dispatch_source_cancel) { }
IMP(_dispatch_data_create) { uint32_t o = dobj(K_DATA, 0); ST32(o + 4, ARG(c, 0)); ST32(o + 8, ARG(c, 1)); RET(c, o); }
IMP(_dispatch_data_get_size) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0) + 8) : 0); }
IMP(_dispatch_data_apply) { RET(c, 1); }
IMP(_dispatch_read) { rt_log("[dispatch] dispatch_read isn't supported yet"); }
IMP(_dispatch_write) { rt_log("[dispatch] dispatch_write isn't supported yet"); }
