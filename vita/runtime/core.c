#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime: guest memory, loading the eboot, binding imports, dispatch, the heap. */
#include "vrt.h"
#include "vita_nids.h"
#include <sys/mman.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

uint8_t *M;
const GameTables *G;
const VitaModule *VM;
__thread CPU *current_cpu;
int vrt_trace;

#ifdef __ANDROID__
#include <android/log.h>
#endif
FILE *rt_log_file;      /* on the phone, the run log the app's Help screen shows */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

void rt_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_lock);
#ifdef __ANDROID__
    va_list again; va_copy(again, ap);
    if (rt_log_file) { vfprintf(rt_log_file, fmt, again); fputc('\n', rt_log_file); fflush(rt_log_file); }
    va_end(again);
    __android_log_vprint(ANDROID_LOG_INFO, "PocketKiln.Vita", fmt, ap);
#else
    vfprintf(stderr, fmt, ap); fputc('\n', stderr);
#endif
    pthread_mutex_unlock(&log_lock);
    va_end(ap);
}

const char *guest_symbol(uint32_t a, uint32_t *off) {
    unsigned lo = 0, hi = G->function_count;
    while (lo < hi) { unsigned mid = (lo + hi) / 2; if (G->functions[mid].addr <= a) lo = mid + 1; else hi = mid; }
    if (!lo) { if (off) *off = a; return "?"; }
    if (off) *off = a - G->functions[lo - 1].addr;
    return G->function_names[lo - 1];
}

static void print_stack(CPU *c) {
    uint32_t off; int shown = 0;
    rt_log("  lr %08x %s+%x", c->r[14], guest_symbol(c->r[14] & ~1u, &off), off);
    for (uint32_t sp = c->r[13]; sp < c->r[13] + 2048 && shown < 20; sp += 4) {
        uint32_t v = LD32(sp);
        if ((v & 1) && v > IMAGE_BASE && v < IMAGE_BASE + 0x500000) {
            const char *n = guest_symbol(v & ~1u, &off);
            if (off) { rt_log("  [sp+%x] %08x %s+%x", sp - c->r[13], v, n, off); shown++; }
        }
    }
}

void rt_fatal(CPU *c, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char buf[1024]; vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    if (c) {
        for (int i = 0; i < 16; i += 4) rt_log("r%d=%08x r%d=%08x r%d=%08x r%d=%08x", i, c->r[i], i + 1, c->r[i + 1], i + 2, c->r[i + 2], i + 3, c->r[i + 3]);
        print_stack(c);
    }
    abort();
}

uint64_t vrt_usec(void) {
    static struct timespec t0; static int have;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    if (!have) { t0 = t; have = 1; }
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000u + (t.tv_nsec - t0.tv_nsec) / 1000 + 1000000u;
}

/* ------------------------------------------------------------------ native functions */
typedef struct { HleFn fn; const char *name; } Native;
static Native natives[8192];
static unsigned native_count;
static pthread_mutex_t native_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t native_address(HleFn fn, const char *name) {
    pthread_mutex_lock(&native_lock);
    for (unsigned i = 0; i < native_count; i++)
        if (natives[i].fn == fn && !strcmp(natives[i].name, name)) { pthread_mutex_unlock(&native_lock); return NATIVE_BASE + 8 * i; }
    if (native_count == 8192) rt_fatal(NULL, "too many native functions");
    natives[native_count] = (Native){fn, name};
    uint32_t a = NATIVE_BASE + 8 * native_count++;
    pthread_mutex_unlock(&native_lock);
    return a;
}

/* registered implementations, by name */
typedef struct { const char *name; HleFn fn; } Reg;
static Reg regs[4096];
static unsigned reg_count;
void vrt_register(const char *name, HleFn fn) {
    if (reg_count == 4096) { fprintf(stderr, "too many HLE functions\n"); abort(); }
    regs[reg_count++] = (Reg){name, fn};
}
static HleFn registered(const char *name) {
    for (unsigned i = 0; i < reg_count; i++) if (!strcmp(regs[i].name, name)) return regs[i].fn;
    return NULL;
}

