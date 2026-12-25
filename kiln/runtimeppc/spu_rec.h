/* PocketKiln PS3 runtime - SPU code recompiled to C (kiln/src/recomp_spu.cpp writes it; spu_interp.cpp runs it).
 * The SPU's registers and local store as C sees them (SpuCore extends this), and one small inline function per SPU
 * instruction, with the same results as the interpreter's. Recompiled code runs from s->pc and returns to the
 * interpreter at anything it doesn't do itself (channels, stop, interrupts), at the end of its code, or after
 * s->budget taken branches.
 * SPDX-License-Identifier: MIT */
#ifndef SPU_REC_H
#define SPU_REC_H
#include "ppu_rt.h"
#include <math.h>
#include <string.h>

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
    int (*wrch)(struct SpuState*, uint32_t ch, uint32_t v);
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

/* ---- the SPU's floating point, for both */
static inline float spu_ftz(float f) {   /* as the interpreter's ftz: denormals to zero, any NaN the same one */
    uint32_t u; memcpy(&u, &f, 4);
    if ((u & 0x7F800000u) == 0) return f < 0 ? -0.0f : 0.0f;
    if (f != f) { u = 0x7FC00000u; memcpy(&f, &u, 4); }
    return f;
}
/* The SPU has no infinities and no not-a-numbers: what would be one is just its largest number, and nothing times it is
 * nothing. (A game's skinning multiplies weights of 0 by 1/0: as NaN those vertices, the bent knees, were lost.)
 * The plain sum is right unless a result comes out as one of those, which is seldom: then again with the inputs brought
 * into range. */
static inline float spu_in(float f) { uint32_t u; memcpy(&u, &f, 4); if ((u & 0x7F800000u) == 0x7F800000u) u = (u & 0x80000000u) | 0x7F7FFFFFu; memcpy(&f, &u, 4); return f; }
static inline float spu_out(float f) { return spu_in(spu_ftz(f)); }
/* a number to compare as an integer (sign and size; denormals are 0) */
static inline int32_t spu_key(uint32_t v) { uint32_t u = v & 0x7FFFFFFFu, g = 0u - (v >> 31); u = u < 0x800000u ? 0 : u; return (int32_t)((u ^ g) - g); }
static inline float spu_rcp(float f) { return spu_out(1.0f / spu_in(f)); }
static inline float spu_rsq(float f) { return spu_out(1.0f / sqrtf(fabsf(spu_in(f)))); }

#ifdef __cplusplus
}
}
#endif

#ifndef __cplusplus
/* ---- the instructions (generated code only) */
#define SL(i) for (int i = 0; i < 4; ++i)
#define SH(i) for (int i = 0; i < 8; ++i)
#define SB(i) for (int i = 0; i < 16; ++i)
#define R(n) (s->r[n])
static inline int32_t spu_sx(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }
static inline void spu_ldq(SpuState* s, uint32_t a, int t) { const uint8_t* p = s->ls + (a & (SPU_LS_SIZE - 16)); PV v; for (int i = 0; i < 16; ++i) v.u8[15 - i] = p[i]; R(t) = v; }
/* a store; 1 when it wrote over this code's own instructions (the code goes back to the runtime, which looks again) */
static inline int spu_stq_c(SpuState* s, uint32_t a, int t, uint32_t lo, uint32_t hi, const uint8_t* lines) {
    a &= SPU_LS_SIZE - 16;
    uint8_t* p = s->ls + a; PV v = R(t); for (int i = 0; i < 16; ++i) p[i] = v.u8[15 - i];
    uint32_t base = lo & ~15u;
    if (a >= base && a < hi) {
        uint32_t l = (a - base) >> 4;
        if ((lines[l >> 3] >> (l & 7)) & 1) { s->code_written = 1; return 1; }
    }
    return 0;
}
#if defined(__clang__)
#define SPU_TAIL(f) __attribute__((musttail)) return f(s)
#else
#define SPU_TAIL(f) do { f(s); return; } while (0)
#endif
typedef unsigned __int128 spu_u128;
static inline spu_u128 spu_q(PV v) { return ((spu_u128)v.u64[1] << 64) | v.u64[0]; }
static inline PV spu_setq(spu_u128 x) { PV v; v.u64[0] = (uint64_t)x; v.u64[1] = (uint64_t)(x >> 64); return v; }
static inline PV spu_ctrl(uint32_t addr, int size) {
    PV r; for (int i = 0; i < 16; ++i) VB(r, i) = (uint8_t)(0x10 + i);
    uint32_t off = addr & 15 & ~(uint32_t)(size - 1);
    for (int i = 0; i < size; ++i) VB(r, off + i) = (uint8_t)((size == 8 ? 0 : size == 4 ? 0 : size == 2 ? 2 : 3) + i);
    return r;
}
static inline uint32_t spu_clz(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32; }

