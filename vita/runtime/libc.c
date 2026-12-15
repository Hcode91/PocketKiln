#define _GNU_SOURCE
/* PocketKiln - the PS Vita runtime: the C library (SceLibc, a Dinkumware C library), libm (SceLibm), the
 * C++ support functions (SceLibstdcxx) and the imported variables. wchar_t is 16 bits on the Vita. */
#include "vrt.h"
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <stdarg.h>
#include <unistd.h>

/* ------------------------------------------------------------------ guest varargs
 * The variadic arguments of a guest call: r0-r3 then the stack, a 64-bit value 8-byte aligned (AAPCS, also
 * for doubles: variadic calls don't use the VFP registers). From a va_list they're just memory. */
typedef struct { CPU *c; int slot; uint32_t mem; } VaReader;
static VaReader va_regs(CPU *c, int first) { VaReader v = {c, first, 0}; return v; }
static VaReader va_mem(uint32_t ap) { VaReader v = {NULL, 0, ap}; return v; }
static uint32_t va_u32(VaReader *v) {
    if (!v->c) { uint32_t x = LD32(v->mem); v->mem += 4; return x; }
    return ARG(v->c, v->slot++);
}
static uint64_t va_u64(VaReader *v) {
    if (!v->c) { v->mem = (v->mem + 7) & ~7u; uint64_t x = LD32(v->mem) | (uint64_t)LD32(v->mem + 4) << 32; v->mem += 8; return x; }
    if (v->slot & 1) v->slot++;
    uint64_t x = ARG(v->c, v->slot) | (uint64_t)ARG(v->c, v->slot + 1) << 32;
    v->slot += 2;
    return x;
}

static size_t wlen16(uint32_t s) { size_t n = 0; while (LD16(s + 2 * n)) n++; return n; }

/* a printf-style formatter over guest arguments; wide == 1: the format and %s are UTF-16, output wide too.
   Writes at most cap-1 characters (UTF-8 bytes or UTF-16 units) and returns the full length. */
typedef struct { char *buf; size_t len, cap; } Out;
static void out_c(Out *o, char ch) { if (o->len + 1 < o->cap) o->buf[o->len] = ch; o->len++; }
static void out_s(Out *o, const char *s, size_t n) { for (size_t i = 0; i < n; i++) out_c(o, s[i]); }

static void utf16_to_utf8(uint32_t s, int maxlen, Out *o) {
    for (int i = 0; maxlen < 0 || i < maxlen; i++) {
        uint32_t u = LD16(s + 2 * i);
        if (!u) break;
        if (u >= 0xd800 && u < 0xdc00) { uint32_t lo = LD16(s + 2 * i + 2); if (lo >= 0xdc00 && lo < 0xe000) { u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00); i++; } }
        char b[4]; int n;
        if (u < 0x80) { b[0] = (char)u; n = 1; }
        else if (u < 0x800) { b[0] = (char)(0xc0 | u >> 6); b[1] = (char)(0x80 | (u & 63)); n = 2; }
        else if (u < 0x10000) { b[0] = (char)(0xe0 | u >> 12); b[1] = (char)(0x80 | ((u >> 6) & 63)); b[2] = (char)(0x80 | (u & 63)); n = 3; }
        else { b[0] = (char)(0xf0 | u >> 18); b[1] = (char)(0x80 | ((u >> 12) & 63)); b[2] = (char)(0x80 | ((u >> 6) & 63)); b[3] = (char)(0x80 | (u & 63)); n = 4; }
        out_s(o, b, n);
    }
}

