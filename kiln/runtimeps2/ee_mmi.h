/* PocketKiln PS2 runtime - the R5900's multimedia instructions (128-bit SIMD on the general registers, and the
 * HI/LO pairs). Included by ee_rt.h. Each computes into a temporary first, as rd may be rs or rt; rd 0 is never
 * written.
 * SPDX-License-Identifier: MIT
 */
#ifndef EE_MMI_H
#define EE_MMI_H

#define MMI_BEGIN EeR o_; (void)c;
#define MMI_END if (d != &c->r[0]) *d = o_;
#define MMI_LANES(T, n, field, expr) \
    static inline void mmi_##T(Ee* c, EeR* d, const EeR* s, const EeR* t) { \
        MMI_BEGIN for (int i = 0; i < n; ++i) o_.field[i] = (expr); MMI_END }

static inline int32_t sat32(int64_t v) { return v > 0x7FFFFFFF ? 0x7FFFFFFF : v < INT32_MIN ? INT32_MIN : (int32_t)v; }
static inline int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline int8_t sat8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }

MMI_LANES(paddw, 4, w, s->w[i] + t->w[i])
MMI_LANES(psubw, 4, w, s->w[i] - t->w[i])
MMI_LANES(pcgtw, 4, w, s->sw[i] > t->sw[i] ? 0xFFFFFFFFu : 0)
MMI_LANES(pmaxw, 4, sw, s->sw[i] > t->sw[i] ? s->sw[i] : t->sw[i])
MMI_LANES(paddh, 8, h, (uint16_t)(s->h[i] + t->h[i]))
MMI_LANES(psubh, 8, h, (uint16_t)(s->h[i] - t->h[i]))
MMI_LANES(pcgth, 8, h, s->sh[i] > t->sh[i] ? 0xFFFF : 0)
MMI_LANES(pmaxh, 8, sh, s->sh[i] > t->sh[i] ? s->sh[i] : t->sh[i])
MMI_LANES(paddb, 16, b, (uint8_t)(s->b[i] + t->b[i]))
MMI_LANES(psubb, 16, b, (uint8_t)(s->b[i] - t->b[i]))
MMI_LANES(pcgtb, 16, b, s->sb[i] > t->sb[i] ? 0xFF : 0)
MMI_LANES(paddsw, 4, sw, sat32((int64_t)s->sw[i] + t->sw[i]))
MMI_LANES(psubsw, 4, sw, sat32((int64_t)s->sw[i] - t->sw[i]))
MMI_LANES(paddsh, 8, sh, sat16(s->sh[i] + t->sh[i]))
MMI_LANES(psubsh, 8, sh, sat16(s->sh[i] - t->sh[i]))
MMI_LANES(paddsb, 16, sb, sat8(s->sb[i] + t->sb[i]))
MMI_LANES(psubsb, 16, sb, sat8(s->sb[i] - t->sb[i]))
MMI_LANES(pabsw, 4, w, t->sw[i] == INT32_MIN ? 0x7FFFFFFFu : (uint32_t)(t->sw[i] < 0 ? -t->sw[i] : t->sw[i]))
MMI_LANES(pabsh, 8, h, t->sh[i] == -32768 ? 0x7FFF : (uint16_t)(t->sh[i] < 0 ? -t->sh[i] : t->sh[i]))
MMI_LANES(pceqw, 4, w, s->w[i] == t->w[i] ? 0xFFFFFFFFu : 0)
MMI_LANES(pceqh, 8, h, s->h[i] == t->h[i] ? 0xFFFF : 0)
MMI_LANES(pceqb, 16, b, s->b[i] == t->b[i] ? 0xFF : 0)
MMI_LANES(pminw, 4, sw, s->sw[i] < t->sw[i] ? s->sw[i] : t->sw[i])
MMI_LANES(pminh, 8, sh, s->sh[i] < t->sh[i] ? s->sh[i] : t->sh[i])
MMI_LANES(padsbh, 8, h, (uint16_t)(i < 4 ? s->h[i] - t->h[i] : s->h[i] + t->h[i]))
MMI_LANES(padduw, 4, w, (uint64_t)s->w[i] + t->w[i] > 0xFFFFFFFFull ? 0xFFFFFFFFu : s->w[i] + t->w[i])
MMI_LANES(psubuw, 4, w, s->w[i] > t->w[i] ? s->w[i] - t->w[i] : 0)
MMI_LANES(padduh, 8, h, s->h[i] + t->h[i] > 0xFFFF ? 0xFFFF : s->h[i] + t->h[i])
MMI_LANES(psubuh, 8, h, s->h[i] > t->h[i] ? s->h[i] - t->h[i] : 0)
MMI_LANES(paddub, 16, b, s->b[i] + t->b[i] > 0xFF ? 0xFF : s->b[i] + t->b[i])
MMI_LANES(psubub, 16, b, s->b[i] > t->b[i] ? s->b[i] - t->b[i] : 0)
MMI_LANES(pand, 2, d, s->d[i] & t->d[i])
MMI_LANES(por, 2, d, s->d[i] | t->d[i])
MMI_LANES(pxor, 2, d, s->d[i] ^ t->d[i])
MMI_LANES(pnor, 2, d, ~(s->d[i] | t->d[i]))
/* interleaves and packs */
MMI_LANES(pextlw, 4, w, (i & 1) ? s->w[i >> 1] : t->w[i >> 1])
MMI_LANES(pextuw, 4, w, (i & 1) ? s->w[2 + (i >> 1)] : t->w[2 + (i >> 1)])
MMI_LANES(pextlh, 8, h, (i & 1) ? s->h[i >> 1] : t->h[i >> 1])
MMI_LANES(pextuh, 8, h, (i & 1) ? s->h[4 + (i >> 1)] : t->h[4 + (i >> 1)])
MMI_LANES(pextlb, 16, b, (i & 1) ? s->b[i >> 1] : t->b[i >> 1])
MMI_LANES(pextub, 16, b, (i & 1) ? s->b[8 + (i >> 1)] : t->b[8 + (i >> 1)])
MMI_LANES(ppacw, 4, w, i < 2 ? t->w[2 * i] : s->w[2 * (i - 2)])
MMI_LANES(ppach, 8, h, i < 4 ? t->h[2 * i] : s->h[2 * (i - 4)])
MMI_LANES(ppacb, 16, b, i < 8 ? t->b[2 * i] : s->b[2 * (i - 8)])
MMI_LANES(pinth, 8, h, (i & 1) ? s->h[4 + (i >> 1)] : t->h[i >> 1])
MMI_LANES(pinteh, 8, h, (i & 1) ? s->h[i - 1] : t->h[i])
MMI_LANES(pcpyld, 2, d, i ? s->d[0] : t->d[0])
MMI_LANES(pcpyud, 2, d, i ? t->d[1] : s->d[1])
MMI_LANES(pcpyh, 8, h, t->h[i & 4])
MMI_LANES(pexew, 4, w, t->w[(i & 1) ? i : 2 - i])
MMI_LANES(pexcw, 4, w, t->w[i == 1 ? 2 : i == 2 ? 1 : i])
MMI_LANES(prot3w, 4, w, t->w[i == 3 ? 3 : (i + 1) % 3])
MMI_LANES(pexch, 8, h, t->h[(i & 4) | ((i & 3) == 1 ? 2 : (i & 3) == 2 ? 1 : (i & 3))])
MMI_LANES(pexeh, 8, h, t->h[(i & 4) | ((i & 3) == 0 ? 2 : (i & 3) == 2 ? 0 : (i & 3))])
MMI_LANES(prevh, 8, h, t->h[(i & 4) | (3 - (i & 3))])
MMI_LANES(pext5, 4, w, ((t->w[i] & 0x1F) << 3) | (((t->w[i] >> 5) & 0x1F) << 11) | (((t->w[i] >> 10) & 0x1F) << 19) | ((t->w[i] >> 15 & 1) << 31))
MMI_LANES(ppac5, 4, w, ((t->w[i] >> 3) & 0x1F) | (((t->w[i] >> 11) & 0x1F) << 5) | (((t->w[i] >> 19) & 0x1F) << 10) | ((t->w[i] >> 31) << 15))
/* variable shifts on words 0 and 2, sign-extended into the doublewords */
MMI_LANES(psllvw, 2, d, SX32(t->w[2 * i] << (s->w[2 * i] & 31)))
MMI_LANES(psrlvw, 2, d, SX32(t->w[2 * i] >> (s->w[2 * i] & 31)))
MMI_LANES(psravw, 2, d, SX32((uint32_t)(t->sw[2 * i] >> (s->w[2 * i] & 31))))