/* RRR */
static inline void spu_selb(SpuState* s, int t, int a, int b, int c) { PV r; for (int i = 0; i < 2; ++i) r.u64[i] = (R(a).u64[i] & ~R(c).u64[i]) | (R(b).u64[i] & R(c).u64[i]); R(t) = r; }
static inline void spu_shufb(SpuState* s, int t, int a, int b, int c) {
    PV A = R(a), B = R(b), C = R(c), r;
    for (int i = 0; i < 16; ++i) {
        uint8_t x = VB(C, i), v;
        if (x & 0x80) v = (x & 0xE0) == 0xC0 ? 0xFF : (x & 0xE0) == 0xE0 ? 0x80 : 0x00;
        else { x &= 0x1F; v = x < 16 ? VB(A, x) : VB(B, x - 16); }
        VB(r, i) = v;
    }
    R(t) = r;
}
static inline void spu_mpya(SpuState* s, int t, int a, int b, int c) { PV r; SL(i) r.s32[i] = (int32_t)(int16_t)R(a).u32[i] * (int16_t)R(b).u32[i] + R(c).s32[i]; R(t) = r; }
static inline int spu_wide(const PV* v) {
    uint32_t m = 0;
    SL(i) m |= (v->u32[i] & 0x7F800000u) == 0x7F800000u ? 1u : 0u;
    return __builtin_expect(m != 0, 0);
}
static inline void spu_fnms(SpuState* s, int t, int a, int b, int c) { PV r; SL(i) r.f32[i] = spu_ftz(R(c).f32[i] - R(a).f32[i] * R(b).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(c).f32[i]) - spu_in(R(a).f32[i]) * spu_in(R(b).f32[i])); R(t) = r; }
static inline void spu_fma(SpuState* s, int t, int a, int b, int c) { PV r; SL(i) r.f32[i] = spu_ftz(R(a).f32[i] * R(b).f32[i] + R(c).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(a).f32[i]) * spu_in(R(b).f32[i]) + spu_in(R(c).f32[i])); R(t) = r; }
static inline void spu_fms(SpuState* s, int t, int a, int b, int c) { PV r; SL(i) r.f32[i] = spu_ftz(R(a).f32[i] * R(b).f32[i] - R(c).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(a).f32[i]) * spu_in(R(b).f32[i]) - spu_in(R(c).f32[i])); R(t) = r; }

/* RI18 / RI16 immediates */
static inline void spu_ila(SpuState* s, int t, uint32_t v) { SL(i) R(t).u32[i] = v; }
static inline void spu_il(SpuState* s, int t, int32_t v) { SL(i) R(t).s32[i] = v; }
static inline void spu_ilh(SpuState* s, int t, uint32_t v) { SH(i) R(t).u16[i] = (uint16_t)v; }
static inline void spu_ilhu(SpuState* s, int t, uint32_t v) { SL(i) R(t).u32[i] = v << 16; }
static inline void spu_iohl(SpuState* s, int t, uint32_t v) { SL(i) R(t).u32[i] |= v; }
static inline void spu_fsmbi(SpuState* s, int t, uint32_t v) { PV r; SB(i) VB(r, i) = (v >> (15 - i)) & 1 ? 0xFF : 0; R(t) = r; }