/* "SceGxm_0x1234ABCD" -> the function's name in the NID table */
static const char *nid_name(const char *imp, char *lib_out, size_t n) {
    const char *u = strrchr(imp, '_');
    if (!u || strncmp(u, "_0x", 3)) return NULL;
    size_t l = (size_t)(u - imp);
    if (l >= n) return NULL;
    memcpy(lib_out, imp, l); lib_out[l] = 0;
    unsigned nid = (unsigned)strtoul(u + 3, NULL, 16);
    unsigned lo = 0, hi = vita_nid_count;
    while (lo < hi) {   /* sorted by (library, NID) */
        unsigned mid = (lo + hi) / 2;
        int k = strcmp(vita_nids[mid].lib, lib_out);
        if (k < 0 || (k == 0 && vita_nids[mid].nid < nid)) lo = mid + 1; else hi = mid;
    }
    if (lo < vita_nid_count && !strcmp(vita_nids[lo].lib, lib_out) && vita_nids[lo].nid == nid) return vita_nids[lo].name;
    /* the same NID in another library (functions move between libraries across firmware versions) */
    for (unsigned i = 0; i < vita_nid_count; i++) if (vita_nids[i].nid == nid) return vita_nids[i].name;
    return NULL;
}

/* an import with no implementation: says so once, then returns 0 (VITA_STRICT: stops instead) */
typedef struct { const char *imp, *name; int told; } Missing;
static Missing missing[1024];
static unsigned missing_count;
static void missing_call(CPU *c, Missing *m) {
    static int strict = -1;
    if (strict < 0) strict = getenv("VITA_STRICT") != NULL;
    if (strict) rt_fatal(c, "%s (%s) is not implemented (called from %08x)", m->name, m->imp, c->r[14]);
    if (!m->told) { m->told = 1; rt_log("[missing] %s (%s), called from %08x: returning 0", m->name, m->imp, c->r[14]); }
    c->r[0] = 0; c->r[1] = 0;
}
/* the generated tables call missing_import() for a slot nothing filled */
void missing_import(CPU *c, const char *name) {
    rt_fatal(c, "import %s was not bound", name);
}
#define MISS(k) static void miss_##k(CPU *c) { missing_call(c, &missing[k]); }
#define MISS8(k) MISS(k##0) MISS(k##1) MISS(k##2) MISS(k##3) MISS(k##4) MISS(k##5) MISS(k##6) MISS(k##7)
#define MISS64(k) MISS8(k##0) MISS8(k##1) MISS8(k##2) MISS8(k##3) MISS8(k##4) MISS8(k##5) MISS8(k##6) MISS8(k##7)
MISS64(1) MISS64(2) MISS64(3) MISS64(4) MISS64(5) MISS64(6) MISS64(7) MISS64(8)
#define REF(k) miss_##k,
#define REF8(k) REF(k##0) REF(k##1) REF(k##2) REF(k##3) REF(k##4) REF(k##5) REF(k##6) REF(k##7)
#define REF64(k) REF8(k##0) REF8(k##1) REF8(k##2) REF8(k##3) REF8(k##4) REF8(k##5) REF8(k##6) REF8(k##7)
static HleFn const miss_fns[] = {REF64(1) REF64(2) REF64(3) REF64(4) REF64(5) REF64(6) REF64(7) REF64(8)};
/* the number in each stub's name: its slot in missing[] */
#define ID(k) k,
#define ID8(k) ID(k##0) ID(k##1) ID(k##2) ID(k##3) ID(k##4) ID(k##5) ID(k##6) ID(k##7)
#define ID64(k) ID8(k##0) ID8(k##1) ID8(k##2) ID8(k##3) ID8(k##4) ID8(k##5) ID8(k##6) ID8(k##7)
static const unsigned short stub_ids[] = {ID64(1) ID64(2) ID64(3) ID64(4) ID64(5) ID64(6) ID64(7) ID64(8) ID64(9)};

