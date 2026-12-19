// PocketKiln 64-bit runtime - CPU helpers called from recompiled x86-64 code: the vector instructions
// the recompiler doesn't inline, string instructions, CPUID and the x87 instructions MSVC's CRT uses.
// SPDX-License-Identifier: MIT
#include "k64_rt.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <string>

namespace {

double now_seconds() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

template <typename T> T sat(int64_t v) {
    if (v < (int64_t)std::numeric_limits<T>::min()) return std::numeric_limits<T>::min();
    if (v > (int64_t)std::numeric_limits<T>::max()) return std::numeric_limits<T>::max();
    return (T)v;
}

bool cmp_pred(double a, double b, uint32_t p) {
    bool un = a != a || b != b;
    switch (p & 7) {
    case 0: return !un && a == b;
    case 1: return !un && a < b;
    case 2: return !un && a <= b;
    case 3: return un;
    case 4: return un || a != b;
    case 5: return un || !(a < b);
    case 6: return un || !(a <= b);
    default: return !un;
    }
}

int32_t cvt32(const K64* c, double v, bool tr) { return k64cvt32(tr ? std::trunc(v) : k64round(c, v)); }

uint64_t* gpr(K64* c, int idx) { return &c->r[(idx >= 200 ? idx - 200 : idx - 100) & 15]; }
bool gpr64(int idx) { return idx >= 200; }

double round_imm(const K64* c, double v, uint32_t imm) {
    switch ((imm & 4) ? (c->mxcsr >> 13) & 3 : imm & 3) {
    case 0: return std::nearbyint(v);
    case 1: return std::floor(v);
    case 2: return std::ceil(v);
    default: return std::trunc(v);
    }
}

} // namespace

extern "C" {

void k64_cpuid(K64* c) {
    uint32_t leaf = (uint32_t)c->r[0], sub = (uint32_t)c->r[1];
    uint32_t a = 0, b = 0, cc = 0, d = 0;
    switch (leaf) {
    case 0: a = 7; b = 0x756E6547; d = 0x49656E69; cc = 0x6C65746E; break;   // GenuineIntel
    case 1:
        a = 0x000306A9;                       // a 2012-era Core i7
        b = 0x00100800;
        cc = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19);   // SSE3, SSSE3, CMPXCHG16B, SSE4.1 (no SSE4.2, AVX, FMA)
        d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;
    case 7: (void)sub; break;                 // no AVX2, BMI, ERMS...
    case 0x80000000: a = 0x80000006; break;
    case 0x80000001: cc = 1u; d = (1u << 29) | (1u << 20) | (1u << 11); break;  // LAHF, long mode, NX, SYSCALL
    case 0x80000002: case 0x80000003: case 0x80000004: {
        static const char brand[49] = "PocketKiln ARM64 (recompiled)                   ";
        const char* p = brand + (leaf - 0x80000002) * 16;
        std::memcpy(&a, p, 4); std::memcpy(&b, p + 4, 4); std::memcpy(&cc, p + 8, 4); std::memcpy(&d, p + 12, 4);
        break;
    }
    case 0x80000006: cc = (256u << 16) | (6u << 12) | 64u; break;   // 256 KB L2, 8-way, 64-byte cache line
    default: break;
    }
    c->r[0] = a; c->r[3] = b; c->r[1] = cc; c->r[2] = d;
}

uint64_t k64_rdtsc(void) { return (uint64_t)(now_seconds() * 3.0e9); }

// ---------------------------------------------------------------- string instructions
static inline uint64_t rdn(uint64_t a, int size) {
    switch (size) { case 1: return m8(a); case 2: return m16(a); case 4: return m32(a); default: return m64(a); }
}
static inline void wrn(uint64_t a, int size, uint64_t v) {
    switch (size) { case 1: w8(a, (uint8_t)v); break; case 2: w16(a, (uint16_t)v); break; case 4: w32(a, (uint32_t)v); break; default: w64(a, v); }
}

void k64_rep_movs(K64* c, int size, int rep) {
    uint64_t n = rep ? c->r[1] : 1;
    if (!n) return;
    uint64_t d = c->r[7], s = c->r[6], bytes = n * size;
    if (!c->df && (d <= s || d >= s + bytes)) {
        // no overlap that a forward element-by-element copy would see differently
        std::memmove((void*)(uintptr_t)d, (const void*)(uintptr_t)s, bytes);
        c->r[6] += bytes; c->r[7] += bytes;
    } else if (!c->df) {
        for (uint64_t k = 0; k < n; ++k) { wrn(c->r[7], size, rdn(c->r[6], size)); c->r[6] += size; c->r[7] += size; }
    } else {
        for (uint64_t k = 0; k < n; ++k) { wrn(c->r[7], size, rdn(c->r[6], size)); c->r[6] -= size; c->r[7] -= size; }
    }
    if (rep) c->r[1] = 0;
}

void k64_rep_stos(K64* c, int size, int rep) {
    uint64_t n = rep ? c->r[1] : 1;
    if (!n) return;
    uint64_t v = c->r[0];
    if (!c->df && size == 1) {
        std::memset((void*)(uintptr_t)c->r[7], (int)(uint8_t)v, n);
        c->r[7] += n;
    } else {
        int64_t step = c->df ? -size : size;
        for (uint64_t k = 0; k < n; ++k) { wrn(c->r[7], size, v); c->r[7] += step; }
    }
    if (rep) c->r[1] = 0;
}

void k64_lods(K64* c, int size, int rep) {
    uint64_t n = rep ? c->r[1] : 1;
    int64_t step = c->df ? -size : size;
    for (uint64_t k = 0; k < n; ++k) {
        uint64_t v = rdn(c->r[6], size);
        if (size == 4) c->r[0] = (uint32_t)v;
        else if (size == 8) c->r[0] = v;
        else { uint64_t m = size == 1 ? 0xFF : 0xFFFF; c->r[0] = (c->r[0] & ~m) | v; }
        c->r[6] += step;
    }
    if (rep) c->r[1] = 0;
}

uint64_t k64_rep_cmps(K64* c, int size, int rep, int repz, uint64_t* fa, uint64_t* fb) {
    int64_t step = c->df ? -size : size;
    uint64_t a = 0, b = 0;
    do {
        a = rdn(c->r[6], size);
        b = rdn(c->r[7], size);
        c->r[6] += step; c->r[7] += step;
        if (!rep) break;
        c->r[1]--;
        if (repz ? a != b : a == b) break;
    } while (c->r[1]);
    *fa = a; *fb = b;
    return (a - b) & kmask64(size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3);
}

uint64_t k64_rep_scas(K64* c, int size, int rep, int repz, uint64_t* fa, uint64_t* fb) {
    int64_t step = c->df ? -size : size;
    uint64_t m = kmask64(size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3);
    uint64_t a = c->r[0] & m, b = 0;
    do {
        b = rdn(c->r[7], size);
        c->r[7] += step;
        if (!rep) break;
        c->r[1]--;
        if (repz ? a != b : a == b) break;
    } while (c->r[1]);
    *fa = a; *fb = b;
    return (a - b) & m;
}