/* RI10 */
#define RI10_W(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { PV A = R(a), r; SL(i) r.u32[i] = (expr); R(t) = r; }
#define RI10_H(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { PV A = R(a), r; SH(i) r.u16[i] = (uint16_t)(expr); R(t) = r; }
#define RI10_B(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i10) { PV A = R(a), r; SB(i) r.u8[i] = (uint8_t)(expr); R(t) = r; }
RI10_W(ai, A.u32[i] + (uint32_t)i10)
RI10_H(ahi, A.u16[i] + i10)
RI10_W(sfi, (uint32_t)i10 - A.u32[i])
RI10_H(sfhi, i10 - A.u16[i])
RI10_W(andi, A.u32[i] & (uint32_t)i10)
RI10_H(andhi, A.u16[i] & (uint16_t)i10)
RI10_B(andbi, A.u8[i] & (uint8_t)i10)
RI10_W(ori, A.u32[i] | (uint32_t)i10)
RI10_H(orhi, A.u16[i] | (uint16_t)i10)
RI10_B(orbi, A.u8[i] | (uint8_t)i10)
RI10_W(xori, A.u32[i] ^ (uint32_t)i10)
RI10_H(xorhi, A.u16[i] ^ (uint16_t)i10)
RI10_B(xorbi, A.u8[i] ^ (uint8_t)i10)
RI10_W(mpyi, (uint32_t)((int32_t)(int16_t)A.u32[i] * i10))
RI10_W(mpyui, (uint32_t)(uint16_t)A.u32[i] * (uint16_t)i10)
RI10_W(ceqi, A.s32[i] == i10 ? ~0u : 0)
RI10_H(ceqhi, A.s16[i] == (int16_t)i10 ? 0xFFFF : 0)
RI10_B(ceqbi, A.u8[i] == (uint8_t)i10 ? 0xFF : 0)
RI10_W(cgti, A.s32[i] > i10 ? ~0u : 0)
RI10_H(cgthi, A.s16[i] > (int16_t)i10 ? 0xFFFF : 0)
RI10_B(cgtbi, A.s8[i] > (int8_t)i10 ? 0xFF : 0)
RI10_W(clgti, A.u32[i] > (uint32_t)i10 ? ~0u : 0)
RI10_H(clgthi, A.u16[i] > (uint16_t)i10 ? 0xFFFF : 0)
RI10_B(clgtbi, A.u8[i] > (uint8_t)i10 ? 0xFF : 0)

