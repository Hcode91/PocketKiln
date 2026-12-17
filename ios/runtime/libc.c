/* The C library, for the guest: strings, memory, stdio, files, maths, time. */
#include "rt.h"
#include <ctype.h>
#include <math.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <utime.h>
#include <sched.h>
#include <arpa/inet.h>

#define IMP(n) void IMP_##n(CPU *c)

/* ------------------------------------------------------------------ errno */
static __thread uint32_t errno_slot;
static void set_errno(int e) {
    if (!errno_slot) errno_slot = gmalloc(4);
    /* host and guest (Darwin) agree on the common values below 35 */
    ST32(errno_slot, (uint32_t)e);
}
IMP(___error) { if (!errno_slot) errno_slot = gmalloc(4); RET(c, errno_slot); }

/* ------------------------------------------------------------------ memory and strings */
IMP(_malloc) { RET(c, gmalloc(ARG(c, 0))); }
uint32_t gmemalign(uint32_t align, uint32_t size);
IMP(_valloc) { RET(c, gmemalign(4096, ARG(c, 0))); }
IMP(_memalign) { RET(c, gmemalign(ARG(c, 0), ARG(c, 1))); }
IMP(_posix_memalign) {   /* (void **out, alignment, size) */
    uint32_t align = ARG(c, 1);
    if (align < 4 || (align & (align - 1))) { RET(c, 22); return; }   /* EINVAL */
    uint32_t p = gmemalign(align, ARG(c, 2));
    if (!p) { RET(c, 12); return; }   /* ENOMEM */
    ST32(ARG(c, 0), p); RET(c, 0);
}
IMP(_calloc) { RET(c, gcalloc(ARG(c, 0), ARG(c, 1))); }
IMP(_realloc) { RET(c, grealloc(ARG(c, 0), ARG(c, 1))); }
IMP(_free) { gfree(ARG(c, 0)); }
IMP(_memcpy) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2)); }
IMP(_memmove) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2)); }
IMP(_memset) { memset(PTR(ARG(c, 0)), (int)ARG(c, 1), ARG(c, 2)); }
IMP(_memcmp) { RET(c, (uint32_t)memcmp(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2))); }
IMP(_strlen) { RET(c, (uint32_t)strlen(STR(ARG(c, 0)))); }
IMP(_strcmp) { RET(c, (uint32_t)strcmp(STR(ARG(c, 0)), STR(ARG(c, 1)))); }
IMP(_strncmp) { RET(c, (uint32_t)strncmp(STR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2))); }
IMP(_strncasecmp) { RET(c, (uint32_t)strncasecmp(STR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2))); }
IMP(_strcpy) { strcpy((char *)PTR(ARG(c, 0)), STR(ARG(c, 1))); }
IMP(_strncpy) { strncpy((char *)PTR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2)); }
IMP(_strcat) { strcat((char *)PTR(ARG(c, 0)), STR(ARG(c, 1))); }
IMP(_strncat) { strncat((char *)PTR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2)); }
static size_t my_strlcpy(char *d, const char *s, size_t n) {
    size_t l = strlen(s);
    if (n) { size_t k = l < n - 1 ? l : n - 1; memcpy(d, s, k); d[k] = 0; }
    return l;
}
IMP(_strlcpy) { RET(c, (uint32_t)my_strlcpy((char *)PTR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2))); }
IMP(_strlcat) {
    char *d = (char *)PTR(ARG(c, 0)); size_t n = ARG(c, 2), l = strnlen(d, n);
    RET(c, (uint32_t)(l + (l < n ? my_strlcpy(d + l, STR(ARG(c, 1)), n - l) : strlen(STR(ARG(c, 1))))));
}
static uint32_t sresult(const char *base, uint32_t gbase, const char *p) { return p ? gbase + (uint32_t)(p - base) : 0; }
IMP(_strchr) { const char *s = STR(ARG(c, 0)); RET(c, sresult(s, ARG(c, 0), strchr(s, (int)ARG(c, 1)))); }
IMP(_strrchr) { const char *s = STR(ARG(c, 0)); RET(c, sresult(s, ARG(c, 0), strrchr(s, (int)ARG(c, 1)))); }
IMP(_strstr) { const char *s = STR(ARG(c, 0)); RET(c, sresult(s, ARG(c, 0), strstr(s, STR(ARG(c, 1))))); }
IMP(_strcspn) { RET(c, (uint32_t)strcspn(STR(ARG(c, 0)), STR(ARG(c, 1)))); }
static __thread uint32_t strtok_next;
IMP(_strtok) {
    uint32_t s = ARG(c, 0) ? ARG(c, 0) : strtok_next;
    const char *delim = STR(ARG(c, 1));
    if (!s) { RET(c, 0); return; }
    while (M[s] && strchr(delim, M[s])) s++;
    if (!M[s]) { strtok_next = 0; RET(c, 0); return; }
    uint32_t e = s;
    while (M[e] && !strchr(delim, M[e])) e++;
    if (M[e]) { M[e] = 0; strtok_next = e + 1; } else strtok_next = 0;
    RET(c, s);
}
static uint32_t errbuf;
IMP(_strerror) {
    if (!errbuf) errbuf = gmalloc(256);
    my_strlcpy((char *)PTR(errbuf), strerror((int)ARG(c, 0)), 256);
    RET(c, errbuf);
}
IMP(_atoi) { RET(c, (uint32_t)atoi(STR(ARG(c, 0)))); }
IMP(_atof) { RETD(c, atof(STR(ARG(c, 0)))); }
IMP(_strtod) {
    const char *s = STR(ARG(c, 0)); char *e;
    double d = strtod(s, &e);
    if (ARG(c, 1)) ST32(ARG(c, 1), ARG(c, 0) + (uint32_t)(e - s));
    RETD(c, d);
}
IMP(___tolower) { RET(c, (uint32_t)tolower((int)ARG(c, 0))); }
IMP(___toupper) { RET(c, (uint32_t)toupper((int)ARG(c, 0))); }
/* Darwin ctype rune flags */
#define CT_A 0x100u
#define CT_C 0x200u
#define CT_D 0x400u
#define CT_G 0x800u
#define CT_L 0x1000u
#define CT_P 0x2000u
#define CT_S 0x4000u
#define CT_U 0x8000u
#define CT_X 0x10000u
#define CT_B 0x20000u
#define CT_R 0x40000u
static uint32_t rune_flags(int ch) {
    uint32_t f = 0;
    if (ch < 0 || ch > 255) return 0;
    if (isalpha(ch)) f |= CT_A; if (iscntrl(ch)) f |= CT_C; if (isdigit(ch)) f |= CT_D;
    if (isgraph(ch)) f |= CT_G; if (islower(ch)) f |= CT_L; if (ispunct(ch)) f |= CT_P;
    if (isspace(ch)) f |= CT_S; if (isupper(ch)) f |= CT_U; if (isxdigit(ch)) f |= CT_X;
    if (isblank(ch)) f |= CT_B; if (isprint(ch)) f |= CT_R;
    return f;
}
IMP(___maskrune) { RET(c, rune_flags((int)ARG(c, 0)) & ARG(c, 1)); }

/* _DefaultRuneLocale: the game indexes __runetype[ch] directly (offset 52) for ch < 256 */
static uint32_t rune_locale;
uint32_t rune_table_addr(void) { return rune_locale ? rune_locale + 52 : 0; }
uint32_t make_rune_locale(void) {
    uint32_t loc = gcalloc(1, 52 + 4 * 256 + 4 * 256 * 2 + 64);
    rune_locale = loc;
    memcpy(M + loc, "RuneMagA", 8);
    for (int ch = 0; ch < 256; ch++) {
        ST32(loc + 52 + 4 * ch, rune_flags(ch));
        ST32(loc + 52 + 1024 + 4 * ch, (uint32_t)tolower(ch));
        ST32(loc + 52 + 2048 + 4 * ch, (uint32_t)toupper(ch));
    }
    return loc;
}

/* ------------------------------------------------------------------ formatted output */
typedef struct { CPU *c; int reg; uint32_t mem; } ArgCursor;   /* reg < 4: in registers */
static uint32_t next32(ArgCursor *a) {
    if (a->reg >= 0 && a->reg < 4) return a->c->r[a->reg++];
    uint32_t v = LD32(a->mem); a->mem += 4; return v;
}
static double nextd(ArgCursor *a) {
    uint64_t lo = next32(a), hi = next32(a);
    uint64_t v = lo | hi << 32; double d; memcpy(&d, &v, 8); return d;
}
static ArgCursor regs_from(CPU *c, int first) {
    ArgCursor a = {c, first, c->r[13]};
    if (first >= 4) { a.reg = -1; a.mem = c->r[13] + 4 * (first - 4); }
    return a;
}
static ArgCursor va_from(uint32_t va) { ArgCursor a = {NULL, -1, va}; return a; }

/* formats into a growing host buffer */
typedef struct { char *s; size_t n, cap; } Buf;
static void bput(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, s, n); b->n += n; b->s[b->n] = 0;
}

char *guest_format(const char *fmt, ArgCursor *a) {
    Buf b = {0};
    bput(&b, "", 0);
    char spec[64], tmp[512];
    while (*fmt) {
        if (*fmt != '%') { const char *p = strchr(fmt, '%'); size_t n = p ? (size_t)(p - fmt) : strlen(fmt); bput(&b, fmt, n); fmt += n; continue; }
        if (fmt[1] == '%') { bput(&b, "%", 1); fmt += 2; continue; }
        /* copy the spec, dropping length modifiers, then add our own */
        size_t k = 0; spec[k++] = *fmt++;
        int longs = 0, half = 0;
        while (*fmt && strchr("-+ #0123456789.*", *fmt) && k < 40) {
            if (*fmt == '*') { k += (size_t)snprintf(spec + k, 12, "%d", (int)next32(a)); fmt++; continue; }
            spec[k++] = *fmt++;
        }
        while (*fmt && strchr("hlqLjzt", *fmt)) {
            if (*fmt == 'l' || *fmt == 'q' || *fmt == 'j') longs++;
            if (*fmt == 'q') longs++;
            if (*fmt == 'h') half++;
            fmt++;
        }
        char conv = *fmt ? *fmt++ : 0;
        int n = 0;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            if (longs >= 2) {
                uint64_t v = next32(a); v |= (uint64_t)next32(a) << 32;
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = conv; spec[k] = 0;
                n = snprintf(tmp, sizeof tmp, spec, v);
            } else {
                uint32_t v = next32(a);
                spec[k++] = conv; spec[k] = 0;
                if (conv == 'd' || conv == 'i') n = snprintf(tmp, sizeof tmp, spec, (int)v);
                else n = snprintf(tmp, sizeof tmp, spec, v);
            }
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double d = nextd(a);
            spec[k++] = conv; spec[k] = 0;
            n = snprintf(tmp, sizeof tmp, spec, d);
            break;
        }
        case 's': {
            uint32_t p = next32(a);
            spec[k++] = 's'; spec[k] = 0;
            const char *s = p ? STR(p) : "(null)";
            int need = snprintf(NULL, 0, spec, s);
            char *big = malloc((size_t)need + 1);
            snprintf(big, (size_t)need + 1, spec, s);
            bput(&b, big, (size_t)need); free(big);
            continue;
        }
        case 'p':
            n = snprintf(tmp, sizeof tmp, "0x%x", next32(a));
            break;
        case 'n': next32(a); break;
        case '@': {   /* an object: its description */
            uint32_t o = next32(a);
            extern const char *object_text(uint32_t o);
            const char *t = object_text(o);
            bput(&b, t, strlen(t));
            continue;
        }
        default: tmp[0] = conv; n = 1; break;
        }
        (void)half;
        if (n > 0) bput(&b, tmp, (size_t)(n < (int)sizeof tmp ? n : (int)sizeof tmp - 1));
    }
    return b.s;
}

#ifdef __ANDROID__
#include <android/log.h>
void out_console(const char *s) { __android_log_write(ANDROID_LOG_INFO, "PocketKiln.iPhone.game", s); }
#else
void out_console(const char *s) { fputs(s, stdout); fflush(stdout); }
#endif

