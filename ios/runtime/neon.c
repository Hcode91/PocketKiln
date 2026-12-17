/* Advanced SIMD (NEON) for ARMv7 games: the recompiler turns each NEON instruction into a call to neon() with its
 * ARM (A32) encoding; Thumb encodings are converted to A32 first. Also the VFP-space transfers that only NEON has
 * (VDUP from a core register, VMOV to and from 8/16-bit lanes).
 *
 * The register file is c->f: D0-D31 as 32 little-endian doublewords, so Q<n> is the 16 bytes at D<2n>. Floating
 * point follows the "standard FPSCR value" NEON uses (round to nearest; flush-to-zero and default NaN aren't
 * modelled, which only matters for denormals and NaN payloads). FPSCR.QC (bit 27) is set on saturation. */
#include "cpu.h"

#define QC_BIT (1u << 27)

static inline uint8_t *R(CPU *c) { return (uint8_t *)c->f.dw; }
static inline uint32_t bf(uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }

/* element i (esize bytes) of the vector starting at D register r */
static inline uint64_t get_u(const uint8_t *v, int i, int es) {
    switch (es) {
    case 1: return v[i];
    case 2: { uint16_t x; memcpy(&x, v + 2 * i, 2); return x; }
    case 4: { uint32_t x; memcpy(&x, v + 4 * i, 4); return x; }
    default: { uint64_t x; memcpy(&x, v + 8 * i, 8); return x; }
    }
}
static inline int64_t get_s(const uint8_t *v, int i, int es) {
    uint64_t u = get_u(v, i, es);
    switch (es) {
    case 1: return (int8_t)u;
    case 2: return (int16_t)u;
    case 4: return (int32_t)u;
    default: return (int64_t)u;
    }
}
static inline void put(uint8_t *v, int i, int es, uint64_t x) {
    switch (es) {
    case 1: v[i] = (uint8_t)x; break;
    case 2: { uint16_t y = (uint16_t)x; memcpy(v + 2 * i, &y, 2); break; }
    case 4: { uint32_t y = (uint32_t)x; memcpy(v + 4 * i, &y, 4); break; }
    default: memcpy(v + 8 * i, &x, 8); break;
    }
}
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
/* NEON's "standard FPSCR value": denormal inputs and results are flushed to zero, NaN results are the default NaN */
static inline float fz(float f) { uint32_t u = f2u(f); return (u & 0x7f800000u) == 0 ? u2f(u & 0x80000000u) : f; }
static inline float fres(float f) { uint32_t u = f2u(f); if (f != f) return u2f(0x7fc00000u); return (u & 0x7f800000u) == 0 ? u2f(u & 0x80000000u) : f; }
static inline float fmaxn(float a, float b) { return (a != a || b != b) ? u2f(0x7fc00000u) : a > b ? a : b; }
static inline float fminn(float a, float b) { return (a != a || b != b) ? u2f(0x7fc00000u) : a < b ? a : b; }
static inline float getf(const uint8_t *v, int i) { float f; memcpy(&f, v + 4 * i, 4); return fz(f); }   /* flushed */
static inline float getf_raw(const uint8_t *v, int i) { float f; memcpy(&f, v + 4 * i, 4); return f; }
static inline void putf(uint8_t *v, int i, float f) { memcpy(v + 4 * i, &f, 4); }

/* saturation to an element size; sets QC */
static inline uint64_t sat_s(CPU *c, int64_t x, int es) {
    if (es == 8) return (uint64_t)x;
    int64_t hi = (int64_t)((1ull << (es * 8 - 1)) - 1), lo = -hi - 1;
    if (x > hi) { c->fpscr |= QC_BIT; return (uint64_t)hi; }
    if (x < lo) { c->fpscr |= QC_BIT; return (uint64_t)lo; }
    return (uint64_t)x;
}
static inline uint64_t sat_u(CPU *c, int64_t x, int es) {
    if (es == 8) return (uint64_t)x;
    int64_t hi = (int64_t)((1ull << (es * 8)) - 1);
    if (x > hi) { c->fpscr |= QC_BIT; return (uint64_t)hi; }
    if (x < 0) { c->fpscr |= QC_BIT; return 0; }
    return (uint64_t)x;
}
static inline uint64_t mask_es(int es) { return es == 8 ? ~0ull : (1ull << (es * 8)) - 1; }
/* sign-extend the low es bytes */
static inline int64_t sx(uint64_t v, int es) { return es == 8 ? (int64_t)v : (int64_t)(v << (64 - 8 * es)) >> (64 - 8 * es); }

/* 64-bit saturating add/sub for the size-64 forms */
static uint64_t qadd64(CPU *c, uint64_t a, uint64_t b, int uns, int sub) {
    if (uns) {
        if (!sub) { uint64_t r = a + b; if (r < a) { c->fpscr |= QC_BIT; return ~0ull; } return r; }
        if (b > a) { c->fpscr |= QC_BIT; return 0; }
        return a - b;
    }
    int64_t x = (int64_t)a, y = (int64_t)b, r;
    if (!sub ? __builtin_add_overflow(x, y, &r) : __builtin_sub_overflow(x, y, &r)) {
        c->fpscr |= QC_BIT;
        return (sub ? (x < 0) : (x < 0)) ? (uint64_t)INT64_MIN : (uint64_t)INT64_MAX;
    }
    return (uint64_t)r;
}

/* VSHL/VRSHL/VQSHL by a signed register amount (low byte of each element of m) */
static uint64_t shl_reg(CPU *c, uint64_t x, int64_t sh, int es, int uns, int round, int sat) {
    int bits = es * 8;
    if (sh >= 0) {
        if (!sat) return sh >= bits ? 0 : (x << sh) & mask_es(es);
        /* saturating left shift */
        if (uns) {
            if (x == 0 || sh == 0) return x;
            if (sh >= bits || (x >> (bits - sh)) != 0) { c->fpscr |= QC_BIT; return mask_es(es); }
            return (x << sh) & mask_es(es);
        }
        int64_t v = x & (1ull << (bits - 1)) ? (int64_t)(x | ~mask_es(es)) : (int64_t)x;
        if (v == 0) return 0;
        if (sh >= bits) { c->fpscr |= QC_BIT; return v < 0 ? (uint64_t)(-(int64_t)(1ull << (bits - 1))) & mask_es(es) : mask_es(es) >> 1; }
        int64_t r = (int64_t)((uint64_t)v << sh);
        if ((r >> sh) != v || (bits < 64 && (r > (int64_t)(mask_es(es) >> 1) || r < -(int64_t)(1ull << (bits - 1))))) {
            c->fpscr |= QC_BIT;
            return v < 0 ? (uint64_t)(-(int64_t)(1ull << (bits - 1))) & mask_es(es) : mask_es(es) >> 1;
        }
        return (uint64_t)r & mask_es(es);
    }
    int64_t n = -sh;
    if (uns) {
        if (round) {
            if (n > bits) return 0;
            unsigned __int128 t = (unsigned __int128)x + ((unsigned __int128)1 << (n - 1));
            return (uint64_t)(t >> n) & mask_es(es);
        }
        return n >= bits ? 0 : x >> n;
    }
    int64_t v = x & (1ull << (bits - 1)) ? (int64_t)(x | ~mask_es(es)) : (int64_t)x;
    if (round) {
        if (n > bits) return 0;
        __int128 t = (__int128)v + ((__int128)1 << (n - 1));
        return (uint64_t)(int64_t)(t >> n) & mask_es(es);
    }
    if (n >= bits) return v < 0 ? mask_es(es) : 0;
    return (uint64_t)(v >> n) & mask_es(es);
}

