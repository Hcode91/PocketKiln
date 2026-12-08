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
    int max_const = 0;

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
            if (ps && major < 3) return "v" + std::to_string(num); // color inputs, mapped in dcl
            if (has_rel) return "vin[" + rel_expr(rel_tok) + "+" + std::to_string(num) + "]";
            return "v" + std::to_string(num);
        case R_CONST: case R_CONST2: case R_CONST3: case R_CONST4: {
            int base = num + (ty == R_CONST2 ? 2048 : ty == R_CONST3 ? 4096 : ty == R_CONST4 ? 6144 : 0);
            if (base > max_const) max_const = base;
            std::string cn = ps ? "pc[" : "c[";
            if (has_rel) return cn + rel_expr(rel_tok) + "+" + std::to_string(base) + "]";
            return cn + std::to_string(base) + "]";
        }
        case R_ADDR:
            if (ps) return "t" + std::to_string(num); // ps_1/2 texture coordinate register
            addr_used.insert(num);
            return "vec4(a" + std::to_string(num) + ")";
        case R_RASTOUT: return num == 0 ? "o_pos" : num == 1 ? "o_fog" : "o_psize";
        case R_ATTROUT: return "o_d" + std::to_string(num);
        case R_OUTPUT: return (major >= 3 ? "o" : "o_t") + std::to_string(num);
        case R_CONSTINT: return std::string(ps ? "vec4(pci[" : "vec4(ci[") + std::to_string(num) + "])";
        case R_COLOROUT: return "oC" + std::to_string(num);
        case R_DEPTHOUT: writes_depth = true; return "o_depth";
        case R_SAMPLER: return "s" + std::to_string(num);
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
        if (ty == R_PREDICATE) v = "vec4(" + v + ")";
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

    struct Dst { std::string name; std::string mask; bool sat; int type; int num; };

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
        if (d.type == R_ADDR && !ps) d.name = "a" + std::to_string(d.num);
        return d;
    }

    void assign(const Dst& d, const std::string& vec4expr) {
        std::string e = vec4expr;
        if (d.sat) e = "clamp(" + e + ",0.0,1.0)";
        if (d.type == R_ADDR && !ps) {
            std::string msk = d.mask.empty() ? "" : d.mask;
            line(d.name + msk + " = ivec4(floor((" + e + ")+0.5))" + msk + ";");
            return;
        }
        if (d.type == R_PREDICATE) {
            line(d.name + d.mask + " = bvec4(" + e + ")" + d.mask + ";");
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

    bool run() {
        if (n < 2) { err = "empty"; return false; }
        uint32_t ver = t[0];
        ps = (ver >> 16) == 0xFFFF;
        major = (ver >> 8) & 0xFF;
        out.pixel = ps;
        out.major = major;
        out.minor = ver & 0xFF;
        p = 1;
        while (p < n) {
            uint32_t ins = t[p];
            if (ins == 0x0000FFFF) break;
            uint32_t op = ins & 0xFFFF;
            if (op == 0xFFFE) { p += 1 + ((ins >> 16) & 0x7FFF); continue; }
            uint32_t len = (ins >> 24) & 0xF;
            uint32_t ctl = (ins >> 16) & 0xFF;
            bool predicated = (ins >> 28) & 1;
            size_t q = p + 1;
            p += 1 + len;
            if (major < 2) { err = "shader model 1 not supported"; return false; }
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
                if (rel && major >= 3 && k < p) { pa.rel = t[k]; pa.has_rel = true; k++; }
                else if (rel) { pa.rel = 0; pa.has_rel = true; } // SM2: a0.x implicit
                if (predicated && !first && prm.size() == 1 && op != 31) { pred_tok = pa.tok; predicated = false; continue; }
                prm.push_back(pa);
                first = false;
            }
            (void)pred_tok;
            auto S = [&](int i) { return src(prm[i].tok, prm[i].rel, prm[i].has_rel); };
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
            case 4: assign(dst(prm[0].tok), S(1) + "*" + S(2) + "+" + S(3)); break;
            case 5: assign(dst(prm[0].tok), S(1) + "*" + S(2)); break;
            case 6: assign(dst(prm[0].tok), "vec4(1.0/(" + S(1) + ").x)"); break;
            case 7: assign(dst(prm[0].tok), "vec4(inversesqrt(abs((" + S(1) + ").x)))"); break;
            case 8: assign(dst(prm[0].tok), "vec4(dot((" + S(1) + ").xyz,(" + S(2) + ").xyz))"); break;
            case 9: assign(dst(prm[0].tok), "vec4(dot(" + S(1) + "," + S(2) + "))"); break;
            case 10: assign(dst(prm[0].tok), "min(" + S(1) + "," + S(2) + ")"); break;
            case 11: assign(dst(prm[0].tok), "max(" + S(1) + "," + S(2) + ")"); break;
            case 12: assign(dst(prm[0].tok), "vec4(lessThan(" + S(1) + "," + S(2) + "))"); break;
            case 13: assign(dst(prm[0].tok), "vec4(greaterThanEqual(" + S(1) + "," + S(2) + "))"); break;
            case 14: case 78: assign(dst(prm[0].tok), "vec4(exp2((" + S(1) + ").x))"); break;
            case 15: case 79: assign(dst(prm[0].tok), "vec4(log2(abs((" + S(1) + ").x)))"); break;
            case 16: { // lit
                std::string s = S(1);
                assign(dst(prm[0].tok), "vec4(1.0, max((" + s + ").x,0.0), ((" + s + ").x>0.0 ? pow(max((" + s + ").y,0.0), clamp((" + s + ").w,-127.9961,127.9961)) : 0.0), 1.0)");
                break;
            }
            case 17: { // dst
                std::string a = S(1), b = S(2);
                assign(dst(prm[0].tok), "vec4(1.0,(" + a + ").y*(" + b + ").y,(" + a + ").z,(" + b + ").w)");
                break;
            }
            case 18: assign(dst(prm[0].tok), "mix(" + S(3) + "," + S(2) + "," + S(1) + ")"); break;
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
                    e += v3 ? "dot((" + a + ").xyz,(" + m + ").xyz)" : "dot(" + a + "," + m + ")";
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
            case 32: assign(dst(prm[0].tok), "vec4(pow(abs((" + S(1) + ").x),(" + S(2) + ").x))"); break;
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
                std::string s = "s" + std::to_string(sn);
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
            case 80: assign(dst(prm[0].tok), "mix(" + S(3) + "," + S(2) + ",vec4(greaterThan(" + S(1) + ",vec4(0.5))))"); break;
            case 88: assign(dst(prm[0].tok), "mix(" + S(3) + "," + S(2) + ",vec4(greaterThanEqual(" + S(1) + ",vec4(0.0))))"); break;
            case 90: assign(dst(prm[0].tok), "vec4(dot((" + S(1) + ").xy,(" + S(2) + ").xy)+(" + S(3) + ").x)"); break;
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
        if (ps) g << "uniform vec4 pc[224];\nuniform ivec4 pci[16];\nuniform bool pcb[16];\n";
        else g << "uniform vec4 c[256];\nuniform ivec4 ci[16];\nuniform bool cb[16];\n";
        if (!ps) g << "uniform vec4 k_posfix;\nuniform int k_bgra;\n";
        else g << "uniform int k_atfunc;\nuniform float k_atref;\n";
        for (auto& [s, ty] : sampler_type)
            g << "uniform " << (ty == 3 ? "samplerCube" : ty == 4 ? "highp sampler3D" : "sampler2D") << " s" << s << ";\n";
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
                g << "vec4 o_pos; vec4 o_fog; vec4 o_psize; vec4 o_d0; vec4 o_d1;\n";
                for (int k = 0; k < 8; ++k) g << "vec4 o_t" << k << ";\n";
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
        if (!ps)
            for (auto& [reg, sem] : in_sem)
                g << "  v" << reg << " = ((k_bgra >> " << reg << ") & 1) != 0 ? a_v" << reg << ".zyxw : a_v" << reg << ";\n";
        if (ps) {
            for (auto& [reg, sem] : in_sem) {
                std::string nm = reg >= 100 ? "t" + std::to_string(reg - 100) : "v" + std::to_string(reg);
                g << "  " << nm << " = " << varying_name(sem.first, sem.second) << ";\n";
            }
            if (uses_vpos) g << "  k_vpos = vec4(gl_FragCoord.xy, 0.0, 0.0);\n";
            if (uses_vface) g << "  k_vface = vec4(gl_FrontFacing ? -1.0 : 1.0);\n";
            g << "  oC0 = vec4(0.0);\n";
        }
        g << body.str();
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
                g << "  " << varying_name(10, 0) << " = o_d0;\n  " << varying_name(10, 1) << " = o_d1;\n";
                for (int k = 0; k < 8; ++k) g << "  " << varying_name(5, k) << " = o_t" << k << ";\n";
                g << "  " << varying_name(11, 0) << " = o_fog;\n";
            }
            g << "  vec4 P = " << pos << ";\n";
            g << "  P.xy += k_posfix.xy * P.w;\n  P.y *= k_posfix.z;\n  P.z = P.z * 2.0 - P.w;\n  gl_Position = P;\n";
        } else {
            if (writes_depth) g << "  gl_FragDepth = o_depth.x;\n";
            g << "  if (k_atfunc != 8) {\n    float a = floor(clamp(oC0.a,0.0,1.0)*255.0+0.5); float r = k_atref;\n"
                 "    bool pass = k_atfunc==2 ? a<r : k_atfunc==3 ? a==r : k_atfunc==4 ? a<=r : k_atfunc==5 ? a>r :"
                 " k_atfunc==6 ? a!=r : k_atfunc==7 ? a>=r : false;\n    if (!pass) discard;\n  }\n";
        }
        g << "}\n";
        return g.str();
    }
};

} // namespace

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
    o.ok = true;
    return o;
}

} // namespace krt
