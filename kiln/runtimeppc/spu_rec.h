/* PocketKiln PS3 runtime - SPU code recompiled to C (kiln/src/recomp_spu.cpp writes it; spu_interp.cpp runs it).
 * The SPU's registers and local store as C sees them (SpuCore extends this), and one small inline function per SPU
 * instruction, with the same results as the interpreter's. Recompiled code runs from s->pc and returns to the
 * interpreter at anything it doesn't do itself (channels, stop, interrupts), at the end of its code, or after
 * s->budget taken branches.
 * SPDX-License-Identifier: MIT */
#ifndef SPU_REC_H
#define SPU_REC_H
#include "ppu_rt.h"

#ifdef __cplusplus
namespace ps3 {
extern "C" {
#endif

#define SPU_LS_SIZE 0x40000u
typedef struct SpuState {
    PV r[128];
    uint32_t pc;
    int32_t budget;          /* taken branches left before recompiled code hands back */
    uint32_t code_written;   /* recompiled code stored into its own bytes */
    uint32_t ints;           /* interrupts enabled (the E / D flags of indirect branches, iret) */
    /* channels the SPU answers itself (the MFC, events): 0 leaves the instruction to the interpreter, 1 done, 2 (wrch)
     * done but new code came in over the running code */
    int (*rdch)(struct SpuState*, uint32_t ch, uint32_t* v);
    int (*wrch)(struct SpuState*, uint8_t* ls, uint32_t ch, uint32_t v);   /* (ls: s->ls; see SPU_FN) */
    int (*rchcnt)(struct SpuState*, uint32_t ch, uint32_t* v);
    uint32_t delta;          /* where the running section is, less where it was built for (a SPURS job goes anywhere) */
    uint32_t pad2_;
    uint8_t ls[SPU_LS_SIZE] __attribute__((aligned(16)));
} SpuState;

/* One executable section of an SPU program found in the game: where it goes in local store, its bytes, the recompiled
 * code for it, and which of its 16-byte lines (from lo rounded down to 16, a bit each) hold code: those must match
 * local store for the code to run (the rest is data the program changes). */
typedef struct SpuSection {
    uint32_t lo, hi;
    const uint8_t* code;
    void (*fn)(SpuState*);
    const uint8_t* lines;
    uint32_t ea;   /* where its bytes are in the game's memory (0: not known): a transfer from there tells where it went */
} SpuSection;

/* ---- the SPU's floating point, for both. The threads that run SPU code have denormals off in the host's own floating
 * point (SpuCore::run: they're zero to the SPU, going in and coming out), so nothing here looks for them.
 * The SPU has no infinities and no not-a-numbers: those bit patterns are just its largest numbers, and nothing times one
 * is nothing. So what goes into a sum is brought into range first. (A game's skinning multiplies weights of 0 by 1/0: as
 * NaN those vertices, the bent knees, were lost.) */
static inline float spu_in(float f) { uint32_t u; memcpy(&u, &f, 4); if ((u & 0x7F800000u) == 0x7F800000u) u = (u & 0x80000000u) | 0x7F7FFFFFu; memcpy(&f, &u, 4); return f; }
static inline float spu_out(float f) { return f; }
/* a number to compare as an integer (sign and size; denormals are 0) */
static inline int32_t spu_key(uint32_t v) { uint32_t u = v & 0x7FFFFFFFu, g = 0u - (v >> 31); u = u < 0x800000u ? 0 : u; return (int32_t)((u ^ g) - g); }
static inline float spu_rcp(float f) { return 1.0f / spu_in(f); }
static inline float spu_rsq(float f) { return 1.0f / sqrtf(fabsf(spu_in(f))); }

#ifdef __cplusplus
}
}
#endif

#ifndef __cplusplus
/* ---- the instructions (generated code only). A register is kept as the host has it: byte 0 of the SPU's (its most
 * significant) is byte 15 here, so words, halfwords and bytes are ordinary numbers in the host's vector registers, and
 * lane i of the SPU's is lane 3 - i (7 - i, 15 - i). Written with the compiler's own vectors, and with single ARM
 * instructions where C can't say what's meant; the phone's compiler has no arm_neon.h. */
