#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime: threads, synchronisation, memory blocks, time (SceLibKernel,
 * SceThreadmgr, SceSysmem). Each guest thread is a host thread with its own guest stack; they all run at
 * the same time, as on the Vita's cores. */
#include "vrt.h"
#include <errno.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

enum { K_THREAD = 1, K_SEMA, K_EVF, K_MSGPIPE, K_SIMPLEEVENT, K_MEMBLOCK, K_MODULE, K_MUTEX };

/* a deadline from a guest timeout pointer (microseconds, NULL = forever) */
static int deadline_of(uint32_t ptimeout, struct timespec *ts) {
    if (!ptimeout) return 0;
    uint32_t us = LD32(ptimeout);
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += us / 1000000u;
    ts->tv_nsec += (long)(us % 1000000u) * 1000;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
    return 1;
}
/* waits on a condition with an optional deadline; returns 0, or ETIMEDOUT */
static __thread volatile int *self_blocked;   /* this guest thread's "blocked" flag (VThread.blocked) */
static __thread volatile unsigned *self_block_seq;   /* counts its waits (VThread.block_seq) */
static void chain_release(void);
static int cwait(pthread_cond_t *cv, pthread_mutex_t *m, int has_deadline, const struct timespec *ts) {
    chain_release();
    if (self_block_seq) (*self_block_seq)++;
    if (self_blocked) *self_blocked = 1;
    int r = has_deadline ? pthread_cond_timedwait(cv, m, ts) : pthread_cond_wait(cv, m);
    if (self_blocked) *self_blocked = 0;
    return r;
}
static void timeout_left(uint32_t ptimeout, const struct timespec *ts, int timed_out) {
    if (!ptimeout) return;
    if (timed_out) { ST32(ptimeout, 0); return; }
    struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
    int64_t left = (int64_t)(ts->tv_sec - now.tv_sec) * 1000000 + (ts->tv_nsec - now.tv_nsec) / 1000;
    ST32(ptimeout, left > 0 ? (uint32_t)left : 0);
}

/* ------------------------------------------------------------------ threads */
typedef struct {
    KObj k;
    uint32_t entry, stack_size, priority, attr;
    CPU *cpu;
    pthread_t tid;
    int started, ended;
    uint32_t exit_status;
    uint32_t arg_size, arg_block;
    pthread_mutex_t m;
    pthread_cond_t done;
    volatile int blocked;   /* waiting or sleeping, so not running guest code */
    volatile unsigned block_seq;   /* how many times it has blocked */
    void *volatile chain_root;     /* woken (maybe through others) by this less important thread, which waits */
    volatile int pending;          /* as a chain root: how many such more important threads haven't blocked yet */
    void *volatile defer_root;     /* woken by a chain whose root it waits for (it's no more important) */
    const char *volatile last_wait; /* debugging: what it last waited on, and who woke it */
    volatile uint32_t last_wait_uid, last_lr;
    void *volatile last_waker;
} VThread;
static VThread *all_threads[512];
static volatile int all_thread_count;

static __thread VThread *self_thread;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t threads_cv = PTHREAD_COND_INITIALIZER;
static int running_threads;
static VThread *main_thread;

uint32_t vthread_self(void) { return self_thread ? self_thread->k.uid : 0; }

/* Scheduling order on wake-ups. On the Vita a thread woken by a higher-priority one (a smaller number) doesn't
   run until the waker blocks, and games rely on it: DOAX3's task workers set the "done" event, then still touch
   the task the woken thread is about to re-initialise. Host threads all run at once, so a woken lower-priority
   thread holds off until its waker blocks (or a moment passes). */
static int prio_level(uint32_t p) { return p >= 0x10000000u ? 160 + (int)(p & 0x0fffffffu) - 0x100 : (int)p; }
/* Wake chains. A thread that wakes more important ones gives up its core to them on the Vita: it continues only
   once they (and the more important threads they wake in turn) have blocked again. A woken thread that's no more
   important than the chain's root waits for the root to block. Host threads all run at once, so this is kept
   by hand: every wait is bounded (a few milliseconds), so a missed block only costs time. */
typedef struct { VThread *t[16]; int n; } Waiters;
static void waiters_add(Waiters *w, VThread *t) { if (t && w->n < 16) w->t[w->n++] = t; }
static void waiters_remove(Waiters *w, VThread *t) {
    for (int i = 0; i < w->n; i++) if (w->t[i] == t) { w->t[i] = w->t[--w->n]; return; }
}
static void chain_release(void) {
    VThread *me = self_thread;
    if (!me) return;
    VThread *root = (VThread *)me->chain_root;
    if (root) { me->chain_root = NULL; __sync_fetch_and_sub(&root->pending, 1); }
}
/* by the waker, under the object's lock: the threads waiting on it are about to run */
static void chain_mark(Waiters *w) {
    VThread *me = self_thread;
    if (!me) return;
    VThread *root = me->chain_root ? (VThread *)me->chain_root : me;
    for (int i = 0; i < w->n; i++) {
        VThread *t = w->t[i];
        if (t == me || t == root || !t->blocked) continue;
        if (prio_level(t->priority) < prio_level(root->priority)) {
            if (!t->chain_root) { __sync_fetch_and_add(&root->pending, 1); t->chain_root = root; }
        } else t->defer_root = root;
    }
}
static void spin_until(volatile int *cond_blocked, volatile int *pending) {
    for (int i = 0; i < 3000; i++) {
        if ((!cond_blocked || *cond_blocked) && (!pending || *pending <= 0)) return;
        if (i < 2500) sched_yield(); else usleep(2);
    }
}
/* by the waker, after its signal: a chain root waits for the more important threads it woke */
static void chain_wait(void) {
    VThread *me = self_thread;
    if (me && !me->chain_root && me->pending > 0) spin_until(NULL, &me->pending);
}
/* by a woken thread: if it's no more important than the chain that woke it, the chain finishes first */
static void chain_defer(void) {
    VThread *me = self_thread;
    if (!me || !me->defer_root) return;
    VThread *root = (VThread *)me->defer_root;
    me->defer_root = NULL;
    if (root != me) spin_until(&root->blocked, &root->pending);
}

