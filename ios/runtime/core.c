#define _GNU_SOURCE
#include <signal.h>
/* Guest memory, loading the image, dispatch of indirect calls, the guest heap. */
#include "objc.h"
#include <sys/mman.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

uint8_t *M;
const GameTables *G;
CPU *main_cpu_for_trace;
__thread CPU *current_cpu;

#ifdef __ANDROID__
#include <android/log.h>
#endif
/* On the phone the log also goes to the app's run log, which its Help screen shows and copies. */
FILE *rt_log_file;
static void log_to_file(const char *prefix, const char *fmt, va_list ap) {
    if (!rt_log_file) return;
    fputs(prefix, rt_log_file); vfprintf(rt_log_file, fmt, ap); fputc('\n', rt_log_file); fflush(rt_log_file);
}

void rt_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
#ifdef __ANDROID__
    va_list again; va_copy(again, ap); log_to_file("", fmt, again); va_end(again);
    __android_log_vprint(ANDROID_LOG_INFO, "PocketKiln.iPhone", fmt, ap);
#else
    vfprintf(stderr, fmt, ap); fputc('\n', stderr);
#endif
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
    /* return addresses found on the guest stack: a rough backtrace */
    uint32_t off; int shown = 0;
    rt_log("  lr %08x %s+%x", c->r[14], guest_symbol(c->r[14], &off), off);
    for (uint32_t sp = c->r[13]; sp < c->r[13] + 1024 && shown < 16; sp += 4) {
        uint32_t v = LD32(sp);
        if (v > 0x2000 && v < 0x2e8000 && (v & 3) == 0) {
            const char *n = guest_symbol(v, &off);
            if (off) { rt_log("  [sp+%x] %08x %s+%x", sp - c->r[13], v, n, off); shown++; }
        }
    }
}

void rt_fatal(CPU *c, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
#ifdef __ANDROID__
    va_list again; va_copy(again, ap); log_to_file("FATAL: ", fmt, again); va_end(again);
    __android_log_vprint(ANDROID_LOG_ERROR, "PocketKiln.iPhone", fmt, ap);
#else
    fprintf(stderr, "FATAL: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
#endif
    va_end(ap);
    if (c) {
        for (int i = 0; i < 16; i += 4) rt_log("r%d=%08x r%d=%08x r%d=%08x r%d=%08x", i, c->r[i], i + 1, c->r[i + 1], i + 2, c->r[i + 2], i + 3, c->r[i + 3]);
        print_stack(c);
    }
    abort();
}

/* ------------------------------------------------------------------ native addresses */
typedef struct { GuestFn fn; const char *name; } Native;
static Native natives[8192];
static unsigned native_count;
static pthread_mutex_t native_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t native_address(GuestFn fn, const char *name) {
    pthread_mutex_lock(&native_lock);
    for (unsigned i = 0; i < native_count; i++)
        if (natives[i].fn == fn) { pthread_mutex_unlock(&native_lock); return NATIVE_BASE + 8 * i; }
    if (native_count == 8192) rt_fatal(NULL, "too many native functions");
    natives[native_count] = (Native){fn, name};
    uint32_t a = NATIVE_BASE + 8 * native_count++;
    pthread_mutex_unlock(&native_lock);
    return a;
}

void missing_import(CPU *c, const char *name) {
    /* PPN_LENIENT (for testing): carry on with 0, so one run shows every missing import the game reaches */
    static int lenient = -1;
    if (lenient < 0) lenient = getenv("PPN_LENIENT") != NULL;
    if (lenient) {
        static const char *seen[1024]; static int nseen;
        int k; for (k = 0; k < nseen; k++) if (seen[k] == name) break;
        if (k == nseen && nseen < 1024) { seen[nseen++] = name; rt_log("[lenient] import %s is not implemented (called from %08x): returning 0", name, c->r[14]); }
        c->r[0] = 0; c->r[1] = 0; return;
    }
    rt_fatal(c, "import %s is not implemented (called from %08x)", name, c->r[14]);
}

static void missing_data(CPU *c) { rt_fatal(c, "called an imported data symbol"); }

/* ------------------------------------------------------------------ dispatch */
uint32_t import_address(const char *name);
/* Indirect calls (virtual methods, Objective-C messages, function pointers) go through here, often many
 * thousands of times a frame. Each thread keeps a small direct-mapped cache of target -> function, in
 * front of the binary search over the game's function table (which never changes once the game is loaded). */
#define DCACHE_SIZE 2048u
typedef struct { uint32_t addr; GuestFn fn; } DCacheEntry;
static __thread DCacheEntry dcache[DCACHE_SIZE];
static inline unsigned dcache_slot(uint32_t t) { return ((t >> 1) ^ (t >> 12)) & (DCACHE_SIZE - 1u); }

void dispatch(CPU *c, uint32_t t) {
    t &= ~1u;
    if (t >= NATIVE_BASE) {
        uint32_t k = (t - NATIVE_BASE) / 8;
        if (k < native_count) { natives[k].fn(c); return; }
        rt_fatal(c, "call to a bad native address %08x", t);
    }
    unsigned slot = dcache_slot(t);
    if (dcache[slot].addr == t && dcache[slot].fn) { dcache[slot].fn(c); return; }
    unsigned lo = 0, hi = G->function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (G->functions[mid].addr < t) lo = mid + 1; else hi = mid;
    }
    if (lo < G->function_count && G->functions[lo].addr == t) {
        dcache[slot].addr = t; dcache[slot].fn = G->functions[lo].fn;
        G->functions[lo].fn(c);
        return;
    }
    /* an import stub reached by a jump or a function pointer rather than a direct call */
    for (unsigned i = 0; i < G->import_count; i++)
        if (G->imports[i].is_stub && G->imports[i].addr == t) {
            uint32_t imp = import_address(G->imports[i].name) & ~1u;
            if (imp == t) break;
            if (imp >= NATIVE_BASE && (imp - NATIVE_BASE) / 8 < native_count) {
                GuestFn fn = natives[(imp - NATIVE_BASE) / 8].fn;
                dcache[slot].addr = t; dcache[slot].fn = fn;
                fn(c);
                return;
            }
            dispatch(c, imp);
            return;
        }
    rt_fatal(c, "call to %08x, which is not the start of a function (lr=%08x)", t, c->r[14]);
}