IMP(_printf) { ArgCursor a = regs_from(c, 1); char *s = guest_format(STR(ARG(c, 0)), &a); out_console(s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(_vprintf) { ArgCursor a = va_from(ARG(c, 1)); char *s = guest_format(STR(ARG(c, 0)), &a); out_console(s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(_puts) { out_console(STR(ARG(c, 0))); RET(c, 1); }
IMP(_perror) { rt_log("perror: %s", STR(ARG(c, 0))); }
static void store_str(uint32_t dst, uint32_t n, const char *s) {
    if (n) { size_t l = strlen(s); if (l >= n) l = n - 1; memcpy(M + dst, s, l); M[dst + l] = 0; }
}
IMP(_sprintf) { ArgCursor a = regs_from(c, 2); char *s = guest_format(STR(ARG(c, 1)), &a); strcpy((char *)PTR(ARG(c, 0)), s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(_snprintf) { ArgCursor a = regs_from(c, 3); char *s = guest_format(STR(ARG(c, 2)), &a); store_str(ARG(c, 0), ARG(c, 1), s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(_vsnprintf) { ArgCursor a = va_from(ARG(c, 3)); char *s = guest_format(STR(ARG(c, 2)), &a); store_str(ARG(c, 0), ARG(c, 1), s); RET(c, (uint32_t)strlen(s)); free(s); }

/* ------------------------------------------------------------------ scanf: pointer args only */
static int guest_scan(const char *str, const char *fmt, ArgCursor *a) {
    /* rewrite %l<int> (32-bit long on the guest) to %<int>; count the pointers */
    char f2[1024]; size_t k = 0; int nptr = 0;
    for (const char *p = fmt; *p && k < sizeof f2 - 4; p++) {
        f2[k++] = *p;
        if (*p != '%') continue;
        p++;
        if (*p == '%') { f2[k++] = '%'; continue; }
        int suppress = 0;
        if (*p == '*') { suppress = 1; f2[k++] = *p++; }
        while (isdigit((unsigned char)*p)) f2[k++] = *p++;
        int l = 0;
        while (*p == 'l' || *p == 'h' || *p == 'q') { if (*p == 'l') l++; else if (*p == 'q') l += 2; else f2[k++] = *p; p++; }
        if (*p == '[') { while (*p && *p != ']') f2[k++] = *p++; if (*p) f2[k++] = *p; }
        else {
            if (strchr("eEfgG", *p) && l) f2[k++] = 'l';
            else if (l >= 2) { f2[k++] = 'l'; f2[k++] = 'l'; }
            f2[k++] = *p;
        }
        if (!suppress) nptr++;
    }
    f2[k] = 0;
    void *ptrs[24] = {0};
    for (int i = 0; i < nptr && i < 24; i++) ptrs[i] = PTR(next32(a));
    return sscanf(str, f2, ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[4], ptrs[5], ptrs[6], ptrs[7],
                  ptrs[8], ptrs[9], ptrs[10], ptrs[11], ptrs[12], ptrs[13], ptrs[14], ptrs[15],
                  ptrs[16], ptrs[17], ptrs[18], ptrs[19], ptrs[20], ptrs[21], ptrs[22], ptrs[23]);
}
IMP(_sscanf) { ArgCursor a = regs_from(c, 2); RET(c, (uint32_t)guest_scan(STR(ARG(c, 0)), STR(ARG(c, 1)), &a)); }
IMP(_vsscanf) { ArgCursor a = va_from(ARG(c, 2)); RET(c, (uint32_t)guest_scan(STR(ARG(c, 0)), STR(ARG(c, 1)), &a)); }

/* ------------------------------------------------------------------ files */
char rt_bundle_path[1024], rt_documents_path[1024];

/* Guest paths are host paths: the bundle and Documents folders are given to the game as they are. */
const char *host_path(const char *guest, char *buf, size_t n) {
    my_strlcpy(buf, guest, n);
    /* on the iPhone the app's Documents folder sits beside its .app, and some games build the path that way
       (the bundle path's folder + "/Documents"): that is the game's documents folder here */
    const char *slash = strrchr(rt_bundle_path, '/');
    size_t pl = slash ? (size_t)(slash - rt_bundle_path) : 0;
    if (pl && !strncmp(guest, rt_bundle_path, pl) && !strncmp(guest + pl, "/Documents", 10)
        && (guest[pl + 10] == '/' || !guest[pl + 10]))
        snprintf(buf, n, "%s%s", rt_documents_path, guest + pl + 10);
    static int verbose = -1;
    if (verbose < 0) verbose = getenv("PPN_FILES") != NULL;
    if (verbose) rt_log("[file] %s", guest);
    return buf;
}

#define MAXFILES 256
static FILE *files[MAXFILES];
static uint32_t file_handles[MAXFILES];      /* guest FILE* for each slot */
static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *host_file(uint32_t g) {
    for (int i = 0; i < MAXFILES; i++) if (file_handles[i] == g && g) return files[i];
    return NULL;
}
uint32_t guest_stdin, guest_stdout, guest_stderr;
static uint32_t wrap_file(FILE *f) {
    pthread_mutex_lock(&file_lock);
    for (int i = 0; i < MAXFILES; i++) if (!file_handles[i]) {
        files[i] = f; file_handles[i] = gcalloc(1, 88);
        uint32_t g = file_handles[i];
        pthread_mutex_unlock(&file_lock);
        return g;
    }
    pthread_mutex_unlock(&file_lock);
    return 0;
}
void libc_setup_stdio(void) {
    guest_stdin = wrap_file(stdin); guest_stdout = wrap_file(stdout); guest_stderr = wrap_file(stderr);
}
IMP(_fopen) {
    char p[1024];
    FILE *f = fopen(host_path(STR(ARG(c, 0)), p, sizeof p), STR(ARG(c, 1)));
    if (!f) { set_errno(errno); RET(c, 0); return; }
    RET(c, wrap_file(f));
}
IMP(_fclose) {
    uint32_t g = ARG(c, 0);
    pthread_mutex_lock(&file_lock);
    for (int i = 0; i < MAXFILES; i++) if (file_handles[i] == g && g) {
        fclose(files[i]); files[i] = NULL; file_handles[i] = 0; gfree(g);
    }
    pthread_mutex_unlock(&file_lock);
    RET(c, 0);
}
IMP(_fread) { FILE *f = host_file(ARG(c, 3)); RET(c, f ? (uint32_t)fread(PTR(ARG(c, 0)), ARG(c, 1), ARG(c, 2), f) : 0); }
IMP(_fwrite) { FILE *f = host_file(ARG(c, 3)); RET(c, f ? (uint32_t)fwrite(PTR(ARG(c, 0)), ARG(c, 1), ARG(c, 2), f) : 0); }
IMP(_fseek) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)fseek(f, (int32_t)ARG(c, 1), (int)ARG(c, 2)) : (uint32_t)-1); }
IMP(_rewind) { FILE *f = host_file(ARG(c, 0)); if (f) rewind(f); }
IMP(_ftell) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)ftell(f) : (uint32_t)-1); }
IMP(_feof) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)feof(f) : 1); }
IMP(_ferror) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)ferror(f) : 1); }
IMP(_clearerr) { FILE *f = host_file(ARG(c, 0)); if (f) clearerr(f); }
IMP(_fflush) { FILE *f = host_file(ARG(c, 0)); if (f) fflush(f); else fflush(NULL); RET(c, 0); }
IMP(_fgetc) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)fgetc(f) : (uint32_t)-1); }
IMP(_fputc) { FILE *f = host_file(ARG(c, 1)); RET(c, f ? (uint32_t)fputc((int)ARG(c, 0), f) : (uint32_t)-1); }
IMP(_fputs) { FILE *f = host_file(ARG(c, 1)); RET(c, f ? (uint32_t)fputs(STR(ARG(c, 0)), f) : (uint32_t)-1); }
IMP(_fileno) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)fileno(f) : (uint32_t)-1); }
IMP(_fprintf) {
    ArgCursor a = regs_from(c, 2); char *s = guest_format(STR(ARG(c, 1)), &a);
    FILE *f = host_file(ARG(c, 0)); if (f) fputs(s, f);
    RET(c, (uint32_t)strlen(s)); free(s);
}

/* iOS struct stat (64-bit inodes, as iOS always had): 108 bytes */
static void put_stat(uint32_t g, struct stat *st) {
    memset(M + g, 0, 108);
    ST32(g + 0, (uint32_t)st->st_dev);
    ST16(g + 4, st->st_mode);
    ST16(g + 6, (uint32_t)st->st_nlink);
    ST32(g + 8, (uint32_t)st->st_ino); ST32(g + 12, (uint32_t)((uint64_t)st->st_ino >> 32));
    ST32(g + 16, st->st_uid);
    ST32(g + 20, st->st_gid);
    ST32(g + 28, (uint32_t)st->st_atime);
    ST32(g + 36, (uint32_t)st->st_mtime);
    ST32(g + 44, (uint32_t)st->st_ctime);
    ST32(g + 52, (uint32_t)st->st_mtime);
    ST32(g + 60, (uint32_t)st->st_size);
    ST32(g + 64, (uint32_t)((uint64_t)st->st_size >> 32));
    ST32(g + 68, (uint32_t)st->st_blocks);
    ST32(g + 76, (uint32_t)st->st_blksize);
}
IMP(_stat) {
    char p[1024]; struct stat st;
    if (stat(host_path(STR(ARG(c, 0)), p, sizeof p), &st)) { set_errno(errno); RET(c, (uint32_t)-1); return; }
    put_stat(ARG(c, 1), &st); RET(c, 0);
}
IMP(_fstat) {
    struct stat st;
    if (fstat((int)ARG(c, 0), &st)) { set_errno(errno); RET(c, (uint32_t)-1); return; }
    put_stat(ARG(c, 1), &st); RET(c, 0);
}
IMP(_mkdir) { char p[1024]; int r = mkdir(host_path(STR(ARG(c, 0)), p, sizeof p), ARG(c, 1)); if (r) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_chdir) { char p[1024]; int r = chdir(host_path(STR(ARG(c, 0)), p, sizeof p)); if (r) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_remove) { char p[1024]; RET(c, (uint32_t)remove(host_path(STR(ARG(c, 0)), p, sizeof p))); }
IMP(_utimes) { RET(c, 0); }
IMP(_read) { long r = read((int)ARG(c, 0), PTR(ARG(c, 1)), ARG(c, 2)); if (r < 0) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_write) { long r = write((int)ARG(c, 0), PTR(ARG(c, 1)), ARG(c, 2)); if (r < 0) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_close) { RET(c, (uint32_t)close((int)ARG(c, 0))); }
IMP(_mktemp) { RET(c, ARG(c, 0)); }

/* directories: guest DIR* holds a Darwin struct dirent */
#define MAXDIRS 64
static DIR *dirs[MAXDIRS];
static uint32_t dir_handles[MAXDIRS];
IMP(_opendir) {
    char p[1024];
    DIR *d = opendir(host_path(STR(ARG(c, 0)), p, sizeof p));
    if (!d) { set_errno(errno); RET(c, 0); return; }
    for (int i = 0; i < MAXDIRS; i++) if (!dir_handles[i]) {
        dirs[i] = d; dir_handles[i] = gcalloc(1, 1048 + 32); RET(c, dir_handles[i]); return;
    }
    closedir(d); RET(c, 0);
}
IMP(_readdir) {
    uint32_t g = ARG(c, 0);
    for (int i = 0; i < MAXDIRS; i++) if (dir_handles[i] == g && g) {
        struct dirent *e = readdir(dirs[i]);
        if (!e) { RET(c, 0); return; }
        uint32_t de = g + 16;
        /* iOS: d_ino u64, d_seekoff u64, d_reclen u16, d_namlen u16, d_type u8, d_name[1024] */
        ST32(de, (uint32_t)e->d_ino); ST32(de + 4, 0); ST32(de + 8, 0); ST32(de + 12, 0);
        ST16(de + 16, 1048);
        size_t l = strlen(e->d_name); if (l > 1023) l = 1023;
        ST16(de + 18, (uint32_t)l);
        M[de + 20] = e->d_type == DT_DIR ? 4 : e->d_type == DT_REG ? 8 : e->d_type;
        memcpy(M + de + 21, e->d_name, l); M[de + 21 + l] = 0;
        RET(c, de); return;
    }
    RET(c, 0);
}
IMP(_closedir) {
    uint32_t g = ARG(c, 0);
    for (int i = 0; i < MAXDIRS; i++) if (dir_handles[i] == g && g) { closedir(dirs[i]); gfree(g); dir_handles[i] = 0; }
    RET(c, 0);
}
/* the game's own environment: what it set with setenv (Crash Nitro Kart 2 keeps its save folder there), as
   strings in game memory; nothing else is set */
