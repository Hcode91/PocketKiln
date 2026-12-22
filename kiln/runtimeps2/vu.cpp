// PocketKiln PS2 runtime - the vector units: an interpreter for VU0 and VU1 micro programs, and VU0's macro
// instructions (COP2 from the EE).
//
// A micro instruction is a pair: the upper (FMAC) word and the lower (integer, load/store, branch) word. Both
// read the registers as they were before the pair; when both write the same register the upper one wins.
// Results are ready at once (the hardware's pipeline stalls give the same results for compiled code).
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <chrono>
#include <cmath>
#include <cstring>
#if defined(__aarch64__)
#include <sys/mman.h>
#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#endif

namespace ps2 {

VuRegs g_vu[2];
uint8_t* VU_MEM[2];
uint8_t* VU_CODE[2];
uint32_t g_vif1_top = 0, g_vif1_itop = 0, g_vif0_itop = 0;

namespace {

inline float vf(float x) {   // a VU number: no infinities or NaNs (exponent 255 is the largest number)
    uint32_t u;
    std::memcpy(&u, &x, 4);
    if ((u & 0x7F800000u) == 0x7F800000u) { u = (u & 0x80000000u) | 0x7F7FFFFFu; std::memcpy(&x, &u, 4); }
    return x;
}
inline float clampf(float x) { return vf(x); }

// four at a time
typedef float F4 __attribute__((vector_size(16)));
typedef int32_t I4 __attribute__((vector_size(16)));
typedef uint32_t U4 __attribute__((vector_size(16)));
inline F4 clamp4(F4 x) {
    I4 u = (I4)x, big = (u & 0x7F800000) == 0x7F800000;
    return (F4)((u & ~big) | (((u & INT32_MIN) | 0x7F7FFFFF) & big));
}
// MAX and MIN compare the numbers' bits (sign and magnitude), so whatever they hold comes through as it is
inline I4 order4(I4 a) { return a ^ (I4)((U4)(a >> 31) >> 1); }
inline F4 max4(F4 a, F4 b) { I4 m = order4((I4)a) > order4((I4)b); return (F4)(((I4)a & m) | ((I4)b & ~m)); }
inline F4 min4(F4 a, F4 b) { I4 m = order4((I4)a) < order4((I4)b); return (F4)(((I4)a & m) | ((I4)b & ~m)); }
inline F4 splat(float f) { return F4{f, f, f, f}; }
inline F4 get4(const EeR& r) { F4 v; std::memcpy(&v, r.f, 16); return v; }
struct FieldMasks {
    I4 m[16];
    FieldMasks() { for (int d = 0; d < 16; ++d) m[d] = I4{-(d >> 3 & 1), -(d >> 2 & 1), -(d >> 1 & 1), -(d & 1)}; }
};
const FieldMasks g_fields;
inline const I4& fields4(int dest) { return g_fields.m[dest & 15]; }
inline void put4(void* out, I4 v, int dest) {   // only dest's fields
    I4 b;
    const I4& m = fields4(dest);
    std::memcpy(&b, out, 16);
    v = (v & m) | (b & ~m);
    std::memcpy(out, &v, 16);
}
inline I4 geti4(const void* p) { I4 v; std::memcpy(&v, p, 16); return v; }

// does any operation in the micro memory read the MAC or status flags? (most programs don't: working them out for every
// result is then left out). Looked at again when code is loaded.
bool g_code_new[2] = {true, true}, g_code_new_jit = true;   // (for the interpreter and for vu_jit.h)
bool reads_flags(int unit) {
    static bool r[2];
    if (unit == 0) return true;   // (the EE can read VU0's flags)
    if (!g_code_new[unit]) return r[unit];
    g_code_new[unit] = false;
    r[unit] = false;
    for (uint32_t a = 0; a < (unit ? 0x4000u : 0x1000u); a += 8) {
        uint32_t l, u;
        std::memcpy(&l, VU_CODE[unit] + a, 4);
        std::memcpy(&u, VU_CODE[unit] + a + 4, 4);
        uint32_t op = l >> 25;
        if (!(u & 0x80000000u) && ((op >= 0x14 && op <= 0x18) || op == 0x1A || op == 0x1B)) r[unit] = true;
    }
    return r[unit];
}

struct Vu {
    int unit;
    VuRegs& r;
    uint8_t* mem;
    uint32_t mem_mask;   // in quadwords
    Vu(int u) : unit(u), r(g_vu[u]), mem(VU_MEM[u]), mem_mask(u ? 0x3FF : 0xFF) {}

