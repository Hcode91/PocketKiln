// PocketKiln runtime - Direct3D 9 shader bytecode -> GLSL ES 3.00 translator.
// SPDX-License-Identifier: MIT
//
// Conventions (must match rt_d3d9.cpp):
//   uniform vec4 c[256]; uniform ivec4 ci[16]; uniform bool cb[16];
//   VS attribute for input register vN is at location N.
//   VS outputs / PS inputs are linked by semantic through varying_name().
//   uniform vec4 k_posfix: xy = half-pixel offset (in clip units), z = y flip sign.
#include "rt_d3d9_shader.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace krt {

namespace {

enum RegType {
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_RASTOUT = 4, R_ATTROUT = 5, R_OUTPUT = 6, R_CONSTINT = 7,
    R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10, R_CONST2 = 11, R_CONST3 = 12, R_CONST4 = 13, R_CONSTBOOL = 14,
    R_LOOP = 15, R_TEMPF16 = 16, R_MISC = 17, R_LABEL = 18, R_PREDICATE = 19,
};

const char* usage_name(int u) {
    static const char* n[] = {"position", "blendweight", "blendindices", "normal", "psize", "texcoord", "tangent",
                              "binormal", "tessfactor", "positiont", "color", "fog", "depth", "sample"};
    return u >= 0 && u < 14 ? n[u] : "unknown";
}

std::string fmtf(float f) {
    char b[64];
    if (f != f) return "0.0";
    snprintf(b, sizeof b, "%.9g", f);
    std::string s = b;
    if (s.find_first_of(".eE") == std::string::npos && s.find("inf") == std::string::npos) s += ".0";
    if (s == "inf") s = "1e38";
    if (s == "-inf") s = "-1e38";
    return s;
}

struct Translator {
    const uint32_t* t;
    size_t n;
    size_t p = 0;
    TranslatedShader out;
    bool ps = false;
    int major = 3;
    std::ostringstream body;
    std::ostringstream funcs;
    std::ostringstream* cur = &body;
    std::set<int> temps, addr_used, preds;
    std::map<int, int> sampler_type;
    std::map<int, std::pair<int, int>> in_sem, out_sem; // reg -> usage,index
    bool uses_loop_reg = false;
    int indent = 1;
    std::set<int> labels;
    bool in_label = false;
    std::string err;
    bool writes_depth = false;
    bool uses_vpos = false, uses_vface = false;
    unsigned color_outs = 0;   // the oC registers written (bit per render target)
    int max_const = 0;
    int minor = 0;
    std::vector<int> pad_regs;   // ps_1_x texm3x2pad / texm3x3pad: the t# registers of the matrix rows so far

    // ps_1_x: colour inputs and texture coordinates are implicit (no dcl); note each as it is used
    void ps1_use_t(int n) { if (!in_sem.count(100 + n)) in_sem[100 + n] = {5, n}; }
    void ps1_use_v(int n) { if (!in_sem.count(n)) in_sem[n] = {10, n}; }
    std::string ps1_tc(int n) { ps1_use_t(n); return varying_name(5, n); }   // stage n's texture coordinates
    void ps1_sampler(int n, int type) {
        if (sampler_type.count(n)) { sampler_type[n] = type; for (auto& sm : out.samplers) if (sm.reg == n) sm.type = type; return; }
        sampler_type[n] = type;
        out.samplers.push_back({n, type});
    }
    // Shader model 1 tokens carry no instruction length: the operand count per opcode
    int sm1_len(uint32_t op) const {
        switch (op) {
        case 0: return 0;
        case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 78: case 79: return 2;
        case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: return 3;
        case 20: case 21: case 22: case 23: case 24: return 3;
        case 4: case 18: case 80: case 88: case 90: return 4;
        case 31: return 2;   // dcl
        case 81: return 5;   // def
        case 64: return ps && minor >= 4 ? 2 : 1;   // texcoord / texcrd
        case 65: return 1;   // texkill
        case 66: return ps && minor >= 4 ? 2 : 1;   // tex / texld
        case 67: case 68: case 69: case 70: case 71: case 72: case 73: case 74: case 75: case 77: return 2;
        case 76: return 3;   // texm3x3spec
        case 82: case 83: case 84: case 85: case 86: return 2;
        case 87: return 1;   // texdepth
        case 89: return 3;   // bem
        default: return -1;
        }
    }

    static int rtype(uint32_t tok) { return (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18)); }
    static int rnum(uint32_t tok) { return (int)(tok & 0x7FF); }

    void line(const std::string& s) {
        for (int k = 0; k < indent; ++k) *cur << "  ";
        *cur << s << "\n";
    }

