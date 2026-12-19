/* PocketKiln PS3 runtime - AltiVec (VMX) operations for recompiled PPU code. Small inline functions on PV
 * (big-endian element i at host index n-1-i, see ppu_rt.h) that compilers vectorise (NEON on ARM64).
 * Saturating forms set VSCR[SAT]; float results follow the PS3's VMX (non-Java mode off: denormals flush to 0).
 * SPDX-License-Identifier: MIT */
#ifndef PPU_VMX_H
#define PPU_VMX_H
#include "ppu_rt.h"

#define VLOOP(n) for (int i = 0; i < (n); ++i)
static inline float vmx_ftz(float x) { uint32_t u; memcpy(&u, &x, 4); if ((u & 0x7F800000u) == 0) { u &= 0x80000000u; memcpy(&x, &u, 4); } return x; }
static inline int32_t vmx_sat32s(PPU* c, int64_t x) { if (x > 2147483647LL) { c->vscr |= 1; return 2147483647; } if (x < -2147483648LL) { c->vscr |= 1; return (int32_t)0x80000000u; } return (int32_t)x; }
static inline uint32_t vmx_sat32u(PPU* c, int64_t x) { if (x > 4294967295LL) { c->vscr |= 1; return 0xFFFFFFFFu; } if (x < 0) { c->vscr |= 1; return 0; } return (uint32_t)x; }
static inline int16_t vmx_sat16s(PPU* c, int32_t x) { if (x > 32767) { c->vscr |= 1; return 32767; } if (x < -32768) { c->vscr |= 1; return -32768; } return (int16_t)x; }
static inline uint16_t vmx_sat16u(PPU* c, int32_t x) { if (x > 65535) { c->vscr |= 1; return 65535; } if (x < 0) { c->vscr |= 1; return 0; } return (uint16_t)x; }
static inline int8_t vmx_sat8s(PPU* c, int32_t x) { if (x > 127) { c->vscr |= 1; return 127; } if (x < -128) { c->vscr |= 1; return -128; } return (int8_t)x; }
static inline uint8_t vmx_sat8u(PPU* c, int32_t x) { if (x > 255) { c->vscr |= 1; return 255; } if (x < 0) { c->vscr |= 1; return 0; } return (uint8_t)x; }

/* float */
static inline void vaddfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.f32[i] = vmx_ftz(vmx_ftz(a->f32[i]) + vmx_ftz(b->f32[i])); *d = r; }
static inline void vsubfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.f32[i] = vmx_ftz(vmx_ftz(a->f32[i]) - vmx_ftz(b->f32[i])); *d = r; }
static inline void vmaddfp(PV* d, const PV* a, const PV* c, const PV* b) { PV r; VLOOP(4) r.f32[i] = vmx_ftz(vmx_ftz(a->f32[i]) * vmx_ftz(c->f32[i]) + vmx_ftz(b->f32[i])); *d = r; }
static inline void vnmsubfp(PV* d, const PV* a, const PV* c, const PV* b) { PV r; VLOOP(4) r.f32[i] = vmx_ftz(-(vmx_ftz(a->f32[i]) * vmx_ftz(c->f32[i]) - vmx_ftz(b->f32[i]))); *d = r; }
static inline void vmaxfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.f32[i] = a->f32[i] > b->f32[i] ? a->f32[i] : b->f32[i]; *d = r; }
static inline void vminfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.f32[i] = a->f32[i] < b->f32[i] ? a->f32[i] : b->f32[i]; *d = r; }
static inline void vrefp(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = 1.0f / b->f32[i]; *d = r; }
static inline void vrsqrtefp(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = 1.0f / sqrtf(b->f32[i]); *d = r; }
static inline void vexptefp(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = (float)exp2((double)b->f32[i]); *d = r; }
static inline void vlogefp(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = (float)log2((double)b->f32[i]); *d = r; }
static inline void vrfin(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = nearbyintf(b->f32[i]); *d = r; }
static inline void vrfiz(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = truncf(b->f32[i]); *d = r; }
static inline void vrfip(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = ceilf(b->f32[i]); *d = r; }
static inline void vrfim(PV* d, const PV* b) { PV r; VLOOP(4) r.f32[i] = floorf(b->f32[i]); *d = r; }
static inline void vcfsx(PV* d, const PV* b, int s) { PV r; float k = 1.0f / (float)(1u << s); VLOOP(4) r.f32[i] = (float)b->s32[i] * k; *d = r; }
static inline void vcfux(PV* d, const PV* b, int s) { PV r; float k = 1.0f / (float)(1u << s); VLOOP(4) r.f32[i] = (float)b->u32[i] * k; *d = r; }
static inline void vctsxs(PPU* c, PV* d, const PV* b, int s) {
    PV r; double k = (double)(1u << s);
    VLOOP(4) { double x = (double)b->f32[i] * k; r.s32[i] = isnan(x) ? 0 : vmx_sat32s(c, x >= 9.2e18 ? 9.2e18 : x <= -9.2e18 ? -9.2e18 : (int64_t)x); }
    *d = r;
}
static inline void vctuxs(PPU* c, PV* d, const PV* b, int s) {
    PV r; double k = (double)(1u << s);
    VLOOP(4) { double x = (double)b->f32[i] * k; r.u32[i] = isnan(x) ? 0 : vmx_sat32u(c, x >= 9.2e18 ? 9.2e18 : x <= 0 ? 0 : (int64_t)x); }
    *d = r;
}