    // ---- the pipelines (micro programs) ----
    // Results take time, and programs are written around it: the flags of an operation can be read 4 cycles after it,
    // Q 7 (or 13) after its division, P later still; until then the ones before are seen. An operation that reads a
    // register being written waits for it, and that time counts too. In macro mode everything is immediate.
    bool micro = false;
    uint32_t now = 0;               // the cycle
    // what's being written, as bits (4 a vector register, one an integer register): [k] ready in k + 1 more cycles
    struct Bits {
        uint64_t a = 0, b = 0;
        uint32_t i = 0;
        bool meets(const Bits& o) const { return ((a & o.a) | (b & o.b) | (i & o.i)) != 0; }
    };
    Bits busy[3], busy_any;
    void pass(uint32_t n) {   // n cycles go by
        for (; n; --n) {
            busy[0] = busy[1]; busy[1] = busy[2]; busy[2] = Bits{};
            if (!(busy[0].a | busy[0].b | busy[0].i | busy[1].a | busy[1].b | busy[1].i)) break;
        }
        busy_any = {busy[0].a | busy[1].a | busy[2].a, busy[0].b | busy[1].b | busy[2].b, busy[0].i | busy[1].i | busy[2].i};
    }
    uint32_t next_due = ~0u;        // when the first result on its way arrives
    bool flags_read = true;         // some program in the micro memory looks at the MAC or status flags
    struct Due { uint32_t at; uint32_t v; };
    struct Pipe {                   // results on their way, oldest first
        Due d[8];
        unsigned rd = 0, wr = 0;
        void push(uint32_t at, uint32_t v) { d[wr++ & 7] = {at, v}; }
        bool due(uint32_t t) const { return rd != wr && d[rd & 7].at <= t; }
        uint32_t pop() { return d[rd++ & 7].v; }
        bool empty() const { return rd == wr; }
        uint32_t next() const { return rd == wr ? ~0u : d[rd & 7].at; }
        uint32_t last() const { return d[(wr - 1) & 7].v; }
    } p_mac, p_clip;
    uint32_t q_at = 0, p_at = 0;    // when the division / EFU result arrives (0: none on its way)
    float q_new = 0, p_new = 0;
    uint32_t q_st = 0;
    int old_vi = 0, old_vi_now = 0; // an integer register written by the last operation: a branch right after sees what it was
    uint32_t old_val = 0, old_val_now = 0;

    void apply_mac(uint32_t v) {
        r.mac = v & 0xFFFF;
        uint32_t st = v >> 16;
        r.status = (r.status & ~0xFu) | st | (st << 6);
    }
    void arrive() {
        while (p_mac.due(now)) apply_mac(p_mac.pop());
        while (p_clip.due(now)) r.clip = p_clip.pop();
        if (q_at && q_at <= now) { r.q = q_new; r.status = (r.status & ~0x30u) | q_st | (q_st << 6); q_at = 0; }
        if (p_at && p_at <= now) { r.p = p_new; p_at = 0; }
        next_due = std::min(std::min(p_mac.next(), p_clip.next()), std::min(q_at ? q_at : ~0u, p_at ? p_at : ~0u));
    }
    void flush() {
        now += 1000;
        arrive();
    }
    void set_q(float v, uint32_t st, int cycles) {
        if (!micro) { r.q = v; r.status = (r.status & ~0x30u) | st | (st << 6); return; }
        q_new = v; q_st = st; q_at = now + (uint32_t)cycles;
        next_due = std::min(next_due, q_at);
    }
    void set_p(float v, int cycles) {
        if (!micro) { r.p = v; return; }
        p_new = v; p_at = now + (uint32_t)cycles;
        next_due = std::min(next_due, p_at);
    }
    void set_clip(uint32_t bits) {
        uint32_t c = ((p_clip.empty() ? r.clip : p_clip.last()) << 6 | bits) & 0xFFFFFF;
        if (micro) { p_clip.push(now + 4, c); next_due = std::min(next_due, now + 4); }
        else r.clip = c;
    }

    EeR* q(uint32_t addr) { return (EeR*)(mem + 16 * (addr & mem_mask)); }

    void set_mac(int dest, F4 v) {
        if (micro && !flags_read) return;
        I4 f = fields4(dest);
        I4 z = (v == 0.0f) & f, n = ((I4)v >> 31) & f;
        const I4 bit = {8, 4, 2, 1};
        z &= bit;
        n &= bit;
        uint32_t zb = (uint32_t)(z[0] | z[1] | z[2] | z[3]), nb = (uint32_t)(n[0] | n[1] | n[2] | n[3]);
        uint32_t mac = zb | nb << 4, st = (zb ? 1u : 0u) | (nb ? 2u : 0u);
        if (micro) { p_mac.push(now + 4, mac | st << 16); next_due = std::min(next_due, now + 4); }
        else apply_mac(mac | st << 16);
    }

    // writes a vector result to fd's fields in dest (fd 0 is read-only)
    void write(EeR* out, int dest, const float* v) {
        for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) out->f[i] = v[i];
    }