static struct { char name[64]; uint32_t value; } g_env[32];
static pthread_mutex_t g_env_mu = PTHREAD_MUTEX_INITIALIZER;
IMP(_getenv) {
    const char *n = (const char *)PTR(ARG(c, 0));
    uint32_t r = 0;
    pthread_mutex_lock(&g_env_mu);
    for (int i = 0; i < 32; i++) if (g_env[i].value && !strcmp(g_env[i].name, n)) { r = g_env[i].value; break; }
    pthread_mutex_unlock(&g_env_mu);
    RET(c, r);
}
IMP(_setenv) {   /* (name, value, overwrite) */
    const char *n = (const char *)PTR(ARG(c, 0)), *v = (const char *)PTR(ARG(c, 1));
    int slot = -1;
    pthread_mutex_lock(&g_env_mu);
    for (int i = 0; i < 32; i++) {
        if (g_env[i].value && !strcmp(g_env[i].name, n)) { slot = i; break; }
        if (!g_env[i].value && slot < 0) slot = i;
    }
    int found = slot >= 0 && g_env[slot].value;
    if (slot >= 0 && strlen(n) < sizeof g_env[0].name && (!found || ARG(c, 2))) {
        snprintf(g_env[slot].name, sizeof g_env[slot].name, "%s", n);
        g_env[slot].value = gstrdup(v);   /* (an old value is left: a pointer to it may be kept) */
    }
    pthread_mutex_unlock(&g_env_mu);
    RET(c, slot >= 0 ? 0 : (uint32_t)-1);
}

/* ------------------------------------------------------------------ process */
IMP(_exit) { exit((int)ARG(c, 0)); }
IMP(_abort) { rt_fatal(c, "the game called abort() from %08x", c->r[14]); }
IMP(___cxa_atexit) { RET(c, 0); }
IMP(_atexit) { RET(c, 0); }   /* the game never exits on its own */
IMP(___cxa_call_unexpected) { rt_fatal(c, "a C++ exception broke a function's exception specification (from %08x)", c->r[14]); }
IMP(_rand) { RET(c, (uint32_t)(rand() & 0x7fffffff)); }

/* qsort, calling the guest comparator */
IMP(_qsort) {
    uint32_t base = ARG(c, 0), n = ARG(c, 1), sz = ARG(c, 2), cmp = ARG(c, 3);
    uint8_t *tmp = malloc(sz);
    for (uint32_t i = 1; i < n; i++) {
        memcpy(tmp, M + base + i * sz, sz);
        uint32_t j = i;
        /* binary insertion: the comparator sees guest pointers, so the key is kept in guest memory */
        uint32_t key = gmalloc(sz); memcpy(M + key, tmp, sz);
        uint32_t lo = 0, hi = i;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            int r = (int)call_guest4(c, cmp, key, base + mid * sz, 0, 0);
            if (r < 0) hi = mid; else lo = mid + 1;
        }
        j = lo;
        memmove(M + base + (j + 1) * sz, M + base + j * sz, (i - j) * sz);
        memcpy(M + base + j * sz, tmp, sz);
        gfree(key);
    }
    free(tmp);
}

/* ------------------------------------------------------------------ time */
IMP(_time) { uint32_t t = (uint32_t)time(NULL); if (ARG(c, 0)) ST32(ARG(c, 0), t); RET(c, t); }
IMP(_localtime_r) {
    time_t t = (time_t)LD32(ARG(c, 0)); struct tm tm; localtime_r(&t, &tm);
    uint32_t g = ARG(c, 1);
    int v[9] = {tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon, tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst};
    for (int i = 0; i < 9; i++) ST32(g + 4 * i, (uint32_t)v[i]);
    ST32(g + 36, (uint32_t)tm.tm_gmtoff); ST32(g + 40, 0);
    RET(c, g);
}
IMP(_mach_absolute_time) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    RET64(c, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
}
IMP(_mach_timebase_info) { ST32(ARG(c, 0), 1); ST32(ARG(c, 0) + 4, 1); RET(c, 0); }
IMP(_usleep) { usleep(ARG(c, 0)); RET(c, 0); }
/* the device a game is told it runs on. An ARMv7 game hears an iPhone 5 (the last 32-bit iPhone, with a
   16:9 screen like today's phones): games pick their settings from tables of known devices (Gangstar
   Vegas has none for older ones). Older games keep what they always heard. */
int game_is_armv7(void) {
    static int v = -1;
    if (v < 0) {
        v = 0;
        for (unsigned i = 0; i < G->segment_count; i++)
            if (!strcmp(G->segments[i].name, "__TEXT") && LD32(G->segments[i].vmaddr) == 0xfeedfaceu)
                v = LD32(G->segments[i].vmaddr + 8) >= 9;   /* cpusubtype: 9 is ARMv7 */
    }
    return v;
}
IMP(_sysctlbyname) {
    const char *name = STR(ARG(c, 0));
    if (!strcmp(name, "hw.machine")) {
        const char *v = game_is_armv7() ? "iPhone5,2" : "iPhone1,2";
        uint32_t lenp = ARG(c, 2);
        if (ARG(c, 1)) store_str(ARG(c, 1), LD32(lenp), v);
        ST32(lenp, (uint32_t)strlen(v) + 1);
        RET(c, 0); return;
    }
    RET(c, (uint32_t)-1);
}

/* ------------------------------------------------------------------ maths (softfp) */
#define MATH1(n, f) IMP(_##n) { RETD(c, f(ARGD(c, 0))); }
#define MATH1F(n, f) IMP(_##n) { RETF(c, f(ARGF(c, 0))); }
MATH1(acos, acos) MATH1(cos, cos) MATH1(sin, sin) MATH1(tan, tan) MATH1(ceil, ceil) MATH1(floor, floor)
MATH1F(acosf, acosf) MATH1F(asinf, asinf) MATH1F(cosf, cosf) MATH1F(sinf, sinf) MATH1F(tanf, tanf)
MATH1F(ceilf, ceilf) MATH1F(floorf, floorf) MATH1F(logf, logf) MATH1F(roundf, roundf)
IMP(_atan2) { RETD(c, atan2(ARGD(c, 0), ARGD(c, 2))); }
IMP(_pow) { RETD(c, pow(ARGD(c, 0), ARGD(c, 2))); }
IMP(_fmod) { RETD(c, fmod(ARGD(c, 0), ARGD(c, 2))); }

/* compiler runtime */
IMP(___divsi3) { int32_t b = (int32_t)ARG(c, 1); RET(c, b ? (uint32_t)((int32_t)ARG(c, 0) / b) : 0); }
IMP(___modsi3) { int32_t b = (int32_t)ARG(c, 1); RET(c, b ? (uint32_t)((int32_t)ARG(c, 0) % b) : 0); }
IMP(___udivsi3) { uint32_t b = ARG(c, 1); RET(c, b ? ARG(c, 0) / b : 0); }
IMP(___umodsi3) { uint32_t b = ARG(c, 1); RET(c, b ? ARG(c, 0) % b : 0); }
IMP(___divdi3) { int64_t b = (int64_t)ARG64(c, 2); RET64(c, b ? (uint64_t)((int64_t)ARG64(c, 0) / b) : 0); }
IMP(___moddi3) { int64_t b = (int64_t)ARG64(c, 2); RET64(c, b ? (uint64_t)((int64_t)ARG64(c, 0) % b) : 0); }
IMP(___udivdi3) { uint64_t b = ARG64(c, 2); RET64(c, b ? ARG64(c, 0) / b : 0); }
IMP(___cmpdi2) { int64_t a = (int64_t)ARG64(c, 0), b = (int64_t)ARG64(c, 2); RET(c, a < b ? 0 : a == b ? 1 : 2); }
IMP(___fixdfdi) { RET64(c, (uint64_t)(int64_t)ARGD(c, 0)); }
IMP(___fixunssfdi) { float f = ARGF(c, 0); RET64(c, f <= 0 ? 0 : (uint64_t)f); }
IMP(___floatdidf) { RETD(c, (double)(int64_t)ARG64(c, 0)); }
IMP(___floatdisf) { RETF(c, (float)(int64_t)ARG64(c, 0)); }
/* The VFP helpers old ARMv6 code calls for float and double maths (Apple's libgcc *vfp variants):
 * soft-float arguments and results in core registers; comparisons answer 1 or 0. */
IMP(___addsf3vfp) { RETF(c, ARGF(c, 0) + ARGF(c, 1)); }
IMP(___subsf3vfp) { RETF(c, ARGF(c, 0) - ARGF(c, 1)); }
IMP(___mulsf3vfp) { RETF(c, ARGF(c, 0) * ARGF(c, 1)); }
IMP(___divsf3vfp) { RETF(c, ARGF(c, 0) / ARGF(c, 1)); }
IMP(___adddf3vfp) { RETD(c, ARGD(c, 0) + ARGD(c, 2)); }
IMP(___subdf3vfp) { RETD(c, ARGD(c, 0) - ARGD(c, 2)); }
IMP(___muldf3vfp) { RETD(c, ARGD(c, 0) * ARGD(c, 2)); }
IMP(___divdf3vfp) { RETD(c, ARGD(c, 0) / ARGD(c, 2)); }
IMP(___extendsfdf2vfp) { RETD(c, (double)ARGF(c, 0)); }
IMP(___truncdfsf2vfp) { RETF(c, (float)ARGD(c, 0)); }
static int32_t to_i32(double v) { return v != v ? 0 : v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : (int32_t)v; }
static uint32_t to_u32(double v) { return v != v || v <= 0 ? 0 : v >= 4294967295.0 ? UINT32_MAX : (uint32_t)v; }
IMP(___fixsfsivfp) { RET(c, (uint32_t)to_i32(ARGF(c, 0))); }
IMP(___fixdfsivfp) { RET(c, (uint32_t)to_i32(ARGD(c, 0))); }
IMP(___fixunssfsivfp) { RET(c, to_u32(ARGF(c, 0))); }
IMP(___fixunsdfsivfp) { RET(c, to_u32(ARGD(c, 0))); }
IMP(___floatsisfvfp) { RETF(c, (float)(int32_t)ARG(c, 0)); }
IMP(___floatsidfvfp) { RETD(c, (double)(int32_t)ARG(c, 0)); }
IMP(___floatunssisfvfp) { RETF(c, (float)ARG(c, 0)); }
IMP(___floatunssidfvfp) { RETD(c, (double)ARG(c, 0)); }
#define CMP_F(name, op) IMP(name) { float a = ARGF(c, 0), b = ARGF(c, 1); RET(c, (uint32_t)(op)); }
#define CMP_D(name, op) IMP(name) { double a = ARGD(c, 0), b = ARGD(c, 2); RET(c, (uint32_t)(op)); }
CMP_F(___eqsf2vfp, a == b) CMP_F(___nesf2vfp, a != b) CMP_F(___ltsf2vfp, a < b) CMP_F(___lesf2vfp, a <= b)
CMP_F(___gtsf2vfp, a > b) CMP_F(___gesf2vfp, a >= b) CMP_F(___unordsf2vfp, a != a || b != b)
CMP_D(___eqdf2vfp, a == b) CMP_D(___nedf2vfp, a != b) CMP_D(___ltdf2vfp, a < b) CMP_D(___ledf2vfp, a <= b)
CMP_D(___gtdf2vfp, a > b) CMP_D(___gedf2vfp, a >= b) CMP_D(___unorddf2vfp, a != a || b != b)