/* RR */
#define RR_W(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { PV A = R(a), B = R(b), T = R(t), r; (void)T; SL(i) r.u32[i] = (expr); R(t) = r; }
#define RR_H(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { PV A = R(a), B = R(b), r; SH(i) r.u16[i] = (uint16_t)(expr); R(t) = r; }
#define RR_B(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { PV A = R(a), B = R(b), r; SB(i) r.u8[i] = (uint8_t)(expr); R(t) = r; }
#define RR_D(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int b) { PV A = R(a), B = R(b), r; for (int i = 0; i < 2; ++i) r.u64[i] = (expr); R(t) = r; }
RR_W(a, A.u32[i] + B.u32[i])
RR_H(ah, A.u16[i] + B.u16[i])
RR_W(sf, B.u32[i] - A.u32[i])
RR_H(sfh, B.u16[i] - A.u16[i])
RR_W(cg, (uint32_t)(((uint64_t)A.u32[i] + B.u32[i]) >> 32))
RR_W(bg, B.u32[i] >= A.u32[i] ? 1u : 0u)
RR_W(addx, A.u32[i] + B.u32[i] + (T.u32[i] & 1))
RR_W(sfx, B.u32[i] - A.u32[i] - (1 - (T.u32[i] & 1)))
RR_W(cgx, (uint32_t)(((uint64_t)A.u32[i] + B.u32[i] + (T.u32[i] & 1)) >> 32))
RR_W(bgx, ((int64_t)B.u32[i] - A.u32[i] - (1 - (T.u32[i] & 1))) >= 0 ? 1u : 0u)
RR_W(mpy, (uint32_t)((int32_t)(int16_t)A.u32[i] * (int16_t)B.u32[i]))
RR_W(mpyu, (uint32_t)(uint16_t)A.u32[i] * (uint16_t)B.u32[i])
RR_W(mpyh, ((A.u32[i] >> 16) * (B.u32[i] & 0xFFFF)) << 16)
RR_W(mpyhh, (uint32_t)((int32_t)(int16_t)(A.u32[i] >> 16) * (int16_t)(B.u32[i] >> 16)))
RR_W(mpyhhu, (A.u32[i] >> 16) * (B.u32[i] >> 16))
RR_W(mpys, (uint32_t)(((int32_t)(int16_t)A.u32[i] * (int16_t)B.u32[i]) >> 16))
RR_W(mpyhha, (uint32_t)(T.s32[i] + (int32_t)(int16_t)(A.u32[i] >> 16) * (int16_t)(B.u32[i] >> 16)))
RR_W(mpyhhau, T.u32[i] + (A.u32[i] >> 16) * (B.u32[i] >> 16))
RR_D(and_, A.u64[i] & B.u64[i])
RR_D(andc, A.u64[i] & ~B.u64[i])
RR_D(or_, A.u64[i] | B.u64[i])
RR_D(orc, A.u64[i] | ~B.u64[i])
RR_D(xor_, A.u64[i] ^ B.u64[i])
RR_D(nand, ~(A.u64[i] & B.u64[i]))
RR_D(nor, ~(A.u64[i] | B.u64[i]))
RR_D(eqv, ~(A.u64[i] ^ B.u64[i]))
RR_B(avgb, (A.u8[i] + B.u8[i] + 1) >> 1)
RR_B(absdb, A.u8[i] > B.u8[i] ? A.u8[i] - B.u8[i] : B.u8[i] - A.u8[i])
RR_W(ceq, A.u32[i] == B.u32[i] ? ~0u : 0)
RR_H(ceqh, A.u16[i] == B.u16[i] ? 0xFFFF : 0)
RR_B(ceqb, A.u8[i] == B.u8[i] ? 0xFF : 0)
RR_W(cgt, A.s32[i] > B.s32[i] ? ~0u : 0)
RR_H(cgth, A.s16[i] > B.s16[i] ? 0xFFFF : 0)
RR_B(cgtb, A.s8[i] > B.s8[i] ? 0xFF : 0)
RR_W(clgt, A.u32[i] > B.u32[i] ? ~0u : 0)
RR_H(clgth, A.u16[i] > B.u16[i] ? 0xFFFF : 0)
RR_B(clgtb, A.u8[i] > B.u8[i] ? 0xFF : 0)
RR_W(shl, (B.u32[i] & 0x3F) > 31 ? 0 : A.u32[i] << (B.u32[i] & 0x3F))
RR_H(shlh, (B.u16[i] & 0x1F) > 15 ? 0 : A.u16[i] << (B.u16[i] & 0x1F))
RR_W(rot, (B.u32[i] & 31) ? (A.u32[i] << (B.u32[i] & 31)) | (A.u32[i] >> (32 - (B.u32[i] & 31))) : A.u32[i])
RR_H(roth, (B.u16[i] & 15) ? (A.u16[i] << (B.u16[i] & 15)) | (A.u16[i] >> (16 - (B.u16[i] & 15))) : A.u16[i])
RR_W(rotm, ((0u - B.u32[i]) & 0x3F) > 31 ? 0 : A.u32[i] >> ((0u - B.u32[i]) & 0x3F))
RR_H(rothm, ((0u - B.u16[i]) & 0x1F) > 15 ? 0 : A.u16[i] >> ((0u - B.u16[i]) & 0x1F))
RR_W(rotma, (uint32_t)(A.s32[i] >> (((0u - B.u32[i]) & 0x3F) > 31 ? 31 : ((0u - B.u32[i]) & 0x3F))))
RR_H(rotmah, (uint16_t)(A.s16[i] >> (((0u - B.u16[i]) & 0x1F) > 15 ? 15 : ((0u - B.u16[i]) & 0x1F))))
static inline void spu_fa(SpuState* s, int t, int a, int b) { PV r; SL(i) r.f32[i] = spu_ftz(R(a).f32[i] + R(b).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(a).f32[i]) + spu_in(R(b).f32[i])); R(t) = r; }
static inline void spu_fs(SpuState* s, int t, int a, int b) { PV r; SL(i) r.f32[i] = spu_ftz(R(a).f32[i] - R(b).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(a).f32[i]) - spu_in(R(b).f32[i])); R(t) = r; }
static inline void spu_fm(SpuState* s, int t, int a, int b) { PV r; SL(i) r.f32[i] = spu_ftz(R(a).f32[i] * R(b).f32[i]); if (spu_wide(&r)) SL(i) r.f32[i] = spu_out(spu_in(R(a).f32[i]) * spu_in(R(b).f32[i])); R(t) = r; }
static inline void spu_fceq(SpuState* s, int t, int a, int b) { PV r; SL(i) r.u32[i] = spu_key(R(a).u32[i]) == spu_key(R(b).u32[i]) ? ~0u : 0; R(t) = r; }
static inline void spu_fcgt(SpuState* s, int t, int a, int b) { PV r; SL(i) r.u32[i] = spu_key(R(a).u32[i]) > spu_key(R(b).u32[i]) ? ~0u : 0; R(t) = r; }
static inline void spu_fcmeq(SpuState* s, int t, int a, int b) { PV r; SL(i) r.u32[i] = spu_key(R(a).u32[i] & 0x7FFFFFFFu) == spu_key(R(b).u32[i] & 0x7FFFFFFFu) ? ~0u : 0; R(t) = r; }
static inline void spu_fcmgt(SpuState* s, int t, int a, int b) { PV r; SL(i) r.u32[i] = spu_key(R(a).u32[i] & 0x7FFFFFFFu) > spu_key(R(b).u32[i] & 0x7FFFFFFFu) ? ~0u : 0; R(t) = r; }
static inline void spu_frest(SpuState* s, int t, int a) { PV r; SL(i) r.f32[i] = spu_rcp(R(a).f32[i]); R(t) = r; }
static inline void spu_frsqest(SpuState* s, int t, int a) { PV r; SL(i) r.f32[i] = spu_rsq(R(a).f32[i]); R(t) = r; }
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
static inline void spu_orx(SpuState* s, int t, int a) { PV A = R(a), r; memset(&r, 0, 16); VW(r, 0) = A.u32[0] | A.u32[1] | A.u32[2] | A.u32[3]; R(t) = r; }
static inline void spu_clz_(SpuState* s, int t, int a) { PV r; SL(i) r.u32[i] = spu_clz(R(a).u32[i]); R(t) = r; }
static inline void spu_cntb(SpuState* s, int t, int a) { PV r; SB(i) r.u8[i] = (uint8_t)__builtin_popcount(R(a).u8[i]); R(t) = r; }
static inline void spu_sumb(SpuState* s, int t, int a, int b) {
    PV A = R(a), B = R(b), r;
    for (int i = 0; i < 4; ++i) {
        uint32_t sa = 0, sb = 0;
        for (int k = 0; k < 4; ++k) { sa += VB(A, 4 * i + k); sb += VB(B, 4 * i + k); }
        VH(r, 2 * i) = (uint16_t)sb; VH(r, 2 * i + 1) = (uint16_t)sa;
    }
    R(t) = r;
}
static inline void spu_xsbh(SpuState* s, int t, int a) { PV r; SH(i) r.s16[i] = (int8_t)R(a).u16[i]; R(t) = r; }
static inline void spu_xshw(SpuState* s, int t, int a) { PV r; SL(i) r.s32[i] = (int16_t)R(a).u32[i]; R(t) = r; }
static inline void spu_xswd(SpuState* s, int t, int a) { PV r; for (int i = 0; i < 2; ++i) r.u64[i] = (uint64_t)(int64_t)(int32_t)R(a).u64[i]; R(t) = r; }
static inline void spu_gb(SpuState* s, int t, int a) { PV A = R(a), r; memset(&r, 0, 16); SL(i) VW(r, 0) |= (VW(A, i) & 1) << (3 - i); R(t) = r; }
static inline void spu_gbh(SpuState* s, int t, int a) { PV A = R(a), r; memset(&r, 0, 16); SH(i) VW(r, 0) |= (VH(A, i) & 1) << (7 - i); R(t) = r; }
static inline void spu_gbb(SpuState* s, int t, int a) { PV A = R(a), r; memset(&r, 0, 16); SB(i) VW(r, 0) |= (uint32_t)(VB(A, i) & 1) << (15 - i); R(t) = r; }
static inline void spu_fsm(SpuState* s, int t, int a) { uint32_t m = VW(R(a), 0); PV r; SL(i) VW(r, i) = (m >> (3 - i)) & 1 ? ~0u : 0; R(t) = r; }
static inline void spu_fsmh(SpuState* s, int t, int a) { uint32_t m = VW(R(a), 0); PV r; SH(i) VH(r, i) = (m >> (7 - i)) & 1 ? 0xFFFF : 0; R(t) = r; }
static inline void spu_fsmb(SpuState* s, int t, int a) { uint32_t m = VW(R(a), 0); PV r; SB(i) VB(r, i) = (m >> (15 - i)) & 1 ? 0xFF : 0; R(t) = r; }

