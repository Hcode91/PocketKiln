// PocketKiln - the PS2 Emotion Engine recompiler (see recomp_ee.h).
//
// Each guest function becomes "void ee_XXXXXXXX(Ee* c)": registers live in the Ee struct, memory is reached
// through the inline helpers in ee_rt.h. A function is the code from its entry up to the next known entry, so
// splitting one (a pointer into its middle, a branch from elsewhere) costs only a tail call (clang musttail).
// Delay slots: the slot is done after the branch condition is taken and before the branch.
//
// Calls and returns: jal calls the target as a C function. "jr ra" sets c->ret to where it goes and returns; the
// caller carries on only if that is its own return address, else it returns too, so a jump through a register to
// a return address further up (or a longjmp) unwinds to the frame that expects it; the runtime's dispatcher
// takes over at the top. jr to anything else (jump tables, function pointers) goes through the runtime's table.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ee.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

namespace kiln {

// ---- the ELF ----

bool Ps2Elf::load(const std::string& path, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "can't open " + path; return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    return load(d, err);
}

bool Ps2Elf::load(const std::vector<uint8_t>& d, std::string& err) {
    auto u16 = [&](size_t o) -> uint32_t { return o + 2 <= d.size() ? d[o] | d[o + 1] << 8 : 0; };
    auto u32 = [&](size_t o) -> uint32_t { return o + 4 <= d.size() ? d[o] | d[o + 1] << 8 | d[o + 2] << 16 | (uint32_t)d[o + 3] << 24 : 0; };
    if (d.size() < 52 || memcmp(d.data(), "\x7F" "ELF\x01\x01", 6) != 0 || u16(18) != 8) {
        err = "not a PS2 executable (a 32-bit little-endian MIPS ELF)";
        return false;
    }
    entry = u32(24);
    uint32_t phoff = u32(28), shoff = u32(32), phn = u16(44), phsz = u16(42), shn = u16(48), shsz = u16(46), shstr = u16(50);
    text_start = text_end = 0;
    for (uint32_t i = 0; i < phn; ++i) {
        size_t p = phoff + (size_t)i * phsz;
        if (u32(p) != 1) continue;   // PT_LOAD
        Seg s;
        uint32_t off = u32(p + 4);
        s.va = u32(p + 8);
        s.filesz = u32(p + 16);
        s.memsz = u32(p + 20);
        if ((uint64_t)off + s.filesz > d.size()) { err = "the executable is cut short"; return false; }
        s.data.assign(d.begin() + off, d.begin() + off + s.filesz);
        if ((u32(p + 24) & 1) && !text_end) { text_start = s.va; text_end = s.va + s.filesz; }
        segs.push_back(std::move(s));
    }
    if (segs.empty()) { err = "the executable has nothing to load"; return false; }
    if (shoff && shn && shoff + (size_t)shn * shsz <= d.size()) {
        uint32_t stroff = shstr < shn ? u32(shoff + (size_t)shstr * shsz + 16) : 0;
        for (uint32_t i = 0; i < shn; ++i) {
            size_t p = shoff + (size_t)i * shsz;
            Sec s;
            for (size_t k = stroff + u32(p); k < d.size() && d[k]; ++k) s.name += (char)d[k];
            s.type = u32(p + 4);
            s.flags = u32(p + 8);
            s.va = u32(p + 12);
            s.off = u32(p + 16);
            s.size = u32(p + 20);
            if (s.name == ".text" && s.va) { text_start = s.va; text_end = s.va + s.size; }
            secs.push_back(s);
        }
    }
    if (!text_end) { text_start = segs[0].va; text_end = segs[0].va + segs[0].filesz; }
    return true;
}

const uint8_t* Ps2Elf::ptr(uint32_t va, uint32_t len) const {
    for (auto& s : segs)
        if (va >= s.va && (uint64_t)va + len <= (uint64_t)s.va + s.filesz) return s.data.data() + (va - s.va);
    return nullptr;
}

uint32_t Ps2Elf::u32(uint32_t va) const {
    const uint8_t* p = ptr(va, 4);
    return p ? p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}

namespace {

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

// the memory being recompiled: code range plus everything else that can be scanned for pointers
struct Image {
    uint32_t text_start = 0, text_end = 0;
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> mem;   // va, bytes
    uint32_t u32(uint32_t va) const {
        for (auto& [b, v] : mem)
            if (va >= b && (uint64_t)va + 4 <= (uint64_t)b + v->size()) {
                const uint8_t* p = v->data() + (va - b);
                return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
            }
        return 0;
    }
    bool code(uint32_t a) const { return (a & 3) == 0 && a >= text_start && a < text_end; }
};

enum Kind { K_NONE, K_BR, K_BRL, K_J, K_JAL, K_JR, K_JALR, K_BAL, K_BALL };

struct Ctx {
    const Image& im;
    const RecompEeOptions& opt;
    RecompEeStats& st;
    std::set<uint32_t> starts;
    Ctx(const Image& i, const RecompEeOptions& o, RecompEeStats& s) : im(i), opt(o), st(s) {}