/* ------------------------------------------------------------------ networking: none */
#define NONET(n) IMP(_##n) { set_errno(ENETDOWN); RET(c, (uint32_t)-1); }
NONET(socket) NONET(bind) NONET(connect) NONET(listen) NONET(accept) NONET(send) NONET(sendto)
NONET(recv) NONET(recvfrom) NONET(setsockopt) NONET(getsockopt) NONET(getsockname) NONET(ioctl)
NONET(getifaddrs) NONET(select) NONET(poll)
IMP(_freeifaddrs) { }
IMP(_gethostbyname) { RET(c, 0); }
IMP(_herror) { }
IMP(_inet_addr) { RET(c, 0xffffffffu); }
IMP(_inet_aton) { RET(c, 0); }
static uint32_t inet_buf;
IMP(_inet_ntoa) {
    if (!inet_buf) inet_buf = gmalloc(32);
    uint32_t a = ARG(c, 0);
    snprintf((char *)PTR(inet_buf), 32, "%u.%u.%u.%u", a & 255, a >> 8 & 255, a >> 16 & 255, a >> 24);
    RET(c, inet_buf);
}
IMP(_inet_ntop) { RET(c, 0); }

/* ------------------------------------------------------------------ more of libc (Glyder 2) */
IMP(_memchr) {
    uint32_t s = ARG(c, 0), n = ARG(c, 2); uint8_t ch = (uint8_t)ARG(c, 1);
    const uint8_t *p = n ? memchr(PTR(s), ch, n) : NULL;
    RET(c, p ? s + (uint32_t)(p - (const uint8_t *)PTR(s)) : 0);
}
IMP(_strcasecmp) { RET(c, (uint32_t)strcasecmp(STR(ARG(c, 0)), STR(ARG(c, 1)))); }
IMP(_sqrtf) { RETF(c, sqrtf(ARGF(c, 0))); }
IMP(_atan) { RETD(c, atan(ARGD(c, 0))); }
IMP(_gettimeofday) {
    struct timeval tv; gettimeofday(&tv, NULL);
    if (ARG(c, 0)) { ST32(ARG(c, 0), (uint32_t)tv.tv_sec); ST32(ARG(c, 0) + 4, (uint32_t)tv.tv_usec); }
    RET(c, 0);
}
IMP(_rename) {
    char a[1024], b[1024];
    int r = rename(host_path(STR(ARG(c, 0)), a, sizeof a), host_path(STR(ARG(c, 1)), b, sizeof b));
    if (r) set_errno(errno);
    RET(c, (uint32_t)r);
}
IMP(_shutdown) { RET(c, 0); }
IMP(_gethostbyaddr) { RET(c, 0); }
IMP(___muldi3) { RET64(c, ARG64(c, 0) * ARG64(c, 2)); }

/* C++ new[] / delete / delete[] */
IMP(__Znwm) { RET(c, gmalloc(ARG(c, 0) ? ARG(c, 0) : 1)); }
IMP(__Znam) { RET(c, gmalloc(ARG(c, 0) ? ARG(c, 0) : 1)); }
IMP(__ZdlPv) { gfree(ARG(c, 0)); }
IMP(__ZdaPv) { gfree(ARG(c, 0)); }
IMP(___cxa_pure_virtual) { rt_fatal(c, "a pure virtual C++ function was called (from %08x)", c->r[14]); }
IMP(___gxx_personality_sj0) { rt_fatal(c, "C++ exception handling is not supported yet (from %08x)", c->r[14]); }
IMP(_dyld_stub_binder) { rt_fatal(c, "dyld_stub_binder called (from %08x)", c->r[14]); }

/* setjmp answers 0; a longjmp back to it isn't supported yet (it would cross recompiled C frames) */
IMP(_setjmp) { RET(c, 0); }
IMP(__setjmp) { RET(c, 0); }
IMP(_longjmp) { rt_fatal(c, "longjmp (from %08x) is not supported yet", c->r[14]); }
IMP(__longjmp) { rt_fatal(c, "longjmp (from %08x) is not supported yet", c->r[14]); }

/* wide strings: iOS's wchar_t is 4 bytes, like the host's; the code points are UTF-32 */
static uint32_t wlen(uint32_t s) { uint32_t n = 0; while (LD32(s + 4 * n)) n++; return n; }
IMP(_wcslen) { RET(c, wlen(ARG(c, 0))); }
IMP(_wcscpy) { uint32_t d = ARG(c, 0), s = ARG(c, 1), k = 0; do ST32(d + 4 * k, LD32(s + 4 * k)); while (LD32(s + 4 * k++)); RET(c, d); }
IMP(_wcsncpy) {
    uint32_t d = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), k = 0;
    for (; k < n && LD32(s + 4 * k); k++) ST32(d + 4 * k, LD32(s + 4 * k));
    for (; k < n; k++) ST32(d + 4 * k, 0);
    RET(c, d);
}
IMP(_wcscat) { uint32_t d = ARG(c, 0), s = ARG(c, 1), e = d + 4 * wlen(d), k = 0; do ST32(e + 4 * k, LD32(s + 4 * k)); while (LD32(s + 4 * k++)); RET(c, d); }
IMP(_wcscmp) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1);
    for (;; a += 4, b += 4) { int32_t x = (int32_t)LD32(a), y = (int32_t)LD32(b); if (x != y || !x) { RET(c, (uint32_t)(x < y ? -1 : x > y)); return; } }
}
IMP(_wcsncmp) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1), n = ARG(c, 2);
    for (; n; n--, a += 4, b += 4) { int32_t x = (int32_t)LD32(a), y = (int32_t)LD32(b); if (x != y || !x) { RET(c, (uint32_t)(x < y ? -1 : x > y)); return; } }
    RET(c, 0);
}
IMP(_wcschr) { uint32_t s = ARG(c, 0), ch = ARG(c, 1); for (;; s += 4) { uint32_t v = LD32(s); if (v == ch) { RET(c, s); return; } if (!v) { RET(c, 0); return; } } }
IMP(_wcsrchr) { uint32_t s = ARG(c, 0), ch = ARG(c, 1), r = 0; for (;; s += 4) { uint32_t v = LD32(s); if (v == ch) r = s; if (!v) break; } RET(c, ch ? r : s); }
/* the C locale: bytes are code points (UTF-8 would need a locale the games don't set) */
IMP(_mbstowcs) {
    uint32_t d = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), k = 0;
    const uint8_t *p = PTR(s);
    for (; (!d || k < n) && p[k]; k++) if (d) ST32(d + 4 * k, p[k]);
    if (d && k < n) ST32(d + 4 * k, 0);
    RET(c, k);
}
IMP(_wcstombs) {
    uint32_t d = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), k = 0;
    for (; (!d || k < n); k++) {
        uint32_t v = LD32(s + 4 * k);
        if (!v) { if (d) *(uint8_t *)PTR(d + k) = 0; break; }
        if (d) *(uint8_t *)PTR(d + k) = v < 256 ? (uint8_t)v : '?';
    }
    RET(c, k);
}

/* CC_MD5 (CommonCrypto) */
static void md5(const uint8_t *msg, size_t len, uint8_t out[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20,
        5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21,
        6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *m = calloc(total, 1);
    memcpy(m, msg, len); m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8; memcpy(m + total - 8, &bits, 8);
    for (size_t o = 0; o < total; o += 64) {
        uint32_t w[16]; memcpy(w, m + o, 64);
        uint32_t a = h[0], b = h[1], cc = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f; int g;
            if (i < 16) { f = (b & cc) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) & 15; }
            else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) & 15; }
            else { f = cc ^ (b | ~d); g = (7 * i) & 15; }
            uint32_t t = d; d = cc; cc = b;
            uint32_t x = a + f + K[i] + w[g];
            b = b + (x << R[i] | x >> (32 - R[i])); a = t;
        }
        h[0] += a; h[1] += b; h[2] += cc; h[3] += d;
    }
    memcpy(out, h, 16); free(m);
}
IMP(_CC_MD5) { uint8_t d[16]; md5(PTR(ARG(c, 0)), ARG(c, 1), d); memcpy(PTR(ARG(c, 2)), d, 16); RET(c, ARG(c, 2)); }

/* ------------------------------------------------------------------ more of libc (Battlefield) */
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <signal.h>

/* the _chk variants: the size checks are dropped (the game's own code passed them on the iPhone) */
IMP(___memcpy_chk) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2)); }
IMP(___memmove_chk) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2)); }
IMP(___memset_chk) { memset(PTR(ARG(c, 0)), (int)ARG(c, 1), ARG(c, 2)); }
IMP(___strcpy_chk) { strcpy((char *)PTR(ARG(c, 0)), STR(ARG(c, 1))); }
IMP(___strncpy_chk) { strncpy((char *)PTR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2)); }
IMP(___vsnprintf_chk) {   /* (dst, n, flag, dstlen, fmt, va) */
    ArgCursor a = va_from(ARG(c, 5)); char *s = guest_format(STR(ARG(c, 4)), &a);
    store_str(ARG(c, 0), ARG(c, 1), s); RET(c, (uint32_t)strlen(s)); free(s);
}
IMP(_vsprintf) { ArgCursor a = va_from(ARG(c, 2)); char *s = guest_format(STR(ARG(c, 1)), &a); strcpy((char *)PTR(ARG(c, 0)), s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(___assert_rtn) {   /* (function, file, line, expression) */
    rt_fatal(c, "assertion failed: %s (%s, %s:%u)", STR(ARG(c, 3)), STR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2));
}
IMP(_bzero) { memset(PTR(ARG(c, 0)), 0, ARG(c, 1)); }
IMP(_strcasestr) { const char *s = STR(ARG(c, 0)); RET(c, sresult(s, ARG(c, 0), strcasestr(s, STR(ARG(c, 1))))); }
IMP(_strtol) {
    const char *s = STR(ARG(c, 0)); char *e;
    long v = strtol(s, &e, (int)ARG(c, 2));
    if (ARG(c, 1)) ST32(ARG(c, 1), ARG(c, 0) + (uint32_t)(e - s));
    RET(c, (uint32_t)(int32_t)(v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : v));
}
IMP(_strtoul) {
    const char *s = STR(ARG(c, 0)); char *e;
    unsigned long v = strtoul(s, &e, (int)ARG(c, 2));
    if (ARG(c, 1)) ST32(ARG(c, 1), ARG(c, 0) + (uint32_t)(e - s));
    RET(c, (uint32_t)(v > UINT32_MAX && s[strspn(s, " \t")] != '-' ? UINT32_MAX : v));
}
IMP(_arc4random) { RET(c, (uint32_t)rand() ^ ((uint32_t)rand() << 16)); }

/* maths */
IMP(_atanf) { RETF(c, atanf(ARGF(c, 0))); }
IMP(_log) { RETD(c, log(ARGD(c, 0))); }
IMP(_log10) { RETD(c, log10(ARGD(c, 0))); }
IMP(_ldexp) { RETD(c, ldexp(ARGD(c, 0), (int)ARG(c, 2))); }
IMP(_modf) { double ip, f = modf(ARGD(c, 0), &ip); memcpy(PTR(ARG(c, 2)), &ip, 8); RETD(c, f); }
IMP(___fixunsdfdi) { double d = ARGD(c, 0); RET64(c, d <= 0 || d != d ? 0 : (uint64_t)d); }
IMP(___floatundisf) { RETF(c, (float)ARG64(c, 0)); }
IMP(___umoddi3) { uint64_t b = ARG64(c, 2); RET64(c, b ? ARG64(c, 0) % b : 0); }

/* stdio */
IMP(_fgets) {
    FILE *f = host_file(ARG(c, 2));
    RET(c, f && fgets((char *)PTR(ARG(c, 0)), (int)ARG(c, 1), f) ? ARG(c, 0) : 0);
}
IMP(_ungetc) { FILE *f = host_file(ARG(c, 1)); RET(c, f ? (uint32_t)ungetc((int)ARG(c, 0), f) : (uint32_t)-1); }
IMP(_freopen) {   /* only used to send stdout/stderr to a log file: the stream stays where it is */
    RET(c, ARG(c, 2));
}
IMP(_fwide) { RET(c, ARG(c, 1)); }

/* files and directories */
IMP(_unlink) { char p[1024]; int r = unlink(host_path(STR(ARG(c, 0)), p, sizeof p)); if (r) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_rmdir) { char p[1024]; int r = rmdir(host_path(STR(ARG(c, 0)), p, sizeof p)); if (r) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_getcwd) {
    char p[1024];
    if (!getcwd(p, sizeof p)) { set_errno(errno); RET(c, 0); return; }
    uint32_t d = ARG(c, 0), n = ARG(c, 1);
    if (!d) { RET(c, gstrdup(p)); return; }
    if (strlen(p) + 1 > n) { set_errno(ERANGE); RET(c, 0); return; }
    strcpy((char *)PTR(d), p); RET(c, d);
}
IMP(_statfs) {   /* Darwin struct statfs: block size, counts; the rest zero */
    uint32_t g = ARG(c, 1);
    memset(PTR(g), 0, 348);
    struct statvfs v; char p[1024];
    if (statvfs(host_path(STR(ARG(c, 0)), p, sizeof p), &v)) memset(&v, 0, sizeof v);
    ST32(g, (uint32_t)v.f_bsize); ST32(g + 4, (uint32_t)v.f_frsize);
    uint64_t vals[3] = {v.f_blocks, v.f_bfree, v.f_bavail};
    for (int i = 0; i < 3; i++) { ST32(g + 8 + 8 * i, (uint32_t)vals[i]); ST32(g + 12 + 8 * i, (uint32_t)(vals[i] >> 32)); }
    RET(c, 0);
}
/* fcntl: the commands games use; Darwin's O_NONBLOCK is 4 */
IMP(_fcntl) {
    int fd = (int)ARG(c, 0), cmd = (int)ARG(c, 1); uint32_t arg = ARG(c, 2);
    if (cmd == 3) { int fl = fcntl(fd, F_GETFL); RET(c, fl < 0 ? (uint32_t)-1 : (uint32_t)((fl & O_NONBLOCK) ? 4 : 0) | (uint32_t)(fl & 3)); return; }
    if (cmd == 4) { int fl = fcntl(fd, F_GETFL); if (fl < 0) fl = 0; RET(c, (uint32_t)fcntl(fd, F_SETFL, (arg & 4) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK))); return; }
    if (cmd == 1 || cmd == 2) { RET(c, 0); return; }   /* F_GETFD / F_SETFD */
    RET(c, (uint32_t)-1);
}

