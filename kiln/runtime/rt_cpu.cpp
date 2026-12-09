#include "kiln/debug_switches.h"
#include <cstdlib>
// PocketKiln runtime - CPU helpers called from recompiled code (cpuid, 80-bit floats, string ops).
// SPDX-License-Identifier: MIT
#include "kiln_rt.h"

#include <time.h>

#include <cmath>
#include <cstring>

static double cpu_now_seconds() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

extern "C" void kiln_cpuid(KCpu* c) {
    uint32_t leaf = c->eax;
    switch (leaf) {
    case 0:
        c->eax = 1;
        c->ebx = 0x756E6547; c->edx = 0x49656E69; c->ecx = 0x6C65746E; // "GenuineIntel"
        break;
    case 1:
        c->eax = 0x00000F29;           // Pentium 4 family
        c->ebx = 0x00010800;
        c->ecx = 0;
        c->edx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26); // FPU TSC CX8 CMOV MMX SSE SSE2
        if (const char* o = kiln_switch("KILN_CPUID_EDX")) c->edx = (uint32_t)strtoul(o, nullptr, 16);  // debugging aid
        break;
    default:
        c->eax = c->ebx = c->ecx = c->edx = 0;
    }
}

extern "C" uint64_t kiln_rdtsc(void) { return (uint64_t)(cpu_now_seconds() * 2.0e9); }

// 80-bit extended precision <-> double
extern "C" double kiln_ld80(uint32_t a) {
    uint64_t mant = rd64(a);
    uint16_t se = rd16(a + 8);
    int sign = se >> 15;
    int exp = se & 0x7FFF;
    double v;
    if (exp == 0 && mant == 0) v = 0.0;
    else if (exp == 0x7FFF) v = (mant << 1) ? NAN : INFINITY;
    else v = ldexp((double)mant, exp - 16383 - 63);
    return sign ? -v : v;
}
extern "C" void kiln_st80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0;
    uint64_t mant = 0;
    if (v != v) { se |= 0x7FFF; mant = 0xC000000000000000ull; }
    else if (std::isinf(v)) { se |= 0x7FFF; mant = 0x8000000000000000ull; }
    else if (v != 0) {
        int e;
        double m = frexp(fabs(v), &e); // m in [0.5,1)
        mant = (uint64_t)ldexp(m, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    wr64(a, mant);
    wr16(a + 8, se);
}

extern "C" void kiln_fpu_op(KCpu* c, uint32_t ea, int op) {
    switch (op) {
    case 1: case 3: // fnstenv / fnsave (28-byte env, then registers for fnsave)
        wr32(ea + 0, c->fcw);
        wr32(ea + 4, kfnstsw(c));
        wr32(ea + 8, 0xFFFF);
        for (int k = 12; k < 28; k += 4) wr32(ea + k, 0);
        if (op == 3) {
            for (int k = 0; k < 8; ++k) kiln_st80(ea + 28 + 10 * k, *kst(c, k));
            c->fcw = 0x27F; c->fsw = 0; c->top = 0; c->ftag = 0;
        }
        break;
    case 2: case 4:
        c->fcw = (uint16_t)rd32(ea);
        c->fsw = (uint16_t)rd32(ea + 4);
        c->top = (c->fsw >> 11) & 7;
        if (op == 4) {
            for (int k = 0; k < 8; ++k) *kst(c, k) = kiln_ld80(ea + 28 + 10 * k);
            c->ftag = 0xFF;
        }
        break;
    }
}

// ------------------------------------------------------------------ string instructions
static inline uint32_t rdn(uint32_t a, int sz) { return sz == 1 ? rd8(a) : sz == 2 ? rd16(a) : rd32(a); }
static inline void wrn(uint32_t a, int sz, uint32_t v) {
    if (sz == 1) wr8(a, (uint8_t)v); else if (sz == 2) wr16(a, (uint16_t)v); else wr32(a, v);
}

extern "C" void kiln_rep_movs(KCpu* c, int sz, int rep) {
    int32_t step = c->df ? -sz : sz;
    if (!rep) {
        wrn(c->edi, sz, rdn(c->esi, sz));
        c->esi += step; c->edi += step;
        return;
    }
    uint32_t n = c->ecx;
    if (!n) return;
    if (!c->df) {
        uint32_t bytes = n * sz;
        // forward copy with overlap semantics of rep movs (byte-by-byte forward)
        if (c->edi > c->esi && c->edi < c->esi + bytes) {
            for (uint32_t k = 0; k < bytes; ++k) KMEM[c->edi + k] = KMEM[c->esi + k];
        } else {
            memmove(KMEM + c->edi, KMEM + c->esi, bytes);
        }
        c->esi += bytes; c->edi += bytes;
    } else {
        for (uint32_t k = 0; k < n; ++k) { wrn(c->edi, sz, rdn(c->esi, sz)); c->esi += step; c->edi += step; }
    }
    c->ecx = 0;
}
extern "C" void kiln_rep_stos(KCpu* c, int sz, int rep) {
    int32_t step = c->df ? -sz : sz;
    uint32_t v = c->eax;
    if (!rep) { wrn(c->edi, sz, v); c->edi += step; return; }
    uint32_t n = c->ecx;
    if (!n) return;
    if (!c->df && sz == 1) { memset(KMEM + c->edi, (int)(uint8_t)v, n); c->edi += n; }
    else if (!c->df && sz == 4 && (v == 0)) { memset(KMEM + c->edi, 0, (size_t)n * 4); c->edi += n * 4; }
    else for (uint32_t k = 0; k < n; ++k) { wrn(c->edi, sz, v); c->edi += step; }
    c->ecx = 0;
}
extern "C" void kiln_lods(KCpu* c, int sz, int rep) {
    int32_t step = c->df ? -sz : sz;
    uint32_t n = rep ? c->ecx : 1;
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t v = rdn(c->esi, sz);
        if (sz == 1) c->eax = (c->eax & 0xFFFFFF00u) | v;
        else if (sz == 2) c->eax = (c->eax & 0xFFFF0000u) | v;
        else c->eax = v;
        c->esi += step;
    }
    if (rep) c->ecx = 0;
}
extern "C" uint32_t kiln_rep_cmps(KCpu* c, int sz, int rep, int repz, uint32_t* fa, uint32_t* fb) {
    int32_t step = c->df ? -sz : sz;
    uint32_t a = 0, b = 0;
    do {
        a = rdn(c->esi, sz); b = rdn(c->edi, sz);
        c->esi += step; c->edi += step;
        if (!rep) break;
        c->ecx--;
        if (repz ? a != b : a == b) break;
    } while (c->ecx);
    *fa = a; *fb = b;
    return a - b;
}
extern "C" uint32_t kiln_rep_scas(KCpu* c, int sz, int rep, int repz, uint32_t* fa, uint32_t* fb) {
    int32_t step = c->df ? -sz : sz;
    uint32_t m = sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
    uint32_t a = c->eax & m, b = 0;
    do {
        b = rdn(c->edi, sz);
        c->edi += step;
        if (!rep) break;
        c->ecx--;
        if (repz ? a != b : a == b) break;
    } while (c->ecx);
    *fa = a; *fb = b;
    return a - b;
}