static void thread_finish(VThread *t, uint32_t status) {
    chain_release();
    t->blocked = 1;
    pthread_mutex_lock(&t->m);
    t->exit_status = status;
    t->ended = 1;
    pthread_cond_broadcast(&t->done);
    pthread_mutex_unlock(&t->m);
    pthread_mutex_lock(&threads_lock);
    running_threads--;
    pthread_cond_broadcast(&threads_cv);
    pthread_mutex_unlock(&threads_lock);
}

typedef struct { VThread *t; } ExitJump;
#include <setjmp.h>
static __thread jmp_buf *exit_jump;
static __thread uint32_t exit_value;

static void *thread_main(void *arg) {
    VThread *t = arg;
    self_thread = t;
    self_blocked = &t->blocked;
    self_block_seq = &t->block_seq;
    current_cpu = t->cpu;
    t->cpu->thread = t;
    char nm[16]; snprintf(nm, sizeof nm, "%s", t->k.name);
    pthread_setname_np(pthread_self(), nm);
    CPU *c = t->cpu;
    uint32_t argp = t->arg_block;   /* already copied to the top of this thread's stack */
    jmp_buf jb; exit_jump = &jb;
    uint32_t status;
    if (!setjmp(jb)) status = call_guest4(c, t->entry, t->arg_size, argp, 0, 0);
    else status = exit_value;
    if (vrt_trace) rt_log("[thread] %s ended (%08x)", t->k.name, status);
    thread_finish(t, status);
    return NULL;
}

static VThread *thread_new(const char *name, uint32_t entry, uint32_t prio, uint32_t stack, uint32_t attr) {
    VThread *t = calloc(1, sizeof *t);
    t->entry = entry; t->priority = prio; t->stack_size = stack; t->attr = attr;
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->done, NULL);
    kobj_add(&t->k, K_THREAD, name);
    int k = __sync_fetch_and_add(&all_thread_count, 1);
    if (k < 512) all_threads[k] = t;
    return t;
}
/* VITA_CRASH_INFO: on a crash, what every guest thread last waited on (to find races) */
#include <signal.h>
static void crash_info(int sig) {
    char b[256];
    int n = snprintf(b, sizeof b, "\n[crash] signal %d in %s; guest threads:\n", sig, self_thread ? self_thread->k.name : "(not a guest thread)"); write(2, b, n);
    if (current_cpu) { CPU *cc = current_cpu; n = snprintf(b, sizeof b, "  regs r0 %08x r1 %08x r2 %08x r3 %08x r4 %08x r5 %08x r6 %08x r7 %08x sp %08x lr %08x\n",
        cc->r[0], cc->r[1], cc->r[2], cc->r[3], cc->r[4], cc->r[5], cc->r[6], cc->r[7], cc->r[13], cc->r[14]); write(2, b, n); }
    for (int i = 0; i < all_thread_count && i < 512; i++) {
        VThread *t = all_threads[i];
        if (!t || t->ended) continue;
        VThread *w = (VThread *)t->last_waker;
        n = snprintf(b, sizeof b, "  %-28s prio %3d %s  last %s(%08x) lr %08x woken by %s\n", t->k.name, prio_level(t->priority),
                     t->blocked ? "blocked" : "RUNNING", t->last_wait ? t->last_wait : "-", t->last_wait_uid, t->last_lr, w ? w->k.name : "-");
        write(2, b, n);
    }
    signal(sig, SIG_DFL); raise(sig);
}
__attribute__((constructor)) static void crash_info_init(void) { if (getenv("VITA_CRASH_INFO")) { signal(SIGSEGV, crash_info); signal(SIGABRT, crash_info); } }
static void note_wait(const char *what, uint32_t uid, void *waker) {
    VThread *me = self_thread; if (!me) return;
    me->last_wait = what; me->last_wait_uid = uid; me->last_waker = waker;
    me->last_lr = current_cpu ? current_cpu->r[14] : 0;
}

static int thread_start(VThread *t, uint32_t arg_size, uint32_t arg_block) {
    if (t->started && !t->ended) return 0x80028004;  /* SCE_KERNEL_ERROR_NOT_DORMANT */
    if (t->cpu) { cpu_free(t->cpu); t->cpu = NULL; }
    t->cpu = cpu_new(t->stack_size);
    /* the argument block is copied to the top of the new thread's stack now: the caller may reuse it */
    if (arg_size && arg_block) {
        t->cpu->r[13] -= (arg_size + 15) & ~15u;
        memcpy(M + t->cpu->r[13], M + arg_block, arg_size);
        t->arg_size = arg_size; t->arg_block = t->cpu->r[13];
    } else { t->arg_size = 0; t->arg_block = 0; }
    t->started = 1; t->ended = 0;
    pthread_mutex_lock(&threads_lock);
    running_threads++;
    pthread_mutex_unlock(&threads_lock);
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);      /* host stack: recompiled code uses a lot of it */
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t->tid, &at, thread_main, t)) rt_fatal(NULL, "cannot start thread %s", t->k.name);
    pthread_attr_destroy(&at);
    return 0;
}