/* memory mappings: anonymous ones are heap blocks; a file mapping is a copy of the file */
static struct { uint32_t addr, block; } maps[256];
IMP(_mmap) {
    uint32_t len = ARG(c, 1), flags = ARG(c, 3); int fd = (int)ARG(c, 4); uint32_t off = ARG(c, 5);
    uint32_t block = gcalloc(1, len + 4096);
    if (!block) { RET(c, 0xffffffffu); return; }
    uint32_t a = (block + 4095) & ~4095u;
    if (!(flags & 0x1000) && fd >= 0) {     /* MAP_ANON is 0x1000 on Darwin */
        if (pread(fd, PTR(a), len, off) < 0) { gfree(block); set_errno(errno); RET(c, 0xffffffffu); return; }
    }
    for (int i = 0; i < 256; i++) if (!maps[i].addr) { maps[i].addr = a; maps[i].block = block; break; }
    RET(c, a);
}
IMP(_munmap) {
    for (int i = 0; i < 256; i++) if (maps[i].addr == ARG(c, 0)) { gfree(maps[i].block); maps[i].addr = 0; break; }
    RET(c, 0);
}

/* process and system */
IMP(_getpid) { RET(c, (uint32_t)getpid()); }
IMP(_getgid) { RET(c, 501); }
IMP(_kill) { RET(c, 0); }
IMP(_getpagesize) { RET(c, 4096); }
IMP(_sysconf) {   /* Darwin names: _SC_PAGESIZE 29, _SC_NPROCESSORS_CONF 57, _SC_NPROCESSORS_ONLN 58 */
    int n = (int)ARG(c, 0);
    RET(c, n == 29 ? 4096 : n == 57 || n == 58 ? 2 : (uint32_t)-1);
}
IMP(_gethostname) { my_strlcpy((char *)PTR(ARG(c, 0)), "iPhone", ARG(c, 1)); RET(c, 0); }
IMP(_uname) {   /* five 256-byte fields */
    uint32_t g = ARG(c, 0);
    const char *v[5] = {"Darwin", "iPhone", "11.0.0", "Darwin Kernel Version 11.0.0", game_is_armv7() ? "iPhone5,2" : "iPhone3,1"};
    for (int i = 0; i < 5; i++) my_strlcpy((char *)PTR(g + 256 * i), v[i], 256);
    RET(c, 0);
}
IMP(_backtrace) { RET(c, 0); }
IMP(_backtrace_symbols) { RET(c, 0); }
IMP(_sleep) { sleep(ARG(c, 0)); RET(c, 0); }
IMP(_nanosleep) {
    uint32_t r = ARG(c, 0);
    struct timespec t = {(time_t)LD32(r), (long)LD32(r + 4)};
    nanosleep(&t, NULL); RET(c, 0);
}
IMP(_clock) { RET(c, (uint32_t)clock()); }

/* time: struct tm is 44 bytes on iOS (gmtoff and zone at the end) */
static void put_tm(uint32_t g, struct tm *tm) {
    int v[9] = {tm->tm_sec, tm->tm_min, tm->tm_hour, tm->tm_mday, tm->tm_mon, tm->tm_year, tm->tm_wday, tm->tm_yday, tm->tm_isdst};
    for (int i = 0; i < 9; i++) ST32(g + 4 * i, (uint32_t)v[i]);
    ST32(g + 36, (uint32_t)tm->tm_gmtoff); ST32(g + 40, 0);
}
static void get_tm(uint32_t g, struct tm *tm) {
    memset(tm, 0, sizeof *tm);
    tm->tm_sec = (int)LD32(g); tm->tm_min = (int)LD32(g + 4); tm->tm_hour = (int)LD32(g + 8);
    tm->tm_mday = (int)LD32(g + 12); tm->tm_mon = (int)LD32(g + 16); tm->tm_year = (int)LD32(g + 20);
    tm->tm_wday = (int)LD32(g + 24); tm->tm_yday = (int)LD32(g + 28); tm->tm_isdst = (int)LD32(g + 32);
}
static __thread uint32_t tm_buf, time_text;
static uint32_t the_tm(void) { if (!tm_buf) tm_buf = gcalloc(1, 48); return tm_buf; }
IMP(_gmtime) { time_t t = (time_t)LD32(ARG(c, 0)); struct tm tm; gmtime_r(&t, &tm); put_tm(the_tm(), &tm); RET(c, tm_buf); }
IMP(_localtime) { time_t t = (time_t)LD32(ARG(c, 0)); struct tm tm; localtime_r(&t, &tm); put_tm(the_tm(), &tm); RET(c, tm_buf); }
IMP(_mktime) { struct tm tm; get_tm(ARG(c, 0), &tm); time_t t = mktime(&tm); put_tm(ARG(c, 0), &tm); RET(c, (uint32_t)t); }
static uint32_t text_of(const char *s) { if (!time_text) time_text = gmalloc(64); my_strlcpy((char *)PTR(time_text), s ? s : "", 64); return time_text; }
IMP(_asctime) { struct tm tm; char b[64]; get_tm(ARG(c, 0), &tm); RET(c, text_of(asctime_r(&tm, b))); }
IMP(_ctime) { time_t t = (time_t)LD32(ARG(c, 0)); char b[64]; RET(c, text_of(ctime_r(&t, b))); }

/* name lookups: there is no network for the game (EAI_NONAME is 8 on Darwin) */
IMP(_getaddrinfo) { if (ARG(c, 3)) ST32(ARG(c, 3), 0); RET(c, 8); }
IMP(_freeaddrinfo) { (void)c; }
static uint32_t gai_text;
IMP(_gai_strerror) { if (!gai_text) gai_text = gstrdup("no network"); RET(c, gai_text); }
IMP(_getnameinfo) { RET(c, 8); }
IMP(_getpeername) { set_errno(ENOTCONN); RET(c, (uint32_t)-1); }
IMP(_if_indextoname) { RET(c, 0); }

/* ------------------------------------------------------------------ ARMv7 games (iOS 6/7 era): more of libc */
/* 64-bit arguments follow Apple's ARMv7 ABI: 4-byte aligned, so they take the next two words (no even-pair rule). */
IMP(_strdup) { const char *s = STR(ARG(c, 0)); uint32_t n = (uint32_t)strlen(s) + 1, g = gmalloc(n); memcpy(M + g, s, n); RET(c, g); }
IMP(_strpbrk) { const char *s = STR(ARG(c, 0)); RET(c, sresult(s, ARG(c, 0), strpbrk(s, STR(ARG(c, 1))))); }
IMP(_strtok_r) {
    uint32_t s = ARG(c, 0) ? ARG(c, 0) : LD32(ARG(c, 2));
    const char *delim = STR(ARG(c, 1));
    if (!s) { RET(c, 0); return; }
    s += (uint32_t)strspn((const char *)M + s, delim);
    if (!M[s]) { ST32(ARG(c, 2), 0); RET(c, 0); return; }
    uint32_t e = s + (uint32_t)strcspn((const char *)M + s, delim);
    if (M[e]) { M[e] = 0; ST32(ARG(c, 2), e + 1); } else ST32(ARG(c, 2), 0);
    RET(c, s);
}
IMP(_strtoll) {
    const char *s = STR(ARG(c, 0)); char *end;
    long long v = strtoll(s, &end, (int)ARG(c, 2));
    if (ARG(c, 1)) ST32(ARG(c, 1), ARG(c, 0) + (uint32_t)(end - s));
    RET64(c, (uint64_t)v);
}
IMP(_atol) { RET(c, (uint32_t)atol(STR(ARG(c, 0)))); }
IMP(_bcopy) { memmove(PTR(ARG(c, 1)), PTR(ARG(c, 0)), ARG(c, 2)); }
IMP(_basename) {
    static uint32_t buf;
    if (!buf) buf = gmalloc(1024);
    const char *s = ARG(c, 0) ? STR(ARG(c, 0)) : "";
    size_t n = strlen(s);
    while (n > 1 && s[n - 1] == '/') n--;
    size_t b = n; while (b > 0 && s[b - 1] != '/') b--;
    size_t len = n - b; if (len == 0) { len = n ? 1 : 1; b = n ? n - 1 : 0; }
    if (!*s) { strcpy((char *)M + buf, "."); RET(c, buf); return; }
    if (len > 1023) len = 1023;
    memcpy(M + buf, s + b, len); M[buf + len] = 0;
    RET(c, buf);
}
IMP(_strerror_r) { store_str(ARG(c, 1), ARG(c, 2), strerror((int)ARG(c, 0))); RET(c, 0); }
IMP(___strcat_chk) { strcat((char *)PTR(ARG(c, 0)), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
IMP(___snprintf_chk) { ArgCursor a = regs_from(c, 5); char *s = guest_format(STR(ARG(c, 4)), &a); store_str(ARG(c, 0), ARG(c, 1), s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(___sprintf_chk) { ArgCursor a = regs_from(c, 4); char *s = guest_format(STR(ARG(c, 3)), &a); strcpy((char *)PTR(ARG(c, 0)), s); RET(c, (uint32_t)strlen(s)); free(s); }
IMP(_asprintf) {
    ArgCursor a = regs_from(c, 2); char *s = guest_format(STR(ARG(c, 1)), &a);
    uint32_t n = (uint32_t)strlen(s) + 1, g = gmalloc(n); memcpy(M + g, s, n);
    ST32(ARG(c, 0), g); RET(c, n - 1); free(s);
}
IMP(_vfprintf) {
    ArgCursor a = va_from(ARG(c, 2)); char *s = guest_format(STR(ARG(c, 1)), &a);
    uint32_t g = ARG(c, 0);
    if (g == guest_stdout || g == guest_stderr) out_console(s);
    else { FILE *f = host_file(g); if (f) fputs(s, f); }
    RET(c, (uint32_t)strlen(s)); free(s);
}
/* wide characters are 4 bytes on iOS */
IMP(_wmemchr) { uint32_t s = ARG(c, 0), ch = ARG(c, 1), n = ARG(c, 2); for (uint32_t i = 0; i < n; i++) if (LD32(s + 4 * i) == ch) { RET(c, s + 4 * i); return; } RET(c, 0); }
IMP(_wmemcmp) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1), n = ARG(c, 2);
    for (uint32_t i = 0; i < n; i++) { int32_t x = (int32_t)LD32(a + 4 * i), y = (int32_t)LD32(b + 4 * i); if (x != y) { RET(c, x < y ? (uint32_t)-1 : 1); return; } }
    RET(c, 0);
}
IMP(_wmemcpy) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), 4 * ARG(c, 2)); RET(c, ARG(c, 0)); }
IMP(_wmemmove) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), 4 * ARG(c, 2)); RET(c, ARG(c, 0)); }
IMP(_swprintf) {
    /* the format is narrowed, formatted like printf (%ls / %S take wide strings), then widened */
    uint32_t dst = ARG(c, 0), max = ARG(c, 1), wf = ARG(c, 2);
    Buf f = {0}; bput(&f, "", 0);
    for (uint32_t p = wf;; p += 4) { uint32_t ch = LD32(p); if (!ch) break; char b = ch < 128 ? (char)ch : '?'; bput(&f, &b, 1); }
    ArgCursor a = regs_from(c, 3); char *s = guest_format(f.s, &a); free(f.s);
    uint32_t n = (uint32_t)strlen(s), k;
    if (max) { for (k = 0; k < n && k + 1 < max; k++) ST32(dst + 4 * k, (uint8_t)s[k]); ST32(dst + 4 * k, 0); }
    RET(c, n < max ? n : (uint32_t)-1); free(s);
}

