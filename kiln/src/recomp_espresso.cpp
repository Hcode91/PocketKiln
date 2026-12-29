// PocketKiln - the Espresso recompiler (see recomp_espresso.h).
//
// Each guest function becomes a C function on an ESP* (registers in a struct, memory big-endian through M32/S32...).
// Branches inside a function are gotos, bl is a direct call, blr returns, anything indirect goes through esp_call.
// Where functions start isn't guessed: a Wii U executable keeps its relocations, so every pointer to code is marked,
// and Green Hills' switches are a row of branches right after the bctr, their address loaded by a marked pair.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_espresso.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace kiln {
namespace {

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}
constexpr uint32_t FALL = 0xFFFFFFFFu;   // "continue in the function at this address"

struct Func {
    uint32_t start = 0;
    std::map<uint32_t, uint32_t> insns;
    std::set<uint32_t> labels;
};

struct Ctx {
    const Rpl& e;
    RecompEspressoStats& st;
    std::set<uint32_t> starts;
    std::deque<uint32_t> todo;
    std::map<uint32_t, Func> funcs;
    std::map<uint32_t, std::vector<uint32_t>> switches;   // bctr -> its row of branches
    std::unordered_map<uint32_t, std::string> import_at;   // a relocated branch to an import -> its C name
    std::unordered_map<uint32_t, uint32_t> import_va;
    Ctx(const Rpl& r, RecompEspressoStats& s) : e(r), st(s) {}