#define SL(i) for (int i = 0; i < 4; ++i)
#define SH(i) for (int i = 0; i < 8; ++i)
#define SB(i) for (int i = 0; i < 16; ++i)
#define R(n) (s->r[n])
typedef uint8_t VU8 __attribute__((vector_size(16), may_alias));
typedef int8_t VS8 __attribute__((vector_size(16), may_alias));
typedef uint16_t VU16 __attribute__((vector_size(16), may_alias));
typedef int16_t VS16 __attribute__((vector_size(16), may_alias));
typedef uint32_t VU32 __attribute__((vector_size(16), may_alias));
typedef int32_t VS32 __attribute__((vector_size(16), may_alias));
typedef uint64_t VU64 __attribute__((vector_size(16), may_alias));
typedef float VF32 __attribute__((vector_size(16), may_alias));
#define RT(T, n) (*(T*)&s->r[n])
#define V32(x) ((VU32){(x), (x), (x), (x)})
#define V16(x) ((VU16){(x), (x), (x), (x), (x), (x), (x), (x)})
#define V8(x) ((VU8){(x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x), (x)})
#define SPU_IOTA ((VU8){0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15})
#if defined(__aarch64__)
#define SPU_ASM2(name, T, U, op) static inline T name(T a, U b) { T r; __asm__(op : "=w"(r) : "w"(a), "w"(b)); return r; }
SPU_ASM2(spu_tbl, VU8, VU8, "tbl %0.16b, {%1.16b}, %2.16b")          /* a[b[i]], 0 where b[i] > 15 */
SPU_ASM2(spu_ushl4, VU32, VU32, "ushl %0.4s, %1.4s, %2.4s")          /* left by the low byte of each, right when it's negative */
SPU_ASM2(spu_sshl4, VU32, VU32, "sshl %0.4s, %1.4s, %2.4s")
SPU_ASM2(spu_ushl8, VU16, VU16, "ushl %0.8h, %1.8h, %2.8h")
SPU_ASM2(spu_sshl8, VU16, VU16, "sshl %0.8h, %1.8h, %2.8h")
SPU_ASM2(spu_smin, VU32, VU32, "smin %0.4s, %1.4s, %2.4s")
SPU_ASM2(spu_umin, VU32, VU32, "umin %0.4s, %1.4s, %2.4s")
SPU_ASM2(spu_addpb, VU8, VU8, "addp %0.16b, %1.16b, %2.16b")
static inline VS32 spu_toint(VF32 a) { VS32 r; __asm__("fcvtzs %0.4s, %1.4s" : "=w"(r) : "w"(a)); return r; }   /* both keep to the range */
static inline VU32 spu_touint(VF32 a) { VU32 r; __asm__("fcvtzu %0.4s, %1.4s" : "=w"(r) : "w"(a)); return r; }
static inline VU8 spu_rev(VU8 a) { VU8 r; __asm__("rev64 %0.16b, %1.16b\n\text %0.16b, %0.16b, %0.16b, #8" : "=&w"(r) : "w"(a)); return r; }
#else   /* the desktop, where games are tried out */
#if defined(__SSSE3__)
typedef char SpuC16 __attribute__((vector_size(16)));
static inline VU8 spu_tbl(VU8 a, VU8 b) {   /* pshufb gives 0 where the top bit is set, so put it there for 16 and up */
    VU8 big = (VU8)(b > V8(15));
    return (VU8)__builtin_ia32_pshufb128((SpuC16)a, (SpuC16)(b | (big & V8(0x80))));
}
#else
static inline VU8 spu_tbl(VU8 a, VU8 b) { VU8 r; SB(i) r[i] = b[i] < 16 ? a[b[i]] : 0; return r; }
#endif
static inline VU32 spu_ushl4(VU32 a, VU32 b) { VU32 r; SL(i) { int n = (int8_t)b[i]; r[i] = n > 31 || n < -31 ? 0 : n >= 0 ? a[i] << n : a[i] >> -n; } return r; }
static inline VU32 spu_sshl4(VU32 a, VU32 b) { VU32 r; SL(i) { int n = (int8_t)b[i]; r[i] = n >= 0 ? (n > 31 ? 0 : a[i] << n) : (uint32_t)((int32_t)a[i] >> (n < -31 ? 31 : -n)); } return r; }
static inline VU16 spu_ushl8(VU16 a, VU16 b) { VU16 r; SH(i) { int n = (int8_t)b[i]; r[i] = n > 15 || n < -15 ? 0 : n >= 0 ? a[i] << n : a[i] >> -n; } return r; }
static inline VU16 spu_sshl8(VU16 a, VU16 b) { VU16 r; SH(i) { int n = (int8_t)b[i]; r[i] = n >= 0 ? (n > 15 ? 0 : a[i] << n) : (uint16_t)((int16_t)a[i] >> (n < -15 ? 15 : -n)); } return r; }
static inline VU32 spu_smin(VU32 a, VU32 b) { VU32 m = (VU32)((VS32)a < (VS32)b); return (a & m) | (b & ~m); }
static inline VU32 spu_umin(VU32 a, VU32 b) { VU32 m = (VU32)(a < b); return (a & m) | (b & ~m); }
static inline VU8 spu_addpb(VU8 a, VU8 b) { VU8 r; for (int i = 0; i < 8; ++i) { r[i] = a[2 * i] + a[2 * i + 1]; r[8 + i] = b[2 * i] + b[2 * i + 1]; } return r; }
static inline VS32 spu_toint(VF32 a) { VS32 r; SL(i) r[i] = a[i] != a[i] ? 0 : a[i] >= 2147483648.0f ? 0x7FFFFFFF : a[i] <= -2147483648.0f ? (int32_t)0x80000000u : (int32_t)a[i]; return r; }
static inline VU32 spu_touint(VF32 a) { VU32 r; SL(i) r[i] = !(a[i] > 0) ? 0 : a[i] >= 4294967296.0f ? 0xFFFFFFFFu : (uint32_t)a[i]; return r; }
static inline VU8 spu_rev(VU8 a) { return spu_tbl(a, V8(15) - SPU_IOTA); }
#endif

