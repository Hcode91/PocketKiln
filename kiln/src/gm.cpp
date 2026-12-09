// PocketKiln - GameMaker data.win reader and bytecode decoder
// SPDX-License-Identifier: MIT
#include "kiln/gm.h"

#include <cstdio>
#include <cstring>

namespace kiln::gm {

uint32_t DataWin::u32(uint32_t off) const {
    uint32_t v = 0;
    if (off + 4 <= d_.size()) std::memcpy(&v, d_.data() + off, 4);
    return v;
}

std::string DataWin::cstr(uint32_t off) const {
    if (off >= d_.size()) return {};
    const char* p = reinterpret_cast<const char*>(d_.data() + off);
    return std::string(p, strnlen(p, d_.size() - off));
}

bool DataWin::load(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error_ = "cannot open " + path; return false; }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    d_.resize(sz > 0 ? static_cast<size_t>(sz) : 0);
    size_t got = std::fread(d_.data(), 1, d_.size(), f);
    std::fclose(f);
    if (got != d_.size() || d_.size() < 16 || std::memcmp(d_.data(), "FORM", 4) != 0) { error_ = "not a GameMaker data file"; return false; }

    for (uint32_t o = 8; o + 8 <= d_.size();) {
        std::string n(reinterpret_cast<const char*>(d_.data() + o), 4);
        uint32_t s = u32(o + 4);
        chunks_[n] = {o + 8, s};
        o += 8 + s;
    }
    for (const char* need : {"GEN8", "STRG", "CODE", "VARI", "FUNC"})
        if (!chunks_.count(need)) { error_ = std::string("no ") + need + " chunk (a YYC build keeps its code in the exe)"; return false; }
    if (chunks_["CODE"].second == 0) { error_ = "the CODE chunk is empty: a YYC build, whose code is compiled into the exe"; return false; }

    uint32_t g = chunks_["GEN8"].first;
    bc_ = d_[g + 1];
    name_ = cstr(u32(g + 40));
    if (bc_ < 15 || bc_ > 17) { error_ = "bytecode version " + std::to_string(bc_) + " isn't supported (15-17 are)"; return false; }

    // strings: pointers to {length, characters, 0}; code refers to the characters
    uint32_t s = chunks_["STRG"].first, ns = u32(s);
    strings_.reserve(ns);
    for (uint32_t i = 0; i < ns; ++i) {
        uint32_t p = u32(s + 4 + 4 * i);
        string_at_[p + 4] = i;
        strings_.push_back(cstr(p + 4));
    }

    // code entries
    uint32_t c = chunks_["CODE"].first, nc = u32(c);
    for (uint32_t i = 0; i < nc; ++i) {
        uint32_t e = u32(c + 4 + 4 * i);
        CodeEntry ce;
        ce.name = cstr(u32(e));
        ce.length = u32(e + 4);
        std::memcpy(&ce.locals, d_.data() + e + 8, 2);
        uint16_t a;
        std::memcpy(&a, d_.data() + e + 10, 2);
        ce.args = a & 0x7fff;
        ce.weird_local_flag = a & 0x8000;
        int32_t rel;
        std::memcpy(&rel, d_.data() + e + 12, 4);
        ce.blob = static_cast<uint32_t>(e + 12 + rel);
        ce.offset = u32(e + 16);
        code_.push_back(ce);
    }

