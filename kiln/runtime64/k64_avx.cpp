// PocketKiln 64-bit runtime - AVX/AVX2 instructions the 128-bit helper (k64_vec) doesn't cover: the AVX-only ones at
// either width (broadcasts, permutes, variable shifts, dword blends, masked moves, half floats) and the 256-bit forms
// that cross the two 128-bit lanes. Lane-wise 256-bit forms don't come here: the recompiler runs their 128-bit form
// on each half. Windows games never get here (they're told there's no AVX); PS5 games, built for Zen 2, do.
// SPDX-License-Identifier: MIT
#include "k64_rt.h"

#include <Zydis/Zydis.h>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

uint64_t* gpr(K64* c, int idx) { return &c->r[(idx >= 200 ? idx - 200 : idx - 100) & 15]; }   // as in k64_cpu.cpp

union Y {
    uint8_t b[32];
    uint16_t w[16];
    uint32_t d[8];
    uint64_t q[4];
    int8_t sb[32];
    int16_t sw[16];
    int32_t sd[8];
    int64_t sq[4];
    float f[8];
    double fd[4];
    KX h[2];
};

// IEEE half <-> single, round to nearest even (and truncation for rounding mode 3)
float h2f(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 0x3FF, u;
    if (e == 31) u = s | 0x7F800000u | (m << 13) | (m ? 0x400000u : 0);   // a NaN comes out quiet, as on the CPU
    else if (e) u = s | ((e + 112) << 23) | (m << 13);
    else if (!m) u = s;
    else {   // subnormal: normalise
        e = 113;
        while (!(m & 0x400)) { m <<= 1; --e; }
        u = s | (e << 23) | ((m & 0x3FF) << 13);
    }
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
uint16_t f2h(float f, int mode) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    uint32_t s = (u >> 16) & 0x8000, e = (u >> 23) & 0xFF, m = u & 0x7FFFFF;
    if (e == 0xFF) return (uint16_t)(s | 0x7C00 | (m ? 0x200 | (m >> 13) : 0));
    int ex = (int)e - 127 + 15;
    if (ex >= 31) return (uint16_t)(mode == 3 ? s | 0x7BFF : s | 0x7C00);
    uint32_t mant;
    int shift;
    if (ex <= 0) {   // subnormal half
        if (ex < -10) return (uint16_t)s;
        mant = m | 0x800000;
        shift = 14 - ex;
    } else {
        mant = m;
        shift = 13;
    }
    uint32_t r = mant >> shift, rem = mant & ((1u << shift) - 1), half = 1u << (shift - 1);
    if (mode != 3 && (rem > half || (rem == half && (r & 1)))) ++r;
    uint32_t out = ex <= 0 ? r : ((uint32_t)ex << 10) + r;   // a mantissa carry rolls into the exponent
    return (uint16_t)(s | out);
}

int32_t cvt_i32(double v, bool trunc) {
    if (std::isnan(v)) return INT32_MIN;
    double r = trunc ? std::trunc(v) : std::nearbyint(v);
    if (r >= 2147483648.0 || r < -2147483648.0) return INT32_MIN;
    return (int32_t)r;
}

}  // namespace