static float recip_est(float x);
static float rsqrt_est(float x);
static double recip_estimate(double a);
static double rsqrt_estimate(double a);

static uint64_t adv_simd_expand_imm(int op, int cmode, uint32_t imm8) {
    uint64_t i = imm8, r = 0;
    switch (cmode >> 1) {
    case 0: r = i * 0x0000000100000001ull; break;
    case 1: r = (i << 8) * 0x0000000100000001ull; break;
    case 2: r = (i << 16) * 0x0000000100000001ull; break;
    case 3: r = (i << 24) * 0x0000000100000001ull; break;
    case 4: r = i * 0x0001000100010001ull; break;
    case 5: r = (i << 8) * 0x0001000100010001ull; break;
    case 6: r = (cmode & 1 ? ((i << 16) | 0xffff) : ((i << 8) | 0xff)) * 0x0000000100000001ull; break;
    case 7:
        if (!(cmode & 1) && !op) r = i * 0x0101010101010101ull;
        else if (!(cmode & 1) && op) { for (int b = 0; b < 8; ++b) if (i & (1u << b)) r |= 0xffull << (8 * b); }
        else {
            uint32_t f = ((i & 0x80) << 24) | ((i & 0x40) ? 0x3e000000u : 0x40000000u) | ((i & 0x3f) << 19);
            r = (uint64_t)f * 0x0000000100000001ull;
        }
        break;
    }
    return r;
}