/* RI7 shifts and rotates */
#define RI7_W(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i7) { PV A = R(a), r; uint32_t sh; (void)sh; SL(i) r.u32[i] = (expr); R(t) = r; }
#define RI7_H(name, expr) static inline void spu_##name(SpuState* s, int t, int a, int32_t i7) { PV A = R(a), r; SH(i) r.u16[i] = (uint16_t)(expr); R(t) = r; }
RI7_W(shli, (i7 & 0x3F) > 31 ? 0 : A.u32[i] << (i7 & 0x3F))
RI7_H(shlhi, (i7 & 0x1F) > 15 ? 0 : A.u16[i] << (i7 & 0x1F))
RI7_W(roti, (i7 & 31) ? (A.u32[i] << (i7 & 31)) | (A.u32[i] >> (32 - (i7 & 31))) : A.u32[i])
RI7_H(rothi, (i7 & 15) ? (A.u16[i] << (i7 & 15)) | (A.u16[i] >> (16 - (i7 & 15))) : A.u16[i])
RI7_W(rotmi, ((0u - (uint32_t)i7) & 0x3F) > 31 ? 0 : A.u32[i] >> ((0u - (uint32_t)i7) & 0x3F))
RI7_H(rothmi, ((0u - (uint32_t)i7) & 0x1F) > 15 ? 0 : A.u16[i] >> ((0u - (uint32_t)i7) & 0x1F))
RI7_W(rotmai, (uint32_t)(A.s32[i] >> (((0u - (uint32_t)i7) & 0x3F) > 31 ? 31 : ((0u - (uint32_t)i7) & 0x3F))))
RI7_H(rotmahi, (uint16_t)(A.s16[i] >> (((0u - (uint32_t)i7) & 0x1F) > 15 ? 15 : ((0u - (uint32_t)i7) & 0x1F))))