// ---------------------------------------------------------------- vector instructions
// dst, a, b: xmm 0-15, GPR 100+i (32-bit) or 200+i (64-bit), -2 memory at ea, -1 none. The result is
// "dst = a op b": for SSE two-operand forms a is the destination itself; ops with one source read b.
void k64_vec(K64* c, uint64_t va, int op, int dst, int ai, int bi, uint64_t ea, int has_imm, uint32_t imm, int mem_bits) {
    const auto m = (ZydisMnemonic)op;
    const char* name = ZydisMnemonicGetString(m);
    auto load = [&](int idx, KX& v) {
        std::memset(&v, 0, sizeof v);
        if (idx >= 0 && idx < 16) v = c->x[idx];
        else if (idx == -2) {
            int bytes = mem_bits / 8;
            std::memcpy(&v, (const void*)(uintptr_t)ea, bytes > 16 || bytes <= 0 ? 16 : bytes);
        } else if (idx >= 100) v.q[0] = *gpr(c, idx);
    };
    KX A, B;
    load(ai, A);
    load(bi, B);
    KX D = A;     // results start from the first source: lanes an op doesn't write come from it
    auto done = [&]() { if (dst >= 0 && dst < 16) c->x[dst] = D; };
    // the first source for two-operand forms that read only their source (shuffles, conversions)
    const KX& S = B;
    // strip a leading 'v' so VEX forms share the code
    const char* base = (name[0] == 'v' && std::strcmp(name, "vzeroupper") != 0) ? name + 1 : name;
    auto is = [&](const char* n) { return std::strcmp(base, n) == 0; };

    // ---- packed integer
    if (is("paddb")) { for (int i = 0; i < 16; ++i) D.b[i] = A.b[i] + B.b[i]; return done(); }
    if (is("paddw")) { for (int i = 0; i < 8; ++i) D.w[i] = A.w[i] + B.w[i]; return done(); }
    if (is("paddd")) { for (int i = 0; i < 4; ++i) D.d[i] = A.d[i] + B.d[i]; return done(); }
    if (is("paddq")) { for (int i = 0; i < 2; ++i) D.q[i] = A.q[i] + B.q[i]; return done(); }
    if (is("psubb")) { for (int i = 0; i < 16; ++i) D.b[i] = A.b[i] - B.b[i]; return done(); }
    if (is("psubw")) { for (int i = 0; i < 8; ++i) D.w[i] = A.w[i] - B.w[i]; return done(); }
    if (is("psubd")) { for (int i = 0; i < 4; ++i) D.d[i] = A.d[i] - B.d[i]; return done(); }
    if (is("psubq")) { for (int i = 0; i < 2; ++i) D.q[i] = A.q[i] - B.q[i]; return done(); }
    if (is("paddsb")) { for (int i = 0; i < 16; ++i) D.sb[i] = sat<int8_t>((int)A.sb[i] + B.sb[i]); return done(); }
    if (is("paddsw")) { for (int i = 0; i < 8; ++i) D.sw[i] = sat<int16_t>((int)A.sw[i] + B.sw[i]); return done(); }
    if (is("paddusb")) { for (int i = 0; i < 16; ++i) D.b[i] = sat<uint8_t>((int)A.b[i] + B.b[i]); return done(); }
    if (is("paddusw")) { for (int i = 0; i < 8; ++i) D.w[i] = sat<uint16_t>((int)A.w[i] + B.w[i]); return done(); }
    if (is("psubsb")) { for (int i = 0; i < 16; ++i) D.sb[i] = sat<int8_t>((int)A.sb[i] - B.sb[i]); return done(); }
    if (is("psubsw")) { for (int i = 0; i < 8; ++i) D.sw[i] = sat<int16_t>((int)A.sw[i] - B.sw[i]); return done(); }
    if (is("psubusb")) { for (int i = 0; i < 16; ++i) D.b[i] = sat<uint8_t>((int)A.b[i] - B.b[i]); return done(); }
    if (is("psubusw")) { for (int i = 0; i < 8; ++i) D.w[i] = sat<uint16_t>((int)A.w[i] - B.w[i]); return done(); }
    if (is("pmullw")) { for (int i = 0; i < 8; ++i) D.w[i] = (uint16_t)(A.sw[i] * B.sw[i]); return done(); }
    if (is("pmulhw")) { for (int i = 0; i < 8; ++i) D.w[i] = (uint16_t)((A.sw[i] * B.sw[i]) >> 16); return done(); }
    if (is("pmulhuw")) { for (int i = 0; i < 8; ++i) D.w[i] = (uint16_t)(((uint32_t)A.w[i] * B.w[i]) >> 16); return done(); }
    if (is("pmulld")) { for (int i = 0; i < 4; ++i) D.d[i] = (uint32_t)((int64_t)A.sd[i] * B.sd[i]); return done(); }
    if (is("pmuludq")) { D.q[0] = (uint64_t)A.d[0] * B.d[0]; D.q[1] = (uint64_t)A.d[2] * B.d[2]; return done(); }
    if (is("pmuldq")) { D.sq[0] = (int64_t)A.sd[0] * B.sd[0]; D.sq[1] = (int64_t)A.sd[2] * B.sd[2]; return done(); }
    if (is("pmaddwd")) { for (int i = 0; i < 4; ++i) D.d[i] = (uint32_t)(A.sw[2 * i] * B.sw[2 * i] + A.sw[2 * i + 1] * B.sw[2 * i + 1]); return done(); }
    if (is("pavgb")) { for (int i = 0; i < 16; ++i) D.b[i] = (uint8_t)((A.b[i] + B.b[i] + 1) >> 1); return done(); }
    if (is("pavgw")) { for (int i = 0; i < 8; ++i) D.w[i] = (uint16_t)((A.w[i] + B.w[i] + 1) >> 1); return done(); }
    if (is("psadbw")) {
        for (int h = 0; h < 2; ++h) { uint32_t s = 0; for (int i = 0; i < 8; ++i) s += std::abs((int)A.b[h * 8 + i] - (int)B.b[h * 8 + i]); D.q[h] = s; }
        return done();
    }
    if (is("pminub")) { for (int i = 0; i < 16; ++i) D.b[i] = std::min(A.b[i], B.b[i]); return done(); }
    if (is("pmaxub")) { for (int i = 0; i < 16; ++i) D.b[i] = std::max(A.b[i], B.b[i]); return done(); }
    if (is("pminsb")) { for (int i = 0; i < 16; ++i) D.sb[i] = std::min(A.sb[i], B.sb[i]); return done(); }
    if (is("pmaxsb")) { for (int i = 0; i < 16; ++i) D.sb[i] = std::max(A.sb[i], B.sb[i]); return done(); }
    if (is("pminuw")) { for (int i = 0; i < 8; ++i) D.w[i] = std::min(A.w[i], B.w[i]); return done(); }
    if (is("pmaxuw")) { for (int i = 0; i < 8; ++i) D.w[i] = std::max(A.w[i], B.w[i]); return done(); }
    if (is("pminsw")) { for (int i = 0; i < 8; ++i) D.sw[i] = std::min(A.sw[i], B.sw[i]); return done(); }
    if (is("pmaxsw")) { for (int i = 0; i < 8; ++i) D.sw[i] = std::max(A.sw[i], B.sw[i]); return done(); }
    if (is("pminud")) { for (int i = 0; i < 4; ++i) D.d[i] = std::min(A.d[i], B.d[i]); return done(); }
    if (is("pmaxud")) { for (int i = 0; i < 4; ++i) D.d[i] = std::max(A.d[i], B.d[i]); return done(); }
    if (is("pminsd")) { for (int i = 0; i < 4; ++i) D.sd[i] = std::min(A.sd[i], B.sd[i]); return done(); }
    if (is("pmaxsd")) { for (int i = 0; i < 4; ++i) D.sd[i] = std::max(A.sd[i], B.sd[i]); return done(); }
    if (is("pabsb")) { for (int i = 0; i < 16; ++i) D.b[i] = (uint8_t)std::abs((int)S.sb[i]); return done(); }
    if (is("pabsw")) { for (int i = 0; i < 8; ++i) D.w[i] = (uint16_t)std::abs((int)S.sw[i]); return done(); }
    if (is("pabsd")) { for (int i = 0; i < 4; ++i) D.d[i] = (uint32_t)std::llabs((long long)S.sd[i]); return done(); }
    if (is("pcmpeqb")) { for (int i = 0; i < 16; ++i) D.b[i] = A.b[i] == B.b[i] ? 0xFF : 0; return done(); }
    if (is("pcmpeqw")) { for (int i = 0; i < 8; ++i) D.w[i] = A.w[i] == B.w[i] ? 0xFFFF : 0; return done(); }
    if (is("pcmpeqd")) { for (int i = 0; i < 4; ++i) D.d[i] = A.d[i] == B.d[i] ? ~0u : 0; return done(); }
    if (is("pcmpeqq")) { for (int i = 0; i < 2; ++i) D.q[i] = A.q[i] == B.q[i] ? ~0ull : 0; return done(); }
    if (is("pcmpgtb")) { for (int i = 0; i < 16; ++i) D.b[i] = A.sb[i] > B.sb[i] ? 0xFF : 0; return done(); }
    if (is("pcmpgtw")) { for (int i = 0; i < 8; ++i) D.w[i] = A.sw[i] > B.sw[i] ? 0xFFFF : 0; return done(); }
    if (is("pcmpgtd")) { for (int i = 0; i < 4; ++i) D.d[i] = A.sd[i] > B.sd[i] ? ~0u : 0; return done(); }
    if (is("pcmpgtq")) { for (int i = 0; i < 2; ++i) D.q[i] = A.sq[i] > B.sq[i] ? ~0ull : 0; return done(); }
    if (is("pand")) { D.q[0] = A.q[0] & B.q[0]; D.q[1] = A.q[1] & B.q[1]; return done(); }
    if (is("pandn")) { D.q[0] = ~A.q[0] & B.q[0]; D.q[1] = ~A.q[1] & B.q[1]; return done(); }
    if (is("por")) { D.q[0] = A.q[0] | B.q[0]; D.q[1] = A.q[1] | B.q[1]; return done(); }
    if (is("pxor")) { D.q[0] = A.q[0] ^ B.q[0]; D.q[1] = A.q[1] ^ B.q[1]; return done(); }
    if (is("ptest")) {
        int zf = (A.q[0] & B.q[0]) == 0 && (A.q[1] & B.q[1]) == 0, cf = (~A.q[0] & B.q[0]) == 0 && (~A.q[1] & B.q[1]) == 0;
        // flags are the caller's lazy locals; hand them over through the saved-flags slots
        c->lfx = (zf ? KFL_ZF : 0) | (cf ? KFL_CF : 0); c->lfk = KF64(K64F_EAGER, 3);
        return;
    }
    // shifts: the count is the immediate, or the low 64 bits of b
    auto count = [&]() -> uint64_t { return has_imm ? imm : B.q[0]; };
    const KX& SH = A;    // the value shifted: the destination (SSE) or the first source (VEX)
    if (is("psllw") || is("pslld") || is("psllq") || is("psrlw") || is("psrld") || is("psrlq") || is("psraw") || is("psrad")) {
        uint64_t n = count();
        bool left = base[2] == 'l' && base[3] == 'l', arith = base[3] == 'a';
        char w = base[4];
        if (w == 'w') for (int i = 0; i < 8; ++i) D.w[i] = left ? (n > 15 ? 0 : (uint16_t)(SH.w[i] << n)) : arith ? (uint16_t)(SH.sw[i] >> (n > 15 ? 15 : n)) : (n > 15 ? 0 : (uint16_t)(SH.w[i] >> n));
        if (w == 'd') for (int i = 0; i < 4; ++i) D.d[i] = left ? (n > 31 ? 0 : SH.d[i] << n) : arith ? (uint32_t)(SH.sd[i] >> (n > 31 ? 31 : n)) : (n > 31 ? 0 : SH.d[i] >> n);
        if (w == 'q') for (int i = 0; i < 2; ++i) D.q[i] = left ? (n > 63 ? 0 : SH.q[i] << n) : (n > 63 ? 0 : SH.q[i] >> n);
        return done();
    }
    if (is("pslldq") || is("psrldq")) {
        uint32_t n = imm > 16 ? 16 : imm;
        KX r{};
        for (int i = 0; i < 16; ++i) {
            int s = is("pslldq") ? i - (int)n : i + (int)n;
            r.b[i] = (s >= 0 && s < 16) ? SH.b[s] : 0;
        }
        D = r;
        return done();
    }
    if (is("punpcklbw")) { KX r; for (int i = 0; i < 8; ++i) { r.b[2 * i] = A.b[i]; r.b[2 * i + 1] = B.b[i]; } D = r; return done(); }
    if (is("punpckhbw")) { KX r; for (int i = 0; i < 8; ++i) { r.b[2 * i] = A.b[8 + i]; r.b[2 * i + 1] = B.b[8 + i]; } D = r; return done(); }
    if (is("punpcklwd")) { KX r; for (int i = 0; i < 4; ++i) { r.w[2 * i] = A.w[i]; r.w[2 * i + 1] = B.w[i]; } D = r; return done(); }
    if (is("punpckhwd")) { KX r; for (int i = 0; i < 4; ++i) { r.w[2 * i] = A.w[4 + i]; r.w[2 * i + 1] = B.w[4 + i]; } D = r; return done(); }
    if (is("punpckldq") || is("unpcklps")) { KX r; r.d[0] = A.d[0]; r.d[1] = B.d[0]; r.d[2] = A.d[1]; r.d[3] = B.d[1]; D = r; return done(); }
    if (is("punpckhdq") || is("unpckhps")) { KX r; r.d[0] = A.d[2]; r.d[1] = B.d[2]; r.d[2] = A.d[3]; r.d[3] = B.d[3]; D = r; return done(); }
    if (is("punpcklqdq") || is("unpcklpd")) { D.q[0] = A.q[0]; D.q[1] = B.q[0]; return done(); }
    if (is("punpckhqdq") || is("unpckhpd")) { D.q[0] = A.q[1]; D.q[1] = B.q[1]; return done(); }
    if (is("packsswb")) { KX r; for (int i = 0; i < 8; ++i) { r.sb[i] = sat<int8_t>(A.sw[i]); r.sb[8 + i] = sat<int8_t>(B.sw[i]); } D = r; return done(); }
    if (is("packuswb")) { KX r; for (int i = 0; i < 8; ++i) { r.b[i] = sat<uint8_t>(A.sw[i]); r.b[8 + i] = sat<uint8_t>(B.sw[i]); } D = r; return done(); }
    if (is("packssdw")) { KX r; for (int i = 0; i < 4; ++i) { r.sw[i] = sat<int16_t>(A.sd[i]); r.sw[4 + i] = sat<int16_t>(B.sd[i]); } D = r; return done(); }
    if (is("packusdw")) { KX r; for (int i = 0; i < 4; ++i) { r.w[i] = sat<uint16_t>(A.sd[i]); r.w[4 + i] = sat<uint16_t>(B.sd[i]); } D = r; return done(); }
    if (is("pshufd")) { KX r; for (int i = 0; i < 4; ++i) r.d[i] = S.d[(imm >> (2 * i)) & 3]; D = r; return done(); }
    if (is("pshuflw")) { KX r = S; for (int i = 0; i < 4; ++i) r.w[i] = S.w[(imm >> (2 * i)) & 3]; D = r; return done(); }
    if (is("pshufhw")) { KX r = S; for (int i = 0; i < 4; ++i) r.w[4 + i] = S.w[4 + ((imm >> (2 * i)) & 3)]; D = r; return done(); }
    if (is("pshufb")) { KX r; for (int i = 0; i < 16; ++i) r.b[i] = (B.b[i] & 0x80) ? 0 : A.b[B.b[i] & 15]; D = r; return done(); }
    if (is("palignr")) {
        uint8_t cat[32];
        std::memcpy(cat, &B, 16); std::memcpy(cat + 16, &A, 16);
        KX r{};
        for (int i = 0; i < 16; ++i) r.b[i] = (i + imm) < 32 ? cat[i + imm] : 0;
        D = r;
        return done();
    }
    if (is("pmovmskb")) {
        uint32_t v = 0;
        for (int i = 0; i < 16; ++i) v |= (uint32_t)(B.b[i] >> 7) << i;
        *gpr(c, dst) = v;
        return;
    }
    if (is("movmskps")) { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (B.d[i] >> 31) << i; *gpr(c, dst) = v; return; }
    if (is("movmskpd")) { uint32_t v = 0; for (int i = 0; i < 2; ++i) v |= (uint32_t)(B.q[i] >> 63) << i; *gpr(c, dst) = v; return; }
    if (is("pextrw") || is("pextrb") || is("pextrd") || is("pextrq")) {
        const KX& x = B;
        uint64_t v = is("pextrw") ? x.w[imm & 7] : is("pextrb") ? x.b[imm & 15] : is("pextrd") ? x.d[imm & 3] : x.q[imm & 1];
        if (dst == -2) { int n = is("pextrw") ? 2 : is("pextrb") ? 1 : is("pextrd") ? 4 : 8; std::memcpy((void*)(uintptr_t)ea, &v, n); }
        else *gpr(c, dst) = v;
        return;
    }
    if (is("pinsrw") || is("pinsrb") || is("pinsrd") || is("pinsrq")) {
        uint64_t v = B.q[0];
        if (is("pinsrw")) D.w[imm & 7] = (uint16_t)v;
        else if (is("pinsrb")) D.b[imm & 15] = (uint8_t)v;
        else if (is("pinsrd")) D.d[imm & 3] = (uint32_t)v;
        else D.q[imm & 1] = v;
        return done();
    }
    if (is("pmovsxbw")) { KX r; for (int i = 0; i < 8; ++i) r.sw[i] = S.sb[i]; D = r; return done(); }
    if (is("pmovsxbd")) { KX r; for (int i = 0; i < 4; ++i) r.sd[i] = S.sb[i]; D = r; return done(); }
    if (is("pmovsxwd")) { KX r; for (int i = 0; i < 4; ++i) r.sd[i] = S.sw[i]; D = r; return done(); }
    if (is("pmovsxwq")) { KX r; for (int i = 0; i < 2; ++i) r.sq[i] = S.sw[i]; D = r; return done(); }
    if (is("pmovsxdq")) { KX r; for (int i = 0; i < 2; ++i) r.sq[i] = S.sd[i]; D = r; return done(); }
    if (is("pmovzxbw")) { KX r; for (int i = 0; i < 8; ++i) r.w[i] = S.b[i]; D = r; return done(); }
    if (is("pmovzxbd")) { KX r; for (int i = 0; i < 4; ++i) r.d[i] = S.b[i]; D = r; return done(); }
    if (is("pmovzxwd")) { KX r; for (int i = 0; i < 4; ++i) r.d[i] = S.w[i]; D = r; return done(); }
    if (is("pmovzxwq")) { KX r; for (int i = 0; i < 2; ++i) r.q[i] = S.w[i]; D = r; return done(); }
    if (is("pmovzxdq")) { KX r; for (int i = 0; i < 2; ++i) r.q[i] = S.d[i]; D = r; return done(); }
    if (is("pblendw")) { for (int i = 0; i < 8; ++i) if (imm >> i & 1) D.w[i] = B.w[i]; return done(); }

    // ---- floating point, packed and scalar
    auto fop = [&](char o, double x, double y) -> double {
        switch (o) { case '+': return x + y; case '-': return x - y; case '*': return x * y; default: return x / y; }
    };
    struct { const char* n; char o; bool dbl; bool scalar; } ar[] = {
        {"addps", '+', 0, 0}, {"subps", '-', 0, 0}, {"mulps", '*', 0, 0}, {"divps", '/', 0, 0},
        {"addpd", '+', 1, 0}, {"subpd", '-', 1, 0}, {"mulpd", '*', 1, 0}, {"divpd", '/', 1, 0},
        {"addss", '+', 0, 1}, {"subss", '-', 0, 1}, {"mulss", '*', 0, 1}, {"divss", '/', 0, 1},
        {"addsd", '+', 1, 1}, {"subsd", '-', 1, 1}, {"mulsd", '*', 1, 1}, {"divsd", '/', 1, 1}};
    for (auto& e : ar)
        if (is(e.n)) {
            int n = e.scalar ? 1 : e.dbl ? 2 : 4;
            for (int i = 0; i < n; ++i) {
                if (e.dbl) D.fd[i] = fop(e.o, A.fd[i], B.fd[i]);
                else D.f[i] = (float)fop(e.o, A.f[i], B.f[i]);
            }
            return done();
        }
    if (is("minps")) { for (int i = 0; i < 4; ++i) D.f[i] = k64minf(A.f[i], B.f[i]); return done(); }
    if (is("maxps")) { for (int i = 0; i < 4; ++i) D.f[i] = k64maxf(A.f[i], B.f[i]); return done(); }
    if (is("minpd")) { for (int i = 0; i < 2; ++i) D.fd[i] = k64mind(A.fd[i], B.fd[i]); return done(); }
    if (is("maxpd")) { for (int i = 0; i < 2; ++i) D.fd[i] = k64maxd(A.fd[i], B.fd[i]); return done(); }
    if (is("minss")) { D.f[0] = k64minf(A.f[0], B.f[0]); return done(); }
    if (is("maxss")) { D.f[0] = k64maxf(A.f[0], B.f[0]); return done(); }
    if (is("minsd")) { D.fd[0] = k64mind(A.fd[0], B.fd[0]); return done(); }
    if (is("maxsd")) { D.fd[0] = k64maxd(A.fd[0], B.fd[0]); return done(); }
    if (is("sqrtps")) { for (int i = 0; i < 4; ++i) D.f[i] = std::sqrt(S.f[i]); return done(); }
    if (is("sqrtpd")) { for (int i = 0; i < 2; ++i) D.fd[i] = std::sqrt(S.fd[i]); return done(); }
    if (is("sqrtss")) { D.f[0] = std::sqrt(B.f[0]); return done(); }
    if (is("sqrtsd")) { D.fd[0] = std::sqrt(B.fd[0]); return done(); }
    // rcp/rsqrt are approximations on x86 (12 bits); the exact value is within that error
    if (is("rcpps")) { for (int i = 0; i < 4; ++i) D.f[i] = 1.0f / S.f[i]; return done(); }
    if (is("rcpss")) { D.f[0] = 1.0f / B.f[0]; return done(); }
    if (is("rsqrtps")) { for (int i = 0; i < 4; ++i) D.f[i] = 1.0f / std::sqrt(S.f[i]); return done(); }
    if (is("rsqrtss")) { D.f[0] = 1.0f / std::sqrt(B.f[0]); return done(); }
    if (is("andps") || is("andpd")) { D.q[0] = A.q[0] & B.q[0]; D.q[1] = A.q[1] & B.q[1]; return done(); }
    if (is("andnps") || is("andnpd")) { D.q[0] = ~A.q[0] & B.q[0]; D.q[1] = ~A.q[1] & B.q[1]; return done(); }
    if (is("orps") || is("orpd")) { D.q[0] = A.q[0] | B.q[0]; D.q[1] = A.q[1] | B.q[1]; return done(); }
    if (is("xorps") || is("xorpd")) { D.q[0] = A.q[0] ^ B.q[0]; D.q[1] = A.q[1] ^ B.q[1]; return done(); }
    if (is("shufps")) { KX r; r.d[0] = A.d[imm & 3]; r.d[1] = A.d[(imm >> 2) & 3]; r.d[2] = B.d[(imm >> 4) & 3]; r.d[3] = B.d[(imm >> 6) & 3]; D = r; return done(); }
    if (is("shufpd")) { KX r; r.q[0] = A.q[imm & 1]; r.q[1] = B.q[(imm >> 1) & 1]; D = r; return done(); }
    if (is("movhlps")) { D.q[0] = B.q[1]; return done(); }
    if (is("movlhps")) { D.q[1] = B.q[0]; return done(); }
    if (is("movsldup")) { KX r; r.d[0] = r.d[1] = S.d[0]; r.d[2] = r.d[3] = S.d[2]; D = r; return done(); }
    if (is("movshdup")) { KX r; r.d[0] = r.d[1] = S.d[1]; r.d[2] = r.d[3] = S.d[3]; D = r; return done(); }
    if (is("movddup")) { KX r; r.q[0] = r.q[1] = S.q[0]; D = r; return done(); }
    if (is("haddps")) { KX r; r.f[0] = A.f[0] + A.f[1]; r.f[1] = A.f[2] + A.f[3]; r.f[2] = B.f[0] + B.f[1]; r.f[3] = B.f[2] + B.f[3]; D = r; return done(); }
    if (is("haddpd")) { KX r; r.fd[0] = A.fd[0] + A.fd[1]; r.fd[1] = B.fd[0] + B.fd[1]; D = r; return done(); }
    if (is("hsubps")) { KX r; r.f[0] = A.f[0] - A.f[1]; r.f[1] = A.f[2] - A.f[3]; r.f[2] = B.f[0] - B.f[1]; r.f[3] = B.f[2] - B.f[3]; D = r; return done(); }
    if (is("hsubpd")) { KX r; r.fd[0] = A.fd[0] - A.fd[1]; r.fd[1] = B.fd[0] - B.fd[1]; D = r; return done(); }
    if (is("addsubps")) { KX r; for (int i = 0; i < 4; ++i) r.f[i] = i & 1 ? A.f[i] + B.f[i] : A.f[i] - B.f[i]; D = r; return done(); }
    if (is("addsubpd")) { KX r; r.fd[0] = A.fd[0] - B.fd[0]; r.fd[1] = A.fd[1] + B.fd[1]; D = r; return done(); }
    // SSSE3 horizontal integer adds and subtracts: pairs from a, then pairs from b
    if (is("phaddw") || is("phsubw") || is("phaddsw") || is("phsubsw")) {
        bool sub = base[2] == 's', satv = base[5] == 's';
        KX r;
        for (int i = 0; i < 8; ++i) {
            const KX& v = i < 4 ? A : B;
            int k = (i & 3) * 2, x = sub ? v.sw[k] - v.sw[k + 1] : v.sw[k] + v.sw[k + 1];
            r.sw[i] = satv ? sat<int16_t>(x) : (int16_t)x;
        }
        D = r;
        return done();
    }
    if (is("phaddd") || is("phsubd")) {
        bool sub = base[2] == 's';
        KX r;
        for (int i = 0; i < 4; ++i) {
            const KX& v = i < 2 ? A : B;
            int k = (i & 1) * 2;
            r.d[i] = sub ? v.d[k] - v.d[k + 1] : v.d[k] + v.d[k + 1];
        }
        D = r;
        return done();
    }
    if (is("pcmpistri") || is("pcmpestri") || is("pcmpistrm") || is("pcmpestrm")) {
        // SSE4.2 string compares: the first operand (a register) against the second, by the immediate's rules
        const KX X = c->x[dst];   // (dst is the first operand; it isn't written)
        const bool words = imm & 1, sgn = imm & 2, expl = base[4] == 'e';
        const int n = words ? 8 : 16, agg = (imm >> 2) & 3, pol = (imm >> 4) & 3;
        auto el = [&](const KX& v, int k) -> int32_t {
            return words ? (sgn ? (int32_t)v.sw[k] : (int32_t)v.w[k]) : (sgn ? (int32_t)v.sb[k] : (int32_t)v.b[k]);
        };
        auto implicit_len = [&](const KX& v) { int k = 0; while (k < n && el(v, k) != 0) ++k; return k; };
        auto explicit_len = [&](uint64_t r) { int64_t v = (int32_t)(uint32_t)r; if (v < 0) v = -v; return (int)std::min<int64_t>(v, n); };
        const int la = expl ? explicit_len(c->r[0]) : implicit_len(X), lb = expl ? explicit_len(c->r[2]) : implicit_len(B);
        uint32_t res1 = 0;
        for (int j = 0; j < n; ++j) {
            bool r = false;
            switch (agg) {
            case 0:   // equal any: B[j] is one of A's characters
                for (int k = 0; k < la && j < lb; ++k) if (el(B, j) == el(X, k)) { r = true; break; }
                break;
            case 1:   // ranges: A holds pairs low, high
                for (int k = 0; k + 1 < la && j < lb; k += 2) if (el(B, j) >= el(X, k) && el(B, j) <= el(X, k + 1)) { r = true; break; }
                break;
            case 2:   // equal each
                r = (j < la && j < lb) ? el(X, j) == el(B, j) : (j >= la && j >= lb);
                break;
            default:  // equal ordered: A (a substring) starts at B[j]
                r = true;
                for (int k = 0; k < n - j && r; ++k) {
                    if (k >= la) break;               // past A's end: matched
                    if (j + k >= lb) { r = false; break; }
                    r = el(X, k) == el(B, j + k);
                }
                break;
            }
            if (r) res1 |= 1u << j;
        }
        const uint32_t all = n == 16 ? 0xFFFFu : 0xFFu;
        uint32_t res2 = pol == 1 ? ~res1 & all : pol == 3 ? (res1 ^ ((1u << lb) - 1)) & all : res1;
        if (base[8] == 'i') {   // ...stri: the index in ecx
            uint32_t idx = n;
            if (res2) idx = (imm & 0x40) ? 31 - __builtin_clz(res2) : __builtin_ctz(res2);
            c->r[1] = idx;
        } else {                // ...strm: the mask in xmm0 (bits, or whole elements)
            KX m{};
            if (imm & 0x40) {
                for (int k = 0; k < n; ++k) if (res2 >> k & 1) { if (words) m.w[k] = 0xFFFF; else m.b[k] = 0xFF; }
            } else m.d[0] = res2;
            c->x[0] = m;
        }
        c->lfx = (res2 ? KFL_CF : 0) | (lb < n ? KFL_ZF : 0) | (la < n ? KFL_SF : 0) | ((res2 & 1) ? KFL_OF : 0);
        c->lfk = KF64(K64F_EAGER, 3);
        return;
    }
    if (is("phminposuw")) {   // the smallest unsigned word and its index; the rest zero
        KX r{};
        int at = 0;
        for (int i = 1; i < 8; ++i) if (S.w[i] < S.w[at]) at = i;
        r.w[0] = S.w[at];
        r.w[1] = (uint16_t)at;
        D = r;
        return done();
    }
    if (is("blendps")) { for (int i = 0; i < 4; ++i) if (imm >> i & 1) D.d[i] = B.d[i]; return done(); }
    if (is("blendpd")) { for (int i = 0; i < 2; ++i) if (imm >> i & 1) D.q[i] = B.q[i]; return done(); }
    if (is("blendvps")) { const KX& msk = c->x[0]; for (int i = 0; i < 4; ++i) if (msk.d[i] >> 31) D.d[i] = B.d[i]; return done(); }
    if (is("blendvpd")) { const KX& msk = c->x[0]; for (int i = 0; i < 2; ++i) if (msk.q[i] >> 63) D.q[i] = B.q[i]; return done(); }
    if (is("pblendvb")) { const KX& msk = c->x[0]; for (int i = 0; i < 16; ++i) if (msk.b[i] >> 7) D.b[i] = B.b[i]; return done(); }
    if (is("insertps")) {
        float v = bi == -2 ? B.f[0] : B.f[(imm >> 6) & 3];
        D.f[(imm >> 4) & 3] = v;
        for (int i = 0; i < 4; ++i) if (imm >> i & 1) D.d[i] = 0;
        return done();
    }
    if (is("extractps")) {
        uint32_t v = B.d[imm & 3];
        if (dst == -2) w32(ea, v); else *gpr(c, dst) = v;
        return;
    }
    if (is("dpps")) {
        float s = 0;
        for (int i = 0; i < 4; ++i) if (imm >> (4 + i) & 1) s += A.f[i] * B.f[i];
        for (int i = 0; i < 4; ++i) D.f[i] = (imm >> i & 1) ? s : 0.0f;
        return done();
    }
    if (is("roundss")) { D.f[0] = (float)round_imm(c, B.f[0], imm); return done(); }
    if (is("roundsd")) { D.fd[0] = round_imm(c, B.fd[0], imm); return done(); }
    if (is("roundps")) { for (int i = 0; i < 4; ++i) D.f[i] = (float)round_imm(c, S.f[i], imm); return done(); }
    if (is("roundpd")) { for (int i = 0; i < 2; ++i) D.fd[i] = round_imm(c, S.fd[i], imm); return done(); }
    if (is("cmpps") || is("cmpss") || is("cmppd") || is("cmpsd")) {
        bool dbl = base[4] == 'd', scalar = base[3] == 's';
        int n = scalar ? 1 : dbl ? 2 : 4;
        for (int i = 0; i < n; ++i) {
            if (dbl) D.q[i] = cmp_pred(A.fd[i], B.fd[i], imm) ? ~0ull : 0;
            else D.d[i] = cmp_pred(A.f[i], B.f[i], imm) ? ~0u : 0;
        }
        return done();
    }
    // conversions
    if (is("cvtdq2ps")) { KX r; for (int i = 0; i < 4; ++i) r.f[i] = (float)S.sd[i]; D = r; return done(); }
    if (is("cvtdq2pd")) { KX r; for (int i = 0; i < 2; ++i) r.fd[i] = S.sd[i]; D = r; return done(); }
    if (is("cvtps2pd")) { KX r; for (int i = 0; i < 2; ++i) r.fd[i] = S.f[i]; D = r; return done(); }
    if (is("cvtpd2ps")) { KX r{}; for (int i = 0; i < 2; ++i) r.f[i] = (float)S.fd[i]; D = r; return done(); }
    if (is("cvtps2dq") || is("cvttps2dq")) { KX r; for (int i = 0; i < 4; ++i) r.sd[i] = cvt32(c, S.f[i], base[3] == 't'); D = r; return done(); }
    if (is("cvtpd2dq") || is("cvttpd2dq")) { KX r{}; for (int i = 0; i < 2; ++i) r.sd[i] = cvt32(c, S.fd[i], base[3] == 't'); D = r; return done(); }
    if (is("cvtss2sd")) { D.fd[0] = B.f[0]; return done(); }
    if (is("cvtsd2ss")) { D.f[0] = (float)B.fd[0]; return done(); }
    // FMA (scalar and packed): the digits name which operands multiply and which adds
    if (std::strncmp(base, "fmadd", 5) == 0 || std::strncmp(base, "fmsub", 5) == 0 || std::strncmp(base, "fnmadd", 6) == 0 ||
        std::strncmp(base, "fnmsub", 6) == 0) {
        bool neg = base[1] == 'n';
        const char* p = base + (neg ? 6 : 5);
        bool sub = (neg ? base[3] : base[2]) == 's';
        int o1 = p[0] - '0', o2 = p[1] - '0', o3 = p[2] - '0';
        bool dbl = p[4] == 'd', scalar = p[3] == 's';
        KX op1 = c->x[dst & 15], op2 = A, op3 = B;   // operand 1 = dst, 2 = vvvv, 3 = r/m
        const KX* ops[4] = {nullptr, &op1, &op2, &op3};
        int n = scalar ? 1 : dbl ? 2 : 4;
        KX r = op1;
        for (int i = 0; i < n; ++i) {
            if (dbl) {
                double prod = ops[o1]->fd[i] * ops[o2]->fd[i];
                if (neg) prod = -prod;
                // a NaN keeps its sign: the CPU negates the product or addend, not a NaN passing through
                auto ng = [](double v) { return std::isnan(v) ? v : -v; };
                r.fd[i] = std::fma(neg ? ng(ops[o1]->fd[i]) : ops[o1]->fd[i], ops[o2]->fd[i], sub ? ng(ops[o3]->fd[i]) : ops[o3]->fd[i]);
                (void)prod;
            } else {
                auto ng = [](float v) { return std::isnan(v) ? v : -v; };
                r.f[i] = std::fma(neg ? ng(ops[o1]->f[i]) : ops[o1]->f[i], ops[o2]->f[i], sub ? ng(ops[o3]->f[i]) : ops[o3]->f[i]);
            }
        }
        c->x[dst & 15] = r;
        return;
    }
    std::fprintf(stderr, "[kiln64] vector instruction %s at %#llx isn't supported\n", name, (unsigned long long)va);
    k64_unimpl(c, va, name);
}