static void three_same(CPU *c, uint32_t w) {
    int U = bf(w, 24, 24), op = bf(w, 11, 8), B = bf(w, 4, 4), sz = bf(w, 21, 20), Q = bf(w, 6, 6);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), n = (bf(w, 7, 7) << 4) | bf(w, 19, 16), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int bytes = Q ? 16 : 8, es = 1 << sz, cnt = bytes / es;
    uint8_t *Rr = R(c), *D = Rr + 8 * d, *N = Rr + 8 * n, *M = Rr + 8 * m;
    uint8_t out[16];
    int k;
    if (op == 1 && B) {   /* bitwise */
        uint64_t o[2], a[2], b2[2], dd[2];
        memcpy(a, N, bytes); memcpy(b2, M, bytes); memcpy(dd, D, bytes);
        for (k = 0; k < bytes / 8; ++k) {
            switch ((U << 2) | sz) {
            case 0: o[k] = a[k] & b2[k]; break;
            case 1: o[k] = a[k] & ~b2[k]; break;
            case 2: o[k] = a[k] | b2[k]; break;
            case 3: o[k] = a[k] | ~b2[k]; break;
            case 4: o[k] = a[k] ^ b2[k]; break;
            case 5: o[k] = (dd[k] & a[k]) | (~dd[k] & b2[k]); break;     /* vbsl */
            case 6: o[k] = (b2[k] & a[k]) | (~b2[k] & dd[k]); break;     /* vbit */
            default: o[k] = (~b2[k] & a[k]) | (b2[k] & dd[k]); break;    /* vbif */
            }
        }
        memcpy(D, o, bytes);
        return;
    }
    if (op >= 0xd || (op == 0xc && B && !U)) {   /* float, 32-bit elements */
        int hi = sz >> 1;
        int pair = 0;
        float o[4];
        for (k = 0; k < bytes / 4; ++k) {
            float a = getf(N, k), b = getf(M, k), dv = getf(D, k), r = 0;
            uint32_t bitsr = 0; int isbits = 0;
            switch (op) {
            case 0xc: r = hi ? __builtin_fmaf(-a, b, dv) : __builtin_fmaf(a, b, dv); break;   /* vfma / vfms */
            case 0xd:
                if (!B) {
                    if (!U) r = hi ? a - b : a + b;
                    else if (!hi) { pair = 1; break; }   /* vpadd */
                    else r = fabsf(a - b);
                } else {
                    if (!U) r = hi ? dv - fres(a * b) : dv + fres(a * b);   /* the product is rounded and flushed first */
                    else r = a * b;
                }
                break;
            case 0xe:
                isbits = 1;
                if (!B) {
                    if (!U) bitsr = a == b ? ~0u : 0;
                    else bitsr = hi ? (a > b ? ~0u : 0) : (a >= b ? ~0u : 0);
                } else {
                    float x = fabsf(a), y = fabsf(b);
                    bitsr = hi ? (x > y ? ~0u : 0) : (x >= y ? ~0u : 0);
                }
                break;
            default: /* 0xf */
                if (!B) {
                    if (!U) r = (a != a || b != b) ? u2f(0x7fc00000u) : hi ? (a < b ? a : b) : (a > b ? a : b);
                    else { pair = 2 + hi; break; }
                } else r = hi ? (3.0f - a * b) / 2.0f : 2.0f - a * b;
                break;
            }
            if (pair) break;
            o[k] = isbits ? u2f(bitsr) : fres(r);
        }
        if (pair) {   /* pairwise: lower half from n, upper half from m */
            int h = bytes / 8;   /* pairs per operand */
            for (k = 0; k < h; ++k) {
                float a0 = getf(N, 2 * k), a1 = getf(N, 2 * k + 1), b0 = getf(M, 2 * k), b1 = getf(M, 2 * k + 1);
                if (pair == 1) { o[k] = fres(a0 + a1); o[h + k] = fres(b0 + b1); }
                else if (pair == 2) { o[k] = fmaxn(a0, a1); o[h + k] = fmaxn(b0, b1); }
                else { o[k] = fminn(a0, a1); o[h + k] = fminn(b0, b1); }
            }
        }
        memcpy(D, o, bytes);
        return;
    }
    if (op == 0xa || (op == 0xb && B && !U)) {   /* pairwise integer: vpmax/vpmin/vpadd */
        int h = cnt / 2;
        for (k = 0; k < h; ++k) {
            for (int src = 0; src < 2; ++src) {
                const uint8_t *S = src ? M : N;
                uint64_t r;
                if (op == 0xb) r = (get_u(S, 2 * k, es) + get_u(S, 2 * k + 1, es)) & mask_es(es);
                else if (U) { uint64_t x = get_u(S, 2 * k, es), y = get_u(S, 2 * k + 1, es); r = B ? (x < y ? x : y) : (x > y ? x : y); }
                else { int64_t x = get_s(S, 2 * k, es), y = get_s(S, 2 * k + 1, es); r = (uint64_t)(B ? (x < y ? x : y) : (x > y ? x : y)) & mask_es(es); }
                put(out, src * h + k, es, r);
            }
        }
        memcpy(D, out, bytes);
        return;
    }
    if (op == 8 && !B && es <= 4) {   /* vadd / vsub */
        if (es == 4) {
            uint32_t *do4 = (uint32_t *)out; const uint32_t *na = (const uint32_t *)N, *mb = (const uint32_t *)M;
            if (U) for (k = 0; k < cnt; ++k) do4[k] = na[k] - mb[k];
            else   for (k = 0; k < cnt; ++k) do4[k] = na[k] + mb[k];
        } else if (es == 2) {
            uint16_t *do2 = (uint16_t *)out; const uint16_t *na = (const uint16_t *)N, *mb = (const uint16_t *)M;
            if (U) for (k = 0; k < cnt; ++k) do2[k] = (uint16_t)(na[k] - mb[k]);
            else   for (k = 0; k < cnt; ++k) do2[k] = (uint16_t)(na[k] + mb[k]);
        } else {
            if (U) for (k = 0; k < cnt; ++k) out[k] = (uint8_t)(N[k] - M[k]);
            else   for (k = 0; k < cnt; ++k) out[k] = (uint8_t)(N[k] + M[k]);
        }
        memcpy(D, out, bytes);
        return;
    }
    if (op == 9 && (!B || !U) && es <= 4) {   /* vmul / vmla / vmls */
        if (!B) memcpy(out, D, bytes);
        if (es == 4) {
            uint32_t *do4 = (uint32_t *)out; const uint32_t *na = (const uint32_t *)N, *mb = (const uint32_t *)M;
            if (B)      for (k = 0; k < cnt; ++k) do4[k] = na[k] * mb[k];
            else if (U) for (k = 0; k < cnt; ++k) do4[k] -= na[k] * mb[k];
            else        for (k = 0; k < cnt; ++k) do4[k] += na[k] * mb[k];
        } else if (es == 2) {
            uint16_t *do2 = (uint16_t *)out; const uint16_t *na = (const uint16_t *)N, *mb = (const uint16_t *)M;
            if (B)      for (k = 0; k < cnt; ++k) do2[k] = (uint16_t)(na[k] * mb[k]);
            else if (U) for (k = 0; k < cnt; ++k) do2[k] = (uint16_t)(do2[k] - na[k] * mb[k]);
            else        for (k = 0; k < cnt; ++k) do2[k] = (uint16_t)(do2[k] + na[k] * mb[k]);
        } else {
            if (B)      for (k = 0; k < cnt; ++k) out[k] = (uint8_t)(N[k] * M[k]);
            else if (U) for (k = 0; k < cnt; ++k) out[k] = (uint8_t)(out[k] - N[k] * M[k]);
            else        for (k = 0; k < cnt; ++k) out[k] = (uint8_t)(out[k] + N[k] * M[k]);
        }
        memcpy(D, out, bytes);
        return;
    }
    memcpy(out, D, bytes);
    for (k = 0; k < cnt; ++k) {
        uint64_t ua = get_u(N, k, es), ub = get_u(M, k, es), ud = get_u(D, k, es);
        int64_t sa = get_s(N, k, es), sb = get_s(M, k, es);
        uint64_t r = 0;
        switch (op) {
        case 0x0:
            if (!B) r = U ? (uint64_t)(((unsigned __int128)ua + ub) >> 1) : (uint64_t)(((__int128)sa + sb) >> 1);
            else r = es == 8 ? qadd64(c, ua, ub, U, 0) : (U ? sat_u(c, (int64_t)(ua + ub), es) : sat_s(c, sa + sb, es));
            break;
        case 0x1: r = U ? (uint64_t)(((unsigned __int128)ua + ub + 1) >> 1) : (uint64_t)(((__int128)sa + sb + 1) >> 1); break;
        case 0x2:
            if (!B) r = U ? (uint64_t)(((__int128)ua - (__int128)ub) >> 1) : (uint64_t)(((__int128)sa - sb) >> 1);
            else r = es == 8 ? qadd64(c, ua, ub, U, 1) : (U ? sat_u(c, (int64_t)ua - (int64_t)ub, es) : sat_s(c, sa - sb, es));
            break;
        case 0x3: r = (B ? (U ? ua >= ub : sa >= sb) : (U ? ua > ub : sa > sb)) ? ~0ull : 0; break;
        case 0x4: r = shl_reg(c, ub, (int8_t)ua, es, U, 0, B); break;   /* the value is m, the amount n */
        case 0x5: r = shl_reg(c, ub, (int8_t)ua, es, U, 1, B); break;
        case 0x6: r = U ? (B ? (ua < ub ? ua : ub) : (ua > ub ? ua : ub)) : (uint64_t)(B ? (sa < sb ? sa : sb) : (sa > sb ? sa : sb)); break;
        case 0x7: {
            uint64_t ab = U ? (ua > ub ? ua - ub : ub - ua) : (uint64_t)(sa > sb ? sa - sb : sb - sa);
            r = B ? ud + ab : ab;
            break;
        }
        case 0x8: r = !B ? (U ? ua - ub : ua + ub) : (U ? (ua == ub ? ~0ull : 0) : ((ua & ub) ? ~0ull : 0)); break;
        case 0x9:
            if (!B) r = U ? ud - ua * ub : ud + ua * ub;
            else if (!U) r = ua * ub;
            else { /* vmul.p8 */ uint64_t p = 0; for (int b = 0; b < 8; ++b) if (ub & (1u << b)) p ^= ua << b; r = p; }
            break;
        case 0xb: {   /* vqdmulh / vqrdmulh */
            int bits = es * 8;
            __int128 p = (__int128)sa * sb * 2;
            if (U) p += (__int128)1 << (bits - 1);
            r = sat_s(c, (int64_t)(p >> bits), es);
            if (sa == sb && sa == -(int64_t)(1ull << (bits - 1))) { c->fpscr |= QC_BIT; r = mask_es(es) >> 1; }
            break;
        }
        default: r = ud; break;
        }
        put(out, k, es, r & mask_es(es));
    }
    memcpy(D, out, bytes);
}