void vthread_start_main(uint32_t entry, uint32_t stack_size, uint32_t priority) {
    main_thread = thread_new("main", entry, priority, stack_size, 0);
    rt_log("starting the main thread at %08x", entry);
    thread_start(main_thread, 0, 0);
}

void vthread_wait_all(void) {
    /* the game ends when its main thread does (or calls exit) */
    pthread_mutex_lock(&main_thread->m);
    while (!main_thread->ended) pthread_cond_wait(&main_thread->done, &main_thread->m);
    pthread_mutex_unlock(&main_thread->m);
    rt_log("the main thread ended (%08x)", main_thread->exit_status);
}

/* sceKernelCreateThread(name, entry, initPriority, stackSize, attr, cpuAffinityMask, option) */
HLE(sceKernelCreateThread) {
    const char *name = STR(ARG(c, 0));
    VThread *t = thread_new(name ? name : "thread", ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4));
    if (vrt_trace || getenv("VITA_THREAD_LOG")) rt_log("[thread] create %s entry %08x stack %#x priority %#x (level %d)", t->k.name, t->entry, t->stack_size, t->priority, prio_level(t->priority));
    RET(c, t->k.uid);
}
HLE(sceKernelStartThread) {
    VThread *t = (VThread *)kobj_get(ARG(c, 0), K_THREAD);
    if (!t) { RET(c, SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID); return; }
    RET(c, (uint32_t)thread_start(t, ARG(c, 1), ARG(c, 2)));
}
HLE(sceKernelExitThread) {
    exit_value = ARG(c, 0);
    if (exit_jump) longjmp(*exit_jump, 1);
    rt_fatal(c, "sceKernelExitThread outside a guest thread");
}
HLE_ALIAS(sceKernelExitDeleteThread, sceKernelExitThread)
HLE(sceKernelDeleteThread) { RET(c, 0); }
HLE(sceKernelGetThreadId) { RET(c, vthread_self()); }

static uint32_t wait_thread_end(uint32_t uid, uint32_t pstat, uint32_t ptimeout) {
    VThread *t = (VThread *)kobj_get(uid, K_THREAD);
    if (!t) return SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID;
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    pthread_mutex_lock(&t->m);
    while (t->started && !t->ended && r != ETIMEDOUT) r = cwait(&t->done, &t->m, dl, &ts);
    uint32_t st = t->exit_status; int ended = t->ended || !t->started;
    pthread_mutex_unlock(&t->m);
    timeout_left(ptimeout, &ts, r == ETIMEDOUT);
    if (!ended) return SCE_KERNEL_ERROR_WAIT_TIMEOUT;
    if (pstat) ST32(pstat, st);
    return 0;
}
HLE(sceKernelWaitThreadEnd) { RET(c, wait_thread_end(ARG(c, 0), ARG(c, 1), ARG(c, 2))); }
HLE_ALIAS(sceKernelWaitThreadEndCB, sceKernelWaitThreadEnd)
/* sceKernelGetThreadExitStatus(thid, &status) */
HLE(sceKernelGetThreadExitStatus) {
    VThread *t = (VThread *)kobj_get(ARG(c, 0), K_THREAD);
    if (!t) { RET(c, SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID); return; }
    if (t->started && !t->ended) { RET(c, 0x80028004); return; }   /* still running */
    if (ARG(c, 1)) ST32(ARG(c, 1), t->exit_status);
    RET(c, 0);
}
HLE(sceKernelDelayThread) {
    uint32_t us = ARG(c, 0);
    chain_release();
    if (self_block_seq) (*self_block_seq)++;
    if (self_blocked) *self_blocked = 1;
    usleep(us ? us : 1);
    if (self_blocked) *self_blocked = 0;
    RET(c, 0);
}
HLE_ALIAS(sceKernelDelayThreadCB, sceKernelDelayThread)
HLE(sceKernelChangeThreadPriority) { RET(c, 0); }
HLE(sceKernelChangeThreadCpuAffinityMask) { RET(c, 0); }
HLE(sceKernelGetThreadCpuAffinityMask) { RET(c, 0x70000); }
HLE(sceKernelGetThreadCurrentPriority) { RET(c, self_thread ? self_thread->priority : 0x10000100); }
HLE(sceKernelCheckCallback) { RET(c, 0); }
HLE(sceKernelGetThreadStackFreeSize) { RET(c, 0x4000); }

/* ------------------------------------------------------------------ lightweight mutexes and conditions
 * The game's work areas (32 bytes) hold a magic word and the index of the host object. */
#define LW_MAGIC 0x4c574d58u
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    uint32_t owner;            /* thread UID, 0 if free */
    int count, recursive;
} LwMutex;
typedef struct { pthread_cond_t cv; uint32_t mutex_work; VThread *waker; Waiters wl; } LwCond;
static LwMutex *lwmutexes[16384];
static LwCond *lwconds[16384];
static unsigned lwmutex_n, lwcond_n;
static pthread_mutex_t lw_lock = PTHREAD_MUTEX_INITIALIZER;