    // ---- upper ----
    // the result goes to *res (and *res_acc tells it's the accumulator); returns false for a nop
    bool upper(uint32_t u, EeR& res, int& target, int& dest) {
        dest = (u >> 21) & 15;
        int ft = (u >> 16) & 31, fs = (u >> 11) & 31, fd = (u >> 6) & 31, op = u & 63;
        const EeR& S = r.vf[fs];
        const EeR& T = r.vf[ft];
        const F4 sv = get4(S), tv = get4(T), acc = get4(r.acc);
        F4 o;
        target = fd;
        if (op < 0x3C) {
            int b = op & 3;
            switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03: o = clamp4(sv + splat(T.f[b])); break;
            case 0x04: case 0x05: case 0x06: case 0x07: o = clamp4(sv - splat(T.f[b])); break;
            case 0x08: case 0x09: case 0x0A: case 0x0B: o = clamp4(acc + sv * splat(T.f[b])); break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: o = clamp4(acc - sv * splat(T.f[b])); break;
            case 0x10: case 0x11: case 0x12: case 0x13: o = max4(sv, splat(T.f[b])); goto noflags;
            case 0x14: case 0x15: case 0x16: case 0x17: o = min4(sv, splat(T.f[b])); goto noflags;
            case 0x18: case 0x19: case 0x1A: case 0x1B: o = clamp4(sv * splat(T.f[b])); break;
            case 0x1C: o = clamp4(sv * splat(r.q)); break;
            case 0x1D: o = max4(sv, splat(r.i)); goto noflags;
            case 0x1E: o = clamp4(sv * splat(r.i)); break;
            case 0x1F: o = min4(sv, splat(r.i)); goto noflags;
            case 0x20: o = clamp4(sv + splat(r.q)); break;
            case 0x21: o = clamp4(acc + sv * splat(r.q)); break;
            case 0x22: o = clamp4(sv + splat(r.i)); break;
            case 0x23: o = clamp4(acc + sv * splat(r.i)); break;
            case 0x24: o = clamp4(sv - splat(r.q)); break;
            case 0x25: o = clamp4(acc - sv * splat(r.q)); break;
            case 0x26: o = clamp4(sv - splat(r.i)); break;
            case 0x27: o = clamp4(acc - sv * splat(r.i)); break;
            case 0x28: o = clamp4(sv + tv); break;
            case 0x29: o = clamp4(acc + sv * tv); break;
            case 0x2A: o = clamp4(sv * tv); break;
            case 0x2B: o = max4(sv, tv); goto noflags;
            case 0x2C: o = clamp4(sv - tv); break;
            case 0x2D: o = clamp4(acc - sv * tv); break;
            case 0x2E: {   // OPMSUB: fd.xyz = acc.xyz - fs.yzx * ft.zxy
                o = clamp4(acc - F4{S.f[1], S.f[2], S.f[0], 0} * F4{T.f[2], T.f[0], T.f[1], 0});
                break;
            }
            case 0x2F: o = min4(sv, tv); goto noflags;
            default: return false;
            }
            set_mac(dest, o);
        noflags:
            std::memcpy(res.f, &o, 16);
            return true;
        }
        // specials: the accumulator forms, conversions, abs, clip
        int sp = ((u >> 6) & 0x1F) << 2 | (u & 3);
        int b = sp & 3;
        target = -1;   // the accumulator
        switch (sp) {
        case 0x00: case 0x01: case 0x02: case 0x03: o = clamp4(sv + splat(T.f[b])); break;
        case 0x04: case 0x05: case 0x06: case 0x07: o = clamp4(sv - splat(T.f[b])); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: o = clamp4(acc + sv * splat(T.f[b])); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: o = clamp4(acc - sv * splat(T.f[b])); break;
        case 0x10: case 0x11: case 0x12: case 0x13: {   // ITOF0/4/12/15
            static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
            for (int i = 0; i < 4; ++i) res.f[i] = (float)S.sw[i] * sc[sp & 3];
            target = ft;
            return true;
        }
        case 0x14: case 0x15: case 0x16: case 0x17: {   // FTOI0/4/12/15
            static const float sc[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
            for (int i = 0; i < 4; ++i) {
                double v = (double)S.f[i] * sc[sp & 3];
                res.sw[i] = v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? INT32_MIN : (int32_t)v;
            }
            target = ft;
            return true;
        }
        case 0x18: case 0x19: case 0x1A: case 0x1B: o = clamp4(sv * splat(T.f[b])); break;
        case 0x1C: o = clamp4(sv * splat(r.q)); break;
        case 0x1D: o = (F4)((I4)sv & 0x7FFFFFFF); target = ft; std::memcpy(res.f, &o, 16); return true;
        case 0x1E: o = clamp4(sv * splat(r.i)); break;
        case 0x1F: {   // CLIP: fs.xyz against +-|ft.w|
            float w = std::fabs(T.f[3]);
            uint32_t bits = 0;
            if (S.f[0] > w) bits |= 1;
            if (S.f[0] < -w) bits |= 2;
            if (S.f[1] > w) bits |= 4;
            if (S.f[1] < -w) bits |= 8;
            if (S.f[2] > w) bits |= 16;
            if (S.f[2] < -w) bits |= 32;
            set_clip(bits);
            return false;
        }
        case 0x20: o = clamp4(sv + splat(r.q)); break;
        case 0x21: o = clamp4(acc + sv * splat(r.q)); break;
        case 0x22: o = clamp4(sv + splat(r.i)); break;
        case 0x23: o = clamp4(acc + sv * splat(r.i)); break;
        case 0x24: o = clamp4(sv - splat(r.q)); break;
        case 0x25: o = clamp4(acc - sv * splat(r.q)); break;
        case 0x26: o = clamp4(sv - splat(r.i)); break;
        case 0x27: o = clamp4(acc - sv * splat(r.i)); break;
        case 0x28: o = clamp4(sv + tv); break;
        case 0x29: o = clamp4(acc + sv * tv); break;
        case 0x2A: o = clamp4(sv * tv); break;
        case 0x2C: o = clamp4(sv - tv); break;
        case 0x2D: o = clamp4(acc - sv * tv); break;
        case 0x2E: {   // OPMULA: acc.xyz = fs.yzx * ft.zxy
            o = clamp4(F4{S.f[1], S.f[2], S.f[0], 0} * F4{T.f[2], T.f[0], T.f[1], 0});
            break;
        }
        case 0x2F: return false;   // NOP
        default: return false;
        }
        set_mac(dest, o);
        std::memcpy(res.f, &o, 16);
        return true;
    }