/* local store holds the SPU's bytes in order, so a quadword is turned round on its way in and out */
/* Each function takes the registers (s) and the local store (L, which is s->ls) as two things that don't overlap: a store
 * to one can't have changed the other, so the C compiler can keep registers in the phone's own, through whole loops. What
 * changes local store behind its back is a channel write (a transfer), which is given L for that reason. */
#define SPU_FN SpuState* restrict s, uint8_t* restrict L
#define spu_ldq(s, a, t) spu_ldq_l(s, L, (a), (t))
static inline void spu_ldq_l(SpuState* s, const uint8_t* L, uint32_t a, int t) { VU8 v; memcpy(&v, L + (a & (SPU_LS_SIZE - 16)), 16); RT(VU8, t) = spu_rev(v); }
/* a store; 1 when it wrote over this code's own instructions (the code goes back to the runtime, which looks again) */
static inline int spu_stq_c(SpuState* s, uint8_t* L, uint32_t a, int t, uint32_t lo, uint32_t hi, const uint8_t* lines) {
    a &= SPU_LS_SIZE - 16;
    VU8 v = spu_rev(RT(VU8, t));
    memcpy(L + a, &v, 16);
    uint32_t base = lo & ~15u;
    if (__builtin_expect(a - base < hi - base, 0)) {
        uint32_t l = (a - base) >> 4;
        if ((lines[l >> 3] >> (l & 7)) & 1) { s->code_written = a | 1; return 1; }
    }
    return 0;
}
#if defined(__clang__)
#define SPU_TAIL(f) __attribute__((musttail)) return f(s, L)
#else
#define SPU_TAIL(f) do { f(s, L); return; } while (0)
#endif