/* compares: lanes of all ones / zeros; with Rc, CR6 = all true (8) / none true (2) */
static inline void vmx_cr6(PPU* c, const PV* r) {
    int all = r->u64[0] == ~0ull && r->u64[1] == ~0ull, none = !r->u64[0] && !r->u64[1];
    cr_set(c, 6, (all ? 8 : 0) | (none ? 2 : 0));
}
#define VCMP(name, T, n, op) static inline void name(PV* d, const PV* a, const PV* b) { PV r; VLOOP(n) r.T[i] = (a->T[i] op b->T[i]) ? (__typeof__(r.T[0]))-1 : 0; *d = r; }
static inline void vcmpeqfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.u32[i] = a->f32[i] == b->f32[i] ? ~0u : 0; *d = r; }
static inline void vcmpgefp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.u32[i] = a->f32[i] >= b->f32[i] ? ~0u : 0; *d = r; }
static inline void vcmpgtfp(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.u32[i] = a->f32[i] > b->f32[i] ? ~0u : 0; *d = r; }
static inline void vcmpbfp(PV* d, const PV* a, const PV* b) {
    PV r; VLOOP(4) { float x = a->f32[i], y = b->f32[i]; r.u32[i] = (!(x <= y) ? 0x80000000u : 0) | (!(x >= -y) ? 0x40000000u : 0); } *d = r;
}
VCMP(vcmpequb, u8, 16, ==) VCMP(vcmpequh, u16, 8, ==) VCMP(vcmpequw, u32, 4, ==)
VCMP(vcmpgtub, u8, 16, >) VCMP(vcmpgtsb, s8, 16, >) VCMP(vcmpgtuh, u16, 8, >) VCMP(vcmpgtsh, s16, 8, >)
VCMP(vcmpgtuw, u32, 4, >) VCMP(vcmpgtsw, s32, 4, >)

/* logic */
static inline void vand(PV* d, const PV* a, const PV* b) { PV r; r.u64[0] = a->u64[0] & b->u64[0]; r.u64[1] = a->u64[1] & b->u64[1]; *d = r; }
static inline void vandc(PV* d, const PV* a, const PV* b) { PV r; r.u64[0] = a->u64[0] & ~b->u64[0]; r.u64[1] = a->u64[1] & ~b->u64[1]; *d = r; }
static inline void vor(PV* d, const PV* a, const PV* b) { PV r; r.u64[0] = a->u64[0] | b->u64[0]; r.u64[1] = a->u64[1] | b->u64[1]; *d = r; }
static inline void vnor(PV* d, const PV* a, const PV* b) { PV r; r.u64[0] = ~(a->u64[0] | b->u64[0]); r.u64[1] = ~(a->u64[1] | b->u64[1]); *d = r; }
static inline void vxor(PV* d, const PV* a, const PV* b) { PV r; r.u64[0] = a->u64[0] ^ b->u64[0]; r.u64[1] = a->u64[1] ^ b->u64[1]; *d = r; }
static inline void vsel(PV* d, const PV* a, const PV* b, const PV* c) {
    PV r; VLOOP(2) r.u64[i] = (a->u64[i] & ~c->u64[i]) | (b->u64[i] & c->u64[i]); *d = r;
}