    std::string reg_name(uint32_t tok, uint32_t rel_tok, bool has_rel, bool is_dest) {
        int ty = rtype(tok), num = rnum(tok);
        switch (ty) {
        case R_TEMP: temps.insert(num); return "r" + std::to_string(num);
        case R_INPUT:
            if (ps && major < 2) ps1_use_v(num);
            if (ps && major < 3) return "v" + std::to_string(num); // color inputs, mapped in dcl
            if (has_rel) return "vin[" + rel_expr(rel_tok) + "+" + std::to_string(num) + "]";
            return "v" + std::to_string(num);
        case R_CONST: case R_CONST2: case R_CONST3: case R_CONST4: {
            int base = num + (ty == R_CONST2 ? 2048 : ty == R_CONST3 ? 4096 : ty == R_CONST4 ? 6144 : 0);
            if (base > max_const) max_const = base;
            std::string cn = ps ? "pc[" : "c[";
            if (has_rel) return cn + "clamp(" + rel_expr(rel_tok) + "+" + std::to_string(base) + ",0," + (ps ? "223" : "255") + ")]";
            return cn + std::to_string(base) + "]";
        }
        case R_ADDR:
            if (ps && major < 2) ps1_use_t(num);
            if (ps) return "t" + std::to_string(num); // ps_1/2 texture coordinate register
            addr_used.insert(num);
            return "vec4(a" + std::to_string(num) + ")";
        case R_RASTOUT: return num == 0 ? "o_pos" : num == 1 ? "o_fog" : "o_psize";
        case R_ATTROUT: return "o_d" + std::to_string(num);
        case R_OUTPUT: return (major >= 3 ? "o" : "o_t") + std::to_string(num);
        case R_CONSTINT: return std::string(ps ? "vec4(pci[" : "vec4(ci[") + std::to_string(num) + "])";
        case R_COLOROUT: if (num < 4) color_outs |= 1 << num; return "oC" + std::to_string(num);
        case R_DEPTHOUT: writes_depth = true; return "o_depth";
        case R_SAMPLER: return (ps ? "s" : "vs") + std::to_string(num);   // vertex samplers have their own names (a GL
                                                                               // uniform shared by both stages is one unit)
        case R_CONSTBOOL: return std::string(ps ? "pcb[" : "cb[") + std::to_string(num) + "]";
        case R_LOOP: uses_loop_reg = true; return "vec4(float(aL))";
        case R_MISC:
            if (num == 0) { uses_vpos = true; return "k_vpos"; }
            uses_vface = true;
            return "k_vface";
        case R_PREDICATE: preds.insert(num); return "p" + std::to_string(num);
        default:
            err = "unsupported register type " + std::to_string(ty);
            (void)is_dest;
            return "vec4(0.0)";
        }
    }

    std::string rel_expr(uint32_t rel_tok) {
        int ty = rtype(rel_tok), num = rnum(rel_tok);
        int comp = (rel_tok >> 16) & 3; // swizzle x component selects
        const char* cc = "xyzw";
        if (ty == R_LOOP) { uses_loop_reg = true; return "aL"; }
        addr_used.insert(num);
        return std::string("a") + std::to_string(num) + "." + cc[comp];
    }

    // Read a source operand; `comps` = number of components the instruction consumes (for swizzle output size we always build vec4)
    std::string src(uint32_t tok, uint32_t rel_tok, bool has_rel) {
        std::string r = reg_name(tok, rel_tok, has_rel, false);
        int ty = rtype(tok);
        if (ty == R_CONSTBOOL || ty == R_SAMPLER) return r;
        uint32_t sw = (tok >> 16) & 0xFF;
        std::string swz;
        if (sw != 0xE4) {
            const char* cc = "xyzw";
            swz = ".";
            for (int k = 0; k < 4; ++k) swz += cc[(sw >> (2 * k)) & 3];
        }
        std::string v = r + swz;
        if (ty == R_PREDICATE) {   // used as a value (if p0.x): NOT (13) is the only modifier it takes
            if (((tok >> 24) & 0xF) == 13) return "vec4(not(" + v + "))";
            return "vec4(" + v + ")";
        }
        switch ((tok >> 24) & 0xF) {
        case 0: return v;
        case 1: return "(-" + v + ")";
        case 2: return "(" + v + "-0.5)";
        case 3: return "(0.5-" + v + ")";
        case 4: return "(2.0*" + v + "-1.0)";
        case 5: return "(1.0-2.0*" + v + ")";
        case 6: return "(1.0-" + v + ")";
        case 7: return "(2.0*" + v + ")";
        case 8: return "(-2.0*" + v + ")";
        case 9: return "(" + v + "/" + r + ".z)";
        case 10: return "(" + v + "/" + r + ".w)";
        case 11: return "abs(" + v + ")";
        case 12: return "(-abs(" + v + "))";
        default: return v;
        }
    }

    std::string cur_pred;   // the bvec4 an instruction's write is predicated on ("" when it isn't)

    std::string pred_expr(uint32_t tok) {
        uint32_t sw = (tok >> 16) & 0xFF;
        const char* cc = "xyzw";
        std::string v = "p" + std::to_string(rnum(tok)) + ".";
        for (int k = 0; k < 4; ++k) v += cc[(sw >> (2 * k)) & 3];
        preds.insert(rnum(tok));
        return ((tok >> 24) & 0xF) == 13 ? "not(" + v + ")" : v;
    }

    struct Dst { std::string name; std::string mask; bool sat; int type; int num; int shift; };

    Dst dst(uint32_t tok) {
        Dst d;
        d.type = rtype(tok);
        d.num = rnum(tok);
        d.name = reg_name(tok, 0, false, true);
        uint32_t m = (tok >> 16) & 0xF;
        d.mask = "";
        if (m != 0xF) {
            d.mask = ".";
            if (m & 1) d.mask += 'x';
            if (m & 2) d.mask += 'y';
            if (m & 4) d.mask += 'z';
            if (m & 8) d.mask += 'w';
        }
        d.sat = ((tok >> 20) & 1) != 0;
        d.shift = (int)((tok >> 24) & 0xF);   // ps_1_x _x2 _x4 _x8 _d2 _d4 _d8
        if (d.type == R_ADDR && !ps) d.name = "a" + std::to_string(d.num);
        return d;
    }

