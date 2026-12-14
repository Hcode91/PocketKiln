// PocketKiln 64-bit runtime - Direct3D shader bytecode (shader model 4/5) to GLSL ES 3.00.
//
// Registers are typeless in the bytecode, so temporaries are kept as ivec4 holding the raw bits and every float
// operation reads and writes them through intBitsToFloat / floatBitsToInt (free on the GPU, and it keeps integer
// and comparison-mask values exact). Inputs, outputs and constant buffers are float.
//
// Coordinate conventions: the vertex shader negates clip-space y and remaps z from [0,1] to [-1,1], so that
// everything rendered into a framebuffer object has row 0 at the top, like Direct3D (and like uploaded textures).
// SPDX-License-Identifier: MIT
#include "k64_dxbc.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace k64 {

namespace {

enum Ty { F, I };

struct Operand {
    uint32_t type = 0;           // D3D10_SB_OPERAND_TYPE
    int ncomp = 0;               // 0, 1 or 4
    int sel = 0;                 // 0 mask, 1 swizzle, 2 select1
    uint8_t mask = 0xF;
    uint8_t swz[4] = {0, 1, 2, 3};
    int dims = 0;
    uint32_t idx[3] = {};
    std::string rel[3];          // relative index expressions (int), empty if none
    uint32_t imm[4] = {};
    int mod = 0;                 // 1 neg, 2 abs, 3 -abs
};

const char* const C = "xyzw";

std::string fmt_float(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    char b[64];
    if (f != f || f - f != 0.0f) { std::snprintf(b, sizeof b, "intBitsToFloat(%d)", (int32_t)bits); return b; }
    std::snprintf(b, sizeof b, "%.9g", f);
    float back;
    std::sscanf(b, "%f", &back);
    uint32_t bb;
    std::memcpy(&bb, &back, 4);
    if (bb != bits) { std::snprintf(b, sizeof b, "intBitsToFloat(%d)", (int32_t)bits); return b; }
    std::string s = b;
    if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
    return s;
}
std::string fmt_int(uint32_t bits) {
    if (bits == 0x80000000u) return "(-2147483647-1)";
    return std::to_string((int32_t)bits);
}
std::string vtype(Ty t, int n) {
    if (n == 1) return t == F ? "float" : "int";
    return std::string(t == F ? "vec" : "ivec") + char('0' + n);
}
int popcount4(uint8_t m) { return (m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1) + ((m >> 3) & 1); }

struct Translator {
    const uint32_t* t;
    size_t n, p = 0;
    bool vs = false;
    std::string err;
    std::string body;
    int indent = 1;
    int temps = 0;
    std::map<int, int> indexable;    // x# -> size
    std::vector<uint32_t> icb;
    std::set<int> in_regs;
    std::map<int, uint32_t> structured_stride;
    std::map<int, int> res_dim;      // t# -> dimension
    std::set<std::pair<int, int>> pairs;
    uint32_t cb_size[16] = {};
    bool uses_depth_out = false;
    uint32_t bgra = 0;
    const char* stage = "p";

    void fail(const std::string& m) { if (err.empty()) err = m; }
    void line(const std::string& s) { body += std::string(indent * 4, ' ') + s + "\n"; }

    Operand operand() {
        Operand o;
        if (p >= n) { fail("truncated operand"); return o; }
        uint32_t tok = t[p++];
        int nc = tok & 3;
        o.ncomp = nc == 0 ? 0 : nc == 1 ? 1 : 4;
        if (nc == 2) {
            o.sel = (tok >> 2) & 3;
            if (o.sel == 0) o.mask = (tok >> 4) & 0xF;
            else if (o.sel == 1) for (int k = 0; k < 4; ++k) o.swz[k] = (tok >> (4 + 2 * k)) & 3;
            else { int c = (tok >> 4) & 3; for (int k = 0; k < 4; ++k) o.swz[k] = (uint8_t)c; }
        } else if (nc == 1) {
            for (int k = 0; k < 4; ++k) o.swz[k] = 0;
            o.mask = 1;
        }
        o.type = (tok >> 12) & 0xFF;
        o.dims = (tok >> 20) & 3;
        uint32_t rep[3] = {(tok >> 22) & 7, (tok >> 25) & 7, (tok >> 28) & 7};
        bool ext = tok >> 31;
        while (ext && p < n) {
            uint32_t e = t[p++];
            if ((e & 0x3F) == 1) o.mod = (e >> 6) & 0xFF;
            ext = e >> 31;
        }
        if (o.type == 4) {   // immediate32
            for (int k = 0; k < o.ncomp; ++k) o.imm[k] = t[p++];
            if (o.ncomp == 1) for (int k = 1; k < 4; ++k) o.imm[k] = o.imm[0];
            return o;
        }
        if (o.type == 5) { fail("64-bit immediates"); p += o.ncomp * 2; return o; }
        for (int d = 0; d < o.dims; ++d) {
            switch (rep[d]) {
            case 0: o.idx[d] = t[p++]; break;
            case 2: { Operand r = operand(); o.rel[d] = src_n(r, 1, I); break; }
            case 3: { o.idx[d] = t[p++]; Operand r = operand(); o.rel[d] = src_n(r, 1, I); break; }
            default: fail("64-bit operand index"); break;
            }
        }
        return o;
    }