    // variables and functions: each lists where it is first referenced; every reference word holds the
    // distance to the next one in its low 27 bits
    // (a variable's first address is its instruction, with the reference word after it; a function's is
    // the reference word itself)
    auto chain = [&](uint32_t first, uint32_t count, int32_t index, std::map<uint32_t, int32_t>& refs) {
        uint32_t at = first;
        for (uint32_t k = 0; k < count && at + 4 <= d_.size(); ++k) {
            refs[at] = index;
            at += u32(at) & 0x07FFFFFF;
        }
    };
    uint32_t v = chunks_["VARI"].first, vend = v + chunks_["VARI"].second;
    for (uint32_t o = v + 12; o + 20 <= vend; o += 20) {
        Variable var;
        var.name = cstr(u32(o));
        std::memcpy(&var.instance_type, d_.data() + o + 4, 4);
        std::memcpy(&var.id, d_.data() + o + 8, 4);
        var.occurrences = u32(o + 12);
        chain(u32(o + 16) + 4, var.occurrences, static_cast<int32_t>(vars_.size()), var_ref_);
        vars_.push_back(var);
    }
    uint32_t fn = chunks_["FUNC"].first, nf = u32(fn);
    for (uint32_t i = 0; i < nf; ++i) {
        uint32_t o = fn + 4 + 12 * i;
        Function func{cstr(u32(o)), u32(o + 4)};
        chain(u32(o + 8), func.occurrences, static_cast<int32_t>(funcs_.size()), func_ref_);
        funcs_.push_back(func);
    }
    return true;
}

bool DataWin::decode(const CodeEntry& e, std::vector<Insn>& out, std::string& err) const {
    out.clear();
    uint32_t base = e.blob, end = e.blob + e.length;
    if (end > d_.size()) { err = "code outside the file"; return false; }
    for (uint32_t p = e.blob + e.offset; p < end;) {
        Insn in;
        in.addr = p - base;
        uint32_t w = u32(p);
        in.raw = w;
        in.op = static_cast<Op>(w >> 24);
        in.t1 = static_cast<Type>((w >> 16) & 0xF);
        in.t2 = static_cast<Type>((w >> 20) & 0xF);
        in.value16 = static_cast<int16_t>(w & 0xFFFF);
        uint32_t o = p + 4;
        auto take_var = [&]() {
            uint32_t ref = u32(o);
            in.var_kind = static_cast<VarKind>((ref >> 24) & 0xF8);
            auto it = var_ref_.find(o);
            in.var = it != var_ref_.end() ? it->second : -1;
            o += 4;
        };
        switch (in.op) {
        case Op::Conv: case Op::Mul: case Op::Div: case Op::Rem: case Op::Mod: case Op::Add: case Op::Sub:
        case Op::And: case Op::Or: case Op::Xor: case Op::Neg: case Op::Not: case Op::Shl: case Op::Shr:
        case Op::Ret: case Op::Exit: case Op::Popz: case Op::Dup: case Op::CallV:
            break;
        case Op::Cmp:
            in.cmp = (w >> 8) & 0xFF;
            break;
        case Op::B: case Op::Bt: case Op::Bf: case Op::PushEnv: case Op::PopEnv:
            in.branch = static_cast<int32_t>(w << 9) >> 7;      // 23-bit signed word count, as bytes
            break;
        case Op::Pop:
            if (in.t1 == Type::Int16) break;                   // the swap form: no operand
            take_var();
            break;
        case Op::Push: case Op::PushLoc: case Op::PushGlb: case Op::PushBltn: case Op::PushI:
            switch (in.t1) {
            case Type::Double: { double dv; std::memcpy(&dv, d_.data() + o, 8); in.dval = dv; o += 8; break; }
            case Type::Float: { float fv; std::memcpy(&fv, d_.data() + o, 4); in.dval = fv; o += 4; break; }
            case Type::Int32: case Type::Bool: { int32_t iv; std::memcpy(&iv, d_.data() + o, 4); in.ival = iv; o += 4; break; }
            case Type::Int64: { int64_t iv; std::memcpy(&iv, d_.data() + o, 8); in.ival = iv; o += 8; break; }
            case Type::String: in.ival = u32(o); o += 4; break;
            case Type::Variable: take_var(); break;
            case Type::Int16: in.ival = in.value16; break;
            default: err = "push of an unknown type at " + std::to_string(in.addr); return false;
            }
            break;
        case Op::Call: {
            auto it = func_ref_.find(o);
            in.func = it != func_ref_.end() ? it->second : -1;
            o += 4;
            break;
        }
        case Op::Break:
            if (in.t1 == Type::Int32) {                        // pushref: a function or asset reference
                auto it = func_ref_.find(o);
                in.func = it != func_ref_.end() ? it->second : -1;
                int32_t iv; std::memcpy(&iv, d_.data() + o, 4); in.ival = iv;
                o += 4;
            }
            break;
        default: {
            char m[80];
            std::snprintf(m, sizeof m, "unknown opcode %#x at %u in %s", static_cast<unsigned>(w >> 24), in.addr, e.name.c_str());
            err = m;
            return false;
        }
        }
        in.length = o - p;
        out.push_back(in);
        p = o;
    }
    return true;
}

