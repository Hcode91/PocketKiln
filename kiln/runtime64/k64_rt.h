/* PocketKiln 64-bit runtime - shared by recompiled x86-64 game code and the host runtime.
 * SPDX-License-Identifier: MIT
 *
 * Guest model: an x86-64 Windows process, identity-mapped. The game's image sits at its own
 * preferred address and guest pointers are host pointers, so memory access is a plain load or store.
 */
#ifndef K64_RT_H
#define K64_RT_H

#ifdef KILN_FREESTANDING
typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
typedef __INTPTR_TYPE__ intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __SIZE_TYPE__ size_t;
#define memcpy __builtin_memcpy
#define memset __builtin_memset
#define fabs __builtin_fabs
#define fabsf __builtin_fabsf
#define sqrt __builtin_sqrt
#define sqrtf __builtin_sqrtf
#define floor __builtin_floor
#define ceil __builtin_ceil
#define trunc __builtin_trunc
#define nearbyint __builtin_nearbyint
#define fmod __builtin_fmod
#define remainder __builtin_remainder
#define frexp __builtin_frexp
#define ldexp __builtin_ldexp
#define exp2 __builtin_exp2
#define log2 __builtin_log2
#define sin __builtin_sin
#define cos __builtin_cos
#define tan __builtin_tan
#define atan2 __builtin_atan2
#define isinf(x) __builtin_isinf(x)
#define isnan(x) __builtin_isnan(x)
#define signbit(x) __builtin_signbit(x)
#else
#include <stdint.h>
#include <string.h>
#include <math.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef union KX {
    uint8_t b[16];
    uint16_t w[8];
    uint32_t d[4];
    uint64_t q[2];
    int8_t sb[16];
    int16_t sw[8];
    int32_t sd[4];
    int64_t sq[2];
    float f[4];
    double fd[2];
} KX;

/* registers in x86 encoding order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15 */
typedef struct K64 {
    uint64_t r[16];
    uint64_t gs_base;       /* the thread's TEB */
    uint64_t fs_base;
    uint32_t df;            /* direction flag 0/1 */
    uint32_t mxcsr;
    KX x[16];
    /* x87, for the few places MSVC's CRT still uses it */
    double st[8];
    uint32_t top, ftag;
    uint16_t fcw, fsw;
    /* flags handed over at calls and returns (see K64FSAVE) */
    uint64_t lfa, lfb, lfr, lfx;
    int32_t lfk;
    uint32_t thread_id;
    void* host;
    /* bits 128-255 of ymm0-15 (AVX). Windows games are told there's no AVX and leave them alone; PS5 games, built
       for Zen 2, use them throughout. A VEX-encoded write to an xmm register clears its upper half, as on the CPU. */
    KX xh[16];
} K64;

#define RAX c->r[0]
#define RCX c->r[1]
#define RDX c->r[2]
#define RBX c->r[3]
#define RSP c->r[4]
#define RBP c->r[5]
#define RSI c->r[6]
#define RDI c->r[7]

#define K64FSAVE() (c->lfa = fa, c->lfb = fb, c->lfr = fr, c->lfx = fx, c->lfk = fk)
#define K64FLOAD() (fa = c->lfa, fb = c->lfb, fr = c->lfr, fx = c->lfx, fk = c->lfk)

typedef void (*K64Func)(K64*);

/* ---------- memory (identity-mapped) ---------- */
/* x86 keeps loads and stores in order between threads (each load acts as an acquire, each store as a release); an ARM
   CPU doesn't, and lock-free code written for x86 (Unity's job queues, for one) loses wake-ups without it. So a load
   is an acquire and a store a release: LDAPR/STLR when aligned, and with a barrier when not (those can't be atomic).
   The stack's pushes and pops, which only their own thread sees, stay plain. */
#define K64_LD(T, N) static inline T m##N(uint64_t a) {                                                           \
        if (!(a & (sizeof(T) - 1))) return __atomic_load_n((const T*)(uintptr_t)a, __ATOMIC_ACQUIRE);          \
        T v; memcpy(&v, (const void*)(uintptr_t)a, sizeof(T)); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v; }
#define K64_ST(T, N) static inline void w##N(uint64_t a, T v) {                                                   \
        if (!(a & (sizeof(T) - 1))) { __atomic_store_n((T*)(uintptr_t)a, v, __ATOMIC_RELEASE); return; }       \
        __atomic_thread_fence(__ATOMIC_RELEASE); memcpy((void*)(uintptr_t)a, &v, sizeof(T)); }