static LwMutex *lwmutex_of(uint32_t work) {
    if (!work) return NULL;
    if (LD32(work) == LW_MAGIC) {
        uint32_t k = LD32(work + 4);
        if (k < lwmutex_n) return lwmutexes[k];
    }
    /* a work area the game set up itself (zeroed): make one on first use */
    pthread_mutex_lock(&lw_lock);
    LwMutex *lm = NULL;
    if (LD32(work) == LW_MAGIC && LD32(work + 4) < lwmutex_n) lm = lwmutexes[LD32(work + 4)];
    else if (lwmutex_n < 16384) {
        lm = calloc(1, sizeof *lm);
        pthread_mutex_init(&lm->m, NULL); pthread_cond_init(&lm->cv, NULL);
        lm->recursive = 1;
        lwmutexes[lwmutex_n] = lm;
        ST32(work, LW_MAGIC); ST32(work + 4, lwmutex_n++);
    }
    pthread_mutex_unlock(&lw_lock);
    return lm;
}

/* sceKernelCreateLwMutex(work, name, attr, initCount, option) */
HLE(sceKernelCreateLwMutex) {
    uint32_t work = ARG(c, 0);
    pthread_mutex_lock(&lw_lock);
    if (lwmutex_n == 16384) { pthread_mutex_unlock(&lw_lock); RET(c, SCE_KERNEL_ERROR_NO_MEMORY); return; }
    LwMutex *lm = calloc(1, sizeof *lm);
    pthread_mutex_init(&lm->m, NULL); pthread_cond_init(&lm->cv, NULL);
    lm->recursive = (ARG(c, 2) & 0x200) != 0;
    lm->count = (int)ARG(c, 3);
    lm->owner = lm->count ? vthread_self() : 0;
    lwmutexes[lwmutex_n] = lm;
    memset(M + work, 0, 32);
    ST32(work, LW_MAGIC); ST32(work + 4, lwmutex_n++);
    pthread_mutex_unlock(&lw_lock);
    RET(c, 0);
}
HLE(sceKernelDeleteLwMutex) { RET(c, 0); }

static uint32_t lw_lock_n(LwMutex *lm, int n, uint32_t ptimeout, int try_only) {
    if (!lm) return 0x80027402;    /* SCE_KERNEL_ERROR_LW_MUTEX_ID */
    uint32_t me = vthread_self();
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    pthread_mutex_lock(&lm->m);
    if (lm->owner == me && lm->count) {
        if (!lm->recursive) { pthread_mutex_unlock(&lm->m); return 0x80027404; }   /* SCE_KERNEL_ERROR_LW_MUTEX_RECURSIVE */
        lm->count += n;
        pthread_mutex_unlock(&lm->m);
        return 0;
    }
    int waited = 0;
    while (lm->count && r != ETIMEDOUT) {
        if (try_only) { pthread_mutex_unlock(&lm->m); return 0x80027405; }   /* SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN */
        r = cwait(&lm->cv, &lm->m, dl, &ts);
        waited = 1;
    }
    if (waited) note_wait("LockLwMutex", 0, NULL);
    if (lm->count) { pthread_mutex_unlock(&lm->m); timeout_left(ptimeout, &ts, 1); return SCE_KERNEL_ERROR_WAIT_TIMEOUT; }
    lm->owner = me; lm->count = n;
    pthread_mutex_unlock(&lm->m);
    timeout_left(ptimeout, &ts, 0);
    return 0;
}
/* sceKernelLockLwMutex(work, lockCount, pTimeout) */
HLE(sceKernelLockLwMutex) { RET(c, lw_lock_n(lwmutex_of(ARG(c, 0)), (int)ARG(c, 1), ARG(c, 2), 0)); }
HLE_ALIAS(sceKernelLockLwMutexCB, sceKernelLockLwMutex)
HLE(sceKernelTryLockLwMutex) { RET(c, lw_lock_n(lwmutex_of(ARG(c, 0)), (int)ARG(c, 1), 0, 1)); }
HLE(sceKernelUnlockLwMutex) {
    LwMutex *lm = lwmutex_of(ARG(c, 0));
    if (!lm) { RET(c, 0x80027402); return; }
    pthread_mutex_lock(&lm->m);
    int n = (int)ARG(c, 1);
    if (lm->count < n) { pthread_mutex_unlock(&lm->m); RET(c, 0x80027406); return; }   /* LW_MUTEX_UNLOCK_UDF */
    lm->count -= n;
    if (!lm->count) { lm->owner = 0; pthread_cond_broadcast(&lm->cv); }
    pthread_mutex_unlock(&lm->m);
    RET(c, 0);
}
/* sceKernelGetLwMutexInfo(work, info): info is SceKernelLwMutexInfo (size, uid, name[32], attr, work,
   initCount, currentCount, currentOwnerId, numWaitThreads) */
HLE(sceKernelGetLwMutexInfo) {
    LwMutex *lm = lwmutex_of(ARG(c, 0));
    uint32_t info = ARG(c, 1);
    if (!lm || !info) { RET(c, 0x80027402); return; }
    pthread_mutex_lock(&lm->m);
    ST32(info + 4, ARG(c, 0)); ST32(info + 40, lm->recursive ? 0x200 : 0); ST32(info + 44, ARG(c, 0));
    ST32(info + 52, (uint32_t)lm->count); ST32(info + 56, lm->owner); ST32(info + 60, 0);
    pthread_mutex_unlock(&lm->m);
    RET(c, 0);
}