static size_t vformat(Out *o, uint32_t fmt, int wide_fmt, VaReader *va) {
    size_t i = 0;
    for (;;) {
        uint32_t ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i];
        if (!ch) break;
        i++;
        if (ch != '%') {
            if (wide_fmt && ch >= 0x80) { Out t = *o; (void)t; utf16_to_utf8(fmt + 2 * (i - 1), 1, o); }
            else out_c(o, (char)ch);
            continue;
        }
        char spec[32]; int sl = 0; spec[sl++] = '%';
        int lmod = 0;   /* 1 l, 2 ll, 3 h, 4 hh, 5 z/j/t, 6 L */
        int prec = -1, have_prec = 0;
        for (;;) {
            ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i];
            if (!ch) break;
            if (strchr("-+ #0", (int)ch)) { if (sl < 20) spec[sl++] = (char)ch; i++; continue; }
            break;
        }
        /* width */
        if (ch == '*') { int w = (int)va_u32(va); sl += snprintf(spec + sl, sizeof spec - sl, "%d", w); i++; }
        else while (ch >= '0' && ch <= '9') { if (sl < 26) spec[sl++] = (char)ch; i++; ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i]; }
        ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i];
        if (ch == '.') {
            have_prec = 1; i++; ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i];
            if (ch == '*') { prec = (int)va_u32(va); i++; }
            else { prec = 0; while (ch >= '0' && ch <= '9') { prec = prec * 10 + (int)(ch - '0'); i++; ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i]; } }
            if (prec >= 0) sl += snprintf(spec + sl, sizeof spec - sl, ".%d", prec);
        }
        for (;;) {
            ch = wide_fmt ? LD16(fmt + 2 * i) : M[fmt + i];
            if (ch == 'l') { lmod = lmod == 1 ? 2 : 1; i++; }
            else if (ch == 'h') { lmod = lmod == 3 ? 4 : 3; i++; }
            else if (ch == 'z' || ch == 'j' || ch == 't') { lmod = ch == 'j' ? 2 : 5; i++; }
            else if (ch == 'L') { lmod = 6; i++; }
            else if (ch == 'q') { lmod = 2; i++; }
            else break;
        }
        if (!ch) break;
        i++;
        char tmp[512];
        switch (ch) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
            if (lmod == 2) {
                uint64_t v = va_u64(va);
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = (char)ch; spec[sl] = 0;
                int n = snprintf(tmp, sizeof tmp, spec, v); out_s(o, tmp, n < (int)sizeof tmp ? (size_t)n : sizeof tmp - 1);
            } else {
                uint32_t v = va_u32(va);
                if (lmod == 3) v = (ch == 'd' || ch == 'i') ? (uint32_t)(int16_t)v : (uint16_t)v;
                if (lmod == 4) v = (ch == 'd' || ch == 'i') ? (uint32_t)(int8_t)v : (uint8_t)v;
                if (ch == 'c' && (lmod == 1 || wide_fmt)) {   /* a wide character */
                    uint16_t w = (uint16_t)v; char b[4];
                    if (w < 0x80) { b[0] = (char)w; out_s(o, b, 1); }
                    else if (w < 0x800) { b[0] = (char)(0xc0 | w >> 6); b[1] = (char)(0x80 | (w & 63)); out_s(o, b, 2); }
                    else { b[0] = (char)(0xe0 | w >> 12); b[1] = (char)(0x80 | ((w >> 6) & 63)); b[2] = (char)(0x80 | (w & 63)); out_s(o, b, 3); }
                    break;
                }
                spec[sl++] = (char)ch; spec[sl] = 0;
                int n = (ch == 'd' || ch == 'i') ? snprintf(tmp, sizeof tmp, spec, (int)v) : snprintf(tmp, sizeof tmp, spec, v);
                out_s(o, tmp, n < (int)sizeof tmp ? (size_t)n : sizeof tmp - 1);
            }
            break;
        }
        case 'p': {
            uint32_t v = va_u32(va);
            int n = snprintf(tmp, sizeof tmp, "0x%08x", v); out_s(o, tmp, (size_t)n);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            uint64_t bits = va_u64(va); double d; memcpy(&d, &bits, 8);
            spec[sl++] = (char)ch; spec[sl] = 0;
            int n = snprintf(tmp, sizeof tmp, spec, d); out_s(o, tmp, n < (int)sizeof tmp ? (size_t)n : sizeof tmp - 1);
            break;
        }
        case 's': case 'S': {
            uint32_t s = va_u32(va);
            int wide_arg = ch == 'S' || lmod == 1 || (wide_fmt && lmod != 3);
            Out t = {tmp, 0, sizeof tmp};
            if (!s) out_s(&t, "(null)", 6);
            else if (wide_arg) utf16_to_utf8(s, have_prec ? prec : -1, &t);
            else { size_t n = strlen(STR(s)); if (have_prec && (size_t)prec < n) n = (size_t)prec; out_s(&t, STR(s), n); }
            size_t n = t.len < sizeof tmp ? t.len : sizeof tmp - 1;
            tmp[n] = 0;
            /* width/flags from the spec, without the precision (already applied) */
            char sp2[32]; int k = 0;
            for (int j = 0; j < sl && spec[j] != '.'; j++) sp2[k++] = spec[j];
            sp2[k++] = 's'; sp2[k] = 0;
            char tmp2[600]; int m = snprintf(tmp2, sizeof tmp2, sp2, tmp);
            out_s(o, tmp2, m < (int)sizeof tmp2 ? (size_t)m : sizeof tmp2 - 1);
            break;
        }
        case 'n': { uint32_t p = va_u32(va); if (p) ST32(p, (uint32_t)o->len); break; }
        case '%': out_c(o, '%'); break;
        default: out_c(o, '%'); out_c(o, (char)ch); break;
        }
    }
    if (o->cap) o->buf[o->len < o->cap ? o->len : o->cap - 1] = 0;
    return o->len;
}