K64_LD(uint8_t, 8) K64_LD(uint16_t, 16) K64_LD(uint32_t, 32) K64_LD(uint64_t, 64)
K64_ST(uint8_t, 8) K64_ST(uint16_t, 16) K64_ST(uint32_t, 32) K64_ST(uint64_t, 64)
#undef K64_LD
#undef K64_ST
static inline float mf32(uint64_t a) { uint32_t u = m32(a); float v; memcpy(&v, &u, 4); return v; }
static inline double mf64(uint64_t a) { uint64_t u = m64(a); double v; memcpy(&v, &u, 8); return v; }
static inline void wf32(uint64_t a, float v) { uint32_t u; memcpy(&u, &v, 4); w32(a, u); }
static inline void wf64(uint64_t a, double v) { uint64_t u; memcpy(&u, &v, 8); w64(a, u); }
/* 16 bytes (SSE) are never one access on x86 either: ordered against the rest by a barrier */
static inline void m128(uint64_t a, KX* x) { memcpy(x, (const void*)(uintptr_t)a, 16); __atomic_thread_fence(__ATOMIC_ACQUIRE); }
static inline void w128(uint64_t a, const KX* x) { __atomic_thread_fence(__ATOMIC_RELEASE); memcpy((void*)(uintptr_t)a, x, 16); }

static inline void kpush64(K64* c, uint64_t v) { RSP -= 8; memcpy((void*)(uintptr_t)RSP, &v, 8); }
static inline uint64_t kpop64(K64* c) { uint64_t v; memcpy(&v, (const void*)(uintptr_t)RSP, 8); RSP += 8; return v; }

/* ---------- runtime entry points ---------- */
void k64_call(K64* c, uint64_t target);     /* indirect call (return address already pushed) */
void k64_jump(K64* c, uint64_t target);     /* indirect tail jump */
void k64_import(K64* c, uint32_t index);    /* call an imported Windows function (return address pushed) */
void k64_unimpl(K64* c, uint64_t va, const char* what);
void k64_fault(K64* c, uint64_t va, const char* what);
void k64_cpuid(K64* c);
uint64_t k64_rdtsc(void);
void k64_rep_movs(K64* c, int size, int rep);
void k64_rep_stos(K64* c, int size, int rep);
uint64_t k64_rep_cmps(K64* c, int size, int rep, int repz, uint64_t* fa, uint64_t* fb);
uint64_t k64_rep_scas(K64* c, int size, int rep, int repz, uint64_t* fa, uint64_t* fb);
void k64_lods(K64* c, int size, int rep);
/* dst, a, b: xmm 0-15, GPR 100+i (32-bit) / 200+i (64-bit), -2 memory at ea, -1 none */
/* rdx:rax / d into rax (quotient) and rdx (remainder); nonzero when the quotient doesn't fit (a #DE fault) */
int k64_udiv64(K64* c, uint64_t d);
int k64_idiv64(K64* c, int64_t d);
void k64_vec(K64* c, uint64_t va, int op, int dst, int a, int b, uint64_t ea, int has_imm, uint32_t imm, int mem_bits);
/* 256-bit forms that cross the two 128-bit lanes (broadcasts, inserts and extracts, permutes, widening moves and
   conversions, masks and tests, shifts by a register count, masked moves). Operands as for k64_vec; ymm 0-15. */
void k64_vec256(K64* c, uint64_t va, int op, int dst, int a, int b, uint64_t ea, int has_imm, uint32_t imm, int mem_bits, int wide);
/* swaps the low and high halves of every vector register: a lane-wise 256-bit op runs its 128-bit form twice */
static inline void k64_swaph(K64* c) { for (int i = 0; i < 16; ++i) { KX t = c->x[i]; c->x[i] = c->xh[i]; c->xh[i] = t; } }
void k64_x87(K64* c, uint64_t va, int op, uint64_t ea);

/* ---------- lazy flags ---------- */
enum { K64F_ADD = 0, K64F_SUB, K64F_LOGIC, K64F_INC, K64F_DEC, K64F_NEG, K64F_SHIFT, K64F_MUL, K64F_EAGER };
#define KF64(kind, sz) ((kind) * 4 + (sz)) /* sz: 0=8 1=16 2=32 3=64 */
#define KFL_CF 0x001u
#define KFL_PF 0x004u
#define KFL_AF 0x010u
#define KFL_ZF 0x040u
#define KFL_SF 0x080u
#define KFL_OF 0x800u