    std::string name(uint32_t a) const { return fmt("%s_%08X", opt.prefix.c_str(), a); }
    uint32_t end_of(uint32_t s) const {
        auto it = starts.upper_bound(s);
        return it == starts.end() ? im.text_end : std::min(*it, im.text_end);
    }

    // what kind of control transfer w at a is, and its static target
    static Kind kind(uint32_t a, uint32_t w, uint32_t& t) {
        uint32_t op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31;
        uint32_t br = a + 4 + ((uint32_t)(int32_t)(int16_t)(w & 0xFFFF) << 2);
        t = br;
        switch (op) {
        case 0: {
            uint32_t fn = w & 63;
            if (fn == 8) return K_JR;
            if (fn == 9) return K_JALR;
            return K_NONE;
        }
        case 1:
            switch (rt) {
            case 0: case 1: return K_BR;
            case 2: case 3: return K_BRL;
            case 16: case 17: return K_BAL;
            case 18: case 19: return K_BALL;
            default: return K_NONE;
            }
        case 2: t = ((a + 4) & 0xF0000000u) | ((w & 0x03FFFFFF) << 2); return K_J;
        case 3: t = ((a + 4) & 0xF0000000u) | ((w & 0x03FFFFFF) << 2); return K_JAL;
        case 4: case 5: case 6: case 7: return K_BR;
        case 20: case 21: case 22: case 23: return K_BRL;
        case 16: case 17: case 18:   // BC0/BC1/BC2
            if (rs == 8) return (rt & 2) ? K_BRL : K_BR;
            return K_NONE;
        default: return K_NONE;
        }
    }

    // ---- function discovery ----
    void discover() {
        uint32_t lui_val[32] = {}, lui_at[32] = {};
        for (size_t scan = 0; scan < im.mem.size(); ++scan) {
            auto& [b, v] = im.mem[scan];
            for (size_t o = 0; o + 4 <= v->size(); o += 4) {
                const uint8_t* p = v->data() + o;
                uint32_t a = b + (uint32_t)o;
                uint32_t x = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
                if (im.code(a)) {
                    uint32_t t;
                    if (kind(a, x, t) == K_JAL && im.code(t)) starts.insert(t);
                    // addresses made by lui + addiu / ori (function pointers handed to the kernel, callbacks)
                    uint32_t op = x >> 26, rs = (x >> 21) & 31, rt = (x >> 16) & 31;
                    if (op == 0x0F) { lui_val[rt] = x << 16; lui_at[rt] = a; }
                    else if ((op == 0x09 || op == 0x0D) && lui_at[rs] && a - lui_at[rs] <= 64) {
                        uint32_t v = op == 0x09 ? lui_val[rs] + (uint32_t)(int32_t)(int16_t)(x & 0xFFFF) : lui_val[rs] | (x & 0xFFFF);
                        if (im.code(v)) starts.insert(v);
                    }
                } else if (im.code(x)) {
                    starts.insert(x);   // a pointer to code (function tables, jump tables, callbacks)
                }
            }
        }
        // branches out of a function, and code after a slot that ends one: entries too, until nothing changes
        for (bool changed = true; changed;) {
            changed = false;
            std::vector<uint32_t> add;
            for (auto it = starts.begin(); it != starts.end(); ++it) {
                uint32_t s = *it, e = end_of(s);
                for (uint32_t a = s; a < e; a += 4) {
                    uint32_t t;
                    Kind k = kind(a, im.u32(a), t);
                    if ((k == K_BR || k == K_BRL || k == K_J || k == K_BAL || k == K_BALL) && im.code(t) && (t < s || t >= e))
                        add.push_back(t);
                    if (k != K_NONE && a + 4 == e && im.code(a + 8)) add.push_back(a + 8);
                }
            }
            for (uint32_t t : add) if (starts.insert(t).second) changed = true;
        }
    }

    // ---- code ----
    static std::string R(int n) { return n ? fmt("c->r[%d].d[0]", n) : std::string("0ull"); }
    static std::string RW(int n) { return fmt("c->r[%d].w[0]", n); }   // low word (0 for r0: never written)
    std::string unimpl(uint32_t a, const std::string& what) {
        st.unimplemented[what]++;
        return fmt("ee_unimpl(c,0x%08Xu,\"%s\");", a, what.c_str());
    }
    static std::string set(int d, const std::string& v) { return d ? fmt("c->r[%d].d[0]=%s;", d, v.c_str()) : std::string(";"); }
    static std::string setsx(int d, const std::string& v) {
        return d ? fmt("c->r[%d].d[0]=SX32(%s);", d, v.c_str()) : std::string(";");
    }