/* formats into a host buffer (UTF-8) */
static char *format_host(uint32_t fmt, int wide, VaReader *va, size_t *len) {
    size_t cap = 1024;
    for (;;) {
        char *b = malloc(cap);
        VaReader save = *va;
        Out o = {b, 0, cap};
        size_t n = vformat(&o, fmt, wide, va);
        if (n < cap) { *len = n; return b; }
        free(b); cap = n + 1; *va = save;
    }
}
/* writes UTF-8 into a guest narrow buffer (cap includes the terminator) */
static uint32_t put_narrow(uint32_t dst, uint32_t cap, const char *s, size_t n) {
    if (cap) { size_t k = n < cap ? n : cap - 1; memcpy(M + dst, s, k); M[dst + k] = 0; }
    return (uint32_t)n;
}
/* writes UTF-8 as UTF-16 into a guest wide buffer (cap in characters) */
static uint32_t put_wide(uint32_t dst, uint32_t cap, const char *s, size_t n) {
    uint32_t k = 0;
    for (size_t i = 0; i < n;) {
        uint32_t u = (uint8_t)s[i];
        int extra = u >= 0xf0 ? 3 : u >= 0xe0 ? 2 : u >= 0xc0 ? 1 : 0;
        u &= extra == 3 ? 7 : extra == 2 ? 15 : extra == 1 ? 31 : 127;
        for (int e = 0; e < extra && i + 1 + e < n; e++) u = (u << 6) | ((uint8_t)s[i + 1 + e] & 63);
        i += 1 + extra;
        if (u >= 0x10000) {
            u -= 0x10000;
            if (k + 1 < cap) ST16(dst + 2 * k, 0xd800 + (u >> 10)); k++;
            if (k + 1 < cap) ST16(dst + 2 * k, 0xdc00 + (u & 0x3ff)); k++;
        } else { if (k + 1 < cap) ST16(dst + 2 * k, u); k++; }
    }
    if (cap) ST16(dst + 2 * (k < cap ? k : cap - 1), 0);
    return k;
}

static void guest_print(const char *s, size_t n) {
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    rt_log("[game] %.*s", (int)n, s);
}

HLE(printf) { VaReader v = va_regs(c, 1); size_t n; char *s = format_host(ARG(c, 0), 0, &v, &n); guest_print(s, n); free(s); RET(c, (uint32_t)n); }
HLE(sceClibPrintf) { VaReader v = va_regs(c, 1); size_t n; char *s = format_host(ARG(c, 0), 0, &v, &n); guest_print(s, n); free(s); RET(c, (uint32_t)n); }
HLE(fprintf) { VaReader v = va_regs(c, 2); size_t n; char *s = format_host(ARG(c, 1), 0, &v, &n); guest_print(s, n); free(s); RET(c, (uint32_t)n); }
HLE(vprintf) { VaReader v = va_mem(ARG(c, 1)); size_t n; char *s = format_host(ARG(c, 0), 0, &v, &n); guest_print(s, n); free(s); RET(c, (uint32_t)n); }
HLE(sprintf) { VaReader v = va_regs(c, 2); size_t n; char *s = format_host(ARG(c, 1), 0, &v, &n); if (getenv("VITA_FMT_LOG")) rt_log("[fmt] %s   <- r1 %08x r2 %08x r3 %08x sp0 %08x lr %08x", s, c->r[1], c->r[2], c->r[3], LD32(c->r[13]), c->r[14]); put_narrow(ARG(c, 0), (uint32_t)n + 1, s, n); free(s); RET(c, (uint32_t)n); }
HLE(vsprintf) { VaReader v = va_mem(ARG(c, 2)); size_t n; char *s = format_host(ARG(c, 1), 0, &v, &n); put_narrow(ARG(c, 0), (uint32_t)n + 1, s, n); free(s); RET(c, (uint32_t)n); }
HLE(snprintf) { VaReader v = va_regs(c, 3); size_t n; char *s = format_host(ARG(c, 2), 0, &v, &n); if (getenv("VITA_FMT_LOG")) rt_log("[fmt] %s   <- r1 %08x r2 %08x r3 %08x sp0 %08x lr %08x", s, c->r[1], c->r[2], c->r[3], LD32(c->r[13]), c->r[14]); put_narrow(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, (uint32_t)n); }
HLE(vsnprintf) { VaReader v = va_mem(ARG(c, 3)); size_t n; char *s = format_host(ARG(c, 2), 0, &v, &n); if (getenv("VITA_FMT_LOG")) rt_log("[fmt] %s   <- r1 %08x r2 %08x r3 %08x sp0 %08x lr %08x", s, c->r[1], c->r[2], c->r[3], LD32(c->r[13]), c->r[14]); put_narrow(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, (uint32_t)n); }
/* the _s versions: (buffer, size, format, ...); -1 if it didn't fit */
HLE(sprintf_s) { VaReader v = va_regs(c, 3); size_t n; char *s = format_host(ARG(c, 2), 0, &v, &n); put_narrow(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, n < ARG(c, 1) ? (uint32_t)n : 0xffffffffu); }
HLE(snprintf_s) {   /* (buffer, size, count, format, ...) */
    VaReader v = va_regs(c, 4); size_t n; char *s = format_host(ARG(c, 3), 0, &v, &n);
    uint32_t cap = ARG(c, 1), cnt = ARG(c, 2);
    if (cnt + 1 < cap) cap = cnt + 1;
    put_narrow(ARG(c, 0), cap, s, n); free(s); RET(c, n < cap ? (uint32_t)n : 0xffffffffu);
}
HLE(swprintf_s) { VaReader v = va_regs(c, 3); size_t n; char *s = format_host(ARG(c, 2), 1, &v, &n); uint32_t k = put_wide(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, k < ARG(c, 1) ? k : 0xffffffffu); }
HLE(swprintf) { VaReader v = va_regs(c, 3); size_t n; char *s = format_host(ARG(c, 2), 1, &v, &n); uint32_t k = put_wide(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, k < ARG(c, 1) ? k : 0xffffffffu); }
HLE(vswprintf) { VaReader v = va_mem(ARG(c, 3)); size_t n; char *s = format_host(ARG(c, 2), 1, &v, &n); uint32_t k = put_wide(ARG(c, 0), ARG(c, 1), s, n); free(s); RET(c, k < ARG(c, 1) ? k : 0xffffffffu); }
HLE(puts) { guest_print(STR(ARG(c, 0)), strlen(STR(ARG(c, 0)))); RET(c, 0); }

