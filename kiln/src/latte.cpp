#include "kiln/latte.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
namespace kiln {
namespace {
uint32_t be(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
template <class... A> std::string fmt(const char* f, A... a) {
    char b[512];
    snprintf(b, sizeof b, f, a...);
    return b;
}
const char* const CH = "xyzw";

struct Src { int sel = 0, chan = 0; bool rel = false, neg = false, abs = false; uint32_t lit = 0; };
struct Alu {
    int op = 0;
    bool op3 = false, write = false, clamp = false, exec = false, trans = false;
    int omod = 0, dst = 0, dchan = 0, index = 0;
    Src s[3];
};

struct Translator {
    bool vs;
    const LatteOptions& o;
    std::vector<uint32_t> q;
    LatteShader r;
    std::string body, bad;
    bool ints = false;      // the registers hold whole numbers somewhere: keep bits rather than floats
    bool uses_cube = false, uses_ar = false;
    bool indexed = false;   // registers are reached by number: they have to be an array
    int gprs = 1, maxcf = -1;
    std::map<int, LatteTexture> tex;
    std::map<int, LatteTexture::Kind> kinds;
    std::vector<int> braces;    // for each pushed mask, the ifs opened under it
    int depth = 1;
    std::set<int> colours;
    bool depth_out = false, point = false;

    Translator(bool v, const LatteOptions& op) : vs(v), o(op) {}
    void fail(const std::string& s) { if (bad.empty()) bad = s; }
    void line(const std::string& s) { body.append((size_t)depth * 2, ' '); body += s; body += '\n'; }

    // ---- reading registers
    std::string reg(int n, int ch) { gprs = std::max(gprs, n + 1); return fmt("r%d.%c", n, CH[ch]); }
    std::string raw(const Src& s, const Alu& a, bool as_int) {
        auto f = [&](const std::string& bits_expr, bool expr_is_int) -> std::string {
            if (expr_is_int == as_int) return bits_expr;
            return (as_int ? "floatBitsToInt(" : "intBitsToFloat(") + bits_expr + ")";
        };
        if (s.sel < 128) {
            if (s.rel) {
                if (a.index > 3) { fail("loop index"); return "0"; }
                indexed = true;
                reg(s.sel, s.chan);
                return f(fmt("R[clamp(%d+ar.%c,0,RN)].%c", s.sel, CH[a.index], CH[s.chan]), ints);
            }
            return f(reg(s.sel, s.chan), ints);
        }
        if (s.sel >= 256) {
            int n = s.sel - 256;
            if (s.rel) {
                if (a.index > 3) { fail("loop index"); return "0"; }
                maxcf = 255;
                return f(fmt("c%c[%d+ar.%c].%c", vs ? 'v' : 'p', n, CH[a.index], CH[s.chan]), false);
            }
            maxcf = std::max(maxcf, n);
            return f(fmt("c%c[%d].%c", vs ? 'v' : 'p', n, CH[s.chan]), false);
        }
        switch (s.sel) {
        case 248: return as_int ? "0" : "0.0";
        case 249: return as_int ? "0x3f800000" : "1.0";
        case 250: return as_int ? "1" : "intBitsToFloat(1)";
        case 251: return as_int ? "-1" : "intBitsToFloat(-1)";
        case 252: return as_int ? "0x3f000000" : "0.5";
        case 253: {
            if (as_int) return s.lit == 0x80000000u ? "(-2147483647-1)" : fmt("%d", (int32_t)s.lit);
            float v;
            memcpy(&v, &s.lit, 4);
            uint32_t e = s.lit >> 23 & 255;
            if (e == 255 || (e == 0 && (s.lit & 0x7fffff))) return fmt("intBitsToFloat(%d)", (int32_t)s.lit);
            std::string t = fmt("%.9g", (double)v);
            if (t.find_first_of(".e") == std::string::npos) t += ".0";
            return v < 0 ? "(" + t + ")" : t;
        }
        case 254: return f(fmt("pv.%c", CH[s.chan]), ints);
        case 255: return f("ps", ints);
        }
        fail(fmt("operand %d", s.sel));
        return "0";
    }
    std::string F(const Src& s, const Alu& a) {
        std::string x = raw(s, a, false);
        if (s.abs) x = "abs(" + x + ")";
        if (s.neg) x = "(-" + x + ")";
        return x;
    }
    std::string I(const Src& s, const Alu& a) {
        if (s.neg || s.abs) return "floatBitsToInt(" + F(s, a) + ")";
        return raw(s, a, true);
    }

    static bool trans_only(int op) { return (op >= 0x61 && op <= 0x79) || (op >= 0x18 && op <= 0x18 && false); }
    static bool is_pred(int op) { return (op >= 0x20 && op <= 0x23) || (op >= 0x42 && op <= 0x45) || op == 0x1e || op == 0x1f; }
    static bool int_op(const Alu& a) {
        if (a.op3) return a.op >= 0x1c && a.op <= 0x1e;
        int p = a.op;
        return (p >= 0x0c && p <= 0x0f) || p == 0x18 || p == 0x1e || p == 0x1f || (p >= 0x30 && p <= 0x49) || (p >= 0x6b && p <= 0x6d) || (p >= 0x70 && p <= 0x79);
    }

    // ---- one instruction group: everything is read before anything is written
    std::string cmp(const Alu& a, const char* rel, bool i) { return i ? I(a.s[0], a) + rel + I(a.s[1], a) : F(a.s[0], a) + rel + F(a.s[1], a); }
    void group(std::vector<Alu>& g) {
        std::string pred, kill, ar;
        std::map<int, std::string> val;     // slot (0..3 vector, 4 scalar) -> expression
        std::map<int, bool> isint;
        std::string dot;
        for (size_t k = 0; k < g.size(); ++k) {
            Alu& a = g[k];
            int slot = a.trans ? 4 : a.dchan;
            std::string e;
            bool i = false;
            auto x = [&](int n) { return F(a.s[n], a); };
            auto y = [&](int n) { return I(a.s[n], a); };
            auto two = [&](const char* fn) { return std::string(fn) + "(" + x(0) + "," + x(1) + ")"; };
            auto one = [&](const char* fn) { return std::string(fn) + "(" + x(0) + ")"; };
            auto iop = [&](const char* p) { i = true; return "(" + y(0) + p + y(1) + ")"; };
            auto uop = [&](const char* p) { i = true; return "int(uint(" + y(0) + ")" + p + "uint(" + y(1) + "))"; };
            auto setf = [&](const char* p) { return "(" + cmp(a, p, false) + "?1.0:0.0)"; };
            auto seti = [&](const char* p, bool in) { i = true; return "(" + cmp(a, p, in) + "?-1:0)"; };
            auto dp = [&] {     // four instructions, one result
                if (dot.empty()) {
                    dot = fmt("d%d", (int)body.size());
                    std::string s;
                    for (auto& b : g) if (!b.op3 && !b.trans && b.op == a.op) s += (s.empty() ? "" : "+") + F(b.s[0], b) + "*" + F(b.s[1], b);
                    line("float " + dot + "=" + s + ";");
                }
                return dot;
            };
            if (a.op3) switch (a.op) {
                case 0x10: case 0x14: e = x(0) + "*" + x(1) + "+" + x(2); break;
                case 0x11: case 0x15: e = "(" + x(0) + "*" + x(1) + "+" + x(2) + ")*2.0"; break;
                case 0x12: case 0x16: e = "(" + x(0) + "*" + x(1) + "+" + x(2) + ")*4.0"; break;
                case 0x13: case 0x17: e = "(" + x(0) + "*" + x(1) + "+" + x(2) + ")*0.5"; break;
                case 0x18: case 0x19: case 0x1a: {
                    const char* rel = a.op == 0x18 ? "==0.0" : a.op == 0x19 ? ">0.0" : ">=0.0";
                    i = ints;
                    e = "(" + x(0) + rel + "?" + (i ? y(1) : x(1)) + ":" + (i ? y(2) : x(2)) + ")";
                    break;
                }
                case 0x1c: case 0x1d: case 0x1e:
                    i = true;
                    e = "(" + y(0) + (a.op == 0x1c ? "==0" : a.op == 0x1d ? ">0" : ">=0") + "?" + y(1) + ":" + y(2) + ")";
                    break;
                default: fail(fmt("op3 %02X", a.op)); e = "0.0";
            } else switch (a.op) {
                case 0x00: e = x(0) + "+" + x(1); break;
                case 0x01: case 0x02: e = x(0) + "*" + x(1); break;
                case 0x03: case 0x05: e = two("max"); break;
                case 0x04: case 0x06: e = two("min"); break;
                case 0x08: e = setf("=="); break;
                case 0x09: e = setf(">"); break;
                case 0x0a: e = setf(">="); break;
                case 0x0b: e = setf("!="); break;
                case 0x0c: e = seti("==", false); break;
                case 0x0d: e = seti(">", false); break;
                case 0x0e: e = seti(">=", false); break;
                case 0x0f: e = seti("!=", false); break;
                case 0x10: e = one("fract"); break;
                case 0x11: e = one("trunc"); break;
                case 0x12: e = one("ceil"); break;
                case 0x13: e = one("roundEven"); break;
                case 0x14: e = one("floor"); break;
                case 0x15: case 0x16: case 0x18: {
                    std::string v = a.op == 0x18 ? y(0) : a.op == 0x16 ? "int(floor(" + x(0) + "))" : "int(floor(" + x(0) + "+0.5))";
                    ar += fmt("nar.%c=", CH[a.dchan]) + "clamp(" + v + ",-256,255);";
                    uses_ar = true;
                    i = ints;
                    e = i ? y(0) : x(0);
                    break;
                }
                case 0x19:
                    i = ints && !a.clamp && !a.omod && !a.s[0].neg && !a.s[0].abs;
                    e = i ? y(0) : x(0);
                    break;
                case 0x1a: continue;
                case 0x20: case 0x21: case 0x22: case 0x23: {
                    static const char* const rel[] = {"==", ">", ">=", "!="};
                    pred = cmp(a, rel[a.op - 0x20], false);
                    e = "(" + pred + "?1.0:0.0)";
                    break;
                }
                case 0x42: case 0x43: case 0x44: case 0x45: {
                    static const char* const rel[] = {"==", ">", ">=", "!="};
                    pred = cmp(a, rel[a.op - 0x42], true);
                    e = "(" + pred + "?1.0:0.0)";
                    break;
                }
                case 0x2c: case 0x2d: case 0x2e: case 0x2f: case 0x46: case 0x47: case 0x48: case 0x49: {
                    static const char* const rel[] = {"==", ">", ">=", "!="};
                    bool in = a.op >= 0x46;
                    kill += (kill.empty() ? "" : "||") + cmp(a, rel[in ? a.op - 0x46 : a.op - 0x2c], in);
                    e = "0.0";
                    break;
                }
                case 0x30: e = iop("&"); break;
                case 0x31: e = iop("|"); break;
                case 0x32: e = iop("^"); break;
                case 0x33: i = true; e = "(~" + y(0) + ")"; break;
                case 0x34: e = iop("+"); break;
                case 0x35: e = iop("-"); break;
                case 0x36: i = true; e = "max(" + y(0) + "," + y(1) + ")"; break;
                case 0x37: i = true; e = "min(" + y(0) + "," + y(1) + ")"; break;
                case 0x3a: e = seti("==", true); break;
                case 0x3b: e = seti(">", true); break;
                case 0x3c: e = seti(">=", true); break;
                case 0x3d: e = seti("!=", true); break;
                case 0x50: case 0x51: e = dp(); break;
                case 0x52: {
                    if (dot.empty()) {
                        dot = fmt("d%d", (int)body.size());
                        std::string s[4];
                        for (auto& b : g) if (!b.op3 && !b.trans && b.op == 0x52) s[b.dchan] = F(b.s[0], b);
                        if (s[0].empty() || s[2].empty() || s[3].empty()) { fail("cube"); s[0] = s[2] = s[3] = "0.0"; }
                        line("vec4 " + dot + "=cubef(vec3(" + s[2] + "," + s[3] + "," + s[0] + "));");
                        uses_cube = true;
                    }
                    e = dot + "." + CH[a.dchan];
                    break;
                }
                case 0x61: e = one("exp2"); break;
                case 0x62: e = "max(log2(" + x(0) + "),-3.402823466e38)"; break;
                case 0x63: e = one("log2"); break;
                case 0x64: case 0x65: case 0x66: e = one("rcp"); break;
                case 0x67: case 0x68: case 0x69: e = one("rsq"); break;
                case 0x6a: e = one("sqrt"); break;
                case 0x6b: i = true; e = "int(" + x(0) + ")"; break;
                case 0x6c: e = "float(" + y(0) + ")"; break;
                case 0x6d: e = "float(uint(" + y(0) + "))"; break;
                case 0x6e: e = "sin(" + x(0) + "*6.283185307)"; break;
                case 0x6f: e = "cos(" + x(0) + "*6.283185307)"; break;
                case 0x70: e = iop(">>"); break;
                case 0x71: e = uop(">>"); break;
                case 0x72: e = iop("<<"); break;
                case 0x73: case 0x75: e = iop("*"); break;
                case 0x79: i = true; e = "int(uint(" + x(0) + "))"; break;
                default: fail(fmt("op2 %02X", a.op)); e = "0.0";
            }
            if (!i) {
                if (a.omod) e = "(" + e + (a.omod == 1 ? ")*2.0" : a.omod == 2 ? ")*4.0" : ")*0.5");
                if (a.clamp) e = "clamp(" + e + ",0.0,1.0)";
            }
            val[slot] = e;
            isint[slot] = i;
        }
        // results become this group's PV/PS, then go to the registers
        std::string dst;
        for (auto& v : val) {
            std::string e = v.second;
            if (isint[v.first] != ints) e = (ints ? "floatBitsToInt(" : "intBitsToFloat(") + e + ")";
            line((v.first == 4 ? std::string("ns=") : fmt("nv.%c=", CH[v.first])) + e + ";");
        }
        if (!ar.empty()) line(ar);
        if (!val.empty()) line("pv=nv;ps=ns;");
        if (!ar.empty()) line("ar=nar;");
        for (auto& a : g)
            if (a.write && !(a.op == 0x1a && !a.op3)) line(reg(a.dst, a.dchan) + (a.trans ? std::string("=ps;") : fmt("=pv.%c;", CH[a.dchan])));
        if (!kill.empty()) {
            if (vs) fail("kill in a vertex shader");
            line("if(" + kill + ")discard;");
        }
        if (!pred.empty()) {
            // read again after the writes would be wrong: work it out from the result, which is 1 or 0
            for (auto& a : g) if (!a.op3 && is_pred(a.op)) pred = (a.trans ? std::string("ps") : fmt("pv.%c", CH[a.dchan])) + (ints ? "!=0" : "!=0.0");
            opened = pred;
        }
    }
    std::string opened;

    // ---- a run of ALU groups. after a predicate, the rest of the run is under it
    void alu(uint32_t at, int count, int kind) {
        size_t p = at * 2u, e = p + count * 2u;
        bool brk = kind == 0xE;
        if (kind == 9) braces.push_back(0);
        while (p < e && p + 1 < q.size()) {
            std::vector<Alu> g;
            bool last = false;
            int lits = 0;
            bool used[4] = {};
            while (!last && p < e && p + 1 < q.size()) {
                uint32_t u = q[p], v = q[p + 1];
                p += 2;
                Alu a;
                auto src = [&](int n, uint32_t w, int sh) {
                    a.s[n].sel = w >> sh & 511; a.s[n].rel = w >> (sh + 9) & 1; a.s[n].chan = w >> (sh + 10) & 3; a.s[n].neg = w >> (sh + 12) & 1;
                    if (a.s[n].sel == 253) lits = std::max(lits, a.s[n].chan + 1);
                };
                src(0, u, 0);
                src(1, u, 13);
                a.index = u >> 26 & 7;
                if (u >> 29 & 3) fail("predicated instruction");
                last = u >> 31;
                a.op3 = (v >> 15 & 7) != 0;
                if (a.op3) { src(2, v, 0); a.op = v >> 13 & 31; a.write = true; }
                else {
                    a.s[0].abs = v & 1; a.s[1].abs = v >> 1 & 1;
                    a.write = v >> 4 & 1; a.omod = v >> 5 & 3; a.op = v >> 7 & 2047;
                }
                a.dst = v >> 21 & 127;
                if (v >> 28 & 1) fail("indexed result");
                a.dchan = v >> 29 & 3;
                a.clamp = v >> 31;
                a.trans = used[a.dchan] || (!a.op3 && trans_only(a.op));
                if (!a.trans) used[a.dchan] = true;
                g.push_back(a);
            }
            for (auto& a : g) for (auto& s : a.s) if (s.sel == 253 && p + s.chan < q.size()) s.lit = q[p + s.chan];
            p += (lits + 1) / 2 * 2;
            opened.clear();
            group(g);
            if (!opened.empty()) {
                if (brk) line("if(!(" + opened + "))break;");
                else {
                    if (braces.empty()) { fail("predicate without a push"); braces.push_back(0); }
                    line("if(" + opened + "){");
                    ++depth;
                    ++braces.back();
                }
            }
        }
        if (kind == 0xA) pop(1);
        if (kind == 0xB) pop(2);
    }
    void pop(int n) {
        while (n--) {
            if (braces.empty()) { fail("pop of nothing"); return; }
            for (int k = braces.back(); k > 0; --k) { --depth; line("}"); }
            braces.pop_back();
        }
    }
    static std::string pick(const std::string& v, const int* sel, int n, const char* zero, const char* oneS) {
        // a swizzle that can also ask for 0 and 1
        bool plain = true;
        std::string s;
        for (int k = 0; k < n; ++k) { if (sel[k] > 3) plain = false; else s += CH[sel[k]]; }
        if (plain) return v + "." + s;
        s.clear();
        for (int k = 0; k < n; ++k) s += (k ? "," : "") + (sel[k] < 4 ? v + "." + CH[sel[k]] : std::string(sel[k] == 5 ? oneS : zero));
        return s;
    }
    void fetch(uint32_t at, int count) {
        for (size_t p = at * 2u; count-- && p + 3 < q.size(); p += 4) {
            uint32_t a = q[p], b = q[p + 1], d = q[p + 2];
            int op = a & 31, res = a >> 8 & 255, sr = a >> 16 & 127, ds = b & 127;
            if ((a >> 23 & 1) || (b >> 7 & 1)) fail("indexed fetch");
            int dsel[4] = {(int)(b >> 9 & 7), (int)(b >> 12 & 7), (int)(b >> 15 & 7), (int)(b >> 18 & 7)};
            int ssel[4] = {(int)(d >> 20 & 7), (int)(d >> 23 & 7), (int)(d >> 26 & 7), (int)(d >> 29 & 7)};
            int bias = (int)(b >> 21 & 127);
            if (bias & 64) bias -= 128;
            if (d & 0x7fff) fail("texel offset");
            if ((b >> 28) != 15) fail("unnormalised coordinates");
            bool cmpf = op >= 0x18 && op <= 0x1b;
            int mode = cmpf ? op - 0x18 : op - 0x10;    // 0 plain, 1 at a level, 2 with a bias, 3 level 0
            if (mode < 0 || mode > 3) { fail(fmt("fetch %02X", op)); continue; }
            if (vs && mode != 1) mode = 3;
            LatteTexture& t = tex[res];
            t.unit = res;
            t.sampler = d >> 15 & 31;
            t.kind = kinds.count(res) ? kinds[res] : LatteTexture::D2;
            if (cmpf) t.compare = true;
            gprs = std::max(gprs, std::max(sr, ds) + 1);
            std::string s = ints ? fmt("intBitsToFloat(r%d)", sr) : fmt("r%d", sr);
            line("{vec4 t=" + s + ";");
            int n = t.kind == LatteTexture::D1 ? 1 : t.kind == LatteTexture::D2 ? 2 : 3;
            std::string co = pick("t", ssel, n, "0.0", "1.0");
            if (n == 1) co = "vec2(" + co + ",0.5)"; else co = fmt("vec%d(", n) + co + ")";
            if (t.kind == LatteTexture::Cube) { co = "cuber(" + co + ")"; uses_cube = true; }
            if (cmpf) {
                int w[1] = {ssel[3]};
                co = fmt("vec%d(", std::max(n, 2) + 1) + co + "," + pick("t", w, 1, "0.0", "1.0") + ")";
            }
            std::string lod;
            int w[1] = {ssel[3]};
            std::string name = fmt("tx%d", res), e;
            if (mode == 1) lod = pick("t", w, 1, "0.0", "1.0");
            if (mode == 2) lod = pick("t", w, 1, "0.0", "1.0");
            if (mode == 0 && bias) lod = fmt("%.4f", bias / 16.0);
            if (mode == 0 && !bias) e = "texture(" + name + "," + co + ")";
            else if (mode == 0 || mode == 2) e = "texture(" + name + "," + co + "," + lod + ")";
            else if (mode == 1) e = "textureLod(" + name + "," + co + "," + lod + ")";
            else e = "textureLod(" + name + "," + co + ",0.0)";
            line(cmpf ? "vec4 u=vec4(" + e + ",0.0,0.0,1.0);" : "vec4 u=" + e + ";");
            std::string set;
            for (int k = 0; k < 4; ++k) {
                if (dsel[k] == 7) continue;
                std::string v = dsel[k] < 4 ? fmt("u.%c", CH[dsel[k]]) : dsel[k] == 5 ? "1.0" : "0.0";
                set += fmt("r%d.%c=", ds, CH[k]) + (ints ? "floatBitsToInt(" + v + ")" : v) + ";";
            }
            line(set + "}");
        }
    }
    std::vector<int> out_sem;
    void emit(uint32_t a, uint32_t b) {
        int base = a & 0x1fff, type = a >> 13 & 3, g = a >> 15 & 127, n = (b >> 17 & 15) + 1;
        int sel[4] = {(int)(b & 7), (int)(b >> 3 & 7), (int)(b >> 6 & 7), (int)(b >> 9 & 7)};
        if (a >> 22 & 1) fail("indexed export");
        for (int k = 0; k < n; ++k, ++g, ++base) {
            gprs = std::max(gprs, g + 1);
            std::string v = "vec4(" + pick(ints ? fmt("intBitsToFloat(r%d)", g) : fmt("r%d", g), sel, 4, "0.0", "1.0") + ")";
            if (type == 1) {
                if (base == 60) line("gl_Position=" + v + ";");
                else if (base == 61) { point = true; line("gl_PointSize=" + v + ".x;"); }
                else fail(fmt("position export %d", base));
            } else if (type == 2) {
                if (base >= (int)out_sem.size()) continue;      // nobody can read it
                line(fmt("v%d=", out_sem[base]) + v + ";");
            } else if (type == 0) {
                if (base == 61) { depth_out = true; line("gl_FragDepth=" + v + ".x;"); }
                else if (base < 8) { colours.insert(base); line(fmt("o%d=", base) + v + ";"); }
                else fail(fmt("pixel export %d", base));
            }
        }
    }
    void flow() {
        size_t i = 0;
        for (int guard = 0; i + 1 < q.size() && guard < 4096; ++guard) {
            uint32_t a = q[i], b = q[i + 1];
            i += 2;
            int op = b >> 23 & 127;
            if (op >= 0x40) {
                if ((a >> 30) || (b & 3)) fail("uniform block");
                alu(a & 0x3fffff, (b >> 18 & 127) + 1, b >> 26 & 15);
                continue;
            }
            int count = b >> 10 & 7, npop = b & 7;
            if (b >> 19 & 1) count |= 8;
            switch (op) {
            case 0x00: case 0x0a: case 0x13: break;      // nothing; a jump only skips what nobody runs; the fetch shader
            case 0x01: fetch(a, count + 1); break;
            case 0x04: case 0x05: case 0x06: case 0x07:
                if (op == 5) { --depth; line("}"); }
                else { line("for(int l=0;l<4096;++l){"); ++depth; }
                break;
            case 0x09: line("break;"); break;
            case 0x08: line("continue;"); break;
            case 0x0b: braces.push_back(0); break;
            case 0x0d:
                if (braces.empty() || braces.back() != 1) { fail("else"); break; }
                --depth; line("}else{"); ++depth;
                break;
            case 0x0e: pop(npop ? npop : 1); break;
            case 0x27: case 0x28: emit(a, b); break;
            default: fail(fmt("flow %02X", op));
            }
            if (b >> 21 & 1) break;
        }
        if (depth != 1) fail("unbalanced flow");
    }
    void scan() {   // does anything treat a register as a whole number?
        size_t i = 0;
        while (i + 1 < q.size()) {
            uint32_t a = q[i], b = q[i + 1];
            i += 2;
            if ((b >> 23 & 127) >= 0x40) {
                size_t p = (a & 0x3fffff) * 2u, e = p + ((b >> 18 & 127) + 1) * 2u;
                int lits = 0;
                while (p < e && p + 1 < q.size()) {
                    uint32_t u = q[p], v = q[p + 1];
                    p += 2;
                    Alu x;
                    x.op3 = (v >> 15 & 7) != 0;
                    x.op = x.op3 ? v >> 13 & 31 : v >> 7 & 2047;
                    if (int_op(x)) ints = true;
                    if ((u & 511) == 253) lits = std::max(lits, (int)(u >> 10 & 3) + 1);
                    if ((u >> 13 & 511) == 253) lits = std::max(lits, (int)(u >> 23 & 3) + 1);
                    if (x.op3 && (v & 511) == 253) lits = std::max(lits, (int)(v >> 10 & 3) + 1);
                    if (u >> 31) { p += (lits + 1) / 2 * 2; lits = 0; }
                }
            } else if (b >> 21 & 1) break;
        }
    }
    void head(std::string& s) {
        s = o.es ? "#version 320 es\nprecision highp float;precision highp int;precision highp sampler2D;precision highp sampler2DShadow;precision highp samplerCube;precision highp sampler3D;precision highp sampler2DArray;\n" : "#version 450\n";
        if (maxcf >= 0) s += fmt("layout(std140,binding=%d) uniform U%c{vec4 c%c[%d];};\n", vs ? 0 : 1, vs ? 'V' : 'P', vs ? 'v' : 'p', maxcf + 1);
        for (auto& t : tex) {
            static const char* const k[] = {"sampler2D", "sampler2D", "sampler2DArray", "sampler3D", "samplerCube"};
            s += fmt("layout(binding=%d) uniform %s%s tx%d;\n", t.first + (vs ? 16 : 0), k[t.second.kind], t.second.compare ? "Shadow" : "", t.first);
            r.textures.push_back(t.second);
        }
        // the chip's "clamped" infinities: anything times zero stays zero
        s += "float rcp(float x){return x==0.0?3.402823466e38:1.0/x;}\nfloat rsq(float x){return x==0.0?3.402823466e38:inversesqrt(x);}\n";
        if (uses_cube)
            s += "vec4 cubef(vec3 d){vec3 a=abs(d);if(a.z>=a.x&&a.z>=a.y)return vec4(-d.y,d.z<0.0?-d.x:d.x,2.0*d.z,d.z<0.0?5.0:4.0);"
                 "if(a.y>=a.x)return vec4(d.y<0.0?-d.z:d.z,d.x,2.0*d.y,d.y<0.0?3.0:2.0);return vec4(-d.y,d.x<0.0?d.z:-d.z,2.0*d.x,d.x<0.0?1.0:0.0);}\n"
                 "vec3 cuber(vec3 c){vec2 s=(c.xy-1.5)*2.0;int f=int(c.z+0.5);if(f==0)return vec3(1.0,-s.y,-s.x);if(f==1)return vec3(-1.0,-s.y,s.x);"
                 "if(f==2)return vec3(s.x,1.0,s.y);if(f==3)return vec3(s.x,-1.0,-s.y);if(f==4)return vec3(s.x,-s.y,1.0);return vec3(-s.x,-s.y,-1.0);}\n";
        r.uniforms = maxcf + 1;
    }
    // with an array the declarations made for the inputs become plain assignments
    std::string array(std::string init) {
        if (!indexed) return init;
        const char* v = ints ? "ivec4" : "vec4";
        std::string d, from = fmt("  %s r", v);
        for (size_t at; (at = init.find(from)) != std::string::npos;) init.replace(at, from.size(), "  r");
        d = fmt("#undef RN\n#define RN %d\n", gprs - 1);
        for (int k = 0; k < gprs; ++k) d += fmt("#define r%d R[%d]\n", k, k);
        return d + fmt("  %s R[%d];for(int k=0;k<%d;++k)R[k]=%s(0);\n", v, gprs, gprs, v) + init;
    }
    std::string registers(const std::set<int>& given) {
        std::string s;
        const char* v = ints ? "ivec4" : "vec4";
        if (indexed) return s + fmt("  %s pv=%s(0),nv=%s(0);%s ps=%s(0),ns=%s(0);\n  ivec4 ar=ivec4(0),nar=ivec4(0);\n", v, v, v, ints ? "int" : "float", ints ? "int" : "float", ints ? "int" : "float");
        for (int k = 0; k < gprs; ++k) if (!given.count(k)) s += fmt("  %s r%d=%s(0);\n", v, k, v);
        s += fmt("  %s pv=%s(0),nv=%s(0);%s ps=%s(0),ns=%s(0);\n", v, v, v, ints ? "int" : "float", ints ? "int" : "float", ints ? "int" : "float");
        if (uses_ar) s += "  ivec4 ar=ivec4(0),nar=ivec4(0);\n";
        return s;
    }
};
void load(Translator& t, const uint8_t* p, size_t n, const std::vector<LatteTexture>& kinds) {
    t.q.resize(n / 4);
    for (size_t k = 0; k < t.q.size(); ++k) t.q[k] = (uint32_t)p[4 * k] | p[4 * k + 1] << 8 | p[4 * k + 2] << 16 | (uint32_t)p[4 * k + 3] << 24;
    for (auto& k : kinds) t.kinds[k.unit] = k.kind;
}
}

LatteShader latte_vertex(const uint8_t* regs, const uint8_t* program, size_t size, const LatteOptions& o, const std::vector<LatteTexture>& kinds) {
    Translator t(true, o);
    load(t, program, size, kinds);
    auto R = [&](int k) { return be(regs + 4 * k); };
    // 0 resources, 1 primitive id, 2 output config, 3 number of output id words, 4..13 output ids, 14 output control,
    // 15 semantic clear, 16 number of inputs, 17..48 inputs
    int params = (int)(R(2) >> 1 & 31) + 1;
    for (int k = 0; k < params && k < 40; ++k) {
        int id = R(4 + k / 4) >> (8 * (k % 4)) & 255;
        t.out_sem.push_back(id);
    }
    t.scan();
    t.flow();
    std::string s;
    t.head(s);
    std::set<int> given;
    std::string init;
    for (uint32_t k = 0; k < R(16) && k < 32; ++k) {
        int id = R(17 + k) & 255;
        if (id == 255) continue;
        bool in = id < 32 && (o.int_attributes >> id & 1);
        s += fmt("layout(location=%d) in %s a%d;\n", id, in ? "ivec4" : "vec4", id);
        t.gprs = std::max(t.gprs, (int)k + 2);
        given.insert(k + 1);
        std::string v = fmt("a%d", id);
        if (in != t.ints) v = (in ? "intBitsToFloat(" : "floatBitsToInt(") + v + ")";
        init += fmt("  %s r%d=", t.ints ? "ivec4" : "vec4", (int)k + 1) + v + ";\n";
        t.r.inputs.push_back((uint8_t)id);
    }
    std::set<int> sem(t.out_sem.begin(), t.out_sem.end());
    sem.erase(255);
    for (int id : sem) { s += fmt("out vec4 v%d;\n", id); t.r.outputs.push_back((uint8_t)id); }
    if (std::count(t.out_sem.begin(), t.out_sem.end(), 255)) s += "vec4 v255;\n";
    given.insert(0);
    init += t.ints ? "  ivec4 r0=ivec4(VID,IID,0,0);\n" : "  vec4 r0=intBitsToFloat(ivec4(VID,IID,0,0));\n";
    s += "#define VID gl_VertexID\n#define IID gl_InstanceID\nvoid main(){\n" + t.array(init) + t.registers(given) + t.body + "}\n";
    if (t.bad.empty()) t.r.glsl = s; else t.r.error = t.bad;
    return t.r;
}

LatteShader latte_pixel(const uint8_t* regs, const uint8_t* program, size_t size, const LatteOptions& o, const std::vector<LatteTexture>& kinds) {
    Translator t(false, o);
    load(t, program, size, kinds);
    auto R = [&](int k) { return be(regs + 4 * k); };
    // 0 resources, 1 exports, 2 and 3 input control, 4 number of inputs, 5..36 inputs, 37.. output masks and controls
    uint32_t c0 = R(2), c1 = R(3);
    t.scan();
    t.flow();
    std::string s, init;
    t.head(s);
    std::set<int> given;
    int n = c0 & 63;
    std::set<int> declared;
    for (int k = 0; k < n && k < 32; ++k) {
        uint32_t c = R(5 + k);
        int id = c & 255;
        bool have = !o.varyings || std::count(o.varyings->begin(), o.varyings->end(), id);
        static const char* const def[] = {"vec4(0.0,0.0,0.0,0.0)", "vec4(0.0,0.0,0.0,1.0)", "vec4(1.0,1.0,1.0,0.0)", "vec4(1.0,1.0,1.0,1.0)"};
        std::string v = have ? fmt("v%d", id) : def[c >> 8 & 3];
        if (have && declared.insert(id).second) { s += fmt("in vec4 v%d;\n", id); t.r.inputs.push_back((uint8_t)id); }
        t.gprs = std::max(t.gprs, k + 1);
        given.insert(k);
        init += fmt("  %s r%d=", t.ints ? "ivec4" : "vec4", k) + (t.ints ? "floatBitsToInt(" + v + ")" : v) + ";\n";
    }
    auto extra = [&](int g, const std::string& v) {     // the pixel's own position, which side it's on
        std::string e = t.ints ? "floatBitsToInt(" + v + ")" : v;
        if (given.insert(g).second) { t.gprs = std::max(t.gprs, g + 1); init += fmt("  %s r%d=", t.ints ? "ivec4" : "vec4", g) + e + ";\n"; }
        else init += fmt("  r%d=", g) + e + ";\n";
    };
    if (c0 >> 8 & 1) extra(c0 >> 10 & 31, "vec4(gl_FragCoord.xyz,1.0/gl_FragCoord.w)");
    if (c1 >> 8 & 1) extra(c1 >> 12 & 31, "vec4(gl_FrontFacing?1.0:-1.0,0.0,0.0,0.0)");
    for (int k : t.colours) { s += fmt("layout(location=%d) out vec4 o%d;\n", k, k); t.r.outputs.push_back((uint8_t)k); }
    s += "void main(){\n" + t.array(init) + t.registers(given) + t.body + "}\n";
    if (t.bad.empty()) t.r.glsl = s; else t.r.error = t.bad;
    return t.r;
}
}