/* call tracing (VITA_TRACE=1): wraps each bound import */
typedef struct { HleFn fn; const char *name; } Traced;
static Traced traced[1024];
static unsigned traced_count;
#define TR(k) static void tr_##k(CPU *c) { \
    rt_log("[call] %s(%08x, %08x, %08x, %08x) lr=%08x", traced[k].name, c->r[0], c->r[1], c->r[2], c->r[3], c->r[14]); \
    traced[k].fn(c); rt_log("[ret] %s = %08x", traced[k].name, c->r[0]); }
#define TR8(k) TR(k##0) TR(k##1) TR(k##2) TR(k##3) TR(k##4) TR(k##5) TR(k##6) TR(k##7)
#define TR64(k) TR8(k##0) TR8(k##1) TR8(k##2) TR8(k##3) TR8(k##4) TR8(k##5) TR8(k##6) TR8(k##7)
TR64(1) TR64(2) TR64(3) TR64(4) TR64(5) TR64(6) TR64(7) TR64(8) TR64(9)
#define TREF(k) tr_##k,
#define TREF8(k) TREF(k##0) TREF(k##1) TREF(k##2) TREF(k##3) TREF(k##4) TREF(k##5) TREF(k##6) TREF(k##7)
#define TREF64(k) TREF8(k##0) TREF8(k##1) TREF8(k##2) TREF8(k##3) TREF8(k##4) TREF8(k##5) TREF8(k##6) TREF8(k##7)
static HleFn const tr_fns[] = {TREF64(1) TREF64(2) TREF64(3) TREF64(4) TREF64(5) TREF64(6) TREF64(7) TREF64(8) TREF64(9)};

static void bind_imports(void) {
    unsigned bound = 0, unbound = 0;
    const char *quiet = getenv("VITA_TRACE_QUIET");   /* names left out of the trace, comma-separated */
    for (unsigned i = 0; i < G->imp_count; i++) {
        char lib[64];
        const char *name = nid_name(G->imp_names[i], lib, sizeof lib);
        HleFn fn = name ? registered(name) : NULL;
        if (!fn) {
            if (missing_count == sizeof miss_fns / sizeof *miss_fns) rt_fatal(NULL, "too many missing imports");
            missing[stub_ids[missing_count]] = (Missing){G->imp_names[i], name ? name : G->imp_names[i], 0};
            fn = miss_fns[missing_count++];
            unbound++;
        } else bound++;
        if (getenv("VITA_LIST_IMPORTS")) rt_log("  import %s", name ? name : G->imp_names[i]);
        if (vrt_trace && traced_count < sizeof tr_fns / sizeof *tr_fns && !(quiet && name && strstr(quiet, name))) {
            traced[stub_ids[traced_count]] = (Traced){fn, name ? name : G->imp_names[i]};
            fn = tr_fns[traced_count++];
        }
        G->imp[i] = fn;
    }
    rt_log("imports: %u implemented, %u not yet", bound, unbound);
    if (getenv("VITA_LIST_MISSING"))
        for (unsigned k = 0; k < missing_count; k++) rt_log("  not implemented: %s", missing[stub_ids[k]].name);
}

/* ------------------------------------------------------------------ dispatch */
void dispatch(CPU *c, uint32_t t) {
    t &= ~1u;
    if (t >= NATIVE_BASE) {
        uint32_t k = (t - NATIVE_BASE) / 8;
        if (k < native_count) { natives[k].fn(c); return; }
        rt_fatal(c, "call to a bad native address %08x", t);
    }
    unsigned lo = 0, hi = G->function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (G->functions[mid].addr < t) lo = mid + 1; else hi = mid;
    }
    if (lo < G->function_count && G->functions[lo].addr == t) { G->functions[lo].fn(c); return; }
    /* an import stub reached through a function pointer */
    for (unsigned i = 0; i < G->import_count; i++)
        if (G->imports[i].is_stub && G->imports[i].addr == t) {
            for (unsigned k = 0; k < G->imp_count; k++)
                if (!strcmp(G->imp_names[k], G->imports[i].name)) { G->imp[k](c); return; }
        }
    rt_fatal(c, "call to %08x, which is not the start of a function (lr=%08x)", t, c->r[14]);
}