/* RRR */
static inline void spu_selb(SpuState* s, int t, int a, int b, int c) { VU64 C = RT(VU64, c); RT(VU64, t) = (RT(VU64, a) & ~C) | (RT(VU64, b) & C); }
static inline void spu_shufb(SpuState* s, int t, int a, int b, int c) {
    /* bytes 0-15 of the pattern are a's, 16-31 b's, 0x80 up are 00, 0xC0 up FF and 0xE0 up 80; the other bits don't count */
    static const VU8 K = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0x80, 0x80};
    VU8 C = RT(VU8, c), k = spu_tbl(K, C >> V8(4)), r;
    if (a == b) r = spu_tbl(RT(VU8, a), (C ^ V8(0x0F)) & V8(0x8F));
    else { VU8 x = (C ^ V8(0x1F)) & V8(0x9F); r = spu_tbl(RT(VU8, b), x) | spu_tbl(RT(VU8, a), x - V8(16)); }
    RT(VU8, t) = r | k;
}
/* the pattern that puts a byte, halfword, word or doubleword into the quadword at addr (cbd, chd, cwd, cdd) */
static inline void spu_ctrl(SpuState* s, int t, uint32_t addr, int size) {
    VU8 at = V8(15) - SPU_IOTA;   /* which of the SPU's bytes each is */
    VU8 d = at - V8((uint8_t)(addr & 15 & ~(uint32_t)(size - 1)));
    VU8 in = (VU8)(d < V8((uint8_t)size));
    RT(VU8, t) = (in & (d + V8(size >= 4 ? 0 : size == 2 ? 2 : 3))) | (~in & (at + V8(16)));
}
static inline VS32 spu_lo16(SpuState* s, int n) { return (VS32)(RT(VU32, n) << V32(16)) >> (VS32)V32(16); }
static inline VS32 spu_hi16(SpuState* s, int n) { return RT(VS32, n) >> (VS32)V32(16); }
static inline void spu_mpya(SpuState* s, int t, int a, int b, int c) { RT(VS32, t) = spu_lo16(s, a) * spu_lo16(s, b) + RT(VS32, c); }
/* a register going into a sum: infinities and NaNs as the largest number of their sign (as integers: the signed
 * smaller of it and the largest, then the unsigned smaller of that and the largest negative one) */
static inline VF32 spu_fin(SpuState* s, int n) { return (VF32)spu_umin(spu_smin(RT(VU32, n), V32(0x7F7FFFFFu)), V32(0xFF7FFFFFu)); }
static inline void spu_fnms(SpuState* s, int t, int a, int b, int c) { RT(VF32, t) = spu_fin(s, c) - spu_fin(s, a) * spu_fin(s, b); }
static inline void spu_fma(SpuState* s, int t, int a, int b, int c) { RT(VF32, t) = spu_fin(s, a) * spu_fin(s, b) + spu_fin(s, c); }
static inline void spu_fms(SpuState* s, int t, int a, int b, int c) { RT(VF32, t) = spu_fin(s, a) * spu_fin(s, b) - spu_fin(s, c); }

/* RI18 / RI16 immediates */
static inline void spu_ila(SpuState* s, int t, uint32_t v) { RT(VU32, t) = V32(v); }
static inline void spu_il(SpuState* s, int t, int32_t v) { RT(VU32, t) = V32((uint32_t)v); }
static inline void spu_ilh(SpuState* s, int t, uint32_t v) { RT(VU16, t) = V16((uint16_t)v); }
static inline void spu_ilhu(SpuState* s, int t, uint32_t v) { RT(VU32, t) = V32(v << 16); }
static inline void spu_iohl(SpuState* s, int t, uint32_t v) { RT(VU32, t) |= V32(v); }
static inline void spu_fsmbi(SpuState* s, int t, uint32_t v) { VU8 r; SB(i) r[i] = (v >> i) & 1 ? 0xFF : 0; RT(VU8, t) = r; }

/* RI10 */
#define RI10_W(name, T, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { T A = RT(T, a), I = (T)V32((uint32_t)i10); RT(T, t) = (T)(expr); }
#define RI10_H(name, T, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { T A = RT(T, a), I = (T)V16((uint16_t)i10); RT(T, t) = (T)(expr); }
#define RI10_B(name, T, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { T A = RT(T, a), I = (T)V8((uint8_t)i10); RT(T, t) = (T)(expr); }
RI10_W(ai, VU32, A + I)
RI10_H(ahi, VU16, A + I)
RI10_W(sfi, VU32, I - A)
RI10_H(sfhi, VU16, I - A)
RI10_W(andi, VU32, A & I)
RI10_H(andhi, VU16, A & I)
RI10_B(andbi, VU8, A & I)
RI10_W(ori, VU32, A | I)
RI10_H(orhi, VU16, A | I)
RI10_B(orbi, VU8, A | I)
RI10_W(xori, VU32, A ^ I)
RI10_H(xorhi, VU16, A ^ I)
RI10_B(xorbi, VU8, A ^ I)
RI10_W(mpyi, VS32, ((void)A, spu_lo16(s, a) * I))
RI10_W(mpyui, VU32, (A & V32(0xFFFF)) * (I & V32(0xFFFF)))
RI10_W(ceqi, VU32, A == I)
RI10_H(ceqhi, VU16, A == I)
RI10_B(ceqbi, VU8, A == I)
RI10_W(cgti, VS32, A > I)
RI10_H(cgthi, VS16, A > I)
RI10_B(cgtbi, VS8, A > I)
RI10_W(clgti, VU32, A > I)
RI10_H(clgthi, VU16, A > I)
RI10_B(clgtbi, VU8, A > I)