const char* op_name(Op op) {
    switch (op) {
    case Op::Conv: return "conv"; case Op::Mul: return "mul"; case Op::Div: return "div"; case Op::Rem: return "rem";
    case Op::Mod: return "mod"; case Op::Add: return "add"; case Op::Sub: return "sub"; case Op::And: return "and";
    case Op::Or: return "or"; case Op::Xor: return "xor"; case Op::Neg: return "neg"; case Op::Not: return "not";
    case Op::Shl: return "shl"; case Op::Shr: return "shr"; case Op::Cmp: return "cmp"; case Op::Pop: return "pop";
    case Op::Dup: return "dup"; case Op::Ret: return "ret"; case Op::Exit: return "exit"; case Op::Popz: return "popz";
    case Op::B: return "b"; case Op::Bt: return "bt"; case Op::Bf: return "bf"; case Op::PushEnv: return "pushenv";
    case Op::PopEnv: return "popenv"; case Op::Push: return "push"; case Op::PushLoc: return "pushloc";
    case Op::PushGlb: return "pushglb"; case Op::PushBltn: return "pushbltn"; case Op::PushI: return "pushi";
    case Op::Call: return "call"; case Op::CallV: return "callv"; case Op::Break: return "break";
    }
    return "?";
}

const char* type_name(Type t) {
    switch (t) {
    case Type::Double: return "d"; case Type::Float: return "f"; case Type::Int32: return "i"; case Type::Int64: return "l";
    case Type::Bool: return "b"; case Type::Variable: return "v"; case Type::String: return "s"; case Type::Instance: return "inst";
    case Type::Int16: return "e";
    }
    return "?";
}

// ------------------------------------------------------------------ sprites

namespace {
struct Reader {
    FILE* f = nullptr;
    ~Reader() { if (f) std::fclose(f); }
    bool read(uint32_t off, void* out, size_t n) { return std::fseek(f, off, SEEK_SET) == 0 && std::fread(out, 1, n, f) == n; }
    uint32_t u32(uint32_t off) { uint32_t v = 0; read(off, &v, 4); return v; }
    std::string str(uint32_t off) {   // a STRG string: its length is just before it
        uint32_t n = u32(off - 4);
        if (n > 4096) return {};
        std::string s(n, '\0');
        return read(off, s.data(), n) ? s : std::string();
    }
};
} // namespace