    std::string special(uint32_t a, uint32_t w) {
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31, fn = w & 63;
        std::string S = R(rs), T = R(rt);
        switch (fn) {
        case 0x00: return setsx(rd, fmt("(uint32_t)%s<<%d", T.c_str(), sa));
        case 0x02: return setsx(rd, fmt("(uint32_t)%s>>%d", T.c_str(), sa));
        case 0x03: return setsx(rd, fmt("(int32_t)%s>>%d", T.c_str(), sa));
        case 0x04: return setsx(rd, fmt("(uint32_t)%s<<(%s&31)", T.c_str(), S.c_str()));
        case 0x06: return setsx(rd, fmt("(uint32_t)%s>>(%s&31)", T.c_str(), S.c_str()));
        case 0x07: return setsx(rd, fmt("(int32_t)%s>>(%s&31)", T.c_str(), S.c_str()));
        case 0x0A: return rd ? fmt("if(%s==0)c->r[%d].d[0]=%s;", T.c_str(), rd, S.c_str()) : ";";   // movz
        case 0x0B: return rd ? fmt("if(%s!=0)c->r[%d].d[0]=%s;", T.c_str(), rd, S.c_str()) : ";";   // movn
        case 0x0C: return fmt("ee_syscall(c,0x%08Xu);", a);
        case 0x0D: return fmt("ee_break(c,0x%08Xu);", a);
        case 0x0F: return ";";   // sync
        case 0x10: return set(rd, "c->hi.d[0]");
        case 0x11: return fmt("c->hi.d[0]=%s;", S.c_str());
        case 0x12: return set(rd, "c->lo.d[0]");
        case 0x13: return fmt("c->lo.d[0]=%s;", S.c_str());
        case 0x14: return set(rd, fmt("%s<<(%s&63)", T.c_str(), S.c_str()));
        case 0x16: return set(rd, fmt("%s>>(%s&63)", T.c_str(), S.c_str()));
        case 0x17: return set(rd, fmt("(uint64_t)((int64_t)%s>>(%s&63))", T.c_str(), S.c_str()));
        case 0x18: case 0x19: {   // mult / multu (R5900: rd too)
            std::string p = fn == 0x18 ? fmt("(int64_t)(int32_t)%s*(int64_t)(int32_t)%s", S.c_str(), T.c_str())
                                       : fmt("(int64_t)((uint64_t)(uint32_t)%s*(uint64_t)(uint32_t)%s)", S.c_str(), T.c_str());
            return fmt("{int64_t p_=%s;c->lo.d[0]=SX32(p_);c->hi.d[0]=SX32(p_>>32);%s}", p.c_str(), rd ? fmt("c->r[%d].d[0]=c->lo.d[0];", rd).c_str() : "");
        }
        case 0x1A: return fmt("ee_div(&c->lo.d[0],&c->hi.d[0],(int32_t)%s,(int32_t)%s);", S.c_str(), T.c_str());
        case 0x1B: return fmt("ee_divu(&c->lo.d[0],&c->hi.d[0],(uint32_t)%s,(uint32_t)%s);", S.c_str(), T.c_str());
        case 0x20: case 0x21: return setsx(rd, fmt("(uint32_t)%s+(uint32_t)%s", S.c_str(), T.c_str()));
        case 0x22: case 0x23: return setsx(rd, fmt("(uint32_t)%s-(uint32_t)%s", S.c_str(), T.c_str()));
        case 0x24: return set(rd, S + "&" + T);
        case 0x25: return set(rd, S + "|" + T);
        case 0x26: return set(rd, S + "^" + T);
        case 0x27: return set(rd, "~(" + S + "|" + T + ")");
        case 0x28: return set(rd, "c->sa");   // mfsa
        case 0x29: return fmt("c->sa=(uint32_t)%s;", S.c_str());   // mtsa
        case 0x2A: return set(rd, fmt("(int64_t)%s<(int64_t)%s", S.c_str(), T.c_str()));
        case 0x2B: return set(rd, fmt("%s<%s", S.c_str(), T.c_str()));
        case 0x2C: case 0x2D: return set(rd, S + "+" + T);
        case 0x2E: case 0x2F: return set(rd, S + "-" + T);
        case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x36: return ";";   // traps: never taken here
        case 0x38: return set(rd, fmt("%s<<%d", T.c_str(), sa));
        case 0x3A: return set(rd, fmt("%s>>%d", T.c_str(), sa));
        case 0x3B: return set(rd, fmt("(uint64_t)((int64_t)%s>>%d)", T.c_str(), sa));
        case 0x3C: return set(rd, fmt("%s<<%d", T.c_str(), sa + 32));
        case 0x3E: return set(rd, fmt("%s>>%d", T.c_str(), sa + 32));
        case 0x3F: return set(rd, fmt("(uint64_t)((int64_t)%s>>%d)", T.c_str(), sa + 32));
        default: return unimpl(a, fmt("special.%02x", fn));
        }
    }