static void one_reg_imm(CPU *c, uint32_t w) {
    int Q = bf(w, 6, 6), op = bf(w, 5, 5), cmode = bf(w, 11, 8);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12);
    uint32_t imm8 = (bf(w, 24, 24) << 7) | (bf(w, 18, 16) << 4) | bf(w, 3, 0);
    uint64_t imm = adv_simd_expand_imm(op, cmode, imm8);
    int regs = Q ? 2 : 1;
    for (int r = 0; r < regs; ++r) {
        uint64_t *D = &c->f.dw[d + r];
        int orr_bic = (cmode < 12) && (cmode & 1);
        if (orr_bic) { if (op) *D &= ~imm; else *D |= imm; }
        else if (op && !(cmode == 14)) *D = ~imm;   /* vmvn */
        else *D = imm;
    }
}

static void two_shift(CPU *c, uint32_t w) {
    int U = bf(w, 24, 24), op = bf(w, 11, 8), L = bf(w, 7, 7), Q = bf(w, 6, 6), imm6 = bf(w, 21, 16);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int es = L ? 8 : (imm6 & 0x20) ? 4 : (imm6 & 0x10) ? 2 : 1;
    int bits = es * 8;
    int rsh = (L ? 64 : 2 * bits) - imm6;          /* right shift amount */
    int lsh = L ? imm6 : imm6 - bits;               /* left shift amount */
    uint8_t *Rr = R(c), *D = Rr + 8 * d, *M = Rr + 8 * m;
    uint8_t out[16];
    int bytes = Q ? 16 : 8, cnt = bytes / es, k;
    if (op <= 7) {
        memcpy(out, D, bytes);
        for (k = 0; k < cnt; ++k) {
            uint64_t x = get_u(M, k, es), dv = get_u(D, k, es), r;
            switch (op) {
            case 0: case 1: case 2: case 3: {
                uint64_t s = shl_reg(c, x, -rsh, es, U, op & 2, 0);
                r = (op & 1) ? dv + s : s;
                break;
            }
            case 4: {   /* vsri */
                uint64_t mk = rsh >= bits ? 0 : mask_es(es) >> rsh;
                r = (dv & ~mk) | ((rsh >= bits ? 0 : x >> rsh) & mk);
                break;
            }
            case 5:
                if (!U) r = x << lsh;
                else { uint64_t mk = (mask_es(es) << lsh); r = (dv & ~mk) | ((x << lsh) & mk); }   /* vsli */
                break;
            case 6: case 7: {   /* vqshlu (6, U=1) / vqshl imm (7) */
                if (op == 6) {
                    int64_t v = get_s(M, k, es);
                    if (v < 0) { if (v) c->fpscr |= QC_BIT; r = 0; }
                    else r = shl_reg(c, (uint64_t)v, lsh, es, 1, 0, 1);
                } else r = shl_reg(c, x, lsh, es, U, 0, 1);
                break;
            }
            default: r = dv;
            }
            put(out, k, es, r & mask_es(es));
        }
        memcpy(D, out, bytes);
        return;
    }
    if (op == 8 || op == 9) {   /* narrowing shifts: es is the destination size, source is 2*es */
        int des = es, ses = es * 2;
        uint8_t src[16];
        memcpy(src, M, 16);
        uint64_t res = 0;
        for (k = 0; k < 8 / des; ++k) {
            int round = Q;   /* bit 6 = round for these */
            uint64_t r;
            if (op == 8 && !U) {   /* vshrn / vrshrn */
                r = shl_reg(c, get_u(src, k, ses), -rsh, ses, 1, round, 0);
            } else {
                int src_uns = (op == 9 && U);           /* vqshrn.u: unsigned source */
                int dst_uns = U;                        /* vqshrun (op 8, U) and vqshrn.u: unsigned result */
                __int128 v = src_uns ? (__int128)get_u(src, k, ses) : (__int128)get_s(src, k, ses);
                if (round) v += (__int128)1 << (rsh - 1);
                v >>= rsh;
                if (dst_uns) {
                    int64_t hi = (int64_t)mask_es(des);
                    if (v > hi) { c->fpscr |= QC_BIT; r = (uint64_t)hi; }
                    else if (v < 0) { c->fpscr |= QC_BIT; r = 0; }
                    else r = (uint64_t)v;
                } else r = sat_s(c, (int64_t)v, des);
            }
            res |= (r & mask_es(des)) << (k * des * 8);
        }
        c->f.dw[d] = res;
        return;
    }
    if (op == 10) {   /* vshll / vmovl: source es (D register) -> 2*es */
        uint64_t src = c->f.dw[m];
        uint8_t o[16];
        for (k = 0; k < 8 / es; ++k) {
            uint64_t x = U ? get_u((uint8_t *)&src, k, es) : (uint64_t)get_s((uint8_t *)&src, k, es);
            put(o, k, es * 2, (x << lsh) & mask_es(es * 2));
        }
        memcpy(D, o, 16);
        return;
    }
    if (op >= 14) {   /* vcvt fixed-point, 32-bit only; fbits = 64 - imm6 */
        int fbits = 64 - imm6;
        double scale = (double)(1ull << fbits);
        for (k = 0; k < bytes / 4; ++k) {
            uint32_t x = (uint32_t)get_u(M, k, 4), r;
            if (!(op & 1)) r = f2u(U ? (float)((double)x / scale) : (float)((double)(int32_t)x / scale));
            else {
                double v = (double)fz(u2f(x)) * scale;
                if (v != v) r = 0;
                else if (U) r = v <= 0 ? 0 : v >= 4294967295.0 ? 0xffffffffu : (uint32_t)v;
                else r = v <= -2147483648.0 ? 0x80000000u : v >= 2147483647.0 ? 0x7fffffffu : (uint32_t)(int32_t)v;
            }
            put(out, k, 4, r);
        }
        memcpy(D, out, bytes);
        return;
    }
    trap(c, 0);
}