static LwCond *lwcond_of(uint32_t work) {
    if (work && LD32(work) == LW_MAGIC + 1 && LD32(work + 4) < lwcond_n) return lwconds[LD32(work + 4)];
    return NULL;
}
/* sceKernelCreateLwCond(work, name, attr, lwMutexWork, option) */
HLE(sceKernelCreateLwCond) {
    uint32_t work = ARG(c, 0);
    pthread_mutex_lock(&lw_lock);
    if (lwcond_n == 16384) { pthread_mutex_unlock(&lw_lock); RET(c, SCE_KERNEL_ERROR_NO_MEMORY); return; }
    LwCond *lc = calloc(1, sizeof *lc);
    pthread_cond_init(&lc->cv, NULL);
    lc->mutex_work = ARG(c, 3);
    lwconds[lwcond_n] = lc;
    memset(M + work, 0, 16);
    ST32(work, LW_MAGIC + 1); ST32(work + 4, lwcond_n++);
    pthread_mutex_unlock(&lw_lock);
    lwmutex_of(lc->mutex_work);
    RET(c, 0);
}
HLE(sceKernelDeleteLwCond) { RET(c, 0); }
/* sceKernelWaitLwCond(work, pTimeout): releases the mutex completely while it waits */
HLE(sceKernelWaitLwCond) {
    LwCond *lc = lwcond_of(ARG(c, 0));
    if (!lc) { RET(c, 0x80027802); return; }
    LwMutex *lm = lwmutex_of(lc->mutex_work);
    uint32_t me = vthread_self(), ptimeout = ARG(c, 1);
    struct timespec ts; int dl = deadline_of(ptimeout, &ts);
    pthread_mutex_lock(&lm->m);
    int saved = lm->count;
    lm->count = 0; lm->owner = 0;
    pthread_cond_broadcast(&lm->cv);
    waiters_add(&lc->wl, self_thread);
    int r = cwait(&lc->cv, &lm->m, dl, &ts);
    waiters_remove(&lc->wl, self_thread);
    while (lm->count) pthread_cond_wait(&lm->cv, &lm->m);
    lm->owner = me; lm->count = saved ? saved : 1;
    VThread *waker = lc->waker;
    pthread_mutex_unlock(&lm->m);
    note_wait("WaitLwCond", ARG(c, 0), r == ETIMEDOUT ? NULL : waker);
    if (r != ETIMEDOUT) chain_defer();
    timeout_left(ptimeout, &ts, r == ETIMEDOUT);
    RET(c, r == ETIMEDOUT ? SCE_KERNEL_ERROR_WAIT_TIMEOUT : 0);
}
HLE_ALIAS(sceKernelWaitLwCondCB, sceKernelWaitLwCond)
static void lwcond_wake(CPU *c, int all) {
    LwCond *lc = lwcond_of(ARG(c, 0));
    if (!lc) { RET(c, 0x80027802); return; }
    LwMutex *lm = lwmutex_of(lc->mutex_work);
    pthread_mutex_lock(&lm->m);
    lc->waker = self_thread;
    if (all) { chain_mark(&lc->wl); pthread_cond_broadcast(&lc->cv); } else pthread_cond_signal(&lc->cv);
    pthread_mutex_unlock(&lm->m);
    if (all) chain_wait();
    RET(c, 0);
}
HLE(sceKernelSignalLwCond) { lwcond_wake(c, 0); }
HLE(sceKernelSignalLwCondAll) { lwcond_wake(c, 1); }

/* ------------------------------------------------------------------ semaphores */
typedef struct { KObj k; pthread_mutex_t m; pthread_cond_t cv; int count, max; VThread *waker; Waiters wl; } Sema;
/* sceKernelCreateSema(name, attr, initCount, maxCount, option) */
HLE(sceKernelCreateSema) {
    Sema *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, NULL); pthread_cond_init(&s->cv, NULL);
    s->count = (int)ARG(c, 2); s->max = (int)ARG(c, 3);
    RET(c, kobj_add(&s->k, K_SEMA, STR(ARG(c, 0))));
}
HLE(sceKernelDeleteSema) { kobj_del(ARG(c, 0)); RET(c, 0); }
/* sceKernelWaitSema(uid, needCount, pTimeout) */
static uint32_t sema_wait(uint32_t uid, int need, uint32_t ptimeout, int poll) {
    Sema *s = (Sema *)kobj_get(uid, K_SEMA);
    if (!s) return 0x80028141;   /* SCE_KERNEL_ERROR_UNKNOWN_SEMA_ID */
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    pthread_mutex_lock(&s->m);
    int waited = 0;
    while (s->count < need && r != ETIMEDOUT) {
        if (poll) { pthread_mutex_unlock(&s->m); return 0x80028143; }   /* SEMA_ZERO */
        waiters_add(&s->wl, self_thread);
        r = cwait(&s->cv, &s->m, dl, &ts);
        waiters_remove(&s->wl, self_thread);
        waited = 1;
    }
    int ok = s->count >= need;
    if (ok) s->count -= need;
    VThread *waker = s->waker;
    pthread_mutex_unlock(&s->m);
    note_wait("WaitSema", uid, waited ? waker : NULL);
    if (ok && waited) chain_defer();
    timeout_left(ptimeout, &ts, !ok);
    return ok ? 0 : SCE_KERNEL_ERROR_WAIT_TIMEOUT;
}
HLE(sceKernelWaitSema) { RET(c, sema_wait(ARG(c, 0), (int)ARG(c, 1), ARG(c, 2), 0)); }
HLE_ALIAS(sceKernelWaitSemaCB, sceKernelWaitSema)
HLE(sceKernelPollSema) { RET(c, sema_wait(ARG(c, 0), (int)ARG(c, 1), 0, 1)); }
HLE(sceKernelSignalSema) {
    Sema *s = (Sema *)kobj_get(ARG(c, 0), K_SEMA);
    if (!s) { RET(c, 0x80028141); return; }
    pthread_mutex_lock(&s->m);
    s->count += (int)ARG(c, 1);
    if (s->max > 0 && s->count > s->max) s->count = s->max;
    s->waker = self_thread;
    chain_mark(&s->wl);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->m);
    chain_wait();
    RET(c, 0);
}