    std::string mmi(uint32_t a, uint32_t w) {
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31, fn = w & 63;
        std::string S = R(rs), T = R(rt);
        auto op3 = [&](const char* n) {   // 128-bit rd = op(rs, rt); rd 0 still does HI/LO side effects
            return fmt("mmi_%s(c,&c->r[%d],&c->r[%d],&c->r[%d]);", n, rd ? rd : 0, rs, rt);
        };
        static const char* m0[32] = {"paddw","psubw","pcgtw","pmaxw","paddh","psubh","pcgth","pmaxh","paddb","psubb","pcgtb",0,0,0,0,0,
                                     "paddsw","psubsw","pextlw","ppacw","paddsh","psubsh","pextlh","ppach","paddsb","psubsb","pextlb","ppacb",0,0,"pext5","ppac5"};
        static const char* m1[32] = {0,"pabsw","pceqw","pminw","padsbh","pabsh","pceqh","pminh",0,0,"pceqb",0,0,0,0,0,
                                     "padduw","psubuw","pextuw",0,"padduh","psubuh","pextuh",0,"paddub","psubub","pextub","qfsrv",0,0,0,0};
        static const char* m2[32] = {"pmaddw",0,"psllvw","psrlvw","pmsubw",0,0,0,"pmfhi","pmflo","pinth",0,"pmultw","pdivw","pcpyld",0,
                                     "pmaddh","phmadh","pand","pxor","pmsubh","phmsbh",0,0,0,0,"pexeh","prevh","pmulth","pdivbw","pexew","prot3w"};
        static const char* m3[32] = {"pmadduw",0,0,"psravw",0,0,0,0,"pmthi","pmtlo","pinteh",0,"pmultuw","pdivuw","pcpyud",0,
                                     0,0,"por","pnor",0,0,0,0,0,0,"pexch","pcpyh",0,0,"pexcw",0};
        const char** tab = nullptr;
        switch (fn) {
        case 0x00: case 0x01: case 0x20: case 0x21: {   // madd, maddu, madd1, maddu1
            bool one = fn >= 0x20, u = fn & 1;
            std::string H = one ? "c->hi.d[1]" : "c->hi.d[0]", L = one ? "c->lo.d[1]" : "c->lo.d[0]";
            std::string p = u ? fmt("(int64_t)((uint64_t)(uint32_t)%s*(uint64_t)(uint32_t)%s)", S.c_str(), T.c_str())
                              : fmt("(int64_t)(int32_t)%s*(int64_t)(int32_t)%s", S.c_str(), T.c_str());
            return fmt("{int64_t p_=(int64_t)(((uint64_t)(uint32_t)%s<<32)|(uint32_t)%s)+%s;%s=SX32(p_);%s=SX32(p_>>32);%s}", H.c_str(),
                       L.c_str(), p.c_str(), L.c_str(), H.c_str(), rd ? fmt("c->r[%d].d[0]=%s;", rd, L.c_str()).c_str() : "");
        }
        case 0x04: return rd ? fmt("mmi_plzcw(&c->r[%d],&c->r[%d]);", rd, rs) : ";";
        case 0x10: return set(rd, "c->hi.d[1]");
        case 0x11: return fmt("c->hi.d[1]=%s;", S.c_str());
        case 0x12: return set(rd, "c->lo.d[1]");
        case 0x13: return fmt("c->lo.d[1]=%s;", S.c_str());
        case 0x18: case 0x19: {
            std::string p = fn == 0x18 ? fmt("(int64_t)(int32_t)%s*(int64_t)(int32_t)%s", S.c_str(), T.c_str())
                                       : fmt("(int64_t)((uint64_t)(uint32_t)%s*(uint64_t)(uint32_t)%s)", S.c_str(), T.c_str());
            return fmt("{int64_t p_=%s;c->lo.d[1]=SX32(p_);c->hi.d[1]=SX32(p_>>32);%s}", p.c_str(), rd ? fmt("c->r[%d].d[0]=c->lo.d[1];", rd).c_str() : "");
        }
        case 0x1A: return fmt("ee_div(&c->lo.d[1],&c->hi.d[1],(int32_t)%s,(int32_t)%s);", S.c_str(), T.c_str());
        case 0x1B: return fmt("ee_divu(&c->lo.d[1],&c->hi.d[1],(uint32_t)%s,(uint32_t)%s);", S.c_str(), T.c_str());
        case 0x08: tab = m0; break;
        case 0x28: tab = m1; break;
        case 0x09: tab = m2; break;
        case 0x29: tab = m3; break;
        case 0x30: return fmt("mmi_pmfhl(c,&c->r[%d],%d);", rd, sa);
        case 0x31: return fmt("mmi_pmthl(c,&c->r[%d],%d);", rs, sa);
        case 0x34: case 0x36: case 0x37: case 0x3C: case 0x3E: case 0x3F: {
            static const std::map<int, const char*> sh = {{0x34,"psllh"},{0x36,"psrlh"},{0x37,"psrah"},{0x3C,"psllw"},{0x3E,"psrlw"},{0x3F,"psraw"}};
            return rd ? fmt("mmi_%s(&c->r[%d],&c->r[%d],%d);", sh.at(fn), rd, rt, sa) : ";";
        }
        default: return unimpl(a, fmt("mmi.%02x", fn));
        }
        const char* n = tab[sa];
        if (!n) return unimpl(a, fmt("mmi.%02x.%d", fn, sa));
        // the ones that only touch rd: nothing to do for rd 0
        bool hilo = !strncmp(n, "pmult", 5) || !strncmp(n, "pmadd", 5) || !strncmp(n, "pmsub", 5) || !strncmp(n, "pdiv", 4) ||
                    !strcmp(n, "phmadh") || !strcmp(n, "phmsbh") || !strcmp(n, "pmthi") || !strcmp(n, "pmtlo");
        if (!rd && !hilo) return ";";
        return op3(n);
    }

