/* PocketKiln runtime - shared by recompiled game code and the host runtime.
 * SPDX-License-Identifier: MIT
 *
 * Guest model: 32-bit x86 process. The whole 4 GB guest address space is one
 * host mapping at KMEM, so a guest pointer p lives at KMEM + p.
 */
#ifndef KILN_RT_H
#define KILN_RT_H

#ifdef KILN_FREESTANDING
/* Built on the phone with -nostdinc: no system headers. The few library functions the
 * game code uses map to compiler built-ins, so they inline exactly as with the headers; the rest
 * (sin, cos, ...) are resolved against the app's libc/libm when the game library loads. */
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
#define memmove __builtin_memmove
#define memcmp __builtin_memcmp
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

#define KMEM ((uint8_t*)0x2000000000ull)
#define KTHUNK_BASE 0xFFF00000u   /* guest "addresses" >= this are host functions */
#define KRET_MAGIC 0xFFEFFFF0u    /* return address used for host -> guest calls */

typedef union KXmm {
    uint8_t b[16];
    uint16_t w[8];
    uint32_t d[4];
    uint64_t q[2];
    int8_t sb[16];
    int16_t sw[8];
    int32_t sd[4];
    float f[4];
    double fd[2];
} KXmm;

typedef struct KCpu {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t df;        /* direction flag 0/1 */
    uint32_t fs_base;   /* guest address of the TEB */
    /* x87 */
    double st[8];
    uint32_t top;
    uint32_t ftag;      /* bit i set = physical register i holds a value */
    uint16_t fcw, fsw;
    /* MMX / SSE */
    uint64_t mm[8];
    KXmm xmm[8];
    uint32_t mxcsr;
    /* runtime bookkeeping */
    uint32_t thread_id;
    void* host;
    /* lazy flags handed across calls/returns: functions keep flags in C locals, and only where the
     * recompiler's whole-program analysis finds flags live across a call or return are they passed here
     * (e.g. MSVC's _CIsqrt reads ZF set by a helper it called earlier) */
    uint32_t lfa, lfb, lfr, lfx;
    int32_t lfk;
    /* x87 registers loaded with "fild qword": the exact 64-bit integer, which a double can't hold past 53 bits.
     * Delphi's Move copies memory eight bytes at a time with fild/fistp qword (bit i of sti_ok: st[i] has one). */
    uint32_t sti_ok;
    int64_t sti[8];
} KCpu;
#define KFSAVE() (c->lfa = fa, c->lfb = fb, c->lfr = fr, c->lfx = fx, c->lfk = fk)
#define KFLOAD() (fa = c->lfa, fb = c->lfb, fr = c->lfr, fx = c->lfx, fk = c->lfk)

typedef void (*KFunc)(KCpu*);

/* C++/SEH exception landing points. A function whose catch block returns a continuation (MSVC catch funclets end
 * in "mov eax, offset continuation; ret") registers a host jump buffer at entry. When the guest's exception
 * handler jumps to that continuation, the runtime unwinds the host stack back to the function with siglongjmp and
 * the function resumes at the continuation label. Records form a list through the host stack. */
#ifdef KILN_FREESTANDING
/* On the phone game code is compiled without system headers: Android's (bionic's) arm64 sigjmp_buf is
 * long[_JBLEN + 1] with _JBLEN 32, and sigsetjmp is a plain function there. The runtime checks the size matches. */
typedef long kiln_sigjmp_buf[33];
int sigsetjmp(long* env, int savemask) __attribute__((returns_twice));
#else
#include <setjmp.h>
typedef sigjmp_buf kiln_sigjmp_buf;
#endif
typedef struct KSehRec {
    kiln_sigjmp_buf jb;
    struct KSehRec* prev;
    const uint32_t* conts; /* continuation addresses inside this function */
    uint32_t n, entry_esp, target;
} KSehRec;
/* The list head is a thread-local in the runtime, reached through these functions: game code built on the phone
 * uses emulated TLS, which can't link to the runtime's own thread-local variables. */
#ifdef __cplusplus
extern "C" {
#endif
void kiln_seh_push(KCpu* c, KSehRec* r, const uint32_t* k, uint32_t n);
void kiln_seh_pop(KSehRec* r);
#ifdef __cplusplus
}
#endif