static inline void mmi_qfsrv(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    uint32_t sh = c->sa & 127;
    if (sh == 0) o_ = *t;
    else {
        /* {s:t} >> sh, low 128 bits, done bytewise on a 32-byte buffer when byte-aligned (the common case) */
        uint8_t buf[32];
        memcpy(buf, t->b, 16);
        memcpy(buf + 16, s->b, 16);
        uint32_t by = sh >> 3, bi = sh & 7;
        for (int i = 0; i < 16; ++i) {
            uint32_t lo = buf[i + by], hi = (i + by + 1) < 32 ? buf[i + by + 1] : 0;
            o_.b[i] = (uint8_t)((lo >> bi) | (bi ? hi << (8 - bi) : 0));
        }
    }
    MMI_END
}

static inline void mmi_plzcw(EeR* d, const EeR* s) {
    for (int i = 0; i < 2; ++i) {
        uint32_t v = s->w[i];
        if (v & 0x80000000u) v = ~v;
        d->w[i] = v ? (uint32_t)__builtin_clz(v) - 1 : 31;
    }
}

#define MMI_SHIFT(T, n, field, expr) \
    static inline void mmi_##T(EeR* d, const EeR* t, int sa) { EeR o_; for (int i = 0; i < n; ++i) o_.field[i] = (expr); *d = o_; }