/* quadword shifts / rotates: n is the amount (bits or bytes, already worked out) */
static inline void spu_qshl_bits(SpuState* s, int t, int a, uint32_t n) { R(t) = spu_setq(spu_q(R(a)) << (n & 7)); }
static inline void spu_qshl_bytes(SpuState* s, int t, int a, uint32_t n) { n &= 0x1F; R(t) = spu_setq(n > 15 ? 0 : spu_q(R(a)) << (8 * n)); }
static inline void spu_qrot_bits(SpuState* s, int t, int a, uint32_t n) { n &= 7; spu_u128 x = spu_q(R(a)); R(t) = spu_setq(n ? (x << n) | (x >> (128 - n)) : x); }
static inline void spu_qrot_bytes(SpuState* s, int t, int a, uint32_t n) { n = (n & 15) * 8; spu_u128 x = spu_q(R(a)); R(t) = spu_setq(n ? (x << n) | (x >> (128 - n)) : x); }
static inline void spu_qshr_bits(SpuState* s, int t, int a, uint32_t n) { R(t) = spu_setq(spu_q(R(a)) >> (n & 7)); }
static inline void spu_qshr_bytes(SpuState* s, int t, int a, uint32_t n) { n &= 0x1F; R(t) = spu_setq(n > 15 ? 0 : spu_q(R(a)) >> (8 * n)); }

/* RI8 conversions */
static inline void spu_cflts(SpuState* s, int t, int a, int i8) {
    double sc = __builtin_ldexp(1.0, 173 - i8); PV A = R(a), r;
    SL(i) { double v = (double)spu_in(A.f32[i]) * sc; r.s32[i] = v != v ? 0 : v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)v; }
    R(t) = r;
}
static inline void spu_cfltu(SpuState* s, int t, int a, int i8) {
    double sc = __builtin_ldexp(1.0, 173 - i8); PV A = R(a), r;
    SL(i) { double v = (double)spu_in(A.f32[i]) * sc; r.u32[i] = v != v || v <= 0 ? 0 : v >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)v; }
    R(t) = r;
}
static inline void spu_csflt(SpuState* s, int t, int a, int i8) { double sc = __builtin_ldexp(1.0, i8 - 155); PV A = R(a), r; SL(i) r.f32[i] = (float)((double)A.s32[i] * sc); R(t) = r; }
static inline void spu_cuflt(SpuState* s, int t, int a, int i8) { double sc = __builtin_ldexp(1.0, i8 - 155); PV A = R(a), r; SL(i) r.f32[i] = (float)((double)A.u32[i] * sc); R(t) = r; }

static inline void spu_link(SpuState* s, int t, uint32_t next) { memset(&R(t), 0, 16); VW(R(t), 0) = next; }
/* an indirect branch's E (enable) / D (disable) interrupt flags. Enabling hands back to the runtime at the branch
 * (budget 0: its target), which takes a pending interrupt there, as the interpreter would */
static inline void spu_ints(SpuState* s, uint32_t w) {
    if (w & 0x40000) { s->ints = 1; s->budget = 0; }
    if (w & 0x80000) s->ints = 0;
}
#endif /* !__cplusplus */

#endif
