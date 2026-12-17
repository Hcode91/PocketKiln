/* The guest CPU as the recompiled code sees it. */
#pragma once
#ifdef PPN_FREESTANDING
/* the game's code is compiled on the phone with no C library headers */
typedef unsigned char uint8_t; typedef signed char int8_t;
typedef unsigned short uint16_t; typedef short int16_t;
typedef unsigned int uint32_t; typedef int int32_t;
typedef unsigned long long uint64_t; typedef long long int64_t;
typedef unsigned long size_t; typedef unsigned long uintptr_t;
#define memcpy __builtin_memcpy
#define nearbyint __builtin_nearbyint
#define fabs __builtin_fabs
#define fabsf __builtin_fabsf
#define sqrt __builtin_sqrt
#define sqrtf __builtin_sqrtf
#else
#include <stdint.h>
#include <string.h>
#include <math.h>
#endif

typedef struct CPU {
    uint32_t r[16];
    uint32_t n, z, cf, v;   /* flags, each 0 or 1 */
    uint32_t sc;            /* shifter carry-out of a register-shifted operand */
    uint32_t fpscr;
    union {   /* ARMv7: D0-D31 (Q0-Q15); S0-S31 alias D0-D15. ARMv6 games only use the first half */
        float s[64];
        double d[32];
        uint32_t sw[64];
        uint64_t dw[32];
    } f;
#ifdef CPU_EXTRA_FIELDS
    CPU_EXTRA_FIELDS    /* a runtime's own per-thread fields (the PS Vita runtime's exclusive monitor) */
#else
    uint32_t ex_addr; uint64_t ex_val;   /* the exclusive monitor (LDREX/STREX, below) */
#endif
} CPU;

typedef void (*GuestFn)(CPU *);
typedef struct { uint32_t addr; GuestFn fn; } FuncEntry;
typedef struct { uint32_t addr; int is_stub; const char *name; } ImportSlot;

/* guest memory: one flat 4 GB reservation */
extern uint8_t *M;

static inline uint32_t LD32(uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return v; }
static inline uint32_t LD16(uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return v; }
static inline uint32_t LD8(uint32_t a) { return M[a]; }
static inline void ST32(uint32_t a, uint32_t v) { memcpy(M + a, &v, 4); }
static inline void ST16(uint32_t a, uint32_t v) { uint16_t h = (uint16_t)v; memcpy(M + a, &h, 2); }
static inline void ST8(uint32_t a, uint32_t v) { M[a] = (uint8_t)v; }

#ifndef CPU_EXTRA_FIELDS
/* LDREX / STREX: an iPhone game's threads run at the same time (an iPhone 4S and later has two cores), and their
   atomic counters and locks are exclusive pairs. LDREX remembers the address and the value it read, and STREX
   succeeds only if the word still holds that value (a compare-and-swap). A plain load and store let two threads
   both take a lock or lose a reference count (Gangstar Vegas: an object freed while still in use, "a pure virtual
   function was called"). The PS Vita runtime has the same (vita/runtime/cpu.h). */
#define IOS_EXCL(bits, T)                                                                       \
static inline uint32_t LDREX##bits(CPU *c, uint32_t a) {                                       \
    T v = __atomic_load_n((T *)(M + a), __ATOMIC_SEQ_CST); c->ex_addr = a; c->ex_val = v; return v; } \
static inline uint32_t STREX##bits(CPU *c, uint32_t a, uint32_t v) {                           \
    if (c->ex_addr != a) return 1;                                                             \
    c->ex_addr = 0xffffffffu; T old = (T)c->ex_val;                                            \
    return __atomic_compare_exchange_n((T *)(M + a), &old, (T)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1; }