    std::string mem(uint32_t a, uint32_t w) {
        int op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31;
        int16_t imm = (int16_t)(w & 0xFFFF);
        std::string A = fmt("(uint32_t)(%s+%d)", RW(rs).c_str(), imm);
        if (!rs) A = fmt("0x%08Xu", (uint32_t)(int32_t)imm);
        std::string T = R(rt);
        switch (op) {
        case 0x1A: return fmt("ee_ldl(c,%s,%d);", A.c_str(), rt);
        case 0x1B: return fmt("ee_ldr(c,%s,%d);", A.c_str(), rt);
        case 0x1E: return rt ? fmt("LQ(%s,&c->r[%d]);", A.c_str(), rt) : fmt("{EeR t_;LQ(%s,&t_);}", A.c_str());
        case 0x1F: return fmt("SQ(%s,&c->r[%d]);", A.c_str(), rt);
        case 0x20: return rt ? set(rt, fmt("(uint64_t)(int64_t)(int8_t)LB(%s)", A.c_str())) : fmt("(void)LB(%s);", A.c_str());
        case 0x21: return rt ? set(rt, fmt("(uint64_t)(int64_t)(int16_t)LH(%s)", A.c_str())) : fmt("(void)LH(%s);", A.c_str());
        case 0x22: return fmt("ee_lwl(c,%s,%d);", A.c_str(), rt);
        case 0x23: return rt ? set(rt, fmt("SX32(LW(%s))", A.c_str())) : fmt("(void)LW(%s);", A.c_str());
        case 0x24: return rt ? set(rt, fmt("(uint64_t)LB(%s)", A.c_str())) : fmt("(void)LB(%s);", A.c_str());
        case 0x25: return rt ? set(rt, fmt("(uint64_t)LH(%s)", A.c_str())) : fmt("(void)LH(%s);", A.c_str());
        case 0x26: return fmt("ee_lwr(c,%s,%d);", A.c_str(), rt);
        case 0x27: return rt ? set(rt, fmt("(uint64_t)LW(%s)", A.c_str())) : fmt("(void)LW(%s);", A.c_str());
        case 0x28: return fmt("SB(%s,(uint8_t)%s);", A.c_str(), T.c_str());
        case 0x29: return fmt("SH(%s,(uint16_t)%s);", A.c_str(), T.c_str());
        case 0x2A: return fmt("ee_swl(c,%s,%d);", A.c_str(), rt);
        case 0x2B: return fmt("SW(%s,(uint32_t)%s);", A.c_str(), T.c_str());
        case 0x2C: return fmt("ee_sdl(c,%s,%d);", A.c_str(), rt);
        case 0x2D: return fmt("ee_sdr(c,%s,%d);", A.c_str(), rt);
        case 0x2E: return fmt("ee_swr(c,%s,%d);", A.c_str(), rt);
        case 0x2F: case 0x33: return ";";   // cache, pref
        case 0x31: return fmt("c->fpr.u[%d]=LW(%s);", rt, A.c_str());
        case 0x36: return rt ? fmt("LQ(%s,&EE_VU0->vf[%d]);", A.c_str(), rt) : fmt("{EeR t_;LQ(%s,&t_);}", A.c_str());
        case 0x37: return rt ? set(rt, fmt("LD(%s)", A.c_str())) : fmt("(void)LD(%s);", A.c_str());
        case 0x39: return fmt("SW(%s,c->fpr.u[%d]);", A.c_str(), rt);
        case 0x3E: return fmt("SQ(%s,&EE_VU0->vf[%d]);", A.c_str(), rt);
        case 0x3F: return fmt("SD(%s,%s);", A.c_str(), T.c_str());
        default: return unimpl(a, fmt("op%02x", op));
        }
    }

    std::string cop0(uint32_t a, uint32_t w) {
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, fn = w & 63;
        if (rs == 0) return set(rt, fmt("SX32(ee_mfc0(c,%d))", rd));
        if (rs == 4) return fmt("ee_mtc0(c,%d,(uint32_t)%s);", rd, R(rt).c_str());
        if (rs == 16) {
            switch (fn) {
            case 0x38: return "ee_ei(c);";
            case 0x39: return "ee_di(c);";
            case 0x18: return "c->ret=ee_eret(c);return;";
            case 0x01: case 0x02: case 0x06: case 0x08: return ";";   // tlbr tlbwi tlbwr tlbp
            default: return unimpl(a, fmt("cop0.%02x", fn));
            }
        }
        return unimpl(a, fmt("cop0.rs%d", rs));
    }