/* maths */
IMP(_abs) { int32_t v = (int32_t)ARG(c, 0); RET(c, (uint32_t)(v < 0 ? -v : v)); }
IMP(_div) {   /* div_t is returned through a pointer in r0 */
    int32_t n = (int32_t)ARG(c, 1), d = (int32_t)ARG(c, 2);
    ST32(ARG(c, 0), d ? (uint32_t)(n / d) : 0); ST32(ARG(c, 0) + 4, d ? (uint32_t)(n % d) : 0);
}
IMP(_asin) { RETD(c, asin(ARGD(c, 0))); }
IMP(_sinh) { RETD(c, sinh(ARGD(c, 0))); }
IMP(_exp) { RETD(c, exp(ARGD(c, 0))); }
IMP(_exp2) { RETD(c, exp2(ARGD(c, 0))); }
IMP(_exp2f) { RETF(c, exp2f(u2f(ARG(c, 0)))); }
IMP(_sqrt) { RETD(c, sqrt(ARGD(c, 0))); }
IMP(_fabs) { RETD(c, fabs(ARGD(c, 0))); }
IMP(_trunc) { RETD(c, trunc(ARGD(c, 0))); }
IMP(_round) { RETD(c, round(ARGD(c, 0))); }
IMP(_fmax) { RETD(c, fmax(ARGD(c, 0), ARGD(c, 2))); }
IMP(_fmin) { RETD(c, fmin(ARGD(c, 0), ARGD(c, 2))); }
IMP(_lround) { RET(c, (uint32_t)(int32_t)lround(ARGD(c, 0))); }
IMP(_atan2f) { RETF(c, atan2f(ARGF(c, 0), ARGF(c, 1))); }
IMP(_expf) { RETF(c, expf(ARGF(c, 0))); }
IMP(_fabsf) { RETF(c, fabsf(ARGF(c, 0))); }
IMP(_fmodf) { RETF(c, fmodf(ARGF(c, 0), ARGF(c, 1))); }
IMP(_powf) { RETF(c, powf(ARGF(c, 0), ARGF(c, 1))); }
IMP(_lroundf) { RET(c, (uint32_t)(int32_t)lroundf(ARGF(c, 0))); }
IMP(_modff) { float ip; float fr = modff(ARGF(c, 0), &ip); uint32_t u; memcpy(&u, &ip, 4); if (ARG(c, 1)) ST32(ARG(c, 1), u); RETF(c, fr); }
IMP(___sincosf_stret) {   /* struct { float sin, cos } through a pointer in r0 */
    float x = ARGF(c, 1), s = sinf(x), co = cosf(x); uint32_t u;
    memcpy(&u, &s, 4); ST32(ARG(c, 0), u); memcpy(&u, &co, 4); ST32(ARG(c, 0) + 4, u);
}
IMP(___fixsfdi) { RET64(c, (uint64_t)(int64_t)ARGF(c, 0)); }
IMP(___floatundidf) { RETD(c, (double)ARG64(c, 0)); }
IMP(___divmodsi4) {
    int32_t a = (int32_t)ARG(c, 0), b = (int32_t)ARG(c, 1);
    int32_t q = b ? (b == -1 ? (int32_t)(0u - (uint32_t)a) : a / b) : 0;
    if (ARG(c, 2)) ST32(ARG(c, 2), (uint32_t)(a - q * b));
    RET(c, (uint32_t)q);
}
IMP(___udivmodsi4) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1), q = b ? a / b : 0;
    if (ARG(c, 2)) ST32(ARG(c, 2), a - q * b);
    RET(c, q);
}
static uint32_t rng_state = 1;
IMP(_srand) { srand(ARG(c, 0)); rng_state = ARG(c, 0) ? ARG(c, 0) : 1; }
IMP(_random) { rng_state = rng_state * 1103515245u + 12345u; RET(c, (rng_state >> 1) & 0x7fffffff); }
IMP(_arc4random_uniform) {
    uint32_t n = ARG(c, 0);
    if (n < 2) { RET(c, 0); return; }
    uint32_t v; do { v = ((uint32_t)rand() << 16) ^ (uint32_t)rand(); } while (v < (0u - n) % n);
    RET(c, v % n);
}

/* files: Darwin's open() flags differ from Linux */
static int host_oflags(uint32_t g) {
    int f = (int)(g & 3);
    if (g & 0x4) f |= O_NONBLOCK;
    if (g & 0x8) f |= O_APPEND;
    if (g & 0x200) f |= O_CREAT;
    if (g & 0x400) f |= O_TRUNC;
    if (g & 0x800) f |= O_EXCL;
    return f;
}
IMP(_open) {
    char p[1024];
    int fd = open(host_path(STR(ARG(c, 0)), p, sizeof p), host_oflags(ARG(c, 1)), (int)ARG(c, 2));
    if (fd < 0) set_errno(errno);
    RET(c, (uint32_t)fd);
}
IMP(_access) { char p[1024]; int r = access(host_path(STR(ARG(c, 0)), p, sizeof p), (int)ARG(c, 1)); if (r) set_errno(errno); RET(c, (uint32_t)r); }
IMP(_lstat) {
    char p[1024]; struct stat st;
    if (lstat(host_path(STR(ARG(c, 0)), p, sizeof p), &st)) { set_errno(errno); RET(c, (uint32_t)-1); return; }
    put_stat(ARG(c, 1), &st); RET(c, 0);
}
IMP(_lseek) {   /* (fd, off_t in r1:r2, whence) -> off_t */
    off_t r = lseek((int)ARG(c, 0), (off_t)(int64_t)ARG64(c, 1), (int)ARG(c, 3));
    if (r < 0) set_errno(errno);
    RET64(c, (uint64_t)(int64_t)r);
}
IMP(_pread) {   /* (fd, buf, n, off_t in r3 and the stack) */
    long r = pread((int)ARG(c, 0), PTR(ARG(c, 1)), ARG(c, 2), (off_t)(int64_t)ARG64(c, 3));
    if (r < 0) set_errno(errno);
    RET(c, (uint32_t)r);
}
IMP(_fsync) { RET(c, (uint32_t)fsync((int)ARG(c, 0))); }
IMP(_pipe) { int fds[2]; int r = pipe(fds); if (!r) { ST32(ARG(c, 0), (uint32_t)fds[0]); ST32(ARG(c, 0) + 4, (uint32_t)fds[1]); } RET(c, (uint32_t)r); }
IMP(_isatty) { RET(c, 0); }
IMP(_tcgetattr) { RET(c, (uint32_t)-1); }
IMP(_tcsetattr) { RET(c, (uint32_t)-1); }
IMP(_mkstemp) {
    char p[1024];
    char *t = (char *)PTR(ARG(c, 0));
    int fd = mkstemp(t);   /* fills the X's in place, in guest memory */
    (void)p;
    if (fd < 0) set_errno(errno);
    RET(c, (uint32_t)fd);
}
IMP(_fseeko) { FILE *f = host_file(ARG(c, 0)); RET(c, f ? (uint32_t)fseeko(f, (off_t)(int64_t)ARG64(c, 1), (int)ARG(c, 3)) : (uint32_t)-1); }
IMP(_ftello) { FILE *f = host_file(ARG(c, 0)); RET64(c, f ? (uint64_t)(int64_t)ftello(f) : (uint64_t)-1); }
IMP(_setvbuf) { RET(c, 0); }
IMP(_putc) { uint32_t g = ARG(c, 1); FILE *f = host_file(g); char ch = (char)ARG(c, 0); if (g == guest_stdout || g == guest_stderr) { char s[2] = {ch, 0}; out_console(s); } else if (f) fputc(ch, f); RET(c, ARG(c, 0) & 0xff); }
IMP(_putchar) { char s[2] = {(char)ARG(c, 0), 0}; out_console(s); RET(c, ARG(c, 0) & 0xff); }

/* the process */
IMP(_getuid) { RET(c, 501); }
IMP(_geteuid) { RET(c, 501); }
IMP(_getegid) { RET(c, 501); }
IMP(_getprogname) { static uint32_t g; if (!g) { g = gmalloc(8); strcpy((char *)M + g, "game"); } RET(c, g); }
IMP(_getpwuid) { RET(c, 0); }
IMP(_alarm) { RET(c, 0); }
IMP(_raise) { rt_log("the game raised signal %u (from %08x)", ARG(c, 0), c->r[14]); RET(c, 0); }
IMP(_signal) { RET(c, 0); }
IMP(_sigaction) { if (ARG(c, 2)) memset(PTR(ARG(c, 2)), 0, 12); RET(c, 0); }
IMP(_sigaltstack) { RET(c, 0); }
IMP(_system) { RET(c, (uint32_t)-1); }
IMP(_syscall) { set_errno(ENOSYS); RET(c, (uint32_t)-1); }
IMP(_sysctl) {   /* (int *mib, namelen, void *old, size_t *oldlen, new, newlen) */
    uint32_t mib = ARG(c, 0), n = ARG(c, 1), old = ARG(c, 2), lenp = ARG(c, 3);
    uint32_t m0 = n > 0 ? LD32(mib) : 0, m1 = n > 1 ? LD32(mib + 4) : 0;
    uint32_t have = lenp ? LD32(lenp) : 0;
    if (m0 == 4 && m1 == 17 && n >= 6 && LD32(mib + 16) == 3) {   /* CTL_NET, PF_ROUTE, NET_RT_IFLIST: one interface */
        /* an if_msghdr (112 bytes) and its link address: en0 with the address iOS 7 and later give every app */
        const uint32_t size = 132;
        if (old) {
            if (have < size) { set_errno(ENOMEM); RET(c, (uint32_t)-1); return; }
            uint8_t *m = (uint8_t *)PTR(old);
            memset(m, 0, size);
            m[0] = size; m[2] = 5; m[3] = 0xe;                    /* msglen, RTM_VERSION, RTM_IFINFO */
            ST32(old + 4, 0x10);                                  /* RTA_IFP */
            m[12] = (uint8_t)(n >= 6 ? LD32(mib + 20) : 2);       /* ifm_index */
            uint8_t *d = m + 112;
            d[0] = 20; d[1] = 18; d[2] = m[12]; d[4] = 6; d[5] = 3; d[6] = 6;   /* AF_LINK, IFT_ETHER, "en0", 6 bytes */
            memcpy(d + 8, "en0", 3);
            static const uint8_t mac[6] = {0x02, 0, 0, 0, 0, 0};
            memcpy(d + 11, mac, 6);
        }
        if (lenp) ST32(lenp, size);
        RET(c, 0); return;
    }
    if (m0 == 1 && m1 == 14) {           /* CTL_KERN, KERN_PROC: this process, not being traced */
        if (old && have) memset(PTR(old), 0, have);
        if (lenp) ST32(lenp, old ? have : 492);
        RET(c, 0); return;
    }
    if (m0 == 6) {                        /* CTL_HW */
        uint32_t v = 0; const char *str = NULL;
        switch (m1) {
        case 3: case 25: v = 4; break;                    /* HW_NCPU, HW_AVAILCPU */
        case 5: case 24: v = 0x40000000; break;           /* HW_PHYSMEM / HW_MEMSIZE: 1 GB */
        case 7: v = 4096; break;                          /* HW_PAGESIZE */
        case 1: str = game_is_armv7() ? "iPhone5,2" : "iPad4,1"; break;   /* HW_MACHINE */
        case 2: str = game_is_armv7() ? "N42AP" : "J71AP"; break;         /* HW_MODEL */
        default: break;
        }
        if (str) { if (old) store_str(old, have, str); if (lenp) ST32(lenp, (uint32_t)strlen(str) + 1); RET(c, 0); return; }
        if (m1 == 24 && have >= 8) { if (old) { ST32(old, v); ST32(old + 4, 0); } if (lenp) ST32(lenp, 8); RET(c, 0); return; }
        if (old && have >= 4) ST32(old, v);
        if (lenp) ST32(lenp, 4);
        RET(c, 0); return;
    }
    set_errno(ENOENT); RET(c, (uint32_t)-1);
}
IMP(_times) { if (ARG(c, 0)) memset(PTR(ARG(c, 0)), 0, 16); struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); RET(c, (uint32_t)(ts.tv_sec * 100 + ts.tv_nsec / 10000000)); }
IMP(_setlocale) { static uint32_t g; if (!g) { g = gmalloc(4); strcpy((char *)M + g, "C"); } RET(c, g); }
IMP(___stack_chk_fail) { rt_fatal(c, "stack protector: the game's stack was overwritten (called from %08x)", c->r[14]); }