// ---------------------------------------------------------------- x87
// op = mnemonic | (memory bytes << 10) | (st operands << 20)
static double* st(K64* c, int i) { return &c->st[(c->top + i) & 7]; }
static void fpush(K64* c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; c->ftag |= 1u << c->top; }
static double fpop(K64* c) { double v = c->st[c->top]; c->ftag &= ~(1u << c->top); c->top = (c->top + 1) & 7; return v; }

void k64_x87(K64* c, uint64_t va, int op, uint64_t ea) {
    auto m = (ZydisMnemonic)(op & 0x3FF);
    int bytes = (op >> 10) & 0x3FF;
    int r0 = (op >> 20) & 15, r1 = (op >> 24) & 15;
    auto ld = [&](bool integer) -> double {
        if (integer) return bytes == 2 ? (double)(int16_t)m16(ea) : bytes == 4 ? (double)(int32_t)m32(ea) : (double)(int64_t)m64(ea);
        return bytes == 4 ? (double)mf32(ea) : mf64(ea);
    };
    auto rnd = [&](double v) {
        switch ((c->fcw >> 10) & 3) { case 0: return std::nearbyint(v); case 1: return std::floor(v); case 2: return std::ceil(v); default: return std::trunc(v); }
    };
    switch (m) {
    case ZYDIS_MNEMONIC_FLD: if (bytes) fpush(c, ld(false)); else fpush(c, *st(c, r0)); return;
    case ZYDIS_MNEMONIC_FILD: fpush(c, ld(true)); return;
    case ZYDIS_MNEMONIC_FST: case ZYDIS_MNEMONIC_FSTP:
        if (bytes == 4) wf32(ea, (float)*st(c, 0));
        else if (bytes == 8) wf64(ea, *st(c, 0));
        else if (!bytes) *st(c, r0) = *st(c, 0);
        if (m == ZYDIS_MNEMONIC_FSTP) fpop(c);
        return;
    case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FISTP: case ZYDIS_MNEMONIC_FISTTP: {
        double v = m == ZYDIS_MNEMONIC_FISTTP ? std::trunc(*st(c, 0)) : rnd(*st(c, 0));
        if (bytes == 2) w16(ea, (uint16_t)(v >= -32768.0 && v <= 32767.0 ? (int16_t)v : (int16_t)0x8000));
        else if (bytes == 4) w32(ea, (uint32_t)k64cvt32(v));
        else w64(ea, (uint64_t)k64cvt64(v));
        if (m != ZYDIS_MNEMONIC_FIST) fpop(c);
        return;
    }
    case ZYDIS_MNEMONIC_FLDZ: fpush(c, 0.0); return;
    case ZYDIS_MNEMONIC_FLD1: fpush(c, 1.0); return;
    case ZYDIS_MNEMONIC_FLDLG2: fpush(c, 0.30102999566398119521); return;
    case ZYDIS_MNEMONIC_FLDLN2: fpush(c, 0.69314718055994530942); return;
    case ZYDIS_MNEMONIC_FLDPI: fpush(c, 3.14159265358979323846); return;
    case ZYDIS_MNEMONIC_FCHS: *st(c, 0) = -*st(c, 0); return;
    case ZYDIS_MNEMONIC_FABS: *st(c, 0) = std::fabs(*st(c, 0)); return;
    case ZYDIS_MNEMONIC_FSQRT: *st(c, 0) = std::sqrt(*st(c, 0)); return;
    case ZYDIS_MNEMONIC_FPREM: *st(c, 0) = std::fmod(*st(c, 0), *st(c, 1)); c->fsw &= ~0x4700; return;
    case ZYDIS_MNEMONIC_FPREM1: *st(c, 0) = std::remainder(*st(c, 0), *st(c, 1)); c->fsw &= ~0x4700; return;
    case ZYDIS_MNEMONIC_FXCH: std::swap(*st(c, 0), *st(c, r1 ? r1 : 1)); return;
    case ZYDIS_MNEMONIC_FNSTSW: {
        uint16_t v = (uint16_t)((c->fsw & ~0x3800u) | ((c->top & 7u) << 11));
        if (bytes) w16(ea, v); else c->r[0] = (c->r[0] & ~0xFFFFull) | v;
        return;
    }
    // compares: C0 (bit 8) below, C2 (bit 10) unordered, C3 (bit 14) equal
    case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FCOMPP: case ZYDIS_MNEMONIC_FUCOM:
    case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FUCOMPP: case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP:
    case ZYDIS_MNEMONIC_FTST: {
        double a = *st(c, 0);
        double b = m == ZYDIS_MNEMONIC_FTST ? 0.0
                 : bytes ? ld(m == ZYDIS_MNEMONIC_FICOM || m == ZYDIS_MNEMONIC_FICOMP)
                 : *st(c, r1 ? r1 : (r0 ? r0 : 1));
        c->fsw &= ~0x4500;
        if (std::isnan(a) || std::isnan(b)) c->fsw |= 0x4500;
        else if (a < b) c->fsw |= 0x0100;
        else if (a == b) c->fsw |= 0x4000;
        if (m == ZYDIS_MNEMONIC_FCOMP || m == ZYDIS_MNEMONIC_FUCOMP || m == ZYDIS_MNEMONIC_FICOMP) fpop(c);
        if (m == ZYDIS_MNEMONIC_FCOMPP || m == ZYDIS_MNEMONIC_FUCOMPP) { fpop(c); fpop(c); }
        return;
    }
    case ZYDIS_MNEMONIC_FXAM: {
        double a = *st(c, 0);
        c->fsw &= ~0x4700;
        if (std::signbit(a)) c->fsw |= 0x0200;                          // C1 sign
        if (!(c->ftag & (1u << c->top))) c->fsw |= 0x4100;               // empty
        else if (std::isnan(a)) c->fsw |= 0x0100;
        else if (std::isinf(a)) c->fsw |= 0x0500;
        else if (a == 0) c->fsw |= 0x4000;
        else if (std::fpclassify(a) == FP_SUBNORMAL) c->fsw |= 0x4400;
        else c->fsw |= 0x0400;
        return;
    }
    case ZYDIS_MNEMONIC_FRNDINT: *st(c, 0) = rnd(*st(c, 0)); return;
    case ZYDIS_MNEMONIC_FSCALE: *st(c, 0) = std::ldexp(*st(c, 0), (int)std::trunc(*st(c, 1))); return;
    case ZYDIS_MNEMONIC_FSIN: *st(c, 0) = std::sin(*st(c, 0)); c->fsw &= ~0x0400; return;
    case ZYDIS_MNEMONIC_FCOS: *st(c, 0) = std::cos(*st(c, 0)); c->fsw &= ~0x0400; return;
    case ZYDIS_MNEMONIC_FSINCOS: { double a = *st(c, 0); *st(c, 0) = std::sin(a); fpush(c, std::cos(a)); c->fsw &= ~0x0400; return; }
    case ZYDIS_MNEMONIC_FPTAN: *st(c, 0) = std::tan(*st(c, 0)); fpush(c, 1.0); c->fsw &= ~0x0400; return;
    case ZYDIS_MNEMONIC_FPATAN: { double x = fpop(c); *st(c, 0) = std::atan2(*st(c, 0), x); return; }
    case ZYDIS_MNEMONIC_F2XM1: *st(c, 0) = std::exp2(*st(c, 0)) - 1.0; return;
    case ZYDIS_MNEMONIC_FYL2X: { double x = fpop(c); *st(c, 0) = *st(c, 0) * std::log2(x); return; }
    case ZYDIS_MNEMONIC_FYL2XP1: { double x = fpop(c); *st(c, 0) = *st(c, 0) * std::log2(x + 1.0); return; }
    case ZYDIS_MNEMONIC_FLDL2E: fpush(c, 1.44269504088896340736); return;
    case ZYDIS_MNEMONIC_FLDL2T: fpush(c, 3.32192809488736234787); return;
    case ZYDIS_MNEMONIC_FXTRACT: { int e = 0; double f = std::frexp(*st(c, 0), &e); *st(c, 0) = (double)(e - 1); fpush(c, f * 2.0); return; }
    case ZYDIS_MNEMONIC_FINCSTP: c->top = (c->top + 1) & 7; return;
    case ZYDIS_MNEMONIC_FDECSTP: c->top = (c->top - 1) & 7; return;
    case ZYDIS_MNEMONIC_FNSTCW: w16(ea, c->fcw); return;
    case ZYDIS_MNEMONIC_FLDCW: c->fcw = m16(ea); return;
    case ZYDIS_MNEMONIC_FNCLEX: c->fsw &= 0x7F00; return;
    case ZYDIS_MNEMONIC_FNINIT: c->fcw = 0x27F; c->fsw = 0; c->top = 0; c->ftag = 0; return;
    case ZYDIS_MNEMONIC_FFREE: c->ftag &= ~(1u << ((c->top + r0) & 7)); return;
    case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_FNOP: return;
    case ZYDIS_MNEMONIC_FADD: case ZYDIS_MNEMONIC_FSUB: case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FDIV:
    case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FSUBP:
    case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FSUBRP: case ZYDIS_MNEMONIC_FDIVRP:
    case ZYDIS_MNEMONIC_FIADD: case ZYDIS_MNEMONIC_FISUB: case ZYDIS_MNEMONIC_FIMUL: case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FISUBR: case ZYDIS_MNEMONIC_FIDIVR: {
        std::string n = ZydisMnemonicGetString(m);
        bool integer = n[1] == 'i', pop = n.back() == 'p';
        std::string o = n.substr(integer ? 2 : 1);
        if (pop) o.pop_back();
        double* d;
        double s;
        if (bytes) { d = st(c, 0); s = ld(integer); }
        else { d = st(c, r0); s = *st(c, r1); }
        if (o == "add") *d += s;
        else if (o == "sub") *d -= s;
        else if (o == "mul") *d *= s;
        else if (o == "div") *d /= s;
        else if (o == "subr") *d = s - *d;
        else *d = s / *d;
        if (pop) fpop(c);
        return;
    }
    default:
        std::fprintf(stderr, "[kiln64] x87 instruction %s at %#llx isn't supported\n", ZydisMnemonicGetString(m), (unsigned long long)va);
        k64_unimpl(c, va, ZydisMnemonicGetString(m));
    }
}

} // extern "C"

// ---------------------------------------------------------------- 128-bit by 64-bit division (div/idiv r64)
extern "C" int k64_udiv64(K64* c, uint64_t d) {
    unsigned __int128 n = ((unsigned __int128)c->r[2] << 64) | c->r[0];
    unsigned __int128 q = n / d;
    if (q >> 64) return 1;
    c->r[0] = (uint64_t)q;
    c->r[2] = (uint64_t)(n % d);
    return 0;
}
extern "C" int k64_idiv64(K64* c, int64_t d) {
    __int128 n = (__int128)(((unsigned __int128)c->r[2] << 64) | c->r[0]);
    if (d == -1) {   // the quotient is -n: fits only if n is a 64-bit value other than the most negative
        if (n != (int64_t)n || (int64_t)n == INT64_MIN) return 1;
        c->r[0] = (uint64_t)-(int64_t)n;
        c->r[2] = 0;
        return 0;
    }
    __int128 q = n / d;
    if (q != (int64_t)q) return 1;
    c->r[0] = (uint64_t)q;
    c->r[2] = (uint64_t)(int64_t)(n % d);
    return 0;
}