/* ------------------------------------------------------------------ memory and strings */
HLE(malloc) { RET(c, gmalloc(ARG(c, 0))); }
HLE(free) { gfree(ARG(c, 0)); }
HLE(calloc) { RET(c, gcalloc(ARG(c, 0), ARG(c, 1))); }
HLE(realloc) { RET(c, grealloc(ARG(c, 0), ARG(c, 1))); }
HLE(memalign) { RET(c, gmemalign(ARG(c, 0), ARG(c, 1))); }
HLE(malloc_usable_size) { RET(c, gsize(ARG(c, 0))); }
HLE(memcpy) { memmove(M + ARG(c, 0), M + ARG(c, 1), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE_ALIAS(memmove, memcpy)
HLE(memset) { memset(M + ARG(c, 0), (int)ARG(c, 1), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE(sceClibMemset) { memset(M + ARG(c, 0), (int)ARG(c, 1), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE(sceClibMemcpy) { memmove(M + ARG(c, 0), M + ARG(c, 1), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE(memcmp) { RET(c, (uint32_t)memcmp(M + ARG(c, 0), M + ARG(c, 1), ARG(c, 2))); }
HLE(memchr) { const void *p = memchr(M + ARG(c, 0), (int)ARG(c, 1), ARG(c, 2)); RET(c, p ? GADDR(p) : 0); }
HLE(strlen) { RET(c, (uint32_t)strlen(STR(ARG(c, 0)))); }
HLE(strnlen) { RET(c, (uint32_t)strnlen(STR(ARG(c, 0)), ARG(c, 1))); }
HLE(strcmp) { RET(c, (uint32_t)strcmp(STR(ARG(c, 0)), STR(ARG(c, 1)))); }
HLE(strncmp) { RET(c, (uint32_t)strncmp(STR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2))); }
HLE(strcasecmp) { RET(c, (uint32_t)strcasecmp(STR(ARG(c, 0)), STR(ARG(c, 1)))); }
HLE(strncasecmp) { RET(c, (uint32_t)strncasecmp(STR(ARG(c, 0)), STR(ARG(c, 1)), ARG(c, 2))); }
HLE(strcpy) { strcpy((char *)M + ARG(c, 0), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
HLE(strncpy) { strncpy((char *)M + ARG(c, 0), STR(ARG(c, 1)), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE(strcat) { strcat((char *)M + ARG(c, 0), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
HLE(strncat) { strncat((char *)M + ARG(c, 0), STR(ARG(c, 1)), ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE(strstr) { const char *p = strstr(STR(ARG(c, 0)), STR(ARG(c, 1))); RET(c, p ? GADDR(p) : 0); }
HLE(strchr) { const char *p = strchr(STR(ARG(c, 0)), (int)ARG(c, 1)); RET(c, p ? GADDR(p) : 0); }
HLE(strrchr) { const char *p = strrchr(STR(ARG(c, 0)), (int)ARG(c, 1)); RET(c, p ? GADDR(p) : 0); }
HLE(strtol) { char *e; long v = strtol(STR(ARG(c, 0)), &e, (int)ARG(c, 2)); if (ARG(c, 1)) ST32(ARG(c, 1), GADDR(e)); RET(c, (uint32_t)(int32_t)v); }
HLE(strtoul) { char *e; unsigned long v = strtoul(STR(ARG(c, 0)), &e, (int)ARG(c, 2)); if (ARG(c, 1)) ST32(ARG(c, 1), GADDR(e)); RET(c, (uint32_t)v); }
HLE(atoi) { RET(c, (uint32_t)atoi(STR(ARG(c, 0)))); }
HLE(atof) { RETD(c, atof(STR(ARG(c, 0)))); }
HLE(strtod) { char *e; double v = strtod(STR(ARG(c, 0)), &e); if (ARG(c, 1)) ST32(ARG(c, 1), GADDR(e)); RETD(c, v); }
HLE(strtof) { char *e; float v = strtof(STR(ARG(c, 0)), &e); if (ARG(c, 1)) ST32(ARG(c, 1), GADDR(e)); RETF(c, v); }
/* strcpy_s(dst, size, src): 0 or an errno value */
HLE(strcpy_s) {
    uint32_t d = ARG(c, 0), n = ARG(c, 1); const char *s = STR(ARG(c, 2));
    if (!d || !n) { RET(c, 22); return; }
    if (!s) { M[d] = 0; RET(c, 22); return; }
    size_t l = strlen(s);
    if (l >= n) { M[d] = 0; RET(c, 34); return; }
    memcpy(M + d, s, l + 1); RET(c, 0);
}
HLE(strcat_s) {
    uint32_t d = ARG(c, 0), n = ARG(c, 1); const char *s = STR(ARG(c, 2));
    size_t dl = strnlen(STR(d), n), l = strlen(s);
    if (dl + l >= n) { RET(c, 34); return; }
    memcpy(M + d + dl, s, l + 1); RET(c, 0);
}
HLE(strncpy_s) {   /* (dst, size, src, count) */
    uint32_t d = ARG(c, 0), n = ARG(c, 1); const char *s = STR(ARG(c, 2)); uint32_t cnt = ARG(c, 3);
    size_t l = strnlen(s, cnt);
    if (l >= n) { if (n) M[d] = 0; RET(c, 34); return; }
    memcpy(M + d, s, l); M[d + l] = 0; RET(c, 0);
}

/* wide strings (UTF-16) */
HLE(wcslen) { RET(c, (uint32_t)wlen16(ARG(c, 0))); }
HLE(wcsnlen_s) { uint32_t s = ARG(c, 0), n = ARG(c, 1), k = 0; if (!s) { RET(c, 0); return; } while (k < n && LD16(s + 2 * k)) k++; RET(c, k); }
HLE(wcscmp) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1);
    for (;; a += 2, b += 2) { uint32_t x = LD16(a), y = LD16(b); if (x != y || !x) { RET(c, (uint32_t)((int)x - (int)y)); return; } }
}
HLE(wcsncmp) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1), n = ARG(c, 2);
    for (uint32_t k = 0; k < n; k++, a += 2, b += 2) { uint32_t x = LD16(a), y = LD16(b); if (x != y || !x) { RET(c, (uint32_t)((int)x - (int)y)); return; } }
    RET(c, 0);
}
HLE(wcscpy_s) {
    uint32_t d = ARG(c, 0), n = ARG(c, 1), s = ARG(c, 2);
    size_t l = wlen16(s);
    if (!d || !n) { RET(c, 22); return; }
    if (l >= n) { ST16(d, 0); RET(c, 34); return; }
    memmove(M + d, M + s, 2 * (l + 1)); RET(c, 0);
}
HLE(wcscat_s) {
    uint32_t d = ARG(c, 0), n = ARG(c, 1), s = ARG(c, 2);
    size_t dl = wlen16(d), l = wlen16(s);
    if (dl + l >= n) { RET(c, 34); return; }
    memmove(M + d + 2 * dl, M + s, 2 * (l + 1)); RET(c, 0);
}
HLE(wcsncpy) {
    uint32_t d = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), k = 0;
    for (; k < n && LD16(s + 2 * k); k++) ST16(d + 2 * k, LD16(s + 2 * k));
    for (; k < n; k++) ST16(d + 2 * k, 0);
    RET(c, d);
}
HLE(wcsncpy_s) {   /* (dst, size, src, count) */
    uint32_t d = ARG(c, 0), n = ARG(c, 1), s = ARG(c, 2), cnt = ARG(c, 3), k = 0;
    while (k < cnt && LD16(s + 2 * k)) k++;
    if (k >= n) { if (n) ST16(d, 0); RET(c, 34); return; }
    memmove(M + d, M + s, 2 * k); ST16(d + 2 * k, 0); RET(c, 0);
}
HLE(wcsstr) {
    uint32_t h = ARG(c, 0), nd = ARG(c, 1);
    size_t nl = wlen16(nd);
    if (!nl) { RET(c, h); return; }
    for (; LD16(h); h += 2) if (!memcmp(M + h, M + nd, 2 * nl)) { RET(c, h); return; }
    RET(c, 0);
}
/* wcstok_s(s1, &s1max, delimiters, &ptr): C11 (Annex K), as SceLibc has it. *ptr is where the next call goes on
   from: past the token's end, or the string's terminating null when nothing is left (never NULL). */
HLE(wcstok_s) {
    uint32_t s = ARG(c, 0), pmax = ARG(c, 1), delim = ARG(c, 2), ptr = ARG(c, 3);
    if (!pmax || !delim || !ptr) { RET(c, 0); return; }
    if (!s) s = LD32(ptr);
    if (!s) { RET(c, 0); return; }
    uint32_t max = LD32(pmax);
    size_t dl = wlen16(delim);
    #define ISDELIM(ch) ({ int f_ = 0; for (size_t q_ = 0; q_ < dl; q_++) if (LD16(delim + 2 * q_) == (ch)) f_ = 1; f_; })
    while (max && LD16(s) && ISDELIM(LD16(s))) { s += 2; max--; }
    if (!max || !LD16(s)) { ST32(ptr, s); ST32(pmax, max); RET(c, 0); return; }
    uint32_t start = s;
    while (max && LD16(s) && !ISDELIM(LD16(s))) { s += 2; max--; }
    if (max && LD16(s)) { ST16(s, 0); s += 2; max--; }
    ST32(ptr, s); ST32(pmax, max);
    #undef ISDELIM
    RET(c, start);
}
HLE(wcstol) {
    uint32_t s = ARG(c, 0); char b[64]; int k = 0;
    while (k < 63 && LD16(s + 2 * k) && LD16(s + 2 * k) < 128) { b[k] = (char)LD16(s + 2 * k); k++; }
    b[k] = 0; char *e; long v = strtol(b, &e, (int)ARG(c, 2));
    if (ARG(c, 1)) ST32(ARG(c, 1), s + 2 * (uint32_t)(e - b));
    RET(c, (uint32_t)(int32_t)v);
}
HLE(wmemcpy) { memmove(M + ARG(c, 0), M + ARG(c, 1), 2 * ARG(c, 2)); RET(c, ARG(c, 0)); }
HLE_ALIAS(wmemmove, wmemcpy)
/* Dinkumware internals: _Stoul(str, endptr, base), _WStoul for UTF-16, _Towctrans(ch, desc) */
HLE(_Stoul) { char *e; unsigned long v = strtoul(STR(ARG(c, 0)), &e, (int)ARG(c, 2)); if (ARG(c, 1)) ST32(ARG(c, 1), GADDR(e)); RET(c, (uint32_t)v); }
HLE(_WStoul) {
    uint32_t s = ARG(c, 0); char b[64]; int k = 0;
    while (k < 63 && LD16(s + 2 * k) && LD16(s + 2 * k) < 128) { b[k] = (char)LD16(s + 2 * k); k++; }
    b[k] = 0; char *e; unsigned long v = strtoul(b, &e, (int)ARG(c, 2));
    if (ARG(c, 1)) ST32(ARG(c, 1), s + 2 * (uint32_t)(e - b));
    RET(c, (uint32_t)v);
}
HLE(_Towctrans) {   /* desc 1: tolower, 2: toupper (Dinkumware's wctrans indices) */
    uint32_t ch = ARG(c, 0), d = ARG(c, 1);
    if (ch < 128) ch = d == 2 ? (uint32_t)toupper((int)ch) : d == 1 ? (uint32_t)tolower((int)ch) : ch;
    RET(c, ch);
}
HLE(abs) { int v = (int)ARG(c, 0); RET(c, (uint32_t)(v < 0 ? -v : v)); }
HLE(labs) { int v = (int)ARG(c, 0); RET(c, (uint32_t)(v < 0 ? -v : v)); }
HLE(rand) { RET(c, (uint32_t)(rand() & 0x7fffffff)); }
HLE(srand) { srand(ARG(c, 0)); }
HLE(time) { uint32_t t = (uint32_t)time(NULL); if (ARG(c, 0)) ST32(ARG(c, 0), t); RET(c, t); }
/* mktime(struct tm *): the Vita's struct tm is 9 ints, like the host's first 9 */
HLE(mktime) {
    uint32_t p = ARG(c, 0); struct tm t = {0};
    t.tm_sec = (int)LD32(p); t.tm_min = (int)LD32(p + 4); t.tm_hour = (int)LD32(p + 8); t.tm_mday = (int)LD32(p + 12);
    t.tm_mon = (int)LD32(p + 16); t.tm_year = (int)LD32(p + 20); t.tm_isdst = (int)LD32(p + 32);
    time_t r = mktime(&t);
    ST32(p + 24, (uint32_t)t.tm_wday); ST32(p + 28, (uint32_t)t.tm_yday);
    RET(c, (uint32_t)r);
}

/* qsort and bsearch call back into the game */
static __thread uint32_t sort_cmp;
static __thread CPU *sort_cpu;
static __thread uint32_t sort_a, sort_b;
static int sort_cb(const void *a, const void *b) {
    /* the elements are compared in place: qsort below sorts guest memory through a host index */
    return (int)call_guest4(sort_cpu, sort_cmp, *(const uint32_t *)a, *(const uint32_t *)b, 0, 0);
}
HLE(qsort) {
    uint32_t base = ARG(c, 0), n = ARG(c, 1), size = ARG(c, 2);
    sort_cmp = ARG(c, 3); sort_cpu = c; (void)sort_a; (void)sort_b;
    if (n < 2 || !size) return;
    /* sort an array of element addresses, then permute through a copy */
    uint32_t *idx = malloc(n * 4);
    for (uint32_t i = 0; i < n; i++) idx[i] = base + i * size;
    uint32_t saved[4] = {c->r[0], c->r[1], c->r[2], c->r[3]};
    uint32_t sp = c->r[13];
    qsort(idx, n, 4, sort_cb);
    c->r[13] = sp; (void)saved;
    uint8_t *tmp = malloc((size_t)n * size);
    for (uint32_t i = 0; i < n; i++) memcpy(tmp + (size_t)i * size, M + idx[i], size);
    memcpy(M + base, tmp, (size_t)n * size);
    free(tmp); free(idx);
}
HLE(bsearch) {
    uint32_t key = ARG(c, 0), base = ARG(c, 1), n = ARG(c, 2), size = ARG(c, 3), cmp = ARG(c, 4);
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2, el = base + mid * size;
        int r = (int)call_guest4(c, cmp, key, el, 0, 0);
        if (r == 0) { RET(c, el); return; }
        if (r < 0) hi = mid; else lo = mid + 1;
    }
    RET(c, 0);
}

/* errno: one word per thread */
static __thread uint32_t errno_word;
HLE(_sceLibcErrnoLoc) { if (!errno_word) errno_word = rtdata(4, 4); RET(c, errno_word); }

/* exit and atexit */
HLE(exit) { rt_log("the game called exit(%d)", (int)ARG(c, 0)); fflush(NULL); _exit((int)ARG(c, 0)); }
HLE(abort) { rt_fatal(c, "the game called abort()"); }
HLE(__cxa_atexit) { RET(c, 0); }
HLE(__aeabi_atexit) { RET(c, 0); }
HLE(__at_quick_exit) { RET(c, 0); }
HLE(atexit) { RET(c, 0); }
HLE(__cxa_set_dso_handle_main) { RET(c, 0); }
HLE(_sceLdTlsRegisterModuleInfo) { RET(c, 0); }
HLE(_sceLdTlsUnregisterModuleInfo) { RET(c, 0); }
/* function-local statics: guard word bit 0 = done; a lock taken while one thread constructs it */
static pthread_mutex_t guard_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t guard_cv = PTHREAD_COND_INITIALIZER;
HLE(__cxa_guard_acquire) {
    uint32_t g = ARG(c, 0);
    pthread_mutex_lock(&guard_lock);
    for (;;) {
        if (LD8(g) & 1) { pthread_mutex_unlock(&guard_lock); RET(c, 0); return; }
        if (!(LD8(g + 1))) { ST8(g + 1, 1); pthread_mutex_unlock(&guard_lock); RET(c, 1); return; }
        pthread_cond_wait(&guard_cv, &guard_lock);
    }
}
HLE(__cxa_guard_release) {
    pthread_mutex_lock(&guard_lock);
    ST8(ARG(c, 0), 1); ST8(ARG(c, 0) + 1, 0);
    pthread_cond_broadcast(&guard_cv);
    pthread_mutex_unlock(&guard_lock);
}
HLE(__cxa_guard_abort) {
    pthread_mutex_lock(&guard_lock);
    ST8(ARG(c, 0) + 1, 0);
    pthread_cond_broadcast(&guard_cv);
    pthread_mutex_unlock(&guard_lock);
}
HLE(__cxa_pure_virtual) { rt_fatal(c, "pure virtual function called"); }

/* ------------------------------------------------------------------ libm (hard-float: s0/d0 in and out) */
#define MF1(n) HLE(n) { RETF(c, n(ARGF(c, 0))); }
#define MD1(n) HLE(n) { RETD(c, n(ARGD(c, 0))); }
#define MF2(n) HLE(n) { RETF(c, n(ARGF(c, 0), ARGF(c, 1))); }
#define MD2(n) HLE(n) { RETD(c, n(ARGD(c, 0), ARGD(c, 1))); }
MF1(acosf) MF1(asinf) MF1(atanf) MF1(cosf) MF1(sinf) MF1(tanf) MF1(expf) MF1(exp2f) MF1(logf) MF1(log10f) MF1(log2f)
MF1(sqrtf) MF1(ceilf) MF1(floorf) MF1(roundf) MF1(fabsf) MF1(truncf) MF1(coshf) MF1(sinhf) MF1(tanhf)
MF2(atan2f) MF2(powf) MF2(fmodf) MF2(fminf) MF2(fmaxf) MF2(hypotf)
MD1(acos) MD1(asin) MD1(atan) MD1(cos) MD1(sin) MD1(tan) MD1(exp) MD1(log) MD1(log10) MD1(sqrt) MD1(ceil) MD1(floor)
MD1(round) MD1(fabs) MD1(trunc)
MD2(atan2) MD2(pow) MD2(fmod)
HLE(modff) { float ip; float f = modff(ARGF(c, 0), &ip); if (ARG(c, 0)) ST32(ARG(c, 0), f2u(ip)); RETF(c, f); }
HLE(modf) { double ip; double f = modf(ARGD(c, 0), &ip); if (ARG(c, 0)) memcpy(M + ARG(c, 0), &ip, 8); RETD(c, f); }
HLE(ldexpf) { RETF(c, ldexpf(ARGF(c, 0), (int)ARG(c, 0))); }
HLE(frexpf) { int e; float f = frexpf(ARGF(c, 0), &e); if (ARG(c, 0)) ST32(ARG(c, 0), (uint32_t)e); RETF(c, f); }
/* Dinkumware internals: _Sinx(x, quadrant, ...) etc. take doubles; _FSinx floats */
HLE(_Sinx) { double x = ARGD(c, 0); unsigned q = ARG(c, 0); RETD(c, (q & 1) ? cos(x) : sin(x)); }
HLE(_FSinx) { float x = ARGF(c, 0); unsigned q = ARG(c, 0); RETF(c, (q & 1) ? cosf(x) : sinf(x)); }
HLE(_Log) { double x = ARGD(c, 0); int d = (int)ARG(c, 0); RETD(c, d == 1 ? log10(x) : d == 2 ? log2(x) : log(x)); }
HLE(_FLog) { float x = ARGF(c, 0); int d = (int)ARG(c, 0); RETF(c, d == 1 ? log10f(x) : d == 2 ? log2f(x) : logf(x)); }

/* ------------------------------------------------------------------ C++ runtime (SceLibstdcxx) */
HLE(_Znwj) { RET(c, gmalloc(ARG(c, 0))); }
HLE_ALIAS(_Znaj, _Znwj)
HLE(_ZdlPv) { gfree(ARG(c, 0)); }
HLE_ALIAS(_ZdaPv, _ZdlPv)
HLE(_ZnwjRKSt9nothrow_t) { RET(c, gmalloc(ARG(c, 0))); }
HLE_ALIAS(_ZnajRKSt9nothrow_t, _ZnwjRKSt9nothrow_t)
HLE(_ZSt15set_new_handlerPFvvE) { RET(c, 0); }
HLE(_ZNKSt9type_infoeqERKS_) {   /* type_info::operator==: same name pointer, or same name */
    uint32_t a = LD32(ARG(c, 0) + 4), b = LD32(ARG(c, 1) + 4);
    RET(c, a == b || (a && b && !strcmp(STR(a), STR(b))));
}
HLE(_ZNSt9exceptionC2Ev) { RET(c, ARG(c, 0)); }
HLE(_ZNSt12out_of_rangeD1Ev) { RET(c, ARG(c, 0)); }
HLE(_ZSt13_Syserror_mapi) { RET(c, 0); }
static void cxx_throw(CPU *c, const char *what, uint32_t msg) { rt_fatal(c, "C++ exception: %s(%s)", what, msg ? STR(msg) : ""); }
HLE(_ZSt14_Xlength_errorPKc) { cxx_throw(c, "length_error", ARG(c, 0)); }
HLE(_ZSt14_Xout_of_rangePKc) { cxx_throw(c, "out_of_range", ARG(c, 0)); }
HLE(_ZSt18_Xinvalid_argumentPKc) { cxx_throw(c, "invalid_argument", ARG(c, 0)); }
HLE(_ZSt19_Xbad_function_callv) { cxx_throw(c, "bad_function_call", 0); }
HLE(_ZSt11_Xbad_allocv) { cxx_throw(c, "bad_alloc", 0); }
HLE(_Atomic_fetch_add_4) { RET(c, __atomic_fetch_add((uint32_t *)(M + ARG(c, 0)), ARG(c, 1), __ATOMIC_SEQ_CST)); }
HLE(_Atomic_fetch_sub_4) { RET(c, __atomic_fetch_sub((uint32_t *)(M + ARG(c, 0)), ARG(c, 1), __ATOMIC_SEQ_CST)); }

/* ------------------------------------------------------------------ imported variables */
static uint32_t dinkum_table(const short *src) {
    /* a 384-entry table, the pointer at entry 128 (so -128..255 index safely) */
    uint32_t t = rtdata(384 * 2, 16);
    for (int i = -128; i < 256; i++) ST16(t + 2 * (i + 128), (uint16_t)src[i < 0 ? 0 : i + 1]);
    return t + 256;
}
static void vtable_stub(CPU *c) { (void)c; }
static void exception_what(CPU *c) { RET(c, gstrdup("std::exception")); }

void vrt_vars_setup(void) {
    for (unsigned i = 0; i < VM->var_count; i++) {
        const char *imp = VM->vars[i].name;
        uint32_t a = VM->vars[i].addr;
        const char *u = strrchr(imp, '_');
        unsigned nid = u ? (unsigned)strtoul(u + 3, NULL, 16) : 0;
        if (nid == 0x3CE6109Du || nid == 0x36878958u) {      /* _Ctype, _Touptab: pointers to tables */
            short tab[257] = {0};
            for (int ch = 0; ch < 256; ch++) {
                short v = 0;
                if (nid == 0x36878958u) v = (short)(ch < 128 ? toupper(ch) : ch);
                else if (ch < 128) {
                    if (isupper(ch)) v |= 0x02; if (islower(ch)) v |= 0x10; if (isdigit(ch)) v |= 0x20;
                    if (isxdigit(ch)) v |= 0x01; if (ispunct(ch)) v |= 0x08; if (ch == ' ') v |= 0x04;
                    if (ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' || ch == '\r') v |= 0x40;
                    if (iscntrl(ch) && !(v & 0x40)) v |= 0x80;
                    if (ch == '\t') v |= 0x400;
                }
                tab[ch + 1] = v;
            }
            ST32(a, dinkum_table(tab));
        } else if (nid == 0x93B8AA67u) {                     /* __stack_chk_guard */
            ST32(a, 0x5ac0ffeeu);
        } else if (nid == 0xDDF9BB09u) {                     /* _Stderr: the FILE itself */
            memset(M + a, 0, 0x100);
        } else if (!strncmp(imp, "SceLibstdcxx_", 13)) {     /* exception class vtables */
            ST32(a, 0); ST32(a + 4, 0);
            ST32(a + 8, native_address(vtable_stub, "~exception"));
            ST32(a + 12, native_address(vtable_stub, "~exception (deleting)"));
            ST32(a + 16, native_address(exception_what, "exception::what"));
        } else {
            rt_log("note: imported variable %s has no value", imp);
        }
    }
}