/* ------------------------------------------------------------------ event flags */
typedef struct { KObj k; pthread_mutex_t m; pthread_cond_t cv; uint32_t bits, attr; VThread *waker; Waiters wl; } Evf;
#define EVF_AND 0
#define EVF_OR 1
#define EVF_CLEAR_ALL 2
#define EVF_CLEAR_PAT 4
static int evf_match(uint32_t bits, uint32_t want, uint32_t mode) {
    return (mode & EVF_OR) ? (bits & want) != 0 : (bits & want) == want;
}
HLE(sceKernelCreateEventFlag) {
    Evf *e = calloc(1, sizeof *e);
    pthread_mutex_init(&e->m, NULL); pthread_cond_init(&e->cv, NULL);
    e->attr = ARG(c, 1); e->bits = ARG(c, 2);
    RET(c, kobj_add(&e->k, K_EVF, STR(ARG(c, 0))));
}
HLE(sceKernelDeleteEventFlag) { kobj_del(ARG(c, 0)); RET(c, 0); }
HLE(sceKernelSetEventFlag) {
    Evf *e = (Evf *)kobj_get(ARG(c, 0), K_EVF);
    if (!e) { RET(c, 0x800201A9); return; }
    pthread_mutex_lock(&e->m);
    e->bits |= ARG(c, 1);
    e->waker = self_thread;
    chain_mark(&e->wl);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    chain_wait();
    RET(c, 0);
}
HLE(sceKernelClearEventFlag) {
    Evf *e = (Evf *)kobj_get(ARG(c, 0), K_EVF);
    if (!e) { RET(c, 0x800201A9); return; }
    pthread_mutex_lock(&e->m);
    e->bits &= ARG(c, 1);
    pthread_mutex_unlock(&e->m);
    RET(c, 0);
}
/* sceKernelWaitEventFlag(uid, bitPattern, waitMode, pResultPat, pTimeout) */
static uint32_t evf_wait(CPU *c, int poll) {
    Evf *e = (Evf *)kobj_get(ARG(c, 0), K_EVF);
    if (!e) return 0x800201A9;
    uint32_t want = ARG(c, 1), mode = ARG(c, 2), pres = ARG(c, 3), ptimeout = poll ? 0 : ARG(c, 4);
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    pthread_mutex_lock(&e->m);
    int waited = 0;
    while (!evf_match(e->bits, want, mode) && r != ETIMEDOUT) {
        if (poll) { if (pres) ST32(pres, e->bits); pthread_mutex_unlock(&e->m); return 0x800201AF; }   /* EVF_COND */
        waiters_add(&e->wl, self_thread);
        r = cwait(&e->cv, &e->m, dl, &ts);
        waiters_remove(&e->wl, self_thread);
        waited = 1;
    }
    int ok = evf_match(e->bits, want, mode);
    if (pres) ST32(pres, e->bits);
    if (ok) {
        if (mode & EVF_CLEAR_ALL) e->bits = 0;
        else if (mode & EVF_CLEAR_PAT) e->bits &= ~want;
    }
    VThread *waker = e->waker;
    pthread_mutex_unlock(&e->m);
    note_wait("WaitEventFlag", ARG(c, 0), waited ? waker : NULL);
    if (ok && waited) chain_defer();
    timeout_left(ptimeout, &ts, !ok);
    return ok ? 0 : SCE_KERNEL_ERROR_WAIT_TIMEOUT;
}
HLE(sceKernelWaitEventFlag) { RET(c, evf_wait(c, 0)); }
HLE_ALIAS(sceKernelWaitEventFlagCB, sceKernelWaitEventFlag)
HLE(sceKernelPollEventFlag) { RET(c, evf_wait(c, 1)); }