    std::string index(const Operand& o, int d) {
        if (o.rel[d].empty()) return std::to_string(o.idx[d]);
        if (o.idx[d] == 0) return "(" + o.rel[d] + ")";
        return "(" + o.rel[d] + " + " + std::to_string(o.idx[d]) + ")";
    }

    // raw register expression and its natural type
    std::string reg(const Operand& o, Ty& nat) {
        switch (o.type) {
        case 0: nat = I; return "r" + std::to_string(o.idx[0]);
        case 1: nat = F; return "v" + std::to_string(o.idx[0]);
        case 2: nat = F; return "o" + std::to_string(o.idx[0]);
        case 3: nat = I; return "x" + std::to_string(o.idx[0]) + "[" + index(o, 1) + "]";
        case 8: {
            nat = F;
            uint32_t slot = o.idx[0];
            if (slot < 16 && o.rel[1].empty() && cb_size[slot] < o.idx[1] + 1) cb_size[slot] = o.idx[1] + 1;
            return std::string(stage) + "_cb" + std::to_string(slot) + "[" + index(o, 1) + "]";
        }
        case 9: nat = I; return "icb[" + index(o, 0) + "]";
        case 12: nat = F; uses_depth_out = true; return "k_depth";
        default: fail("operand type " + std::to_string(o.type)); nat = F; return "0";
        }
    }

    // comps: which source components to read, n of them
    std::string read(const Operand& o, const uint8_t* comps, int n, Ty want) {
        std::string e;
        if (o.type == 4) {
            if (n == 1) e = want == F ? fmt_float(o.imm[comps[0]]) : fmt_int(o.imm[comps[0]]);
            else {
                e = vtype(want, n) + "(";
                for (int k = 0; k < n; ++k) e += (k ? ", " : "") + (want == F ? fmt_float(o.imm[comps[k]]) : fmt_int(o.imm[comps[k]]));
                e += ")";
            }
        } else {
            Ty nat;
            std::string r = reg(o, nat);
            std::string sw = ".";
            for (int k = 0; k < n; ++k) sw += C[comps[k]];
            e = r + sw;
            if (nat != want) e = (want == F ? "intBitsToFloat(" : "floatBitsToInt(") + e + ")";
        }
        if (o.mod & 2) e = "abs(" + e + ")";
        if (o.mod & 1) e = "(-" + e + ")";
        return e;
    }
    // source read for a destination mask: component k of the mask takes swizzle[k]
    std::string src(const Operand& o, uint8_t dmask, Ty want) {
        uint8_t comps[4];
        int n = 0;
        for (int k = 0; k < 4; ++k) if (dmask & (1 << k)) comps[n++] = o.swz[k];
        if (!n) { comps[0] = o.swz[0]; n = 1; }
        return read(o, comps, n, want);
    }
    // first n swizzled components
    std::string src_n(const Operand& o, int n, Ty want) { return read(o, o.swz, n, want); }

    std::string mask_str(uint8_t m) {
        std::string s = ".";
        for (int k = 0; k < 4; ++k) if (m & (1 << k)) s += C[k];
        return s;
    }
    void write(const Operand& d, Ty ty, std::string e, bool sat) {
        if (d.type == 13) return;   // null
        if (sat && ty == F) {
            int n = popcount4(d.mask);
            e = "clamp(" + e + ", " + vtype(F, n) + "(0.0), " + vtype(F, n) + "(1.0))";
        }
        Ty nat;
        std::string r = reg(d, nat);
        if (d.type == 12) { line(r + " = " + (ty == F ? e : "intBitsToFloat(" + e + ")") + ";"); return; }
        if (nat != ty) e = (nat == F ? "intBitsToFloat(" : "floatBitsToInt(") + e + ")";
        line(r + mask_str(d.mask) + " = " + e + ";");
    }
    // component k of an expression with n components
    static std::string comp(const std::string& e, int n, int k) { return n == 1 ? e : "(" + e + ")." + C[k]; }

    bool translate_body() {
        while (p < n && err.empty()) {
            uint32_t tok = t[p];
            uint32_t op = tok & 0x7FF;
            size_t len = (tok >> 24) & 0x7F;
            if (op == 53) {   // customdata
                uint32_t cls = tok >> 11;
                len = t[p + 1];
                if (cls == 3) icb.assign(t + p + 2, t + p + len);
                p += len;
                continue;
            }
            if (!len) { fail("zero-length instruction"); break; }
            size_t next = p + len;
            ++p;
            bool ext = tok >> 31;
            aoff[0] = aoff[1] = aoff[2] = 0;
            while (ext && p < n) {
                uint32_t e = t[p++];
                if ((e & 0x3F) == 1)   // sample controls: the immediate texel offset (aoffimmi), 4-bit signed per axis
                    for (int k = 0; k < 3; ++k) aoff[k] = (int)((e >> (9 + 4 * k)) & 0xF) << 28 >> 28;
                ext = e >> 31;
            }
            bool sat = tok & (1 << 13);
            bool nz = tok & (1 << 18);
            instr(op, tok, sat, nz);
            p = next;
        }
        return err.empty();
    }