static void three_diff(CPU *c, uint32_t w) {
    int U = bf(w, 24, 24), op = bf(w, 11, 8), sz = bf(w, 21, 20);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), n = (bf(w, 7, 7) << 4) | bf(w, 19, 16), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int es = 1 << sz, wes = es * 2, cnt = 8 / es, k;
    uint8_t *Rr = R(c);
    uint8_t N[16], M[16], D[16], o[16];
    memcpy(N, Rr + 8 * n, 16); memcpy(M, Rr + 8 * m, 8); memcpy(D, Rr + 8 * d, 16);
    if (op == 4 || op == 6) {   /* vaddhn / vsubhn (wide n, wide m) */
        memcpy(M, Rr + 8 * m, 16);
        uint64_t res = 0;
        for (k = 0; k < cnt; ++k) {
            uint64_t a = get_u(N, k, wes), b = get_u(M, k, wes);
            uint64_t r = (op == 4 ? a + b : a - b) & mask_es(wes);
            if (U) r = (r + (1ull << (es * 8 - 1))) & mask_es(wes);
            res |= ((r >> (es * 8)) & mask_es(es)) << (k * es * 8);
        }
        c->f.dw[d] = res;
        return;
    }
    for (k = 0; k < cnt; ++k) {
        int64_t a, b;
        int wide = (op == 1 || op == 3);
        a = wide ? (U ? (int64_t)get_u(N, k, wes) : get_s(N, k, wes)) : (U ? (int64_t)get_u(N, k, es) : get_s(N, k, es));
        b = U ? (int64_t)get_u(M, k, es) : get_s(M, k, es);
        uint64_t dv = get_u(D, k, wes), r;
        switch (op) {
        case 0: case 1: r = (uint64_t)(a + b); break;
        case 2: case 3: r = (uint64_t)(a - b); break;
        case 5: r = dv + (uint64_t)(a > b ? a - b : b - a); break;
        case 7: r = (uint64_t)(a > b ? a - b : b - a); break;
        case 8: r = dv + (uint64_t)(a * b); break;
        case 10: r = dv - (uint64_t)(a * b); break;
        case 12: r = (uint64_t)(a * b); break;
        case 14: { uint64_t p = 0; for (int i = 0; i < 8; ++i) if ((uint64_t)b & (1u << i)) p ^= ((uint64_t)a & 0xff) << i; r = p; break; }
        case 9: case 11: case 13: {   /* vqdmlal / vqdmlsl / vqdmull */
            __int128 p = (__int128)a * b * 2;
            uint64_t prod = sat_s(c, (int64_t)(p > (__int128)INT64_MAX ? INT64_MAX : p), wes);
            if (es == 4 && a == b && a == INT32_MIN) { c->fpscr |= QC_BIT; prod = INT64_MAX; }
            if (op == 13) r = prod;
            else {
                int64_t acc = get_s(D, k, wes);
                if (wes == 8) r = qadd64(c, (uint64_t)acc, prod, 0, op == 11);
                else r = sat_s(c, op == 9 ? acc + sx(prod, wes) : acc - sx(prod, wes), wes);
            }
            break;
        }
        default: r = dv;
        }
        put(o, k, wes, r & mask_es(wes));
    }
    memcpy(Rr + 8 * d, o, 16);
}

static void two_scalar(CPU *c, uint32_t w) {
    int Q = bf(w, 24, 24), op = bf(w, 11, 8), sz = bf(w, 21, 20);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), n = (bf(w, 7, 7) << 4) | bf(w, 19, 16);
    int es = 1 << sz, m, idx;
    if (es == 2) { m = bf(w, 2, 0); idx = (bf(w, 5, 5) << 1) | bf(w, 3, 3); }
    else { m = bf(w, 3, 0); idx = bf(w, 5, 5); }
    uint8_t *Rr = R(c);
    uint64_t sv = get_u(Rr + 8 * m, idx, es);
    int64_t ss = get_s(Rr + 8 * m, idx, es);
    int k;
    if (op == 2 || op == 6 || op == 10 || op == 3 || op == 7 || op == 11) {   /* long forms: n is a D register */
        uint8_t N[8], D[16], o[16];
        memcpy(N, Rr + 8 * n, 8); memcpy(D, Rr + 8 * d, 16);
        int wes = es * 2;
        for (k = 0; k < 8 / es; ++k) {
            int64_t a = Q ? (int64_t)get_u(N, k, es) : get_s(N, k, es), b = Q ? (int64_t)sv : ss;
            uint64_t dv = get_u(D, k, wes), r;
            if (op == 2) r = dv + (uint64_t)(a * b);
            else if (op == 6) r = dv - (uint64_t)(a * b);
            else if (op == 10) r = (uint64_t)(a * b);
            else {
                __int128 p = (__int128)a * b * 2;
                uint64_t prod = sat_s(c, (int64_t)(p > (__int128)INT64_MAX ? INT64_MAX : p), wes);
                if (op == 11) r = prod;
                else {
                    int64_t acc = get_s(D, k, wes);
                    if (wes == 8) r = qadd64(c, (uint64_t)acc, prod, 0, op == 7);
                    else r = sat_s(c, op == 3 ? acc + sx(prod, wes) : acc - sx(prod, wes), wes);
                }
            }
            put(o, k, wes, r & mask_es(wes));
        }
        memcpy(Rr + 8 * d, o, 16);
        return;
    }
    int bytes = Q ? 16 : 8, cnt = bytes / es;
    uint8_t N[16], D[16], o[16];
    memcpy(N, Rr + 8 * n, bytes); memcpy(D, Rr + 8 * d, bytes);
    for (k = 0; k < cnt; ++k) {
        uint64_t r;
        if ((op & 1) && op <= 9) {   /* float: 1 vmla, 5 vmls, 9 vmul */
            float a = getf(N, k), s = fz(u2f((uint32_t)sv)), dv = getf(D, k);
            float p = fres(a * s), f = op == 1 ? dv + p : op == 5 ? dv - p : p;
            r = f2u(fres(f));
        } else {
            uint64_t a = get_u(N, k, es), dv = get_u(D, k, es);
            if (op == 0) r = dv + a * sv;
            else if (op == 4) r = dv - a * sv;
            else if (op == 8) r = a * sv;
            else {   /* 12 vqdmulh, 13 vqrdmulh */
                int bits = es * 8;
                int64_t sa = get_s(N, k, es);
                __int128 p = (__int128)sa * ss * 2;
                if (op == 13) p += (__int128)1 << (bits - 1);
                r = sat_s(c, (int64_t)(p >> bits), es);
                if (sa == ss && sa == -(int64_t)(1ull << (bits - 1))) { c->fpscr |= QC_BIT; r = mask_es(es) >> 1; }
            }
        }
        put(o, k, es, r & mask_es(es));
    }
    memcpy(Rr + 8 * d, o, bytes);
}