/* permutes */
static inline void vperm(PV* d, const PV* a, const PV* b, const PV* c) {
    PV r; VLOOP(16) { int k = VB(*c, i) & 31; VB(r, i) = k < 16 ? VB(*a, k) : VB(*b, k - 16); } *d = r;
}
static inline void vsldoi(PV* d, const PV* a, const PV* b, int sh) {
    PV r; VLOOP(16) { int k = i + sh; VB(r, i) = k < 16 ? VB(*a, k) : VB(*b, k - 16); } *d = r;
}
static inline void vmrghb(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VB(r, 2 * i) = VB(*a, i); VB(r, 2 * i + 1) = VB(*b, i); } *d = r; }
static inline void vmrglb(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VB(r, 2 * i) = VB(*a, i + 8); VB(r, 2 * i + 1) = VB(*b, i + 8); } *d = r; }
static inline void vmrghh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VH(r, 2 * i) = VH(*a, i); VH(r, 2 * i + 1) = VH(*b, i); } *d = r; }
static inline void vmrglh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VH(r, 2 * i) = VH(*a, i + 4); VH(r, 2 * i + 1) = VH(*b, i + 4); } *d = r; }
static inline void vmrghw(PV* d, const PV* a, const PV* b) { PV r; VW(r, 0) = VW(*a, 0); VW(r, 1) = VW(*b, 0); VW(r, 2) = VW(*a, 1); VW(r, 3) = VW(*b, 1); *d = r; }
static inline void vmrglw(PV* d, const PV* a, const PV* b) { PV r; VW(r, 0) = VW(*a, 2); VW(r, 1) = VW(*b, 2); VW(r, 2) = VW(*a, 3); VW(r, 3) = VW(*b, 3); *d = r; }
static inline void vspltb(PV* d, const PV* b, int k) { uint8_t x = VB(*b, k & 15); VLOOP(16) d->u8[i] = x; }
static inline void vsplth(PV* d, const PV* b, int k) { uint16_t x = VH(*b, k & 7); VLOOP(8) d->u16[i] = x; }
static inline void vspltw(PV* d, const PV* b, int k) { uint32_t x = VW(*b, k & 3); VLOOP(4) d->u32[i] = x; }
static inline void vspltisb(PV* d, int s) { VLOOP(16) d->s8[i] = (int8_t)s; }
static inline void vspltish(PV* d, int s) { VLOOP(8) d->s16[i] = (int16_t)s; }
static inline void vspltisw(PV* d, int s) { VLOOP(4) d->s32[i] = s; }
/* whole-register shifts: by octets (vslo/vsro, count from bits 121-124 of b) and by bits (vsl/vsr, low 3 bits) */
static inline void vslo(PV* d, const PV* a, const PV* b) { int n = (VB(*b, 15) >> 3) & 15; PV r; VLOOP(16) VB(r, i) = i + n < 16 ? VB(*a, i + n) : 0; *d = r; }
static inline void vsro(PV* d, const PV* a, const PV* b) { int n = (VB(*b, 15) >> 3) & 15; PV r; VLOOP(16) VB(r, i) = i - n >= 0 ? VB(*a, i - n) : 0; *d = r; }
static inline void vsl(PV* d, const PV* a, const PV* b) {
    int n = VB(*b, 15) & 7; PV r;
    r.u64[1] = (a->u64[1] << n) | (n ? a->u64[0] >> (64 - n) : 0); r.u64[0] = a->u64[0] << n; *d = r;
}
static inline void vsr(PV* d, const PV* a, const PV* b) {
    int n = VB(*b, 15) & 7; PV r;
    r.u64[0] = (a->u64[0] >> n) | (n ? a->u64[1] << (64 - n) : 0); r.u64[1] = a->u64[1] >> n; *d = r;
}