    void un(Ty ty, const char* f, bool sat) {
        Operand d = operand(), a = operand();
        int n = popcount4(d.mask);
        write(d, ty, std::string(f) + "(" + src(a, d.mask, ty) + ")", sat);
        (void)n;
    }
    void bin(Ty ty, const char* opr, bool sat, bool fn = false) {
        Operand d = operand(), a = operand(), b = operand();
        std::string x = src(a, d.mask, ty), y = src(b, d.mask, ty);
        write(d, ty, fn ? std::string(opr) + "(" + x + ", " + y + ")" : "(" + x + " " + opr + " " + y + ")", sat);
    }
    void cmp(Ty ty, const char* vf, const char* sop) {
        Operand d = operand(), a = operand(), b = operand();
        int nn = popcount4(d.mask);
        std::string x = src(a, d.mask, ty), y = src(b, d.mask, ty);
        std::string e = nn == 1 ? "(-int(" + x + " " + sop + " " + y + "))"
                                : "(-" + vtype(I, nn) + "(" + vf + "(" + x + ", " + y + ")))";
        write(d, I, e, false);
    }
    void ucmp(const char* vf, const char* sop) {
        Operand d = operand(), a = operand(), b = operand();
        int nn = popcount4(d.mask);
        std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
        std::string x = ut + "(" + src(a, d.mask, I) + ")", y = ut + "(" + src(b, d.mask, I) + ")";
        std::string e = nn == 1 ? "(-int(" + x + " " + sop + " " + y + "))"
                                : "(-" + vtype(I, nn) + "(" + vf + "(" + x + ", " + y + ")))";
        write(d, I, e, false);
    }
    void dot(int k, bool sat) {
        Operand d = operand(), a = operand(), b = operand();
        int nn = popcount4(d.mask);
        std::string e = "dot(" + src_n(a, k, F) + ", " + src_n(b, k, F) + ")";
        if (nn > 1) e = vtype(F, nn) + "(" + e + ")";
        write(d, F, e, sat);
    }
    std::string test(bool nz) {
        Operand c = operand();
        return "(" + src_n(c, 1, I) + (nz ? " != 0)" : " == 0)");
    }
    int aoff[3] = {0, 0, 0};   // the current instruction's immediate texel offset
    void sample(uint32_t op, bool sat) {
        Operand d = operand(), coord = operand(), res = operand(), smp = operand();
        int ti = (int)res.idx[0], si = (int)smp.idx[0];
        pairs.insert({ti, si});
        std::string tex = std::string(stage) + "_t" + std::to_string(ti) + "_s" + std::to_string(si);
        int dim = res_dim.count(ti) ? res_dim[ti] : 3;
        int cn = dim == 5 || dim == 6 || dim == 8 || dim == 10 ? 3 : 2;   // 2D, 3D, cube
        std::string uv = dim == 10 ? "k_cube(" + src_n(coord, 4, F) + ")" : src_n(coord, cn, F);
        // an immediate offset (D3D's aoffimmi; DMC4 fetches the rows of its skinning matrices this way): the Offset
        // forms. Cube maps take no offset, in D3D as in GLSL.
        std::string off;
        if ((aoff[0] || aoff[1] || aoff[2]) && dim != 6 && dim != 10)
            off = dim == 5 ? ", ivec3(" + std::to_string(aoff[0]) + ", " + std::to_string(aoff[1]) + ", " + std::to_string(aoff[2]) + ")"
                          : ", ivec2(" + std::to_string(aoff[0]) + ", " + std::to_string(aoff[1]) + ")";
        std::string fn_suffix = off.empty() ? "" : "Offset";
        std::string e;
        if (op == 69) e = "texture" + fn_suffix + "(" + tex + ", " + uv + off + ")";
        else if (op == 72) { Operand l = operand(); e = "textureLod" + fn_suffix + "(" + tex + ", " + uv + ", " + src_n(l, 1, F) + off + ")"; }
        else if (op == 74) { Operand b = operand(); e = "texture" + fn_suffix + "(" + tex + ", " + uv + off + ", " + src_n(b, 1, F) + ")"; }
        else if (op == 73) {
            Operand dx = operand(), dy = operand();
            if (dim == 8 || dim == 10) cn = 2;
            e = "textureGrad" + fn_suffix + "(" + tex + ", " + uv + ", " + src_n(dx, cn, F) + ", " + src_n(dy, cn, F) + off + ")";
        }
        // the resource's swizzle picks the components of the fetched value
        std::string sw = ".";
        for (int k = 0; k < 4; ++k) if (d.mask & (1 << k)) sw += C[res.swz[k]];
        write(d, F, e + sw, sat);
    }