MMI_SHIFT(psllh, 8, h, (uint16_t)(t->h[i] << (sa & 15)))
MMI_SHIFT(psrlh, 8, h, (uint16_t)(t->h[i] >> (sa & 15)))
MMI_SHIFT(psrah, 8, sh, (int16_t)(t->sh[i] >> (sa & 15)))
MMI_SHIFT(psllw, 4, w, t->w[i] << (sa & 31))
MMI_SHIFT(psrlw, 4, w, t->w[i] >> (sa & 31))
MMI_SHIFT(psraw, 4, sw, t->sw[i] >> (sa & 31))

/* HI/LO */
static inline void mmi_pmfhi(Ee* c, EeR* d, const EeR* s, const EeR* t) { (void)s; (void)t; if (d != &c->r[0]) *d = c->hi; }
static inline void mmi_pmflo(Ee* c, EeR* d, const EeR* s, const EeR* t) { (void)s; (void)t; if (d != &c->r[0]) *d = c->lo; }
static inline void mmi_pmthi(Ee* c, EeR* d, const EeR* s, const EeR* t) { (void)d; (void)t; c->hi = *s; }
static inline void mmi_pmtlo(Ee* c, EeR* d, const EeR* s, const EeR* t) { (void)d; (void)t; c->lo = *s; }

static inline void mmi_pmfhl(Ee* c, EeR* d, int fmt) {
    EeR o_ = {{0, 0}};
    const EeR *H = &c->hi, *L = &c->lo;
    switch (fmt) {
    case 0: o_.w[0] = L->w[0]; o_.w[1] = H->w[0]; o_.w[2] = L->w[2]; o_.w[3] = H->w[2]; break;   /* lw */
    case 1: o_.w[0] = L->w[1]; o_.w[1] = H->w[1]; o_.w[2] = L->w[3]; o_.w[3] = H->w[3]; break;   /* uw */
    case 2:                                                                                         /* slw */
        for (int i = 0; i < 2; ++i) {
            int64_t v = (int64_t)(((uint64_t)H->w[2 * i] << 32) | L->w[2 * i]);
            o_.d[i] = SX32(sat32(v));
        }
        break;
    case 3:   /* lh */
        o_.h[0] = L->h[0]; o_.h[1] = L->h[2]; o_.h[2] = H->h[0]; o_.h[3] = H->h[2];
        o_.h[4] = L->h[4]; o_.h[5] = L->h[6]; o_.h[6] = H->h[4]; o_.h[7] = H->h[6];
        break;
    case 4:   /* sh */
        o_.sh[0] = sat16(L->sw[0]); o_.sh[1] = sat16(L->sw[1]); o_.sh[2] = sat16(H->sw[0]); o_.sh[3] = sat16(H->sw[1]);
        o_.sh[4] = sat16(L->sw[2]); o_.sh[5] = sat16(L->sw[3]); o_.sh[6] = sat16(H->sw[2]); o_.sh[7] = sat16(H->sw[3]);
        break;
    }
    if (d != &c->r[0]) *d = o_;
}
static inline void mmi_pmthl(Ee* c, const EeR* s, int fmt) {
    if (fmt == 0) { c->lo.w[0] = s->w[0]; c->hi.w[0] = s->w[1]; c->lo.w[2] = s->w[2]; c->hi.w[2] = s->w[3]; }
}