static inline uint64_t kmask64(int sz) { return sz == 0 ? 0xFFull : sz == 1 ? 0xFFFFull : sz == 2 ? 0xFFFFFFFFull : ~0ull; }
static inline uint64_t ksign64(int sz) { return 1ull << ((8 << sz) - 1); }
static inline int64_t ksx64(int sz, uint64_t v) {
    return sz == 0 ? (int8_t)v : sz == 1 ? (int16_t)v : sz == 2 ? (int32_t)v : (int64_t)v;
}

static inline int k64cf(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    uint64_t m = kmask64(fk & 3);
    switch (fk >> 2) {
    case K64F_ADD: return (r & m) < (a & m);
    case K64F_SUB: return (a & m) < (b & m);
    case K64F_LOGIC: return 0;
    case K64F_INC: case K64F_DEC: return x & 1;
    case K64F_NEG: return (a & m) != 0;
    case K64F_SHIFT: case K64F_MUL: return x & 1;
    default: return x & KFL_CF;
    }
}
static inline int k64of(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    int sz = fk & 3;
    uint64_t s = ksign64(sz), m = kmask64(sz);
    switch (fk >> 2) {
    case K64F_ADD: return (~(a ^ b) & (a ^ r) & s) != 0;
    case K64F_SUB: return ((a ^ b) & (a ^ r) & s) != 0;
    case K64F_LOGIC: return 0;
    case K64F_INC: return (r & m) == s;
    case K64F_DEC: return (r & m) == s - 1;
    case K64F_NEG: return (a & m) == s;
    case K64F_SHIFT: return (x >> 1) & 1;
    case K64F_MUL: return x & 1;
    default: return (x & KFL_OF) != 0;
    }
}
static inline int k64zf(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    if ((fk >> 2) == K64F_EAGER) return (x & KFL_ZF) != 0;
    if ((fk >> 2) == K64F_SUB) return (a & kmask64(fk & 3)) == (b & kmask64(fk & 3));
    return (r & kmask64(fk & 3)) == 0;
}
static inline int k64sf(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    (void)a; (void)b;
    if ((fk >> 2) == K64F_EAGER) return (x & KFL_SF) != 0;
    return (r & ksign64(fk & 3)) != 0;
}
static inline int k64pf(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    (void)a; (void)b;
    if ((fk >> 2) == K64F_EAGER) return (x & KFL_PF) != 0;
    return !__builtin_parity((uint32_t)(r & 0xFFu));
}
static inline int k64af(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    switch (fk >> 2) {
    case K64F_ADD: case K64F_SUB: case K64F_NEG: return ((a ^ b ^ r) & 0x10) != 0;
    case K64F_INC: return (r & 0xF) == 0;
    case K64F_DEC: return (r & 0xF) == 0xF;
    case K64F_EAGER: return (x & KFL_AF) != 0;
    default: return 0;
    }
}

enum { C64_O, C64_NO, C64_B, C64_AE, C64_E, C64_NE, C64_BE, C64_A, C64_S, C64_NS, C64_P, C64_NP, C64_L, C64_GE, C64_LE, C64_G };

static inline int k64cond(int cc, int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    int sz = fk & 3;
    if ((fk >> 2) == K64F_SUB) {
        uint64_t m = kmask64(sz), ua = a & m, ub = b & m;
        int64_t sa = ksx64(sz, a), sb = ksx64(sz, b);
        switch (cc) {
        case C64_B: return ua < ub;
        case C64_AE: return ua >= ub;
        case C64_E: return ua == ub;
        case C64_NE: return ua != ub;
        case C64_BE: return ua <= ub;
        case C64_A: return ua > ub;
        case C64_L: return sa < sb;
        case C64_GE: return sa >= sb;
        case C64_LE: return sa <= sb;
        case C64_G: return sa > sb;
        default: break;
        }
    } else if ((fk >> 2) == K64F_LOGIC) {
        int z = (r & kmask64(sz)) == 0, s = (r & ksign64(sz)) != 0;
        switch (cc) {
        case C64_O: case C64_B: return 0;
        case C64_NO: case C64_AE: return 1;
        case C64_E: case C64_BE: return z;
        case C64_NE: case C64_A: return !z;
        case C64_S: case C64_L: return s;
        case C64_NS: case C64_GE: return !s;
        case C64_LE: return z || s;
        case C64_G: return !z && !s;
        default: break;
        }
    }
    switch (cc) {
    case C64_O: return k64of(fk, a, b, r, x);
    case C64_NO: return !k64of(fk, a, b, r, x);
    case C64_B: return k64cf(fk, a, b, r, x);
    case C64_AE: return !k64cf(fk, a, b, r, x);
    case C64_E: return k64zf(fk, a, b, r, x);
    case C64_NE: return !k64zf(fk, a, b, r, x);
    case C64_BE: return k64cf(fk, a, b, r, x) || k64zf(fk, a, b, r, x);
    case C64_A: return !k64cf(fk, a, b, r, x) && !k64zf(fk, a, b, r, x);
    case C64_S: return k64sf(fk, a, b, r, x);
    case C64_NS: return !k64sf(fk, a, b, r, x);
    case C64_P: return k64pf(fk, a, b, r, x);
    case C64_NP: return !k64pf(fk, a, b, r, x);
    case C64_L: return k64sf(fk, a, b, r, x) != k64of(fk, a, b, r, x);
    case C64_GE: return k64sf(fk, a, b, r, x) == k64of(fk, a, b, r, x);
    case C64_LE: return k64zf(fk, a, b, r, x) || k64sf(fk, a, b, r, x) != k64of(fk, a, b, r, x);
    default: return !k64zf(fk, a, b, r, x) && k64sf(fk, a, b, r, x) == k64of(fk, a, b, r, x);
    }
}