    void assign(const Dst& d, const std::string& vec4expr) {
        std::string e = vec4expr;
        if (d.shift && major < 2) {
            static const char* f[16] = {"1.0", "2.0", "4.0", "8.0", "1.0", "1.0", "1.0", "1.0", "1.0", "1.0", "1.0", "1.0", "1.0", "0.125", "0.25", "0.5"};
            e = "(" + e + ")*" + f[d.shift];
        }
        if (d.sat) e = "clamp(" + e + ",0.0,1.0)";
        if (d.type == R_ADDR && !ps) {
            std::string msk = d.mask.empty() ? "" : d.mask;
            // vs_1_1 "mov a0" rounds down; vs_2+ "mova" rounds to nearest
            line(d.name + msk + " = ivec4(floor((" + e + ")" + (major < 2 ? "" : "+0.5") + "))" + msk + ";");
            return;
        }
        if (d.type == R_PREDICATE) {
            line(d.name + d.mask + " = bvec4(" + e + ")" + d.mask + ";");
            return;
        }
        if (!cur_pred.empty()) {   // predicated (op p0.x ...): components whose predicate is false keep their old value
            line(d.name + d.mask + " = mix(" + d.name + ", vec4(" + e + "), " + cur_pred + ")" + d.mask + ";");
            return;
        }
        line(d.name + d.mask + " = (" + e + ")" + d.mask + ";");
    }