static void two_misc(CPU *c, uint32_t w) {
    int A = bf(w, 17, 16), B = bf(w, 10, 6), sz = bf(w, 19, 18), Q = bf(w, 6, 6);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int es = 1 << sz, bytes = Q ? 16 : 8, cnt = bytes / es, k;
    uint8_t *Rr = R(c);
    uint8_t M[16], D[16], o[16];
    memcpy(M, Rr + 8 * m, 16); memcpy(D, Rr + 8 * d, 16);
    memcpy(o, D, 16);
    if (A == 0) {
        int b4 = B >> 1;
        if (b4 <= 2) {   /* vrev64 / vrev32 / vrev16 */
            int grp = b4 == 0 ? 8 : b4 == 1 ? 4 : 2;
            int per = grp / es;
            for (k = 0; k < cnt; ++k) put(o, (k / per) * per + (per - 1 - k % per), es, get_u(M, k, es));
            memcpy(Rr + 8 * d, o, bytes);
            return;
        }
        if ((B >> 2) == 2 || (B >> 2) == 6) {   /* vpaddl (010xx) / vpadal (110xx); bit 7 = unsigned */
            int uns = bf(w, 7, 7), wes = es * 2;
            for (k = 0; k < bytes / wes; ++k) {
                uint64_t a = uns ? get_u(M, 2 * k, es) : (uint64_t)get_s(M, 2 * k, es);
                uint64_t b = uns ? get_u(M, 2 * k + 1, es) : (uint64_t)get_s(M, 2 * k + 1, es);
                uint64_t r = a + b;
                if ((B >> 2) == 6) r += get_u(D, k, wes);
                put(o, k, wes, r & mask_es(wes));
            }
            memcpy(Rr + 8 * d, o, bytes);
            return;
        }
        for (k = 0; k < cnt; ++k) {
            uint64_t x = get_u(M, k, es), r = 0;
            int64_t s = get_s(M, k, es);
            int bits = es * 8;
            switch (b4) {
            case 8: { int cntb = 0; uint64_t v = s < 0 ? ~x & mask_es(es) : x; for (int i = bits - 2; i >= 0 && !((v >> i) & 1); --i) cntb++; r = cntb; break; }  /* vcls */
            case 9: { int cntb = 0; for (int i = bits - 1; i >= 0 && !((x >> i) & 1); --i) cntb++; r = cntb; break; }   /* vclz */
            case 10: r = __builtin_popcountll(x); break;   /* vcnt */
            case 11: r = ~x; break;                        /* vmvn */
            case 14: r = s == -(int64_t)(1ull << (bits - 1)) ? (c->fpscr |= QC_BIT, mask_es(es) >> 1) : (uint64_t)(s < 0 ? -s : s); break;   /* vqabs */
            case 15: r = s == -(int64_t)(1ull << (bits - 1)) ? (c->fpscr |= QC_BIT, mask_es(es) >> 1) : (uint64_t)(-s); break;               /* vqneg */
            default: r = x;
            }
            put(o, k, es, r & mask_es(es));
        }
        memcpy(Rr + 8 * d, o, bytes);
        return;
    }
    if (A == 1) {
        int F = (B >> 4) & 1, opc = (B >> 1) & 7;
        for (k = 0; k < cnt; ++k) {
            uint64_t r;
            if (F) {
                float x = getf(M, k);
                switch (opc) {
                case 0: r = x > 0 ? ~0ull : 0; break;
                case 1: r = x >= 0 ? ~0ull : 0; break;
                case 2: r = x == 0 ? ~0ull : 0; break;
                case 3: r = x <= 0 ? ~0ull : 0; break;
                case 4: r = x < 0 ? ~0ull : 0; break;
                case 6: r = get_u(M, k, 4) & 0x7fffffffu; break;   /* vabs / vneg: bit operations, nothing flushed */
                case 7: r = get_u(M, k, 4) ^ 0x80000000u; break;
                default: r = f2u(x);
                }
            } else {
                int64_t x = get_s(M, k, es);
                switch (opc) {
                case 0: r = x > 0 ? ~0ull : 0; break;
                case 1: r = x >= 0 ? ~0ull : 0; break;
                case 2: r = x == 0 ? ~0ull : 0; break;
                case 3: r = x <= 0 ? ~0ull : 0; break;
                case 4: r = x < 0 ? ~0ull : 0; break;
                case 6: r = (uint64_t)(x < 0 ? -x : x); break;
                case 7: r = (uint64_t)(-x); break;
                default: r = (uint64_t)x;
                }
            }
            put(o, k, es, r & mask_es(es));
        }
        memcpy(Rr + 8 * d, o, bytes);
        return;
    }
    if (A == 2) {
        int b4 = B >> 1;
        if (b4 <= 3) {   /* vswp / vtrn / vuzp / vzip: both d and m change */
            uint8_t a[16], b[16];
            memcpy(a, D, bytes); memcpy(b, M, bytes);
            if (b4 == 0) { memcpy(Rr + 8 * d, b, bytes); memcpy(Rr + 8 * m, a, bytes); return; }
            uint8_t oa[16], ob[16];
            if (b4 == 1) {   /* vtrn */
                memcpy(oa, a, 16); memcpy(ob, b, 16);
                for (k = 0; k < cnt; k += 2) { put(oa, k + 1, es, get_u(b, k, es)); put(ob, k, es, get_u(a, k + 1, es)); }
            } else if (b4 == 2) {   /* vuzp: d gets the even elements of d:m, m the odd */
                uint8_t cat[32];
                memcpy(cat, a, bytes); memcpy(cat + bytes, b, bytes);
                for (k = 0; k < cnt; ++k) { put(oa, k, es, get_u(cat, 2 * k, es)); put(ob, k, es, get_u(cat, 2 * k + 1, es)); }
            } else {   /* vzip */
                uint8_t cat[32];
                for (k = 0; k < cnt; ++k) { put(cat, 2 * k, es, get_u(a, k, es)); put(cat, 2 * k + 1, es, get_u(b, k, es)); }
                memcpy(oa, cat, bytes); memcpy(ob, cat + bytes, bytes);
            }
            memcpy(Rr + 8 * d, oa, bytes); memcpy(Rr + 8 * m, ob, bytes);
            return;
        }
        if (b4 == 4 || b4 == 5) {   /* vmovn (01000), vqmovun (01001), vqmovn (0101x, bit 6 = unsigned) */
            int des = es, ses = es * 2;
            uint64_t res = 0;
            for (k = 0; k < 8 / des; ++k) {
                uint64_t r;
                if (B == 8) r = get_u(M, k, ses);
                else if (B == 9) r = sat_u(c, get_s(M, k, ses), des);
                else if (B == 10) r = sat_s(c, get_s(M, k, ses), des);
                else { uint64_t v = get_u(M, k, ses); if (v > mask_es(des)) { c->fpscr |= QC_BIT; v = mask_es(des); } r = v; }
                res |= (r & mask_es(des)) << (k * des * 8);
            }
            c->f.dw[d] = res;
            return;
        }
        if (B == 12) {   /* vshll by the element size */
            for (k = 0; k < 8 / es; ++k) put(o, k, es * 2, (get_u(M, k, es) << (es * 8)) & mask_es(es * 2));
            memcpy(Rr + 8 * d, o, 16);
            return;
        }
        if (B == 24) {   /* vcvt.f16.f32: q -> d */
            uint64_t res = 0;
            for (k = 0; k < 4; ++k) {
                _Float16 h = (_Float16)getf(M, k);
                uint16_t hb; memcpy(&hb, &h, 2);
                res |= (uint64_t)hb << (16 * k);
            }
            c->f.dw[d] = res;
            return;
        }
        if (B == 28) {   /* vcvt.f32.f16: d -> q */
            for (k = 0; k < 4; ++k) {
                uint16_t hb = (uint16_t)get_u(M, k, 2);
                _Float16 h; memcpy(&h, &hb, 2);
                putf(o, k, (float)h);
            }
            memcpy(Rr + 8 * d, o, 16);
            return;
        }
        trap(c, 0);
        return;
    }
    /* A == 3 */
    for (k = 0; k < bytes / 4; ++k) {
        uint32_t x = (uint32_t)get_u(M, k, 4), r;
        if ((B & 0x18) == 0x10) {   /* vrecpe / vrsqrte; bit 8 = float */
            int F = (B >> 2) & 1, sq = (B >> 1) & 1;
            if (F) r = f2u(sq ? rsqrt_est(u2f(x)) : recip_est(u2f(x)));
            else if (!sq) {   /* UnsignedRecipEstimate: top 9 bits as 0.1xxxxxxxx */
                if (!(x & 0x80000000u)) r = 0xffffffffu;
                else r = (uint32_t)(recip_estimate((double)(x >> 23) / 512.0) * 2147483648.0);
            } else {          /* UnsignedRSqrtEstimate */
                if (!(x & 0xc0000000u)) r = 0xffffffffu;
                else if (x & 0x80000000u) r = (uint32_t)(rsqrt_estimate((double)(x >> 23) / 512.0) * 2147483648.0);
                else r = (uint32_t)(rsqrt_estimate((double)(x >> 22) / 1024.0) * 2147483648.0);
            }
        } else if ((B & 0x18) == 0x18) {   /* vcvt between f32 and 32-bit integers: bits 8:7 */
            int op = (B >> 1) & 3;
            float f = fz(u2f(x));
            switch (op) {
            case 0: r = f2u((float)(int32_t)x); break;
            case 1: r = f2u((float)x); break;
            case 2: r = f != f ? 0 : f <= -2147483648.0f ? 0x80000000u : f >= 2147483647.0f ? 0x7fffffffu : (uint32_t)(int32_t)f; break;
            default: r = f != f ? 0 : f <= 0 ? 0 : f >= 4294967295.0f ? 0xffffffffu : (uint32_t)f; break;
            }
        } else { trap(c, 0); return; }
        put(o, k, 4, r);
    }
    memcpy(Rr + 8 * d, o, bytes);
}