    const uint8_t* text = nullptr;
    uint32_t word(uint32_t a) const {
        const uint8_t* p = text + (a - e.text_start);
        return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    bool code(uint32_t a) const { return (a & 3) == 0 && e.is_code(a) && a + 4 <= e.text_end; }
    void add(uint32_t a) { if (code(a) && starts.insert(a).second) todo.push_back(a); }
    uint32_t next_start(uint32_t a) const { auto i = starts.upper_bound(a); return i == starts.end() ? e.text_end : *i; }
    static int32_t bd(uint32_t w) { return (int16_t)(w & 0xFFFC); }
    static int32_t li(uint32_t w) { return (int32_t)((w & 0x03FFFFFC) << 6) >> 6; }

    static std::string c_name(const RplImport& i) {
        std::string s = "wii_";
        for (char ch : i.module + "__" + i.name) s += isalnum((unsigned char)ch) ? ch : '_';
        return s;
    }

    void prepare() {
        for (auto& s : e.secs) if (s.va == e.text_start && !s.data.empty()) text = s.data.data();
        std::unordered_map<uint32_t, std::string> imp;
        for (auto& i : e.imports) if (!i.data) imp[i.va] = c_name(i);
        std::unordered_set<uint32_t> code_ptr;
        std::unordered_map<uint32_t, std::vector<uint32_t>> loaded_at;   // code addresses made by a pair of instructions: where
        for (auto& r : e.relocs) {
            if (r.type == 10 && e.is_code(r.va)) { auto i = imp.find(r.target); if (i != imp.end()) import_at[r.va & ~3u] = i->second; }
            else if (r.type != 10 && e.is_code(r.target) && (r.target & 3) == 0) {
                code_ptr.insert(r.target);
                if (e.is_code(r.va)) loaded_at[r.target].push_back(r.va & ~3u);
            }
        }
        for (uint32_t a = e.text_start; code(a); a += 4) {
            if (word(a) != 0x4E800420) continue;
            // a switch loads the address after its bctr just before it; anything else is a tail call through a pointer
            // (what follows may well be a function whose address is taken somewhere else)
            bool sw = false, elsewhere = false;
            auto la = loaded_at.find(a + 4);
            if (la != loaded_at.end()) for (uint32_t at : la->second) (at < a && a - at <= 160 ? sw : elsewhere) = true;
            if (!sw) { st.unknown_jumps++; continue; }
            uint32_t n = 0;
            for (uint32_t b = a - 4, k = 0; k < 40 && code(b); b -= 4, ++k) {
                uint32_t w = word(b);
                if ((w >> 26) == 10) { n = (w & 0xFFFF) + 1; break; }   // cmplwi: how many there are
            }
            std::vector<uint32_t> t;
            for (uint32_t i = 0; (n == 0 || i < n) && code(a + 4 + 4 * i); ++i) {
                uint32_t w = word(a + 4 + 4 * i);
                t.push_back(a + 4 + 4 * i);
                if ((w >> 26) != 18 || (w & 1)) break;   // the last case can be the code itself
            }
            switches[a] = t;
            st.jump_tables++;
            if (!elsewhere) code_ptr.erase(a + 4);
        }
        add(e.entry);
        for (auto& x : e.exports) add(x.second);
        for (uint32_t t : code_ptr) add(t);
        for (uint32_t a = e.text_start; code(a); a += 4) {   // every call's target, before any function is walked
            uint32_t w = word(a);
            if ((w >> 26) == 18 && (w & 1) && !import_at.count(a)) add((w & 2) ? (uint32_t)li(w) : a + (uint32_t)li(w));
            else if ((w >> 26) == 16 && (w & 1) && !import_at.count(a)) { uint32_t t = (w & 2) ? (uint32_t)bd(w) : a + (uint32_t)bd(w); if (t != a + 4) add(t); }
        }
    }

    void walk(Func& f) {
        std::vector<uint32_t> work{f.start};
        uint32_t limit = next_start(f.start);
        auto to = [&](uint32_t t) { if (t >= f.start && t < limit) { f.labels.insert(t); work.push_back(t); } else add(t); };
        while (!work.empty()) {
            uint32_t a = work.back();
            work.pop_back();
            while (code(a) && !f.insns.count(a)) {
                if (a != f.start && starts.count(a)) { f.insns[a] = FALL; break; }
                uint32_t w = word(a), op = w >> 26;
                f.insns[a] = w;
                if (op == 18) {
                    if (w & 1) { a += 4; continue; }
                    if (!import_at.count(a)) to((w & 2) ? (uint32_t)li(w) : a + (uint32_t)li(w));
                    break;
                }
                if (op == 16) {
                    if (!(w & 1) && !import_at.count(a)) to((w & 2) ? (uint32_t)bd(w) : a + (uint32_t)bd(w));
                    if (((w >> 21) & 0x14) == 0x14 && !(w & 1)) break;
                    a += 4;
                    continue;
                }
                if (op == 19 && !(w & 1) && ((w >> 21) & 0x14) == 0x14) {
                    uint32_t xo = (w >> 1) & 0x3FF;
                    if (xo == 16) break;
                    if (xo == 528) {
                        auto s = switches.find(a);
                        if (s != switches.end()) for (uint32_t t : s->second) to(t);
                        break;
                    }
                }
                if (op == 31 && ((w >> 1) & 0x3FF) == 4 && ((w >> 21) & 31) == 31) break;
                a += 4;
            }
        }
    }

    void discover() {
        for (;;) {
            while (!todo.empty()) {
                uint32_t a = todo.front();
                todo.pop_front();
                Func f;
                f.start = a;
                walk(f);
                funcs[a] = std::move(f);
            }
            // a function found inside one walked before: that one is walked again, up to it
            std::vector<uint32_t> again;
            for (auto& [a, f] : funcs) {
                auto i = starts.upper_bound(a);
                if (i != starts.end()) { auto k = f.insns.find(*i); if (k != f.insns.end() && k->second != FALL) again.push_back(a); }
            }
            if (again.empty()) break;
            for (uint32_t a : again) { Func f; f.start = a; walk(f); funcs[a] = std::move(f); }
        }
    }

    // ---- emission
    static std::string R(int n) { return fmt("c->r[%d]", n); }
    static std::string RA0(int n) { return n ? R(n) : std::string("0u"); }
    static std::string F(int n) { return fmt("c->f[%d]", n); }
    static std::string P(int n) { return fmt("c->p[%d]", n); }
    static std::string name(uint32_t a) { return fmt("f_%08X", a); }
    static uint32_t mask(uint32_t mb, uint32_t me) { uint32_t x = ~0u >> mb, y = ~0u << (31 - me); return mb <= me ? x & y : x | y; }
    std::set<std::string>* decls = nullptr;

    std::string unimpl(uint32_t a, const std::string& what) {
        st.unimplemented[what]++;
        return fmt("esp_unimpl(c,0x%08Xu,\"%s\");", a, what.c_str());
    }
    static std::string cond(uint32_t bo, uint32_t bi) {
        std::string s;
        if (!(bo & 4)) s += (bo & 2) ? "--c->ctr==0" : "--c->ctr!=0";
        if (!(bo & 16)) s += fmt(s.empty() ? "%s(c->cr[%u]&%u)" : "&&%s(c->cr[%u]&%u)", (bo & 8) ? "" : "!", bi >> 2, 8u >> (bi & 3));
        return s;
    }
    std::string go(Func& f, uint32_t a, uint32_t t) {
        auto i = f.insns.find(t);
        if (i != f.insns.end() && i->second != FALL && (t == f.start || f.labels.count(t))) return fmt(t <= a ? "{ESP_BACK goto L_%08X;}" : "goto L_%08X;", t);
        if (!code(t)) return fmt("{esp_call(c,0x%08Xu);return;}", t);
        decls->insert(name(t));
        return fmt("{%s(c);return;}", name(t).c_str());
    }
    std::string call(uint32_t a, uint32_t t) {
        auto i = import_at.find(a);
        std::string n = i != import_at.end() ? i->second : name(t);
        if (i == import_at.end() && !code(t)) return fmt("esp_call(c,0x%08Xu);", t);
        decls->insert(n);
        return n + "(c);";
    }

    std::string insn(Func& f, uint32_t a, uint32_t w, bool& term) {
        term = false;
        uint32_t op = w >> 26;
        int rd = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc = (w >> 6) & 31;
        int32_t simm = (int16_t)w;
        uint32_t uimm = w & 0xFFFF;
        std::string D = R(rd), A = R(ra);
        auto rec = [&](const std::string& s) { return (w & 1) ? fmt("c->cr[0]=esp_cmps((int32_t)%s,0,c->so);", s.c_str()) : std::string(); };
        std::string ea = ra ? fmt("%s+%uu", A.c_str(), (uint32_t)simm) : fmt("%uu", (uint32_t)simm);
        auto load = [&](const char* x, bool upd) {
            return upd ? fmt("{uint32_t a_=%s;%s=a_;%s=%s;}", ea.c_str(), A.c_str(), D.c_str(), fmt(x, "a_").c_str())
                       : fmt("%s=%s;", D.c_str(), fmt(x, ea.c_str()).c_str());
        };
        auto store = [&](const char* fn, bool upd) {
            return upd ? fmt("{uint32_t a_=%s;%s(a_,%s);%s=a_;}", ea.c_str(), fn, D.c_str(), A.c_str())
                       : fmt("%s(%s,%s);", fn, ea.c_str(), D.c_str());
        };
        auto fstore = [&](const char* fn, bool upd) {
            return upd ? fmt("{uint32_t a_=%s;%s(a_,%s);%s=a_;}", ea.c_str(), fn, F(rd).c_str(), A.c_str())
                       : fmt("%s(%s,%s);", fn, ea.c_str(), F(rd).c_str());
        };
        switch (op) {
        case 3: return trap(a, rd, A, fmt("%uu", (uint32_t)simm));
        case 4: return paired(a, w);
        case 7: return fmt("%s=%s*%uu;", D.c_str(), A.c_str(), (uint32_t)simm);
        case 8: return fmt("{uint32_t a_=%s;c->ca=%uu>=a_;%s=%uu-a_;}", A.c_str(), (uint32_t)simm, D.c_str(), (uint32_t)simm);
        case 10: return fmt("c->cr[%d]=esp_cmpu(%s,%uu,c->so);", rd >> 2, A.c_str(), uimm);
        case 11: return fmt("c->cr[%d]=esp_cmps((int32_t)%s,%d,c->so);", rd >> 2, A.c_str(), simm);
        case 12: case 13: {
            std::string s = fmt("{uint32_t a_=%s,r_=a_+%uu;c->ca=r_<a_;%s=r_;}", A.c_str(), (uint32_t)simm, D.c_str());
            return op == 13 ? s + fmt("c->cr[0]=esp_cmps((int32_t)%s,0,c->so);", D.c_str()) : s;
        }
        case 14: return D + "=" + ea + ";";
        case 15: return ra ? fmt("%s=%s+0x%08Xu;", D.c_str(), A.c_str(), uimm << 16) : fmt("%s=0x%08Xu;", D.c_str(), uimm << 16);
        case 16: {
            uint32_t t = (w & 2) ? (uint32_t)bd(w) : a + (uint32_t)bd(w);
            std::string cn = cond(rd, ra), g;
            if (w & 1) {
                if (t == a + 4) return fmt("c->lr=0x%08Xu;", a + 4);
                g = fmt("{c->lr=0x%08Xu;%s}", a + 4, call(a, t).c_str());
                return cn.empty() ? g : "if(" + cn + ")" + g;
            }
            g = import_at.count(a) ? "{" + call(a, t) + "return;}" : go(f, a, t);
            if (cn.empty()) { term = true; return g; }
            return "if(" + cn + ")" + g;
        }
        case 17: return fmt("esp_syscall(c,0x%08Xu);", a);
        case 18: {
            uint32_t t = (w & 2) ? (uint32_t)li(w) : a + (uint32_t)li(w);
            if (w & 1) return fmt("c->lr=0x%08Xu;", a + 4) + call(a, t);
            term = true;
            return import_at.count(a) ? call(a, t) + "return;" : go(f, a, t);
        }
        case 19: return op19(f, a, w, term);
        case 20: { uint32_t m = mask(rc, (w >> 1) & 31);
            return fmt("%s=(esp_rotl(%s,%d)&0x%08Xu)|(%s&0x%08Xu);", A.c_str(), D.c_str(), rb, m, A.c_str(), ~m) + rec(A); }
        case 21: { uint32_t m = mask(rc, (w >> 1) & 31), me = (w >> 1) & 31;
            if (rb && rc == 0 && me == 31u - rb) return fmt("%s=%s<<%d;", A.c_str(), D.c_str(), rb) + rec(A);
            if (rb && me == 31 && rc == 32 - rb) return fmt("%s=%s>>%d;", A.c_str(), D.c_str(), rc) + rec(A);
            if (!rb) return fmt("%s=%s&0x%08Xu;", A.c_str(), D.c_str(), m) + rec(A);
            return fmt("%s=esp_rotl(%s,%d)&0x%08Xu;", A.c_str(), D.c_str(), rb, m) + rec(A); }
        case 23: return fmt("%s=esp_rotl(%s,%s)&0x%08Xu;", A.c_str(), D.c_str(), R(rb).c_str(), mask(rc, (w >> 1) & 31)) + rec(A);
        case 24: return w == 0x60000000 ? ";" : fmt("%s=%s|%uu;", A.c_str(), D.c_str(), uimm);
        case 25: return fmt("%s=%s|0x%08Xu;", A.c_str(), D.c_str(), uimm << 16);
        case 26: return fmt("%s=%s^%uu;", A.c_str(), D.c_str(), uimm);
        case 27: return fmt("%s=%s^0x%08Xu;", A.c_str(), D.c_str(), uimm << 16);
        case 28: case 29: return fmt("%s=%s&0x%08Xu;c->cr[0]=esp_cmps((int32_t)%s,0,c->so);", A.c_str(), D.c_str(), op == 28 ? uimm : uimm << 16, A.c_str());
        case 31: return op31(a, w);
        case 32: case 33: return load("M32(%s)", op & 1);
        case 34: case 35: return load("M8(%s)", op & 1);
        case 40: case 41: return load("M16(%s)", op & 1);
        case 42: case 43: return load("(uint32_t)(int32_t)(int16_t)M16(%s)", op & 1);
        case 36: case 37: return store("S32", op & 1);
        case 38: case 39: return store("S8", op & 1);
        case 44: case 45: return store("S16", op & 1);
        case 46: return fmt("{uint32_t a_=%s;for(int k_=%d;k_<32;++k_,a_+=4)c->r[k_]=M32(a_);}", ea.c_str(), rd);
        case 47: return fmt("{uint32_t a_=%s;for(int k_=%d;k_<32;++k_,a_+=4)S32(a_,c->r[k_]);}", ea.c_str(), rd);
        case 48: return fmt("%s=%s=LF(%s);", F(rd).c_str(), P(rd).c_str(), ea.c_str());
        case 49: return fmt("{uint32_t a_=%s;%s=%s=LF(a_);%s=a_;}", ea.c_str(), F(rd).c_str(), P(rd).c_str(), A.c_str());
        case 50: return fmt("%s=LD(%s);", F(rd).c_str(), ea.c_str());
        case 51: return fmt("{uint32_t a_=%s;%s=LD(a_);%s=a_;}", ea.c_str(), F(rd).c_str(), A.c_str());
        case 52: case 53: return fstore("SF", op & 1);
        case 54: case 55: return fstore("SD", op & 1);
        case 56: case 57: case 60: case 61: {
            int32_t d = (int32_t)(w << 20) >> 20;
            std::string e2 = ra ? fmt("%s+%uu", A.c_str(), (uint32_t)d) : fmt("%uu", (uint32_t)d);
            return quant(op >= 60, rd, e2, (w >> 15) & 1, (w >> 12) & 7, (op & 1) ? ra : -1);
        }
        case 59: case 63: return fp(a, w);
        default: return unimpl(a, fmt("op%u", op));
        }
    }

    static std::string trap(uint32_t a, int to, const std::string& x, const std::string& y) {
        std::string s;
        const char* X = x.c_str(); const char* Y = y.c_str();
        auto add = [&](const std::string& t) { s += (s.empty() ? "" : "||") + t; };
        if (to == 31) return fmt("esp_trap(c,0x%08Xu);", a);
        if (to & 16) add(fmt("(int32_t)%s<(int32_t)%s", X, Y));
        if (to & 8) add(fmt("(int32_t)%s>(int32_t)%s", X, Y));
        if (to & 4) add(fmt("%s==%s", X, Y));
        if (to & 2) add(fmt("%s<%s", X, Y));
        if (to & 1) add(fmt("%s>%s", X, Y));
        return s.empty() ? ";" : fmt("if(%s)esp_trap(c,0x%08Xu);", s.c_str(), a);
    }

    static std::string quant(bool st_, int fr, const std::string& ea, bool one, int gqr, int upd) {
        std::string s = "{uint32_t a_=" + ea + ";";
        if (gqr) s += fmt("esp_psq_%s(c,%d,a_,%d,%d);", st_ ? "st" : "l", fr, one ? 1 : 0, gqr);
        else if (st_) s += fmt("SF(a_,%s);", F(fr).c_str()) + (one ? "" : fmt("SF(a_+4,%s);", P(fr).c_str()));
        else s += fmt("%s=LF(a_);%s=%s;", F(fr).c_str(), P(fr).c_str(), one ? "1.0" : "LF(a_+4)");
        if (upd >= 0) s += R(upd) + "=a_;";
        return s + "}";
    }

    std::string op19(Func& f, uint32_t a, uint32_t w, bool& term) {
        uint32_t xo = (w >> 1) & 0x3FF, bo = (w >> 21) & 31, bi = (w >> 16) & 31;
        int bt = bo, ba = bi, bb = (w >> 11) & 31;
        auto crop = [&](const char* e) { return fmt("{int a_=CRB(%d),b_=CRB(%d);esp_crset(c,%d,%s);}", ba, bb, bt, e); };
        switch (xo) {
        case 0: return fmt("c->cr[%d]=c->cr[%d];", bt >> 2, ba >> 2);
        case 16: case 528: {
            std::string cn = cond(xo == 528 ? bo | 4 : bo, bi), g;
            const char* reg = xo == 528 ? "c->ctr" : "c->lr";
            if (w & 1) {
                g = fmt("{uint32_t t_=%s;c->lr=0x%08Xu;esp_call(c,t_);}", reg, a + 4);
                return cn.empty() ? g : "if(" + cn + ")" + g;
            }
            if (xo == 16) g = "return;";
            else {
                auto s = switches.find(a);
                if (s != switches.end() && cn.empty()) {
                    g = "switch(c->ctr){";
                    for (uint32_t t : s->second) {
                        // straight to where the row's branch goes
                        uint32_t bw = word(t), to = t;
                        if ((bw >> 26) == 18 && !(bw & 1) && !import_at.count(t)) to = (bw & 2) ? (uint32_t)li(bw) : t + (uint32_t)li(bw);
                        g += fmt("case 0x%08Xu:", t) + go(f, a, to);
                    }
                    g += "default:esp_call(c,c->ctr);return;}";
                } else g = "{esp_call(c,c->ctr);return;}";
            }
            if (cn.empty()) { term = true; return g; }
            return "if(" + cn + ")" + g;
        }
        case 33: return crop("!(a_|b_)");
        case 129: return crop("a_&!b_");
        case 150: return "__atomic_thread_fence(__ATOMIC_ACQUIRE);";   // isync
        case 193: return ba == bb ? fmt("esp_crset(c,%d,0);", bt) : crop("a_^b_");
        case 225: return crop("!(a_&b_)");
        case 257: return crop("a_&b_");
        case 289: return ba == bb ? fmt("esp_crset(c,%d,1);", bt) : crop("!(a_^b_)");
        case 417: return crop("a_|!b_");
        case 449: return crop("a_|b_");
        default: return unimpl(a, fmt("op19.%u", xo));
        }
    }

    std::string op31(uint32_t a, uint32_t w) {
        int rd = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        uint32_t xo = (w >> 1) & 0x3FF;
        std::string sD = R(rd), sA = R(ra), sB = R(rb), sF = F(rd), ea_ = ra ? sA + "+" + sB : sB;
        const char *D = sD.c_str(), *A = sA.c_str(), *B = sB.c_str(), *ea = ea_.c_str(), *Fd = sF.c_str();
        auto rd_ = [&](const std::string& s) { return (w & 1) ? s + fmt("c->cr[0]=esp_cmps((int32_t)%s,0,c->so);", D) : s; };
        auto ra_ = [&](const std::string& s) { return (w & 1) ? s + fmt("c->cr[0]=esp_cmps((int32_t)%s,0,c->so);", A) : s; };
        auto lx = [&](const char* m, bool u) { return u ? fmt("{uint32_t a_=%s;%s=a_;%s=%s(a_);}", ea, A, D, m) : fmt("%s=%s(%s);", D, m, ea); };
        auto sx = [&](const char* m, bool u) { return u ? fmt("{uint32_t a_=%s;%s(a_,%s);%s=a_;}", ea, m, D, A) : fmt("%s(%s,%s);", m, ea, D); };
        uint32_t spr = ((w >> 16) & 31) | ((w >> 6) & 0x3E0);
        switch (xo) {
        // arithmetic
        case 266: return rd_(fmt("%s=%s+%s;", D, A, B));
        case 40: return rd_(fmt("%s=%s-%s;", D, B, A));
        case 10: return rd_(fmt("{uint32_t a_=%s,r_=a_+%s;c->ca=r_<a_;%s=r_;}", A, B, D));
        case 8: return rd_(fmt("{uint32_t a_=%s,b_=%s;c->ca=b_>=a_;%s=b_-a_;}", A, B, D));
        case 138: return rd_(fmt("{uint64_t r_=(uint64_t)%s+%s+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, B, D));
        case 136: return rd_(fmt("{uint64_t r_=(uint64_t)(uint32_t)~%s+%s+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, B, D));
        case 202: return rd_(fmt("{uint64_t r_=(uint64_t)%s+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, D));
        case 234: return rd_(fmt("{uint64_t r_=(uint64_t)%s+0xFFFFFFFFu+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, D));
        case 200: return rd_(fmt("{uint64_t r_=(uint64_t)(uint32_t)~%s+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, D));
        case 232: return rd_(fmt("{uint64_t r_=(uint64_t)(uint32_t)~%s+0xFFFFFFFFu+c->ca;c->ca=(uint32_t)(r_>>32);%s=(uint32_t)r_;}", A, D));
        case 104: return rd_(fmt("%s=0u-%s;", D, A));
        case 235: return rd_(fmt("%s=%s*%s;", D, A, B));
        case 75: return rd_(fmt("%s=(uint32_t)((int64_t)(int32_t)%s*(int32_t)%s>>32);", D, A, B));
        case 11: return rd_(fmt("%s=(uint32_t)((uint64_t)%s*%s>>32);", D, A, B));
        case 491: return rd_(fmt("{int32_t a_=(int32_t)%s,b_=(int32_t)%s;%s=(b_==0||(a_==(int32_t)0x80000000u&&b_==-1))?(a_<0?0xFFFFFFFFu:0u):(uint32_t)(a_/b_);}", A, B, D));
        case 459: return rd_(fmt("{uint32_t b_=%s;%s=b_?%s/b_:0u;}", B, D, A));
        // logic
        case 444: return ra_(rd == rb ? fmt("%s=%s;", A, D) : fmt("%s=%s|%s;", A, D, B));
        case 28: return ra_(fmt("%s=%s&%s;", A, D, B));
        case 60: return ra_(fmt("%s=%s&~%s;", A, D, B));
        case 124: return ra_(fmt("%s=~(%s|%s);", A, D, B));
        case 284: return ra_(fmt("%s=~(%s^%s);", A, D, B));
        case 316: return ra_(fmt("%s=%s^%s;", A, D, B));
        case 412: return ra_(fmt("%s=%s|~%s;", A, D, B));
        case 476: return ra_(fmt("%s=~(%s&%s);", A, D, B));
        case 954: return ra_(fmt("%s=(uint32_t)(int32_t)(int8_t)%s;", A, D));
        case 922: return ra_(fmt("%s=(uint32_t)(int32_t)(int16_t)%s;", A, D));
        case 26: return ra_(fmt("%s=%s?(uint32_t)__builtin_clz(%s):32u;", A, D, D));
        case 24: return ra_(fmt("{uint32_t n_=%s&63;%s=n_>31?0u:%s<<n_;}", B, A, D));
        case 536: return ra_(fmt("{uint32_t n_=%s&63;%s=n_>31?0u:%s>>n_;}", B, A, D));
        case 792: return ra_(fmt("{uint32_t n_=%s&63;int32_t s_=(int32_t)%s;if(n_>31){c->ca=s_<0;%s=(uint32_t)(s_>>31);}else{c->ca=s_<0&&((uint32_t)s_&((1u<<n_)-1u));%s=(uint32_t)(s_>>n_);}}", B, D, A, A));
        case 824: return ra_(rb ? fmt("{int32_t s_=(int32_t)%s;c->ca=s_<0&&((uint32_t)s_&0x%Xu);%s=(uint32_t)(s_>>%d);}", D, (1u << rb) - 1u, A, rb) : fmt("c->ca=0;%s=%s;", A, D));
        case 0: return fmt("c->cr[%d]=esp_cmps((int32_t)%s,(int32_t)%s,c->so);", rd >> 2, A, B);
        case 32: return fmt("c->cr[%d]=esp_cmpu(%s,%s,c->so);", rd >> 2, A, B);
        case 4: return trap(a, rd, A, B);
        // loads and stores
        case 23: case 55: return lx("M32", xo & 32);
        case 87: case 119: return lx("M8", xo & 32);
        case 279: case 311: return lx("M16", xo & 32);
        case 343: case 375: return lx("(uint32_t)(int32_t)(int16_t)M16", xo & 32);
        case 151: case 183: return sx("S32", xo & 32);
        case 215: case 247: return sx("S8", xo & 32);
        case 407: case 439: return sx("S16", xo & 32);
        case 534: return fmt("%s=__builtin_bswap32(M32(%s));", D, ea);
        case 790: return fmt("%s=__builtin_bswap16(M16(%s));", D, ea);
        case 662: return fmt("S32(%s,__builtin_bswap32(%s));", ea, D);
        case 918: return fmt("S16(%s,__builtin_bswap16((uint16_t)%s));", ea, D);
        case 535: return fmt("%s=c->p[%d]=LF(%s);", Fd, rd, ea);
        case 567: return fmt("{uint32_t a_=%s;%s=c->p[%d]=LF(a_);%s=a_;}", ea, Fd, rd, A);
        case 599: return fmt("%s=LD(%s);", Fd, ea);
        case 631: return fmt("{uint32_t a_=%s;%s=LD(a_);%s=a_;}", ea, Fd, A);
        case 663: return fmt("SF(%s,%s);", ea, Fd);
        case 695: return fmt("{uint32_t a_=%s;SF(a_,%s);%s=a_;}", ea, Fd, A);
        case 727: return fmt("SD(%s,%s);", ea, Fd);
        case 759: return fmt("{uint32_t a_=%s;SD(a_,%s);%s=a_;}", ea, Fd, A);
        case 983: return fmt("S32(%s,(uint32_t)esp_bits(%s));", ea, Fd);
        case 597: case 725: {   // lswi / stswi: bytes to or from as many registers as it takes
            int n = rb ? rb : 32;
            std::string s = fmt("{uint32_t a_=%s;", ra ? A : "0u");
            for (int i = 0, r = rd; i < n; i += 4, r = (r + 1) & 31) {
                int k = std::min(4, n - i);
                if (xo == 597 && k == 4) s += fmt("%s=M32(a_+%d);", R(r).c_str(), i);
                else if (xo == 725 && k == 4) s += fmt("S32(a_+%d,%s);", i, R(r).c_str());
                else if (xo == 597) { std::string v = "0u"; for (int j = 0; j < k; ++j) v += fmt("|(uint32_t)M8(a_+%d)<<%d", i + j, 24 - 8 * j); s += R(r) + "=" + v + ";"; }
                else for (int j = 0; j < k; ++j) s += fmt("S8(a_+%d,%s>>%d);", i + j, R(r).c_str(), 24 - 8 * j);
            }
            return s + "}";
        }
        case 20: return fmt("%s=esp_lwarx(c,%s);", D, ea);
        case 150: return fmt("c->cr[0]=(uint8_t)((esp_stwcx(c,%s,%s)?2:0)|c->so);", ea, D);
        // system
        case 19: return fmt("%s=esp_mfcr(c);", D);
        case 144: { std::string s; for (int i = 0; i < 8; ++i) if (w >> (19 - i) & 1) s += fmt("c->cr[%d]=(uint8_t)(%s>>%d&15);", i, D, 28 - 4 * i); return s.empty() ? ";" : s; }
        case 339:
            if (spr == 8) return fmt("%s=c->lr;", D);
            if (spr == 9) return fmt("%s=c->ctr;", D);
            if (spr == 1) return fmt("%s=c->so<<31|c->ca<<29;", D);
            if (spr >= 896 && spr < 904) return fmt("%s=c->gqr[%u];", D, spr - 896);
            return fmt("%s=esp_mfspr(c,%u,0x%08Xu);", D, spr, a);
        case 467:
            if (spr == 8) return fmt("c->lr=%s;", D);
            if (spr == 9) return fmt("c->ctr=%s;", D);
            if (spr == 1) return fmt("c->so=%s>>31;c->ca=%s>>29&1;", D, D);
            if (spr >= 896 && spr < 904) return fmt("c->gqr[%u]=%s;", spr - 896, D);
            return fmt("esp_mtspr(c,%u,%s,0x%08Xu);", spr, D, a);
        case 371: return fmt("%s=(uint32_t)(esp_mftb()>>%d);", D, spr == 269 ? 32 : 0);
        case 598: return "__atomic_thread_fence(__ATOMIC_SEQ_CST);";                                  // sync
        case 854: return "__atomic_thread_fence(__ATOMIC_RELEASE);";                                  // eieio
        case 1014: return fmt("{uint32_t a_=(%s)&~31u;for(int k_=0;k_<32;k_+=4)S32(a_+k_,0);}", ea);   // dcbz
        case 54: case 86: case 470: case 278: case 246: case 982: return ";";                         // the caches
        default: return unimpl(a, fmt("op31.%u", xo));
        }
    }

    std::string fp(uint32_t a, uint32_t w) {
        int d = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc = (w >> 6) & 31;
        bool sg = (w >> 26) == 59;
        std::string sA = F(ra), sB = F(rb), sC = F(rc);
        const char *A = sA.c_str(), *B = sB.c_str(), *C = sC.c_str();
        // a single's result is in both halves; a double's leaves the second one alone
        auto res = [&](const std::string& x) {
            return sg ? fmt("%s=%s=esp_sgl(%s);", F(d).c_str(), P(d).c_str(), x.c_str()) : F(d) + "=" + x + ";";
        };
        if ((w & 1) && ((w >> 1) & 0x3FF) != 0) return unimpl(a, "fp.");
        switch ((w >> 1) & 31) {
        case 18: return res(fmt("%s/%s", A, B));
        case 20: return res(fmt("%s-%s", A, B));
        case 21: return res(fmt("%s+%s", A, B));
        case 25: return res(fmt("%s*%s", A, C));
        case 28: return res(fmt("__builtin_fma(%s,%s,-%s)", A, C, B));
        case 29: return res(fmt("__builtin_fma(%s,%s,%s)", A, C, B));
        case 30: return res(fmt("-__builtin_fma(%s,%s,-%s)", A, C, B));
        case 31: return res(fmt("-__builtin_fma(%s,%s,%s)", A, C, B));
        case 24: if (sg) return res(fmt("esp_fres(%s)", B)); break;
        case 23: if (!sg) return fmt("%s=%s>=0.0?%s:%s;", F(d).c_str(), A, C, B); break;
        case 26: if (!sg) return fmt("%s=esp_frsqrte(%s);", F(d).c_str(), B); break;
        }
        if (sg) return unimpl(a, fmt("op59.%u", (w >> 1) & 0x3FF));
        switch ((w >> 1) & 0x3FF) {
        case 0: case 32: return fmt("c->cr[%d]=esp_cmpf(%s,%s);", d >> 2, A, B);
        case 12: return fmt("%s=%s=esp_sgl(%s);", F(d).c_str(), P(d).c_str(), B);   // frsp
        case 14: return fmt("%s=esp_ftoi(%s,0);", F(d).c_str(), B);
        case 15: return fmt("%s=esp_ftoi(%s,1);", F(d).c_str(), B);
        case 40: return fmt("%s=-%s;", F(d).c_str(), B);
        case 72: return fmt("%s=%s;", F(d).c_str(), B);
        case 136: return fmt("%s=-__builtin_fabs(%s);", F(d).c_str(), B);
        case 264: return fmt("%s=__builtin_fabs(%s);", F(d).c_str(), B);
        case 583: return fmt("%s=esp_from_bits(0xFFF8000000000000ull);", F(d).c_str());   // mffs: rounding to nearest, no flags
        case 38: case 70: case 134: case 64: case 711: return ";";
        default: return unimpl(a, fmt("op63.%u", (w >> 1) & 0x3FF));
        }
    }

    std::string paired(uint32_t a, uint32_t w) {
        int d = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc = (w >> 6) & 31;
        uint32_t x5 = (w >> 1) & 31, x6 = (w >> 1) & 63, x10 = (w >> 1) & 0x3FF;
        std::string a0 = F(ra), a1 = P(ra), b0 = F(rb), b1 = P(rb), c0 = F(rc), c1 = P(rc);
        auto two = [&](const std::string& x, const std::string& y) { return fmt("{double x_=%s,y_=%s;%s=x_;%s=y_;}", x.c_str(), y.c_str(), F(d).c_str(), P(d).c_str()); };
        auto s = [](const std::string& x) { return "esp_sgl(" + x + ")"; };
        auto fma = [](const char* sign, const std::string& x, const std::string& y, const char* bs, const std::string& z) {
            return std::string("esp_sgl(") + sign + "__builtin_fma(" + x + "," + y + "," + bs + z + "))"; };
        if (x6 == 6 || x6 == 7 || x6 == 38 || x6 == 39) {
            std::string ea = ra ? R(ra) + "+" + R(rb) : R(rb);
            return quant(x6 & 1, d, ea, (w >> 10) & 1, (w >> 7) & 7, (x6 & 32) ? ra : -1);
        }
        if ((w & 1) && x5 != 0) return unimpl(a, "ps.");
        switch (x5) {
        case 10: return two(s(a0 + "+" + b1), c1);   // ps_sum0
        case 11: return two(c0, s(a0 + "+" + b1));   // ps_sum1
        case 12: return two(s(a0 + "*" + c0), s(a1 + "*" + c0));
        case 13: return two(s(a0 + "*" + c1), s(a1 + "*" + c1));
        case 14: return two(fma("", a0, c0, "", b0), fma("", a1, c0, "", b1));
        case 15: return two(fma("", a0, c1, "", b0), fma("", a1, c1, "", b1));
        case 18: return two(s(a0 + "/" + b0), s(a1 + "/" + b1));
        case 20: return two(s(a0 + "-" + b0), s(a1 + "-" + b1));
        case 21: return two(s(a0 + "+" + b0), s(a1 + "+" + b1));
        case 23: return two(a0 + ">=0.0?" + c0 + ":" + b0, a1 + ">=0.0?" + c1 + ":" + b1);
        case 24: return two(s("esp_fres(" + b0 + ")"), s("esp_fres(" + b1 + ")"));
        case 25: return two(s(a0 + "*" + c0), s(a1 + "*" + c1));
        case 26: return two(s("esp_frsqrte(" + b0 + ")"), s("esp_frsqrte(" + b1 + ")"));
        case 28: return two(fma("", a0, c0, "-", b0), fma("", a1, c1, "-", b1));
        case 29: return two(fma("", a0, c0, "", b0), fma("", a1, c1, "", b1));
        case 30: return two(fma("-", a0, c0, "-", b0), fma("-", a1, c1, "-", b1));
        case 31: return two(fma("-", a0, c0, "", b0), fma("-", a1, c1, "", b1));
        }
        switch (x10) {
        case 0: case 32: return fmt("c->cr[%d]=esp_cmpf(%s,%s);", d >> 2, a0.c_str(), b0.c_str());
        case 64: case 96: return fmt("c->cr[%d]=esp_cmpf(%s,%s);", d >> 2, a1.c_str(), b1.c_str());
        case 40: return two("-" + b0, "-" + b1);
        case 72: return two(b0, b1);
        case 136: return two("-__builtin_fabs(" + b0 + ")", "-__builtin_fabs(" + b1 + ")");
        case 264: return two("__builtin_fabs(" + b0 + ")", "__builtin_fabs(" + b1 + ")");
        case 528: return two(a0, b0);
        case 560: return two(a0, b1);
        case 592: return two(a1, b0);
        case 624: return two(a1, b1);
        case 1014: return fmt("{uint32_t a_=(%s)&~31u;for(int k_=0;k_<32;k_+=4)S32(a_+k_,0);}", (ra ? R(ra) + "+" + R(rb) : R(rb)).c_str());   // dcbz_l
        default: return unimpl(a, fmt("op4.%u", x10));
        }
    }

    void emit(Func& f, std::string& out) {
        out += "void " + name(f.start) + "(ESP*ESP_RESTRICT c){ESP_ENTER\n";
        if (f.insns.begin()->first != f.start) out += fmt("goto L_%08X;\n", f.start);
        for (auto& [a, w] : f.insns) {
            if (f.labels.count(a) || a == f.start) out += fmt("L_%08X:", a);
            if (w == FALL) { decls->insert(name(a)); out += name(a) + "(c);return;\n"; continue; }
            bool term = false;
            out += insn(f, a, w, term);
            if (!term && !f.insns.count(a + 4)) out += go(f, a, a + 4);
            out += "\n";
            st.instructions++;
        }
        out += "}\n";
    }
};

bool write_if_changed(const std::string& path, const std::string& all) {
    std::ifstream old(path, std::ios::binary);
    std::string prev((std::istreambuf_iterator<char>(old)), {});
    if (prev == all) return true;
    std::ofstream o(path, std::ios::binary);
    o << all;
    return (bool)o;
}

}  // namespace

bool recomp_espresso(const Rpl& r, const RecompEspressoOptions& opt, const std::string& dir, RecompEspressoStats& st, std::string& err) {
    Ctx x(r, st);
    x.prepare();
    if (!x.text) { err = "no code in it"; return false; }
    for (uint32_t a : opt.extra_entries) x.add(a);
    x.discover();
    st.functions = x.funcs.size();
    st.code_words = (r.text_end - r.text_start) / 4;
    std::string body;
    std::set<std::string> decls;
    size_t in_file = 0;
    auto flush = [&]() {
        std::string head = "#define KILN_ESP_CODE 1\n#include \"esp_rt.h\"\n";
        for (auto& d : decls) head += "void " + d + "(ESP*);\n";
        bool ok = write_if_changed(fmt("%s/esp_funcs_%03zu.c", dir.c_str(), st.files), head + body);
        if (!ok) err = "can't write to " + dir;
        st.files++; body.clear(); decls.clear(); in_file = 0;
        return ok;
    };
    x.decls = &decls;
    for (auto& [a, f] : x.funcs) {
        x.emit(f, body);
        in_file += f.insns.size();
        if (in_file >= opt.insns_per_file && !flush()) return false;
    }
    if (!body.empty() && !flush()) return false;
    std::string t = "#include \"esp_rt.h\"\n", rows;   // every function and import by address, for indirect calls
    std::map<uint32_t, std::string> all;
    for (auto& kv : x.funcs) all[kv.first] = Ctx::name(kv.first);
    for (auto& i : r.imports) if (!i.data) all[i.va] = Ctx::c_name(i);
    std::set<std::string> done;
    for (auto& [a, n] : all) { if (done.insert(n).second) t += "void " + n + "(ESP*);\n"; rows += fmt("{0x%08Xu,%s},\n", a, n.c_str()); }
    t += "const EspTableEntry esp_table[]={\n" + rows + "};\nconst unsigned esp_table_n=sizeof esp_table/sizeof esp_table[0];\n";
    if (!write_if_changed(dir + "/esp_table.c", t)) { err = "can't write to " + dir; return false; }
    return true;
}

} // namespace kiln
