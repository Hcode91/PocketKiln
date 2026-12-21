/* PocketKiln PS2 runtime - shared by recompiled Emotion Engine code (MIPS R5900, little-endian) and the runtime.
 * SPDX-License-Identifier: MIT
 *
 * Guest model: the EE with 32 MB of RAM (EE_RAM, reached at 0x00000000, 0x20000000, 0x30000000 and the kernel
 * segments), the 16 KB scratchpad at 0x70000000 (EE_SPR) and hardware registers reached through the runtime.
 * General registers are 128 bits; ordinary instructions use the low 64.
 */
#ifndef EE_RT_H
#define EE_RT_H

#ifdef KILN_FREESTANDING
typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __SIZE_TYPE__ size_t;
#define memcpy __builtin_memcpy
#define memset __builtin_memset
#define fabsf __builtin_fabsf
#define sqrtf __builtin_sqrtf
#define fmaxf __builtin_fmaxf
#define fminf __builtin_fminf
#define INT32_MIN (-2147483647 - 1)
#else
#include <stdint.h>
#include <string.h>
#include <math.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef union EeR {
    uint64_t d[2];
    int64_t sd[2];
    uint32_t w[4];
    int32_t sw[4];
    uint16_t h[8];
    int16_t sh[8];
    uint8_t b[16];
    int8_t sb[16];
    float f[4];
} EeR;

typedef struct Ee {
    EeR r[32];
    EeR hi, lo;          /* d[0]: HI / LO; d[1]: HI1 / LO1 */
    uint32_t sa;         /* the shift amount register (bits) */
    uint32_t ret;        /* where the last "jr ra" (or unwinding jump) went */
    int32_t budget;      /* backward branches left until the runtime looks at interrupts / threads */
    uint32_t fcr31;
    union { float f[32]; uint32_t u[32]; } fpr;
    float acc;
    uint32_t id;         /* the guest thread (or -1: an interrupt handler) */
    void* host;
} Ee;

typedef struct VuRegs {
    EeR vf[32];
    uint32_t vi[16];
    EeR acc;
    float q, p, i, r;
    uint32_t status, mac, clip;
    uint32_t tpc, cmsar;
} VuRegs;

typedef void (*EeFunc)(Ee*);
typedef struct EeTableEntry { uint32_t addr; EeFunc fn; } EeTableEntry;
/* code loaded at run time (an SNR2 overlay): its functions by offset, found in memory by its header */
typedef struct EeOverlay {
    const char* name;
    uint32_t size, code_end;
    uint32_t head[8];
    const EeTableEntry* table;
    const unsigned* table_n;
    uint32_t* base;
} EeOverlay;

extern uint8_t* EE_RAM;    /* 32 MB */
extern uint8_t* EE_SPR;    /* 16 KB */
extern VuRegs* EE_VU0;

#define SX32(x) ((uint64_t)(int64_t)(int32_t)(uint32_t)(x))
#define EE_TICK(c) do { if (__builtin_expect(--(c)->budget < 0, 0)) ee_tick(c); } while (0)
#if defined(__clang__)
#define EE_TAIL(f) __attribute__((musttail)) return f(c)
#else
#define EE_TAIL(f) do { f(c); return; } while (0)
#endif

/* runtime services */
void ee_tick(Ee* c);
void ee_call(Ee* c, uint32_t addr);          /* jalr / a call to code that isn't known: through the table */
void ee_jr(Ee* c, uint32_t addr);            /* jr to anything but ra: the function there, or an unwinding return */
void ee_syscall(Ee* c, uint32_t at);
void ee_break(Ee* c, uint32_t at);
void ee_unimpl(Ee* c, uint32_t at, const char* what);
int ee_hle(Ee* c, const char* name);         /* a function the player may do itself: 1 if it did (v0 and ret set) */
void ee_dyn(Ee* c, uint32_t at);             /* an instruction the game's run-time linker patched: done as it now is */
uint32_t ee_mfc0(Ee* c, int r);
void ee_mtc0(Ee* c, int r, uint32_t v);
void ee_ei(Ee* c);
uint32_t ee_eret(Ee* c);
void ee_di(Ee* c);
int ee_bc0(Ee* c);
int ee_bc2(Ee* c);
void vu0_macro(Ee* c, uint32_t insn);
uint32_t vu0_cfc2(Ee* c, int r);
void vu0_ctc2(Ee* c, int r, uint32_t v);
void ee_vu0_sync(Ee* c);
/* hardware, scratchpad mirrors, odd addresses */
uint32_t ee_read_slow(uint32_t a, int size);
uint64_t ee_read64_slow(uint32_t a);
void ee_read128_slow(uint32_t a, EeR* v);
void ee_write_slow(uint32_t a, uint32_t v, int size);
void ee_write64_slow(uint32_t a, uint64_t v);
void ee_write128_slow(uint32_t a, const EeR* v);