    void commit_upper(const EeR& res, int target, int dest) {
        if (target == 0) return;
        EeR* out = target < 0 ? &r.acc : &r.vf[target];
        put4(out->w, geti4(res.w), dest);
    }

    void vi_set(int i, uint32_t v) { if (i) r.vi[i] = v & 0xFFFF; }
    void vi_alu(int i, uint32_t v) {   // by the integer unit: a branch in the next operation doesn't see it yet
        if (!i) return;
        old_vi_now = i;
        old_val_now = r.vi[i];
        r.vi[i] = v & 0xFFFF;
    }
    uint32_t vi_br(int i) const { return micro && i && i == old_vi ? old_val : r.vi[i]; }
    static int field(int dest) { return dest & 8 ? 0 : dest & 4 ? 1 : dest & 2 ? 2 : 3; }

    float rnext() {
        // the R register's generator (a 23-bit LFSR, as documented)
        uint32_t x = (uint32_t)r.r;
        std::memcpy(&x, &r.r, 4);
        int bit = ((x >> 4) ^ (x >> 22)) & 1;
        x = ((x << 1) | bit) & 0x7FFFFF;
        x |= 0x3F800000;
        float f;
        std::memcpy(&f, &x, 4);
        r.r = f;
        return f;
    }

    // lower specials shared by micro and macro mode (index = ((w >> 6) & 0x1F) << 2 | (w & 3), 0x30 and up)
    bool lower_special(uint32_t l, int idx) {
        int dest = (l >> 21) & 15, ft = (l >> 16) & 31, fs = (l >> 11) & 31;
        int it = ft & 15, is = fs & 15;
        int fsf = (l >> 21) & 3, ftf = (l >> 23) & 3;
        EeR& T = r.vf[ft];
        const EeR S = r.vf[fs];
        auto store = [&](EeR* d) { if (ft) put4(T.w, geti4(d), dest); };
        switch (idx) {
        case 0x30: if (ft) put4(T.w, geti4(S.w), dest); return true;   // MOVE
        case 0x31: if (ft) { EeR x = S; EeR m; m.w[0] = x.w[1]; m.w[1] = x.w[2]; m.w[2] = x.w[3]; m.w[3] = x.w[0]; for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.w[i] = m.w[i]; } return true;   // MR32
        case 0x34: store(q(r.vi[is])); vi_alu(is, r.vi[is] + 1); return true;          // LQI
        case 0x35: { put4(q(r.vi[it]), geti4(S.w), dest); vi_alu(it, r.vi[it] + 1); return true; }   // SQI
        case 0x36: vi_alu(is, r.vi[is] - 1); store(q(r.vi[is])); return true;          // LQD
        case 0x37: { vi_alu(it, r.vi[it] - 1); put4(q(r.vi[it]), geti4(S.w), dest); return true; }   // SQD
        case 0x38: {   // DIV
            float a = S.f[fsf], b = T.f[ftf];
            if (b == 0.0f) set_q(std::signbit(a) != std::signbit(b) ? -3.4028235e38f : 3.4028235e38f, a == 0.0f ? 0x10 : 0x20, 7);
            else set_q(clampf(a / b), 0, 7);
            return true;
        }
        case 0x39: set_q(std::sqrt(std::fabs(T.f[ftf])), T.f[ftf] < 0 ? 0x10 : 0, 7); return true;   // SQRT
        case 0x3A: {   // RSQRT
            float b = std::sqrt(std::fabs(T.f[ftf]));
            if (b == 0.0f) set_q(std::signbit(S.f[fsf]) ? -3.4028235e38f : 3.4028235e38f, 0x20, 13);
            else set_q(clampf(S.f[fsf] / b), 0, 13);
            return true;
        }
        case 0x3B: return true;   // WAITQ
        case 0x3C: vi_set(it, S.w[fsf]); return true;   // MTIR
        case 0x3D: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.sw[i] = (int16_t)r.vi[is]; return true;   // MFIR
        case 0x3E: vi_set(it, q(r.vi[is])->w[field(dest)]); return true;   // ILWR
        case 0x3F: { EeR* d = q(r.vi[is]); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = r.vi[it]; return true; }   // ISWR
        case 0x40: { float v = rnext(); if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.f[i] = v; return true; }   // RNEXT
        case 0x41: { float v = r.r; if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.f[i] = v; return true; }      // RGET
        case 0x42: { uint32_t x = (S.w[fsf] & 0x7FFFFF) | 0x3F800000; std::memcpy(&r.r, &x, 4); return true; }               // RINIT
        case 0x43: { uint32_t x; std::memcpy(&x, &r.r, 4); x = ((x ^ S.w[fsf]) & 0x7FFFFF) | 0x3F800000; std::memcpy(&r.r, &x, 4); return true; }   // RXOR
        }
        return false;
    }