/* time: Darwin's struct tm is 9 ints, tm_gmtoff and tm_zone (44 bytes); time_t is 32-bit */
static void tm_from_guest(uint32_t g, struct tm *t) {
    memset(t, 0, sizeof *t);
    int *v[9] = {&t->tm_sec, &t->tm_min, &t->tm_hour, &t->tm_mday, &t->tm_mon, &t->tm_year, &t->tm_wday, &t->tm_yday, &t->tm_isdst};
    for (int i = 0; i < 9; i++) *v[i] = (int)LD32(g + 4 * i);
    t->tm_gmtoff = (int32_t)LD32(g + 36);
}
static void tm_to_guest(uint32_t g, const struct tm *t) {
    int v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
    for (int i = 0; i < 9; i++) ST32(g + 4 * i, (uint32_t)v[i]);
    ST32(g + 36, (uint32_t)t->tm_gmtoff); ST32(g + 40, 0);
}
IMP(_gmtime_r) { time_t t = (time_t)(int32_t)LD32(ARG(c, 0)); struct tm tm; gmtime_r(&t, &tm); tm_to_guest(ARG(c, 1), &tm); RET(c, ARG(c, 1)); }
IMP(_difftime) { RETD(c, (double)(int32_t)ARG(c, 0) - (double)(int32_t)ARG(c, 1)); }
IMP(_strftime) {
    struct tm tm; tm_from_guest(ARG(c, 3), &tm);
    char buf[1024]; size_t n = strftime(buf, sizeof buf, STR(ARG(c, 2)), &tm);
    uint32_t max = ARG(c, 1);
    if (n >= max) { RET(c, 0); return; }
    memcpy(PTR(ARG(c, 0)), buf, n + 1); RET(c, (uint32_t)n);
}
char *strptime(const char *s, const char *format, struct tm *tm);
IMP(_strptime) {
    struct tm tm; tm_from_guest(ARG(c, 2), &tm);
    const char *s = STR(ARG(c, 0)); const char *e = strptime(s, STR(ARG(c, 1)), &tm);
    if (!e) { RET(c, 0); return; }
    tm_to_guest(ARG(c, 2), &tm); RET(c, ARG(c, 0) + (uint32_t)(e - s));
}
IMP(_clock_get_time) {   /* (clock_serv_t, mach_timespec_t *) */
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ST32(ARG(c, 1), (uint32_t)ts.tv_sec); ST32(ARG(c, 1) + 4, (uint32_t)ts.tv_nsec); RET(c, 0);
}
IMP(_host_get_clock_service) { if (ARG(c, 2)) ST32(ARG(c, 2), 0x3001); RET(c, 0); }

/* dynamic loading: there is nothing else to load */
IMP(_dlopen) { RET(c, ARG(c, 0) ? 0 : 0x1000); }
/* dlsym: a game's optional libraries (SQLite for an SDK's cache, say) aren't here. Rather than a null the
 * caller may not check, it gets a function that fails: SQLite's return SQLITE_ERROR, others 0. */
static void dl_fail_sqlite(CPU *c) { c->r[0] = 1; c->r[1] = 0; }
static void dl_fail(CPU *c) { c->r[0] = 0; c->r[1] = 0; }
IMP(_dlsym) {
    const char *n = ARG(c, 1) ? STR(ARG(c, 1)) : "(null)";
    rt_log("[dl] dlsym(%s): not here; a stand-in that fails", n);
    RET(c, native_address(!strncmp(n, "sqlite3_", 8) ? dl_fail_sqlite : dl_fail, n));
}
IMP(_dlclose) { RET(c, 0); }
IMP(_dladdr) { RET(c, 0); }
IMP(__dyld_image_count) { RET(c, 1); }
IMP(__dyld_get_image_name) { static uint32_t g; if (!g) { g = gmalloc(1100); snprintf((char *)M + g, 1100, "%s/game", rt_bundle_path); } RET(c, ARG(c, 0) ? 0 : g); }
IMP(__dyld_get_image_header) {   /* the Mach-O header: the start of the segment mapped from file offset 0 (__TEXT) */
    uint32_t h = 0;
    for (unsigned i = 0; i < G->segment_count; i++) if (G->segments[i].fileoff == 0 && G->segments[i].filesize) { h = G->segments[i].vmaddr; break; }
    RET(c, ARG(c, 0) ? 0 : h);
}
IMP(__dyld_register_func_for_add_image) { }
IMP(__dyld_register_func_for_remove_image) { }
IMP(__NSGetExecutablePath) {
    char p[1100]; snprintf(p, sizeof p, "%s/game", rt_bundle_path);
    uint32_t n = LD32(ARG(c, 1));
    if (strlen(p) + 1 > n) { ST32(ARG(c, 1), (uint32_t)strlen(p) + 1); RET(c, (uint32_t)-1); return; }
    strcpy((char *)PTR(ARG(c, 0)), p); RET(c, 0);
}

/* Mach: crash reporters and memory statistics; none of it exists here, so calls fail politely (KERN_FAILURE) */
#define KERN_FAILURE 5
IMP(_mach_host_self) { RET(c, 0x2003); }
IMP(_mach_thread_self) { RET(c, 0x2005); }
IMP(_host_page_size) { if (ARG(c, 1)) ST32(ARG(c, 1), 4096); RET(c, 0); }
IMP(_host_info) { RET(c, KERN_FAILURE); }
IMP(_host_statistics) { RET(c, KERN_FAILURE); }
IMP(_task_info) { RET(c, KERN_FAILURE); }
IMP(_task_threads) { RET(c, KERN_FAILURE); }
IMP(_task_get_exception_ports) { RET(c, KERN_FAILURE); }
IMP(_task_swap_exception_ports) { RET(c, KERN_FAILURE); }
IMP(_thread_get_exception_ports) { RET(c, KERN_FAILURE); }
IMP(_thread_swap_exception_ports) { RET(c, KERN_FAILURE); }
IMP(_thread_get_state) { RET(c, KERN_FAILURE); }
IMP(_thread_info) { RET(c, KERN_FAILURE); }
IMP(_thread_policy_get) { RET(c, KERN_FAILURE); }
IMP(_thread_policy_set) { RET(c, 0); }
IMP(_thread_resume) { RET(c, KERN_FAILURE); }
IMP(_thread_suspend) { RET(c, KERN_FAILURE); }
IMP(_exception_raise) { RET(c, KERN_FAILURE); }
IMP(_exception_raise_state) { RET(c, KERN_FAILURE); }
IMP(_exception_raise_state_identity) { RET(c, KERN_FAILURE); }
IMP(_mach_port_allocate) { RET(c, KERN_FAILURE); }
IMP(_mach_port_deallocate) { RET(c, 0); }
IMP(_mach_port_insert_right) { RET(c, KERN_FAILURE); }
IMP(_mach_port_mod_refs) { RET(c, 0); }
IMP(_mach_port_move_member) { RET(c, KERN_FAILURE); }
IMP(_mach_port_request_notification) { RET(c, KERN_FAILURE); }
IMP(_mach_msg) { RET(c, 0x10000003); }   /* MACH_SEND_INVALID_DEST */
IMP(_mach_make_memory_entry_64) { RET(c, KERN_FAILURE); }
IMP(_vm_map) { RET(c, KERN_FAILURE); }
IMP(_vm_read_overwrite) { RET(c, KERN_FAILURE); }
IMP(_vm_protect) { RET(c, 0); }
IMP(_vm_allocate) {   /* (task, vm_address_t *addr, size, flags): page-aligned, zeroed */
    uint32_t size = ARG(c, 2), raw = gcalloc(1, size + 4096);
    if (!raw) { RET(c, 3); return; }   /* KERN_NO_SPACE */
    ST32(ARG(c, 1), (raw + 4095) & ~4095u); RET(c, 0);
}
IMP(_vm_deallocate) { RET(c, 0); }
/* ------------------------------------------------------------------ kqueue, kept by the runtime
 * A queue is named by the read end of a pipe (so close() frees the name); its write end wakes a waiter when
 * another thread triggers a user event. Reads and writes are watched with poll(); timers and user events are
 * kept here. Guest struct kevent (32-bit): ident, int16 filter, uint16 flags, fflags, intptr data, udata. */
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
enum { KF_READ = -1, KF_WRITE = -2, KF_TIMER = -7, KF_USER = -10 };
enum { KV_ADD = 1, KV_DELETE = 2, KV_ENABLE = 4, KV_DISABLE = 8, KV_ONESHOT = 0x10, KV_CLEAR = 0x20,
       KV_RECEIPT = 0x40, KV_DISPATCH = 0x80, KV_ERROR = 0x4000, KV_EOF = 0x8000 };
typedef struct { uint32_t ident, fflags, udata; int16_t filter; uint16_t flags; int32_t data; int on, fired; double next, period;
                 int seen, seen_eof, reported; } Knote;   /* seen*: what an EV_CLEAR read/write was last told */