#define EE_RAMOK(a) (((a) & 0x1FFFFFFFu) < 0x02000000u)
#define EE_SPROK(a) (((a) >> 14) == (0x70000000u >> 14))

static inline uint8_t LB(uint32_t a) {
    if (__builtin_expect(EE_RAMOK(a), 1)) return EE_RAM[a & 0x1FFFFFF];
    if (EE_SPROK(a)) return EE_SPR[a & 0x3FFF];
    return (uint8_t)ee_read_slow(a, 1);
}
static inline uint16_t LH(uint32_t a) {
    uint16_t v;
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(&v, EE_RAM + (a & 0x1FFFFFE), 2); return v; }
    if (EE_SPROK(a)) { memcpy(&v, EE_SPR + (a & 0x3FFE), 2); return v; }
    return (uint16_t)ee_read_slow(a, 2);
}
static inline uint32_t LW(uint32_t a) {
    uint32_t v;
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(&v, EE_RAM + (a & 0x1FFFFFC), 4); return v; }
    if (EE_SPROK(a)) { memcpy(&v, EE_SPR + (a & 0x3FFC), 4); return v; }
    return ee_read_slow(a, 4);
}
static inline uint64_t LD(uint32_t a) {
    uint64_t v;
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(&v, EE_RAM + (a & 0x1FFFFF8), 8); return v; }
    if (EE_SPROK(a)) { memcpy(&v, EE_SPR + (a & 0x3FF8), 8); return v; }
    return ee_read64_slow(a);
}
static inline void LQ(uint32_t a, EeR* v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(v, EE_RAM + (a & 0x1FFFFF0), 16); return; }
    if (EE_SPROK(a)) { memcpy(v, EE_SPR + (a & 0x3FF0), 16); return; }
    ee_read128_slow(a & ~15u, v);
}
static inline void SB(uint32_t a, uint8_t v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { EE_RAM[a & 0x1FFFFFF] = v; return; }
    if (EE_SPROK(a)) { EE_SPR[a & 0x3FFF] = v; return; }
    ee_write_slow(a, v, 1);
}
static inline void SH(uint32_t a, uint16_t v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(EE_RAM + (a & 0x1FFFFFE), &v, 2); return; }
    if (EE_SPROK(a)) { memcpy(EE_SPR + (a & 0x3FFE), &v, 2); return; }
    ee_write_slow(a, v, 2);
}
static inline void SW(uint32_t a, uint32_t v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(EE_RAM + (a & 0x1FFFFFC), &v, 4); return; }
    if (EE_SPROK(a)) { memcpy(EE_SPR + (a & 0x3FFC), &v, 4); return; }
    ee_write_slow(a, v, 4);
}
static inline void SD(uint32_t a, uint64_t v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(EE_RAM + (a & 0x1FFFFF8), &v, 8); return; }
    if (EE_SPROK(a)) { memcpy(EE_SPR + (a & 0x3FF8), &v, 8); return; }
    ee_write64_slow(a, v);
}
static inline void SQ(uint32_t a, const EeR* v) {
    if (__builtin_expect(EE_RAMOK(a), 1)) { memcpy(EE_RAM + (a & 0x1FFFFF0), v, 16); return; }
    if (EE_SPROK(a)) { memcpy(EE_SPR + (a & 0x3FF0), v, 16); return; }
    ee_write128_slow(a & ~15u, v);
}

