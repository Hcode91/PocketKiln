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

    EeR* q(uint32_t addr) { return (EeR*)(mem + 16 * (addr & mem_mask)); }

    void set_mac(int dest, const float* v) {
        uint32_t mac = 0, st = 0;
        for (int i = 0; i < 4; ++i) {
            if (!(dest & (8 >> i))) continue;
            int bit = 3 - i;
            if (v[i] == 0.0f) { mac |= 1u << bit; st |= 1; }
            if (std::signbit(v[i])) { mac |= 0x10u << bit; st |= 2; }
        }
        r.mac = mac;
        r.status = (r.status & ~0xFu) | st | (st << 6);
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
            r.clip = ((r.clip << 6) | bits) & 0xFFFFFF;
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
        case 0x34: store(q(r.vi[is])); vi_set(is, r.vi[is] + 1); return true;          // LQI
        case 0x35: { EeR* d = q(r.vi[it]); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = S.w[i]; vi_set(it, r.vi[it] + 1); return true; }   // SQI
        case 0x36: vi_set(is, r.vi[is] - 1); store(q(r.vi[is])); return true;          // LQD
        case 0x37: { vi_set(it, r.vi[it] - 1); EeR* d = q(r.vi[it]); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) d->w[i] = S.w[i]; return true; }   // SQD
        case 0x38: {   // DIV
            float a = S.f[fsf], b = T.f[ftf];
            if (b == 0.0f) { r.q = std::signbit(a) != std::signbit(b) ? -3.4028235e38f : 3.4028235e38f; r.status |= a == 0.0f ? 0x10 : 0x20; }
            else r.q = clampf(a / b);
            return true;
        }
        case 0x39: r.q = std::sqrt(std::fabs(T.f[ftf])); return true;   // SQRT
        case 0x3A: {   // RSQRT
            float b = std::sqrt(std::fabs(T.f[ftf]));
            if (b == 0.0f) { r.q = std::signbit(S.f[fsf]) ? -3.4028235e38f : 3.4028235e38f; r.status |= 0x20; }
            else r.q = clampf(S.f[fsf] / b);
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
        case 0x08: vi_set(it, r.vi[is] + imm15); return -1;   // IADDIU
        case 0x09: vi_set(it, r.vi[is] - imm15); return -1;   // ISUBIU
        case 0x10: r.vi[1] = (r.clip & 0xFFFFFF) == imm24; return -1;   // FCEQ
        case 0x11: r.clip = imm24; return -1;                           // FCSET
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
        case 0x28: return r.vi[it] == r.vi[is] ? (int)(pc + 1 + imm11) : -1;
        case 0x29: return r.vi[it] != r.vi[is] ? (int)(pc + 1 + imm11) : -1;
        case 0x2C: return (int16_t)r.vi[is] < 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2D: return (int16_t)r.vi[is] > 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2E: return (int16_t)r.vi[is] <= 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x2F: return (int16_t)r.vi[is] >= 0 ? (int)(pc + 1 + imm11) : -1;
        case 0x40: break;
        default: log("VU%d: lower op %02X at %X not done yet", unit, op, pc * 8); return -1;
        }
        int fn = l & 63, id = (l >> 6) & 15;
        switch (fn) {
        case 0x30: vi_set(id, r.vi[is] + r.vi[it]); return -1;   // IADD
        case 0x31: vi_set(id, r.vi[is] - r.vi[it]); return -1;   // ISUB
        case 0x32: vi_set(it, r.vi[is] + (((int32_t)(l << 21)) >> 27)); return -1;   // IADDI (imm5 at bits 10..6)
        case 0x34: vi_set(id, r.vi[is] & r.vi[it]); return -1;   // IAND
        case 0x35: vi_set(id, r.vi[is] | r.vi[it]); return -1;   // IOR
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
        case 0x70: r.p = len2(); return -1;                                    // ESADD
        case 0x71: { float v = len2(); r.p = v ? 1.0f / v : 3.4028235e38f; return -1; }   // ERSADD
        case 0x72: r.p = std::sqrt(len2()); return -1;                          // ELENG
        case 0x73: { float v = std::sqrt(len2()); r.p = v ? 1.0f / v : 3.4028235e38f; return -1; }   // ERLENG
        case 0x74: r.p = std::atan2(S.f[1], S.f[0]); return -1;                 // EATANxy
        case 0x75: r.p = std::atan2(S.f[2], S.f[0]); return -1;                 // EATANxz
        case 0x76: r.p = S.f[0] + S.f[1] + S.f[2] + S.f[3]; return -1;          // ESUM
        case 0x78: r.p = std::sqrt(std::fabs(x)); return -1;                    // ESQRT
        case 0x79: { float v = std::sqrt(std::fabs(x)); r.p = v ? 1.0f / v : 3.4028235e38f; return -1; }   // ERSQRT
        case 0x7A: r.p = x ? 1.0f / x : 3.4028235e38f; return -1;               // ERCPR
        case 0x7C: r.p = std::sin(x); return -1;                                // ESIN
        case 0x7D: r.p = std::atan(x); return -1;                               // EATAN
        case 0x7E: r.p = std::exp(-x); return -1;                               // EEXP
        }
        log("VU%d: lower special %02X at %X not done yet", unit, idx, pc * 8);
        return -1;
    }

    void run(uint32_t start) {
        uint32_t code_mask = unit ? 0x7FF : 0x1FF;   // in instruction pairs
        uint32_t pc = (start / 8) & code_mask;
        int pending_branch = -1, end_after = -1;
        for (uint64_t steps = 0; steps < 50000000; ++steps) {
            uint32_t lw, uw;
            std::memcpy(&lw, VU_CODE[unit] + pc * 8, 4);
            std::memcpy(&uw, VU_CODE[unit] + pc * 8 + 4, 4);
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
            r.vf[0].w[0] = 0; r.vf[0].w[1] = 0; r.vf[0].w[2] = 0; r.vf[0].f[3] = 1.0f;
            r.vi[0] = 0;
            if (end_after == 0) { r.tpc = pc + 1; return; }
            if (uw & 0x40000000u) end_after = 0;   // E bit: one more pair (the delay slot), then stop
            int next = (int)(pc + 1);
            if (pending_branch >= 0) { next = pending_branch; pending_branch = -1; }
            if (branch >= 0) pending_branch = branch & (int)code_mask;
            pc = (uint32_t)next & code_mask;
        }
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