/* multiplies and divides into HI/LO (lanes 0 and 1 of the doubleword pairs) */
static inline void mmi_pmultw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 2; ++i) {
        int64_t p = (int64_t)s->sw[2 * i] * t->sw[2 * i];
        o_.d[i] = (uint64_t)p; c->lo.d[i] = SX32(p); c->hi.d[i] = SX32(p >> 32);
    }
    MMI_END
}
static inline void mmi_pmultuw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 2; ++i) {
        uint64_t p = (uint64_t)s->w[2 * i] * t->w[2 * i];
        o_.d[i] = p; c->lo.d[i] = SX32(p); c->hi.d[i] = SX32(p >> 32);
    }
    MMI_END
}
static inline void mmi_pmaddw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 2; ++i) {
        int64_t p = (int64_t)(((uint64_t)c->hi.w[2 * i] << 32) | c->lo.w[2 * i]) + (int64_t)s->sw[2 * i] * t->sw[2 * i];
        o_.d[i] = (uint64_t)p; c->lo.d[i] = SX32(p); c->hi.d[i] = SX32(p >> 32);
    }
    MMI_END
}
static inline void mmi_pmadduw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 2; ++i) {
        uint64_t p = (((uint64_t)c->hi.w[2 * i] << 32) | c->lo.w[2 * i]) + (uint64_t)s->w[2 * i] * t->w[2 * i];
        o_.d[i] = p; c->lo.d[i] = SX32(p); c->hi.d[i] = SX32(p >> 32);
    }
    MMI_END
}
static inline void mmi_pmsubw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 2; ++i) {
        int64_t p = (int64_t)(((uint64_t)c->hi.w[2 * i] << 32) | c->lo.w[2 * i]) - (int64_t)s->sw[2 * i] * t->sw[2 * i];
        o_.d[i] = (uint64_t)p; c->lo.d[i] = SX32(p); c->hi.d[i] = SX32(p >> 32);
    }
    MMI_END
}
static inline void mmi_pdivw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    (void)d;
    for (int i = 0; i < 2; ++i) ee_div(&c->lo.d[i], &c->hi.d[i], s->sw[2 * i], t->sw[2 * i]);
}
static inline void mmi_pdivuw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    (void)d;
    for (int i = 0; i < 2; ++i) ee_divu(&c->lo.d[i], &c->hi.d[i], s->w[2 * i], t->w[2 * i]);
}
static inline void mmi_pdivbw(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    (void)d;
    int32_t div = t->sh[0];
    for (int i = 0; i < 4; ++i) {
        int32_t n = s->sw[i];
        if (div == 0) { c->lo.sw[i] = n < 0 ? 1 : -1; c->hi.sw[i] = n; }
        else if (n == INT32_MIN && div == -1) { c->lo.sw[i] = INT32_MIN; c->hi.sw[i] = 0; }
        else { c->lo.sw[i] = n / div; c->hi.sw[i] = n % div; }
    }
}
/* halfword products: p[i] = s.h[i] * t.h[i]; LO gets 0,1,4,5 and HI 2,3,6,7 */
static inline int mmi_hl(int i, int* hi) { *hi = (i & 2) != 0; return (i & 1) | ((i & 4) >> 1); }
static inline void mmi_hwork(Ee* c, EeR* d, const EeR* s, const EeR* t, int mode) {
    MMI_BEGIN
    for (int i = 0; i < 8; ++i) {
        int hi, k = mmi_hl(i, &hi);
        int32_t p = (int32_t)s->sh[i] * t->sh[i];
        int32_t* r = hi ? &c->hi.sw[k] : &c->lo.sw[k];
        *r = mode == 0 ? p : mode == 1 ? *r + p : *r - p;
    }
    o_.w[0] = c->lo.w[0]; o_.w[1] = c->hi.w[0]; o_.w[2] = c->lo.w[2]; o_.w[3] = c->hi.w[2];
    MMI_END
}
static inline void mmi_pmulth(Ee* c, EeR* d, const EeR* s, const EeR* t) { mmi_hwork(c, d, s, t, 0); }
static inline void mmi_pmaddh(Ee* c, EeR* d, const EeR* s, const EeR* t) { mmi_hwork(c, d, s, t, 1); }
static inline void mmi_pmsubh(Ee* c, EeR* d, const EeR* s, const EeR* t) { mmi_hwork(c, d, s, t, 2); }
static inline void mmi_phmadh(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 4; ++i) {
        int32_t v = (int32_t)s->sh[2 * i + 1] * t->sh[2 * i + 1] + (int32_t)s->sh[2 * i] * t->sh[2 * i];
        if (i & 1) c->hi.sw[(i >> 1) * 2] = v; else c->lo.sw[(i >> 1) * 2] = v;
        o_.sw[i] = v;
    }
    MMI_END
}
static inline void mmi_phmsbh(Ee* c, EeR* d, const EeR* s, const EeR* t) {
    MMI_BEGIN
    for (int i = 0; i < 4; ++i) {
        int32_t v = (int32_t)s->sh[2 * i + 1] * t->sh[2 * i + 1] - (int32_t)s->sh[2 * i] * t->sh[2 * i];
        if (i & 1) c->hi.sw[(i >> 1) * 2] = v; else c->lo.sw[(i >> 1) * 2] = v;
        o_.sw[i] = v;
    }
    MMI_END
}

#endif