static inline uint64_t k64eflags(int fk, uint64_t a, uint64_t b, uint64_t r, uint64_t x) {
    if ((fk >> 2) == K64F_EAGER) return (x & 0x8D5u) | 2u;
    return 2u | (k64cf(fk, a, b, r, x) ? KFL_CF : 0) | (k64pf(fk, a, b, r, x) ? KFL_PF : 0) |
           (k64af(fk, a, b, r, x) ? KFL_AF : 0) | (k64zf(fk, a, b, r, x) ? KFL_ZF : 0) |
           (k64sf(fk, a, b, r, x) ? KFL_SF : 0) | (k64of(fk, a, b, r, x) ? KFL_OF : 0);
}

/* ---------- integer helpers (return the result; eager or shift flags go to *fx) ---------- */
static inline uint64_t k64zsp(int sz, uint64_t r) {
    uint64_t f = 0;
    if ((r & kmask64(sz)) == 0) f |= KFL_ZF;
    if (r & ksign64(sz)) f |= KFL_SF;
    if (!__builtin_parity((uint32_t)(r & 0xFF))) f |= KFL_PF;
    return f;
}
static inline uint64_t k64adc(int sz, uint64_t a, uint64_t b, uint64_t cin, uint64_t* fx) {
    uint64_t m = kmask64(sz);
    a &= m; b &= m; cin &= 1;
    uint64_t r = (a + b + cin) & m;
    uint64_t f = k64zsp(sz, r);
    if (r < a || (cin && r == a)) f |= KFL_CF;
    if (~(a ^ b) & (a ^ r) & ksign64(sz)) f |= KFL_OF;
    if ((a ^ b ^ r) & 0x10) f |= KFL_AF;
    *fx = f;
    return r;
}
static inline uint64_t k64sbb(int sz, uint64_t a, uint64_t b, uint64_t cin, uint64_t* fx) {
    uint64_t m = kmask64(sz);
    a &= m; b &= m; cin &= 1;
    uint64_t r = (a - b - cin) & m;
    uint64_t f = k64zsp(sz, r);
    if (a < b || (cin && a == b)) f |= KFL_CF;
    if ((a ^ b) & (a ^ r) & ksign64(sz)) f |= KFL_OF;
    if ((a ^ b ^ r) & 0x10) f |= KFL_AF;
    *fx = f;
    return r;
}
/* shifts: n already masked (to 31, or 63 for 64-bit) and non-zero. fx bit0 = CF, bit1 = OF */
static inline uint64_t k64shl(int sz, uint64_t v, uint32_t n, uint64_t* fx) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz);
    v &= m;
    uint64_t r = n >= 64 ? 0 : (v << n) & m;
    uint64_t cf = n <= (uint32_t)bits ? (v >> (bits - n)) & 1 : 0;
    uint64_t of = ((r & ksign64(sz)) != 0) ^ cf;
    *fx = cf | (of << 1);
    return r;
}
static inline uint64_t k64shr(int sz, uint64_t v, uint32_t n, uint64_t* fx) {
    uint64_t m = kmask64(sz);
    v &= m;
    uint64_t r = n >= 64 ? 0 : v >> n;
    uint64_t cf = n <= 64 ? (v >> (n - 1)) & 1 : 0;
    uint64_t of = (v & ksign64(sz)) != 0;
    *fx = cf | (of << 1);
    return r;
}
static inline uint64_t k64sar(int sz, uint64_t v, uint32_t n, uint64_t* fx) {
    int64_t s = ksx64(sz, v);
    uint32_t sh = n > 63 ? 63 : n;
    uint64_t r = (uint64_t)(s >> sh) & kmask64(sz);
    uint64_t cf = (uint64_t)(s >> (sh - 1)) & 1;
    *fx = cf;
    return r;
}
static inline uint64_t k64rol(int sz, uint64_t v, uint32_t n, uint64_t* ef) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz);
    v &= m;
    uint32_t k = n % bits;
    uint64_t r = k ? ((v << k) | (v >> (bits - k))) & m : v;
    uint64_t cf = r & 1, of = ((r & ksign64(sz)) != 0) ^ cf;
    *ef = (*ef & ~(uint64_t)(KFL_CF | KFL_OF)) | cf | (of ? KFL_OF : 0);
    return r;
}
static inline uint64_t k64ror(int sz, uint64_t v, uint32_t n, uint64_t* ef) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz);
    v &= m;
    uint32_t k = n % bits;
    uint64_t r = k ? ((v >> k) | (v << (bits - k))) & m : v;
    uint64_t cf = (r & ksign64(sz)) != 0, of = ((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1;
    *ef = (*ef & ~(uint64_t)(KFL_CF | KFL_OF)) | cf | (of ? KFL_OF : 0);
    return r;
}
static inline uint64_t k64rcl(int sz, uint64_t v, uint32_t n, uint64_t* ef) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz), cf = *ef & 1;
    v &= m;
    if (sz < 2) n %= (bits + 1);
    for (uint32_t k = 0; k < n; ++k) { uint64_t out = (v >> (bits - 1)) & 1; v = ((v << 1) | cf) & m; cf = out; }
    *ef = (*ef & ~(uint64_t)(KFL_CF | KFL_OF)) | cf | (((((v >> (bits - 1)) & 1) ^ cf)) ? KFL_OF : 0);
    return v;
}
static inline uint64_t k64rcr(int sz, uint64_t v, uint32_t n, uint64_t* ef) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz), cf = *ef & 1;
    v &= m;
    uint64_t of = (((v >> (bits - 1)) & 1) ^ cf) ? KFL_OF : 0;
    if (sz < 2) n %= (bits + 1);
    for (uint32_t k = 0; k < n; ++k) { uint64_t out = v & 1; v = (v >> 1) | (cf << (bits - 1)); cf = out; }
    *ef = (*ef & ~(uint64_t)(KFL_CF | KFL_OF)) | cf | of;
    return v;
}
static inline uint64_t k64shld(int sz, uint64_t d, uint64_t s, uint32_t n, uint64_t* fx) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz);
    d &= m; s &= m;
    uint64_t r = ((d << n) | (s >> (bits - n))) & m;
    *fx = ((d >> (bits - n)) & 1) | ((((r ^ d) >> (bits - 1)) & 1) << 1);
    return r;
}
static inline uint64_t k64shrd(int sz, uint64_t d, uint64_t s, uint32_t n, uint64_t* fx) {
    int bits = 8 << sz;
    uint64_t m = kmask64(sz);
    d &= m; s &= m;
    uint64_t r = ((d >> n) | (s << (bits - n))) & m;
    *fx = ((d >> (n - 1)) & 1) | ((((r ^ d) >> (bits - 1)) & 1) << 1);
    return r;
}

/* ---------- SSE scalar helpers ---------- */
static inline uint64_t k64comi(double a, double b) {
    if (a != a || b != b) return KFL_ZF | KFL_PF | KFL_CF;
    if (a < b) return KFL_CF;
    if (a == b) return KFL_ZF;
    return 0;
}
static inline double k64round(const K64* c, double v) {
    switch ((c->mxcsr >> 13) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
/* float -> int conversions return the "integer indefinite" value when out of range, like x86 */
static inline int32_t k64cvt32(double v) {
    if (!(v > -2147483649.0 && v < 2147483648.0)) return (int32_t)0x80000000;
    return (int32_t)v;
}
static inline int64_t k64cvt64(double v) {
    if (!(v >= -9223372036854775808.0 && v < 9223372036854775808.0)) return (int64_t)0x8000000000000000ull;
    return (int64_t)v;
}
static inline float k64minf(float a, float b) { return a < b ? a : b; }   /* x86 returns the second if either is NaN */
static inline float k64maxf(float a, float b) { return a > b ? a : b; }
static inline double k64mind(double a, double b) { return a < b ? a : b; }
static inline double k64maxd(double a, double b) { return a > b ? a : b; }

#ifdef __cplusplus
}
#endif
#endif