void trap(CPU *c, uint32_t at) {
    rt_fatal(c, "untranslated instruction at %08x", at);
}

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

static uint32_t next_stack = STACK_BASE;
static pthread_mutex_t stack_lock = PTHREAD_MUTEX_INITIALIZER;

CPU *cpu_new(void) {
    CPU *c = calloc(1, sizeof *c);
    pthread_mutex_lock(&stack_lock);
    next_stack += STACK_SIZE + 0x10000;          /* a gap between stacks */
    c->r[13] = next_stack - 16;
    pthread_mutex_unlock(&stack_lock);
    c->fpscr = 0;
    return c;
}

/* ------------------------------------------------------------------ heap
 * Blocks have a 16-byte header (size, magic, free-list link). Small sizes come from per-class free
 * lists, large ones from a first-fit list; fresh memory is bump-allocated. The link lives in the
 * header so a freed block keeps its contents until it's handed out again, as with the iPhone's
 * allocator: games that touch an object just after freeing it (Gangstar Vegas) still work. */
#define NCLASS 256                      /* classes of 16 bytes, up to 4 KB */
static uint32_t free_small[NCLASS];
static uint32_t free_large;              /* singly linked through the header */
static uint32_t heap_top = HEAP_BASE;
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
#define HDR 16u                          /* keeps 16-byte alignment */
#define MAGIC 0x6d656d21u
#define LINK 8u                          /* the free-list link, in the header */

static uint32_t bump(uint32_t n) {
    uint32_t p = heap_top;
    heap_top += n;
    if (heap_top > HEAP_LIMIT) rt_fatal(NULL, "guest heap exhausted");
    return p;
}

/* large free blocks that sit next to each other are merged, and a merged run that ends at the top of
   the heap goes back to fresh memory: a game that grows a buffer a little at a time (allocate a bit more,
   copy, free the old one) would otherwise leave every old buffer stranded (Gangstar Vegas) */