/* unaligned loads and stores (little-endian: LWL takes the high bytes) */
static inline void ee_lwl(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 3) * 8, w = LW(a & ~3u);
    uint32_t mask = 0x00FFFFFFu >> sh;
    if (rt) c->r[rt].d[0] = SX32(((uint32_t)c->r[rt].d[0] & mask) | (w << (24 - sh)));
}
static inline void ee_lwr(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 3) * 8, w = LW(a & ~3u);
    if (!rt) return;
    if (sh == 0) { c->r[rt].d[0] = SX32(w); return; }   /* the whole word: sign-extended */
    uint32_t mask = 0xFFFFFF00u << (24 - sh);
    c->r[rt].d[0] = (c->r[rt].d[0] & ~0xFFFFFFFFull) | (((uint32_t)c->r[rt].d[0] & mask) | (w >> sh));
}
static inline void ee_ldl(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(a & ~7u);
    uint64_t mask = sh == 56 ? 0 : 0x00FFFFFFFFFFFFFFull >> sh;
    if (rt) c->r[rt].d[0] = (c->r[rt].d[0] & mask) | (d << (56 - sh));
}
static inline void ee_ldr(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(a & ~7u);
    uint64_t mask = sh == 0 ? 0 : 0xFFFFFFFFFFFFFF00ull << (56 - sh);
    if (rt) c->r[rt].d[0] = (c->r[rt].d[0] & mask) | (d >> sh);
}
static inline void ee_swl(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 3) * 8, w = LW(a & ~3u), v = (uint32_t)c->r[rt].d[0];
    uint32_t mask = sh == 24 ? 0 : 0xFFFFFF00u << sh;
    SW(a & ~3u, (w & mask) | (v >> (24 - sh)));
}
static inline void ee_swr(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 3) * 8, w = LW(a & ~3u), v = (uint32_t)c->r[rt].d[0];
    uint32_t mask = sh == 0 ? 0 : 0x00FFFFFFu >> (24 - sh);
    SW(a & ~3u, (w & mask) | (v << sh));
}
static inline void ee_sdl(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(a & ~7u), v = c->r[rt].d[0];
    uint64_t mask = sh == 56 ? 0 : 0xFFFFFFFFFFFFFF00ull << sh;
    SD(a & ~7u, (d & mask) | (v >> (56 - sh)));
}
static inline void ee_sdr(Ee* c, uint32_t a, int rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(a & ~7u), v = c->r[rt].d[0];
    uint64_t mask = sh == 0 ? 0 : 0x00FFFFFFFFFFFFFFull >> (56 - sh);
    SD(a & ~7u, (d & mask) | (v << sh));
}

static inline void ee_div(uint64_t* lo, uint64_t* hi, int32_t s, int32_t t) {
    if (t == 0) { *lo = SX32(s < 0 ? 1 : -1); *hi = SX32(s); return; }
    if (s == INT32_MIN && t == -1) { *lo = SX32(INT32_MIN); *hi = 0; return; }
    *lo = SX32(s / t);
    *hi = SX32(s % t);
}
static inline void ee_divu(uint64_t* lo, uint64_t* hi, uint32_t s, uint32_t t) {
    if (t == 0) { *lo = SX32(0xFFFFFFFFu); *hi = SX32(s); return; }
    *lo = SX32(s / t);
    *hi = SX32(s % t);
}

/* the FPU: single precision without infinities or NaNs; results that overflow are the largest number */
static inline float fpu_clamp(float x) {
    uint32_t u;
    memcpy(&u, &x, 4);
    if (__builtin_expect((u & 0x7F800000u) == 0x7F800000u, 0)) { u = (u & 0x80000000u) | 0x7F7FFFFFu; memcpy(&x, &u, 4); }
    return x;
}
static inline float fpu_div(Ee* c, float a, float b) {
    if (__builtin_expect(b == 0.0f, 0)) {
        uint32_t ua, ub, u;
        memcpy(&ua, &a, 4);
        memcpy(&ub, &b, 4);
        u = ((ua ^ ub) & 0x80000000u) | 0x7F7FFFFFu;
        float r;
        memcpy(&r, &u, 4);
        (void)c;
        return r;
    }
    return fpu_clamp(a / b);
}
static inline int32_t fpu_cvtw(float x) {
    if (x >= 2147483648.0f) return 0x7FFFFFFF;
    if (x <= -2147483648.0f) return INT32_MIN;
    if (x != x) return 0x7FFFFFFF;
    return (int32_t)x;
}
#define FPU_C(c, v) do { if (v) (c)->fcr31 |= 0x800000u; else (c)->fcr31 &= ~0x800000u; } while (0)

#include "ee_mmi.h"

#ifdef __cplusplus
}
#endif
#endif