    // micro-mode lower word; returns a branch target (instruction index) or -1
    int lower(uint32_t l, uint32_t pc) {
        int op = l >> 25;
        int dest = (l >> 21) & 15, it = (l >> 16) & 15, is = (l >> 11) & 15, ft = (l >> 16) & 31, fs = (l >> 11) & 31;
        int32_t imm11 = ((int32_t)(l << 21)) >> 21;
        uint32_t imm15 = (l & 0x7FF) | ((l >> 10) & 0x7800);
        uint32_t imm24 = l & 0xFFFFFF, imm12 = ((l >> 10) & 0x800) | (l & 0x7FF);
        switch (op) {
        case 0x00: if (ft) put4(r.vf[ft].w, geti4(q(r.vi[is] + imm11)), dest); return -1;   // LQ
        case 0x01: put4(q(r.vi[it] + imm11), geti4(r.vf[fs].w), dest); return -1;   // SQ
        case 0x04: vi_set(it, q(r.vi[is] + imm11)->w[field(dest)]); return -1;   // ILW
        case 0x05: { EeR* d = q(r.vi[is] + imm11); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = r.vi[it]; return -1; }   // ISW
        case 0x08: vi_alu(it, r.vi[is] + imm15); return -1;   // IADDIU
        case 0x09: vi_alu(it, r.vi[is] - imm15); return -1;   // ISUBIU
        case 0x10: r.vi[1] = (r.clip & 0xFFFFFF) == imm24; return -1;   // FCEQ
        case 0x11: p_clip.push(now + 4, imm24); next_due = std::min(next_due, now + 4); return -1;                           // FCSET
        case 0x12: r.vi[1] = (r.clip & imm24) != 0; return -1;          // FCAND
        case 0x13: r.vi[1] = ((r.clip | imm24) & 0xFFFFFF) == 0xFFFFFF; return -1;   // FCOR
        case 0x14: vi_set(it, (r.status & 0xFFF) == imm12); return -1;  // FSEQ
        case 0x15: r.status = (r.status & 0x3F) | (imm12 & 0xFC0); return -1;   // FSSET
        case 0x16: vi_set(it, r.status & imm12); return -1;             // FSAND
        case 0x17: vi_set(it, (r.status & 0xFFF) | imm12); return -1;   // FSOR
        case 0x18: vi_set(it, (r.mac & 0xFFFF) == r.vi[is]); return -1; // FMEQ
        case 0x1A: vi_set(it, r.mac & r.vi[is]); return -1;             // FMAND
        case 0x1B: vi_set(it, r.mac | r.vi[is]); return -1;             // FMOR
        case 0x1C: vi_set(it, r.clip & 0xFFF); return -1;               // FCGET
        case 0x20: return (int)(pc + 1 + imm11);                        // B
        case 0x21: vi_set(it, (pc + 2) * 8 / 8); return (int)(pc + 1 + imm11);   // BAL (vi = return address in instructions)
        case 0x24: return (int)r.vi[is];                                // JR (vi holds an instruction index)
        case 0x25: { int t = (int)r.vi[is]; vi_set(it, pc + 2); return t; }   // JALR
        case 0x28: return vi_br(it) == vi_br(is) ? (int)(pc + 1 + imm11) : -1;
        case 0x29: return vi_br(it) != vi_br(is) ? (int)(pc + 1 + imm11) : -1;
        case 0x2C: return (int16_t)vi_br(is) < 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2D: return (int16_t)vi_br(is) > 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2E: return (int16_t)vi_br(is) <= 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2F: return (int16_t)vi_br(is) >= 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x40: break;
        default: log("VU%d: lower op %02X at %X not done yet", unit, op, pc * 8); return -1;
        }
        int fn = l & 63, id = (l >> 6) & 15;
        switch (fn) {
        case 0x30: vi_alu(id, r.vi[is] + r.vi[it]); return -1;   // IADD
        case 0x31: vi_alu(id, r.vi[is] - r.vi[it]); return -1;   // ISUB
        case 0x32: vi_alu(it, r.vi[is] + (((int32_t)(l << 21)) >> 27)); return -1;   // IADDI (imm5 at bits 10..6)
        case 0x34: vi_alu(id, r.vi[is] & r.vi[it]); return -1;   // IAND
        case 0x35: vi_alu(id, r.vi[is] | r.vi[it]); return -1;   // IOR
        default: break;
        }
        if (fn < 0x3C) { log("VU%d: lower function %02X at %X not done yet", unit, fn, pc * 8); return -1; }
        int idx = ((l >> 6) & 0x1F) << 2 | (l & 3);
        if (lower_special(l, idx)) return -1;
        switch (idx) {
        case 0x64: { float p = r.p; if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) r.vf[ft].f[i] = p; return -1; }   // MFP
        case 0x68: vi_set(it, g_vif1_top); return -1;            // XTOP
        case 0x69: vi_set(it, unit ? g_vif1_itop : g_vif0_itop); return -1;   // XITOP
        case 0x6C: if (unit == 1) gif_transfer(mem + 16 * (r.vi[is] & 0x3FF), 0x400 - (r.vi[is] & 0x3FF), 1); return -1;   // XGKICK
        case 0x6B: case 0x7B: return -1;   // WAITP
        default: break;
        }
        // EFU (VU1): results into P
        const EeR& S = r.vf[fs];
        auto len2 = [&] { return S.f[0] * S.f[0] + S.f[1] * S.f[1] + S.f[2] * S.f[2]; };
        float x = S.f[(l >> 21) & 3];
        switch (idx) {
        case 0x70: set_p(len2(), 11); return -1;                                    // ESADD
        case 0x71: { float v = len2(); set_p(v ? 1.0f / v : 3.4028235e38f, 18); return -1; }   // ERSADD
        case 0x72: set_p(std::sqrt(len2()), 18); return -1;                          // ELENG
        case 0x73: { float v = std::sqrt(len2()); set_p(v ? 1.0f / v : 3.4028235e38f, 24); return -1; }   // ERLENG
        case 0x74: set_p(std::atan2(S.f[1], S.f[0]), 54); return -1;                 // EATANxy
        case 0x75: set_p(std::atan2(S.f[2], S.f[0]), 54); return -1;                 // EATANxz
        case 0x76: set_p(S.f[0] + S.f[1] + S.f[2] + S.f[3], 12); return -1;          // ESUM
        case 0x78: set_p(std::sqrt(std::fabs(x)), 12); return -1;                    // ESQRT
        case 0x79: { float v = std::sqrt(std::fabs(x)); set_p(v ? 1.0f / v : 3.4028235e38f, 18); return -1; }   // ERSQRT
        case 0x7A: set_p(x ? 1.0f / x : 3.4028235e38f, 12); return -1;               // ERCPR
        case 0x7C: set_p(std::sin(x), 29); return -1;                                // ESIN
        case 0x7D: set_p(std::atan(x), 54); return -1;                               // EATAN
        case 0x7E: set_p(std::exp(-x), 44); return -1;                               // EEXP
        }
        log("VU%d: lower special %02X at %X not done yet", unit, idx, pc * 8);
        return -1;
    }