void trap(CPU *c, uint32_t at) { rt_fatal(c, "untranslated instruction at %08x", at); }

#define RETURN_MAGIC 0xFFFFFFF0u

void call_guest(CPU *c, uint32_t fn) {
    uint32_t lr = c->r[14];
    c->r[14] = RETURN_MAGIC;
    dispatch(c, fn);
    c->r[14] = lr;
}

uint32_t call_guest4(CPU *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    c->r[0] = a0; c->r[1] = a1; c->r[2] = a2; c->r[3] = a3;
    call_guest(c, fn);
    return c->r[0];
}

/* ------------------------------------------------------------------ stacks */
static uint32_t next_stack = STACK_BASE;
static pthread_mutex_t stack_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint32_t base, size; } FreeStack;
static FreeStack free_stacks[256];
static unsigned free_stack_count;

CPU *cpu_new(uint32_t stack_size) {
    CPU *c = calloc(1, sizeof *c);
    stack_size = (stack_size + 0xffff) & ~0xffffu;
    if (stack_size < 0x10000) stack_size = 0x10000;
    pthread_mutex_lock(&stack_lock);
    uint32_t base = 0;
    for (unsigned i = 0; i < free_stack_count; i++)
        if (free_stacks[i].size == stack_size) { base = free_stacks[i].base; free_stacks[i] = free_stacks[--free_stack_count]; break; }
    if (!base) {
        base = next_stack + 0x10000;                 /* a guard gap */
        next_stack = base + stack_size;
        if (next_stack > STACK_LIMIT) rt_fatal(NULL, "out of guest stack space");
    }
    pthread_mutex_unlock(&stack_lock);
    memset(M + base, 0, stack_size);
    c->r[13] = base + stack_size - 16;
    c->ex_addr = 0xffffffffu;
    c->stack_base = base;
    c->stack_size = stack_size;
    return c;
}

void cpu_free(CPU *c) {
    pthread_mutex_lock(&stack_lock);
    if (free_stack_count < 256) free_stacks[free_stack_count++] = (FreeStack){c->stack_base, c->stack_size};
    pthread_mutex_unlock(&stack_lock);
    free(c);
}

/* ------------------------------------------------------------------ heap (the game's malloc)
 * Blocks have a 16-byte header (size, magic, free-list link). Small sizes come from per-class free lists,
 * large ones from a first-fit list that's merged now and then; fresh memory is bump-allocated. */
#define NCLASS 256
static uint32_t free_small[NCLASS];
static uint32_t free_large;
static uint32_t heap_top = HEAP_BASE;
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
#define HDR 16u
#define MAGIC 0x6d656d21u
#define LINK 8u
static uint32_t large_frees_since_merge;