extern "C" void k64_vec256(K64* c, uint64_t va, int op, int dst, int ai, int bi, uint64_t ea, int has_imm, uint32_t imm,
                           int mem_bits, int wide) {
    const char* name = ZydisMnemonicGetString((ZydisMnemonic)op);
    const char* base = name[0] == 'v' ? name + 1 : name;
    auto is = [&](const char* n) { return std::strcmp(base, n) == 0; };
    const int N = wide ? 32 : 16;   // bytes in the vector

    // masked moves read and write only the selected elements (the others may be unmapped)
    if (is("maskmovps") || is("maskmovpd") || is("pmaskmovd") || is("pmaskmovq")) {
        int es = (is("maskmovps") || is("pmaskmovd")) ? 4 : 8, n = N / es;
        Y mk{}, v{};
        std::memcpy(&mk.h[0], &c->x[ai], 16);
        if (wide) std::memcpy(&mk.h[1], &c->xh[ai], 16);
        if (dst == -2) {   // store: [mem] <- src where the mask's element is negative
            std::memcpy(&v.h[0], &c->x[bi], 16);
            if (wide) std::memcpy(&v.h[1], &c->xh[bi], 16);
            for (int i = 0; i < n; ++i)
                if (mk.b[i * es + es - 1] & 0x80) std::memcpy((void*)(uintptr_t)(ea + i * es), v.b + i * es, es);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            return;
        }
        for (int i = 0; i < n; ++i)
            if (mk.b[i * es + es - 1] & 0x80) std::memcpy(v.b + i * es, (const void*)(uintptr_t)(ea + i * es), es);
        c->x[dst] = v.h[0];
        c->xh[dst] = wide ? v.h[1] : KX{};
        return;
    }

    auto load = [&](int idx, Y& v) {
        std::memset(&v, 0, sizeof v);
        if (idx >= 0 && idx < 16) {
            v.h[0] = c->x[idx];
            v.h[1] = c->xh[idx];
        } else if (idx == -2) {
            int bytes = mem_bits / 8;
            if (bytes <= 0 || bytes > 32) bytes = 32;
            std::memcpy(&v, (const void*)(uintptr_t)ea, bytes);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
        } else if (idx >= 100) v.q[0] = *gpr(c, idx);
    };
    Y A, B, D;
    load(ai, A);
    load(bi, B);
    std::memset(&D, 0, sizeof D);
    // results: a vector register gets N bytes, the rest of its 256 bits cleared (VEX); memory gets `bytes`
    auto put = [&](int bytes) {
        if (dst >= 0 && dst < 16) {
            if (bytes < 32) std::memset(D.b + bytes, 0, 32 - bytes);
            c->x[dst] = D.h[0];
            c->xh[dst] = D.h[1];
        } else if (dst == -2) {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            std::memcpy((void*)(uintptr_t)ea, &D, bytes);
        }
    };
    const Y& S = B;   // the source of one-source forms (the recompiler passes it as both a and b)

    // ---- broadcasts
    if (is("broadcastss") || is("pbroadcastd")) { for (int i = 0; i < N / 4; ++i) D.d[i] = S.d[0]; return put(N); }
    if (is("broadcastsd") || is("pbroadcastq")) { for (int i = 0; i < N / 8; ++i) D.q[i] = S.q[0]; return put(N); }
    if (is("pbroadcastb")) { for (int i = 0; i < N; ++i) D.b[i] = S.b[0]; return put(N); }
    if (is("pbroadcastw")) { for (int i = 0; i < N / 2; ++i) D.w[i] = S.w[0]; return put(N); }
    if (is("broadcastf128") || is("broadcasti128")) { D.h[0] = D.h[1] = S.h[0]; return put(32); }
    // ---- 128-bit halves
    if (is("insertf128") || is("inserti128")) { D = A; D.h[imm & 1] = B.h[0]; return put(32); }
    if (is("extractf128") || is("extracti128")) { D.h[0] = S.h[imm & 1]; return put(16); }
    if (is("perm2f128") || is("perm2i128")) {
        for (int h = 0; h < 2; ++h) {
            uint32_t sel = (imm >> (4 * h)) & 0xF;
            if (sel & 8) std::memset(&D.h[h], 0, 16);
            else D.h[h] = (sel & 2 ? B : A).h[sel & 1];
        }
        return put(32);
    }
    // ---- permutes
    if (is("permq") || is("permpd")) { for (int i = 0; i < 4; ++i) D.q[i] = S.q[(imm >> (2 * i)) & 3]; return put(32); }
    if (is("permd") || is("permps")) { for (int i = 0; i < 8; ++i) D.d[i] = B.d[A.d[i] & 7]; return put(32); }
    if (is("permilps")) {
        for (int l = 0; l < N / 16; ++l)
            for (int i = 0; i < 4; ++i)
                D.d[l * 4 + i] = has_imm ? S.d[l * 4 + ((imm >> (2 * i)) & 3)] : A.d[l * 4 + (B.d[l * 4 + i] & 3)];
        return put(N);
    }
    if (is("permilpd")) {
        for (int l = 0; l < N / 16; ++l)
            for (int i = 0; i < 2; ++i)
                D.q[l * 2 + i] = has_imm ? S.q[l * 2 + ((imm >> (l * 2 + i)) & 1)] : A.q[l * 2 + ((B.q[l * 2 + i] >> 1) & 1)];
        return put(N);
    }
    // ---- per-element shifts and dword blends
    if (is("psllvd")) { for (int i = 0; i < N / 4; ++i) D.d[i] = B.d[i] > 31 ? 0 : A.d[i] << B.d[i]; return put(N); }
    if (is("psrlvd")) { for (int i = 0; i < N / 4; ++i) D.d[i] = B.d[i] > 31 ? 0 : A.d[i] >> B.d[i]; return put(N); }
    if (is("psravd")) { for (int i = 0; i < N / 4; ++i) D.sd[i] = A.sd[i] >> (B.d[i] > 31 ? 31 : B.d[i]); return put(N); }
    if (is("psllvq")) { for (int i = 0; i < N / 8; ++i) D.q[i] = B.q[i] > 63 ? 0 : A.q[i] << B.q[i]; return put(N); }
    if (is("psrlvq")) { for (int i = 0; i < N / 8; ++i) D.q[i] = B.q[i] > 63 ? 0 : A.q[i] >> B.q[i]; return put(N); }
    if (is("pblendd")) { for (int i = 0; i < N / 4; ++i) D.d[i] = (imm >> i) & 1 ? B.d[i] : A.d[i]; return put(N); }
    // ---- 256-bit shifts by a register count (one count for all elements)
    if (is("psllw") || is("pslld") || is("psllq") || is("psrlw") || is("psrld") || is("psrlq") || is("psraw") || is("psrad")) {
        uint64_t n = B.q[0];
        char kind = base[2];   // l(eft), r(ight, logical) or a(rithmetic)
        if (kind == 'r' && base[3] == 'a') kind = 'a';
        char sz = base[std::strlen(base) - 1];   // w d q
        int bits = sz == 'w' ? 16 : sz == 'd' ? 32 : 64;
        for (int i = 0; i < 256 / bits; ++i) {
            if (bits == 16) {
                if (kind == 'a') D.sw[i] = (int16_t)(A.sw[i] >> (n > 15 ? 15 : n));
                else D.w[i] = n > 15 ? 0 : kind == 'l' ? (uint16_t)(A.w[i] << n) : (uint16_t)(A.w[i] >> n);
            } else if (bits == 32) {
                if (kind == 'a') D.sd[i] = A.sd[i] >> (n > 31 ? 31 : n);
                else D.d[i] = n > 31 ? 0 : kind == 'l' ? A.d[i] << n : A.d[i] >> n;
            } else D.q[i] = n > 63 ? 0 : kind == 'l' ? A.q[i] << n : A.q[i] >> n;
        }
        return put(32);
    }
    // ---- tests (flags go back through the saved-flags slots, as for ptest)
    if (is("ptest") || is("testps") || is("testpd")) {
        uint64_t sel = is("ptest") ? ~0ull : is("testps") ? 0x8000000080000000ull : 0x8000000000000000ull;
        bool zf = true, cf = true;
        for (int i = 0; i < N / 8; ++i) {
            if (A.q[i] & B.q[i] & sel) zf = false;
            if (~A.q[i] & B.q[i] & sel) cf = false;
        }
        c->lfx = (zf ? KFL_ZF : 0) | (cf ? KFL_CF : 0);
        c->lfk = KF64(K64F_EAGER, 3);
        return;
    }
    // ---- sign masks to a register
    if (is("movmskps") || is("movmskpd") || is("pmovmskb")) {
        uint32_t r = 0;
        if (is("movmskps")) for (int i = 0; i < N / 4; ++i) r |= (S.d[i] >> 31) << i;
        else if (is("movmskpd")) for (int i = 0; i < N / 8; ++i) r |= (uint32_t)(S.q[i] >> 63) << i;
        else for (int i = 0; i < N; ++i) r |= (uint32_t)(S.b[i] >> 7) << i;
        if (dst >= 100) *gpr(c, dst) = r;
        return;
    }
    // ---- widening moves (ymm <- xmm / memory)
    if (std::strncmp(base, "pmovzx", 6) == 0 || std::strncmp(base, "pmovsx", 6) == 0) {
        bool sx = base[4] == 's';
        char f = base[6], t = base[7];
        int fb = f == 'b' ? 1 : f == 'w' ? 2 : 4, tb = t == 'w' ? 2 : t == 'd' ? 4 : 8;
        for (int i = 0; i < N / tb; ++i) {
            int64_t v;
            if (fb == 1) v = sx ? (int64_t)S.sb[i] : (int64_t)S.b[i];
            else if (fb == 2) v = sx ? (int64_t)S.sw[i] : (int64_t)S.w[i];
            else v = sx ? (int64_t)S.sd[i] : (int64_t)S.d[i];
            std::memcpy(D.b + i * tb, &v, tb);
        }
        return put(N);
    }
    // ---- conversions between widths
    if (is("cvtps2pd")) { for (int i = 0; i < N / 8; ++i) D.fd[i] = S.f[i]; return put(N); }
    if (is("cvtdq2pd")) { for (int i = 0; i < N / 8; ++i) D.fd[i] = S.sd[i]; return put(N); }
    if (is("cvtpd2ps")) { for (int i = 0; i < N / 8; ++i) D.f[i] = (float)S.fd[i]; return put(16); }
    if (is("cvttpd2dq") || is("cvtpd2dq")) { for (int i = 0; i < N / 8; ++i) D.sd[i] = cvt_i32(S.fd[i], base[3] == 't'); return put(16); }
    if (is("cvtph2ps")) { for (int i = 0; i < N / 4; ++i) D.f[i] = h2f(S.w[i]); return put(N); }
    if (is("cvtps2ph")) {
        int mode = (imm & 4) ? (int)((c->mxcsr >> 13) & 3) : (int)(imm & 3);
        for (int i = 0; i < N / 4; ++i) D.w[i] = f2h(A.f[i], mode);
        return put(N / 2);
    }

    std::fprintf(stderr, "[kiln64] AVX instruction %s (%d-bit) at %#llx isn't supported\n", name, wide ? 256 : 128, (unsigned long long)va);
    k64_unimpl(c, va, name);
}