/* Optional function-entry ring buffer for debugging (define KILN_TRACE_FUNCS when compiling game code) */
extern __thread uint32_t kiln_ring[4096];
extern __thread uint32_t kiln_ring_i;
#ifdef KILN_TRACE_FUNCS
/* debug watchpoint at function granularity: KILN_WATCH=addr logs which functions ran before the dword changed */
extern uint32_t kiln_watch_addr;
void kiln_watch_check(uint32_t entry_va);
#define KFENTRY(a) do { kiln_ring[(kiln_ring_i++) & 4095] = (a); if (kiln_watch_addr) kiln_watch_check(a); } while (0)
#else
#define KFENTRY(a) ((void)0)
#endif

/* ---------- guest memory ---------- */
static inline uint8_t rd8(uint32_t a) { return KMEM[a]; }
static inline uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, KMEM + a, 2); return v; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, KMEM + a, 4); return v; }
static inline uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, KMEM + a, 8); return v; }
static inline float rdf32(uint32_t a) { float v; memcpy(&v, KMEM + a, 4); return v; }
static inline double rdf64(uint32_t a) { double v; memcpy(&v, KMEM + a, 8); return v; }
static inline void wr8(uint32_t a, uint8_t v) { KMEM[a] = v; }
static inline void wr16(uint32_t a, uint16_t v) { memcpy(KMEM + a, &v, 2); }
static inline void wr32(uint32_t a, uint32_t v) { memcpy(KMEM + a, &v, 4); }
static inline void wr64(uint32_t a, uint64_t v) { memcpy(KMEM + a, &v, 8); }
static inline void wrf32(uint32_t a, float v) { memcpy(KMEM + a, &v, 4); }
static inline void wrf64(uint32_t a, double v) { memcpy(KMEM + a, &v, 8); }
static inline void rd128(uint32_t a, KXmm* x) { memcpy(x, KMEM + a, 16); }
static inline void wr128(uint32_t a, const KXmm* x) { memcpy(KMEM + a, x, 16); }

static inline void kpush(KCpu* c, uint32_t v) { c->esp -= 4; wr32(c->esp, v); }
static inline uint32_t kpop(KCpu* c) { uint32_t v = rd32(c->esp); c->esp += 4; return v; }

/* ---------- runtime entry points (rt_core) ---------- */
void kiln_call(KCpu* c, uint32_t target);   /* indirect call (return address already pushed) */
void kiln_jump(KCpu* c, uint32_t target);   /* indirect tail jump */
void kiln_unimpl(KCpu* c, uint32_t va, const char* what);
void kiln_fault(KCpu* c, uint32_t va, const char* what);
void kiln_cpuid(KCpu* c);
uint64_t kiln_rdtsc(void);
double kiln_ld80(uint32_t a);
void kiln_st80(uint32_t a, double v);
void kiln_rep_movs(KCpu* c, int size, int rep);
void kiln_rep_stos(KCpu* c, int size, int rep);
uint32_t kiln_rep_cmps(KCpu* c, int size, int rep, int repz, uint32_t* fa, uint32_t* fb); /* returns last result */
uint32_t kiln_rep_scas(KCpu* c, int size, int rep, int repz, uint32_t* fa, uint32_t* fb);
void kiln_lods(KCpu* c, int size, int rep);
void kiln_fpu_op(KCpu* c, uint32_t va, int op);          /* rare x87 ops */
void kiln_sse_op(KCpu* c, uint32_t va, int op, int dst, int src, uint32_t ea, int src_is_mem, uint32_t imm);
void kiln_mmx_op(KCpu* c, uint32_t va, int op, int dst, int src, uint32_t ea, int src_is_mem, uint32_t imm);

/* ---------- lazy flags ----------
 * Each flag-producing instruction stores (fk, fa, fb, fr, fx) in locals of the
 * generated function; conditions are evaluated from them. With fk known at
 * compile time clang folds these down to plain comparisons. */