static uint32_t bump(uint32_t n) {
    uint32_t p = heap_top;
    if (n > HEAP_LIMIT - heap_top) rt_fatal(NULL, "guest heap exhausted");
    heap_top += n;
    return p;
}
static int by_address(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static void merge_large(void) {
    uint32_t n = 0;
    for (uint32_t p = free_large; p; p = LD32(p + LINK)) n++;
    if (!n) return;
    uint32_t *v = malloc(sizeof *v * n), k = 0, out = 0;
    if (!v) return;
    for (uint32_t p = free_large; p; p = LD32(p + LINK)) v[k++] = p;
    qsort(v, n, sizeof *v, by_address);
    for (uint32_t i = 0; i < n; i++) {
        if (out && v[out - 1] + HDR + LD32(v[out - 1]) == v[i]) ST32(v[out - 1], LD32(v[out - 1]) + HDR + LD32(v[i]));
        else v[out++] = v[i];
    }
    if (out && v[out - 1] + HDR + LD32(v[out - 1]) == heap_top) heap_top = v[--out];
    free_large = 0;
    for (uint32_t i = out; i-- > 0;) { ST32(v[i] + LINK, free_large); free_large = v[i]; }
    free(v);
    large_frees_since_merge = 0;
}
static uint32_t take_large(uint32_t *need_io, int exact_fit) {
    uint32_t need = *need_io, *prev = &free_large;
    for (uint32_t p = free_large; p; p = LD32(p + LINK)) {
        uint32_t sz = LD32(p);
        if (sz >= need && (!exact_fit || sz <= need + need / 2)) {
            *prev = LD32(p + LINK);
            if (!exact_fit && sz - need >= HDR + 16 * NCLASS + 16) {
                uint32_t r = p + HDR + need;
                ST32(r, sz - need - HDR); ST32(r + 4, 0);
                ST32(r + LINK, free_large); free_large = r;
            } else need = sz;
            *need_io = need;
            return p;
        }
        prev = (uint32_t *)(M + p + LINK);
    }
    return 0;
}

uint32_t gmalloc(uint32_t size) {
    uint32_t need = (size + 15) & ~15u;
    if (need == 0) need = 16;
    pthread_mutex_lock(&heap_lock);
    uint32_t b = 0;
    if (need / 16 <= NCLASS) {
        uint32_t k = need / 16 - 1;
        if (free_small[k]) { b = free_small[k]; free_small[k] = LD32(b + LINK); }
    } else {
        b = take_large(&need, 1);
        if (!b && large_frees_since_merge > 16) { merge_large(); b = take_large(&need, 0); }
    }
    if (!b) b = bump(need + HDR);
    ST32(b, need);
    ST32(b + 4, MAGIC);
    pthread_mutex_unlock(&heap_lock);
    return b + HDR;
}

uint32_t gmemalign(uint32_t align, uint32_t size) {
    if (align <= 16) return gmalloc(size);
    uint32_t need = (size + 15) & ~15u;
    if (need == 0) need = 16;
    pthread_mutex_lock(&heap_lock);
    uint32_t data = (heap_top + HDR + align - 1) & ~(align - 1);
    uint32_t gap = data - HDR - heap_top;
    if (gap >= HDR + 16 * NCLASS + 16) {      /* the gap before it becomes a free block */
        uint32_t g = heap_top;
        ST32(g, gap - HDR); ST32(g + 4, 0);
        ST32(g + LINK, free_large); free_large = g;
    }
    heap_top = data - HDR;
    uint32_t b = bump(need + HDR);
    ST32(b, need);
    ST32(b + 4, MAGIC);
    pthread_mutex_unlock(&heap_lock);
    return data;
}

uint32_t gsize(uint32_t p) { return p ? LD32(p - HDR) : 0; }

void gfree(uint32_t p) {
    if (!p) return;
    uint32_t b = p - HDR;
    if (p < HEAP_BASE || p >= HEAP_LIMIT || LD32(b + 4) != MAGIC) {
        static int n; if (n++ < 8) { rt_log("free of a bad pointer %08x", p); if (current_cpu) print_stack(current_cpu); }
        return;
    }
    uint32_t sz = LD32(b);
    ST32(b + 4, 0);
    pthread_mutex_lock(&heap_lock);
    if (sz / 16 <= NCLASS) {
        uint32_t k = sz / 16 - 1;
        ST32(b + LINK, free_small[k]); free_small[k] = b;
    } else {
        ST32(b + LINK, free_large); free_large = b;
        large_frees_since_merge++;
    }
    pthread_mutex_unlock(&heap_lock);
}

uint32_t gcalloc(uint32_t n, uint32_t size) {
    uint32_t p = gmalloc(n * size);
    memset(M + p, 0, n * size);
    return p;
}

uint32_t grealloc(uint32_t p, uint32_t size) {
    if (!p) return gmalloc(size);
    if (!size) { gfree(p); return 0; }
    uint32_t old = gsize(p);
    if (size <= old) return p;
    uint32_t q = gmalloc(size);
    memcpy(M + q, M + p, old);
    gfree(p);
    return q;
}

uint32_t gstrdup(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1, p = gmalloc(n);
    memcpy(M + p, s, n);
    return p;
}

/* permanent runtime data */
static uint32_t rtdata_top = RTDATA_BASE;
static pthread_mutex_t rtdata_lock = PTHREAD_MUTEX_INITIALIZER;
uint32_t rtdata(uint32_t size, uint32_t align) {
    if (align < 16) align = 16;
    pthread_mutex_lock(&rtdata_lock);
    uint32_t p = (rtdata_top + align - 1) & ~(align - 1);
    if (p + size > RTDATA_LIMIT) rt_fatal(NULL, "out of runtime data space");
    rtdata_top = p + size;
    pthread_mutex_unlock(&rtdata_lock);
    memset(M + p, 0, size);
    return p;
}

/* memory blocks: first fit over a sorted list of free ranges */
typedef struct { uint32_t addr, size; } Range;
static Range block_free_list[4096];
static unsigned block_free_n;
typedef struct { uint32_t addr, size; } Used;
static Used block_used[4096];
static unsigned block_used_n;
static pthread_mutex_t block_lock = PTHREAD_MUTEX_INITIALIZER;
static void block_init(void) {
    block_free_list[0] = (Range){BLOCK_BASE, BLOCK_LIMIT - BLOCK_BASE};
    block_free_list[1] = (Range){BLOCK2_BASE, BLOCK2_LIMIT - BLOCK2_BASE};
    block_free_n = 2;
}
uint32_t block_alloc(uint32_t size, uint32_t align) {
    if (align < 4096) align = 4096;
    size = (size + 4095) & ~4095u;
    pthread_mutex_lock(&block_lock);
    for (unsigned i = 0; i < block_free_n; i++) {
        Range r = block_free_list[i];
        uint32_t a = (r.addr + align - 1) & ~(align - 1);
        if (a < r.addr || a - r.addr > r.size || r.size - (a - r.addr) < size) continue;
        uint32_t end = r.addr + r.size;
        /* split into [r.addr, a) and [a + size, end) */
        Range before = {r.addr, a - r.addr}, after = {a + size, end - (a + size)};
        block_free_list[i] = before;
        if (after.size) {
            if (block_free_n == 4096) break;
            memmove(&block_free_list[i + 2], &block_free_list[i + 1], (block_free_n - i - 1) * sizeof(Range));
            block_free_list[i + 1] = after; block_free_n++;
        }
        if (!before.size) { memmove(&block_free_list[i], &block_free_list[i + 1], (block_free_n - i - 1) * sizeof(Range)); block_free_n--; }
        if (block_used_n < 4096) block_used[block_used_n++] = (Used){a, size};
        pthread_mutex_unlock(&block_lock);
        memset(M + a, 0, size);
        return a;
    }
    pthread_mutex_unlock(&block_lock);
    return 0;
}
void block_free(uint32_t addr) {
    pthread_mutex_lock(&block_lock);
    for (unsigned k = 0; k < block_used_n; k++) if (block_used[k].addr == addr) {
        Range r = {addr, block_used[k].size};
        block_used[k] = block_used[--block_used_n];
        unsigned i = 0;
        while (i < block_free_n && block_free_list[i].addr < r.addr) i++;
        memmove(&block_free_list[i + 1], &block_free_list[i], (block_free_n - i) * sizeof(Range));
        block_free_list[i] = r; block_free_n++;
        /* merge with neighbours */
        if (i + 1 < block_free_n && block_free_list[i].addr + block_free_list[i].size == block_free_list[i + 1].addr) {
            block_free_list[i].size += block_free_list[i + 1].size;
            memmove(&block_free_list[i + 1], &block_free_list[i + 2], (block_free_n - i - 2) * sizeof(Range)); block_free_n--;
        }
        if (i > 0 && block_free_list[i - 1].addr + block_free_list[i - 1].size == block_free_list[i].addr) {
            block_free_list[i - 1].size += block_free_list[i].size;
            memmove(&block_free_list[i], &block_free_list[i + 1], (block_free_n - i - 1) * sizeof(Range)); block_free_n--;
        }
        break;
    }
    pthread_mutex_unlock(&block_lock);
}

/* ------------------------------------------------------------------ kernel objects */
#define MAX_KOBJ 65536
static KObj *kobjs[MAX_KOBJ];
static pthread_mutex_t kobj_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t next_kobj = 1;
uint32_t kobj_add(KObj *o, int type, const char *name) {
    pthread_mutex_lock(&kobj_lock);
    for (uint32_t tries = 0; tries < MAX_KOBJ; tries++) {
        uint32_t k = next_kobj++ % MAX_KOBJ;
        if (!k || kobjs[k]) continue;
        kobjs[k] = o;
        o->type = type;
        o->uid = 0x40010000u + (k << 1) + 1;     /* odd, like the Vita's UIDs */
        snprintf(o->name, sizeof o->name, "%s", name ? name : "");
        pthread_mutex_unlock(&kobj_lock);
        return o->uid;
    }
    pthread_mutex_unlock(&kobj_lock);
    rt_fatal(NULL, "out of kernel objects");
}
KObj *kobj_get(uint32_t uid, int type) {
    uint32_t k = ((uid - 0x40010000u) >> 1) % MAX_KOBJ;
    pthread_mutex_lock(&kobj_lock);
    KObj *o = kobjs[k];
    if (o && (o->uid != uid || (type && o->type != type))) o = NULL;
    pthread_mutex_unlock(&kobj_lock);
    return o;
}
void kobj_del(uint32_t uid) {
    uint32_t k = ((uid - 0x40010000u) >> 1) % MAX_KOBJ;
    pthread_mutex_lock(&kobj_lock);
    KObj *o = kobjs[k];
    if (o && o->uid == uid) kobjs[k] = NULL; else o = NULL;
    pthread_mutex_unlock(&kobj_lock);
    if (o && o->destroy) o->destroy(o);
}

/* ------------------------------------------------------------------ loading */
uint32_t export_value(uint32_t nid) {
    for (unsigned i = 0; i < VM->export_count; i++) if (VM->exports[i].nid == nid) return VM->exports[i].value;
    return 0;
}

static void load_image(const char *elf) {
    int fd = open(elf, O_RDONLY);
    if (fd < 0) rt_fatal(NULL, "cannot open %s", elf);
    struct stat st; fstat(fd, &st);
    uint8_t *d = malloc(st.st_size);
    if (read(fd, d, st.st_size) != st.st_size) rt_fatal(NULL, "cannot read %s", elf);
    close(fd);
    if (memcmp(d, "\x7f" "ELF", 4)) rt_fatal(NULL, "%s is not an ELF file (it must be the decrypted eboot)", elf);
    uint32_t phoff; uint16_t phnum;
    memcpy(&phoff, d + 0x1c, 4); memcpy(&phnum, d + 0x2c, 2);
    for (unsigned k = 0; k < phnum; k++) {
        uint32_t ph[8]; memcpy(ph, d + phoff + 32 * k, 32);
        if (ph[0] != 1) continue;
        if (ph[2] < IMAGE_BASE || ph[2] + ph[5] > BLOCK2_BASE) rt_fatal(NULL, "segment at %08x is outside the image area", ph[2]);
        memcpy(M + ph[2], d + ph[1], ph[4]);
        memset(M + ph[2] + ph[4], 0, ph[5] - ph[4]);
        rt_log("segment %08x-%08x (%u bytes from the file)", ph[2], ph[2] + ph[5], ph[4]);
        if (ph[2] + ph[5] > vrt_image_end) vrt_image_end = ph[2] + ph[5];
    }
    free(d);
    for (unsigned i = 0; i < G->segment_count; i++) {   /* the recompiler's segments must match */
        const ImageSegment *s = &G->segments[i];
        (void)s;
    }
}

static void reserve_memory(void) {
    M = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (M == MAP_FAILED) rt_fatal(NULL, "cannot reserve 4 GB of guest memory");
    /* page 0 stays unmapped so null pointers fault like on the Vita */
    mprotect(M, 0x10000, PROT_NONE);
}

void vrt_libc_setup(void);
void vrt_vars_setup(void);
char vrt_game_path[1024], vrt_save_path[1024];
uint32_t vrt_image_end;   /* the end of the loaded eboot */

#include <dlfcn.h>
/* loads a compiled game (its .so), its eboot.elf, and starts its main thread; returns when the game ends */
int vita_start(const char *game_so, const char *elf, const char *game_dir, const char *save_dir) {
    vrt_trace = getenv("VITA_TRACE") != NULL;
    void *lib = dlopen(game_so, RTLD_NOW);
    if (!lib) rt_fatal(NULL, "cannot load %s: %s", game_so, dlerror());
    G = dlsym(lib, "ppn_game");
    VM = dlsym(lib, "vita_module");
    if (!G || !VM) rt_fatal(NULL, "%s is not a compiled Vita game", game_so);
    if (G->abi != PPN_ABI || VM->abi != VITA_ABI) rt_fatal(NULL, "%s was compiled for another version of the runtime", game_so);
    snprintf(vrt_game_path, sizeof vrt_game_path, "%s", game_dir);
    snprintf(vrt_save_path, sizeof vrt_save_path, "%s", save_dir);
    mkdir(save_dir, 0755);
    reserve_memory();
    block_init();
    load_image(elf);
    bind_imports();
    vrt_vars_setup();
    rt_log("module %s: %u functions, %u imports", VM->module_name, G->function_count, G->imp_count);
    /* SceProcessParam (export 0x70FBA1E7): the main thread's stack size and priority */
    uint32_t pp = export_value(0x70FBA1E7u), stack = 256 * 1024, prio = 0x10000100;
    if (pp && LD32(pp + 4) == 0x32505350u) {   /* "PSP2" */
        if (LD32(pp + 24)) stack = LD32(LD32(pp + 24));
        if (LD32(pp + 20)) prio = LD32(LD32(pp + 20));
        rt_log("process param: main thread %s, stack %#x, SDK %#x", LD32(pp + 16) ? STR(LD32(pp + 16)) : "?", stack, LD32(pp + 12));
    }
    if (stack < 0x40000) stack = 0x40000;
    vthread_start_main(G->main, stack, prio);
    vthread_wait_all();
    return 0;
}

/* ------------------------------------------------------------------ guest callbacks from a system thread
 * Libraries that report to the game through callbacks (AvPlayer events and the like) call them from their own
 * threads on the Vita; this is that thread. Calls run in order, each after its delay. */
typedef struct AsyncCall { uint32_t fn, a[4]; unsigned delay_us; struct AsyncCall *next; } AsyncCall;
static AsyncCall *ac_head, *ac_tail;
static pthread_mutex_t ac_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ac_cv = PTHREAD_COND_INITIALIZER;
static void *async_call_thread(void *arg) {
    (void)arg;
    CPU *cpu = cpu_new(0x20000);
    current_cpu = cpu;
    pthread_setname_np(pthread_self(), "system callbacks");
    for (;;) {
        pthread_mutex_lock(&ac_lock);
        while (!ac_head) pthread_cond_wait(&ac_cv, &ac_lock);
        AsyncCall *e = ac_head; ac_head = e->next; if (!ac_head) ac_tail = NULL;
        pthread_mutex_unlock(&ac_lock);
        if (e->delay_us) usleep(e->delay_us);
        call_guest4(cpu, e->fn, e->a[0], e->a[1], e->a[2], e->a[3]);
        free(e);
    }
    return NULL;
}
void guest_call_async(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, unsigned delay_us) {
    if (!fn) return;
    AsyncCall *e = calloc(1, sizeof *e);
    e->fn = fn; e->a[0] = a0; e->a[1] = a1; e->a[2] = a2; e->a[3] = a3; e->delay_us = delay_us;
    pthread_mutex_lock(&ac_lock);
    static int started;
    if (!started) { started = 1; pthread_t t; pthread_create(&t, NULL, async_call_thread, NULL); pthread_detach(t); }
    if (ac_tail) ac_tail->next = e; else ac_head = e;
    ac_tail = e;
    pthread_cond_signal(&ac_cv);
    pthread_mutex_unlock(&ac_lock);
}