/* ------------------------------------------------------------------ simple events */
typedef struct { KObj k; pthread_mutex_t m; pthread_cond_t cv; uint32_t bits, attr; uint64_t data; VThread *waker; Waiters wl; } SEvent;
/* sceKernelCreateSimpleEvent(name, attr, initPattern, option) */
HLE(sceKernelCreateSimpleEvent) {
    SEvent *e = calloc(1, sizeof *e);
    pthread_mutex_init(&e->m, NULL); pthread_cond_init(&e->cv, NULL);
    e->attr = ARG(c, 1); e->bits = ARG(c, 2);
    RET(c, kobj_add(&e->k, K_SIMPLEEVENT, STR(ARG(c, 0))));
}
HLE(sceKernelDeleteSimpleEvent) { kobj_del(ARG(c, 0)); RET(c, 0); }
/* sceKernelSetEvent(uid, setPattern, u64 userData) */
HLE(sceKernelSetEvent) {
    SEvent *e = (SEvent *)kobj_get(ARG(c, 0), K_SIMPLEEVENT);
    if (!e) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->bits |= ARG(c, 1);
    e->data = ARG64(c, 2);
    e->waker = self_thread;
    chain_mark(&e->wl);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    chain_wait();
    RET(c, 0);
}
HLE(sceKernelClearEvent) {
    SEvent *e = (SEvent *)kobj_get(ARG(c, 0), K_SIMPLEEVENT);
    if (!e) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    pthread_mutex_lock(&e->m);
    e->bits &= ~ARG(c, 1);
    pthread_mutex_unlock(&e->m);
    RET(c, 0);
}
/* sceKernelWaitEvent(uid, waitPattern, pResultPattern, pUserData, pTimeout) */
HLE(sceKernelWaitEvent) {
    SEvent *e = (SEvent *)kobj_get(ARG(c, 0), K_SIMPLEEVENT);
    if (!e) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t want = ARG(c, 1), pres = ARG(c, 2), pdata = ARG(c, 3), ptimeout = ARG(c, 4);
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    pthread_mutex_lock(&e->m);
    int waited = 0;
    while (!(e->bits & want) && r != ETIMEDOUT) {
        waiters_add(&e->wl, self_thread);
        r = cwait(&e->cv, &e->m, dl, &ts);
        waiters_remove(&e->wl, self_thread);
        waited = 1;
    }
    int ok = (e->bits & want) != 0;
    if (pres) ST32(pres, e->bits & want);
    if (pdata) { ST32(pdata, (uint32_t)e->data); ST32(pdata + 4, (uint32_t)(e->data >> 32)); }
    if (ok && (e->attr & 0x00000100u)) e->bits &= ~want;    /* SCE_KERNEL_EVENT_ATTR_AUTO_RESET */
    VThread *waker = e->waker;
    pthread_mutex_unlock(&e->m);
    note_wait("WaitEvent", ARG(c, 0), waited ? waker : NULL);
    if (ok && waited) chain_defer();
    timeout_left(ptimeout, &ts, !ok);
    RET(c, ok ? 0 : SCE_KERNEL_ERROR_WAIT_TIMEOUT);
}
HLE_ALIAS(sceKernelWaitEventCB, sceKernelWaitEvent)

/* ------------------------------------------------------------------ message pipes */
typedef struct { KObj k; pthread_mutex_t m; pthread_cond_t cv; uint8_t *buf; uint32_t size, head, used; } MsgPipe;
/* sceKernelCreateMsgPipe(name, type, attr, bufSize, option) */
HLE(sceKernelCreateMsgPipe) {
    MsgPipe *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->m, NULL); pthread_cond_init(&p->cv, NULL);
    p->size = ARG(c, 3) ? ARG(c, 3) : 4096;
    p->buf = malloc(p->size);
    RET(c, kobj_add(&p->k, K_MSGPIPE, STR(ARG(c, 0))));
}
HLE(sceKernelDeleteMsgPipe) { kobj_del(ARG(c, 0)); RET(c, 0); }
/* sceKernelSendMsgPipe(uid, buf, size, waitMode, pResult, pTimeout); waitMode bit 0: as much as fits */
HLE(sceKernelSendMsgPipe) {
    MsgPipe *p = (MsgPipe *)kobj_get(ARG(c, 0), K_MSGPIPE);
    if (!p) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t src = ARG(c, 1), n = ARG(c, 2), mode = ARG(c, 3), pres = ARG(c, 4), ptimeout = ARG(c, 5);
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    uint32_t done = 0;
    pthread_mutex_lock(&p->m);
    while (done < n && r != ETIMEDOUT) {
        while (p->used < p->size && done < n) {
            p->buf[(p->head + p->used) % p->size] = M[src + done];
            p->used++; done++;
        }
        pthread_cond_broadcast(&p->cv);
        if (done < n) { if (mode & 1) break; r = cwait(&p->cv, &p->m, dl, &ts); }
    }
    pthread_mutex_unlock(&p->m);
    if (pres) ST32(pres, done);
    RET(c, done == n || (mode & 1) ? 0 : SCE_KERNEL_ERROR_WAIT_TIMEOUT);
}
HLE(sceKernelReceiveMsgPipe) {
    MsgPipe *p = (MsgPipe *)kobj_get(ARG(c, 0), K_MSGPIPE);
    if (!p) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t dst = ARG(c, 1), n = ARG(c, 2), mode = ARG(c, 3), pres = ARG(c, 4), ptimeout = ARG(c, 5);
    struct timespec ts; int dl = deadline_of(ptimeout, &ts), r = 0;
    uint32_t done = 0;
    pthread_mutex_lock(&p->m);
    while (done < n && r != ETIMEDOUT) {
        while (p->used && done < n) {
            M[dst + done] = p->buf[p->head];
            p->head = (p->head + 1) % p->size; p->used--; done++;
        }
        pthread_cond_broadcast(&p->cv);
        if (done < n) { if ((mode & 1) && done) break; r = cwait(&p->cv, &p->m, dl, &ts); }
    }
    pthread_mutex_unlock(&p->m);
    if (pres) ST32(pres, done);
    RET(c, done == n || ((mode & 1) && done) ? 0 : SCE_KERNEL_ERROR_WAIT_TIMEOUT);
}
HLE_ALIAS(sceKernelReceiveMsgPipeCB, sceKernelReceiveMsgPipe)
HLE_ALIAS(sceKernelSendMsgPipeCB, sceKernelSendMsgPipe)