bool sprite_frames(const std::string& path, std::vector<SpriteFrame>& out, std::string& err) {
    Reader r;
    r.f = std::fopen(path.c_str(), "rb");
    if (!r.f) { err = "cannot open " + path; return false; }
    std::fseek(r.f, 0, SEEK_END);
    uint32_t size = (uint32_t)std::ftell(r.f);
    std::map<std::string, std::pair<uint32_t, uint32_t>> ch;
    for (uint32_t o = 8; o + 8 <= size;) {
        char n[4];
        if (!r.read(o, n, 4)) break;
        uint32_t s = r.u32(o + 4);
        ch[std::string(n, 4)] = {o + 8, s};
        o += 8 + s;
    }
    for (const char* need : {"SPRT", "TPAG", "TXTR"})
        if (!ch.count(need)) { err = std::string("no ") + need + " chunk"; return false; }
    // texture pages: size at +12, +16
    std::vector<std::pair<uint32_t, uint32_t>> pages;
    uint32_t t = ch["TXTR"].first, nt = r.u32(t);
    for (uint32_t i = 0; i < nt && i < 100000; ++i) {
        uint32_t e = r.u32(t + 4 + 4 * i);
        pages.push_back({r.u32(e + 12), r.u32(e + 16)});
    }
    // page items: source rectangle and page index
    struct Item { uint16_t x, y, w, h; int16_t page; };
    std::map<uint32_t, Item> items;
    uint32_t a = ch["TPAG"].first, na = r.u32(a);
    for (uint32_t i = 0; i < na && i < 1000000; ++i) {
        uint32_t e = r.u32(a + 4 + 4 * i);
        uint16_t v[11];
        if (!r.read(e, v, sizeof v)) continue;
        items[e] = {v[0], v[1], v[2], v[3], (int16_t)v[10]};
    }
    // sprites: the frame list is a count followed by that many page-item pointers, after a header whose length varies
    // with the sprite format version, so it's found by looking for exactly that
    uint32_t sp = ch["SPRT"].first, ns = r.u32(sp);
    for (uint32_t i = 0; i < ns && i < 100000; ++i) {
        uint32_t e = r.u32(sp + 4 + 4 * i);
        if (!e) continue;
        std::string name = r.str(r.u32(e));
        uint32_t words[96];
        if (!r.read(e, words, sizeof words)) continue;
        for (int k = 10; k < 64; ++k) {
            uint32_t c = words[k];
            if (c == 0 || c > 64 || k + 1 + (int)c > 96) continue;
            bool ok = true;
            for (uint32_t j = 0; j < c && ok; ++j) ok = items.count(words[k + 1 + j]) > 0;
            if (!ok) continue;
            for (uint32_t j = 0; j < c; ++j) {
                const Item& it = items[words[k + 1 + j]];
                if (it.page < 0 || (size_t)it.page >= pages.size()) continue;
                out.push_back({name, (uint16_t)j, pages[it.page].first, pages[it.page].second, it.x, it.y, it.w, it.h});
            }
            break;
        }
    }
    // fonts: their glyphs, as "font:<name>" with the character code as the frame. A font points to its page item (the
    // glyphs' rectangles are relative to it) and, after a header that varies by version, lists its glyphs: a count
    // followed by pointers into the chunk, each to {character, x, y, w, h}.
    if (ch.count("FONT")) {
        uint32_t fo = ch["FONT"].first, fl = ch["FONT"].second, nf = r.u32(fo);
        for (uint32_t i = 0; i < nf && i < 10000; ++i) {
            uint32_t e = r.u32(fo + 4 + 4 * i);
            if (!e) continue;
            uint32_t words[48];
            if (!r.read(e, words, sizeof words)) continue;
            std::string name = "font:" + r.str(words[0]);
            int item = -1;
            for (int k = 2; k < 16 && item < 0; ++k) if (items.count(words[k])) item = k;
            if (item < 0) continue;
            const Item& it = items[words[item]];
            if (it.page < 0 || (size_t)it.page >= pages.size()) continue;
            for (int k = item + 1; k < 46; ++k) {
                uint32_t c = words[k];
                if (c == 0 || c > 65536) continue;
                uint32_t first = words[k + 1];
                if (first < fo || first >= fo + fl) continue;
                std::vector<uint32_t> gp(c);
                if (!r.read(e + 4 * (k + 1), gp.data(), 4 * c)) break;
                bool ok = true;
                for (uint32_t g : gp) if (g < fo || g + 10 > fo + fl) { ok = false; break; }
                if (!ok) continue;
                for (uint32_t g : gp) {
                    uint16_t v[5];
                    if (!r.read(g, v, sizeof v) || !v[3] || !v[4]) continue;
                    out.push_back({name, v[0], pages[it.page].first, pages[it.page].second, (uint16_t)(it.x + v[1]), (uint16_t)(it.y + v[2]), v[3], v[4]});
                }
                break;
            }
        }
    }
    return true;
}

} // namespace kiln::gm