    // what an operation reads and writes, for the waits
    struct Use {
        uint8_t rd[3], rdm[3];   // vector registers read (255: none) and their fields
        uint8_t wr[2], wrm[2];   // written, 4 cycles on
        uint8_t vir[2], viw;     // integer registers read; one loaded from memory
        uint8_t q, p;            // 1: starts a division / EFU operation or waits for the last one
    };
    static Use use_of(uint32_t lw, uint32_t uw) {
        Use u{{255, 255, 255}, {0, 0, 0}, {255, 255}, {0, 0}, {0, 0}, 0, 0, 0};
        int n = 0, w = 0;
        auto rd = [&](uint32_t r, uint32_t m) { if (r && m) { for (int k = 0; k < n; ++k) if (u.rd[k] == r) { u.rdm[k] |= (uint8_t)m; return; } if (n < 3) { u.rd[n] = (uint8_t)r; u.rdm[n++] = (uint8_t)m; } } };
        auto wr = [&](uint32_t r, uint32_t m) { if (r && w < 2) { u.wr[w] = (uint8_t)r; u.wrm[w++] = (uint8_t)m; } };
        {
            uint32_t dest = (uw >> 21) & 15, ft = (uw >> 16) & 31, fs = (uw >> 11) & 31, fd = (uw >> 6) & 31, op = uw & 63;
            uint32_t bc = 8u >> (uw & 3);
            if (op < 0x3C) {
                if (op == 0x2E) { rd(fs, 14); rd(ft, 14); }
                else {
                    rd(fs, dest);
                    if (op < 0x1C) rd(ft, bc);
                    else if (op >= 0x28) rd(ft, dest);
                }
                wr(fd, dest);
            } else {
                uint32_t sp = ((uw >> 6) & 0x1F) << 2 | (uw & 3);
                if (sp == 0x2F) {}
                else if (sp == 0x1F) { rd(fs, 14); rd(ft, 1); }
                else if (sp == 0x2E) { rd(fs, 14); rd(ft, 14); }
                else {
                    rd(fs, dest);
                    if (sp < 0x10 || (sp >= 0x18 && sp < 0x1C)) rd(ft, bc);
                    else if (sp >= 0x28) rd(ft, dest);
                    if ((sp >= 0x10 && sp < 0x18) || sp == 0x1D) wr(ft, dest);
                }
            }
        }
        if (uw & 0x80000000u) return u;
        uint32_t op = lw >> 25, dest = (lw >> 21) & 15, ft = (lw >> 16) & 31, fs = (lw >> 11) & 31, it = ft & 15, is = fs & 15;
        switch (op) {
        case 0x00: wr(ft, dest); u.vir[0] = (uint8_t)is; break;
        case 0x01: rd(fs, dest); u.vir[0] = (uint8_t)it; break;
        case 0x04: u.vir[0] = (uint8_t)is; u.viw = (uint8_t)it; break;
        case 0x40: {
            uint32_t fn = lw & 63, idx = ((lw >> 6) & 0x1F) << 2 | (lw & 3);
            if (fn < 0x3C) { u.vir[0] = (uint8_t)is; if (fn != 0x32) u.vir[1] = (uint8_t)it; break; }
            uint32_t fsf = 8u >> ((lw >> 21) & 3), ftf = 8u >> ((lw >> 23) & 3);
            switch (idx) {
            case 0x30: rd(fs, dest); wr(ft, dest); break;
            case 0x31: rd(fs, 15); wr(ft, dest); break;
            case 0x34: case 0x36: u.vir[0] = (uint8_t)is; wr(ft, dest); break;
            case 0x35: case 0x37: u.vir[0] = (uint8_t)it; rd(fs, dest); break;
            case 0x38: case 0x3A: rd(fs, fsf); rd(ft, ftf); u.q = 1; break;
            case 0x39: rd(ft, ftf); u.q = 1; break;
            case 0x3B: u.q = 1; break;
            case 0x3C: rd(fs, fsf); break;
            case 0x3D: u.vir[0] = (uint8_t)is; wr(ft, dest); break;
            case 0x3E: u.vir[0] = (uint8_t)is; u.viw = (uint8_t)it; break;
            case 0x3F: u.vir[0] = (uint8_t)is; u.vir[1] = (uint8_t)it; break;
            case 0x40: case 0x41: case 0x64: wr(ft, dest); break;
            case 0x42: case 0x43: rd(fs, fsf); break;
            case 0x6C: u.vir[0] = (uint8_t)is; break;
            case 0x7B: u.p = 1; break;
            default: if (idx >= 0x70 && idx < 0x7F) { rd(fs, idx < 0x74 ? 14 : idx < 0x78 ? 15 : fsf); u.p = 1; } break;
            }
            break;
        }
        default: u.vir[0] = (uint8_t)is; u.vir[1] = (uint8_t)it; break;
        }
        return u;
    }