/* RR */
#define RR_V(name, T, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { T A = RT(T, a), B = RT(T, b), T0 = RT(T, t); (void)A; (void)B; (void)T0; RT(T, t) = (T)(expr); }
#define W1 V32(1)
RR_V(a, VU32, A + B)
RR_V(ah, VU16, A + B)
RR_V(sf, VU32, B - A)
RR_V(sfh, VU16, B - A)
RR_V(cg, VU32, (VU32)(A + B < A) & W1)
RR_V(bg, VU32, (VU32)(B >= A) & W1)
RR_V(addx, VU32, A + B + (T0 & W1))
RR_V(sfx, VU32, B - A - (~T0 & W1))
RR_V(cgx, VU32, ((VU32)(A + B < A) | (VU32)(A + B + (T0 & W1) < A + B)) & W1)
RR_V(bgx, VU32, ((VU32)(B > A) | ((VU32)(B == A) & T0)) & W1)
RR_V(mpy, VS32, spu_lo16(s, a) * spu_lo16(s, b))
RR_V(mpyu, VU32, (A & V32(0xFFFF)) * (B & V32(0xFFFF)))
RR_V(mpyh, VU32, ((A >> V32(16)) * B) << V32(16))
RR_V(mpyhh, VS32, spu_hi16(s, a) * spu_hi16(s, b))
RR_V(mpyhhu, VU32, (A >> V32(16)) * (B >> V32(16)))
RR_V(mpys, VS32, (spu_lo16(s, a) * spu_lo16(s, b)) >> (VS32)V32(16))
RR_V(mpyhha, VS32, T0 + spu_hi16(s, a) * spu_hi16(s, b))
RR_V(mpyhhau, VU32, T0 + (A >> V32(16)) * (B >> V32(16)))
RR_V(and_, VU64, A & B)
RR_V(andc, VU64, A & ~B)
RR_V(or_, VU64, A | B)
RR_V(orc, VU64, A | ~B)
RR_V(xor_, VU64, A ^ B)
RR_V(nand, VU64, ~(A & B))
RR_V(nor, VU64, ~(A | B))
RR_V(eqv, VU64, ~(A ^ B))
RR_V(avgb, VU8, (A | B) - ((A ^ B) >> V8(1)))
RR_V(absdb, VU8, ((A - B) & (VU8)(A > B)) | ((B - A) & ~(VU8)(A > B)))
RR_V(ceq, VU32, A == B)
RR_V(ceqh, VU16, A == B)
RR_V(ceqb, VU8, A == B)
RR_V(cgt, VS32, A > B)
RR_V(cgth, VS16, A > B)
RR_V(cgtb, VS8, A > B)
RR_V(clgt, VU32, A > B)
RR_V(clgth, VU16, A > B)
RR_V(clgtb, VU8, A > B)
RR_V(shl, VU32, spu_ushl4(A, B & V32(63)))
RR_V(shlh, VU16, spu_ushl8(A, B & V16(31)))
RR_V(rot, VU32, spu_ushl4(A, B & V32(31)) | spu_ushl4(A, (B & V32(31)) - V32(32)))
RR_V(roth, VU16, spu_ushl8(A, B & V16(15)) | spu_ushl8(A, (B & V16(15)) - V16(16)))
RR_V(rotm, VU32, spu_ushl4(A, V32(0) - ((V32(0) - B) & V32(63))))
RR_V(rothm, VU16, spu_ushl8(A, V16(0) - ((V16(0) - B) & V16(31))))
RR_V(rotma, VU32, spu_sshl4(A, V32(0) - ((V32(0) - B) & V32(63))))
RR_V(rotmah, VU16, spu_sshl8(A, V16(0) - ((V16(0) - B) & V16(31))))
#define RR_F(name, T, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { VF32 A = spu_fin(s, a), B = spu_fin(s, b); RT(T, t) = (T)(expr); }
#define SPU_ABS(x) ((VF32)((VU32)(x) & V32(0x7FFFFFFFu)))
RR_F(fa, VF32, A + B)
RR_F(fs, VF32, A - B)
RR_F(fm, VF32, (A * B + (VF32){0, 0, 0, 0}))   /* (nothing times something negative is 0, not -0: its sign is looked at) */
RR_F(fceq, VU32, A == B)
RR_F(fcgt, VU32, A > B)
RR_F(fcmeq, VU32, SPU_ABS(A) == SPU_ABS(B))
RR_F(fcmgt, VU32, SPU_ABS(A) > SPU_ABS(B))
/* the estimates are the whole answer, which fi (it would refine them) passes on */
static inline void spu_frest(SpuState* s, int t, int a) { RT(VF32, t) = (VF32){1, 1, 1, 1} / spu_fin(s, a); }
static inline void spu_frsqest(SpuState* s, int t, int a) { VF32 A = SPU_ABS(spu_fin(s, a)), r; SL(i) r[i] = sqrtf(A[i]); RT(VF32, t) = (VF32){1, 1, 1, 1} / r; }
static inline void spu_fi(SpuState* s, int t, int a, int b) { (void)a; R(t) = R(b); }
#define DBL_OP(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { PV A = R(a), B = R(b), T = R(t), r; \
    for (int i = 0; i < 2; ++i) { double x, y, z, v; memcpy(&x, &A.u64[i], 8); memcpy(&y, &B.u64[i], 8); memcpy(&z, &T.u64[i], 8); (void)z; v = (expr); memcpy(&r.u64[i], &v, 8); } R(t) = r; }