/* integer arithmetic */
#define VBIN(name, T, n, expr) static inline void name(PV* d, const PV* a, const PV* b) { PV r; VLOOP(n) r.T[i] = (expr); *d = r; }
#define VBINS(name, T, n, expr) static inline void name(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(n) r.T[i] = (expr); *d = r; }
VBIN(vaddubm, u8, 16, (uint8_t)(a->u8[i] + b->u8[i])) VBIN(vadduhm, u16, 8, (uint16_t)(a->u16[i] + b->u16[i])) VBIN(vadduwm, u32, 4, a->u32[i] + b->u32[i])
VBIN(vsububm, u8, 16, (uint8_t)(a->u8[i] - b->u8[i])) VBIN(vsubuhm, u16, 8, (uint16_t)(a->u16[i] - b->u16[i])) VBIN(vsubuwm, u32, 4, a->u32[i] - b->u32[i])
VBIN(vaddcuw, u32, 4, (uint32_t)(((uint64_t)a->u32[i] + b->u32[i]) >> 32)) VBIN(vsubcuw, u32, 4, a->u32[i] >= b->u32[i] ? 1u : 0u)
VBINS(vaddubs, u8, 16, vmx_sat8u(c, (int32_t)a->u8[i] + b->u8[i])) VBINS(vaddsbs, s8, 16, vmx_sat8s(c, (int32_t)a->s8[i] + b->s8[i]))
VBINS(vadduhs, u16, 8, vmx_sat16u(c, (int32_t)a->u16[i] + b->u16[i])) VBINS(vaddshs, s16, 8, vmx_sat16s(c, (int32_t)a->s16[i] + b->s16[i]))
VBINS(vadduws, u32, 4, vmx_sat32u(c, (int64_t)a->u32[i] + b->u32[i])) VBINS(vaddsws, s32, 4, vmx_sat32s(c, (int64_t)a->s32[i] + b->s32[i]))
VBINS(vsububs, u8, 16, vmx_sat8u(c, (int32_t)a->u8[i] - b->u8[i])) VBINS(vsubsbs, s8, 16, vmx_sat8s(c, (int32_t)a->s8[i] - b->s8[i]))
VBINS(vsubuhs, u16, 8, vmx_sat16u(c, (int32_t)a->u16[i] - b->u16[i])) VBINS(vsubshs, s16, 8, vmx_sat16s(c, (int32_t)a->s16[i] - b->s16[i]))
VBINS(vsubuws, u32, 4, vmx_sat32u(c, (int64_t)a->u32[i] - b->u32[i])) VBINS(vsubsws, s32, 4, vmx_sat32s(c, (int64_t)a->s32[i] - b->s32[i]))
VBIN(vmaxub, u8, 16, a->u8[i] > b->u8[i] ? a->u8[i] : b->u8[i]) VBIN(vmaxsb, s8, 16, a->s8[i] > b->s8[i] ? a->s8[i] : b->s8[i])
VBIN(vmaxuh, u16, 8, a->u16[i] > b->u16[i] ? a->u16[i] : b->u16[i]) VBIN(vmaxsh, s16, 8, a->s16[i] > b->s16[i] ? a->s16[i] : b->s16[i])
VBIN(vmaxuw, u32, 4, a->u32[i] > b->u32[i] ? a->u32[i] : b->u32[i]) VBIN(vmaxsw, s32, 4, a->s32[i] > b->s32[i] ? a->s32[i] : b->s32[i])
VBIN(vminub, u8, 16, a->u8[i] < b->u8[i] ? a->u8[i] : b->u8[i]) VBIN(vminsb, s8, 16, a->s8[i] < b->s8[i] ? a->s8[i] : b->s8[i])
VBIN(vminuh, u16, 8, a->u16[i] < b->u16[i] ? a->u16[i] : b->u16[i]) VBIN(vminsh, s16, 8, a->s16[i] < b->s16[i] ? a->s16[i] : b->s16[i])
VBIN(vminuw, u32, 4, a->u32[i] < b->u32[i] ? a->u32[i] : b->u32[i]) VBIN(vminsw, s32, 4, a->s32[i] < b->s32[i] ? a->s32[i] : b->s32[i])
VBIN(vavgub, u8, 16, (uint8_t)(((uint32_t)a->u8[i] + b->u8[i] + 1) >> 1)) VBIN(vavgsb, s8, 16, (int8_t)(((int32_t)a->s8[i] + b->s8[i] + 1) >> 1))
VBIN(vavguh, u16, 8, (uint16_t)(((uint32_t)a->u16[i] + b->u16[i] + 1) >> 1)) VBIN(vavgsh, s16, 8, (int16_t)(((int32_t)a->s16[i] + b->s16[i] + 1) >> 1))
VBIN(vavguw, u32, 4, (uint32_t)(((uint64_t)a->u32[i] + b->u32[i] + 1) >> 1)) VBIN(vavgsw, s32, 4, (int32_t)(((int64_t)a->s32[i] + b->s32[i] + 1) >> 1))
VBIN(vrlb, u8, 16, (uint8_t)((a->u8[i] << (b->u8[i] & 7)) | (a->u8[i] >> ((8 - (b->u8[i] & 7)) & 7))))
VBIN(vrlh, u16, 8, (uint16_t)((a->u16[i] << (b->u16[i] & 15)) | (a->u16[i] >> ((16 - (b->u16[i] & 15)) & 15))))
VBIN(vrlw, u32, 4, rotl32(a->u32[i], b->u32[i] & 31))
VBIN(vslb, u8, 16, (uint8_t)(a->u8[i] << (b->u8[i] & 7))) VBIN(vslh, u16, 8, (uint16_t)(a->u16[i] << (b->u16[i] & 15))) VBIN(vslw, u32, 4, a->u32[i] << (b->u32[i] & 31))
VBIN(vsrb, u8, 16, (uint8_t)(a->u8[i] >> (b->u8[i] & 7))) VBIN(vsrh, u16, 8, (uint16_t)(a->u16[i] >> (b->u16[i] & 15))) VBIN(vsrw, u32, 4, a->u32[i] >> (b->u32[i] & 31))
VBIN(vsrab, s8, 16, (int8_t)(a->s8[i] >> (b->u8[i] & 7))) VBIN(vsrah, s16, 8, (int16_t)(a->s16[i] >> (b->u16[i] & 15))) VBIN(vsraw, s32, 4, a->s32[i] >> (b->u32[i] & 31))
/* even/odd multiplies (big-endian element numbering: even = 0, 2, ...) */
static inline void vmuleub(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) VH(r, i) = (uint16_t)(VB(*a, 2 * i) * VB(*b, 2 * i)); *d = r; }
static inline void vmuloub(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) VH(r, i) = (uint16_t)(VB(*a, 2 * i + 1) * VB(*b, 2 * i + 1)); *d = r; }
static inline void vmulesb(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) VSH(r, i) = (int16_t)(VSB(*a, 2 * i) * VSB(*b, 2 * i)); *d = r; }
static inline void vmulosb(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) VSH(r, i) = (int16_t)(VSB(*a, 2 * i + 1) * VSB(*b, 2 * i + 1)); *d = r; }
static inline void vmuleuh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) VW(r, i) = (uint32_t)VH(*a, 2 * i) * VH(*b, 2 * i); *d = r; }
static inline void vmulouh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) VW(r, i) = (uint32_t)VH(*a, 2 * i + 1) * VH(*b, 2 * i + 1); *d = r; }
static inline void vmulesh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) VSW(r, i) = (int32_t)VSH(*a, 2 * i) * VSH(*b, 2 * i); *d = r; }
static inline void vmulosh(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) VSW(r, i) = (int32_t)VSH(*a, 2 * i + 1) * VSH(*b, 2 * i + 1); *d = r; }
static inline void vmhaddshs(PPU* c, PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(8) r.s16[i] = vmx_sat16s(c, (((int32_t)a->s16[i] * b->s16[i]) >> 15) + cc->s16[i]); *d = r; }
static inline void vmhraddshs(PPU* c, PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(8) r.s16[i] = vmx_sat16s(c, (((int32_t)a->s16[i] * b->s16[i] + 0x4000) >> 15) + cc->s16[i]); *d = r; }
static inline void vmladduhm(PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(8) r.u16[i] = (uint16_t)(a->u16[i] * b->u16[i] + cc->u16[i]); *d = r; }
static inline void vmsumubm(PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) { uint32_t s = cc->u32[i]; for (int k = 0; k < 4; ++k) s += (uint32_t)a->u8[4 * i + k] * b->u8[4 * i + k]; r.u32[i] = s; } *d = r; }
static inline void vmsummbm(PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) { int32_t s = cc->s32[i]; for (int k = 0; k < 4; ++k) s += (int32_t)a->s8[4 * i + k] * b->u8[4 * i + k]; r.s32[i] = s; } *d = r; }
static inline void vmsumuhm(PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) r.u32[i] = cc->u32[i] + (uint32_t)a->u16[2 * i] * b->u16[2 * i] + (uint32_t)a->u16[2 * i + 1] * b->u16[2 * i + 1]; *d = r; }
static inline void vmsumuhs(PPU* c, PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) r.u32[i] = vmx_sat32u(c, (int64_t)cc->u32[i] + (int64_t)a->u16[2 * i] * b->u16[2 * i] + (int64_t)a->u16[2 * i + 1] * b->u16[2 * i + 1]); *d = r; }
static inline void vmsumshm(PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) r.s32[i] = cc->s32[i] + (int32_t)a->s16[2 * i] * b->s16[2 * i] + (int32_t)a->s16[2 * i + 1] * b->s16[2 * i + 1]; *d = r; }
static inline void vmsumshs(PPU* c, PV* d, const PV* a, const PV* b, const PV* cc) { PV r; VLOOP(4) r.s32[i] = vmx_sat32s(c, (int64_t)cc->s32[i] + (int64_t)a->s16[2 * i] * b->s16[2 * i] + (int64_t)a->s16[2 * i + 1] * b->s16[2 * i + 1]); *d = r; }
static inline void vsum4ubs(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { int64_t s = b->u32[i]; for (int k = 0; k < 4; ++k) s += a->u8[4 * i + k]; r.u32[i] = vmx_sat32u(c, s); } *d = r; }
static inline void vsum4sbs(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { int64_t s = b->s32[i]; for (int k = 0; k < 4; ++k) s += a->s8[4 * i + k]; r.s32[i] = vmx_sat32s(c, s); } *d = r; }
static inline void vsum4shs(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) r.s32[i] = vmx_sat32s(c, (int64_t)b->s32[i] + a->s16[2 * i] + a->s16[2 * i + 1]); *d = r; }
static inline void vsum2sws(PPU* c, PV* d, const PV* a, const PV* b) {
    PV r; memset(&r, 0, 16);
    VW(r, 1) = (uint32_t)vmx_sat32s(c, (int64_t)VSW(*a, 0) + VSW(*a, 1) + VSW(*b, 1));
    VW(r, 3) = (uint32_t)vmx_sat32s(c, (int64_t)VSW(*a, 2) + VSW(*a, 3) + VSW(*b, 3));
    *d = r;
}
static inline void vsumsws(PPU* c, PV* d, const PV* a, const PV* b) {
    PV r; memset(&r, 0, 16);
    VW(r, 3) = (uint32_t)vmx_sat32s(c, (int64_t)VSW(*a, 0) + VSW(*a, 1) + VSW(*a, 2) + VSW(*a, 3) + VSW(*b, 3));
    *d = r;
}
/* packs (a gives the high elements, b the low) and unpacks */
#define VPACK(name, DT, n, ST, expr) static inline void name(PPU* c, PV* d, const PV* a, const PV* b) { PV r; (void)c; \
    VLOOP(n) { ST x = (ST)a->DT[i]; r.DT##_out[i + n] = expr; x = (ST)b->DT[i]; r.DT##_out[i] = expr; } *d = r; }
static inline void vpkuhum(PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VB(r, i) = (uint8_t)VH(*a, i); VB(r, i + 8) = (uint8_t)VH(*b, i); } *d = r; }
static inline void vpkuwum(PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VH(r, i) = (uint16_t)VW(*a, i); VH(r, i + 4) = (uint16_t)VW(*b, i); } *d = r; }
static inline void vpkuhus(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VB(r, i) = vmx_sat8u(c, VH(*a, i)); VB(r, i + 8) = vmx_sat8u(c, VH(*b, i)); } *d = r; }
static inline void vpkuwus(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VH(r, i) = vmx_sat16u(c, (int32_t)(VW(*a, i) > 65535 ? 65536 : VW(*a, i))); VH(r, i + 4) = vmx_sat16u(c, (int32_t)(VW(*b, i) > 65535 ? 65536 : VW(*b, i))); } *d = r; }
static inline void vpkshus(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VB(r, i) = vmx_sat8u(c, VSH(*a, i)); VB(r, i + 8) = vmx_sat8u(c, VSH(*b, i)); } *d = r; }
static inline void vpkswus(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VH(r, i) = vmx_sat16u(c, VSW(*a, i)); VH(r, i + 4) = vmx_sat16u(c, VSW(*b, i)); } *d = r; }
static inline void vpkshss(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(8) { VSB(r, i) = vmx_sat8s(c, VSH(*a, i)); VSB(r, i + 8) = vmx_sat8s(c, VSH(*b, i)); } *d = r; }
static inline void vpkswss(PPU* c, PV* d, const PV* a, const PV* b) { PV r; VLOOP(4) { VSH(r, i) = vmx_sat16s(c, VSW(*a, i)); VSH(r, i + 4) = vmx_sat16s(c, VSW(*b, i)); } *d = r; }
static inline void vpkpx(PV* d, const PV* a, const PV* b) {
    PV r;
    VLOOP(4) {
        uint32_t x = VW(*a, i), y = VW(*b, i);
        VH(r, i) = (uint16_t)(((x >> 9) & 0x8000) | ((x >> 9) & 0x7C00) | ((x >> 6) & 0x3E0) | ((x >> 3) & 0x1F));
        VH(r, i + 4) = (uint16_t)(((y >> 9) & 0x8000) | ((y >> 9) & 0x7C00) | ((y >> 6) & 0x3E0) | ((y >> 3) & 0x1F));
    }
    *d = r;
}
static inline void vupkhsb(PV* d, const PV* b) { PV r; VLOOP(8) VSH(r, i) = VSB(*b, i); *d = r; }
static inline void vupklsb(PV* d, const PV* b) { PV r; VLOOP(8) VSH(r, i) = VSB(*b, i + 8); *d = r; }
static inline void vupkhsh(PV* d, const PV* b) { PV r; VLOOP(4) VSW(r, i) = VSH(*b, i); *d = r; }
static inline void vupklsh(PV* d, const PV* b) { PV r; VLOOP(4) VSW(r, i) = VSH(*b, i + 4); *d = r; }
static inline uint32_t vmx_px(uint16_t p) { return ((p & 0x8000) ? 0xFF000000u : 0) | ((uint32_t)((p >> 10) & 31) << 16) | ((uint32_t)((p >> 5) & 31) << 8) | (p & 31); }
static inline void vupkhpx(PV* d, const PV* b) { PV r; VLOOP(4) VW(r, i) = vmx_px(VH(*b, i)); *d = r; }
static inline void vupklpx(PV* d, const PV* b) { PV r; VLOOP(4) VW(r, i) = vmx_px(VH(*b, i + 4)); *d = r; }
#undef VLOOP
#endif