    void instr(uint32_t op, uint32_t tok, bool sat, bool nz) {
        switch (op) {
        // ---- declarations
        case 106: break;   // dcl_globalFlags
        case 104: temps = (int)t[p]; break;
        case 105: { uint32_t r = t[p], sz = t[p + 1]; indexable[(int)r] = (int)sz; break; }
        case 89: {
            Operand o = operand();
            if (o.idx[0] < 16 && cb_size[o.idx[0]] < o.idx[1]) cb_size[o.idx[0]] = o.idx[1];
            break;
        }
        case 90: break;    // dcl_sampler
        case 88: { int dim = (tok >> 11) & 0x1F; Operand o = operand(); res_dim[(int)o.idx[0]] = dim; break; }
        case 95: case 96: case 97: case 98: case 99: case 100: {
            Operand o = operand();
            if (o.type == 1) in_regs.insert((int)o.idx[0]);
            break;
        }
        case 101: case 102: case 103: break;
        // ---- float arithmetic
        case 0: bin(F, "+", sat); break;
        case 56: bin(F, "*", sat); break;
        case 14: bin(F, "/", sat); break;
        case 51: bin(F, "min", sat, true); break;
        case 52: bin(F, "max", sat, true); break;
        case 50: {
            Operand d = operand(), a = operand(), b = operand(), c = operand();
            write(d, F, "(" + src(a, d.mask, F) + " * " + src(b, d.mask, F) + " + " + src(c, d.mask, F) + ")", sat);
            break;
        }
        case 15: dot(2, sat); break;
        case 16: dot(3, sat); break;
        case 17: dot(4, sat); break;
        case 26: un(F, "fract", sat); break;
        case 75: un(F, "sqrt", sat); break;
        case 68: un(F, "inversesqrt", sat); break;
        case 25: un(F, "exp2", sat); break;
        case 47: un(F, "log2", sat); break;
        case 64: un(F, "roundEven", sat); break;
        case 65: un(F, "floor", sat); break;
        case 66: un(F, "ceil", sat); break;
        case 67: un(F, "trunc", sat); break;
        case 11: un(F, "dFdx", sat); break;
        case 12: un(F, "-dFdy", sat); break;   // screen y runs the other way in GL ("(-dFdy)(x)" isn't GLSL)
        case 77: {
            Operand ds = operand(), dc = operand(), a = operand();
            if (ds.type != 13) write(ds, F, "sin(" + src(a, ds.mask, F) + ")", sat);
            if (dc.type != 13) write(dc, F, "cos(" + src(a, dc.mask, F) + ")", sat);
            break;
        }
        case 54: {   // mov keeps bits unless a modifier or saturate makes it a float operation
            Operand d = operand(), a = operand();
            Ty ty = (sat || a.mod) ? F : I;
            if (d.type == 2 || d.type == 12) ty = F;
            write(d, ty, src(a, d.mask, ty), sat);
            break;
        }
        case 55: {   // movc
            Operand d = operand(), c = operand(), a = operand(), b = operand();
            int nn = popcount4(d.mask);
            // the values move untyped, but a negate, abs or saturate modifier makes it a float operation
            Ty vt = (sat || a.mod || b.mod) ? F : I;
            std::string cc = src(c, d.mask, I), x = src(a, d.mask, vt), y = src(b, d.mask, vt);
            std::string e;
            if (nn == 1) e = "(" + cc + " != 0 ? " + x + " : " + y + ")";
            else {
                e = vtype(vt, nn) + "(";
                for (int k = 0; k < nn; ++k)
                    e += (k ? ", " : "") + comp(cc, nn, k) + " != 0 ? " + comp(x, nn, k) + " : " + comp(y, nn, k);
                e += ")";
            }
            write(d, vt, e, sat);
            break;
        }
        // ---- comparisons
        case 24: cmp(F, "equal", "=="); break;
        case 57: cmp(F, "notEqual", "!="); break;
        case 49: cmp(F, "lessThan", "<"); break;
        case 29: cmp(F, "greaterThanEqual", ">="); break;
        case 32: cmp(I, "equal", "=="); break;
        case 39: cmp(I, "notEqual", "!="); break;
        case 34: cmp(I, "lessThan", "<"); break;
        case 33: cmp(I, "greaterThanEqual", ">="); break;
        case 79: ucmp("lessThan", "<"); break;
        case 80: ucmp("greaterThanEqual", ">="); break;
        // ---- integer
        case 30: bin(I, "+", false); break;
        case 1: bin(I, "&", false); break;
        case 60: bin(I, "|", false); break;
        case 87: bin(I, "^", false); break;
        case 36: bin(I, "max", false, true); break;
        case 37: bin(I, "min", false, true); break;
        case 59: un(I, "~", false); break;
        case 40: un(I, "-", false); break;
        case 35: {
            Operand d = operand(), a = operand(), b = operand(), c = operand();
            write(d, I, "(" + src(a, d.mask, I) + " * " + src(b, d.mask, I) + " + " + src(c, d.mask, I) + ")", false);
            break;
        }
        case 38: case 81: {   // imul/umul: only the low half is supported
            Operand hi = operand(), d = operand(), a = operand(), b = operand();
            if (hi.type != 13) fail("imul high result");
            write(d, I, "(" + src(a, d.mask, I) + " * " + src(b, d.mask, I) + ")", false);
            break;
        }
        case 41: case 42: case 85: {
            Operand d = operand(), a = operand(), b = operand();
            int nn = popcount4(d.mask);
            std::string x = src(a, d.mask, I), y = "(" + src(b, d.mask, I) + " & " + (nn == 1 ? "31" : vtype(I, nn) + "(31)") + ")";
            std::string e;
            if (op == 41) e = "(" + x + " << " + y + ")";
            else if (op == 42) e = "(" + x + " >> " + y + ")";
            else {
                std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
                e = vtype(I, nn) + "(" + ut + "(" + x + ") >> " + ut + "(" + y + "))";
            }
            write(d, I, e, false);
            break;
        }
        case 43: { Operand d = operand(), a = operand(); write(d, F, vtype(F, popcount4(d.mask)) + "(" + src(a, d.mask, I) + ")", sat); break; }
        case 86: {
            Operand d = operand(), a = operand();
            int nn = popcount4(d.mask);
            write(d, F, vtype(F, nn) + "(" + (nn == 1 ? std::string("uint") : "uvec" + std::to_string(nn)) + "(" + src(a, d.mask, I) + "))", sat);
            break;
        }
        case 27: { Operand d = operand(), a = operand(); write(d, I, vtype(I, popcount4(d.mask)) + "(" + src(a, d.mask, F) + ")", false); break; }
        case 28: {
            Operand d = operand(), a = operand();
            int nn = popcount4(d.mask);
            write(d, I, vtype(I, nn) + "(" + (nn == 1 ? std::string("uint") : "uvec" + std::to_string(nn)) + "(" + src(a, d.mask, F) + "))", false);
            break;
        }
        // ---- textures
        case 45: {   // ld: texelFetch
            Operand d = operand(), coord = operand(), res = operand();
            int ti = (int)res.idx[0];
            pairs.insert({ti, 0});
            std::string tex = std::string(stage) + "_t" + std::to_string(ti) + "_s0";
            int dim = res_dim.count(ti) ? res_dim[ti] : 3;
            std::string e = dim == 1
                ? "k_buffer(" + tex + ", " + src_n(coord, 1, I) + ")"
                : dim == 5 || dim == 8
                ? "texelFetch(" + tex + ", " + src_n(coord, 3, I) + ", " + src(coord, 8, I) + ")"
                : "texelFetch(" + tex + ", " + src_n(coord, 2, I) + ", " + src(coord, 4, I) + ")";
            std::string sw = ".";
            for (int k = 0; k < 4; ++k) if (d.mask & (1 << k)) sw += C[res.swz[k]];
            write(d, F, e + sw, sat);
            break;
        }
        case 69: case 72: case 73: case 74: sample(op, sat); break;
        case 70: case 71: {   // sample_c / sample_c_lz
            Operand d = operand(), coord = operand(), res = operand(), smp = operand(), ref = operand();
            int ti = (int)res.idx[0], si = (int)smp.idx[0];
            pairs.insert({ti, si});
            std::string tex = std::string(stage) + "_t" + std::to_string(ti) + "_s" + std::to_string(si);
            int dim = res_dim.count(ti) ? res_dim[ti] : 3;
            int cn = dim == 5 || dim == 6 || dim == 8 || dim == 10 ? 3 : 2;
            std::string uv = dim == 10 ? "k_cube(" + src_n(coord, 4, F) + ")" : src_n(coord, cn, F);
            std::string s = (op == 71 ? "textureLod(" : "texture(") + tex + ", " + uv + (op == 71 ? ", 0.0)" : ")");
            std::string cmp = "float(" + s + ".x <= " + src_n(ref, 1, F) + ")";
            int nn = popcount4(d.mask);
            write(d, F, nn == 1 ? cmp : vtype(F, nn) + "(" + cmp + ")", sat);
            break;
        }
        case 109: {   // gather4 (approximated with texture sample on GLES 3.0)
            Operand d = operand(), coord = operand(), res = operand(), smp = operand();
            int ti = (int)res.idx[0], si = (int)smp.idx[0];
            pairs.insert({ti, si});
            std::string tex = std::string(stage) + "_t" + std::to_string(ti) + "_s" + std::to_string(si);
            int dim = res_dim.count(ti) ? res_dim[ti] : 3;
            int cn = dim == 5 || dim == 6 || dim == 8 || dim == 10 ? 3 : 2;
            std::string s = "texture(" + tex + ", " + src_n(coord, cn, F) + ")";
            std::string sw = ".";
            for (int k = 0; k < 4; ++k) if (d.mask & (1 << k)) sw += C[res.swz[k]];
            write(d, F, s + sw, sat);
            break;
        }
        // ---- SM5 extras
        case 78: {   // udiv
            Operand dq = operand(), dr = operand(), a = operand(), b = operand();
            if (dq.type != 13) {
                int nn = popcount4(dq.mask);
                std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
                write(dq, I, vtype(I, nn) + "(" + ut + "(" + src(a, dq.mask, I) + ") / max(" + ut + "(" + src(b, dq.mask, I) + "), " + ut + "(1u)))", false);
            }
            if (dr.type != 13) {
                int nn = popcount4(dr.mask);
                std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
                write(dr, I, vtype(I, nn) + "(" + ut + "(" + src(a, dr.mask, I) + ") % max(" + ut + "(" + src(b, dr.mask, I) + "), " + ut + "(1u)))", false);
            }
            break;
        }
        case 82: {   // umad
            Operand d = operand(), a = operand(), b = operand(), c = operand();
            write(d, I, "(" + src(a, d.mask, I) + " * " + src(b, d.mask, I) + " + " + src(c, d.mask, I) + ")", false);
            break;
        }
        case 83: case 84: {   // umax / umin
            Operand d = operand(), a = operand(), b = operand();
            int nn = popcount4(d.mask);
            std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
            write(d, I, vtype(I, nn) + "(" + (op == 83 ? "max(" : "min(") + ut + "(" + src(a, d.mask, I) + "), " + ut + "(" + src(b, d.mask, I) + ")))", false);
            break;
        }
        case 122: case 123: un(F, "dFdx", sat); break;
        case 124: case 125: un(F, "-dFdy", sat); break;
        case 129: {   // rcp
            Operand d = operand(), a = operand();
            write(d, F, "(1.0 / " + src(a, d.mask, F) + ")", sat);
            break;
        }
        case 130: case 131: {   // f32tof16 / f16tof32, one half in each low word
            Operand d = operand(), a = operand();
            bool pack = op == 130;
            int nn = popcount4(d.mask);
            std::string x = src(a, d.mask, pack ? F : I);
            std::string result = vtype(pack ? I : F, nn) + "(";
            for (int k = 0; k < nn; ++k) {
                if (k) result += ", ";
                auto lane = comp(x, nn, k);
                result += pack ? "int(packHalf2x16(vec2(" + lane + ", 0.0)))"
                               : "unpackHalf2x16(uint(" + lane + ")).x";
            }
            write(d, pack ? I : F, result + ")", !pack && sat);
            break;
        }
        case 138: {   // ubfe
            Operand d = operand(), w = operand(), off = operand(), val = operand();
            int nn = popcount4(d.mask);
            std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
            std::string wu = "(" + ut + "(" + src(w, d.mask, I) + ") & " + ut + "(31u))";
            std::string ou = "(" + ut + "(" + src(off, d.mask, I) + ") & " + ut + "(31u))";
            std::string vu = ut + "(" + src(val, d.mask, I) + ")";
            write(d, I, vtype(I, nn) + "((" + vu + " >> " + ou + ") & ((" + ut + "(1u) << " + wu + ") - " + ut + "(1u)))", false);
            break;
        }
        case 140: {   // bfi
            Operand d = operand(), w = operand(), off = operand(), ins = operand(), base = operand();
            int nn = popcount4(d.mask);
            std::string ut = nn == 1 ? "uint" : "uvec" + std::to_string(nn);
            std::string wu = "(" + ut + "(" + src(w, d.mask, I) + ") & " + ut + "(31u))";
            std::string ou = "(" + ut + "(" + src(off, d.mask, I) + ") & " + ut + "(31u))";
            std::string m = "(((" + ut + "(1u) << " + wu + ") - " + ut + "(1u)) << " + ou + ")";
            std::string iu = ut + "(" + src(ins, d.mask, I) + ")";
            std::string bu = ut + "(" + src(base, d.mask, I) + ")";
            write(d, I, vtype(I, nn) + "(((" + iu + " << " + ou + ") & " + m + ") | (" + bu + " & ~" + m + "))", false);
            break;
        }
        case 141: {   // bfrev
            Operand d = operand(), a = operand();
            write(d, I, src(a, d.mask, I), false);
            break;
        }
        case 161: break;
        case 162: {   // dcl_resource_structured
            Operand res = operand();
            if (p >= n || !t[p] || t[p] % 4) { fail("invalid structured buffer stride"); break; }
            structured_stride[res.idx[0]] = t[p++] / 4;
            res_dim[res.idx[0]] = 12;
            break;
        }
        case 167: {   // ld_structured: byte offset within a record, then resource swizzle
            Operand d = operand(), index = operand(), offset = operand(), res = operand();
            int ti = (int)res.idx[0];
            if (!structured_stride.count(ti)) { fail("missing structured buffer declaration"); break; }
            pairs.insert({ti, 0});
            std::string tex = std::string(stage) + "_t" + std::to_string(ti) + "_s0";
            std::string base = "(" + src_n(index, 1, I) + " * " + std::to_string(structured_stride[ti])
                             + " + (" + src_n(offset, 1, I) + " >> 2))";
            std::string values;
            for (int k = 0; k < 4; ++k) if (d.mask & (1 << k)) {
                if (!values.empty()) values += ", ";
                values += "k_word(" + tex + ", " + base + " + " + std::to_string(res.swz[k]) + ")";
            }
            int count = popcount4(d.mask);
            write(d, F, count == 1 ? values : vtype(F, count) + "(" + values + ")", false);
            break;
        }
        // ---- flow control
        case 13: line("if " + test(nz) + " discard;"); break;
        case 31: line("if " + test(nz) + " {"); ++indent; break;
        case 18: --indent; line("} else {"); ++indent; break;
        case 21: --indent; line("}"); break;
        case 76: line("switch (" + src_n(operand(), 1, I) + ") {"); ++indent; break;
        case 6: line("case " + src_n(operand(), 1, I) + ":"); break;
        case 10: line("default:"); break;
        case 23: --indent; line("}"); break;
        case 48: line("while (true) {"); ++indent; break;
        case 22: --indent; line("}"); break;
        case 2: line("break;"); break;
        case 3: line("if " + test(nz) + " break;"); break;
        case 7: line("continue;"); break;
        case 8: line("if " + test(nz) + " continue;"); break;
        case 62: line("{ k_out(); return; }"); break;
        case 63: line("if " + test(nz) + " { k_out(); return; }"); break;
        case 58: break;    // nop
        default: fail("opcode " + std::to_string(op)); break;
        }
    }
};

struct Chunk { const uint8_t* data; uint32_t size; };

bool chunk(const uint8_t* blob, size_t size, const char* fourcc, Chunk& out) {
    if (size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return false;
    uint32_t count;
    std::memcpy(&count, blob + 28, 4);
    for (uint32_t i = 0; i < count && 32 + 4 * i + 4 <= size; ++i) {
        uint32_t off;
        std::memcpy(&off, blob + 32 + 4 * i, 4);
        if (off + 8 > size) continue;
        uint32_t len;
        std::memcpy(&len, blob + off + 4, 4);
        if (std::memcmp(blob + off, fourcc, 4) == 0 && off + 8 + len <= size) { out = {blob + off + 8, len}; return true; }
    }
    return false;
}

void signature(const Chunk& c, std::vector<DxbcSigElem>& out) {
    uint32_t count;
    std::memcpy(&count, c.data, 4);
    for (uint32_t i = 0; i < count && 8 + 24 * (i + 1) <= c.size; ++i) {
        const uint8_t* e = c.data + 8 + 24 * i;
        uint32_t name_off, w[4];
        std::memcpy(&name_off, e, 4);
        std::memcpy(w, e + 4, 16);
        DxbcSigElem s;
        for (size_t k = name_off; k < c.size && c.data[k]; ++k) s.name += (char)std::toupper(c.data[k]);
        s.index = w[0];
        s.sysval = w[1];
        s.ctype = w[2];
        s.reg = w[3];
        s.mask = e[20];
        out.push_back(s);
    }
}

} // namespace

std::string dxbc_varying(const DxbcSigElem& e) {
    std::string s = "k_";
    for (char ch : e.name) s += (char)std::tolower((unsigned char)ch);
    return s + std::to_string(e.index);
}

bool dxbc_translate(const uint8_t* blob, size_t size, DxbcShader& out, uint32_t bgra_inputs) {
    Chunk code, isg, osg;
    if (!chunk(blob, size, "SHDR", code) && !chunk(blob, size, "SHEX", code)) { out.error = "no shader code"; return false; }
    if (chunk(blob, size, "ISGN", isg)) signature(isg, out.inputs);
    if (chunk(blob, size, "OSGN", osg)) signature(osg, out.outputs);
    Translator tr;
    tr.t = (const uint32_t*)code.data;
    tr.n = code.size / 4;
    uint32_t ver = tr.t[0];
    out.vertex = (ver >> 16) == 1;
    if ((ver >> 16) > 1) { out.error = "only vertex and pixel shaders are supported"; return false; }
    tr.vs = out.vertex;
    tr.stage = out.vertex ? "v" : "p";
    tr.bgra = bgra_inputs;
    tr.n = std::min<size_t>(tr.n, tr.t[1]);
    tr.p = 2;
    if (!tr.translate_body()) { out.error = tr.err; return false; }

    std::string s = "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\nprecision highp sampler3D;\nprecision highp samplerCube;\n";
    for (int k = 0; k < 16; ++k) {
        out.cb_size[k] = tr.cb_size[k];
        if (tr.cb_size[k]) s += "uniform vec4 " + std::string(tr.stage) + "_cb" + std::to_string(k) + "[" + std::to_string(tr.cb_size[k]) + "];\n";
    }
    bool typed = false, structured = false, cube_array = false;
    // GLES gives a shader stage 16 samplers (Adreno) and one is needed per (texture, sampler) pair. Unreal's shaders
    // can use more: then a texture read through several samplers keeps only the first one's filtering, and if
    // that still leaves too many, the last ones read another texture of the same kind (wrong, but the object is
    // drawn rather than the whole draw being dropped).
    const size_t kMaxSamplers = 16;
    auto type_of = [&](int ti) {
        int dim = tr.res_dim.count(ti) ? tr.res_dim[ti] : 3;
        return std::string(dim == 8 || dim == 10 ? "highp sampler2DArray" :
                           dim == 12 ? "highp usampler2D" : dim == 5 ? "sampler3D" : dim == 6 ? "samplerCube" : "sampler2D");
    };
    std::map<int, std::string> first_of_texture;   // texture -> the GLSL sampler it keeps when merged
    std::map<std::string, std::string> last_of_type;
    bool merge = tr.pairs.size() > kMaxSamplers;
    std::string aliases;
    for (auto& [ti, si] : tr.pairs) {
        int dim = tr.res_dim.count(ti) ? tr.res_dim[ti] : 3;
        cube_array |= dim == 10;
        typed |= dim == 1;
        structured |= dim == 12;
        std::string st = type_of(ti);
        std::string name = std::string(tr.stage) + "_t" + std::to_string(ti) + "_s" + std::to_string(si);
        if (merge && first_of_texture.count(ti)) { aliases += "#define " + name + " " + first_of_texture[ti] + "\n"; continue; }
        if (out.tex_samplers.size() >= kMaxSamplers && last_of_type.count(st)) {
            aliases += "#define " + name + " " + last_of_type[st] + "\n";
            if (!first_of_texture.count(ti)) first_of_texture[ti] = last_of_type[st];
            out.warning += "texture t" + std::to_string(ti) + " shares a sampler (too many); ";
            continue;
        }
        s += "uniform " + st + " " + name + ";\n";
        first_of_texture.emplace(ti, name);
        last_of_type[st] = name;
        out.tex_samplers.push_back({ti, si});
        out.tex_dims.push_back(dim);
    }
    s += aliases;
    // GLES 3.0 has no samplerCubeArray. Project onto the corresponding D3D face.
    if (cube_array) s += R"(
vec3 k_cube(vec4 d) {
    vec3 a = abs(d.xyz);
    float face;
    vec2 uv;
    if (a.x >= max(a.y, a.z)) {
        face = d.x >= 0.0 ? 0.0 : 1.0;
        uv = vec2(d.x >= 0.0 ? -d.z : d.z, -d.y) / max(a.x, 1e-20);
    } else if (a.y >= a.z) {
        face = d.y >= 0.0 ? 2.0 : 3.0;
        uv = vec2(d.x, d.y >= 0.0 ? d.z : -d.z) / a.y;
    } else {
        face = d.z >= 0.0 ? 4.0 : 5.0;
        uv = vec2(d.z >= 0.0 ? d.x : -d.x, -d.y) / a.z;
    }
    return vec3(uv * 0.5 + 0.5, round(d.w) * 6.0 + face);
}
)";
    if (typed) s += R"(
vec4 k_buffer(highp sampler2D b, int i) {
    int w = max(1, textureSize(b, 0).x);
    return texelFetch(b, ivec2(i % w, i / w), 0);
}
)";
    if (structured) s += R"(