enum {
    KF_ADD = 0, KF_SUB, KF_LOGIC, KF_INC, KF_DEC, KF_NEG, KF_SHIFT, KF_MUL, KF_EAGER,
};
#define KF(kind, sz) ((kind) * 4 + (sz)) /* sz: 0=8 1=16 2=32 */
#define KFLAG_CF 0x001u
#define KFLAG_PF 0x004u
#define KFLAG_AF 0x010u
#define KFLAG_ZF 0x040u
#define KFLAG_SF 0x080u
#define KFLAG_OF 0x800u

static inline uint32_t kmask(int sz) { return sz == 0 ? 0xFFu : sz == 1 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t ksign(int sz) { return sz == 0 ? 0x80u : sz == 1 ? 0x8000u : 0x80000000u; }

static inline int kcf(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    int sz = fk & 3; uint32_t m = kmask(sz);
    switch (fk >> 2) {
    case KF_ADD: return (r & m) < (a & m);
    case KF_SUB: return (a & m) < (b & m);
    case KF_LOGIC: return 0;
    case KF_INC: case KF_DEC: return x & 1;
    case KF_NEG: return (a & m) != 0;
    case KF_SHIFT: return x & 1;
    case KF_MUL: return x & 1;
    default: return x & KFLAG_CF;
    }
}
static inline int kof(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    int sz = fk & 3; uint32_t s = ksign(sz);
    switch (fk >> 2) {
    case KF_ADD: return (~(a ^ b) & (a ^ r) & s) != 0;
    case KF_SUB: return ((a ^ b) & (a ^ r) & s) != 0;
    case KF_LOGIC: return 0;
    case KF_INC: return (r & kmask(sz)) == s;
    case KF_DEC: return (r & kmask(sz)) == s - 1;
    case KF_NEG: return (a & kmask(sz)) == s;
    case KF_SHIFT: return (x >> 1) & 1;
    case KF_MUL: return x & 1;
    default: return (x & KFLAG_OF) != 0;
    }
}
static inline int kzf(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    (void)a; (void)b;
    if ((fk >> 2) == KF_EAGER) return (x & KFLAG_ZF) != 0;
    if ((fk >> 2) == KF_SUB) return (a & kmask(fk & 3)) == (b & kmask(fk & 3));
    return (r & kmask(fk & 3)) == 0;
}
static inline int ksf(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    (void)a; (void)b;
    if ((fk >> 2) == KF_EAGER) return (x & KFLAG_SF) != 0;
    return (r & ksign(fk & 3)) != 0;
}
static inline int kpf(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    (void)a; (void)b;
    if ((fk >> 2) == KF_EAGER) return (x & KFLAG_PF) != 0;
    return !__builtin_parity(r & 0xFFu);
}

enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };

static inline int kcond(int cc, int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    int sz = fk & 3;
    /* fast paths: cmp/sub and test/logic */
    if ((fk >> 2) == KF_SUB) {
        uint32_t m = kmask(sz);
        uint32_t ua = a & m, ub = b & m;
        int32_t sa = sz == 0 ? (int8_t)a : sz == 1 ? (int16_t)a : (int32_t)a;
        int32_t sb = sz == 0 ? (int8_t)b : sz == 1 ? (int16_t)b : (int32_t)b;
        switch (cc) {
        case CC_B: return ua < ub;
        case CC_AE: return ua >= ub;
        case CC_E: return ua == ub;
        case CC_NE: return ua != ub;
        case CC_BE: return ua <= ub;
        case CC_A: return ua > ub;
        case CC_L: return sa < sb;
        case CC_GE: return sa >= sb;
        case CC_LE: return sa <= sb;
        case CC_G: return sa > sb;
        default: break;
        }
    } else if ((fk >> 2) == KF_LOGIC) {
        uint32_t m = kmask(sz);
        int z = (r & m) == 0, s = (r & ksign(sz)) != 0;
        switch (cc) {
        case CC_O: return 0;
        case CC_NO: return 1;
        case CC_B: return 0;
        case CC_AE: return 1;
        case CC_E: return z;
        case CC_NE: return !z;
        case CC_BE: return z;
        case CC_A: return !z;
        case CC_S: case CC_L: return s;
        case CC_NS: case CC_GE: return !s;
        case CC_LE: return z || s;
        case CC_G: return !z && !s;
        default: break;
        }
    }
    switch (cc) {
    case CC_O: return kof(fk, a, b, r, x);
    case CC_NO: return !kof(fk, a, b, r, x);
    case CC_B: return kcf(fk, a, b, r, x);
    case CC_AE: return !kcf(fk, a, b, r, x);
    case CC_E: return kzf(fk, a, b, r, x);
    case CC_NE: return !kzf(fk, a, b, r, x);
    case CC_BE: return kcf(fk, a, b, r, x) || kzf(fk, a, b, r, x);
    case CC_A: return !kcf(fk, a, b, r, x) && !kzf(fk, a, b, r, x);
    case CC_S: return ksf(fk, a, b, r, x);
    case CC_NS: return !ksf(fk, a, b, r, x);
    case CC_P: return kpf(fk, a, b, r, x);
    case CC_NP: return !kpf(fk, a, b, r, x);
    case CC_L: return ksf(fk, a, b, r, x) != kof(fk, a, b, r, x);
    case CC_GE: return ksf(fk, a, b, r, x) == kof(fk, a, b, r, x);
    case CC_LE: return kzf(fk, a, b, r, x) || ksf(fk, a, b, r, x) != kof(fk, a, b, r, x);
    default: return !kzf(fk, a, b, r, x) && ksf(fk, a, b, r, x) == kof(fk, a, b, r, x);
    }
}

