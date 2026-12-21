// PocketKiln PS2 runtime - the vector units: an interpreter for VU0 and VU1 micro programs, and VU0's macro
// instructions (COP2 from the EE).
//
// A micro instruction is a pair: the upper (FMAC) word and the lower (integer, load/store, branch) word. Both
// read the registers as they were before the pair; when both write the same register the upper one wins.
// Results are ready at once (the hardware's pipeline stalls give the same results for compiled code).
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <cmath>
#include <cstring>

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
    uint64_t now = 0;               // the cycle
    uint64_t vf_ready[33][4] = {};  // when each field can be read (32: the accumulator, never waited for)
    uint64_t vi_ready[16] = {};
    struct Due { uint64_t at; uint32_t v; };
    struct Pipe {                   // results on their way, oldest first
        Due d[8];
        unsigned rd = 0, wr = 0;
        void push(uint64_t at, uint32_t v) { d[wr++ & 7] = {at, v}; }
        bool due(uint64_t t) const { return rd != wr && d[rd & 7].at <= t; }
        uint32_t pop() { return d[rd++ & 7].v; }
        bool empty() const { return rd == wr; }
        uint32_t last() const { return d[(wr - 1) & 7].v; }
    } p_mac, p_clip;
    uint64_t q_at = 0, p_at = 0;    // when the division / EFU result arrives (0: none on its way)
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
    }
    void flush() {
        now += 1000;
        arrive();
    }
    void set_q(float v, uint32_t st, int cycles) {
        if (!micro) { r.q = v; r.status = (r.status & ~0x30u) | st | (st << 6); return; }
        q_new = v; q_st = st; q_at = now + (uint64_t)cycles;
    }
    void set_p(float v, int cycles) {
        if (!micro) { r.p = v; return; }
        p_new = v; p_at = now + (uint64_t)cycles;
    }
    void set_clip(uint32_t bits) {
        uint32_t c = ((p_clip.empty() ? r.clip : p_clip.last()) << 6 | bits) & 0xFFFFFF;
        if (micro) p_clip.push(now + 4, c);
        else r.clip = c;
    }

    EeR* q(uint32_t addr) { return (EeR*)(mem + 16 * (addr & mem_mask)); }

    void set_mac(int dest, const float* v) {
        uint32_t mac = 0, st = 0;
        for (int i = 0; i < 4; ++i) {
            if (!(dest & (8 >> i))) continue;
            int bit = 3 - i;
            if (v[i] == 0.0f) { mac |= 1u << bit; st |= 1; }
            if (std::signbit(v[i])) { mac |= 0x10u << bit; st |= 2; }
        }
        if (micro) p_mac.push(now + 4, mac | st << 16);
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
        float o[4] = {0, 0, 0, 0};
        auto lanes = [&](auto fn) { for (int i = 0; i < 4; ++i) o[i] = clampf(fn(i)); };
        auto bc = [&](int b) { return T.f[b]; };
        target = fd;
        if (op < 0x3C) {
            int b = op & 3;
            switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03: lanes([&](int i) { return S.f[i] + bc(b); }); break;
            case 0x04: case 0x05: case 0x06: case 0x07: lanes([&](int i) { return S.f[i] - bc(b); }); break;
            case 0x08: case 0x09: case 0x0A: case 0x0B: lanes([&](int i) { return r.acc.f[i] + S.f[i] * bc(b); }); break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: lanes([&](int i) { return r.acc.f[i] - S.f[i] * bc(b); }); break;
            case 0x10: case 0x11: case 0x12: case 0x13: lanes([&](int i) { return std::fmax(S.f[i], bc(b)); }); goto noflags;
            case 0x14: case 0x15: case 0x16: case 0x17: lanes([&](int i) { return std::fmin(S.f[i], bc(b)); }); goto noflags;
            case 0x18: case 0x19: case 0x1A: case 0x1B: lanes([&](int i) { return S.f[i] * bc(b); }); break;
            case 0x1C: lanes([&](int i) { return S.f[i] * r.q; }); break;
            case 0x1D: lanes([&](int i) { return std::fmax(S.f[i], r.i); }); goto noflags;
            case 0x1E: lanes([&](int i) { return S.f[i] * r.i; }); break;
            case 0x1F: lanes([&](int i) { return std::fmin(S.f[i], r.i); }); goto noflags;
            case 0x20: lanes([&](int i) { return S.f[i] + r.q; }); break;
            case 0x21: lanes([&](int i) { return r.acc.f[i] + S.f[i] * r.q; }); break;
            case 0x22: lanes([&](int i) { return S.f[i] + r.i; }); break;
            case 0x23: lanes([&](int i) { return r.acc.f[i] + S.f[i] * r.i; }); break;
            case 0x24: lanes([&](int i) { return S.f[i] - r.q; }); break;
            case 0x25: lanes([&](int i) { return r.acc.f[i] - S.f[i] * r.q; }); break;
            case 0x26: lanes([&](int i) { return S.f[i] - r.i; }); break;
            case 0x27: lanes([&](int i) { return r.acc.f[i] - S.f[i] * r.i; }); break;
            case 0x28: lanes([&](int i) { return S.f[i] + T.f[i]; }); break;
            case 0x29: lanes([&](int i) { return r.acc.f[i] + S.f[i] * T.f[i]; }); break;
            case 0x2A: lanes([&](int i) { return S.f[i] * T.f[i]; }); break;
            case 0x2B: lanes([&](int i) { return std::fmax(S.f[i], T.f[i]); }); goto noflags;
            case 0x2C: lanes([&](int i) { return S.f[i] - T.f[i]; }); break;
            case 0x2D: lanes([&](int i) { return r.acc.f[i] - S.f[i] * T.f[i]; }); break;
            case 0x2E: {   // OPMSUB: fd.xyz = acc.xyz - fs.yzx * ft.zxy
                o[0] = clampf(r.acc.f[0] - S.f[1] * T.f[2]);
                o[1] = clampf(r.acc.f[1] - S.f[2] * T.f[0]);
                o[2] = clampf(r.acc.f[2] - S.f[0] * T.f[1]);
                break;
            }
            case 0x2F: lanes([&](int i) { return std::fmin(S.f[i], T.f[i]); }); goto noflags;
            default: return false;
            }
            set_mac(dest, o);
        noflags:
            std::memcpy(res.f, o, 16);
            return true;
        }
        // specials: the accumulator forms, conversions, abs, clip
        int sp = ((u >> 6) & 0x1F) << 2 | (u & 3);
        int b = sp & 3;
        target = -1;   // the accumulator
        switch (sp) {
        case 0x00: case 0x01: case 0x02: case 0x03: lanes([&](int i) { return S.f[i] + bc(b); }); break;
        case 0x04: case 0x05: case 0x06: case 0x07: lanes([&](int i) { return S.f[i] - bc(b); }); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: lanes([&](int i) { return r.acc.f[i] + S.f[i] * bc(b); }); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: lanes([&](int i) { return r.acc.f[i] - S.f[i] * bc(b); }); break;
        case 0x10: case 0x11: case 0x12: case 0x13: {   // ITOF0/4/12/15
            static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
            for (int i = 0; i < 4; ++i) o[i] = (float)S.sw[i] * sc[sp & 3];
            target = ft;
            std::memcpy(res.f, o, 16);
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
        case 0x18: case 0x19: case 0x1A: case 0x1B: lanes([&](int i) { return S.f[i] * bc(b); }); break;
        case 0x1C: lanes([&](int i) { return S.f[i] * r.q; }); break;
        case 0x1D: for (int i = 0; i < 4; ++i) o[i] = std::fabs(S.f[i]); target = ft; std::memcpy(res.f, o, 16); return true;
        case 0x1E: lanes([&](int i) { return S.f[i] * r.i; }); break;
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
        case 0x20: lanes([&](int i) { return S.f[i] + r.q; }); break;
        case 0x21: lanes([&](int i) { return r.acc.f[i] + S.f[i] * r.q; }); break;
        case 0x22: lanes([&](int i) { return S.f[i] + r.i; }); break;
        case 0x23: lanes([&](int i) { return r.acc.f[i] + S.f[i] * r.i; }); break;
        case 0x24: lanes([&](int i) { return S.f[i] - r.q; }); break;
        case 0x25: lanes([&](int i) { return r.acc.f[i] - S.f[i] * r.q; }); break;
        case 0x26: lanes([&](int i) { return S.f[i] - r.i; }); break;
        case 0x27: lanes([&](int i) { return r.acc.f[i] - S.f[i] * r.i; }); break;
        case 0x28: lanes([&](int i) { return S.f[i] + T.f[i]; }); break;
        case 0x29: lanes([&](int i) { return r.acc.f[i] + S.f[i] * T.f[i]; }); break;
        case 0x2A: lanes([&](int i) { return S.f[i] * T.f[i]; }); break;
        case 0x2C: lanes([&](int i) { return S.f[i] - T.f[i]; }); break;
        case 0x2D: lanes([&](int i) { return r.acc.f[i] - S.f[i] * T.f[i]; }); break;
        case 0x2E: {   // OPMULA: acc.xyz = fs.yzx * ft.zxy
            o[0] = clampf(S.f[1] * T.f[2]);
            o[1] = clampf(S.f[2] * T.f[0]);
            o[2] = clampf(S.f[0] * T.f[1]);
            break;
        }
        case 0x2F: return false;   // NOP
        default: return false;
        }
        set_mac(dest, o);
        std::memcpy(res.f, o, 16);
        return true;
    }

    void commit_upper(const EeR& res, int target, int dest) {
        if (target == 0) return;
        EeR* out = target < 0 ? &r.acc : &r.vf[target];
        for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) out->w[i] = res.w[i];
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
        auto store = [&](EeR* d) { if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.w[i] = d->w[i]; };
        switch (idx) {
        case 0x30: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.w[i] = S.w[i]; return true;   // MOVE
        case 0x31: if (ft) { EeR x = S; EeR m; m.w[0] = x.w[1]; m.w[1] = x.w[2]; m.w[2] = x.w[3]; m.w[3] = x.w[0]; for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) T.w[i] = m.w[i]; } return true;   // MR32
        case 0x34: store(q(r.vi[is])); vi_alu(is, r.vi[is] + 1); return true;          // LQI
        case 0x35: { EeR* d = q(r.vi[it]); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = S.w[i]; vi_alu(it, r.vi[it] + 1); return true; }   // SQI
        case 0x36: vi_alu(is, r.vi[is] - 1); store(q(r.vi[is])); return true;          // LQD
        case 0x37: { vi_alu(it, r.vi[it] - 1); EeR* d = q(r.vi[it]); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = S.w[i]; return true; }   // SQD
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
        case 0x00: { EeR* d = q(r.vi[is] + imm11); if (ft) for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) r.vf[ft].w[i] = d->w[i]; return -1; }   // LQ
        case 0x01: { EeR* d = q(r.vi[it] + imm11); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = r.vf[fs].w[i]; return -1; }   // SQ
        case 0x04: vi_set(it, q(r.vi[is] + imm11)->w[field(dest)]); return -1;   // ILW
        case 0x05: { EeR* d = q(r.vi[is] + imm11); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = r.vi[it]; return -1; }   // ISW
        case 0x08: vi_alu(it, r.vi[is] + imm15); return -1;   // IADDIU
        case 0x09: vi_alu(it, r.vi[is] - imm15); return -1;   // ISUBIU
        case 0x10: r.vi[1] = (r.clip & 0xFFFFFF) == imm24; return -1;   // FCEQ
        case 0x11: p_clip.push(now + 4, imm24); return -1;                           // FCSET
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

    void run(uint32_t start) {
        uint32_t code_mask = unit ? 0x7FF : 0x1FF;   // in instruction pairs
        uint32_t pc = (start / 8) & code_mask;
        int pending_branch = -1, end_after = -1;
        // decoded operations, by place; kept while the code there is the same
        struct Slot { uint32_t lw = 0, uw = 0; Use u; bool set = false; };
        static Slot slots[2][0x800];
        micro = true;
        now = 1;
        for (uint64_t steps = 0; steps < 50000000; ++steps) {
            uint32_t lw, uw;
            std::memcpy(&lw, VU_CODE[unit] + pc * 8, 4);
            std::memcpy(&uw, VU_CODE[unit] + pc * 8 + 4, 4);
            Slot& sl = slots[unit][pc];
            if (!sl.set || sl.lw != lw || sl.uw != uw) sl = {lw, uw, use_of(lw, uw), true};
            const Use& u = sl.u;
            // the cycle it runs in: once what it reads is there
            uint64_t t = now + 1;
            for (int k = 0; k < 3 && u.rd[k] != 255; ++k)
                for (int f = 0; f < 4; ++f) if (u.rdm[k] & (8 >> f)) t = std::max(t, vf_ready[u.rd[k]][f]);
            t = std::max({t, vi_ready[u.vir[0]], vi_ready[u.vir[1]]});
            if (u.q && q_at) t = std::max(t, q_at);
            if (u.p && p_at) t = std::max(t, p_at);
            now = t;
            arrive();
            old_vi = old_vi_now;
            old_val = old_val_now;
            old_vi_now = 0;
            int branch = -1;
            EeR res;
            int target = 0, dest = 0;
            bool has = upper(uw, res, target, dest);
            if (uw & 0x80000000u) {   // I bit: the lower word is a number for I
                std::memcpy(&r.i, &lw, 4);
            } else {
                branch = lower(lw, pc);
            }
            if (has) commit_upper(res, target, dest);
            for (int k = 0; k < 2 && u.wr[k] != 255; ++k)
                for (int f = 0; f < 4; ++f) if (u.wrm[k] & (8 >> f)) vf_ready[u.wr[k]][f] = now + 4;
            if (u.viw) vi_ready[u.viw] = now + 4;
            r.vf[0].w[0] = 0; r.vf[0].w[1] = 0; r.vf[0].w[2] = 0; r.vf[0].f[3] = 1.0f;
            r.vi[0] = 0;
            if (end_after == 0) { r.tpc = pc + 1; flush(); return; }
            if (uw & 0x40000000u) end_after = 0;   // E bit: one more pair (the delay slot), then stop
            int next = (int)(pc + 1);
            if (pending_branch >= 0) { next = pending_branch; pending_branch = -1; }
            if (branch >= 0) pending_branch = branch & (int)code_mask;
            pc = (uint32_t)next & code_mask;
        }
        flush();
        log("VU%d: a micro program ran too long (stopped at %X)", unit, pc * 8);
    }
};

} // namespace

void vu_run(int unit, uint32_t pc) {
    Vu v(unit);
    v.run(pc);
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
    case 31: g_vu[1].cmsar = x & 0xFFFF; vu_run(1, (x & 0xFFFF) * 8); return;   // starts VU1
    }
}

void ee_vu0_sync(Ee* c) { (void)c; }

} // extern "C"
