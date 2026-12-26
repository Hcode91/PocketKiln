// PocketKiln - the Cell PPU recompiler (see recomp_ppu.h).
//
// Each guest function becomes a C function on a PPU* (registers in a struct, memory big-endian through
// ld32/st32...). Branches inside a function are gotos; bl is a direct call (LR set first, as code may read it);
// blr returns; anything indirect goes through the runtime (ppu_call / ppu_jump), which is also how import stubs
// reach the HLE modules. Every address may be a function entry: state is all in the struct and the guest stack,
// so splitting a function (jump tables, code reached from two places) costs nothing but a tail call.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ppu.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>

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

struct Func {
    uint32_t start = 0;
    std::map<uint32_t, uint32_t> insns;   // address -> word
    std::set<uint32_t> labels;
    std::map<uint32_t, std::vector<uint32_t>> jtables;   // bctr address -> switch targets
};

struct Ctx {
    const Ps3Elf& e;
    RecompPpuStats& st;
    std::set<uint32_t> starts;            // known function entries
    std::deque<uint32_t> todo;
    std::map<uint32_t, Func> funcs;
    explicit Ctx(const Ps3Elf& el, RecompPpuStats& s) : e(el), st(s) {}

    bool code(uint32_t a) const { return (a & 3) == 0 && e.is_code(a); }
    void add(uint32_t a) { if (code(a) && starts.insert(a).second) todo.push_back(a); }

    // the next known function entry after a (bounds a function: a branch beyond it is a tail call)
    uint32_t next_start(uint32_t a) const {
        auto it = starts.upper_bound(a);
        return it == starts.end() ? e.text_end : *it;
    }

    static int32_t bd(uint32_t w) { return (int16_t)(w & 0xFFFC); }
    static int32_t li(uint32_t w) { int32_t v = (int32_t)(w & 0x03FFFFFC); return (v << 6) >> 6; }

    // GCC's switch: "cmplwi crN, rX, max; bgt default; ... lwzx; add; mtctr; bctr" with a table of offsets
    // (relative to the table) or addresses right after the bctr
    std::vector<uint32_t> jump_table(const Func& f, uint32_t at, uint32_t limit) const {
        uint32_t n = 0;
        for (uint32_t b = at - 4, k = 0; k < 64 && b >= f.start && code(b); b -= 4, ++k) {
            uint32_t w = e.u32(b);
            if ((w >> 26) == 10) { n = (w & 0xFFFF) + 1; break; }   // cmplwi / cmpldi
        }
        bool found = n > 0 && n <= 4096;
        uint32_t tab = at + 4;
        for (int attempt = found ? 0 : 1; attempt < 2; ++attempt)
        for (int mode = 0; mode < 2; ++mode) {
            bool counted = attempt == 0;
            if (!counted) n = 1024;   // no (usable) bound: take entries while they're plausible
            std::vector<uint32_t> t;
            for (uint32_t i = 0; i < n; ++i) {
                bool ok = e.ptr(tab + 4 * i) != nullptr;
                uint32_t v = ok ? e.u32(tab + 4 * i) : 0, x = 0;
                if (ok) {
                    x = mode == 0 ? tab + (uint32_t)(int32_t)v : v;
                    if (mode == 0 && ((int32_t)v > 0x100000 || (int32_t)v < -0x100000)) ok = false;
                    if (!code(x) || x < f.start || x >= limit || (x >= tab && x < tab + 4 * (counted ? n : i + 1))) ok = false;
                }
                if (!ok) {
                    if (counted || i < 2) t.clear();
                    break;
                }
                t.push_back(x);
            }
            if (!counted) {   // the table can't overlap its own targets
                uint32_t tend = tab + 4 * (uint32_t)t.size();
                std::vector<uint32_t> keep;
                for (uint32_t x : t) { if (x >= tab && x < tend) { keep.clear(); break; } keep.push_back(x); }
                t = keep;
            }
            if (!t.empty()) return t;
        }
        return {};
    }

    void walk(Func& f) {
        std::deque<uint32_t> work{f.start};
        std::set<uint32_t> seen;
        uint32_t limit = next_start(f.start);
        while (!work.empty()) {
            uint32_t a = work.front();
            work.pop_front();
            while (code(a) && !seen.count(a)) {
                if (a != f.start && starts.count(a)) {   // ran into another function: fall into it as a tail call
                    f.insns[a] = 0xFFFFFFFFu;            // (marker: "continue in the function at a")
                    break;
                }
                seen.insert(a);
                uint32_t w = e.u32(a);
                f.insns[a] = w;
                uint32_t op = w >> 26;
                if (op == 18) {   // b / bl
                    uint32_t t = (w & 2) ? (uint32_t)li(w) : a + (uint32_t)li(w);
                    if (w & 1) { add(t); a += 4; continue; }
                    if (t >= f.start && t < limit && !starts.count(t)) { f.labels.insert(t); work.push_back(t); }
                    else add(t);
                    break;
                }
                if (op == 16) {   // bc
                    uint32_t t = (w & 2) ? (uint32_t)bd(w) : a + (uint32_t)bd(w);
                    if (w & 1) add(t);
                    else if (t >= f.start && t < limit && !starts.count(t)) { f.labels.insert(t); work.push_back(t); }
                    else add(t);
                    uint32_t bo = (w >> 21) & 31;
                    if ((bo & 0x14) == 0x14 && !(w & 1)) break;   // branch always
                    a += 4;
                    f.labels.insert(a);
                    continue;
                }
                if (op == 19) {
                    uint32_t xo = (w >> 1) & 0x3FF, bo = (w >> 21) & 31;
                    if (xo == 528 && !(w & 1) && (bo & 0x14) == 0x14) {   // bctr: a switch's jump table?
                        std::vector<uint32_t> t = jump_table(f, a, limit);
                        if (!t.empty()) {
                            for (uint32_t x : t) if (!starts.count(x)) { f.labels.insert(x); work.push_back(x); }
                            f.jtables[a] = t;
                            st.jump_tables++;
                        }
                        break;
                    }
                    if (xo == 16 && !(w & 1) && (bo & 0x14) == 0x14) break;   // blr always
                    if (xo == 50) break;                                                     // rfid
                }
                if (op == 31 && ((w >> 1) & 0x3FF) == 4 && ((w >> 21) & 31) == 31) break;   // tw 31: unconditional trap
                a += 4;
            }
        }
    }

    void discover() {
        while (!todo.empty()) {
            uint32_t a = todo.front();
            todo.pop_front();
            Func f;
            f.start = a;
            walk(f);
            funcs[a] = std::move(f);
        }
        // functions found later may lie inside earlier ones' walks: walk again those that overlap
        for (int pass = 0; pass < 3; ++pass) {
            bool again = false;
            for (auto& [a, f] : funcs) {
                bool overlap = false;
                for (auto& kv : f.insns) if (kv.first != a && starts.count(kv.first) && kv.second != 0xFFFFFFFFu) { overlap = true; break; }
                if (overlap) { Func g; g.start = a; walk(g); f = std::move(g); again = true; }
            }
            while (!todo.empty()) {
                uint32_t a = todo.front();
                todo.pop_front();
                Func f;
                f.start = a;
                walk(f);
                funcs[a] = std::move(f);
                again = true;
            }
            if (!again) break;
        }
    }

    // ---- emission
    static std::string R(int n) { return fmt("c->r[%d]", n); }
    static std::string RA0(int n) { return n ? fmt("c->r[%d]", n) : std::string("0"); }   // (rA|0)
    static std::string F(int n) { return fmt("c->f[%d]", n); }
    static std::string name(uint32_t a) { return fmt("f_%08X", a); }

    std::string unimpl(uint32_t a, const char* what) {
        st.unimplemented[what]++;
        return fmt("ppu_unimpl(c,0x%08Xu,\"%s\");", a, what);
    }