static inline uint32_t keflags(int fk, uint32_t a, uint32_t b, uint32_t r, uint32_t x) {
    if ((fk >> 2) == KF_EAGER) return (x & 0x8D5u) | 2u;
    return 2u | (kcf(fk, a, b, r, x) ? KFLAG_CF : 0) | (kpf(fk, a, b, r, x) ? KFLAG_PF : 0) |
           (kzf(fk, a, b, r, x) ? KFLAG_ZF : 0) | (ksf(fk, a, b, r, x) ? KFLAG_SF : 0) |
           (kof(fk, a, b, r, x) ? KFLAG_OF : 0);
}

/* ---------- x87 ---------- */
static inline double* kst(KCpu* c, int i) { return &c->st[(c->top + i) & 7]; }
/* x87 precision control: PC=00 (single) rounds arithmetic results to 24-bit mantissa.
 * Direct3D 9 puts the FPU in this mode unless the game asks for D3DCREATE_FPU_PRESERVE. */
static inline double kpc(const KCpu* c, double v) { return (c->fcw & 0x300) ? v : (double)(float)v; }
static inline void kfpush(KCpu* c, double v) {
    c->top = (c->top - 1) & 7;
    c->st[c->top] = v;
    c->ftag |= 1u << c->top;
    c->sti_ok &= ~(1u << c->top);
}
static inline double kfpop(KCpu* c) {
    double v = c->st[c->top];
    c->ftag &= ~(1u << c->top);
    c->top = (c->top + 1) & 7;
    return v;
}
static inline void kfcc(KCpu* c, double a, double b) { /* fcom: C3 C2 C0 */
    c->fsw &= ~0x4500;
    if (a != a || b != b) c->fsw |= 0x4500;
    else if (a < b) c->fsw |= 0x0100;
    else if (a == b) c->fsw |= 0x4000;
}
static inline uint32_t kfcomi(double a, double b) { /* eflags for fcomi */
    if (a != a || b != b) return KFLAG_ZF | KFLAG_PF | KFLAG_CF;
    if (a < b) return KFLAG_CF;
    if (a == b) return KFLAG_ZF;
    return 0;
}
static inline uint16_t kfnstsw(KCpu* c) { return (uint16_t)((c->fsw & ~0x3800u) | ((c->top & 7u) << 11)); }
static inline double kfround(KCpu* c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
static inline int32_t kfist32(KCpu* c, double v) {
    double r = kfround(c, v);
    if (!(r >= -2147483648.0 && r <= 2147483647.0)) return (int32_t)0x80000000;
    return (int32_t)r;
}
static inline int16_t kfist16(KCpu* c, double v) {
    double r = kfround(c, v);
    if (!(r >= -32768.0 && r <= 32767.0)) return (int16_t)0x8000;
    return (int16_t)r;
}
static inline int64_t kfist64(KCpu* c, double v) {
    double r = kfround(c, v);
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return (int64_t)0x8000000000000000ull;
    return (int64_t)r;
}
/* fild qword / fistp qword that keep all 64 bits when nothing changed the value in between */
static inline void kfild64(KCpu* c, int64_t q) {
    kfpush(c, (double)q);
    c->sti[c->top] = q;
    c->sti_ok |= 1u << c->top;
}
static inline int64_t kfistq(KCpu* c) {
    uint32_t t = c->top & 7;
    double v = c->st[t];
    if (((c->sti_ok >> t) & 1) && (double)c->sti[t] == v) return c->sti[t];
    return kfist64(c, v);
}
/* fbstp: st(0), rounded to a whole number, as 18 packed decimal digits and a sign byte; then popped */
static inline void kfbstp(KCpu* c, uint32_t ea) {
    double v = kfround(c, *kst(c, 0));
    uint8_t b[10] = {0};
    if (v < 0 || (v == 0 && signbit(v))) { b[9] = 0x80; v = -v; }
    if (!(v < 1e18)) {   /* too big, or not a number: the "indefinite" value */
        b[7] = 0xC0; b[8] = 0xFF; b[9] = 0xFF;
    } else {
        uint64_t n = (uint64_t)v;
        for (int i = 0; i < 9; ++i) { b[i] = (uint8_t)((n % 10) | ((n / 10 % 10) << 4)); n /= 100; }
    }
    memcpy(KMEM + ea, b, 10);
    kfpop(c);
}
static inline void kfxam(KCpu* c) {
    double v = *kst(c, 0);
    c->fsw &= ~0x4700;
    if (signbit(v)) c->fsw |= 0x0200;
    if (!(c->ftag & (1u << (c->top & 7)))) c->fsw |= 0x4100;      /* empty */
    else if (v != v) c->fsw |= 0x0100;                            /* NaN */
    else if (isinf(v)) c->fsw |= 0x0500;                          /* infinity */
    else if (v == 0) c->fsw |= 0x4000;                            /* zero */
    else if (v != 0 && __builtin_fabs(v) < 2.2250738585072014e-308) c->fsw |= 0x4400;  /* denormal (non-zero, below DBL_MIN) */
    else c->fsw |= 0x0400;                                        /* normal */
}

/* ---------- integer helpers (return result, write eager/shift flags to *fx) ---------- */
static inline int kbits(int sz) { return sz == 0 ? 8 : sz == 1 ? 16 : 32; }
static inline int32_t ksext(int sz, uint32_t v) { return sz == 0 ? (int8_t)v : sz == 1 ? (int16_t)v : (int32_t)v; }

static inline uint32_t kzsp(int sz, uint32_t r) {
    uint32_t f = 0;
    if ((r & kmask(sz)) == 0) f |= KFLAG_ZF;
    if (r & ksign(sz)) f |= KFLAG_SF;
    if (!__builtin_parity(r & 0xFF)) f |= KFLAG_PF;
    return f;
}
static inline uint32_t kadc(int sz, uint32_t a, uint32_t b, uint32_t cin, uint32_t* fx) {
    uint32_t m = kmask(sz);
    uint64_t wide = (uint64_t)(a & m) + (b & m) + (cin & 1);
    uint32_t r = (uint32_t)wide & m;
    uint32_t f = kzsp(sz, r);
    if (wide > m) f |= KFLAG_CF;
    if (~(a ^ b) & (a ^ r) & ksign(sz)) f |= KFLAG_OF;
    *fx = f;
    return r;
}
static inline uint32_t ksbb(int sz, uint32_t a, uint32_t b, uint32_t cin, uint32_t* fx) {
    uint32_t m = kmask(sz);
    uint64_t sub = (uint64_t)(b & m) + (cin & 1);
    uint32_t r = (uint32_t)((a & m) - sub) & m;
    uint32_t f = kzsp(sz, r);
    if ((uint64_t)(a & m) < sub) f |= KFLAG_CF;
    if ((a ^ b) & (a ^ r) & ksign(sz)) f |= KFLAG_OF;
    *fx = f;
    return r;
}
/* shifts: n is already masked to 0..31 and non-zero. fx bit0 = CF, bit1 = OF */
static inline uint32_t kshl(int sz, uint32_t v, uint32_t n, uint32_t* fx) {
    int bits = kbits(sz);
    uint32_t m = kmask(sz);
    uint32_t r = n >= 32 ? 0 : (v << n) & m;
    uint32_t cf = n <= (uint32_t)bits ? (v >> (bits - n)) & 1 : 0;
    uint32_t of = ((r & ksign(sz)) != 0) ^ cf;
    *fx = cf | (of << 1);
    return r;
}
static inline uint32_t kshr(int sz, uint32_t v, uint32_t n, uint32_t* fx) {
    uint32_t m = kmask(sz);
    v &= m;
    uint32_t r = v >> n;
    uint32_t cf = (v >> (n - 1)) & 1;
    uint32_t of = (v & ksign(sz)) != 0;
    *fx = cf | (of << 1);
    return r;
}
static inline uint32_t ksar(int sz, uint32_t v, uint32_t n, uint32_t* fx) {
    int32_t s = ksext(sz, v);
    uint32_t sh = n > 31 ? 31 : n;
    uint32_t r = (uint32_t)(s >> sh) & kmask(sz);
    uint32_t cf = (uint32_t)(s >> (sh - 1)) & 1;
    *fx = cf;
    return r;
}
static inline uint32_t krol(int sz, uint32_t v, uint32_t n, uint32_t* ef) {
    int bits = kbits(sz);
    uint32_t m = kmask(sz);
    v &= m;
    n %= bits;
    uint32_t r = n ? ((v << n) | (v >> (bits - n))) & m : v;
    uint32_t cf = r & 1;
    uint32_t of = ((r & ksign(sz)) != 0) ^ cf;
    *ef = (*ef & ~(KFLAG_CF | KFLAG_OF)) | cf | (of ? KFLAG_OF : 0);
    return r;
}
static inline uint32_t kror(int sz, uint32_t v, uint32_t n, uint32_t* ef) {
    int bits = kbits(sz);
    uint32_t m = kmask(sz);
    v &= m;
    n %= bits;
    uint32_t r = n ? ((v >> n) | (v << (bits - n))) & m : v;
    uint32_t cf = (r & ksign(sz)) != 0;
    uint32_t of = ((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1;
    *ef = (*ef & ~(KFLAG_CF | KFLAG_OF)) | cf | (of ? KFLAG_OF : 0);
    return r;
}
static inline uint32_t krcl(int sz, uint32_t v, uint32_t n, uint32_t* ef) {
    int bits = kbits(sz);
    uint32_t m = kmask(sz), cf = *ef & 1;
    v &= m;
    uint32_t one = (n == 1);
    n %= (bits + 1);
    while (n--) { uint32_t out = (v >> (bits - 1)) & 1; v = ((v << 1) | cf) & m; cf = out; }
    *ef = (*ef & ~KFLAG_CF) | cf;
    if (one) *ef = (*ef & ~KFLAG_OF) | ((((v >> (bits - 1)) & 1) ^ cf) ? KFLAG_OF : 0);
    return v;
}
static inline uint32_t krcr(int sz, uint32_t v, uint32_t n, uint32_t* ef) {
    int bits = kbits(sz);
    uint32_t m = kmask(sz), cf = *ef & 1;
    v &= m;
    uint32_t one = (n == 1);
    if (one) *ef = (*ef & ~KFLAG_OF) | ((((v >> (bits - 1)) & 1) ^ cf) ? KFLAG_OF : 0);
    n %= (bits + 1);
    while (n--) { uint32_t out = v & 1; v = (v >> 1) | (cf << (bits - 1)); cf = out; }
    *ef = (*ef & ~KFLAG_CF) | cf;
    return v;
}
static inline uint32_t kshld(uint32_t d, uint32_t s, uint32_t n, uint32_t* fx) {
    uint32_t r = (d << n) | (s >> (32 - n));
    *fx = ((d >> (32 - n)) & 1) | ((((r ^ d) >> 31) & 1) << 1);
    return r;
}
static inline uint32_t kshrd(uint32_t d, uint32_t s, uint32_t n, uint32_t* fx) {
    uint32_t r = (d >> n) | (s << (32 - n));
    *fx = ((d >> (n - 1)) & 1) | ((((r ^ d) >> 31) & 1) << 1);
    return r;
}

#ifdef __cplusplus
}
#endif
#endif