/* VRECPE / VRSQRTE: the ARM estimate tables (8 significant bits), as FPRecipEstimate / FPRSqrtEstimate */
static double recip_estimate(double a) {
    int q = (int)(a * 512.0);
    double r = 1.0 / (((double)q + 0.5) / 512.0);
    int s = (int)(256.0 * r + 0.5);
    return (double)s / 256.0;
}
static double rsqrt_estimate(double a) {
    double r;
    if (a < 0.5) { int q0 = (int)(a * 512.0); r = 1.0 / sqrt(((double)q0 + 0.5) / 512.0); }
    else { int q1 = (int)(a * 256.0); r = 1.0 / sqrt(((double)q1 + 0.5) / 256.0); }
    int s = (int)(256.0 * r + 0.5);
    return (double)s / 256.0;
}
static float recip_est(float x) {
    uint32_t u = f2u(x);
    uint32_t sign = u & 0x80000000u, ex = (u >> 23) & 0xff;
    if (x != x) return u2f(0x7fc00000u);
    if (ex == 0) return u2f(sign | 0x7f800000u);             /* zero or denormal (flushed) -> infinity */
    if (ex == 0xff) return u2f(sign);                        /* infinity -> zero */
    if (ex >= 253) return u2f(sign);                         /* result would underflow: flushed to zero */
    double scaled = u2f(0x3f000000u | (u & 0x007fffffu));    /* 0.5 <= scaled < 1 */
    double est = recip_estimate(scaled);
    int result_exp = 253 - (int)ex;
    uint32_t frac = (uint32_t)((est - 1.0) * 256.0) & 0xff;   /* est in [1, 2) */
    return u2f(sign | ((uint32_t)result_exp << 23) | (frac << 15));
}
static float rsqrt_est(float x) {
    uint32_t u = f2u(x);
    uint32_t ex = (u >> 23) & 0xff;
    if (x != x) return u2f(0x7fc00000u);
    if (ex == 0) return u2f((u & 0x80000000u) | 0x7f800000u);
    if (u & 0x80000000u) return u2f(0x7fc00000u);
    if (ex == 0xff) return 0.0f;
    double scaled = (ex & 1) ? u2f(0x3e800000u | (u & 0x007fffffu))    /* odd exponent: 0.25 <= scaled < 0.5 */
                             : u2f(0x3f000000u | (u & 0x007fffffu));   /* even: 0.5 <= scaled < 1 */
    double est = rsqrt_estimate(scaled);
    int result_exp = (380 - (int)ex) / 2;
    uint32_t frac = (uint32_t)((est - 1.0) * 256.0) & 0xff;
    return u2f(((uint32_t)result_exp << 23) | (frac << 15));
}

static void vext(CPU *c, uint32_t w) {
    int Q = bf(w, 6, 6), imm4 = bf(w, 11, 8);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), n = (bf(w, 7, 7) << 4) | bf(w, 19, 16), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int bytes = Q ? 16 : 8;
    uint8_t cat[32];
    memcpy(cat, R(c) + 8 * n, bytes); memcpy(cat + bytes, R(c) + 8 * m, bytes);
    memcpy(R(c) + 8 * d, cat + imm4, bytes);
}

static void vtbl(CPU *c, uint32_t w) {
    int len = bf(w, 9, 8) + 1, x = bf(w, 6, 6);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), n = (bf(w, 7, 7) << 4) | bf(w, 19, 16), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    uint8_t tab[32], idx[8], out[8];
    for (int r = 0; r < len; ++r) memcpy(tab + 8 * r, R(c) + 8 * ((n + r) & 31), 8);
    memcpy(idx, R(c) + 8 * m, 8); memcpy(out, R(c) + 8 * d, 8);
    for (int k = 0; k < 8; ++k) out[k] = idx[k] < 8 * len ? tab[idx[k]] : (x ? out[k] : 0);
    memcpy(R(c) + 8 * d, out, 8);
}

static void vdup_scalar(CPU *c, uint32_t w) {
    int Q = bf(w, 6, 6), imm4 = bf(w, 19, 16);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12), m = (bf(w, 5, 5) << 4) | bf(w, 3, 0);
    int es, idx;
    if (imm4 & 1) { es = 1; idx = imm4 >> 1; }
    else if (imm4 & 2) { es = 2; idx = imm4 >> 2; }
    else { es = 4; idx = imm4 >> 3; }
    uint64_t v = get_u(R(c) + 8 * m, idx, es);
    uint8_t o[16];
    for (int k = 0; k < (Q ? 16 : 8) / es; ++k) put(o, k, es, v);
    memcpy(R(c) + 8 * d, o, Q ? 16 : 8);
}