IOS_EXCL(8, uint8_t)
IOS_EXCL(16, uint16_t)
IOS_EXCL(32, uint32_t)
static inline uint64_t LDREX64(CPU *c, uint32_t a) {
    uint64_t v = __atomic_load_n((uint64_t *)(M + a), __ATOMIC_SEQ_CST); c->ex_addr = a; c->ex_val = v; return v;
}
static inline uint32_t STREX64(CPU *c, uint32_t a, uint64_t v) {
    if (c->ex_addr != a) return 1;
    c->ex_addr = 0xffffffffu; uint64_t old = c->ex_val;
    return __atomic_compare_exchange_n((uint64_t *)(M + a), &old, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}
#endif

#define ROR(v, n) (((uint32_t)(v) >> (n)) | ((uint32_t)(v) << (32 - (n))))

static inline void NZ(CPU *c, uint32_t r) { c->n = r >> 31; c->z = r == 0; }

static inline uint32_t ADDS(CPU *c, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    NZ(c, r); c->cf = r < a; c->v = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
    return r;
}
static inline uint32_t ADCS(CPU *c, uint32_t a, uint32_t b) {
    uint64_t w = (uint64_t)a + b + c->cf;
    uint32_t r = (uint32_t)w;
    NZ(c, r); c->cf = (uint32_t)(w >> 32); c->v = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
    return r;
}
static inline uint32_t SUBS(CPU *c, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    NZ(c, r); c->cf = a >= b; c->v = (((a ^ b) & (a ^ r)) >> 31) & 1;
    return r;
}
static inline uint32_t SBCS(CPU *c, uint32_t a, uint32_t b) {
    uint64_t w = (uint64_t)a - b - !c->cf;
    uint32_t r = (uint32_t)w;
    NZ(c, r); c->cf = (w >> 32) == 0; c->v = (((a ^ b) & (a ^ r)) >> 31) & 1;
    return r;
}
static inline uint32_t RSBS(CPU *c, uint32_t a, uint32_t b) { return SUBS(c, b, a); }
static inline uint32_t RSCS(CPU *c, uint32_t a, uint32_t b) { return SBCS(c, b, a); }

/* register-specified shifts: amount 0..255, carry into c->sc */
static inline uint32_t sh_lsl(CPU *c, uint32_t v, uint32_t n, int carry) {
    (void)carry;
    if (n == 0) { c->sc = c->cf; return v; }
    if (n < 32) { c->sc = (v >> (32 - n)) & 1; return v << n; }
    c->sc = n == 32 ? v & 1 : 0; return 0;
}
static inline uint32_t sh_lsr(CPU *c, uint32_t v, uint32_t n, int carry) {
    (void)carry;
    if (n == 0) { c->sc = c->cf; return v; }
    if (n < 32) { c->sc = (v >> (n - 1)) & 1; return v >> n; }
    c->sc = n == 32 ? v >> 31 : 0; return 0;
}
static inline uint32_t sh_asr(CPU *c, uint32_t v, uint32_t n, int carry) {
    (void)carry;
    if (n == 0) { c->sc = c->cf; return v; }
    if (n < 32) { c->sc = (v >> (n - 1)) & 1; return (uint32_t)((int32_t)v >> n); }
    c->sc = v >> 31; return (uint32_t)((int32_t)v >> 31);
}
static inline uint32_t sh_ror(CPU *c, uint32_t v, uint32_t n, int carry) {
    (void)carry;
    if (n == 0) { c->sc = c->cf; return v; }
    n &= 31;
    if (n == 0) { c->sc = v >> 31; return v; }
    c->sc = (v >> (n - 1)) & 1; return ROR(v, n);
}

static inline uint32_t GET_CPSR(CPU *c) {
    return (c->n << 31) | (c->z << 30) | (c->cf << 29) | (c->v << 28) | 0x10;
}
static inline void SET_FLAGS(CPU *c, uint32_t v) {
    c->n = v >> 31; c->z = (v >> 30) & 1; c->cf = (v >> 29) & 1; c->v = (v >> 28) & 1;
}

static inline void FCMP(CPU *c, double a, double b) {
    uint32_t f;
    if (a != a || b != b) f = 0x3;          /* unordered: C V */
    else if (a == b) f = 0x6;               /* Z C */
    else if (a < b) f = 0x8;                /* N */
    else f = 0x2;                           /* C */
    c->fpscr = (c->fpscr & 0x0fffffffu) | (f << 28);
}

static inline uint32_t f2s_trunc(double v) {
    if (v != v) return 0;
    if (v >= 2147483647.0) return 0x7fffffffu;
    if (v <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)v;
}
static inline uint32_t f2u_trunc(double v) {
    if (v != v || v <= 0) return 0;
    if (v >= 4294967295.0) return 0xffffffffu;
    return (uint32_t)v;
}
static inline uint32_t f2s_round(double v) { return f2s_trunc(nearbyint(v)); }
static inline uint32_t f2u_round(double v) { return f2u_trunc(nearbyint(v)); }

/* half precision <-> single (vcvtb / vcvtt), IEEE round to nearest even */
static inline float h2f(uint32_t h) {
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff, x;
    if (e == 0x1f) x = s | 0x7f800000u | (m << 13);
    else if (e) x = s | ((e + 112) << 23) | (m << 13);
    else if (!m) x = s;
    else { e = 113; while (!(m & 0x400)) { m <<= 1; e--; } x = s | (e << 23) | ((m & 0x3ff) << 13); }
    float f; memcpy(&f, &x, 4); return f;
}
static inline uint32_t f2h(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u, e = (x >> 23) & 0xff, m = x & 0x7fffffu;
    if (e == 0xff) return s | 0x7c00u | (m ? 0x200u | (m >> 13) : 0);
    int ee = (int)e - 112;
    if (ee >= 31) return s | 0x7c00u;
    if (ee <= 0) {
        if (ee < -10) return s;
        m |= 0x800000u;
        uint32_t sh = (uint32_t)(14 - ee), r = m >> sh, rem = m & ((1u << sh) - 1), half = 1u << (sh - 1);
        if (rem > half || (rem == half && (r & 1))) r++;
        return s | r;
    }
    uint32_t r = ((uint32_t)ee << 10) | (m >> 13), rem = m & 0x1fff;
    if (rem > 0x1000 || (rem == 0x1000 && (r & 1))) r++;
    return s | r;
}

static inline uint32_t usat(CPU *c, int32_t v, int bits) {
    (void)c; int32_t hi = (int32_t)((1u << bits) - 1);
    return v < 0 ? 0 : v > hi ? (uint32_t)hi : (uint32_t)v;
}
static inline uint32_t ssat(CPU *c, int32_t v, int bits) {
    (void)c; int32_t hi = (int32_t)((1u << (bits - 1)) - 1), lo = -hi - 1;
    return (uint32_t)(v < lo ? lo : v > hi ? hi : v);
}
static inline uint32_t sat32(int64_t v) {
    return (uint32_t)(v > 2147483647 ? 2147483647 : v < -2147483648LL ? -2147483648LL : v);
}
static inline uint32_t qadd(CPU *c, uint32_t a, uint32_t b) { (void)c; return sat32((int64_t)(int32_t)a + (int32_t)b); }
static inline uint32_t qsub(CPU *c, uint32_t a, uint32_t b) { (void)c; return sat32((int64_t)(int32_t)a - (int32_t)b); }
static inline uint32_t qdadd(CPU *c, uint32_t a, uint32_t b) { return qadd(c, a, sat32(2 * (int64_t)(int32_t)b)); }
static inline uint32_t qdsub(CPU *c, uint32_t a, uint32_t b) { return qsub(c, a, sat32(2 * (int64_t)(int32_t)b)); }

void dispatch(CPU *c, uint32_t target);
#ifdef PPN_TRACE
void sp_mismatch(CPU *c, uint32_t at, uint32_t before);
#define SP_SAVE(c) uint32_t sp_before_ = (c)->r[13]
#define SP_CHECK(c, at) do { if ((c)->r[13] != sp_before_) sp_mismatch(c, at, sp_before_); } while (0)
void trace_enter(CPU *c, uint32_t a);
#define TRACE_ENTER(c, a) trace_enter(c, a)
#else
#define TRACE_ENTER(c, a) ((void)0)
#define SP_SAVE(c) ((void)0)
#define SP_CHECK(c, at) ((void)0)
#endif
void trap(CPU *c, uint32_t at);
/* an Advanced SIMD (NEON) instruction, by its ARM encoding (neon.c) */
void neon(CPU *c, uint32_t w);
/* The most common NEON instructions, written out by the recompiler with their registers as constants instead of a
   call to neon() that decodes them every time (Gangstar Vegas runs a fixed-point vector loop over a billion
   instructions while it loads). Each does exactly what neon.c does for it. */
static inline uint8_t *nf_r(CPU *c, int d) { return (uint8_t *)c->f.dw + 8 * d; }
/* VLD1 / VST1 of 1-4 whole D registers (any element size: memory and registers are both little-endian) */
static inline void NF_LD1(CPU *c, int d, int nb, int rn, int rm) {
    uint32_t a = c->r[rn];
    memcpy(nf_r(c, d), M + a, (size_t)nb);
    if (rm != 15) c->r[rn] = rm == 13 ? a + (uint32_t)nb : a + c->r[rm];
}
static inline void NF_ST1(CPU *c, int d, int nb, int rn, int rm) {
    uint32_t a = c->r[rn];
    memcpy(M + a, nf_r(c, d), (size_t)nb);
    if (rm != 15) c->r[rn] = rm == 13 ? a + (uint32_t)nb : a + c->r[rm];
}
/* integer VADD (0) VSUB (1) VMUL (2) VMLA (3) VMLS (4), 1/2/4-byte elements */
#define NF_INT_LANES(T)                                                                                    \
    {                                                                                                      \
        T a[16 / sizeof(T)], b[16 / sizeof(T)], o[16 / sizeof(T)];                                         \
        memcpy(a, nf_r(c, n), (size_t)bytes); memcpy(b, nf_r(c, m), (size_t)bytes); memcpy(o, nf_r(c, d), (size_t)bytes); \
        for (int k = 0; k < bytes / (int)sizeof(T); ++k) {                                                 \
            uint32_t x = a[k], y = b[k];                                                                   \
            switch (op) {                                                                                  \
            case 0: o[k] = (T)(x + y); break;                                                              \
            case 1: o[k] = (T)(x - y); break;                                                              \
            case 2: o[k] = (T)(x * y); break;                                                              \
            case 3: o[k] = (T)((uint32_t)o[k] + x * y); break;                                             \
            default: o[k] = (T)((uint32_t)o[k] - x * y); break;                                            \
            }                                                                                              \
        }                                                                                                  \
        memcpy(nf_r(c, d), o, (size_t)bytes);                                                              \
    }
static inline void NF_INT(CPU *c, int op, int es, int bytes, int d, int n, int m) {
    if (es == 4) NF_INT_LANES(uint32_t)
    else if (es == 2) NF_INT_LANES(uint16_t)
    else NF_INT_LANES(uint8_t)
}
/* VAND VBIC VORR VORN VEOR VBSL VBIT VBIF (op = U << 2 | size) */
static inline void NF_BIT(CPU *c, int op, int bytes, int d, int n, int m) {
    uint64_t a[2], b[2], dd[2], o[2];
    memcpy(a, nf_r(c, n), (size_t)bytes); memcpy(b, nf_r(c, m), (size_t)bytes); memcpy(dd, nf_r(c, d), (size_t)bytes);
    for (int k = 0; k < bytes / 8; ++k) {
        switch (op) {
        case 0: o[k] = a[k] & b[k]; break;
        case 1: o[k] = a[k] & ~b[k]; break;
        case 2: o[k] = a[k] | b[k]; break;
        case 3: o[k] = a[k] | ~b[k]; break;
        case 4: o[k] = a[k] ^ b[k]; break;
        case 5: o[k] = (dd[k] & a[k]) | (~dd[k] & b[k]); break;
        case 6: o[k] = (b[k] & a[k]) | (~b[k] & dd[k]); break;
        default: o[k] = (~b[k] & a[k]) | (b[k] & dd[k]); break;
        }
    }
    memcpy(nf_r(c, d), o, (size_t)bytes);
}
/* float VADD (0) VSUB (1) VMUL (2) VMLA (3) VMLS (4): NEON flushes denormal inputs and results to zero and gives the
   default NaN */
static inline float nf_fz(float f) { uint32_t u; memcpy(&u, &f, 4); if ((u & 0x7f800000u) == 0) { u &= 0x80000000u; memcpy(&f, &u, 4); } return f; }
static inline float nf_fres(float f) { if (f != f) { uint32_t u = 0x7fc00000u; memcpy(&f, &u, 4); return f; } return nf_fz(f); }
static inline void NF_FLT(CPU *c, int op, int bytes, int d, int n, int m) {
    float a[4], b[4], o[4];
    memcpy(a, nf_r(c, n), (size_t)bytes); memcpy(b, nf_r(c, m), (size_t)bytes); memcpy(o, nf_r(c, d), (size_t)bytes);
    for (int k = 0; k < bytes / 4; ++k) {
        float x = nf_fz(a[k]), y = nf_fz(b[k]), dv = nf_fz(o[k]), r;
        switch (op) {
        case 0: r = x + y; break;
        case 1: r = x - y; break;
        case 2: r = x * y; break;
        case 3: r = dv + nf_fres(x * y); break;
        default: r = dv - nf_fres(x * y); break;
        }
        o[k] = nf_fres(r);
    }
    memcpy(nf_r(c, d), o, (size_t)bytes);
}
/* VSHL by an immediate, and VSHR / VSRA (acc) by an immediate (1..element bits), 1/2/4-byte elements */
#define NF_SHIFT_LANES(T, S)                                                                               \
    {                                                                                                      \
        T x[16 / sizeof(T)], o[16 / sizeof(T)];                                                            \
        memcpy(x, nf_r(c, m), (size_t)bytes); memcpy(o, nf_r(c, d), (size_t)bytes);                         \
        for (int k = 0; k < bytes / (int)sizeof(T); ++k) {                                                 \
            T r;                                                                                           \
            if (left) r = (T)((uint32_t)x[k] << sh);                                                        \
            else if (U) r = sh >= (int)(8 * sizeof(T)) ? 0 : (T)((uint32_t)x[k] >> sh);                     \
            else r = (T)((S)x[k] >> (sh >= (int)(8 * sizeof(T)) ? 8 * sizeof(T) - 1 : sh));                \
            o[k] = acc ? (T)(o[k] + r) : r;                                                                \
        }                                                                                                  \
        memcpy(nf_r(c, d), o, (size_t)bytes);                                                              \
    }
static inline void NF_SHIFT(CPU *c, int left, int U, int acc, int es, int bytes, int d, int m, int sh) {
    if (es == 4) NF_SHIFT_LANES(uint32_t, int32_t)
    else if (es == 2) NF_SHIFT_LANES(uint16_t, int16_t)
    else NF_SHIFT_LANES(uint8_t, int8_t)
}
/* VSHL by a register: each lane of m shifted by the signed low byte of the same lane of n (right if negative) */
#define NF_SHLR_LANES(T, S)                                                                                \
    {                                                                                                      \
        T x[16 / sizeof(T)], s[16 / sizeof(T)], o[16 / sizeof(T)];                                        \
        const int bits = 8 * (int)sizeof(T);                                                               \
        memcpy(x, nf_r(c, m), (size_t)bytes); memcpy(s, nf_r(c, n), (size_t)bytes);                       \
        for (int k = 0; k < bytes / (int)sizeof(T); ++k) {                                                 \
            int sh = (int8_t)(s[k] & 0xff);                                                                \
            if (sh >= 0) o[k] = sh >= bits ? 0 : (T)((uint32_t)x[k] << sh);                                \
            else if (U) o[k] = -sh >= bits ? 0 : (T)((uint32_t)x[k] >> -sh);                               \
            else o[k] = (T)((S)x[k] >> (-sh >= bits ? bits - 1 : -sh));                                    \
        }                                                                                                  \
        memcpy(nf_r(c, d), o, (size_t)bytes);                                                              \
    }
static inline void NF_SHLR(CPU *c, int U, int es, int bytes, int d, int n, int m) {
    if (es == 4) NF_SHLR_LANES(uint32_t, int32_t)
    else if (es == 2) NF_SHLR_LANES(uint16_t, int16_t)
    else NF_SHLR_LANES(uint8_t, int8_t)
}
/* VDUP from a core register: be = B:E (0: 32-bit, 1: 16-bit, 2: 8-bit) */
static inline void NF_DUP(CPU *c, int d, int q, int be, int rt) {
    uint32_t v = c->r[rt];
    uint64_t dup = be == 2 ? (uint64_t)(v & 0xffu) * 0x0101010101010101ull
                 : be == 1 ? (uint64_t)(v & 0xffffu) * 0x0001000100010001ull
                 :           (uint64_t)v * 0x0000000100000001ull;
    c->f.dw[d] = dup;
    if (q) c->f.dw[(d + 1) & 31] = dup;
}

typedef struct { const char *name; uint32_t vmaddr, vmsize, fileoff, filesize; } ImageSegment;
typedef struct { uint32_t addr; const char *name; } ImportRef;
typedef struct { const char *seg, *name; uint32_t addr, size; } ImageSection;
/* an import the game defines itself (a C++ weak definition dyld binds to the game's own copy):
   the word at addr gets value, or has value added (an external relocation) */
typedef struct { uint32_t addr, value; int add; } OwnBinding;

/* what a compiled game hands the runtime (ppn_game) */
#define PPN_ABI 2
typedef struct {
    unsigned abi;
    const FuncEntry *functions; unsigned function_count; const char *const *function_names;
    const ImportSlot *imports; unsigned import_count;
    const ImageSegment *segments; unsigned segment_count;
    const ImportRef *extrels; unsigned extrel_count;
    const ImageSection *sections; unsigned section_count;
    uint32_t main;
    GuestFn *imp; const char *const *imp_names; unsigned imp_count;
    const OwnBinding *own; unsigned own_count;
} GameTables;