    std::string cop1(uint32_t a, uint32_t w) {
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, fn = w & 63;
        std::string FS = fmt("c->fpr.f[%d]", fs), FT = fmt("c->fpr.f[%d]", rt), FD = fmt("c->fpr.f[%d]", fd);
        switch (rs) {
        case 0: return set(rt, fmt("SX32(c->fpr.u[%d])", fs));
        case 2: return set(rt, fmt("SX32(%s)", fs == 31 ? "c->fcr31" : fs == 0 ? "0x2E30u" : "0u"));
        case 4: return fmt("c->fpr.u[%d]=(uint32_t)%s;", fs, R(rt).c_str());
        case 6: return fs == 31 ? fmt("c->fcr31=(uint32_t)%s;", R(rt).c_str()) : std::string(";");
        case 16:
            switch (fn) {
            case 0x00: return fmt("%s=fpu_clamp(%s+%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x01: return fmt("%s=fpu_clamp(%s-%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x02: return fmt("%s=fpu_clamp(%s*%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x03: return fmt("%s=fpu_div(c,%s,%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x04: return fmt("%s=sqrtf(fabsf(%s));", FD.c_str(), FT.c_str());
            case 0x05: return fmt("%s=fabsf(%s);", FD.c_str(), FS.c_str());
            case 0x06: return fmt("c->fpr.u[%d]=c->fpr.u[%d];", fd, fs);
            case 0x07: return fmt("c->fpr.u[%d]=c->fpr.u[%d]^0x80000000u;", fd, fs);
            case 0x16: return fmt("%s=fpu_div(c,%s,sqrtf(fabsf(%s)));", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x18: return fmt("c->acc=fpu_clamp(%s+%s);", FS.c_str(), FT.c_str());
            case 0x19: return fmt("c->acc=fpu_clamp(%s-%s);", FS.c_str(), FT.c_str());
            case 0x1A: return fmt("c->acc=fpu_clamp(%s*%s);", FS.c_str(), FT.c_str());
            case 0x1C: return fmt("%s=fpu_clamp(c->acc+%s*%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x1D: return fmt("%s=fpu_clamp(c->acc-%s*%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x1E: return fmt("c->acc=fpu_clamp(c->acc+%s*%s);", FS.c_str(), FT.c_str());
            case 0x1F: return fmt("c->acc=fpu_clamp(c->acc-%s*%s);", FS.c_str(), FT.c_str());
            case 0x24: return fmt("c->fpr.u[%d]=(uint32_t)fpu_cvtw(%s);", fd, FS.c_str());
            case 0x28: return fmt("%s=fmaxf(%s,%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x29: return fmt("%s=fminf(%s,%s);", FD.c_str(), FS.c_str(), FT.c_str());
            case 0x30: return "c->fcr31&=~0x800000u;";
            case 0x32: return fmt("FPU_C(c,%s==%s);", FS.c_str(), FT.c_str());
            case 0x34: return fmt("FPU_C(c,%s<%s);", FS.c_str(), FT.c_str());
            case 0x36: return fmt("FPU_C(c,%s<=%s);", FS.c_str(), FT.c_str());
            default: return unimpl(a, fmt("cop1.s.%02x", fn));
            }
        case 20:
            if (fn == 0x20) return fmt("%s=(float)(int32_t)c->fpr.u[%d];", FD.c_str(), fs);
            return unimpl(a, fmt("cop1.w.%02x", fn));
        default: return unimpl(a, fmt("cop1.rs%d", rs));
        }
    }

    std::string cop2(uint32_t a, uint32_t w) {
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31;
        if (rs & 16) {   // a VU0 macro instruction
            st.via_runtime["vu0 macro"]++;
            return fmt("vu0_macro(c,0x%08Xu);", w);
        }
        switch (rs) {
        case 1: return rt ? fmt("ee_vu0_sync(c);c->r[%d]=EE_VU0->vf[%d];", rt, rd) : std::string(";");   // qmfc2
        case 2: return set(rt, fmt("SX32(vu0_cfc2(c,%d))", rd));                                   // cfc2
        case 5: return rd ? fmt("ee_vu0_sync(c);EE_VU0->vf[%d]=c->r[%d];", rd, rt) : std::string(";");   // qmtc2
        case 6: return fmt("vu0_ctc2(c,%d,(uint32_t)%s);", rd, R(rt).c_str());                     // ctc2
        default: return unimpl(a, fmt("cop2.rs%d", rs));
        }
    }

    // the condition of a conditional branch, as a C expression
    std::string cond(uint32_t w) {
        int op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31;
        std::string S = fmt("(int64_t)%s", R(rs).c_str()), T = R(rt);
        switch (op) {
        case 1: return (rt & 1) ? S + ">=0" : S + "<0";
        case 4: case 20: return R(rs) + "==" + T;
        case 5: case 21: return R(rs) + "!=" + T;
        case 6: case 22: return S + "<=0";
        case 7: case 23: return S + ">0";
        case 16: return (rt & 1) ? "ee_bc0(c)" : "!ee_bc0(c)";
        case 17: return (rt & 1) ? "(c->fcr31&0x800000u)" : "!(c->fcr31&0x800000u)";
        case 18: return (rt & 1) ? "ee_bc2(c)" : "!ee_bc2(c)";
        }
        return "0";
    }

    // one non-control instruction
    std::string plain(uint32_t a, uint32_t w) {
        if (w == 0) return ";";
        int op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31;
        uint32_t uimm = w & 0xFFFF;
        int32_t simm = (int16_t)uimm;
        std::string S = R(rs);
        switch (op) {
        case 0x00: return special(a, w);
        case 0x01:
            if (rt == 24) return fmt("c->sa=(((uint32_t)%s&15)^(%u&15))*8;", S.c_str(), uimm);
            if (rt == 25) return fmt("c->sa=(((uint32_t)%s&7)^(%u&7))*16;", S.c_str(), uimm);
            if (rt >= 8 && rt <= 14) return ";";   // trap-immediate
            return unimpl(a, fmt("regimm.%d", rt));
        case 0x08: case 0x09: return setsx(rt, fmt("(uint32_t)%s+%du", S.c_str(), simm));
        case 0x0A: return set(rt, fmt("(int64_t)%s<%dll", S.c_str(), simm));
        case 0x0B: return set(rt, fmt("%s<0x%llXull", S.c_str(), (unsigned long long)(int64_t)simm));
        case 0x0C: return set(rt, fmt("%s&0x%Xull", S.c_str(), uimm));
        case 0x0D: return set(rt, fmt("%s|0x%Xull", S.c_str(), uimm));
        case 0x0E: return set(rt, fmt("%s^0x%Xull", S.c_str(), uimm));
        case 0x0F: return set(rt, fmt("0x%llXull", (unsigned long long)(int64_t)(int32_t)(uimm << 16)));
        case 0x10: return cop0(a, w);
        case 0x11: return cop1(a, w);
        case 0x12: return cop2(a, w);
        case 0x18: case 0x19: return set(rt, fmt("%s+%dll", S.c_str(), simm));
        case 0x1C: return mmi(a, w);
        default: return mem(a, w);
        }
    }

    bool is_tail_target(uint32_t t) const { return starts.count(t) != 0; }

    // a jump to t from inside [s, e): a goto, or a tail call to the function there
    std::string go(uint32_t from, uint32_t t, uint32_t s, uint32_t e, std::set<std::string>& decls) {
        std::string tick = t <= from ? "EE_TICK(c);" : "";
        if (t >= s && t < e) return tick + fmt("goto L_%08X;", t);
        if (!im.code(t)) return fmt("ee_jr(c,0x%08Xu);return;", t);
        decls.insert(name(t));
        return tick + fmt("EE_TAIL(%s);", name(t).c_str());
    }

    void emit_func(uint32_t s, std::string& out, std::set<std::string>& decls) {
        uint32_t e = end_of(s);
        out += "void " + name(s) + "(Ee*c){\n";
        for (uint32_t a = s; a < e; a += 4) {
            uint32_t w = im.u32(a), t = 0;
            Kind k = kind(a, w, t);
            out += fmt("L_%08X:", a);
            st.instructions++;
            if (k == K_NONE) {
                out += plain(a, w);
                if (a + 4 == e) {   // runs into the next function
                    decls.insert(name(e));
                    out += im.code(e) ? fmt("EE_TAIL(%s);", name(e).c_str()) : std::string("ee_unimpl(c,0,\"ran off the code\");return;");
                }
                out += "\n";
                continue;
            }
            uint32_t sw = im.u32(a + 4);
            uint32_t ts;
            std::string slot = kind(a + 4, sw, ts) != K_NONE ? unimpl(a + 4, "branch in a delay slot") : plain(a + 4, sw);
            std::string next = go(a, a + 8, s, e, decls);
            if (a + 8 > a && a + 8 >= e) next = im.code(a + 8) ? (decls.insert(name(a + 8)), fmt("EE_TAIL(%s);", name(a + 8).c_str()))
                                                                 : std::string("ee_unimpl(c,0,\"ran off the code\");return;");
            switch (k) {
            case K_BR: case K_BAL:
                out += fmt("{int t_=%s;", cond(w).c_str());
                if (k == K_BAL) out += fmt("c->r[31].d[0]=0x%08Xull;", a + 8);
                out += slot + "if(t_){" + go(a, t, s, e, decls) + "}" + next + "}";
                break;
            case K_BRL: case K_BALL:
                if (k == K_BALL) out += fmt("{int t_=%s;c->r[31].d[0]=0x%08Xull;if(t_){", cond(w).c_str(), a + 8);
                else out += fmt("if(%s){", cond(w).c_str());
                out += slot + go(a, t, s, e, decls) + "}" + (k == K_BALL ? "}" : "") + next;
                break;
            case K_J:
                out += slot + go(a, t, s, e, decls);
                break;
            case K_JAL:
                out += fmt("c->r[31].d[0]=0x%08Xull;", a + 8) + slot;
                if (im.code(t)) {
                    decls.insert(name(t));
                    out += fmt("%s(c);", name(t).c_str());
                } else {
                    out += fmt("ee_call(c,0x%08Xu);", t);
                }
                out += fmt("if(c->ret!=0x%08Xu)return;", a + 8) + next;
                break;
            case K_JR: {
                int rs = (w >> 21) & 31;
                out += fmt("{uint32_t t_=(uint32_t)%s;", R(rs).c_str()) + slot;
                if (rs == 31) out += "c->ret=t_;return;}";
                else out += "ee_jr(c,t_);return;}";
                break;
            }
            case K_JALR: {
                int rs = (w >> 21) & 31, rd = (w >> 11) & 31;
                out += fmt("{uint32_t t_=(uint32_t)%s;", R(rs).c_str());
                if (rd) out += fmt("c->r[%d].d[0]=0x%08Xull;", rd, a + 8);
                out += slot + "ee_call(c,t_);";
                out += fmt("if(c->ret!=0x%08Xu)return;}", a + 8) + next;
                break;
            }
            default: break;
            }
            out += "\n";
            // the slot as code of its own: only reached by a branch to it
            a += 4;
            if (a < e) {
                st.instructions++;
                out += fmt("L_%08X:", a) + slot;
                out += a + 4 < e ? fmt("goto L_%08X;\n", a + 4) : next + "\n";
            }
        }
        out += "}\n";
    }
};

bool write_if_changed(const std::string& path, const std::string& all, std::string& err) {
    std::ifstream old(path, std::ios::binary);
    std::string prev((std::istreambuf_iterator<char>(old)), {});
    if (prev == all) return true;
    std::ofstream o(path, std::ios::binary);
    if (!o) { err = "can't write " + path; return false; }
    o << all;
    return true;
}

bool run(const Image& im, uint32_t entry, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st, std::string& err) {
    Ctx x(im, opt, st);
    if (im.code(entry)) x.starts.insert(entry);
    for (uint32_t a : opt.extra_entries) if (im.code(a)) x.starts.insert(a);
    if (im.code(im.text_start)) x.starts.insert(im.text_start);
    x.discover();
    std::vector<uint32_t> fs(x.starts.begin(), x.starts.end());
    st.functions = fs.size();
    size_t per = std::max<uint32_t>(opt.funcs_per_file, 1);
    size_t nfiles = (fs.size() + per - 1) / per;
    for (size_t k = 0; k < nfiles; ++k) {
        std::string body;
        std::set<std::string> decls;
        for (size_t i = k * per; i < std::min(fs.size(), (k + 1) * per); ++i) x.emit_func(fs[i], body, decls);
        std::string head = "#include \"ee_rt.h\"\n";
        for (auto& dn : decls) head += "void " + dn + "(Ee*);\n";
        if (!write_if_changed(fmt("%s/%s_funcs_%03zu.c", out_dir.c_str(), opt.prefix.c_str(), k), head + body, err)) return false;
    }
    st.files = nfiles;
    std::string t = "#include \"ee_rt.h\"\n";
    for (uint32_t f : fs) t += "void " + x.name(f) + "(Ee*);\n";
    t += fmt("const EeTableEntry %s_table[] = {\n", opt.prefix.c_str());
    for (uint32_t f : fs) t += fmt("{0x%08Xu,%s},\n", f, x.name(f).c_str());
    t += fmt("};\nconst unsigned %s_table_n = sizeof %s_table / sizeof %s_table[0];\n", opt.prefix.c_str(), opt.prefix.c_str(), opt.prefix.c_str());
    return write_if_changed(fmt("%s/%s_table.c", out_dir.c_str(), opt.prefix.c_str()), t, err);
}

}  // namespace

bool recomp_ee(const Ps2Elf& e, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st, std::string& err) {
    Image im;
    im.text_start = e.text_start;
    im.text_end = e.text_end;
    for (auto& s : e.segs) im.mem.push_back({s.va, &s.data});
    return run(im, e.entry, opt, out_dir, st, err);
}

bool recomp_ee_image(const EeCodeImage& img, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st, std::string& err) {
    Image im;
    im.text_start = img.va;
    im.text_end = img.va + (uint32_t)(img.code.size() & ~3u);
    im.mem.push_back({img.va, &img.code});
    RecompEeOptions o = opt;
    for (uint32_t a : img.entries) o.extra_entries.push_back(a);
    return run(im, img.va, o, out_dir, st, err);
}

} // namespace kiln