    static std::string cmpop(int c) {
        switch (c) { case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<"; case 5: return "!="; case 6: return "<="; }
        return "==";
    }
    static std::string cmpfn(int c) {
        switch (c) { case 1: return "greaterThan"; case 2: return "equal"; case 3: return "greaterThanEqual";
        case 4: return "lessThan"; case 5: return "notEqual"; case 6: return "lessThanEqual"; }
        return "equal";
    }

    // ps_1_1 .. ps_1_4 texture instructions. Returns false for an opcode that isn't one (the shared switch handles it).
    // The bump-mapping offset of texbem/texbeml (BUMPENVMAT texture stage states) isn't applied.
    template <class SrcFn>
    bool ps1_op(uint32_t op, uint32_t dtok, SrcFn S, size_t np) {
        int dn = rnum(dtok);
        std::string tn = "t" + std::to_string(dn), sn = "s" + std::to_string(dn);
        auto set_t = [&](const std::string& e) { Dst d = dst(dtok); assign(d, e); };
        auto padv = [&](size_t k) { return "k_pad" + std::to_string(pad_regs[k]); };
        // the dot product of a matrix row (this stage's texture coordinates) with the source vector
        auto row = [&](int stage, const std::string& v) { return "dot(" + ps1_tc(stage) + ".xyz,(" + v + ").xyz)"; };
        switch (op) {
        case 64:   // texcoord tN (1.1-1.3): the coordinates as a colour; texcrd rN, tM (1.4)
            if (minor >= 4 && np >= 2) set_t("vec4((" + S(1) + ").xyz,1.0)");
            else set_t("clamp(vec4(" + ps1_tc(dn) + ".xyz,1.0),0.0,1.0)");
            return true;
        case 66:   // tex tN (1.1-1.3) / texld rN, src (1.4): sample stage N
            ps1_sampler(dn, sampler_type.count(dn) ? sampler_type[dn] : 2);
            if (minor >= 4 && np >= 2) set_t("texture(" + sn + ",(" + S(1) + ").xy)");
            else set_t("texture(" + sn + "," + ps1_tc(dn) + ".xy)");
            return true;
        case 67: case 68:   // texbem / texbeml tN, tM
            ps1_sampler(dn, 2);
            set_t("texture(" + sn + "," + ps1_tc(dn) + ".xy)");
            return true;
        case 69: ps1_sampler(dn, 2); set_t("texture(" + sn + ",(" + S(1) + ").wx)"); return true;   // texreg2ar
        case 70: ps1_sampler(dn, 2); set_t("texture(" + sn + ",(" + S(1) + ").yz)"); return true;   // texreg2gb
        case 82: ps1_sampler(dn, 2); set_t("texture(" + sn + ",(" + S(1) + ").xy)"); return true;   // texreg2rgb
        case 71: case 73: {   // texm3x2pad / texm3x3pad tN, tM: one row of the matrix
            if (pad_regs.size() >= 2) pad_regs.clear();
            pad_regs.push_back(dn);
            line("float k_pad" + std::to_string(dn) + " = " + row(dn, S(1)) + ";");
            return true;
        }
        case 72: {   // texm3x2tex: the last row, then a 2D lookup
            ps1_sampler(dn, 2);
            std::string u = pad_regs.empty() ? "0.0" : padv(0);
            set_t("texture(" + sn + ",vec2(" + u + "," + row(dn, S(1)) + "))");
            pad_regs.clear();
            return true;
        }
        case 74: case 76: case 77: case 86: {   // texm3x3tex / texm3x3spec / texm3x3vspec / texm3x3
            std::string a = pad_regs.size() > 0 ? padv(0) : "0.0", b = pad_regs.size() > 1 ? padv(1) : "0.0";
            std::string nv = "vec3(" + a + "," + b + "," + row(dn, S(1)) + ")";
            if (op == 86) { set_t("vec4(" + nv + ",1.0)"); pad_regs.clear(); return true; }
            ps1_sampler(dn, 3);
            std::string dir = nv;
            if (op == 76 || op == 77) {   // reflect the eye vector about the normal
                std::string e;
                if (op == 76) e = "(" + S(2) + ").xyz";
                else e = "vec3(" + (pad_regs.size() > 0 ? ps1_tc(pad_regs[0]) + ".w" : std::string("0.0")) + "," +
                         (pad_regs.size() > 1 ? ps1_tc(pad_regs[1]) + ".w" : std::string("0.0")) + "," + ps1_tc(dn) + ".w)";
                line("vec3 k_n" + std::to_string(dn) + " = " + nv + ";");
                std::string n = "k_n" + std::to_string(dn);
                dir = "2.0*" + n + "*dot(" + n + "," + e + ")/max(dot(" + n + "," + n + "),1e-30)-" + e;
            }
            set_t("texture(" + sn + "," + dir + ")");
            pad_regs.clear();
            return true;
        }
        case 83: ps1_sampler(dn, 2); set_t("texture(" + sn + ",vec2(" + row(dn, S(1)) + ",0.0))"); return true;   // texdp3tex
        case 85: set_t("vec4(" + row(dn, S(1)) + ")"); return true;   // texdp3
        case 75: case 84: case 87: case 89:
            err = "unsupported shader model 1 opcode " + std::to_string(op);
            return true;
        default: return false;
        }
    }

    bool run() {
        if (n < 2) { err = "empty"; return false; }
        uint32_t ver = t[0];
        ps = (ver >> 16) == 0xFFFF;
        major = (ver >> 8) & 0xFF;
        out.pixel = ps;
        out.major = major;
        out.minor = ver & 0xFF;
        minor = (int)(ver & 0xFF);
        if (ps && major < 2) temps.insert(0);   // r0 is the result
        p = 1;
        while (p < n) {
            uint32_t ins = t[p];
            if (ins == 0x0000FFFF) break;
            uint32_t op = ins & 0xFFFF;
            if (op == 0xFFFE) { p += 1 + ((ins >> 16) & 0x7FFF); continue; }
            if (op == 0xFFFD) { p += 1; continue; }   // ps_1_4 phase
            uint32_t len = (ins >> 24) & 0xF;
            if (major < 2) {
                int l1 = sm1_len(op);
                if (l1 < 0) { err = "unsupported shader model 1 opcode " + std::to_string(op); return false; }
                len = (uint32_t)l1;
                ins &= ~(1u << 28);   // no predication before shader model 2
            }
            uint32_t ctl = (ins >> 16) & 0xFF;
            bool predicated = (ins >> 28) & 1;
            size_t q = p + 1;
            p += 1 + len;
            // gather params (with relative tokens)
            struct Param { uint32_t tok; uint32_t rel; bool has_rel; };
            std::vector<Param> prm;
            uint32_t pred_tok = 0;
            size_t k = q;
            bool first = true;
            while (k < p) {
                Param pa{t[k], 0, false};
                bool rel = (t[k] >> 13) & 1;
                k++;
                if (rel && major >= 2 && k < p) { pa.rel = t[k]; pa.has_rel = true; k++; }
                else if (rel) { pa.rel = 0; pa.has_rel = true; } // SM1: a0.x implicit
                if (predicated && !first && prm.size() == 1 && op != 31) { pred_tok = pa.tok; predicated = false; continue; }
                prm.push_back(pa);
                first = false;
            }
            cur_pred = pred_tok ? pred_expr(pred_tok) : std::string();
            auto S = [&](int i) { return src(prm[i].tok, prm[i].rel, prm[i].has_rel); };
            if (ps && major < 2 && ps1_op(op, prm.size() > 0 ? prm[0].tok : 0, [&](int i) { return S(i); }, prm.size())) {
                if (!err.empty()) return false;
                continue;
            }
            switch (op) {
            case 0: break; // nop
            case 31: { // dcl
                uint32_t u = t[q];
                uint32_t dt = t[q + 1];
                int ty = rtype(dt), num = rnum(dt);
                if (ty == R_SAMPLER) { sampler_type[num] = (int)((u >> 27) & 0xF); out.samplers.push_back({num, (int)((u >> 27) & 0xF)}); }
                else if (ty == R_INPUT || (ps && ty == R_ADDR)) {
                    int usage = (int)(u & 0x1F), idx = (int)((u >> 16) & 0xF);
                    if (ps && major < 3) {
                        // ps_2: v# are colors, t# texcoords
                        if (ty == R_INPUT) { usage = 10; idx = num; }
                        else { usage = 5; idx = num; }
                        in_sem[(ty == R_ADDR ? 100 : 0) + num] = {usage, idx};
                    } else {
                        in_sem[num] = {usage, idx};
                    }
                    out.inputs.push_back({num, usage, idx});
                } else if (ty == R_OUTPUT && major >= 3) {
                    int usage = (int)(u & 0x1F), idx = (int)((u >> 16) & 0xF);
                    out_sem[num] = {usage, idx};
                    out.outputs.push_back({num, usage, idx});
                } else if (ty == R_MISC) {
                    if (num == 0) uses_vpos = true; else uses_vface = true;
                }
                break;
            }
            case 81: { // def
                int num = rnum(t[q]);
                ShaderDefF d;
                d.reg = num + (rtype(t[q]) == R_CONST2 ? 2048 : 0);
                memcpy(d.v, &t[q + 1], 16);
                out.deff.push_back(d);
                break;
            }
            case 48: { ShaderDefI d; d.reg = rnum(t[q]); memcpy(d.v, &t[q + 1], 16); out.defi.push_back(d); break; }
            case 47: { ShaderDefB d; d.reg = rnum(t[q]); d.v = (int)t[q + 1]; out.defb.push_back(d); break; }
            case 1: assign(dst(prm[0].tok), S(1)); break;
            case 46: assign(dst(prm[0].tok), S(1)); break; // mova
            case 2: assign(dst(prm[0].tok), S(1) + "+" + S(2)); break;
            case 3: assign(dst(prm[0].tok), S(1) + "-" + S(2)); break;
            case 4: assign(dst(prm[0].tok), "k_mul(" + S(1) + "," + S(2) + ")+" + S(3)); break;
            case 5: assign(dst(prm[0].tok), "k_mul(" + S(1) + "," + S(2) + ")"); break;
            case 6: assign(dst(prm[0].tok), "vec4(1.0/(" + S(1) + ").x)"); break;
            case 7: assign(dst(prm[0].tok), "vec4(inversesqrt(abs((" + S(1) + ").x)))"); break;
            case 8: assign(dst(prm[0].tok), "vec4(k_dp3(" + S(1) + "," + S(2) + "))"); break;
            case 9: assign(dst(prm[0].tok), "vec4(k_dp4(" + S(1) + "," + S(2) + "))"); break;
            case 10: assign(dst(prm[0].tok), "min(" + S(1) + "," + S(2) + ")"); break;
            case 11: assign(dst(prm[0].tok), "max(" + S(1) + "," + S(2) + ")"); break;
            case 12: assign(dst(prm[0].tok), "vec4(lessThan(" + S(1) + "," + S(2) + "))"); break;
            case 13: assign(dst(prm[0].tok), "vec4(greaterThanEqual(" + S(1) + "," + S(2) + "))"); break;
            case 14: case 78: assign(dst(prm[0].tok), "vec4(exp2((" + S(1) + ").x))"); break;
            case 15: case 79: assign(dst(prm[0].tok), "vec4(log2(abs((" + S(1) + ").x)))"); break;
            case 16: { // lit
                std::string s = S(1);
                assign(dst(prm[0].tok), "vec4(1.0, max((" + s + ").x,0.0), ((" + s + ").x>0.0 ? exp2(k_mul(vec4(clamp((" + s + ").w,-127.9961,127.9961)), vec4(log2(max((" + s + ").y,0.0)))).x) : 0.0), 1.0)");
                break;
            }
            case 17: { // dst
                std::string a = S(1), b = S(2);
                assign(dst(prm[0].tok), "vec4(1.0,(" + a + ").y*(" + b + ").y,(" + a + ").z,(" + b + ").w)");
                break;
            }
            case 18: { std::string c3 = S(3); assign(dst(prm[0].tok), "(k_mul(" + S(1) + ",(" + S(2) + ")-(" + c3 + "))+(" + c3 + "))"); break; }   // lrp
            case 19: assign(dst(prm[0].tok), "fract(" + S(1) + ")"); break;
            case 20: case 21: case 22: case 23: case 24: { // matrix multiplies
                int rows = op == 20 ? 4 : op == 21 ? 3 : op == 22 ? 4 : op == 23 ? 3 : 2;
                bool v3 = op >= 22;
                std::string a = S(1);
                uint32_t mt = prm[2].tok;
                std::string e = "vec4(";
                for (int r = 0; r < 4; ++r) {
                    if (r) e += ",";
                    if (r >= rows) { e += "0.0"; continue; }
                    uint32_t rt = (mt & ~0x7FFu) | (uint32_t)(rnum(mt) + r);
                    std::string m = src(rt, prm[2].rel, prm[2].has_rel);
                    e += v3 ? "k_dp3(" + a + "," + m + ")" : "k_dp4(" + a + "," + m + ")";
                }
                assign(dst(prm[0].tok), e + ")");
                break;
            }
            case 25: line("l" + std::to_string(rnum(prm[0].tok)) + "();"); labels.insert(rnum(prm[0].tok)); break;
            case 26: line("if (" + S(1) + ") l" + std::to_string(rnum(prm[0].tok)) + "();"); labels.insert(rnum(prm[0].tok)); break;
            case 27: { // loop aL, i#
                int in = rnum(prm[1].tok);
                std::string i = std::string(ps ? "pci[" : "ci[") + std::to_string(in) + "]";
                line("for (int it" + std::to_string(indent) + "=0; it" + std::to_string(indent) + "<" + i + ".x && it" + std::to_string(indent) + "<255; ++it" + std::to_string(indent) + ") {");
                indent++;
                line("aL = " + i + ".y + it" + std::to_string(indent - 1) + "*" + i + ".z;");
                uses_loop_reg = true;
                break;
            }
            case 29: case 39: indent--; line("}"); break;
            case 38: { // rep i#
                std::string i = std::string(ps ? "pci[" : "ci[") + std::to_string(rnum(prm[0].tok)) + "]";
                line("for (int it" + std::to_string(indent) + "=0; it" + std::to_string(indent) + "<" + i + ".x && it" + std::to_string(indent) + "<255; ++it" + std::to_string(indent) + ") {");
                indent++;
                break;
            }
            case 28: // ret
                if (in_label) { indent--; line("}"); in_label = false; }
                else line("// ret");
                break;
            case 30: { // label: start a function
                if (in_label) { indent--; *cur << "}\n"; }
                cur = &funcs;
                *cur << "void l" << rnum(prm[0].tok) << "() {\n";
                labels.insert(rnum(prm[0].tok));
                in_label = true;
                indent = 1;
                break;
            }
            // pow as Direct3D 9 does it, 2^(y * log2|x|) with its 0 * anything = 0: pow(0, 0) = 1, pow(0, y > 0) = 0
            // (GLSL's pow is undefined for x = 0, and some GPUs give NaN)
            case 32: assign(dst(prm[0].tok), "vec4(exp2(k_mul(vec4((" + S(2) + ").x), vec4(log2(abs((" + S(1) + ").x)))).x))"); break;
            case 33: assign(dst(prm[0].tok), "vec4(cross((" + S(1) + ").xyz,(" + S(2) + ").xyz),0.0)"); break;
            case 34: assign(dst(prm[0].tok), "sign(" + S(1) + ")"); break;
            case 35: assign(dst(prm[0].tok), "abs(" + S(1) + ")"); break;
            case 36: { std::string s = S(1); assign(dst(prm[0].tok), "(" + s + ")*inversesqrt(max(dot((" + s + ").xyz,(" + s + ").xyz),1e-30))"); break; }
            case 37: { std::string s = S(1); assign(dst(prm[0].tok), "vec4(cos((" + s + ").x),sin((" + s + ").x),0.0,0.0)"); break; }
            case 40: line("if (" + S(0) + ") {"); indent++; break;
            case 41: line("if ((" + S(0) + ").x " + cmpop((int)ctl) + " (" + S(1) + ").x) {"); indent++; break;
            case 42: indent--; line("} else {"); indent++; break;
            case 43: indent--; line("}"); break;
            case 44: line("break;"); break;
            case 45: line("if ((" + S(0) + ").x " + cmpop((int)ctl) + " (" + S(1) + ").x) break;"); break;
            case 96: line("if (" + S(0) + ".x) break;"); break;
            case 94: { Dst d = dst(prm[0].tok); line(d.name + d.mask + " = " + cmpfn((int)ctl) + "(" + S(1) + "," + S(2) + ")" + d.mask + ";"); break; }
            case 65: line("if (any(lessThan((" + S(0) + ").xyz, vec3(0.0)))) discard;"); break;
            case 66: case 95: case 93: { // texld / texldl / texldd
                int sn = rnum(prm[2].tok);
                int ty = sampler_type.count(sn) ? sampler_type[sn] : 2;
                std::string coord = S(1);
                std::string s = (ps ? "s" : "vs") + std::to_string(sn);
                std::string uv = ty == 2 ? "(" + coord + ").xy" : "(" + coord + ").xyz";
                std::string e;
                if (op == 95) e = "textureLod(" + s + "," + uv + ",(" + coord + ").w)";
                else if (op == 93) {
                    std::string gx = S(3), gy = S(4);
                    e = "textureGrad(" + s + "," + uv + "," + (ty == 2 ? "(" + gx + ").xy,(" + gy + ").xy" : "(" + gx + ").xyz,(" + gy + ").xyz") + ")";
                } else if (ctl == 1) e = ty == 2 ? "textureProj(" + s + ",(" + coord + ").xyw)" : "texture(" + s + "," + uv + "/(" + coord + ").w)";
                else if (ctl == 2) e = "texture(" + s + "," + uv + ",(" + coord + ").w)";
                else e = "texture(" + s + "," + uv + ")";
                assign(dst(prm[0].tok), e);
                break;
            }
            // cnd / cmp pick one source per component: a boolean mix selects, where a numeric one would blend the
            // other source in times 0 (infinity or NaN times 0 is NaN)
            case 80: assign(dst(prm[0].tok), "mix(" + S(3) + "," + S(2) + ",greaterThan(" + S(1) + ",vec4(0.5)))"); break;
            case 88: assign(dst(prm[0].tok), "mix(" + S(3) + "," + S(2) + ",greaterThanEqual(" + S(1) + ",vec4(0.0)))"); break;
            case 90: assign(dst(prm[0].tok), "vec4(k_dp3(vec4((" + S(1) + ").xy,0.0,0.0),vec4((" + S(2) + ").xy,0.0,0.0))+(" + S(3) + ").x)"); break;
            case 91: assign(dst(prm[0].tok), "dFdx(" + S(1) + ")"); break;
            case 92: assign(dst(prm[0].tok), "dFdy(" + S(1) + ")"); break;
            default:
                err = "unsupported opcode " + std::to_string(op);
                return false;
            }
            if (!err.empty()) return false;
        }
        if (in_label) { *cur << "}\n"; in_label = false; }
        return true;
    }

    std::string build() {
        std::ostringstream g;
        g << "#version 300 es\nprecision highp float;\nprecision highp int;\n";
        // Direct3D 9's multiply: 0 times anything (infinity, NaN) is 0. Games rely on it (an infinite or NaN
        // value multiplied by a zero weight); with float render targets a NaN otherwise spreads over the screen
        g << "vec4 k_mul(vec4 a, vec4 b){ return mix(a*b, vec4(0.0), bvec4(ivec4(equal(a,vec4(0.0))) | ivec4(equal(b,vec4(0.0))))); }\n"
             "float k_dp3(vec4 a, vec4 b){ vec4 p = k_mul(a,b); return p.x+p.y+p.z; }\n"
             "float k_dp4(vec4 a, vec4 b){ vec4 p = k_mul(a,b); return p.x+p.y+p.z+p.w; }\n";
        if (ps) g << "uniform vec4 pc[224];\nuniform ivec4 pci[16];\nuniform bool pcb[16];\n";
        else g << "uniform vec4 c[256];\nuniform ivec4 ci[16];\nuniform bool cb[16];\n";
        if (!ps) g << "uniform vec4 k_posfix;\nuniform int k_bgra;\n";
        else g << "uniform int k_atfunc;\nuniform float k_atref;\nuniform int k_srgbw;\nuniform int k_srgbt;\n"
                  "vec3 k_s2l(vec3 c){ return mix(c/12.92, pow((c+0.055)/1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
                  "vec3 k_l2s(vec3 c){ c = clamp(c, 0.0, 1.0); return mix(c*12.92, 1.055*pow(c, vec3(1.0/2.4))-0.055, step(vec3(0.0031308), c)); }\n"
                  "vec4 k_dec(int n, vec4 c){ return ((k_srgbt >> n) & 1) != 0 ? vec4(k_s2l(c.rgb), c.a) : c; }\n";
        for (auto& [s, ty] : sampler_type)
            g << "uniform " << (ty == 3 ? "samplerCube" : ty == 4 ? "highp sampler3D" : "sampler2D") << (ps ? " s" : " vs") << s << ";\n";
        if (!ps) {
            for (auto& [reg, sem] : in_sem) g << "layout(location=" << reg << ") in vec4 a_v" << reg << ";\nvec4 v" << reg << ";\n";
            if (major >= 3) {
                for (auto& [reg, sem] : out_sem) {
                    if (sem.first == 0 && sem.second == 0) continue;
                    if (sem.first == 4) continue;
                    g << "out vec4 " << varying_name(sem.first, sem.second) << ";\n";
                }
                for (int k = 0; k < 12; ++k) g << "vec4 o" << k << ";\n";
            } else {
                g << "vec4 o_pos = vec4(0.0); vec4 o_fog = vec4(1.0); vec4 o_psize = vec4(1.0); vec4 o_d0 = vec4(1.0); vec4 o_d1 = vec4(0.0);\n";
                for (int k = 0; k < 8; ++k) g << "vec4 o_t" << k << " = vec4(0.0);\n";
                g << "out vec4 " << varying_name(10, 0) << ";\nout vec4 " << varying_name(10, 1) << ";\n";
                for (int k = 0; k < 8; ++k) g << "out vec4 " << varying_name(5, k) << ";\n";
                g << "out vec4 " << varying_name(11, 0) << ";\n";
            }
        } else {
            for (auto& [reg, sem] : in_sem) {
                g << "in vec4 " << varying_name(sem.first, sem.second) << ";\n";
                std::string nm = reg >= 100 ? "t" + std::to_string(reg - 100) : "v" + std::to_string(reg);
                g << "vec4 " << nm << ";\n";
            }
            g << "layout(location=0) out vec4 oC0;\n";
            for (int k = 1; k < 4; ++k)   // more render targets (MRT)
                if (color_outs & (1 << k)) g << "layout(location=" << k << ") out vec4 oC" << k << ";\n";
            g << "vec4 o_depth;\n";
            if (uses_vpos) g << "vec4 k_vpos;\n";
            if (uses_vface) g << "vec4 k_vface;\n";
        }
        for (int r : temps) g << "vec4 r" << r << " = vec4(0.0);\n";
        for (int a : addr_used) g << "ivec4 a" << a << " = ivec4(0);\n";
        for (int pr : preds) g << "bvec4 p" << pr << " = bvec4(false);\n";
        if (uses_loop_reg) g << "int aL = 0;\n";
        for (int l : labels) g << "void l" << l << "();\n";
        g << funcs.str();
        g << "void main() {\n";
        if (!ps && major < 3) g << "  o_fog = vec4(1.0);\n";
        if (!ps)
            for (auto& [reg, sem] : in_sem)
                g << "  v" << reg << " = ((k_bgra >> " << reg << ") & 1) != 0 ? a_v" << reg << ".zyxw : a_v" << reg << ";\n";
        if (ps) {
            for (auto& [reg, sem] : in_sem) {
                std::string nm = reg >= 100 ? "t" + std::to_string(reg - 100) : "v" + std::to_string(reg);
                g << "  " << nm << " = " << varying_name(sem.first, sem.second) << ";\n";
            }
            // Direct3D 9 pixel centres are whole numbers (vPos of the top-left pixel is 0,0); GL's are at +0.5
            if (uses_vpos) g << "  k_vpos = vec4(gl_FragCoord.xy - 0.5, 0.0, 0.0);\n";
            if (uses_vface) g << "  k_vface = vec4(gl_FrontFacing ? 1.0 : -1.0);\n";
            g << "  oC0 = vec4(0.0);\n";
        }
        g << body.str();
        if (ps && major < 2) g << "  oC0 = r0;\n";
        if (!ps) {
            std::string pos = "vec4(0.0)";
            if (major >= 3) {
                for (auto& [reg, sem] : out_sem) {
                    if (sem.first == 0 && sem.second == 0) pos = "o" + std::to_string(reg);
                    else if (sem.first == 4) g << "  gl_PointSize = o" << reg << ".x;\n";
                    else g << "  " << varying_name(sem.first, sem.second) << " = o" << reg << ";\n";
                }
            } else {
                pos = "o_pos";
                // vs_1_x / vs_2_x colour outputs (oD0, oD1) are clamped to 0..1 on the way out, as Direct3D 9 does;
                // a lit colour above 1 would otherwise brighten the texture it's multiplied with (The Witcher's menu)
                g << "  " << varying_name(10, 0) << " = clamp(o_d0, 0.0, 1.0);\n  " << varying_name(10, 1) << " = clamp(o_d1, 0.0, 1.0);\n";
                for (int k = 0; k < 8; ++k) g << "  " << varying_name(5, k) << " = o_t" << k << ";\n";
                g << "  " << varying_name(11, 0) << " = o_fog;\n";
            }
            g << "  vec4 P = " << pos << ";\n";
            g << "  P.xy += k_posfix.xy * P.w;\n  P.y *= k_posfix.z;\n  P.z = P.z * 2.0 - P.w;\n  gl_Position = P;\n";
        } else {
            if (writes_depth) g << "  gl_FragDepth = o_depth.x;\n";
            g << "  if (k_srgbw != 0) oC0.rgb = k_l2s(oC0.rgb);\n";   // D3DRS_SRGBWRITEENABLE
            g << "  if (k_atfunc != 8) {\n    float a = floor(clamp(oC0.a,0.0,1.0)*255.0+0.5); float r = k_atref;\n"
                 "    bool pass = k_atfunc==2 ? a<r : k_atfunc==3 ? a==r : k_atfunc==4 ? a<=r : k_atfunc==5 ? a>r :"
                 " k_atfunc==6 ? a!=r : k_atfunc==7 ? a>=r : false;\n    if (!pass) discard;\n  }\n";
        }
        g << "}\n";
        return g.str();
    }
};

} // namespace