static void data_processing(CPU *c, uint32_t w) {
    int U = bf(w, 24, 24), a = bf(w, 23, 19), b = bf(w, 11, 8), cc = bf(w, 7, 4);
    if (!(a & 0x10)) { three_same(c, w); return; }
    if ((a & 0x17) == 0x10 && (cc & 9) == 1) { one_reg_imm(c, w); return; }
    if ((cc & 1) == 1) { two_shift(c, w); return; }   /* A = 1x001, 1x01x, 1x1xx or C = 1xx1 */
    if ((a & 0x16) != 0x16) {
        if ((cc & 5) == 0) { three_diff(c, w); return; }
        if ((cc & 5) == 4) { two_scalar(c, w); return; }
    }
    if (!U && (a & 0x16) == 0x16 && !(cc & 1)) { vext(c, w); return; }
    if (U && (a & 0x16) == 0x16) {
        if (!(b & 8)) { two_misc(c, w); return; }
        if ((b & 0xc) == 8) { vtbl(c, w); return; }
        if (b == 12) { vdup_scalar(c, w); return; }
    }
    trap(c, 0);
}

/* element and structure loads / stores */
static void load_store(CPU *c, uint32_t w) {
    int A = bf(w, 23, 23), L = bf(w, 21, 21), rn = bf(w, 19, 16), rm = bf(w, 3, 0), B = bf(w, 11, 8);
    int d = (bf(w, 22, 22) << 4) | bf(w, 15, 12);
    uint32_t addr = c->r[rn], start = addr;
    uint8_t *Rr = R(c);
    if (!A) {
        int nst, regs, inc;
        switch (B) {
        case 7: nst = 1; regs = 1; inc = 1; break;
        case 10: nst = 1; regs = 2; inc = 1; break;
        case 6: nst = 1; regs = 3; inc = 1; break;
        case 2: nst = 1; regs = 4; inc = 1; break;
        case 8: nst = 2; regs = 1; inc = 1; break;
        case 9: nst = 2; regs = 1; inc = 2; break;
        case 3: nst = 2; regs = 2; inc = 2; break;
        case 4: nst = 3; regs = 1; inc = 1; break;
        case 5: nst = 3; regs = 1; inc = 2; break;
        case 0: nst = 4; regs = 1; inc = 1; break;
        case 1: nst = 4; regs = 1; inc = 2; break;
        default: trap(c, 0); return;
        }
        int es = 1 << bf(w, 7, 6), cnt = 8 / es;
        if (nst == 1) {
            if (d + regs <= 32) {
                uint32_t nb = (uint32_t)(regs * 8);
                if (L) memcpy(Rr + 8 * d, M + addr, nb); else memcpy(M + addr, Rr + 8 * d, nb);
                addr += nb;
            } else {
                for (int r = 0; r < regs; ++r, addr += 8) {
                    uint8_t *p = Rr + 8 * ((d + r) & 31);
                    if (L) memcpy(p, M + addr, 8); else memcpy(M + addr, p, 8);
                }
            }
        } else {
            for (int r = 0; r < regs; ++r)
                for (int e = 0; e < cnt; ++e)
                    for (int k = 0; k < nst; ++k, addr += es) {
                        int reg = (d + r + k * inc) & 31;
                        uint8_t *p = Rr + 8 * reg + e * es;
                        if (L) memcpy(p, M + addr, es); else memcpy(M + addr, p, es);
                    }
        }
    } else {
        int sz = B >> 2, nst = (B & 3) + 1;
        if (sz == 3) {   /* load one element to all lanes */
            int T = bf(w, 5, 5), es = 1 << bf(w, 7, 6), regs = 1, inc = 1;
            if (nst == 1) regs = T ? 2 : 1; else inc = T ? 2 : 1;
            if (nst == 4 && bf(w, 7, 6) == 3) es = 4;
            for (int k = 0; k < nst; ++k, addr += es) {
                uint64_t v = 0; memcpy(&v, M + addr, es);
                for (int r = 0; r < (nst == 1 ? regs : 1); ++r) {
                    int reg = (d + (nst == 1 ? r : k * inc)) & 31;
                    for (int e = 0; e < 8 / es; ++e) put(Rr + 8 * reg, e, es, v);
                }
            }
        } else {
            int es = 1 << sz, ia = bf(w, 7, 4), idx, inc = 1;
            if (es == 1) idx = ia >> 1;
            else if (es == 2) { idx = ia >> 2; inc = (ia & 2) ? 2 : 1; }
            else { idx = ia >> 3; inc = (ia & 4) ? 2 : 1; }
            for (int k = 0; k < nst; ++k, addr += es) {
                uint8_t *p = Rr + 8 * ((d + k * inc) & 31) + idx * es;
                if (L) memcpy(p, M + addr, es); else memcpy(M + addr, p, es);
            }
        }
    }
    if (rm != 15) c->r[rn] = rm == 13 ? addr : start + c->r[rm];
}

/* VFP-space transfers that only exist with NEON */
static void core_transfer(CPU *c, uint32_t w) {
    int rt = bf(w, 15, 12);
    if (bf(w, 23, 23) && !bf(w, 20, 20)) {   /* vdup from a core register: B (22) and E (5) give the size */
        int be = (bf(w, 22, 22) << 1) | bf(w, 5, 5), Q = bf(w, 21, 21);
        int d = (bf(w, 7, 7) << 4) | bf(w, 19, 16);
        uint32_t v = c->r[rt];
        uint64_t dup = be == 2 ? (uint64_t)(v & 0xffu) * 0x0101010101010101ull
                     : be == 1 ? (uint64_t)(v & 0xffffu) * 0x0001000100010001ull
                     :           (uint64_t)v * 0x0000000100000001ull;
        c->f.dw[d] = dup;
        if (Q) c->f.dw[(d + 1) & 31] = dup;
        return;
    }
    int opc = (bf(w, 22, 21) << 2) | bf(w, 6, 5);
    int reg = (bf(w, 7, 7) << 4) | bf(w, 19, 16);
    int es, idx;
    if (opc & 8) { es = 1; idx = opc & 7; }
    else if (opc & 1) { es = 2; idx = (opc >> 1) & 3; }
    else { es = 4; idx = (opc >> 2) & 1; }
    uint8_t *p = R(c) + 8 * reg;
    if (bf(w, 20, 20)) c->r[rt] = bf(w, 23, 23) ? (uint32_t)get_u(p, idx, es) : (uint32_t)get_s(p, idx, es);
    else put(p, idx, es, c->r[rt]);
}

void neon(CPU *c, uint32_t w) {
    if ((w & 0xfe000000u) == 0xf2000000u) data_processing(c, w);
    else if ((w & 0xff100000u) == 0xf4000000u) load_store(c, w);
    else if ((w & 0x0f000f10u) == 0x0e000b10u) core_transfer(c, w);
    else trap(c, 0);
}