typedef struct { int fd, wake; pthread_mutex_t m; Knote *n; int nn, cap; } Kq;
static Kq *kqs[64];
static pthread_mutex_t kq_lock = PTHREAD_MUTEX_INITIALIZER;
static double kq_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static Kq *kq_of(int fd) {
    pthread_mutex_lock(&kq_lock);
    Kq *q = NULL;
    for (int i = 0; i < 64; i++) if (kqs[i] && kqs[i]->fd == fd) q = kqs[i];
    pthread_mutex_unlock(&kq_lock);
    return q;
}
IMP(_kqueue) {
    int p[2];
    if (pipe(p)) { set_errno(errno); RET(c, (uint32_t)-1); return; }
    fcntl(p[0], F_SETFL, O_NONBLOCK); fcntl(p[1], F_SETFL, O_NONBLOCK);
    Kq *q = calloc(1, sizeof *q);
    q->fd = p[0]; q->wake = p[1]; pthread_mutex_init(&q->m, NULL);
    pthread_mutex_lock(&kq_lock);
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (kqs[i] && fcntl(kqs[i]->fd, F_GETFD) < 0) { close(kqs[i]->wake); free(kqs[i]->n); free(kqs[i]); kqs[i] = NULL; }  /* closed */
        if (!kqs[i] && slot < 0) slot = i;
    }
    if (slot >= 0) kqs[slot] = q;
    pthread_mutex_unlock(&kq_lock);
    if (slot < 0) { close(p[0]); close(p[1]); free(q); set_errno(EMFILE); RET(c, (uint32_t)-1); return; }
    RET(c, (uint32_t)p[0]);
}
static Knote *kq_find(Kq *q, uint32_t ident, int16_t filter) {
    for (int i = 0; i < q->nn; i++) if (q->n[i].ident == ident && q->n[i].filter == filter) return &q->n[i];
    return NULL;
}
static double kq_period(uint32_t fflags, int32_t data) {
    double v = data;
    if (fflags & 1) return v; if (fflags & 2) return v * 1e-6; if (fflags & 4) return v * 1e-9;   /* seconds, us, ns */
    return v * 1e-3;                                                                                 /* ms */
}
static void kq_out(uint32_t at, Knote *k, uint16_t flags, int32_t data, uint32_t fflags) {
    ST32(at, k->ident); M[at + 4] = (uint8_t)k->filter; M[at + 5] = (uint8_t)((uint16_t)k->filter >> 8);
    M[at + 6] = (uint8_t)flags; M[at + 7] = (uint8_t)(flags >> 8);
    ST32(at + 8, fflags); ST32(at + 12, (uint32_t)data); ST32(at + 16, k->udata);
}
IMP(_kevent) {
    int fd = (int)ARG(c, 0), nch = (int)ARG(c, 2), nev = (int)ARG(c, 4);
    uint32_t ch = ARG(c, 1), ev = ARG(c, 3), tsp = ARG(c, 5);
    Kq *q = kq_of(fd);
    if (!q) { set_errno(EBADF); RET(c, (uint32_t)-1); return; }
    int out = 0, wake = 0;
    pthread_mutex_lock(&q->m);
    for (int i = 0; i < nch; i++) {
        uint32_t a = ch + 20 * i;
        uint32_t ident = LD32(a), fflags = LD32(a + 8), udata = LD32(a + 16);
        int16_t filter = (int16_t)(M[a + 4] | M[a + 5] << 8);
        uint16_t flags = (uint16_t)(M[a + 6] | M[a + 7] << 8);
        int32_t data = (int32_t)LD32(a + 12);
        Knote *k = kq_find(q, ident, filter);
        int err = 0;
        if (flags & KV_ADD) {
            if (!k) {
                if (q->nn == q->cap) { q->cap = q->cap ? q->cap * 2 : 16; q->n = realloc(q->n, q->cap * sizeof *q->n); }
                k = &q->n[q->nn++]; memset(k, 0, sizeof *k); k->ident = ident; k->filter = filter; k->on = 1;
            }
            k->udata = udata; k->flags = flags & (KV_ONESHOT | KV_CLEAR | KV_DISPATCH);
            k->seen = 0; k->seen_eof = 0; k->reported = 0;
            if (filter == KF_TIMER) { k->fflags = fflags; k->period = kq_period(fflags, data); k->next = kq_now() + k->period; k->fired = 0; }
            else if (filter != KF_USER) k->fflags = fflags;
        } else if (!k && (flags & (KV_DELETE | KV_ENABLE | KV_DISABLE))) err = ENOENT;
        if (k && !err) {
            if (flags & KV_DELETE) { *k = q->n[--q->nn]; k = NULL; }
            else {
                if (flags & KV_ENABLE) k->on = 1;
                if (flags & KV_DISABLE) k->on = 0;
                if (filter == KF_USER) {   /* NOTE_FF* combine the low 24 bits; NOTE_TRIGGER fires */
                    uint32_t ctl = fflags & 0xc0000000u, v = fflags & 0x00ffffffu;
                    if (ctl == 0x40000000u) k->fflags &= v; else if (ctl == 0x80000000u) k->fflags |= v; else if (ctl == 0xc0000000u) k->fflags = v;
                    if (fflags & 0x01000000u) { k->fired = 1; wake = 1; }
                }
            }
        }
        if ((err || (flags & KV_RECEIPT)) && out < nev) {
            Knote t = {0}; t.ident = ident; t.filter = filter; t.udata = udata;
            kq_out(ev + 20 * out++, &t, KV_ERROR, err, 0);
        } else if (err) { pthread_mutex_unlock(&q->m); set_errno(err); RET(c, (uint32_t)-1); return; }
    }
    pthread_mutex_unlock(&q->m);
    if (wake) { char b = 1; (void)!write(q->wake, &b, 1); }
    if (out || nev <= 0) { RET(c, (uint32_t)out); return; }
    double deadline = -1;
    if (tsp) deadline = kq_now() + (double)(int32_t)LD32(tsp) + (int32_t)LD32(tsp + 4) * 1e-9;
    for (;;) {
        pthread_mutex_lock(&q->m);
        struct pollfd pf[65]; int np = 0, map[65];
        double now = kq_now(), soonest = deadline;
        for (int i = 0; i < q->nn && np < 64; i++) {
            Knote *k = &q->n[i];
            if (!k->on) continue;
            if (k->filter == KF_READ || k->filter == KF_WRITE) { pf[np].fd = (int)k->ident; pf[np].events = k->filter == KF_READ ? POLLIN : POLLOUT; pf[np].revents = 0; map[np++] = i; }
            if (k->filter == KF_TIMER && (soonest < 0 || k->next < soonest)) soonest = k->next;
        }
        if (np) poll(pf, (nfds_t)np, 0);
        int n = 0;
        for (int j = 0; j < np && n < nev; j++) {
            if (!pf[j].revents) continue;
            Knote *k = &q->n[map[j]];
            uint16_t fl = k->flags; int32_t data = 0;
            int eof = (pf[j].revents & (POLLHUP | POLLERR)) != 0;
            if (eof) fl |= KV_EOF;
            if (k->filter == KF_READ) { int avail = 0; ioctl((int)k->ident, FIONREAD, &avail); data = avail; }
            if (k->flags & KV_CLEAR) {
                /* EV_CLEAR: told once per change, not again while the same data sits unread (a GCD-style wake-up pipe
                   holding a byte made the waiting thread spin). Reads: more bytes than last told, or a new EOF.
                   Writes: the first time, then when the queue has drained since. */
                int level = data;
                if (k->filter == KF_WRITE) { int q2 = 0; if (ioctl((int)k->ident, TIOCOUTQ, &q2) < 0) q2 = 0; level = q2; }
                int fresh = k->filter == KF_READ ? (level > k->seen || (eof && !k->seen_eof)) : (!k->reported || level < k->seen || (eof && !k->seen_eof));
                if (k->filter == KF_READ && level < k->seen) k->seen = level;   /* read meanwhile */
                if (!fresh) { pf[j].revents = 0; continue; }
                k->seen = level; k->seen_eof = eof; k->reported = 1;
            }
            kq_out(ev + 20 * n++, k, fl, data, 0);
            if (k->flags & KV_DISPATCH) k->on = 0;
            if (k->flags & KV_ONESHOT) k->on = -1;
        }
        for (int i = 0; i < q->nn && n < nev; i++) {
            Knote *k = &q->n[i];
            if (k->on != 1) continue;
            if (k->filter == KF_USER && k->fired) {
                kq_out(ev + 20 * n++, k, k->flags, 0, k->fflags);
                if (k->flags & KV_CLEAR) k->fired = 0;
            } else if (k->filter == KF_TIMER && now >= k->next) {
                int32_t times = 1;
                if (k->period > 0) { times = (int32_t)((now - k->next) / k->period) + 1; k->next += times * k->period; }
                kq_out(ev + 20 * n++, k, k->flags, times, 0);
            } else continue;
            if (k->flags & KV_DISPATCH) k->on = 0;
            if (k->flags & KV_ONESHOT) k->on = -1;
        }
        char hold[65] = {0};   /* EV_CLEAR fds told already and still ready: they'd end the wait below at once */
        for (int j = 0; j < np; j++) {
            Knote *k = &q->n[map[j]];
            hold[j] = (k->flags & KV_CLEAR) && k->reported && (k->filter == KF_WRITE || k->seen > 0 || k->seen_eof);
        }
        for (int i = 0; i < q->nn; ) if (q->n[i].on == -1) q->n[i] = q->n[--q->nn]; else i++;   /* one-shots fired */
        pthread_mutex_unlock(&q->m);
        if (n) { RET(c, (uint32_t)n); return; }
        now = kq_now();
        if (deadline >= 0 && now >= deadline) { RET(c, 0); return; }
        int ms = soonest < 0 ? 100 : (int)((soonest - now) * 1000) + 1;
        if (ms > 100) ms = 100;   /* registrations made meanwhile by other threads are seen within this */
        if (ms < 0) ms = 0;
        int nw = 0, held = 0;   /* those are looked at again soon instead */
        for (int j = 0; j < np; j++) { if (hold[j]) { held = 1; continue; } pf[nw++] = pf[j]; }
        if (held && ms > 10) ms = 10;
        pf[nw].fd = q->fd; pf[nw].events = POLLIN; pf[nw].revents = 0;
        poll(pf, (nfds_t)nw + 1, ms);
        char b[64]; while (read(q->fd, b, sizeof b) > 0) {}
    }
}

/* atomics on guest memory */
static inline uint32_t *gword(uint32_t a) { return (uint32_t *)(M + a); }
IMP(_OSAtomicAnd32) { RET(c, __atomic_and_fetch(gword(ARG(c, 1)), ARG(c, 0), __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicOr32) { RET(c, __atomic_or_fetch(gword(ARG(c, 1)), ARG(c, 0), __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicOr32Orig) { RET(c, __atomic_fetch_or(gword(ARG(c, 1)), ARG(c, 0), __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicIncrement32Barrier) { RET(c, __atomic_add_fetch(gword(ARG(c, 0)), 1, __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicDecrement32Barrier) { RET(c, __atomic_sub_fetch(gword(ARG(c, 0)), 1, __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicCompareAndSwap32Barrier) { uint32_t old = ARG(c, 0); RET(c, __atomic_compare_exchange_n(gword(ARG(c, 2)), &old, ARG(c, 1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); }
IMP(_OSAtomicCompareAndSwapPtrBarrier) { uint32_t old = ARG(c, 0); RET(c, __atomic_compare_exchange_n(gword(ARG(c, 2)), &old, ARG(c, 1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); }
IMP(_OSMemoryBarrier) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
IMP(_OSSpinLockLock) { uint32_t z; do { z = 0; } while (!__atomic_compare_exchange_n(gword(ARG(c, 0)), &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) && (sched_yield(), 1)); }
IMP(_OSSpinLockUnlock) { __atomic_store_n(gword(ARG(c, 0)), 0, __ATOMIC_RELEASE); }

/* networking the game probes for but can't use here */
IMP(_getipnodebyname) { if (ARG(c, 3)) ST32(ARG(c, 3), 1); RET(c, 0); }   /* HOST_NOT_FOUND */
IMP(_freehostent) { }
IMP(_getservbyname) { RET(c, 0); }
IMP(_if_nametoindex) {   /* lo0 and en0 */
    const char *n = ARG(c, 0) ? STR(ARG(c, 0)) : "";
    RET(c, !strcmp(n, "lo0") ? 1 : !strcmp(n, "en0") ? 2 : 0);
}
IMP(_inet_pton) {
    if (ARG(c, 0) == 2) { struct in_addr a; int r = inet_pton(AF_INET, STR(ARG(c, 1)), &a); if (r == 1) memcpy(PTR(ARG(c, 2)), &a, 4); RET(c, (uint32_t)r); return; }
    RET(c, 0);
}
IMP(_recvmsg) { set_errno(ENOTCONN); RET(c, (uint32_t)-1); }
IMP(_sendmsg) { set_errno(ENOTCONN); RET(c, (uint32_t)-1); }

/* setjmp-style jumps aren't supported by recompiled code (see _setjmp above) */
IMP(_sigsetjmp) { RET(c, 0); }
IMP(_siglongjmp) { rt_fatal(c, "siglongjmp (from %08x) is not supported yet", c->r[14]); }

/* C++ exceptions: throwing is reported (with the type) rather than unwound */
IMP(___cxa_allocate_exception) { RET(c, gcalloc(1, ARG(c, 0) + 128) + 128); }
IMP(___cxa_free_exception) { }
IMP(___cxa_throw) {
    uint32_t ti = ARG(c, 1);
    const char *name = ti ? STR(LD32(ti + 4)) : "?";
    rt_fatal(c, "the game threw a C++ exception of type %s (from %08x)", name, c->r[14]);
}
IMP(___cxa_rethrow) { rt_fatal(c, "the game rethrew a C++ exception (from %08x)", c->r[14]); }
IMP(___cxa_begin_catch) { RET(c, ARG(c, 0)); }
IMP(___cxa_end_catch) { }
IMP(___objc_personality_v0) { rt_fatal(c, "Objective-C exception handling is not supported (from %08x)", c->r[14]); }