/* ------------------------------------------------------------------ memory blocks */
typedef struct { KObj k; uint32_t addr, size, type; } MemBlock;
/* sceKernelAllocMemBlock(name, type, size, opt); opt->alignment (offset 8) if attr bit 2 */
HLE(sceKernelAllocMemBlock) {
    uint32_t type = ARG(c, 1), size = ARG(c, 2), opt = ARG(c, 3), align = 4096;
    if (type == 0x09408060u || type == 0x0c80d060u || type == 0x0d808060u) align = 256 * 1024;   /* CDRAM / phycont */
    if (opt && (LD32(opt + 4) & 4)) align = LD32(opt + 8);
    if (align < 4096) align = 4096;
    uint32_t a = block_alloc(size, align);
    if (!a) { rt_log("[memblock] out of space for %s (%#x bytes)", STR(ARG(c, 0)), size); RET(c, SCE_KERNEL_ERROR_NO_MEMORY); return; }
    MemBlock *b = calloc(1, sizeof *b);
    b->addr = a; b->size = size; b->type = type;
    uint32_t uid = kobj_add(&b->k, K_MEMBLOCK, STR(ARG(c, 0)));
    if (vrt_trace) rt_log("[memblock] %s: %#x bytes at %08x (type %08x)", b->k.name, size, a, type);
    RET(c, uid);
}
HLE(sceKernelFreeMemBlock) {
    MemBlock *b = (MemBlock *)kobj_get(ARG(c, 0), K_MEMBLOCK);
    if (!b) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    block_free(b->addr);
    kobj_del(ARG(c, 0));
    RET(c, 0);
}
HLE(sceKernelGetMemBlockBase) {
    MemBlock *b = (MemBlock *)kobj_get(ARG(c, 0), K_MEMBLOCK);
    if (!b) { RET(c, SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    ST32(ARG(c, 1), b->addr);
    RET(c, 0);
}
/* finds the block holding an address: scans the UIDs (rare) */
HLE(sceKernelFindMemBlockByAddr) {
    uint32_t a = ARG(c, 0);
    for (uint32_t k = 1; k < 65536; k++) {
        MemBlock *b = (MemBlock *)kobj_get(0x40010000u + (k << 1) + 1, K_MEMBLOCK);
        if (b && a >= b->addr && a < b->addr + b->size) { RET(c, b->k.uid); return; }
    }
    RET(c, 0x80020212);
}
HLE(sceKernelGetMemBlockInfoByAddr) { RET(c, 0x80020212); }

/* ------------------------------------------------------------------ time */
HLE(sceKernelGetProcessTime) { uint64_t t = vrt_usec(); if (ARG(c, 0)) { ST32(ARG(c, 0), (uint32_t)t); ST32(ARG(c, 0) + 4, (uint32_t)(t >> 32)); } RET(c, 0); }
HLE(sceKernelGetProcessTimeLow) { RET(c, (uint32_t)vrt_usec()); }
HLE(sceKernelGetProcessTimeWide) { RET64(c, vrt_usec()); }
HLE(sceKernelGetSystemTimeWide) { RET64(c, vrt_usec()); }
HLE(sceKernelGetSystemTimeLow) { RET(c, (uint32_t)vrt_usec()); }

/* ------------------------------------------------------------------ modules and misc */
typedef struct { KObj k; } Module;
/* sceKernelLoadStartModule(path, args, argp, flags, option, status): the system modules a game loads
   from sce_module (libc, libfios2, libult) are all native here */
HLE(sceKernelLoadStartModule) {
    const char *path = STR(ARG(c, 0));
    rt_log("[module] %s: native", path ? path : "?");
    Module *m = calloc(1, sizeof *m);
    uint32_t pstatus = ARG(c, 5);
    if (pstatus) ST32(pstatus, 0);
    RET(c, kobj_add(&m->k, K_MODULE, path));
}
HLE(sceKernelStopUnloadModule) { RET(c, 0); }
HLE(__stack_chk_fail) { rt_fatal(c, "stack smashing detected"); }
HLE(__sce_aeabi_idiv0) { RET(c, 0); }
HLE(__sce_aeabi_ldiv0) { RET64(c, 0); }
HLE(sceKernelGetCurrentThreadVfpException) { RET(c, 0); }
HLE(sceKernelClearCurrentThreadVfpException) { RET(c, 0); }
HLE(sceKernelPowerTick) { RET(c, 0); }
HLE(sceKernelIsPSVitaTV) { RET(c, 0); }
HLE(sceKernelGetFreeMemorySize) {
    uint32_t info = ARG(c, 0);
    if (info) { ST32(info + 4, 200u << 20); ST32(info + 8, 100u << 20); ST32(info + 12, 50u << 20); }
    RET(c, 0);
}