// D3DSAMP_SRGBTEXTURE: every sample from sampler sN goes through k_dec(N, ...), which turns sRGB texels linear when the
// game asks for it for that sampler (a uniform bit mask, so one program serves both)
static std::string wrap_srgb_reads(const std::string& g) {
    std::string out;
    size_t i = 0;
    static const char* fns[] = {"textureProj(", "textureLod(", "textureGrad(", "texture("};
    while (i < g.size()) {
        size_t best = std::string::npos, blen = 0;
        for (const char* f : fns) {
            size_t p = g.find(f, i);
            if (p != std::string::npos && (p < best || (p == best && strlen(f) > blen))) { best = p; blen = strlen(f); }
        }
        if (best == std::string::npos) { out += g.substr(i); break; }
        size_t q = best + blen;
        bool word_start = best == 0 || !(isalnum((unsigned char)g[best - 1]) || g[best - 1] == '_');
        if (!word_start || q >= g.size() || g[q] != 's' || !isdigit((unsigned char)g[q + 1])) {
            out += g.substr(i, q - i);
            i = q;
            continue;
        }
        size_t n = q + 1;
        while (n < g.size() && isdigit((unsigned char)g[n])) ++n;
        std::string idx = g.substr(q + 1, n - q - 1);
        int depth = 1;
        size_t e = q;
        while (e < g.size() && depth) { if (g[e] == '(') ++depth; else if (g[e] == ')') --depth; ++e; }
        out += g.substr(i, best - i);
        // e is one past the closing parenthesis: wrap the call, looking for more samples only inside its arguments
        out += "k_dec(" + idx + "," + g.substr(best, blen) + wrap_srgb_reads(g.substr(q, e - 1 - q)) + "))";
        i = e;
    }
    return out;
}

std::string varying_name(int usage, int index) { return std::string("k_") + usage_name(usage) + std::to_string(index); }

TranslatedShader translate_d3d9_shader(const uint32_t* tokens, size_t max_tokens) {
    Translator tr;
    tr.t = tokens;
    tr.n = max_tokens;
    bool ok = tr.run();
    TranslatedShader& o = tr.out;
    size_t len = 1;
    while (len < max_tokens && tokens[len - 1] != 0x0000FFFF) len++;
    o.tokens.assign(tokens, tokens + len);
    if (!ok) {
        o.ok = false;
        o.error = tr.err;
        return o;
    }
    o.glsl = tr.build();
    if (tr.ps) o.glsl = wrap_srgb_reads(o.glsl);
    o.ok = true;
    return o;
}

} // namespace krt