static uint32_t large_frees_since_merge;
static int by_address(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static void merge_large(void) {
    uint32_t n = 0;
    for (uint32_t p = free_large; p; p = LD32(p + LINK)) n++;
    if (n < 2 && !(n == 1 && free_large + HDR + LD32(free_large) == heap_top)) return;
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
/* takes a large free block of at least 'need' bytes, splitting off what's left when that's big */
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

/* PPN_WATCH=<hex address>: logs what happens to that heap block and object (debugging over-releases) */
uint32_t watch_addr(void) { static int init; static uint32_t a; if (!init) { const char *e = getenv("PPN_WATCH"); a = e ? (uint32_t)strtoul(e, NULL, 16) : 0; init = 1; } return a; }
void watch_log(const char *what, uint32_t o) {
    rt_log("[watch] %s %08x lr %08x pc %08x", what, o, current_cpu ? current_cpu->r[14] : 0, current_cpu ? current_cpu->r[15] : 0);
    if (getenv("PPN_WATCH_TRAP") && !strcmp(what, getenv("PPN_WATCH_TRAP"))) raise(SIGTRAP);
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
        if (!b && large_frees_since_merge) { merge_large(); b = take_large(&need, 0); }
    }
    if (!b) b = bump(need + HDR);
    ST32(b, need);
    ST32(b + 4, MAGIC);
    pthread_mutex_unlock(&heap_lock);
    memset(M + b + HDR, 0, need);     /* games written for iOS lean on fresh memory being zero */
    if (watch_addr() && b + HDR == watch_addr()) watch_log("malloc", b + HDR);
    return b + HDR;
}

/* aligned blocks (valloc, posix_memalign): fresh memory, placed so the data starts on the boundary; they
   free like any other block */
uint32_t gmemalign(uint32_t align, uint32_t size) {
    if (align <= 16) return gmalloc(size);
    uint32_t need = (size + 15) & ~15u;
    if (need == 0) need = 16;
    pthread_mutex_lock(&heap_lock);
    uint32_t data = (heap_top + HDR + align - 1) & ~(align - 1);
    uint32_t b = data - HDR;
    heap_top = b;
    bump(need + HDR);
    ST32(b, need);
    ST32(b + 4, MAGIC);
    pthread_mutex_unlock(&heap_lock);
    memset(M + data, 0, need);
    return data;
}

uint32_t gsize(uint32_t p) { return p ? LD32(p - HDR) : 0; }

void gfree(uint32_t p) {
    if (!p) return;
    uint32_t b = p - HDR;
    if (watch_addr() && p == watch_addr()) watch_log(LD32(b + 4) == MAGIC ? "free" : "free (already freed)", p);
    if (LD32(b + 4) != MAGIC) {
        static int n; if (n++ < 4) { rt_log("free of a bad pointer %08x", p); if (current_cpu) print_stack(current_cpu); if (getenv("PPN_BADFREE_TRAP")) raise(SIGTRAP); }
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

/* ------------------------------------------------------------------ loading */
static const char *import_name_of(uint32_t slot) {
    for (unsigned i = 0; i < G->import_count; i++)
        if (G->imports[i].addr == slot) return G->imports[i].name;
    return NULL;
}

/* imported data symbols the game reads through a pointer */
typedef struct { const char *name; uint32_t addr; } DataSym;
static DataSym data_syms[1024];
static unsigned data_sym_count;

void rt_define_data(const char *name, uint32_t addr) {
    if (data_sym_count == 1024) rt_fatal(NULL, "too many data symbols");
    data_syms[data_sym_count++] = (DataSym){name, addr};
}

/* filled by the import table (imports.c): name -> native function */
GuestFn import_function(const char *name);

uint32_t objc_class(const char *name);
uint32_t import_address(const char *name) {
    /* Objective-C classes: the runtime's own */
    if (!strncmp(name, "_OBJC_CLASS_$_", 14) || !strncmp(name, "_OBJC_METACLASS_$_", 18)) {
        int meta = name[6] == 'M';
        uint32_t cls = objc_class(name + (meta ? 18 : 14));
        if (cls) return meta ? LD32(cls) : cls;
        /* a class the runtime doesn't have yet: an empty stand-in, so objects of it exist and each
         * method the game sends shows up as "not implemented" instead of the whole object being nil */
        const char *cn = name + (meta ? 18 : 14);
        size_t l = strlen(cn);
        int view = !strncmp(cn, "UI", 2) && ((l > 4 && !strcmp(cn + l - 4, "View")) || strstr(cn, "Button")
                   || strstr(cn, "Label") || strstr(cn, "Field") || strstr(cn, "Control"));
        int controller = !strncmp(cn, "UI", 2) && strstr(cn, "Controller");
        cls = native_class_addr(native_class(cn, view ? "UIView" : controller && objc_class("UIViewController") ? "UIViewController" : "NSObject", 64));
        rt_log("note: the game uses the class %s, which the runtime does not have: an empty stand-in", cn);
        return meta ? LD32(cls) : cls;
    }
    for (unsigned i = 0; i < data_sym_count; i++)
        if (!strcmp(data_syms[i].name, name)) return data_syms[i].addr;
    GuestFn fn = import_function(name);
    if (fn) return native_address(fn, name);
    for (unsigned i = 0; i < G->imp_count; i++)
        if (!strcmp(G->imp_names[i], name)) return native_address(G->imp[i], name);
    extern uint32_t data_constant(const char *name);
    uint32_t k = data_constant(name);
    if (k) return k;
    rt_log("note: import %s has no implementation", name);
    return native_address(missing_data, name);
}

void rt_define_data_symbols(void);   /* objc and libc data symbols */

#include <dlfcn.h>
/* points each of the game's imports at the runtime's IMP_<name>, where there is one */
static void bind_imports(void) {
    Dl_info info; void *self = NULL;
    if (dladdr((void *)dispatch, &info) && info.dli_fname) self = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
    if (!self) self = dlopen(NULL, RTLD_NOW);
    unsigned bound = 0;
    for (unsigned i = 0; i < G->imp_count; i++) {
        char name[256] = "IMP_";
        size_t k = 4;
        for (const char *p = G->imp_names[i]; *p && k < sizeof name - 1; p++)
            name[k++] = (char)(((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) ? *p : '_');
        name[k] = 0;
        void *fn = self ? dlsym(self, name) : NULL;
        if (fn) { G->imp[i] = (GuestFn)fn; bound++; }
        else if (getenv("PPN_UNBOUND")) rt_log("unbound import %s", G->imp_names[i]);
    }
    rt_log("bound %u of %u imports", bound, G->imp_count);
}

void load_image(const char *exe) {
    bind_imports();
    M = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (M == MAP_FAILED) rt_fatal(NULL, "could not reserve guest memory");
    int fd = open(exe, O_RDONLY);
    if (fd < 0) rt_fatal(NULL, "cannot open %s", exe);
    struct stat st; fstat(fd, &st);
    uint8_t *file = malloc(st.st_size);
    if (read(fd, file, st.st_size) != st.st_size) rt_fatal(NULL, "cannot read %s", exe);
    close(fd);
    uint32_t base = 0;
    if (*(uint32_t *)file == 0xbebafecau) {          /* fat: the last 32-bit ARM slice, as the recompiler took */
        uint32_t n = __builtin_bswap32(((uint32_t *)file)[1]);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t *a = (uint32_t *)(file + 8 + 20 * k);
            if (__builtin_bswap32(a[0]) == 12) base = __builtin_bswap32(a[2]);
        }
    }
    uint32_t image_end = 0;
    for (unsigned i = 0; i < G->segment_count; i++) {
        const ImageSegment *s = &G->segments[i];
        memcpy(M + s->vmaddr, file + base + s->fileoff, s->filesize);
        if (s->vmaddr + s->vmsize > image_end) image_end = s->vmaddr + s->vmsize;
    }
    /* the heap starts above the image (a big game's image runs past the usual 16 MB start) */
    uint32_t above = (image_end + 0x100000u + 0xfffffu) & ~0xfffffu;
    if (heap_top < above) { rt_log("[mem] the image ends at %08x: the heap starts at %08x", image_end, above); heap_top = above; }
    free(file);
    rt_define_data_symbols();
    /* import pointers */
    for (unsigned i = 0; i < G->import_count; i++) {
        const ImportSlot *s = &G->imports[i];
        if (!s->is_stub) ST32(s->addr, import_address(s->name));
    }
    for (unsigned i = 0; i < G->extrel_count; i++) {
        const ImportRef *r = &G->extrels[i];
        ST32(r->addr, LD32(r->addr) + import_address(r->name));
    }
    for (unsigned i = 0; i < G->own_count; i++) {
        const OwnBinding *o = &G->own[i];
        ST32(o->addr, (o->add ? LD32(o->addr) : 0) + o->value);
    }
    (void)import_name_of;
}

const ImageSection *image_section(const char *seg, const char *name) {
    for (unsigned i = 0; i < G->section_count; i++)
        if (!strcmp(G->sections[i].name, name) && (!seg || !strcmp(G->sections[i].seg, seg)))
            return &G->sections[i];
    return NULL;
}

#ifdef PPN_TRACE
const char *guest_symbol(uint32_t a, uint32_t *off);
void sp_mismatch(CPU *c, uint32_t at, uint32_t before) {
    static int n; uint32_t off;
    if (n++ < 20) rt_log("[sp] call at %08x (%s+%x) changed sp %08x -> %08x", at, guest_symbol(at, &off), off, before, c->r[13]);
}
static FILE *trace_file; static long trace_n, trace_max = 2000000;
static __thread int trace_off;
void trace_enter(CPU *c, uint32_t a) {
    if (trace_off) return;
    if (!trace_file) { trace_file = fopen(getenv("PPN_TRACE_FILE") ? getenv("PPN_TRACE_FILE") : "/tmp/ppn_trace.txt", "w"); if (getenv("PPN_TRACE_MAX")) trace_max = atol(getenv("PPN_TRACE_MAX")); }
    if (c != main_cpu_for_trace) return;
    if (trace_n++ < trace_max) fprintf(trace_file, "%x %x %x %x %x\n", a, c->r[0], c->r[1], c->r[2], c->r[3]);
    else if (trace_n == trace_max + 1) fflush(trace_file);
}
#endif