DBL_OP(dfa, x + y)
DBL_OP(dfs, x - y)
DBL_OP(dfm, x * y)
DBL_OP(dfma, x * y + z)
DBL_OP(dfms, x * y - z)
DBL_OP(dfnms, z - x * y)
DBL_OP(dfnma, -(x * y + z))
static inline void spu_fesd(SpuState* s, int t, int a) { PV A = R(a), r; for (int i = 0; i < 2; ++i) { double d = VF(A, 2 * i); memcpy(&r.u64[1 - i], &d, 8); } R(t) = r; }
static inline void spu_frds(SpuState* s, int t, int a) { PV A = R(a), r; memset(&r, 0, 16); for (int i = 0; i < 2; ++i) { double d; memcpy(&d, &A.u64[1 - i], 8); VF(r, 2 * i) = (float)d; } R(t) = r; }

/* RR one operand */
static inline void spu_w0(SpuState* s, int t, uint32_t v) { RT(VU32, t) = (VU32){0, 0, 0, v}; }   /* v in the preferred slot, the rest 0 */
static inline void spu_orx(SpuState* s, int t, int a) { VU64 A = RT(VU64, a); uint64_t x = A[0] | A[1]; spu_w0(s, t, (uint32_t)(x | x >> 32)); }
static inline void spu_clz_(SpuState* s, int t, int a) { VU32 A = RT(VU32, a), r; SL(i) r[i] = A[i] ? (uint32_t)__builtin_clz(A[i]) : 32; RT(VU32, t) = r; }
static inline void spu_cntb(SpuState* s, int t, int a) {
    VU8 x = RT(VU8, a);
    x = x - ((x >> V8(1)) & V8(0x55));
    x = (x & V8(0x33)) + ((x >> V8(2)) & V8(0x33));
    RT(VU8, t) = (x + (x >> V8(4))) & V8(15);
}
static inline VU32 spu_sum4(VU8 a) { VU16 h = ((VU16)a & V16(0xFF)) + ((VU16)a >> V16(8)); return ((VU32)h & V32(0xFFFF)) + ((VU32)h >> V32(16)); }
static inline void spu_sumb(SpuState* s, int t, int a, int b) { RT(VU32, t) = spu_sum4(RT(VU8, a)) | (spu_sum4(RT(VU8, b)) << V32(16)); }
static inline void spu_xsbh(SpuState* s, int t, int a) { RT(VS16, t) = (VS16)(RT(VU16, a) << V16(8)) >> (VS16)V16(8); }
static inline void spu_xshw(SpuState* s, int t, int a) { RT(VS32, t) = spu_lo16(s, a); }
static inline void spu_xswd(SpuState* s, int t, int a) { VU64 A = RT(VU64, a); RT(VU64, t) = (VU64){(uint64_t)(int64_t)(int32_t)A[0], (uint64_t)(int64_t)(int32_t)A[1]}; }
/* the lowest bit of each word, halfword or byte gathered into a number, and spread out again */
static inline void spu_gb(SpuState* s, int t, int a) { VU64 A = RT(VU64, a) & (VU64){0x0000000100000001ull, 0x0000000100000001ull}; uint64_t x = A[0] | A[1] << 2; spu_w0(s, t, (uint32_t)((x | x >> 31) & 15)); }
static inline uint32_t spu_gather(VU8 on) {   /* a bit for each byte that is FF */
    VU8 m = on & (VU8){1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    m = spu_addpb(m, m); m = spu_addpb(m, m); m = spu_addpb(m, m);
    return ((VU16)m)[0];
}
static inline void spu_gbb(SpuState* s, int t, int a) { spu_w0(s, t, spu_gather((VU8)((RT(VU8, a) & V8(1)) != V8(0)))); }
static inline void spu_gbh(SpuState* s, int t, int a) {
    VU8 on = (VU8)((RT(VU16, a) & V16(1)) != V16(0)), m = on & (VU8){1, 0, 2, 0, 4, 0, 8, 0, 16, 0, 32, 0, 64, 0, 128, 0};
    m = spu_addpb(m, m); m = spu_addpb(m, m); m = spu_addpb(m, m); m = spu_addpb(m, m);
    spu_w0(s, t, m[0]);
}
static inline void spu_fsm(SpuState* s, int t, int a) { VU32 K = {1, 2, 4, 8}; RT(VU32, t) = (VU32)((V32(VW(R(a), 0)) & K) != V32(0)); }
static inline void spu_fsmh(SpuState* s, int t, int a) { VU16 K = {1, 2, 4, 8, 16, 32, 64, 128}; RT(VU16, t) = (VU16)((V16((uint16_t)VW(R(a), 0)) & K) != V16(0)); }
static inline void spu_fsmb(SpuState* s, int t, int a) {
    VU8 K = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint32_t m = VW(R(a), 0);
    VU8 v = (VU8)(VU64){(m & 0xFF) * 0x0101010101010101ull, ((m >> 8) & 0xFF) * 0x0101010101010101ull};
    RT(VU8, t) = (VU8)((v & K) != V8(0));
}

/* RI7 shifts and rotates: by how much is known here */
#define RI7_V(name, T, V, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i7) { T A = RT(T, a); uint32_t n = (uint32_t)i7, m = 0u - (uint32_t)i7; (void)n; (void)m; RT(T, t) = (T)(expr); }
RI7_V(shli, VU32, V32, (n & 63) > 31 ? V32(0) : A << V32(n & 31))
RI7_V(shlhi, VU16, V16, (n & 31) > 15 ? V16(0) : A << V16(n & 15))
RI7_V(roti, VU32, V32, (n & 31) ? (A << V32(n & 31)) | (A >> V32(32 - (n & 31))) : A)
RI7_V(rothi, VU16, V16, (n & 15) ? (A << V16(n & 15)) | (A >> V16(16 - (n & 15))) : A)
RI7_V(rotmi, VU32, V32, (m & 63) > 31 ? V32(0) : A >> V32(m & 31))
RI7_V(rothmi, VU16, V16, (m & 31) > 15 ? V16(0) : A >> V16(m & 15))
RI7_V(rotmai, VS32, V32, A >> (VS32)V32((m & 63) > 31 ? 31 : m & 31))
RI7_V(rotmahi, VS16, V16, A >> (VS16)V16((m & 31) > 15 ? 15 : m & 15))

/* quadword shifts / rotates: n is the amount (bits or bytes, already worked out) */
static inline VU8 spu_qby(VU8 a, uint32_t n) { return spu_tbl(a, SPU_IOTA - V8((uint8_t)n)); }   /* up by n bytes (down when it's negative), 0s coming in */
static inline void spu_qshl_bytes(SpuState* s, int t, int a, uint32_t n) { RT(VU8, t) = spu_qby(RT(VU8, a), n & 31); }
static inline void spu_qshr_bytes(SpuState* s, int t, int a, uint32_t n) { RT(VU8, t) = spu_qby(RT(VU8, a), 0u - (n & 31)); }
static inline void spu_qrot_bytes(SpuState* s, int t, int a, uint32_t n) { RT(VU8, t) = spu_tbl(RT(VU8, a), (SPU_IOTA - V8((uint8_t)n)) & V8(15)); }
static inline VU64 spu_qup(VU64 a, uint32_t n) { return (a << (VU64){n, n}) | ((((VU64)spu_qby((VU8)a, 8)) >> (VU64){1, 1}) >> (VU64){63 - n, 63 - n}); }   /* by n < 64 bits */
static inline void spu_qshl_bits(SpuState* s, int t, int a, uint32_t n) { RT(VU64, t) = spu_qup(RT(VU64, a), n & 7); }
static inline void spu_qshr_bits(SpuState* s, int t, int a, uint32_t n) {
    VU64 A = RT(VU64, a); n &= 7;
    RT(VU64, t) = (A >> (VU64){n, n}) | ((((VU64)spu_qby((VU8)A, 0u - 8u)) << (VU64){1, 1}) << (VU64){63 - n, 63 - n});
}
static inline void spu_qrot_bits(SpuState* s, int t, int a, uint32_t n) {
    VU64 A = RT(VU64, a), B = {A[1], A[0]}; n &= 7;
    RT(VU64, t) = (A << (VU64){n, n}) | ((B >> (VU64){1, 1}) >> (VU64){63 - n, 63 - n});
}

/* RI8 conversions: times a power of two and rounded toward zero (both ways round, the scale is known here) */
static inline void spu_cflts(SpuState* s, int t, int a, int i8) { float k = i8 >= 46 ? (float)__builtin_ldexp(1.0, 173 - i8) : 3.4e38f; RT(VS32, t) = spu_toint(spu_fin(s, a) * (VF32){k, k, k, k}); }
static inline void spu_cfltu(SpuState* s, int t, int a, int i8) { float k = i8 >= 46 ? (float)__builtin_ldexp(1.0, 173 - i8) : 3.4e38f; RT(VU32, t) = spu_touint(spu_fin(s, a) * (VF32){k, k, k, k}); }
static inline void spu_csflt(SpuState* s, int t, int a, int i8) { float k = (float)__builtin_ldexp(1.0, i8 - 155); VS32 A = RT(VS32, a); VF32 r; SL(i) r[i] = (float)A[i]; RT(VF32, t) = r * (VF32){k, k, k, k}; }
static inline void spu_cuflt(SpuState* s, int t, int a, int i8) { float k = (float)__builtin_ldexp(1.0, i8 - 155); VU32 A = RT(VU32, a); VF32 r; SL(i) r[i] = (float)A[i]; RT(VF32, t) = r * (VF32){k, k, k, k}; }

static inline void spu_link(SpuState* s, int t, uint32_t next) { spu_w0(s, t, next); }
/* an indirect branch's E (enable) / D (disable) interrupt flags. Enabling hands back to the runtime at the branch
 * (budget 0: its target), which takes a pending interrupt there, as the interpreter would */
static inline void spu_ints(SpuState* s, uint32_t w) {
    if (w & 0x40000) {
        /* one waiting already (what the count of the event channel says): back to the runtime, which takes it. Otherwise
           on, with only a short way until the runtime looks again */
        uint32_t v = 0;
        s->ints = 1;
        s->rchcnt(s, 0, &v);
        s->budget = v ? 0 : s->budget < 256 ? s->budget : 256;
    }
    if (w & 0x80000) { s->ints = 0; s->budget = 4096; }
}
#endif /* !__cplusplus */

#endif