    struct Slot {   // a decoded operation
        uint32_t lw = 0, uw = 0;
        bool set = false, nop_up = false;
        uint8_t q = 0, p = 0;    // waits for the division / EFU operation before
        Bits rd, wr;
    };
    static Slot decode(uint32_t lw, uint32_t uw) {
        Use k = use_of(lw, uw);
        Slot u;
        u.lw = lw; u.uw = uw; u.set = true;
        auto add = [](Bits& b, uint32_t reg, uint32_t m) { if (reg < 16) b.a |= (uint64_t)m << (reg * 4); else b.b |= (uint64_t)m << ((reg - 16) * 4); };
        for (int i = 0; i < 3; ++i) if (k.rd[i] != 255) add(u.rd, k.rd[i], k.rdm[i]);
        for (int i = 0; i < 2; ++i) if (k.wr[i] != 255) add(u.wr, k.wr[i], k.wrm[i]);
        u.rd.i = (1u << k.vir[0] | 1u << k.vir[1]) & ~1u;
        u.wr.i = (1u << k.viw) & ~1u;
        u.q = k.q; u.p = k.p;
        u.nop_up = (uw & 0x3F) >= 0x3C && (((uw >> 6) & 0x1F) << 2 | (uw & 3)) >= 0x2F;
        return u;
    }

    // goes on where translated code stopped (vu_jit.h), with what it had on its way
    template <class K, class S> void resume(const K& k, const S& s) {
        now = 1;
        for (uint32_t i = 0; i < k.nmac; ++i) p_mac.push(now + k.mac[i], s.pend_mac[i]);
        for (uint32_t i = 0; i < k.nclip; ++i) p_clip.push(now + k.clip[i], s.pend_clip[i]);
        if (k.q) { q_new = s.qn; q_at = now + k.q; }
        if (k.p) { p_new = s.pn; p_at = now + k.p; }
        old_vi_now = (int)k.ovi;
        old_val_now = s.old;
        for (int i = 0; i < 3; ++i) busy[i] = {k.busy[i][0], k.busy[i][1], (uint32_t)k.busy[i][2]};
        pass(0);
        next_due = 0;
        run(k.pc * 8, true);
    }

    void run(uint32_t start, bool going = false) {
        uint32_t code_mask = unit ? 0x7FF : 0x1FF;   // in instruction pairs
        uint32_t pc = (start / 8) & code_mask;
        int pending_branch = -1, end_after = -1;
        static Slot slots[2][0x800];   // decoded operations, by place; kept while the code there is the same
        micro = true;
        if (!going) now = 1;
        flags_read = reads_flags(unit);
        r.vf[0].w[0] = 0; r.vf[0].w[1] = 0; r.vf[0].w[2] = 0; r.vf[0].f[3] = 1.0f;
        r.vi[0] = 0;
        const uint8_t* code = VU_CODE[unit];
        for (uint64_t steps = 0; steps < 50000000; ++steps) {
            uint32_t lw, uw;
            std::memcpy(&lw, code + pc * 8, 4);
            std::memcpy(&uw, code + pc * 8 + 4, 4);
            Slot& u = slots[unit][pc];
            if (u.lw != lw || u.uw != uw || !u.set) {
                u = decode(lw, uw);
            }
            // the cycle it runs in: once what it reads is there
            uint32_t wait = 0;
            if (busy_any.meets(u.rd)) wait = busy[2].meets(u.rd) ? 3 : busy[1].meets(u.rd) ? 2 : 1;
            uint32_t t = now + 1 + wait;
            if (u.q && q_at > t) t = q_at;
            if (u.p && p_at > t) t = p_at;
            pass(t - now);
            now = t;
            if (next_due <= now) arrive();
            old_vi = old_vi_now;
            old_val = old_val_now;
            old_vi_now = 0;
            int branch = -1;
            EeR res;
            int target = 0, dest = 0;
            bool has = !u.nop_up && upper(uw, res, target, dest);
            if (uw & 0x80000000u) std::memcpy(&r.i, &lw, 4);   // I bit: the lower word is a number for I
            else branch = lower(lw, pc);
            if (has) commit_upper(res, target, dest);
            busy[2] = u.wr;
            busy_any.a |= u.wr.a; busy_any.b |= u.wr.b; busy_any.i |= u.wr.i;
            if (end_after == 0) { r.tpc = pc + 1; flush(); return; }
            if (uw & 0x40000000u) end_after = 0;   // E bit: one more pair (the delay slot), then stop
            uint32_t next = pc + 1;
            if (pending_branch >= 0) { next = (uint32_t)pending_branch; pending_branch = -1; }
            if (branch >= 0) pending_branch = branch & (int)code_mask;
            pc = next & code_mask;
        }
        flush();
        log("VU%d: a micro program ran too long (stopped at %X)", unit, pc * 8);
    }
};