    // the C for one instruction; term = control never falls through
    std::string insn(Func& f, uint32_t a, uint32_t w, bool& term, std::set<std::string>& decls) {
        term = false;
        uint32_t op = w >> 26;
        int rd = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc_ = (w >> 6) & 31;
        int16_t simm = (int16_t)(w & 0xFFFF);
        uint32_t uimm = w & 0xFFFF;
        bool rc = w & 1;
        auto EA_D = [&]() { return fmt("(uint32_t)(%s+(int64_t)%d)", RA0(ra).c_str(), simm); };
        auto EA_X = [&]() { return fmt("(uint32_t)(%s+%s)", RA0(ra).c_str(), R(rb).c_str()); };
        auto rec = [&](const std::string& dst) { return rc ? fmt("cr0_rc(c,%s);", dst.c_str()) : std::string(); };
        auto local = [&](uint32_t t) { return f.insns.count(t) && f.insns.at(t) != 0xFFFFFFFFu && f.labels.count(t); };
        auto go = [&](uint32_t t) -> std::string {
            if (local(t) || t == f.start) return jump(a, t);
            decls.insert(name(t));
            return fmt("%s(c);return;", name(t).c_str());
        };

        switch (op) {
        case 2: case 3: {   // tdi / twi
            int to = rd;
            std::string x = op == 3 ? fmt("(int64_t)(int32_t)%s", R(ra).c_str()) : fmt("(int64_t)%s", R(ra).c_str());
            std::string y = fmt("(int64_t)%d", simm);
            std::string ux = op == 3 ? fmt("(uint64_t)(uint32_t)%s", R(ra).c_str()) : fmt("(uint64_t)%s", R(ra).c_str());
            std::string uy = op == 3 ? fmt("(uint64_t)(uint32_t)(int32_t)%d", simm) : fmt("(uint64_t)(int64_t)%d", simm);
            return fmt("if(((%d&16)&&%s<%s)||((%d&8)&&%s>%s)||((%d&4)&&%s==%s)||((%d&2)&&%s<%s)||((%d&1)&&%s>%s))ppu_trap(c,0x%08Xu);",
                       to, x.c_str(), y.c_str(), to, x.c_str(), y.c_str(), to, x.c_str(), y.c_str(), to, ux.c_str(), uy.c_str(), to, ux.c_str(), uy.c_str(), a);
        }
        case 4: return vmx(a, w);
        case 7: return fmt("%s=(uint64_t)((int64_t)%s*(int64_t)%d);", R(rd).c_str(), R(ra).c_str(), simm);
        case 8: return fmt("{uint64_t a_=%s,r_=(uint64_t)(int64_t)%d-a_;c->ca=(uint64_t)(int64_t)%d>=a_?1:0;if(a_==0)c->ca=1;%s=r_;}",
                           R(ra).c_str(), simm, simm, R(rd).c_str());
        case 10: { int bf = rd >> 2; bool l = rd & 1;
            return l ? fmt("cr_cmp_u(c,%d,%s,(uint64_t)%u);", bf, R(ra).c_str(), uimm)
                     : fmt("cr_cmp_u(c,%d,(uint32_t)%s,(uint64_t)%u);", bf, R(ra).c_str(), uimm); }
        case 11: { int bf = rd >> 2; bool l = rd & 1;
            return l ? fmt("cr_cmp_s(c,%d,(int64_t)%s,(int64_t)%d);", bf, R(ra).c_str(), simm)
                     : fmt("cr_cmp_s(c,%d,(int64_t)(int32_t)%s,(int64_t)%d);", bf, R(ra).c_str(), simm); }
        case 12: case 13: {
            std::string s = fmt("{uint64_t a_=%s,r_=a_+(uint64_t)(int64_t)%d;c->ca=r_<a_;%s=r_;", R(ra).c_str(), simm, R(rd).c_str());
            if (op == 13) s += fmt("cr0_rc(c,%s);", R(rd).c_str());
            return s + "}";
        }
        case 14: return fmt("%s=%s+(uint64_t)(int64_t)%d;", R(rd).c_str(), RA0(ra).c_str(), simm);
        case 15: return fmt("%s=%s+(uint64_t)((int64_t)%d<<16);", R(rd).c_str(), RA0(ra).c_str(), simm);
        case 16: return bc(f, a, w, term, decls);
        case 17: return fmt("c->pc=0x%08Xu;ppu_syscall(c);", a);
        case 18: {
            uint32_t t = (w & 2) ? (uint32_t)li(w) : a + (uint32_t)li(w);
            if (w & 1) {
                decls.insert(name(t));
                return fmt("c->lr=0x%08Xu;%s(c);", a + 4, name(t).c_str());
            }
            term = true;
            return go(t);
        }
        case 19: return xl(f, a, w, term, decls);
        case 20: {   // rlwimi
            int sh = rb, mb = rc_, me = (w >> 1) & 31;
            return fmt("{uint64_t x_=(uint32_t)%s;x_=rotl64(x_|(x_<<32),%d);uint64_t m_=mask64(%d,%d);%s=(x_&m_)|(%s&~m_);}%s",
                       R(rd).c_str(), sh, mb + 32, me + 32, R(ra).c_str(), R(ra).c_str(), rec(R(ra)).c_str());
        }
        case 21: {   // rlwinm
            int sh = rb, mb = rc_, me = (w >> 1) & 31;
            return fmt("{uint64_t x_=(uint32_t)%s;%s=rotl64(x_|(x_<<32),%d)&0x%016llXull;}%s", R(rd).c_str(), R(ra).c_str(), sh,
                       (unsigned long long)mask64c(mb + 32, me + 32), rec(R(ra)).c_str());
        }
        case 23: {   // rlwnm
            int mb = rc_, me = (w >> 1) & 31;
            return fmt("{uint64_t x_=(uint32_t)%s;%s=rotl64(x_|(x_<<32),(uint32_t)%s&31)&0x%016llXull;}%s", R(rd).c_str(), R(ra).c_str(),
                       R(rb).c_str(), (unsigned long long)mask64c(mb + 32, me + 32), rec(R(ra)).c_str());
        }
        case 24: return fmt("%s=%s|%uu;", R(ra).c_str(), R(rd).c_str(), uimm);
        case 25: return fmt("%s=%s|((uint64_t)%u<<16);", R(ra).c_str(), R(rd).c_str(), uimm);
        case 26: return fmt("%s=%s^%uu;", R(ra).c_str(), R(rd).c_str(), uimm);
        case 27: return fmt("%s=%s^((uint64_t)%u<<16);", R(ra).c_str(), R(rd).c_str(), uimm);
        case 28: return fmt("%s=%s&%uu;cr0_rc(c,%s);", R(ra).c_str(), R(rd).c_str(), uimm, R(ra).c_str());
        case 29: return fmt("%s=%s&((uint64_t)%u<<16);cr0_rc(c,%s);", R(ra).c_str(), R(rd).c_str(), uimm, R(ra).c_str());
        case 30: return md(a, w);
        case 31: return x31(f, a, w, term, decls);
        case 32: return fmt("%s=ld32(%s);", R(rd).c_str(), EA_D().c_str());
        case 33: return fmt("{uint32_t a_=%s;%s=ld32(a_);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 34: return fmt("%s=ld8(%s);", R(rd).c_str(), EA_D().c_str());
        case 35: return fmt("{uint32_t a_=%s;%s=ld8(a_);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 36: return fmt("st32(%s,(uint32_t)%s);", EA_D().c_str(), R(rd).c_str());
        case 37: return fmt("{uint32_t a_=%s;st32(a_,(uint32_t)%s);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 38: return fmt("st8(%s,(uint32_t)%s);", EA_D().c_str(), R(rd).c_str());
        case 39: return fmt("{uint32_t a_=%s;st8(a_,(uint32_t)%s);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 40: return fmt("%s=ld16(%s);", R(rd).c_str(), EA_D().c_str());
        case 41: return fmt("{uint32_t a_=%s;%s=ld16(a_);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 42: return fmt("%s=(uint64_t)(int64_t)(int16_t)ld16(%s);", R(rd).c_str(), EA_D().c_str());
        case 43: return fmt("{uint32_t a_=%s;%s=(uint64_t)(int64_t)(int16_t)ld16(a_);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 44: return fmt("st16(%s,(uint32_t)%s);", EA_D().c_str(), R(rd).c_str());
        case 45: return fmt("{uint32_t a_=%s;st16(a_,(uint32_t)%s);%s=a_;}", EA_D().c_str(), R(rd).c_str(), R(ra).c_str());
        case 46: return fmt("{uint32_t a_=%s;for(int k_=%d;k_<32;++k_,a_+=4)c->r[k_]=ld32(a_);}", EA_D().c_str(), rd);
        case 47: return fmt("{uint32_t a_=%s;for(int k_=%d;k_<32;++k_,a_+=4)st32(a_,(uint32_t)c->r[k_]);}", EA_D().c_str(), rd);
        case 48: return fmt("%s=(double)ldf32(%s);", F(rd).c_str(), EA_D().c_str());
        case 49: return fmt("{uint32_t a_=%s;%s=(double)ldf32(a_);%s=a_;}", EA_D().c_str(), F(rd).c_str(), R(ra).c_str());
        case 50: return fmt("%s=ldf64(%s);", F(rd).c_str(), EA_D().c_str());
        case 51: return fmt("{uint32_t a_=%s;%s=ldf64(a_);%s=a_;}", EA_D().c_str(), F(rd).c_str(), R(ra).c_str());
        case 52: return fmt("stf32(%s,(float)%s);", EA_D().c_str(), F(rd).c_str());
        case 53: return fmt("{uint32_t a_=%s;stf32(a_,(float)%s);%s=a_;}", EA_D().c_str(), F(rd).c_str(), R(ra).c_str());
        case 54: return fmt("stf64(%s,%s);", EA_D().c_str(), F(rd).c_str());
        case 55: return fmt("{uint32_t a_=%s;stf64(a_,%s);%s=a_;}", EA_D().c_str(), F(rd).c_str(), R(ra).c_str());
        case 58: {
            int16_t ds = (int16_t)(w & 0xFFFC);
            std::string ea = fmt("(uint32_t)(%s+(int64_t)%d)", RA0(ra).c_str(), ds);
            switch (w & 3) {
            case 0: return fmt("%s=ld64(%s);", R(rd).c_str(), ea.c_str());
            case 1: return fmt("{uint32_t a_=%s;%s=ld64(a_);%s=a_;}", ea.c_str(), R(rd).c_str(), R(ra).c_str());
            case 2: return fmt("%s=(uint64_t)(int64_t)(int32_t)ld32(%s);", R(rd).c_str(), ea.c_str());
            default: return unimpl(a, "op58");
            }
        }
        case 59: return fp59(a, w);
        case 62: {
            int16_t ds = (int16_t)(w & 0xFFFC);
            std::string ea = fmt("(uint32_t)(%s+(int64_t)%d)", RA0(ra).c_str(), ds);
            switch (w & 3) {
            case 0: return fmt("st64(%s,%s);", ea.c_str(), R(rd).c_str());
            case 1: return fmt("{uint32_t a_=%s;st64(a_,%s);%s=a_;}", ea.c_str(), R(rd).c_str(), R(ra).c_str());
            default: return unimpl(a, "op62");
            }
        }
        case 63: return fp63(a, w);
        default: st.bad_decodes++; return unimpl(a, fmt("op%u", op).c_str());
        }
    }
    static uint64_t mask64c(uint32_t mb, uint32_t me) {
        uint64_t x = ~0ull >> mb, y = ~0ull << (63 - me);
        return mb <= me ? (x & y) : (x | y);
    }

    // branch condition (BO, BI) as C; decrements CTR when BO says so
    // a jump inside a function; going back, what's in memory is looked at anew (see PPU_BACK)
    static std::string jump(uint32_t a, uint32_t t) { return fmt(t <= a ? "{PPU_BACK goto L_%08X;}" : "goto L_%08X;", t); }
    static std::string cond(uint32_t bo, uint32_t bi) {
        std::string s;
        if (!(bo & 4)) s += (bo & 2) ? "(--c->ctr==0)" : "(--c->ctr!=0)";
        if (!(bo & 16)) {
            if (!s.empty()) s += "&&";
            s += fmt("(cr_bit(c,%u)==%u)", bi, (bo >> 3) & 1);
        }
        return s.empty() ? "1" : s;
    }

    std::string bc(Func& f, uint32_t a, uint32_t w, bool& term, std::set<std::string>& decls) {
        uint32_t bo = (w >> 21) & 31, bi = (w >> 16) & 31;
        uint32_t t = (w & 2) ? (uint32_t)bd(w) : a + (uint32_t)bd(w);
        std::string cnd = cond(bo, bi);
        bool always = cnd == "1";
        if (w & 1) {   // bcl: a conditional call (also "bcl 20,31,next" to read the PC)
            decls.insert(name(t));
            if (t == a + 4) return fmt("c->lr=0x%08Xu;", a + 4);   // just the PC into LR
            return fmt("if(%s){c->lr=0x%08Xu;%s(c);}", cnd.c_str(), a + 4, name(t).c_str());
        }
        std::string g;
        if (f.insns.count(t) && f.insns.at(t) != 0xFFFFFFFFu && (f.labels.count(t) || t == f.start)) g = jump(a, t);
        else { decls.insert(name(t)); g = fmt("{%s(c);return;}", name(t).c_str()); }
        if (always) { term = true; return g; }
        return fmt("if(%s)%s", cnd.c_str(), g.c_str());
    }

    std::string xl(Func& f, uint32_t a, uint32_t w, bool& term, std::set<std::string>& decls) {
        auto go = [&](uint32_t t) -> std::string {
            if (f.insns.count(t) && f.insns.at(t) != 0xFFFFFFFFu && (f.labels.count(t) || t == f.start)) return jump(a, t);
            decls.insert(name(t));
            return fmt("%s(c);return;", name(t).c_str());
        };
        uint32_t xo = (w >> 1) & 0x3FF, bo = (w >> 21) & 31, bi = (w >> 16) & 31;
        int bt = (w >> 21) & 31, ba = (w >> 16) & 31, bb = (w >> 11) & 31;
        auto crop = [&](const char* e) { return fmt("{int a_=cr_bit(c,%d),b_=cr_bit(c,%d);cr_setbit(c,%d,%s);}", ba, bb, bt, e); };
        switch (xo) {
        case 0: return fmt("cr_set(c,%d,(c->cr>>(28-4*%d))&15);", bt >> 2, ba >> 2);   // mcrf
        case 16: {   // bclr
            std::string cnd = cond(bo, bi);
            if (w & 1) return fmt("if(%s){uint64_t t_=c->lr;c->lr=0x%08Xu;ppu_call(c,(uint32_t)t_&~3u);}", cnd.c_str(), a + 4);
            if (cnd == "1") { term = true; return "return;"; }
            return fmt("if(%s)return;", cnd.c_str());
        }
        case 528: {   // bcctr (BO can't decrement CTR here)
            std::string cnd = cond(bo | 4, bi);
            if (w & 1) return fmt("if(%s){c->lr=0x%08Xu;ppu_call(c,(uint32_t)c->ctr&~3u);}", cnd.c_str(), a + 4);
            if (cnd == "1" && f.jtables.count(a)) {
                term = true;
                std::string sw = "switch((uint32_t)c->ctr&~3u){";
                std::set<uint32_t> done;
                for (uint32_t x : f.jtables.at(a)) if (done.insert(x).second) sw += fmt("case 0x%08Xu:%s", x, go(x).c_str());
                return sw + "default:ppu_jump(c,(uint32_t)c->ctr&~3u);return;}";
            }
            if (cnd == "1") { term = true; return "ppu_jump(c,(uint32_t)c->ctr&~3u);return;"; }
            return fmt("if(%s){ppu_jump(c,(uint32_t)c->ctr&~3u);return;}", cnd.c_str());
        }
        case 33: return crop("!(a_|b_)");     // crnor
        case 129: return crop("a_&!b_");      // crandc
        // isync: after reading a word that says something is ready, what's read next is read after it (a phone's processor
        // doesn't keep plain reads in order by itself, nor does the C compiler)
        case 150: return "__atomic_thread_fence(__ATOMIC_ACQUIRE);";
        case 193: return crop("a_^b_");       // crxor
        case 225: return crop("!(a_&b_)");    // crnand
        case 257: return crop("a_&b_");       // crand
        case 289: return crop("!(a_^b_)");    // creqv
        case 417: return crop("a_|!b_");      // crorc
        case 449: return crop("a_|b_");       // cror
        default: return unimpl(a, fmt("op19.%u", xo).c_str());
        }
    }

    std::string md(uint32_t a, uint32_t w) {   // op 30: rldicl rldicr rldic rldimi rldcl rldcr
        int rs = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        uint32_t sh = ((w >> 11) & 31) | ((w & 2) << 4);
        uint32_t mbe = ((w >> 6) & 31) | (w & 0x20);   // mb/me field: 5 bits + the high bit at bit 5
        bool rc = w & 1;
        std::string r = rc ? fmt("cr0_rc(c,%s);", R(ra).c_str()) : "";
        switch ((w >> 2) & 7) {
        case 0: return fmt("%s=rotl64(%s,%u)&0x%016llXull;", R(ra).c_str(), R(rs).c_str(), sh, (unsigned long long)mask64c(mbe, 63)) + r;
        case 1: return fmt("%s=rotl64(%s,%u)&0x%016llXull;", R(ra).c_str(), R(rs).c_str(), sh, (unsigned long long)mask64c(0, mbe)) + r;
        case 2: return fmt("%s=rotl64(%s,%u)&0x%016llXull;", R(ra).c_str(), R(rs).c_str(), sh, (unsigned long long)mask64c(mbe, 63 - sh)) + r;
        case 3: { uint64_t m = mask64c(mbe, 63 - sh);
            return fmt("%s=(rotl64(%s,%u)&0x%016llXull)|(%s&0x%016llXull);", R(ra).c_str(), R(rs).c_str(), sh, (unsigned long long)m,
                       R(ra).c_str(), (unsigned long long)~m) + r; }
        case 4:
            if (((w >> 1) & 15) == 8) return fmt("%s=rotl64(%s,(uint32_t)%s&63)&0x%016llXull;", R(ra).c_str(), R(rs).c_str(), R(rb).c_str(), (unsigned long long)mask64c(mbe, 63)) + r;
            if (((w >> 1) & 15) == 9) return fmt("%s=rotl64(%s,(uint32_t)%s&63)&0x%016llXull;", R(ra).c_str(), R(rs).c_str(), R(rb).c_str(), (unsigned long long)mask64c(0, mbe)) + r;
            return unimpl(a, "op30.mds");
        default: return unimpl(a, "op30");
        }
    }

    std::string x31(Func& f, uint32_t a, uint32_t w, bool& term, std::set<std::string>& decls) {
        (void)f; (void)term; (void)decls;
        int rd = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        uint32_t xo = (w >> 1) & 0x3FF;
        bool rc = w & 1;
        std::string D = R(rd), A = R(ra), B = R(rb);
        std::string EA = fmt("(uint32_t)(%s+%s)", RA0(ra).c_str(), B.c_str());
        auto recd = [&](const std::string& r) { return rc ? fmt("cr0_rc(c,%s);", r.c_str()) : std::string(); };
        // XO-form arithmetic (9-bit xo; OE at bit 10)
        uint32_t xo9 = xo & 0x1FF;
        bool oe = (w >> 10) & 1;
        auto ov = [&](const std::string& expr) { return oe ? fmt("{c->ov=(%s)?1:0;c->so|=c->ov;}", expr.c_str()) : std::string(); };
        switch (xo9) {
        case 266: return fmt("{uint64_t a_=%s,b_=%s,r_=a_+b_;%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((a_^r_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // add
        case 40: return fmt("{uint64_t a_=%s,b_=%s,r_=b_-a_;%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((b_^a_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // subf
        case 10: return fmt("{uint64_t a_=%s,b_=%s,r_=a_+b_;c->ca=r_<a_;%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((a_^r_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // addc
        case 8: return fmt("{uint64_t a_=%s,b_=%s,r_=b_-a_;c->ca=b_>=a_;%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((b_^a_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // subfc
        case 138: return fmt("{uint64_t a_=%s,b_=%s,ci_=c->ca,r_=a_+b_+ci_;c->ca=(r_<a_)||(ci_&&r_==a_);%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((a_^r_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // adde
        case 136: return fmt("{uint64_t a_=~%s,b_=%s,ci_=c->ca,r_=a_+b_+ci_;c->ca=(r_<a_)||(ci_&&r_==a_);%s%s=r_;}", A.c_str(), B.c_str(), ov("(int64_t)((a_^r_)&(b_^r_))<0").c_str(), D.c_str()) + recd(D);   // subfe
        case 202: return fmt("{uint64_t a_=%s,r_=a_+c->ca;c->ca=r_<a_;%s=r_;}", A.c_str(), D.c_str()) + recd(D);   // addze
        case 200: return fmt("{uint64_t a_=~%s,r_=a_+c->ca;c->ca=r_<a_;%s=r_;}", A.c_str(), D.c_str()) + recd(D);   // subfze
        case 234: return fmt("{uint64_t a_=%s,ci_=c->ca,r_=a_+ci_-1;c->ca=(a_!=0)||ci_;%s=r_;}", A.c_str(), D.c_str()) + recd(D);   // addme
        case 232: return fmt("{uint64_t a_=~%s,ci_=c->ca,r_=a_+ci_-1;c->ca=(a_!=0)||ci_;%s=r_;}", A.c_str(), D.c_str()) + recd(D);   // subfme
        case 104: return fmt("%s=(uint64_t)(-(int64_t)%s);", D.c_str(), A.c_str()) + ov(fmt("%s==0x8000000000000000ull", D.c_str())) + recd(D);   // neg
        case 235: return fmt("%s=(uint64_t)((int64_t)(int32_t)%s*(int64_t)(int32_t)%s);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mullw
        case 233: return fmt("%s=(uint64_t)((int64_t)%s*(int64_t)%s);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mulld
        case 75: return fmt("%s=(uint64_t)(((int64_t)(int32_t)%s*(int64_t)(int32_t)%s)>>32);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mulhw
        case 11: return fmt("%s=(((uint64_t)(uint32_t)%s*(uint64_t)(uint32_t)%s)>>32);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mulhwu
        case 73: return fmt("%s=(uint64_t)(((__int128)(int64_t)%s*(__int128)(int64_t)%s)>>64);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mulhd
        case 9: return fmt("%s=(uint64_t)(((unsigned __int128)%s*(unsigned __int128)%s)>>64);", D.c_str(), A.c_str(), B.c_str()) + recd(D);   // mulhdu
        case 491: return fmt("{int32_t a_=(int32_t)%s,b_=(int32_t)%s;%s=(b_==0||(a_==INT32_MIN&&b_==-1))?0:(uint64_t)(uint32_t)(a_/b_);}", A.c_str(), B.c_str(), D.c_str()) + recd(D);   // divw
        case 459: return fmt("{uint32_t a_=(uint32_t)%s,b_=(uint32_t)%s;%s=b_?a_/b_:0;}", A.c_str(), B.c_str(), D.c_str()) + recd(D);   // divwu
        case 489: return fmt("{int64_t a_=(int64_t)%s,b_=(int64_t)%s;%s=(b_==0||(a_==INT64_MIN&&b_==-1))?0:(uint64_t)(a_/b_);}", A.c_str(), B.c_str(), D.c_str()) + recd(D);   // divd
        case 457: return fmt("{uint64_t a_=%s,b_=%s;%s=b_?a_/b_:0;}", A.c_str(), B.c_str(), D.c_str()) + recd(D);   // divdu
        default: break;
        }
        std::string S = D;   // (rS for logical / store forms)
        switch (xo) {
        case 0: { int bf = rd >> 2; bool l = rd & 1;   // cmp
            return l ? fmt("cr_cmp_s(c,%d,(int64_t)%s,(int64_t)%s);", bf, A.c_str(), B.c_str())
                     : fmt("cr_cmp_s(c,%d,(int64_t)(int32_t)%s,(int64_t)(int32_t)%s);", bf, A.c_str(), B.c_str()); }
        case 32: { int bf = rd >> 2; bool l = rd & 1;  // cmpl
            return l ? fmt("cr_cmp_u(c,%d,%s,%s);", bf, A.c_str(), B.c_str())
                     : fmt("cr_cmp_u(c,%d,(uint32_t)%s,(uint32_t)%s);", bf, A.c_str(), B.c_str()); }
        case 4: case 68: {   // tw / td
            int to = rd;
            bool d = xo == 68;
            std::string x = d ? fmt("(int64_t)%s", A.c_str()) : fmt("(int64_t)(int32_t)%s", A.c_str());
            std::string y = d ? fmt("(int64_t)%s", B.c_str()) : fmt("(int64_t)(int32_t)%s", B.c_str());
            std::string ux = d ? A : fmt("(uint64_t)(uint32_t)%s", A.c_str());
            std::string uy = d ? B : fmt("(uint64_t)(uint32_t)%s", B.c_str());
            if (to == 31) { term = true; return fmt("ppu_trap(c,0x%08Xu);return;", a); }
            return fmt("if(((%d&16)&&%s<%s)||((%d&8)&&%s>%s)||((%d&4)&&%s==%s)||((%d&2)&&%s<%s)||((%d&1)&&%s>%s))ppu_trap(c,0x%08Xu);",
                       to, x.c_str(), y.c_str(), to, x.c_str(), y.c_str(), to, x.c_str(), y.c_str(), to, ux.c_str(), uy.c_str(), to, ux.c_str(), uy.c_str(), a);
        }
        case 19:   // mfcr / mfocrf
            return fmt("%s=c->cr;", D.c_str());
        case 144: {   // mtcrf / mtocrf
            uint32_t fxm = (w >> 12) & 0xFF;
            uint32_t m = 0;
            for (int i = 0; i < 8; ++i) if (fxm & (0x80 >> i)) m |= 0xFu << (28 - 4 * i);
            return fmt("c->cr=(c->cr&~0x%08Xu)|((uint32_t)%s&0x%08Xu);", m, S.c_str(), m);
        }
        case 20: return fmt("%s=ppu_lwarx(c,%s);", D.c_str(), EA.c_str());
        case 84: return fmt("%s=ppu_ldarx(c,%s);", D.c_str(), EA.c_str());
        case 150: return fmt("cr_set(c,0,(ppu_stcx32(c,%s,(uint32_t)%s)?2:0)|c->so);", EA.c_str(), S.c_str());
        case 214: return fmt("cr_set(c,0,(ppu_stcx64(c,%s,%s)?2:0)|c->so);", EA.c_str(), S.c_str());
        case 21: return fmt("%s=ld64(%s);", D.c_str(), EA.c_str());
        case 53: return fmt("{uint32_t a_=%s;%s=ld64(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 23: return fmt("%s=ld32(%s);", D.c_str(), EA.c_str());
        case 55: return fmt("{uint32_t a_=%s;%s=ld32(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 87: return fmt("%s=ld8(%s);", D.c_str(), EA.c_str());
        case 119: return fmt("{uint32_t a_=%s;%s=ld8(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 279: return fmt("%s=ld16(%s);", D.c_str(), EA.c_str());
        case 311: return fmt("{uint32_t a_=%s;%s=ld16(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 343: return fmt("%s=(uint64_t)(int64_t)(int16_t)ld16(%s);", D.c_str(), EA.c_str());
        case 375: return fmt("{uint32_t a_=%s;%s=(uint64_t)(int64_t)(int16_t)ld16(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 341: return fmt("%s=(uint64_t)(int64_t)(int32_t)ld32(%s);", D.c_str(), EA.c_str());
        case 373: return fmt("{uint32_t a_=%s;%s=(uint64_t)(int64_t)(int32_t)ld32(a_);%s=a_;}", EA.c_str(), D.c_str(), A.c_str());
        case 532: return fmt("%s=__builtin_bswap64(ld64(%s));", D.c_str(), EA.c_str());   // ldbrx
        case 534: return fmt("%s=__builtin_bswap32(ld32(%s));", D.c_str(), EA.c_str());   // lwbrx
        case 790: return fmt("%s=__builtin_bswap16(ld16(%s));", D.c_str(), EA.c_str());   // lhbrx
        case 149: return fmt("st64(%s,%s);", EA.c_str(), S.c_str());
        case 181: return fmt("{uint32_t a_=%s;st64(a_,%s);%s=a_;}", EA.c_str(), S.c_str(), A.c_str());
        case 151: return fmt("st32(%s,(uint32_t)%s);", EA.c_str(), S.c_str());
        case 183: return fmt("{uint32_t a_=%s;st32(a_,(uint32_t)%s);%s=a_;}", EA.c_str(), S.c_str(), A.c_str());
        case 215: return fmt("st8(%s,(uint32_t)%s);", EA.c_str(), S.c_str());
        case 247: return fmt("{uint32_t a_=%s;st8(a_,(uint32_t)%s);%s=a_;}", EA.c_str(), S.c_str(), A.c_str());
        case 407: return fmt("st16(%s,(uint32_t)%s);", EA.c_str(), S.c_str());
        case 439: return fmt("{uint32_t a_=%s;st16(a_,(uint32_t)%s);%s=a_;}", EA.c_str(), S.c_str(), A.c_str());
        case 660: return fmt("st64(%s,__builtin_bswap64(%s));", EA.c_str(), S.c_str());   // stdbrx
        case 662: return fmt("st32(%s,__builtin_bswap32((uint32_t)%s));", EA.c_str(), S.c_str());   // stwbrx
        case 918: return fmt("st16(%s,__builtin_bswap16((uint16_t)%s));", EA.c_str(), S.c_str());   // sthbrx
        case 535: return fmt("%s=(double)ldf32(%s);", F(rd).c_str(), EA.c_str());   // lfsx
        case 567: return fmt("{uint32_t a_=%s;%s=(double)ldf32(a_);%s=a_;}", EA.c_str(), F(rd).c_str(), A.c_str());
        case 599: return fmt("%s=ldf64(%s);", F(rd).c_str(), EA.c_str());   // lfdx
        case 631: return fmt("{uint32_t a_=%s;%s=ldf64(a_);%s=a_;}", EA.c_str(), F(rd).c_str(), A.c_str());
        case 663: return fmt("stf32(%s,(float)%s);", EA.c_str(), F(rd).c_str());   // stfsx
        case 695: return fmt("{uint32_t a_=%s;stf32(a_,(float)%s);%s=a_;}", EA.c_str(), F(rd).c_str(), A.c_str());
        case 727: return fmt("stf64(%s,%s);", EA.c_str(), F(rd).c_str());   // stfdx
        case 759: return fmt("{uint32_t a_=%s;stf64(a_,%s);%s=a_;}", EA.c_str(), F(rd).c_str(), A.c_str());
        case 983: return fmt("{uint64_t u_;memcpy(&u_,&%s,8);st32(%s,(uint32_t)u_);}", F(rd).c_str(), EA.c_str());   // stfiwx
        case 28: return fmt("%s=%s&%s;", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 60: return fmt("%s=%s&~%s;", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 444: return fmt("%s=%s|%s;", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 412: return fmt("%s=%s|~%s;", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 316: return fmt("%s=%s^%s;", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 124: return fmt("%s=~(%s|%s);", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 476: return fmt("%s=~(%s&%s);", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 284: return fmt("%s=~(%s^%s);", A.c_str(), S.c_str(), B.c_str()) + recd(A);
        case 26: return fmt("{uint32_t x_=(uint32_t)%s;%s=x_?__builtin_clz(x_):32;}", S.c_str(), A.c_str()) + recd(A);   // cntlzw
        case 58: return fmt("{uint64_t x_=%s;%s=x_?__builtin_clzll(x_):64;}", S.c_str(), A.c_str()) + recd(A);   // cntlzd
        case 922: return fmt("%s=(uint64_t)(int64_t)(int16_t)%s;", A.c_str(), S.c_str()) + recd(A);
        case 954: return fmt("%s=(uint64_t)(int64_t)(int8_t)%s;", A.c_str(), S.c_str()) + recd(A);
        case 986: return fmt("%s=(uint64_t)(int64_t)(int32_t)%s;", A.c_str(), S.c_str()) + recd(A);
        case 24: return fmt("{uint32_t n_=(uint32_t)%s&63;%s=n_>31?0:(uint64_t)(uint32_t)((uint32_t)%s<<n_);}", B.c_str(), A.c_str(), S.c_str()) + recd(A);   // slw
        case 536: return fmt("{uint32_t n_=(uint32_t)%s&63;%s=n_>31?0:(uint64_t)((uint32_t)%s>>n_);}", B.c_str(), A.c_str(), S.c_str()) + recd(A);   // srw
        case 27: return fmt("{uint32_t n_=(uint32_t)%s&127;%s=n_>63?0:%s<<n_;}", B.c_str(), A.c_str(), S.c_str()) + recd(A);   // sld
        case 539: return fmt("{uint32_t n_=(uint32_t)%s&127;%s=n_>63?0:%s>>n_;}", B.c_str(), A.c_str(), S.c_str()) + recd(A);   // srd
        case 792:   // sraw
            return fmt("{uint32_t n_=(uint32_t)%s&63;int32_t x_=(int32_t)%s;int64_t r_;if(n_>31){r_=x_<0?-1:0;c->ca=x_<0;}else{r_=x_>>n_;c->ca=x_<0&&((uint32_t)x_&((1u<<n_)-1))!=0;}%s=(uint64_t)r_;}",
                       B.c_str(), S.c_str(), A.c_str()) + recd(A);
        case 824: {   // srawi
            uint32_t n = rb;
            return fmt("{int32_t x_=(int32_t)%s;%s=(uint64_t)(int64_t)(x_>>%u);c->ca=x_<0&&((uint32_t)x_&0x%Xu)!=0;}", S.c_str(), A.c_str(), n, n ? (1u << n) - 1 : 0) + recd(A);
        }
        case 794:   // srad
            return fmt("{uint32_t n_=(uint32_t)%s&127;int64_t x_=(int64_t)%s;int64_t r_;if(n_>63){r_=x_<0?-1:0;c->ca=x_<0;}else{r_=x_>>n_;c->ca=x_<0&&n_&&((uint64_t)x_&((1ull<<n_)-1))!=0;}%s=(uint64_t)r_;}",
                       B.c_str(), S.c_str(), A.c_str()) + recd(A);
        case 826: case 827: {   // sradi
            uint32_t n = rb | ((w & 2) << 4);
            return fmt("{int64_t x_=(int64_t)%s;%s=(uint64_t)(x_>>%u);c->ca=x_<0&&((uint64_t)x_&0x%llXull)!=0;}", S.c_str(), A.c_str(), n,
                       n ? (unsigned long long)((1ull << n) - 1) : 0ull) + recd(A);
        }
        case 339: {   // mfspr
            uint32_t spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5);
            if (spr == 8) return fmt("%s=c->lr;", D.c_str());
            if (spr == 9) return fmt("%s=c->ctr;", D.c_str());
            if (spr == 1) return fmt("%s=((uint64_t)c->so<<31)|((uint64_t)c->ov<<30)|((uint64_t)c->ca<<29)|c->xer_bytes;", D.c_str());
            return fmt("%s=ppu_mfspr(c,%u,0x%08Xu);", D.c_str(), spr, a);
        }
        case 467: {   // mtspr
            uint32_t spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5);
            if (spr == 8) return fmt("c->lr=%s;", S.c_str());
            if (spr == 9) return fmt("c->ctr=%s;", S.c_str());
            if (spr == 1) return fmt("{uint64_t x_=%s;c->so=(x_>>31)&1;c->ov=(x_>>30)&1;c->ca=(x_>>29)&1;c->xer_bytes=x_&0x7F;}", S.c_str());
            return fmt("ppu_mtspr(c,%u,%s,0x%08Xu);", spr, S.c_str(), a);
        }
        case 371: return fmt("%s=ppu_mftb();", D.c_str());   // mftb
        case 598: return "__sync_synchronize();";            // sync / lwsync
        case 854: return "__sync_synchronize();";            // eieio
        case 86: case 54: case 278: case 246: case 982: case 470: return ";";   // dcbf dcbst dcbt dcbtst icbi dcbi
        case 1014: return fmt("memset(M_+(%s&~127u),0,128);", EA.c_str());
        case 597: {   // lswi
            uint32_t nb = rb ? rb : 32;
            return fmt("{uint32_t a_=(uint32_t)%s;int r_=%d;uint32_t n_=%u;while(n_){uint32_t v_=0;for(int k_=0;k_<4;++k_){v_<<=8;if(n_){v_|=ld8(a_++);--n_;}}c->r[r_]=v_;r_=(r_+1)&31;}}",
                       RA0(ra).c_str(), rd, nb);
        }
        case 725: {   // stswi
            uint32_t nb = rb ? rb : 32;
            return fmt("{uint32_t a_=(uint32_t)%s;int r_=%d;uint32_t n_=%u;while(n_){uint32_t v_=(uint32_t)c->r[r_];for(int k_=0;k_<4&&n_;++k_,--n_)st8(a_++,v_>>(24-8*k_));r_=(r_+1)&31;}}",
                       RA0(ra).c_str(), rd, nb);
        }
        // AltiVec loads and stores
        case 103: case 359: return fmt("ldv(%s&~15u,&c->v[%d]);", EA.c_str(), rd);   // lvx / lvxl
        case 231: case 487: return fmt("stv(%s&~15u,&c->v[%d]);", EA.c_str(), rd);   // stvx / stvxl
        case 7: return fmt("{uint32_t a_=%s;VB(c->v[%d],a_&15)=ld8(a_);}", EA.c_str(), rd);   // lvebx
        case 39: return fmt("{uint32_t a_=%s&~1u;VH(c->v[%d],(a_&15)>>1)=ld16(a_);}", EA.c_str(), rd);   // lvehx
        case 71: return fmt("{uint32_t a_=%s&~3u;VW(c->v[%d],(a_&15)>>2)=ld32(a_);}", EA.c_str(), rd);   // lvewx
        case 135: return fmt("{uint32_t a_=%s;st8(a_,VB(c->v[%d],a_&15));}", EA.c_str(), rd);   // stvebx
        case 167: return fmt("{uint32_t a_=%s&~1u;st16(a_,VH(c->v[%d],(a_&15)>>1));}", EA.c_str(), rd);   // stvehx
        case 199: return fmt("{uint32_t a_=%s&~3u;st32(a_,VW(c->v[%d],(a_&15)>>2));}", EA.c_str(), rd);   // stvewx
        case 6: return fmt("lvsl(&c->v[%d],%s);", rd, EA.c_str());   // lvsl
        case 38: return fmt("lvsr(&c->v[%d],%s);", rd, EA.c_str());   // lvsr
        case 519: case 775:   // lvlx: bytes from EA to the end of its 16-byte block, at the left
            return fmt("lvlx(%s,&c->v[%d]);", EA.c_str(), rd);
        case 551: case 807:   // lvrx: bytes before EA in its block, at the right
            return fmt("lvrx(%s,&c->v[%d]);", EA.c_str(), rd);
        case 647: case 903:   // stvlx
            return fmt("{uint32_t a_=%s,s_=a_&15;for(int k_=0;k_<16-(int)s_;++k_)st8(a_+k_,VB(c->v[%d],k_));}", EA.c_str(), rd);
        case 679: case 935:   // stvrx
            return fmt("{uint32_t a_=%s,s_=a_&15;for(int k_=0;k_<(int)s_;++k_)st8((a_&~15u)+k_,VB(c->v[%d],16-s_+k_));}", EA.c_str(), rd);
        default: return unimpl(a, fmt("op31.%u", xo).c_str());
        }
    }

    std::string fp59(uint32_t a, uint32_t w) {   // single precision (A-form)
        int d = (w >> 21) & 31, fa = (w >> 16) & 31, fb = (w >> 11) & 31, fc = (w >> 6) & 31;
        uint32_t xo = (w >> 1) & 31;
        std::string D = F(d), A = F(fa), B = F(fb), C = F(fc);
        auto s = [&](const std::string& e) { return fmt("%s=(double)(float)(%s);", D.c_str(), e.c_str()); };
        switch (xo) {
        case 18: return s(A + "/" + B);
        case 20: return s(A + "-" + B);
        case 21: return s(A + "+" + B);
        case 22: return s("sqrt(" + B + ")");
        case 24: return s("1.0/" + B);
        case 25: return s(A + "*" + C);
        case 28: return s(fmt("%s*%s-%s", A.c_str(), C.c_str(), B.c_str()));
        case 29: return s(fmt("%s*%s+%s", A.c_str(), C.c_str(), B.c_str()));
        case 30: return s(fmt("-(%s*%s-%s)", A.c_str(), C.c_str(), B.c_str()));
        case 31: return s(fmt("-(%s*%s+%s)", A.c_str(), C.c_str(), B.c_str()));
        default: return unimpl(a, fmt("op59.%u", xo).c_str());
        }
    }

    std::string fp63(uint32_t a, uint32_t w) {
        int d = (w >> 21) & 31, fa = (w >> 16) & 31, fb = (w >> 11) & 31, fc = (w >> 6) & 31;
        std::string D = F(d), A = F(fa), B = F(fb), C = F(fc);
        uint32_t xo5 = (w >> 1) & 31;
        switch (xo5) {   // A-form
        case 18: return fmt("%s=%s/%s;", D.c_str(), A.c_str(), B.c_str());
        case 20: return fmt("%s=%s-%s;", D.c_str(), A.c_str(), B.c_str());
        case 21: return fmt("%s=%s+%s;", D.c_str(), A.c_str(), B.c_str());
        case 22: return fmt("%s=sqrt(%s);", D.c_str(), B.c_str());
        case 23: return fmt("%s=(%s>=0.0)?%s:%s;", D.c_str(), A.c_str(), C.c_str(), B.c_str());   // fsel (NaN -> B)
        case 25: return fmt("%s=%s*%s;", D.c_str(), A.c_str(), C.c_str());
        case 26: return fmt("%s=1.0/sqrt(%s);", D.c_str(), B.c_str());   // frsqrte
        case 28: return fmt("%s=%s*%s-%s;", D.c_str(), A.c_str(), C.c_str(), B.c_str());
        case 29: return fmt("%s=%s*%s+%s;", D.c_str(), A.c_str(), C.c_str(), B.c_str());
        case 30: return fmt("%s=-(%s*%s-%s);", D.c_str(), A.c_str(), C.c_str(), B.c_str());
        case 31: return fmt("%s=-(%s*%s+%s);", D.c_str(), A.c_str(), C.c_str(), B.c_str());
        default: break;
        }
        uint32_t xo = (w >> 1) & 0x3FF;
        int bf = d >> 2;
        switch (xo) {
        case 0: case 32: return fmt("cr_fcmp(c,%d,%s,%s);", bf, A.c_str(), B.c_str());   // fcmpu / fcmpo
        case 12: return fmt("%s=(double)(float)%s;", D.c_str(), B.c_str());               // frsp
        case 14: case 15: {   // fctiw / fctiwz
            std::string r = xo == 15 ? "trunc" : "nearbyint";
            return fmt("{double x_=%s;int64_t i_=isnan(x_)?(int64_t)INT32_MIN:x_>=2147483647.0?2147483647:x_<=-2147483648.0?(int64_t)INT32_MIN:(int64_t)%s(x_);uint64_t u_=(uint64_t)(uint32_t)(int32_t)i_;memcpy(&%s,&u_,8);}",
                       B.c_str(), r.c_str(), D.c_str());
        }
        case 814: case 815: {   // fctid / fctidz
            std::string r = xo == 815 ? "trunc" : "nearbyint";
            return fmt("{double x_=%s;int64_t i_=isnan(x_)?INT64_MIN:x_>=9.2233720368547758e18?INT64_MAX:x_<=-9.2233720368547758e18?INT64_MIN:(int64_t)%s(x_);memcpy(&%s,&i_,8);}",
                       B.c_str(), r.c_str(), D.c_str());
        }
        case 846: return fmt("{int64_t i_;memcpy(&i_,&%s,8);%s=(double)i_;}", B.c_str(), D.c_str());   // fcfid
        case 40: return fmt("%s=-%s;", D.c_str(), B.c_str());
        case 72: return fmt("%s=%s;", D.c_str(), B.c_str());
        case 136: return fmt("%s=-fabs(%s);", D.c_str(), B.c_str());
        case 264: return fmt("%s=fabs(%s);", D.c_str(), B.c_str());
        case 583: return fmt("{uint64_t u_=c->fpscr;memcpy(&%s,&u_,8);}", D.c_str());   // mffs
        case 711: return fmt("{uint64_t u_;memcpy(&u_,&%s,8);c->fpscr=(uint32_t)u_;}", B.c_str());   // mtfsf (all fields)
        case 38: case 70: case 134: case 64: return ";";   // mtfsb1 mtfsb0 mtfsfi mcrfs
        default: return unimpl(a, fmt("op63.%u", xo).c_str());
        }
    }

    std::string vmx(uint32_t a, uint32_t w) {
        // kinds: 0 = d,a,b  1 = c,d,a,b (saturating)  2 = d,b  3 = d,b,uimm(A)  4 = d,simm(A)  5 = c,d,b,uimm(A)
        struct K { const char* n; int kind; };
        static const std::map<uint32_t, K> vx = {
            {0,{"vaddubm",0}},{2,{"vmaxub",0}},{4,{"vrlb",0}},{8,{"vmuloub",0}},{10,{"vaddfp",0}},{12,{"vmrghb",0}},{14,{"vpkuhum",0}},
            {64,{"vadduhm",0}},{66,{"vmaxuh",0}},{68,{"vrlh",0}},{72,{"vmulouh",0}},{74,{"vsubfp",0}},{76,{"vmrghh",0}},{78,{"vpkuwum",0}},
            {128,{"vadduwm",0}},{130,{"vmaxuw",0}},{132,{"vrlw",0}},{140,{"vmrghw",0}},{142,{"vpkuhus",1}},{206,{"vpkuwus",1}},
            {258,{"vmaxsb",0}},{260,{"vslb",0}},{264,{"vmulosb",0}},{266,{"vrefp",2}},{268,{"vmrglb",0}},{270,{"vpkshus",1}},
            {322,{"vmaxsh",0}},{324,{"vslh",0}},{328,{"vmulosh",0}},{330,{"vrsqrtefp",2}},{332,{"vmrglh",0}},{334,{"vpkswus",1}},
            {384,{"vaddcuw",0}},{386,{"vmaxsw",0}},{388,{"vslw",0}},{394,{"vexptefp",2}},{396,{"vmrglw",0}},{398,{"vpkshss",1}},
            {452,{"vsl",0}},{458,{"vlogefp",2}},{462,{"vpkswss",1}},
            {512,{"vaddubs",1}},{514,{"vminub",0}},{516,{"vsrb",0}},{520,{"vmuleub",0}},{522,{"vrfin",2}},{524,{"vspltb",3}},{526,{"vupkhsb",2}},
            {576,{"vadduhs",1}},{578,{"vminuh",0}},{580,{"vsrh",0}},{584,{"vmuleuh",0}},{586,{"vrfiz",2}},{588,{"vsplth",3}},{590,{"vupkhsh",2}},
            {640,{"vadduws",1}},{642,{"vminuw",0}},{644,{"vsrw",0}},{650,{"vrfip",2}},{652,{"vspltw",3}},{654,{"vupklsb",2}},
            {708,{"vsr",0}},{714,{"vrfim",2}},{718,{"vupklsh",2}},
            {768,{"vaddsbs",1}},{770,{"vminsb",0}},{772,{"vsrab",0}},{776,{"vmulesb",0}},{778,{"vcfux",3}},{780,{"vspltisb",4}},{782,{"vpkpx",0}},
            {832,{"vaddshs",1}},{834,{"vminsh",0}},{836,{"vsrah",0}},{840,{"vmulesh",0}},{842,{"vcfsx",3}},{844,{"vspltish",4}},{846,{"vupkhpx",2}},
            {896,{"vaddsws",1}},{898,{"vminsw",0}},{900,{"vsraw",0}},{906,{"vctuxs",5}},{908,{"vspltisw",4}},
            {970,{"vctsxs",5}},{974,{"vupklpx",2}},
            {1024,{"vsububm",0}},{1026,{"vavgub",0}},{1028,{"vand",0}},{1034,{"vmaxfp",0}},{1036,{"vslo",0}},
            {1088,{"vsubuhm",0}},{1090,{"vavguh",0}},{1092,{"vandc",0}},{1098,{"vminfp",0}},{1100,{"vsro",0}},
            {1152,{"vsubuwm",0}},{1154,{"vavguw",0}},{1156,{"vor",0}},{1220,{"vxor",0}},
            {1282,{"vavgsb",0}},{1284,{"vnor",0}},{1346,{"vavgsh",0}},{1408,{"vsubcuw",0}},{1410,{"vavgsw",0}},
            {1536,{"vsububs",1}},{1544,{"vsum4ubs",1}},{1600,{"vsubuhs",1}},{1608,{"vsum4shs",1}},
            {1664,{"vsubuws",1}},{1672,{"vsum2sws",1}},{1792,{"vsubsbs",1}},{1800,{"vsum4sbs",1}},
            {1856,{"vsubshs",1}},{1920,{"vsubsws",1}},{1928,{"vsumsws",1}},
        };
        static const std::map<uint32_t, const char*> cmp = {
            {6,"vcmpequb"},{70,"vcmpequh"},{134,"vcmpequw"},{198,"vcmpeqfp"},{454,"vcmpgefp"},{518,"vcmpgtub"},{582,"vcmpgtuh"},
            {646,"vcmpgtuw"},{710,"vcmpgtfp"},{774,"vcmpgtsb"},{838,"vcmpgtsh"},{902,"vcmpgtsw"},{966,"vcmpbfp"},
        };
        static const std::map<uint32_t, std::pair<const char*, bool>> va = {   // name, saturating
            {32,{"vmhaddshs",true}},{33,{"vmhraddshs",true}},{34,{"vmladduhm",false}},{36,{"vmsumubm",false}},{37,{"vmsummbm",false}},
            {38,{"vmsumuhm",false}},{39,{"vmsumuhs",true}},{40,{"vmsumshm",false}},{41,{"vmsumshs",true}},{42,{"vsel",false}},
            {43,{"vperm",false}},{46,{"vmaddfp",false}},{47,{"vnmsubfp",false}},
        };
        int d = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc = (w >> 6) & 31;
        auto V = [](int r) { return fmt("&c->v[%d]", r); };
        uint32_t x6 = w & 0x3F, x11 = w & 0x7FF;
        if (x6 >= 32 && x6 <= 47) {
            if (x6 == 44) return fmt("vsldoi(%s,%s,%s,%d);", V(d).c_str(), V(ra).c_str(), V(rb).c_str(), rc & 15);
            auto it = va.find(x6);
            if (it == va.end()) return unimpl(a, fmt("va%u", x6).c_str());
            // VA: vmaddfp/vnmsubfp are D = A*C + B, i.e. (d, a, c, b); the integer forms are (d, a, b, c)
            bool fp = x6 >= 46;
            std::string args = fp ? V(d) + "," + V(ra) + "," + V(rc) + "," + V(rb) : V(d) + "," + V(ra) + "," + V(rb) + "," + V(rc);
            return fmt("%s(%s%s);", it->second.first, it->second.second ? "c," : "", args.c_str());
        }
        if (x11 == 1540) return fmt("memset(&c->v[%d],0,16);VW(c->v[%d],3)=c->vscr;", d, d);   // mfvscr
        if (x11 == 1604) return fmt("c->vscr=VW(c->v[%d],3);", rb);                              // mtvscr
        auto ci = cmp.find(x11 & 0x3FF);
        if (ci != cmp.end() && vx.find(x11) == vx.end()) {
            std::string s = fmt("%s(%s,%s,%s);", ci->second, V(d).c_str(), V(ra).c_str(), V(rb).c_str());
            if (x11 & 0x400) s += fmt("vmx_cr6(c,%s);", V(d).c_str());
            return s;
        }
        auto it = vx.find(x11);
        if (it == vx.end()) return unimpl(a, fmt("vx%u", x11).c_str());
        const char* n = it->second.n;
        switch (it->second.kind) {
        case 0: return fmt("%s(%s,%s,%s);", n, V(d).c_str(), V(ra).c_str(), V(rb).c_str());
        case 1: return fmt("%s(c,%s,%s,%s);", n, V(d).c_str(), V(ra).c_str(), V(rb).c_str());
        case 2: return fmt("%s(%s,%s);", n, V(d).c_str(), V(rb).c_str());
        case 3: return fmt("%s(%s,%s,%d);", n, V(d).c_str(), V(rb).c_str(), ra);
        case 4: return fmt("%s(%s,%d);", n, V(d).c_str(), (ra & 16) ? ra - 32 : ra);
        default: return fmt("%s(c,%s,%s,%d);", n, V(d).c_str(), V(rb).c_str(), ra);
        }
    }

    void emit_func(Func& f, std::string& out, std::set<std::string>& decls) {
        out += "void " + name(f.start) + "(PPU*restrict c){\n";
        out += fmt("PPU_ENTER(0x%08Xu);\n", f.start);
        out += fmt("goto L_%08X;\n", f.start);
        for (auto& [a, w] : f.insns) {
            out += fmt("L_%08X:", a);
            if (w == 0xFFFFFFFFu) {   // fell into another function
                decls.insert(name(a));
                out += fmt("%s(c);return;\n", name(a).c_str());
                continue;
            }
            bool term = false;
            out += insn(f, a, w, term, decls);
            if (!term && !f.insns.count(a + 4)) {   // the walk stopped (end of code): continue wherever a+4 is
                decls.insert(name(a + 4));
                out += fmt("%s(c);return;", name(a + 4).c_str());
            }
            out += "\n";
            st.instructions++;
        }
        out += "}\n";
    }
};

}  // namespace

bool recomp_ppu(const Ps3Elf& e, const RecompPpuOptions& opt, const std::string& out_dir, RecompPpuStats& st, std::string& err) {
    Ctx x(e, st);
    x.add(e.entry);
    for (auto& [code, toc] : e.opds) x.add(code);
    for (uint32_t a : opt.extra_entries) x.add(a);
    x.discover();
    std::vector<Func*> fs;
    for (auto& kv : x.funcs) fs.push_back(&kv.second);
    st.functions = fs.size();
    size_t per = std::max<uint32_t>(opt.funcs_per_file, 1);
    size_t nfiles = (fs.size() + per - 1) / per;
    for (size_t k = 0; k < nfiles; ++k) {
        std::string body;
        std::set<std::string> decls;
        for (size_t i = k * per; i < std::min(fs.size(), (k + 1) * per); ++i) x.emit_func(*fs[i], body, decls);
        std::string head = "#define KILN_PPU_CODE 1\n#include \"ppu_vmx.h\"\n";
        for (auto& dn : decls) head += "void " + dn + "(PPU*);\n";
        std::string path = fmt("%s/ppu_funcs_%03zu.c", out_dir.c_str(), k);
        std::string all = head + body;
        std::ifstream old(path, std::ios::binary);
        std::string prev((std::istreambuf_iterator<char>(old)), {});
        if (prev != all) {
            std::ofstream o(path, std::ios::binary);
            if (!o) { err = "can't write " + path; return false; }
            o << all;
        }
    }
    st.files = nfiles;
    // the table: every function by address (sorted), for indirect calls
    std::string t = "#include \"ppu_rt.h\"\n";
    for (Func* f : fs) t += "void " + Ctx::name(f->start) + "(PPU*);\n";
    t += "const PpuTableEntry ppu_table[] = {\n";
    for (Func* f : fs) t += fmt("{0x%08Xu,%s},\n", f->start, Ctx::name(f->start).c_str());
    t += "};\nconst unsigned ppu_table_n = sizeof ppu_table / sizeof ppu_table[0];\n";
    // functions referenced but never discovered (outside the code, or bad): stubs so the files link
    std::set<std::string> have;
    for (Func* f : fs) have.insert(Ctx::name(f->start));
    std::ofstream(out_dir + "/ppu_table.c", std::ios::binary) << t;
    return true;
}

} // namespace kiln