float k_word(highp usampler2D b, int i) {
    int w = max(1, textureSize(b, 0).x);
    return uintBitsToFloat(texelFetch(b, ivec2(i % w, i / w), 0).r);
}
)";
    if (!tr.icb.empty()) {
        size_t cnt = tr.icb.size() / 4;
        s += "const ivec4 icb[" + std::to_string(cnt) + "] = ivec4[](";
        for (size_t k = 0; k < cnt; ++k) {
            s += k ? ", " : "";
            s += "ivec4(" + fmt_int(tr.icb[4 * k]) + ", " + fmt_int(tr.icb[4 * k + 1]) + ", " + fmt_int(tr.icb[4 * k + 2]) + ", " + fmt_int(tr.icb[4 * k + 3]) + ")";
        }
        s += ");\n";
    }

    std::string pre, outfn = "void k_out() {\n";
    int max_out = -1;
    for (auto& e : out.outputs) if (e.reg != 0xFFFFFFFFu) max_out = std::max<int>(max_out, (int)e.reg);
    if (out.vertex) {
        for (int r : tr.in_regs) {
            // integer inputs (uint/sint in the signature) arrive as integers (the runtime feeds those formats with
            // glVertexAttribIPointer) and keep their bits, as the translated code reads registers as raw bits
            uint32_t ct = 3;
            for (auto& e : out.inputs) if ((int)e.reg == r && e.sysval == 0) ct = e.ctype;
            std::string R = std::to_string(r);
            if (ct == 1) {
                s += "layout(location = " + R + ") in uvec4 k_in" + R + ";\n";
                pre += "    vec4 v" + R + " = uintBitsToFloat(k_in" + R + ");\n";
            } else if (ct == 2) {
                s += "layout(location = " + R + ") in ivec4 k_in" + R + ";\n";
                pre += "    vec4 v" + R + " = intBitsToFloat(k_in" + R + ");\n";
            } else {
                s += "layout(location = " + R + ") in vec4 k_in" + R + ";\n";
                pre += "    vec4 v" + R + " = k_in" + R + (bgra_inputs >> r & 1 ? ".zyxw" : "") + ";\n";
            }
        }
        for (int r = 0; r <= max_out; ++r) s += "vec4 o" + std::to_string(r) + " = vec4(0.0);\n";
        for (auto& e : out.outputs) {
            std::string o = "o" + std::to_string(e.reg);
            if (e.sysval == 1) {
                outfn += "    gl_Position = vec4(" + o + ".x, -" + o + ".y, " + o + ".z * 2.0 - " + o + ".w, " + o + ".w);\n";
                continue;
            }
            int cnt = popcount4(e.mask);
            if (!cnt) continue;
            s += "out " + vtype(F, cnt) + " " + dxbc_varying(e) + ";\n";
            outfn += "    " + dxbc_varying(e) + " = " + o + tr.mask_str(e.mask) + ";\n";
        }
    } else {
        int max_in = -1;
        for (auto& e : out.inputs) max_in = std::max<int>(max_in, (int)e.reg);
        for (int r : tr.in_regs) max_in = std::max(max_in, r);
        for (int r = 0; r <= max_in; ++r) pre += "    vec4 v" + std::to_string(r) + " = vec4(0.0);\n";
        for (auto& e : out.inputs) {
            std::string v = "v" + std::to_string(e.reg);
            if (e.sysval == 1) { pre += "    " + v + " = gl_FragCoord;\n"; continue; }
            // SV_RenderTargetArrayIndex: the slice being drawn, set by the runtime when it draws a geometry shader's
            // layers one slice at a time (0 otherwise)
            if (e.sysval == 4) {
                if (s.find("uniform int k_layer;") == std::string::npos) s += "uniform int k_layer;\n";
                pre += "    " + v + ".x = intBitsToFloat(k_layer);\n";
                continue;
            }
            if (e.sysval == 9) { pre += "    " + v + ".x = intBitsToFloat(gl_FrontFacing ? -1 : 0);\n"; continue; }
            int cnt = popcount4(e.mask);
            if (!cnt) continue;
            s += "in " + vtype(F, cnt) + " " + dxbc_varying(e) + ";\n";
            pre += "    " + v + tr.mask_str(e.mask) + " = " + dxbc_varying(e) + ";\n";
        }
        for (auto& e : out.outputs) {
            if (e.reg == 0xFFFFFFFFu) continue;
            s += "layout(location = " + std::to_string(e.reg) + ") out vec4 o" + std::to_string(e.reg) + ";\n";
        }
        if (tr.uses_depth_out) { s += "float k_depth = 0.0;\n"; outfn += "    gl_FragDepth = k_depth;\n"; }
    }
    outfn += "}\n";
    s += outfn;
    s += "void main() {\n" + pre;
    for (int r = 0; r < tr.temps; ++r) s += "    ivec4 r" + std::to_string(r) + " = ivec4(0);\n";
    for (auto& [x, sz] : tr.indexable) s += "    ivec4 x" + std::to_string(x) + "[" + std::to_string(sz) + "];\n";
    s += tr.body;
    s += "    k_out();\n}\n";
    out.glsl = s;
    return true;
}

} // namespace k64