#if defined(__aarch64__)
#include "vu_jit.h"
#endif

} // namespace

uint64_t g_ns_vu = 0;
void vu_code_changed(int unit) { g_code_new[unit] = true; if (unit) g_code_new_jit = true; }
void vu_run(int unit, uint32_t pc) {
    auto t0 = std::chrono::steady_clock::now();
#if defined(__aarch64__)
    if (unit == 0 || !g_jit.run(pc))
#endif
    {
        Vu v(unit);
        v.run(pc);
    }
    g_ns_vu += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace ps2

using namespace ps2;

extern "C" {

void vu0_macro(Ee* c, uint32_t w) {
    (void)c;
    Vu v(0);
    int fn = w & 63;
    if (fn < 0x30 || (fn >= 0x3C && (((w >> 6) & 0x1F) << 2 | (w & 3)) < 0x30)) {
        EeR res;
        int target = 0, dest = 0;
        if (v.upper(w, res, target, dest)) v.commit_upper(res, target, dest);
        g_vu[0].vf[0].w[0] = g_vu[0].vf[0].w[1] = g_vu[0].vf[0].w[2] = 0;
        g_vu[0].vf[0].f[3] = 1.0f;
        return;
    }
    int it = (w >> 16) & 15, is = (w >> 11) & 15, id = (w >> 6) & 15;
    switch (fn) {
    case 0x30: v.vi_set(id, g_vu[0].vi[is] + g_vu[0].vi[it]); return;   // VIADD
    case 0x31: v.vi_set(id, g_vu[0].vi[is] - g_vu[0].vi[it]); return;   // VISUB
    case 0x32: v.vi_set(it, g_vu[0].vi[is] + (((int32_t)(w << 21)) >> 27)); return;   // VIADDI
    case 0x34: v.vi_set(id, g_vu[0].vi[is] & g_vu[0].vi[it]); return;   // VIAND
    case 0x35: v.vi_set(id, g_vu[0].vi[is] | g_vu[0].vi[it]); return;   // VIOR
    case 0x38: vu_run(0, ((w >> 6) & 0x7FFF) * 8); return;              // VCALLMS
    case 0x39: vu_run(0, g_vu[0].cmsar * 8); return;                    // VCALLMSR
    }
    int idx = ((w >> 6) & 0x1F) << 2 | (w & 3);
    if (!v.lower_special(w, idx)) log("VU0 macro instruction %08X not done yet", w);
    g_vu[0].vf[0].w[0] = g_vu[0].vf[0].w[1] = g_vu[0].vf[0].w[2] = 0;
    g_vu[0].vf[0].f[3] = 1.0f;
    g_vu[0].vi[0] = 0;
}

uint32_t vu0_cfc2(Ee* c, int r) {
    (void)c;
    VuRegs& v = g_vu[0];
    if (r < 16) return v.vi[r];
    switch (r) {
    case 16: return v.status;
    case 17: return v.mac;
    case 18: return v.clip;
    case 20: { uint32_t x; std::memcpy(&x, &v.r, 4); return x & 0x7FFFFF; }
    case 21: { uint32_t x; std::memcpy(&x, &v.i, 4); return x; }
    case 22: { uint32_t x; std::memcpy(&x, &v.q, 4); return x; }
    case 26: return v.tpc;
    case 27: return v.cmsar;
    case 29: return 0;   // VPU-STAT: nothing running
    case 31: return g_vu[1].cmsar;
    }
    return 0;
}

void vu0_ctc2(Ee* c, int r, uint32_t x) {
    (void)c;
    VuRegs& v = g_vu[0];
    if (r < 16) { if (r) v.vi[r] = x & 0xFFFF; return; }
    switch (r) {
    case 16: v.status = (v.status & 0x3F) | (x & 0xFC0); return;
    case 18: v.clip = x & 0xFFFFFF; return;
    case 20: { uint32_t y = (x & 0x7FFFFF) | 0x3F800000; std::memcpy(&v.r, &y, 4); return; }
    case 21: std::memcpy(&v.i, &x, 4); return;
    case 22: std::memcpy(&v.q, &x, 4); return;
    case 27: v.cmsar = x & 0xFFFF; return;
    case 28: return;   // FBRST
    case 31: mt_sync(); g_vu[1].cmsar = x & 0xFFFF; vu_run(1, (x & 0xFFFF) * 8); return;   // starts VU1
    }
}

void ee_vu0_sync(Ee* c) { (void)c; }

} // extern "C"
