// PocketKiln - x86-64 (Windows PE32+) to C recompiler
// SPDX-License-Identifier: MIT
//
// Every function becomes `void f_<va>(K64* c)`. Branches inside a function are gotos, direct calls are C
// calls (with the return address pushed on the guest stack, which the game's code relies on for its
// stack arguments), calls through the import table go to k64_import, and anything computed at run time
// goes through k64_call / k64_jump. Flags are lazy: each flag-setting instruction records its operands
// in C locals and conditions are worked out from them, which clang folds to plain compares.
#include "kiln/recomp64.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kiln {
namespace {

std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    int n = std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n < (int)sizeof buf) return buf;
    std::string s(n + 1, '\0');
    va_start(ap, f);
    std::vsnprintf(s.data(), s.size(), f, ap);
    va_end(ap);
    s.resize(n);
    return s;
}

std::string hx(uint64_t v) { return fmt("0x%llXull", (unsigned long long)v); }
std::string fname(uint64_t va) { return fmt("f_%llX", (unsigned long long)va); }
std::string lname(uint64_t va) { return fmt("L_%llX", (unsigned long long)va); }

ZydisDecoder make_decoder() {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    return d;
}

struct Insn {
    uint64_t va = 0;
    ZydisDecodedInstruction d;
    ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT];
};

bool decode(const uint8_t* p, size_t avail, uint64_t va, Insn& in) {
    static thread_local ZydisDecoder dec = make_decoder();
    in.va = va;
    return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, p, avail, &in.d, in.o));
}

int cc_of(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_CMOVO: return 0;
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_CMOVNO: return 1;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_CMOVB: return 2;
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_CMOVNB: return 3;
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_CMOVZ: return 4;
    case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_CMOVNZ: return 5;
    case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_CMOVBE: return 6;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: return 7;
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_CMOVS: return 8;
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_CMOVNS: return 9;
    case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_CMOVP: return 10;
    case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_CMOVNP: return 11;
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_CMOVL: return 12;
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_CMOVNL: return 13;
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_CMOVLE: return 14;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return 15;
    default: return -1;
    }
}
bool is_jcc(ZydisMnemonic m) { return m >= ZYDIS_MNEMONIC_JB && m <= ZYDIS_MNEMONIC_JZ && m != ZYDIS_MNEMONIC_JMP && cc_of(m) >= 0; }
bool is_loopish(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE || m == ZYDIS_MNEMONIC_LOOPNE ||
           m == ZYDIS_MNEMONIC_JRCXZ || m == ZYDIS_MNEMONIC_JECXZ;
}
bool ends_flow(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_HLT || m == ZYDIS_MNEMONIC_UD2 ||
           m == ZYDIS_MNEMONIC_IRETQ || m == ZYDIS_MNEMONIC_IRETD || m == ZYDIS_MNEMONIC_INT || m == ZYDIS_MNEMONIC_INT1;
}
int szc(int bits) { return bits <= 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : 3; }
uint64_t mask_of(int bits) { return bits >= 64 ? ~0ull : (1ull << bits) - 1; }

// imports that never return: decoding stops after a call to them
bool noreturn_import(const std::string& n) {
    // (RaiseException isn't one: a continuable exception, such as naming a thread for the debugger, comes back)
    return n == "ExitProcess" || n == "TerminateProcess" || n == "ExitThread" ||
           n == "FreeLibraryAndExitThread" || n == "_CxxThrowException" || n == "abort" || n == "exit" || n == "_exit" ||
           n == "RtlUnwindEx" || n == "RtlUnwind";
}

// ------------------------------------------------------------------ registers

// General-purpose register: index 0-15 (x86 order), width in bits, and whether it's AH/CH/DH/BH.
bool gpr(ZydisRegister r, int& idx, int& bits, bool& high) {
    high = false;
    if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) { idx = r - ZYDIS_REGISTER_RAX; bits = 64; return true; }
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) { idx = r - ZYDIS_REGISTER_EAX; bits = 32; return true; }
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W) { idx = r - ZYDIS_REGISTER_AX; bits = 16; return true; }
    if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_R15B) {
        int k = r - ZYDIS_REGISTER_AL;   // AL CL DL BL AH CH DH BH SPL BPL SIL DIL R8B..R15B
        bits = 8;
        if (k < 4) idx = k;
        else if (k < 8) { idx = k - 4; high = true; }
        else idx = k - 4;
        return true;
    }
    return false;
}
int xmm(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return r - ZYDIS_REGISTER_XMM0;
    if (r >= ZYDIS_REGISTER_YMM0 && r <= ZYDIS_REGISTER_YMM15) return r - ZYDIS_REGISTER_YMM0;
    return -1;
}

std::string reg_rd(ZydisRegister r) {
    int i, b;
    bool h;
    if (gpr(r, i, b, h)) {
        if (b == 64) return fmt("c->r[%d]", i);
        if (b == 32) return fmt("(uint64_t)(uint32_t)c->r[%d]", i);
        if (b == 16) return fmt("(uint64_t)(uint16_t)c->r[%d]", i);
        if (h) return fmt("(uint64_t)(uint8_t)(c->r[%d]>>8)", i);
        return fmt("(uint64_t)(uint8_t)c->r[%d]", i);
    }
    switch (r) {
    case ZYDIS_REGISTER_CS: return "0x33ull";
    case ZYDIS_REGISTER_SS: case ZYDIS_REGISTER_DS: case ZYDIS_REGISTER_ES: return "0x2Bull";
    case ZYDIS_REGISTER_FS: return "0x53ull";
    case ZYDIS_REGISTER_GS: return "0x2Bull";
    default: return "0ull/*unknown register*/";
    }
}

std::string reg_wr(ZydisRegister r, const std::string& v) {
    int i, b;
    bool h;
    if (!gpr(r, i, b, h)) return "/*write to a non-GPR ignored*/;";
    if (b == 64) return fmt("c->r[%d]=(uint64_t)(%s);", i, v.c_str());
    if (b == 32) return fmt("c->r[%d]=(uint32_t)(%s);", i, v.c_str());   // 32-bit writes clear the top half
    if (b == 16) return fmt("c->r[%d]=(c->r[%d]&~0xFFFFull)|(uint16_t)(%s);", i, i, v.c_str());
    if (h) return fmt("c->r[%d]=(c->r[%d]&~0xFF00ull)|((uint64_t)(uint8_t)(%s)<<8);", i, i, v.c_str());
    return fmt("c->r[%d]=(c->r[%d]&~0xFFull)|(uint8_t)(%s);", i, i, v.c_str());
}

// ------------------------------------------------------------------ program-wide facts

struct Program {
    const Pe64Image& pe;
    std::set<uint64_t> fstarts;                                    // every function we emit
    std::unordered_map<uint64_t, std::vector<uint64_t>> tables;    // va of `jmp reg` -> targets
    std::unordered_map<uint64_t, uint32_t> iat_index;              // IAT slot va -> import index
    std::unordered_set<uint64_t> noreturn_iat;
    uint64_t text_lo = ~0ull, text_hi = 0;
    explicit Program(const Pe64Image& p, uint32_t import_base = 0) : pe(p) {
        for (uint32_t k = 0; k < pe.imports().size(); ++k) {
            iat_index[pe.imports()[k].iat_va] = import_base + k;
            if (noreturn_import(pe.imports()[k].name)) noreturn_iat.insert(pe.imports()[k].iat_va);
        }
        for (auto& s : pe.sections())
            if (s.executable()) {
                text_lo = std::min<uint64_t>(text_lo, pe.image_base() + s.rva);
                text_hi = std::max<uint64_t>(text_hi, pe.image_base() + s.rva + std::max(s.vsize, s.raw_size));
            }
    }
    bool code(uint64_t va) const { return pe.is_code_va(va); }
};

uint64_t target_of(const Insn& in, int k) {
    ZyanU64 t = 0;
    ZydisCalcAbsoluteAddress(&in.d, &in.o[k], in.va, &t);
    return t;
}

// RIP-relative memory operand -> absolute address
bool rip_abs(const Insn& in, const ZydisDecodedOperand& o, uint64_t& a) {
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.base != ZYDIS_REGISTER_RIP || o.mem.index != ZYDIS_REGISTER_NONE) return false;
    a = in.va + in.d.length + (int64_t)o.mem.disp.value;
    return true;
}

// ------------------------------------------------------------------ one function

class Func {
public:
    Func(Program& p, uint64_t start) : p_(p), start_(start) {}

    // decodes the body; returns call targets found
    void discover(std::vector<uint64_t>& calls, uint64_t& bad);
    std::string emit(Recomp64Stats& st, const std::map<uint64_t, std::string>& hooks);
    // the addresses of its instructions, in order (kept small: they're decoded again when the C is written)
    const std::vector<uint64_t>& insns() const { return vas_; }

    std::string emit_insn(const Insn& i, bool& term, Recomp64Stats& st);

private:
    Program& p_;
    uint64_t start_;
    std::map<uint64_t, uint8_t> found_;     // while discovering: address -> length
public:
    std::vector<uint64_t> data_refs;        // rip-relative data it reads or takes the address of (selective builds look there)
private:
    std::vector<uint64_t> vas_;             // afterwards: the addresses, sorted
    std::set<uint64_t> labels_;
    bool has(uint64_t va) const {
        if (!found_.empty()) return found_.count(va) != 0;
        return std::binary_search(vas_.begin(), vas_.end(), va);
    }

    void find_table(uint64_t jmp_va);
    std::string ea_expr(const Insn& i, const ZydisDecodedOperand& o, bool with_seg = true);
    int mem_index(const Insn& i) const;
    std::string rd(const Insn& i, int k);
    std::string wr(const Insn& i, int k, const std::string& v);
    std::string goto_or_tail(uint64_t t);
    std::string emit_vec(const Insn& i, Recomp64Stats& st);
    std::string emit_vec128(const Insn& i, Recomp64Stats& st);
    std::string vec_operands(const Insn& i, int& d, int& va_, int& vb, bool& has_imm, uint32_t& imm, int& mem_bits);
};

int Func::mem_index(const Insn& i) const {
    for (int k = 0; k < i.d.operand_count_visible; ++k)
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_MEMORY) return k;
    return -1;
}

std::string Func::ea_expr(const Insn& i, const ZydisDecodedOperand& o, bool with_seg) {
    uint64_t a;
    if (rip_abs(i, o, a)) return hx(a);
    std::string e;
    auto add = [&](const std::string& s) { if (!e.empty()) e += "+"; e += s; };
    if (with_seg && o.mem.segment == ZYDIS_REGISTER_GS) add("c->gs_base");
    if (with_seg && o.mem.segment == ZYDIS_REGISTER_FS) add("c->fs_base");
    if (o.mem.base != ZYDIS_REGISTER_NONE) add(reg_rd(o.mem.base));
    if (o.mem.index != ZYDIS_REGISTER_NONE) {
        if (o.mem.scale > 1) add(fmt("%s*%u", reg_rd(o.mem.index).c_str(), o.mem.scale));
        else add(reg_rd(o.mem.index));
    }
    if (o.mem.disp.has_displacement || e.empty()) add(hx((uint64_t)o.mem.disp.value));
    if (i.d.address_width == 32) return "(uint64_t)(uint32_t)(" + e + ")";
    return "(uint64_t)(" + e + ")";
}

std::string Func::rd(const Insn& i, int k) {
    const auto& o = i.o[k];
    switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return reg_rd(o.reg.value);
    case ZYDIS_OPERAND_TYPE_MEMORY:
        switch (o.size) {
        case 8: return "(uint64_t)m8(ea)";
        case 16: return "(uint64_t)m16(ea)";
        case 32: return "(uint64_t)m32(ea)";
        default: return "m64(ea)";
        }
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
        int b = i.d.operand_width ? i.d.operand_width : o.size;
        uint64_t v = o.imm.is_signed ? (uint64_t)o.imm.value.s : o.imm.value.u;
        return hx(v & mask_of(b));
    }
    default: return "0ull";
    }
}

std::string Func::wr(const Insn& i, int k, const std::string& v) {
    const auto& o = i.o[k];
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) return reg_wr(o.reg.value, v);
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        switch (o.size) {
        case 8: return fmt("w8(ea,(uint8_t)(%s));", v.c_str());
        case 16: return fmt("w16(ea,(uint16_t)(%s));", v.c_str());
        case 32: return fmt("w32(ea,(uint32_t)(%s));", v.c_str());
        default: return fmt("w64(ea,(uint64_t)(%s));", v.c_str());
        }
    }
    return "/*bad write*/;";
}

std::string Func::goto_or_tail(uint64_t t) {
    if (has(t) && !(t != start_ && p_.fstarts.count(t))) {
        labels_.insert(t);
        return "goto " + lname(t) + ";";
    }
    if (p_.fstarts.count(t)) return "{" + fname(t) + "(c);return;}";
    return "{k64_jump(c," + hx(t) + ");return;}";
}

// MSVC jump tables: `mov r32, [base + idx*4 + table_rva]` (entries are RVAs, base = __ImageBase), optionally
// indexed through a byte table `movzx idx, byte [base + idx + bytes_rva]`, bounded by `cmp idx, n; ja`.
void Func::find_table(uint64_t jmp_va) {
    const uint64_t base = p_.pe.image_base();
    std::vector<Insn> prev_insns;
    prev_insns.reserve(16);
    for (auto it = found_.find(jmp_va); it != found_.begin() && prev_insns.size() < 16;) {
        --it;
        Insn in;
        if (!decode(p_.pe.ptr_va(it->first), 15, it->first, in)) break;
        prev_insns.push_back(in);
    }
    std::vector<const Insn*> prev;
    for (const Insn& in : prev_insns) prev.push_back(&in);
    const Insn* load = nullptr;
    const Insn* bytes = nullptr;
    int64_t bound = -1;
    for (const Insn* in : prev) {
        auto m = in->d.mnemonic;
        if (!load && (m == ZYDIS_MNEMONIC_MOV || m == ZYDIS_MNEMONIC_MOVSXD) && in->o[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            in->o[1].size == 32 && in->o[1].mem.scale == 4 && in->o[1].mem.index != ZYDIS_REGISTER_NONE) {
            load = in;
            continue;
        }
        if (load && !bytes && m == ZYDIS_MNEMONIC_MOVZX && in->o[1].type == ZYDIS_OPERAND_TYPE_MEMORY && in->o[1].size == 8 &&
            in->o[1].mem.index != ZYDIS_REGISTER_NONE && in->o[1].mem.scale <= 1) {
            bytes = in;
            continue;
        }
        if (load && m == ZYDIS_MNEMONIC_CMP && in->o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            bound = (int64_t)in->o[1].imm.value.u;
            break;
        }
    }
    if (!load) return;
    uint64_t table = base + (uint64_t)load->o[1].mem.disp.value;
    // clang (PIC): `lea rB, [rip + table]; movsxd rA, [rB + idx*4]; add rA, rB; jmp rA`: entries are offsets from the table
    bool rel = false;
    if (load->o[1].mem.base != ZYDIS_REGISTER_NONE && load->o[1].mem.disp.value == 0) {
        bool after_load = false;
        for (const Insn* in : prev) {
            if (in == load) { after_load = true; continue; }
            if (!after_load) continue;
            uint64_t a;
            if (in->d.mnemonic == ZYDIS_MNEMONIC_LEA && in->o[0].reg.value == load->o[1].mem.base && rip_abs(*in, in->o[1], a)) {
                table = a;
                rel = true;
                break;
            }
            if (in->o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && in->o[0].reg.value == load->o[1].mem.base) break;   // set some other way
        }
        if (!rel) return;
        // its size: the `cmp idx, n; ja` guarding it, on the index register (or its 32-bit half), or on a register the
        // index was copied from (`mov ebx, edi; ... mov eax, ebx`: the cmp may be on edi)
        bound = -1;
        auto full = [](ZydisRegister r) { return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r); };
        std::set<ZydisRegister> alias = {full(load->o[1].mem.index)};
        std::vector<const Insn*> before;   // the instructions before the load, nearest first
        for (size_t k = 0; k < prev.size(); ++k) if (prev[k] == load) { before.assign(prev.begin() + k + 1, prev.end()); break; }
        for (bool grew = true; grew;) {   // every register the index was copied through
            grew = false;
            for (const Insn* in : before) {
                auto m = in->d.mnemonic;
                if ((m == ZYDIS_MNEMONIC_MOV || m == ZYDIS_MNEMONIC_MOVSXD || m == ZYDIS_MNEMONIC_MOVZX) &&
                    in->o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && in->o[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    alias.count(full(in->o[0].reg.value)) && alias.insert(full(in->o[1].reg.value)).second)
                    grew = true;
            }
        }
        for (const Insn* in : before) {
            const auto& o0 = in->o[0];
            if (in->d.mnemonic == ZYDIS_MNEMONIC_CMP && o0.type == ZYDIS_OPERAND_TYPE_REGISTER && alias.count(full(o0.reg.value)) &&
                in->o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) { bound = (int64_t)in->o[1].imm.value.u; break; }
            if (in->d.mnemonic == ZYDIS_MNEMONIC_CALL) break;
        }
        if (bound < 0 || bound > 4095) return;   // no bound: better left to the runtime than guessed
    }
    std::vector<uint64_t> targets;
    auto entry = [&](uint64_t k, uint64_t& t) -> bool {
        const uint8_t* q = p_.pe.ptr_va(table + 4 * k);
        if (!q) return false;
        uint32_t rva;
        std::memcpy(&rva, q, 4);
        t = rel ? table + (uint64_t)(int64_t)(int32_t)rva : base + rva;
        return p_.code(t);
    };
    // the function (from .pdata) holding the jump: every real target lies inside it
    // (a function can be split into chunks, each with its own .pdata entry naming the primary one)
    const auto& fs = p_.pe.functions();
    auto entry_of = [&](uint64_t va) -> const Pe64Function* {
        uint32_t rva = (uint32_t)(va - base);
        auto it = std::upper_bound(fs.begin(), fs.end(), rva, [](uint32_t r, const Pe64Function& f) { return r < f.begin; });
        return it != fs.begin() && rva < std::prev(it)->end ? &*std::prev(it) : nullptr;
    };
    auto root = [](const Pe64Function* f) { return f->parent ? f->parent : f->begin; };
    const Pe64Function* home = entry_of(jmp_va);
    uint64_t fhi = home ? 1 : 0;
    auto inside = [&](uint64_t t) {
        if (!home) return true;
        const Pe64Function* f = entry_of(t);
        return f && root(f) == root(home);
    };
    uint64_t n = 0;
    if (bytes) {
        uint64_t btab = base + (uint64_t)bytes->o[1].mem.disp.value;
        uint64_t nb = bound >= 0 ? (uint64_t)bound + 1 : 0;
        if (nb == 0 || nb > 4096) return;
        for (uint64_t k = 0; k < nb; ++k) {
            const uint8_t* q = p_.pe.ptr_va(btab + k);
            if (!q) return;
            n = std::max<uint64_t>(n, *q + 1ull);
        }
    } else if (bound >= 0 && bound < 4096 && (!fhi || rel)) {
        n = (uint64_t)bound + 1;
    } else {
        n = 4096;   // no bound found: entries up to the first that isn't code
    }
    for (uint64_t k = 0; k < n; ++k) {
        uint64_t t;
        if (!entry(k, t) || !inside(t)) {
            if (bytes) return;
            // the bound check may be far from the jump (or the one found isn't it): the table ends where
            // its entries stop pointing into this function
            break;
        }
        targets.push_back(t);
    }
    if (!rel && !bytes && bound >= 0 && targets.size() == (uint64_t)bound + 1 && fhi) {
        // the bound found may belong to other code: keep reading while entries still point into the function
        for (uint64_t k = targets.size(); k < 4096; ++k) {
            uint64_t t;
            if (!entry(k, t) || !inside(t)) break;
            targets.push_back(t);
        }
    }
    if (!targets.empty()) p_.tables[jmp_va] = targets;
}

void Func::discover(std::vector<uint64_t>& calls, uint64_t& bad) {
    std::deque<uint64_t> work{start_};
    while (!work.empty()) {
        uint64_t va = work.front();
        work.pop_front();
        while (true) {
            if (found_.count(va) || !p_.code(va)) break;
            if (va != start_ && p_.fstarts.count(va)) break;       // ran into another function: a tail call
            Insn in;
            const uint8_t* q = p_.pe.ptr_va(va);
            if (!decode(q, 15, va, in)) { bad++; break; }
            found_.emplace(va, (uint8_t)in.d.length);
            auto m = in.d.mnemonic;
            uint64_t next = va + in.d.length;
            if (ends_flow(m)) break;
            if (is_jcc(m) || is_loopish(m)) {
                work.push_back(target_of(in, 0));
                va = next;
                continue;
            }
            if (m == ZYDIS_MNEMONIC_JMP) {
                if (in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    uint64_t t = target_of(in, 0);
                    if (t == start_ || !p_.fstarts.count(t)) work.push_back(t);
                } else if (in.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    find_table(va);
                    auto it = p_.tables.find(va);
                    if (it != p_.tables.end())
                        for (uint64_t t : it->second) work.push_back(t);
                }
                break;
            }
            // a code address taken with lea is a function pointer (callbacks, initializer tables)
            if (m == ZYDIS_MNEMONIC_LEA) {
                uint64_t a;
                if (rip_abs(in, in.o[1], a)) { if (p_.code(a)) calls.push_back(a); else data_refs.push_back(a); }
            } else if (m == ZYDIS_MNEMONIC_MOV && in.d.operand_count_visible == 2 && in.o[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                uint64_t a;
                if (rip_abs(in, in.o[1], a) && !p_.code(a)) data_refs.push_back(a);
            }
            if (m == ZYDIS_MNEMONIC_CALL) {
                if (in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) calls.push_back(target_of(in, 0));
                uint64_t slot;
                if (rip_abs(in, in.o[0], slot) && p_.noreturn_iat.count(slot)) break;
            }
            va = next;
        }
    }
    vas_.clear();
    vas_.reserve(found_.size());
    for (auto& kv : found_) vas_.push_back(kv.first);
    found_.clear();
}

// ------------------------------------------------------------------ vector instructions

std::string Func::emit_vec128(const Insn& i, Recomp64Stats& st) {
    const auto m = i.d.mnemonic;
    const int nv = i.d.operand_count_visible;
    int mk = mem_index(i);
    bool vex = i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX || i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX;
    auto vidx = [&](int k) -> int {
        if (k >= nv) return -1;
        const auto& o = i.o[k];
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) return -1;
        int x = xmm(o.reg.value);
        if (x >= 0) return x;
        int g, b;
        bool h;
        if (gpr(o.reg.value, g, b, h)) return (b == 64 ? 200 : 100) + g;
        return -1;
    };
    int dst = vidx(0), src = vidx(1), src2 = vidx(2);
    (void)src2;
    uint32_t imm = 0;
    for (int k = 0; k < nv; ++k)
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) imm = (uint32_t)i.o[k].imm.value.u;
    auto X = [](int r) { return fmt("c->x[%d]", r); };
    // VEX three-operand scalar/packed forms: dst = src1 op src2; SSE two-operand: dst = dst op src
    int a = vex && nv >= 3 ? src : dst;           // first source register
    int bsrc = vex && nv >= 3 ? src2 : src;       // second source register (if not memory)
    bool bmem = mk >= 0 && mk == (vex && nv >= 3 ? 2 : 1);
    // (256-bit forms never come here: emit_vec splits them, and clears the upper half after VEX writes)
    std::string pre_copy = (vex && nv >= 3 && a != dst && a >= 0 && a < 16) ? fmt("{KX t_=%s;", X(a).c_str()) : "";
    (void)pre_copy;

    switch (m) {
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU:
    case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD: case ZYDIS_MNEMONIC_LDDQU:
    case ZYDIS_MNEMONIC_VMOVAPS: case ZYDIS_MNEMONIC_VMOVUPS: case ZYDIS_MNEMONIC_VMOVDQA: case ZYDIS_MNEMONIC_VMOVDQU:
    case ZYDIS_MNEMONIC_VMOVAPD: case ZYDIS_MNEMONIC_VMOVUPD: case ZYDIS_MNEMONIC_MOVNTPS: case ZYDIS_MNEMONIC_MOVNTDQ:
    case ZYDIS_MNEMONIC_VMOVNTDQ: case ZYDIS_MNEMONIC_MOVNTPD: case ZYDIS_MNEMONIC_MOVNTDQA: case ZYDIS_MNEMONIC_VMOVNTDQA:
    case ZYDIS_MNEMONIC_VMOVNTPS: case ZYDIS_MNEMONIC_VMOVNTPD:
        if (mk == 1) return fmt("m128(ea,&%s);", X(dst).c_str());
        if (mk == 0) return fmt("w128(ea,&%s);", X(src).c_str());
        return fmt("%s=%s;", X(dst).c_str(), X(src).c_str());
    case ZYDIS_MNEMONIC_MOVSS: case ZYDIS_MNEMONIC_VMOVSS:
        if (mk == 1) return fmt("%s.q[0]=m32(ea);%s.q[1]=0;", X(dst).c_str(), X(dst).c_str());
        if (mk == 0) return fmt("w32(ea,%s.d[0]);", X(src).c_str());
        if (vex && nv == 3) return fmt("{KX t_=%s;t_.d[0]=%s.d[0];%s=t_;}", X(src).c_str(), X(src2).c_str(), X(dst).c_str());
        return fmt("%s.d[0]=%s.d[0];", X(dst).c_str(), X(src).c_str());
    case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_VMOVSD:
        if (mk == 1) return fmt("%s.q[0]=m64(ea);%s.q[1]=0;", X(dst).c_str(), X(dst).c_str());
        if (mk == 0) return fmt("w64(ea,%s.q[0]);", X(src).c_str());
        if (vex && nv == 3) return fmt("{KX t_=%s;t_.q[0]=%s.q[0];%s=t_;}", X(src).c_str(), X(src2).c_str(), X(dst).c_str());
        return fmt("%s.q[0]=%s.q[0];", X(dst).c_str(), X(src).c_str());
    case ZYDIS_MNEMONIC_MOVQ: case ZYDIS_MNEMONIC_VMOVQ: case ZYDIS_MNEMONIC_MOVD: case ZYDIS_MNEMONIC_VMOVD: {
        bool q = m == ZYDIS_MNEMONIC_MOVQ || m == ZYDIS_MNEMONIC_VMOVQ;
        if (dst >= 0 && dst < 16) {                       // xmm <- r/m or xmm
            std::string v;
            if (mk == 1) v = q ? "m64(ea)" : "(uint64_t)m32(ea)";
            else if (src >= 100) v = q ? reg_rd(i.o[1].reg.value) : "(uint64_t)(uint32_t)" + reg_rd(i.o[1].reg.value);
            else v = q ? X(src) + ".q[0]" : "(uint64_t)" + X(src) + ".d[0]";
            return fmt("{uint64_t v_=%s;%s.q[0]=v_;%s.q[1]=0;}", v.c_str(), X(dst).c_str(), X(dst).c_str());
        }
        if (mk == 0) return q ? fmt("w64(ea,%s.q[0]);", X(src).c_str()) : fmt("w32(ea,%s.d[0]);", X(src).c_str());
        return reg_wr(i.o[0].reg.value, q ? X(src) + ".q[0]" : "(uint64_t)" + X(src) + ".d[0]");
    }
    case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVLPD:
        if (mk == 0) return fmt("w64(ea,%s.q[0]);", X(src).c_str());
        if (mk == 1) return fmt("%s.q[0]=m64(ea);", X(dst).c_str());
        break;
    case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVHPD:
        if (mk == 0) return fmt("w64(ea,%s.q[1]);", X(src).c_str());
        if (mk == 1) return fmt("%s.q[1]=m64(ea);", X(dst).c_str());
        break;
    case ZYDIS_MNEMONIC_VMOVLPS: case ZYDIS_MNEMONIC_VMOVLPD: case ZYDIS_MNEMONIC_VMOVHPS: case ZYDIS_MNEMONIC_VMOVHPD: {
        bool h = m == ZYDIS_MNEMONIC_VMOVHPS || m == ZYDIS_MNEMONIC_VMOVHPD;
        if (mk == 0) return fmt("w64(ea,%s.q[%d]);", X(src).c_str(), h ? 1 : 0);
        if (mk == 2 && nv == 3)   // dst = the other half from src1, this half from memory
            return fmt("{KX t_=%s;t_.q[%d]=m64(ea);%s=t_;}", X(src).c_str(), h ? 1 : 0, X(dst).c_str());
        break;
    }
    case ZYDIS_MNEMONIC_VMOVLHPS: return fmt("{KX t_=%s;t_.q[1]=%s.q[0];%s=t_;}", X(src).c_str(), X(src2).c_str(), X(dst).c_str());
    case ZYDIS_MNEMONIC_VMOVHLPS: return fmt("{KX t_=%s;t_.q[0]=%s.q[1];%s=t_;}", X(src).c_str(), X(src2).c_str(), X(dst).c_str());
    case ZYDIS_MNEMONIC_MOVLHPS: return fmt("%s.q[1]=%s.q[0];", X(dst).c_str(), X(src).c_str());
    case ZYDIS_MNEMONIC_MOVHLPS: return fmt("%s.q[0]=%s.q[1];", X(dst).c_str(), X(src).c_str());
    case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR:
    case ZYDIS_MNEMONIC_VXORPS: case ZYDIS_MNEMONIC_VXORPD: case ZYDIS_MNEMONIC_VPXOR:
    case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDPD: case ZYDIS_MNEMONIC_PAND:
    case ZYDIS_MNEMONIC_VANDPS: case ZYDIS_MNEMONIC_VANDPD: case ZYDIS_MNEMONIC_VPAND:
    case ZYDIS_MNEMONIC_ORPS: case ZYDIS_MNEMONIC_ORPD: case ZYDIS_MNEMONIC_POR:
    case ZYDIS_MNEMONIC_VORPS: case ZYDIS_MNEMONIC_VORPD: case ZYDIS_MNEMONIC_VPOR:
    case ZYDIS_MNEMONIC_ANDNPS: case ZYDIS_MNEMONIC_ANDNPD: case ZYDIS_MNEMONIC_PANDN:
    case ZYDIS_MNEMONIC_VANDNPS: case ZYDIS_MNEMONIC_VANDNPD: case ZYDIS_MNEMONIC_VPANDN: {
        std::string name = ZydisMnemonicGetString(m);
        bool xr = name.find("xor") != std::string::npos, an = name.find("andn") != std::string::npos;
        bool nd = !an && name.find("and") != std::string::npos;
        if (xr && !bmem && a == bsrc) return fmt("%s.q[0]=0;%s.q[1]=0;", X(dst).c_str(), X(dst).c_str());
        const char* op = xr ? "^" : (nd || an) ? "&" : "|";
        std::string bq0 = bmem ? "m64(ea)" : X(bsrc) + ".q[0]";
        std::string bq1 = bmem ? "m64(ea+8)" : X(bsrc) + ".q[1]";
        std::string aq0 = (an ? "~" : "") + X(a) + ".q[0]", aq1 = (an ? "~" : "") + X(a) + ".q[1]";
        return fmt("{uint64_t l_=%s%s%s,h_=%s%s%s;%s.q[0]=l_;%s.q[1]=h_;}", aq0.c_str(), op, bq0.c_str(), aq1.c_str(), op,
                   bq1.c_str(), X(dst).c_str(), X(dst).c_str());
    }
    case ZYDIS_MNEMONIC_ADDSS: case ZYDIS_MNEMONIC_SUBSS: case ZYDIS_MNEMONIC_MULSS: case ZYDIS_MNEMONIC_DIVSS:
    case ZYDIS_MNEMONIC_VADDSS: case ZYDIS_MNEMONIC_VSUBSS: case ZYDIS_MNEMONIC_VMULSS: case ZYDIS_MNEMONIC_VDIVSS:
    case ZYDIS_MNEMONIC_MINSS: case ZYDIS_MNEMONIC_MAXSS: case ZYDIS_MNEMONIC_VMINSS: case ZYDIS_MNEMONIC_VMAXSS:
    case ZYDIS_MNEMONIC_ADDSD: case ZYDIS_MNEMONIC_SUBSD: case ZYDIS_MNEMONIC_MULSD: case ZYDIS_MNEMONIC_DIVSD:
    case ZYDIS_MNEMONIC_VADDSD: case ZYDIS_MNEMONIC_VSUBSD: case ZYDIS_MNEMONIC_VMULSD: case ZYDIS_MNEMONIC_VDIVSD:
    case ZYDIS_MNEMONIC_MINSD: case ZYDIS_MNEMONIC_MAXSD: case ZYDIS_MNEMONIC_VMINSD: case ZYDIS_MNEMONIC_VMAXSD: {
        std::string name = ZydisMnemonicGetString(m);
        if (name[0] == 'v') name = name.substr(1);
        bool dbl = name.back() == 'd';
        std::string op = name.substr(0, 3);
        std::string fa = X(a) + (dbl ? ".fd[0]" : ".f[0]");
        std::string fb = bmem ? (dbl ? "mf64(ea)" : "mf32(ea)") : X(bsrc) + (dbl ? ".fd[0]" : ".f[0]");
        std::string e;
        if (op == "add") e = fa + "+" + fb;
        else if (op == "sub") e = fa + "-" + fb;
        else if (op == "mul") e = fa + "*" + fb;
        else if (op == "div") e = fa + "/" + fb;
        else if (op == "min") e = fmt("%s(%s,%s)", dbl ? "k64mind" : "k64minf", fa.c_str(), fb.c_str());
        else e = fmt("%s(%s,%s)", dbl ? "k64maxd" : "k64maxf", fa.c_str(), fb.c_str());
        if (vex && nv >= 3 && a != dst)
            return fmt("{KX t_=%s;t_.%s=%s;%s=t_;}", X(a).c_str(), dbl ? "fd[0]" : "f[0]", e.c_str(), X(dst).c_str());
        return fmt("%s.%s=%s;", X(dst).c_str(), dbl ? "fd[0]" : "f[0]", e.c_str());
    }
    case ZYDIS_MNEMONIC_SQRTSS: case ZYDIS_MNEMONIC_SQRTSD: {
        bool dbl = m == ZYDIS_MNEMONIC_SQRTSD;
        std::string v = mk == 1 ? (dbl ? "mf64(ea)" : "mf32(ea)") : X(src) + (dbl ? ".fd[0]" : ".f[0]");
        return fmt("%s.%s=%s(%s);", X(dst).c_str(), dbl ? "fd[0]" : "f[0]", dbl ? "sqrt" : "sqrtf", v.c_str());
    }
    case ZYDIS_MNEMONIC_ADDPS: case ZYDIS_MNEMONIC_SUBPS: case ZYDIS_MNEMONIC_MULPS: case ZYDIS_MNEMONIC_DIVPS:
    case ZYDIS_MNEMONIC_ADDPD: case ZYDIS_MNEMONIC_SUBPD: case ZYDIS_MNEMONIC_MULPD: case ZYDIS_MNEMONIC_DIVPD: {
        std::string name = ZydisMnemonicGetString(m);
        bool dbl = name.back() == 'd';
        const char* op = name[0] == 'a' ? "+" : name[0] == 's' ? "-" : name[0] == 'm' ? "*" : "/";
        std::string s = mk == 1 ? "{KX b_;m128(ea,&b_);" : fmt("{KX b_=%s;", X(src).c_str());
        int n = dbl ? 2 : 4;
        for (int k = 0; k < n; ++k)
            s += fmt("%s.%s[%d]%s=b_.%s[%d];", X(dst).c_str(), dbl ? "fd" : "f", k, op, dbl ? "fd" : "f", k);
        return s + "}";
    }
    case ZYDIS_MNEMONIC_CVTSI2SS: case ZYDIS_MNEMONIC_CVTSI2SD: case ZYDIS_MNEMONIC_VCVTSI2SS: case ZYDIS_MNEMONIC_VCVTSI2SD: {
        bool dbl = m == ZYDIS_MNEMONIC_CVTSI2SD || m == ZYDIS_MNEMONIC_VCVTSI2SD;
        int sk = vex && nv >= 3 ? 2 : 1;
        int bits = i.o[sk].size;
        std::string v = i.o[sk].type == ZYDIS_OPERAND_TYPE_MEMORY ? (bits == 64 ? "m64(ea)" : "(uint64_t)m32(ea)") : reg_rd(i.o[sk].reg.value);
        std::string sv = bits == 64 ? "(int64_t)(" + v + ")" : "(int32_t)(" + v + ")";
        if (vex && nv >= 3 && a != dst)
            return fmt("{KX t_=%s;t_.%s=(%s)%s;%s=t_;}", X(a).c_str(), dbl ? "fd[0]" : "f[0]", dbl ? "double" : "float", sv.c_str(), X(dst).c_str());
        return fmt("%s.%s=(%s)%s;", X(dst).c_str(), dbl ? "fd[0]" : "f[0]", dbl ? "double" : "float", sv.c_str());
    }
    case ZYDIS_MNEMONIC_CVTTSS2SI: case ZYDIS_MNEMONIC_CVTTSD2SI: case ZYDIS_MNEMONIC_CVTSS2SI: case ZYDIS_MNEMONIC_CVTSD2SI:
    case ZYDIS_MNEMONIC_VCVTTSS2SI: case ZYDIS_MNEMONIC_VCVTTSD2SI: case ZYDIS_MNEMONIC_VCVTSS2SI: case ZYDIS_MNEMONIC_VCVTSD2SI: {
        std::string name = ZydisMnemonicGetString(m);
        bool dbl = name.find("sd2") != std::string::npos;
        bool tr = name.find("cvtt") != std::string::npos;
        int bits = i.o[0].size;
        std::string v = mk == 1 ? (dbl ? "mf64(ea)" : "(double)mf32(ea)") : (dbl ? X(src) + ".fd[0]" : "(double)" + X(src) + ".f[0]");
        if (!tr) v = "k64round(c," + v + ")";
        return reg_wr(i.o[0].reg.value, bits == 64 ? "(uint64_t)k64cvt64(" + v + ")" : "(uint64_t)(uint32_t)k64cvt32(" + v + ")");
    }
    case ZYDIS_MNEMONIC_CVTSS2SD: case ZYDIS_MNEMONIC_VCVTSS2SD: {
        std::string v = bmem ? "mf32(ea)" : X(bsrc) + ".f[0]";
        if (vex && nv >= 3 && a != dst) return fmt("{KX t_=%s;t_.fd[0]=(double)%s;%s=t_;}", X(a).c_str(), v.c_str(), X(dst).c_str());
        return fmt("%s.fd[0]=(double)%s;", X(dst).c_str(), v.c_str());
    }
    case ZYDIS_MNEMONIC_CVTSD2SS: case ZYDIS_MNEMONIC_VCVTSD2SS: {
        std::string v = bmem ? "mf64(ea)" : X(bsrc) + ".fd[0]";
        if (vex && nv >= 3 && a != dst) return fmt("{KX t_=%s;t_.f[0]=(float)%s;%s=t_;}", X(a).c_str(), v.c_str(), X(dst).c_str());
        return fmt("%s.f[0]=(float)%s;", X(dst).c_str(), v.c_str());
    }
    case ZYDIS_MNEMONIC_CVTDQ2PD: {
        std::string s = mk == 1 ? "{int32_t a_=(int32_t)m32(ea),b_=(int32_t)m32(ea+4);" : fmt("{int32_t a_=%s.sd[0],b_=%s.sd[1];", X(src).c_str(), X(src).c_str());
        return s + fmt("%s.fd[0]=a_;%s.fd[1]=b_;}", X(dst).c_str(), X(dst).c_str());
    }
    case ZYDIS_MNEMONIC_CVTDQ2PS: {
        std::string s = mk == 1 ? "{KX b_;m128(ea,&b_);" : fmt("{KX b_=%s;", X(src).c_str());
        for (int k = 0; k < 4; ++k) s += fmt("%s.f[%d]=(float)b_.sd[%d];", X(dst).c_str(), k, k);
        return s + "}";
    }
    case ZYDIS_MNEMONIC_CVTPS2PD: {
        std::string s = mk == 1 ? "{float a_=mf32(ea),b_=mf32(ea+4);" : fmt("{float a_=%s.f[0],b_=%s.f[1];", X(src).c_str(), X(src).c_str());
        return s + fmt("%s.fd[0]=a_;%s.fd[1]=b_;}", X(dst).c_str(), X(dst).c_str());
    }
    case ZYDIS_MNEMONIC_COMISS: case ZYDIS_MNEMONIC_UCOMISS: case ZYDIS_MNEMONIC_COMISD: case ZYDIS_MNEMONIC_UCOMISD:
    case ZYDIS_MNEMONIC_VCOMISS: case ZYDIS_MNEMONIC_VUCOMISS: case ZYDIS_MNEMONIC_VCOMISD: case ZYDIS_MNEMONIC_VUCOMISD: {
        std::string name = ZydisMnemonicGetString(m);
        bool dbl = name.back() == 'd';
        std::string x = dbl ? X(dst) + ".fd[0]" : "(double)" + X(dst) + ".f[0]";
        std::string y = mk == 1 ? (dbl ? "mf64(ea)" : "(double)mf32(ea)") : (dbl ? X(src) + ".fd[0]" : "(double)" + X(src) + ".f[0]");
        return fmt("fx=k64comi(%s,%s);fk=KF64(K64F_EAGER,3);", x.c_str(), y.c_str());
    }
    case ZYDIS_MNEMONIC_UNPCKLPS: {
        std::string s = mk == 1 ? "{KX b_;m128(ea,&b_);" : fmt("{KX b_=%s;", X(src).c_str());
        return s + fmt("KX a_=%s;%s.d[0]=a_.d[0];%s.d[1]=b_.d[0];%s.d[2]=a_.d[1];%s.d[3]=b_.d[1];}", X(dst).c_str(), X(dst).c_str(),
                       X(dst).c_str(), X(dst).c_str(), X(dst).c_str());
    }
    case ZYDIS_MNEMONIC_UNPCKLPD: case ZYDIS_MNEMONIC_PUNPCKLQDQ: {
        std::string v = mk == 1 ? "m64(ea)" : X(src) + ".q[0]";
        return fmt("%s.q[1]=%s;", X(dst).c_str(), v.c_str());
    }
    case ZYDIS_MNEMONIC_SHUFPS: {
        std::string s = mk == 1 ? "{KX b_;m128(ea,&b_);" : fmt("{KX b_=%s;", X(src).c_str());
        s += fmt("KX a_=%s;", X(dst).c_str());
        s += fmt("%s.d[0]=a_.d[%u];%s.d[1]=a_.d[%u];%s.d[2]=b_.d[%u];%s.d[3]=b_.d[%u];}", X(dst).c_str(), imm & 3,
                 X(dst).c_str(), (imm >> 2) & 3, X(dst).c_str(), (imm >> 4) & 3, X(dst).c_str(), (imm >> 6) & 3);
        return s;
    }
    case ZYDIS_MNEMONIC_PSHUFD: {
        std::string s = mk == 1 ? "{KX b_;m128(ea,&b_);" : fmt("{KX b_=%s;", X(src).c_str());
        s += fmt("%s.d[0]=b_.d[%u];%s.d[1]=b_.d[%u];%s.d[2]=b_.d[%u];%s.d[3]=b_.d[%u];}", X(dst).c_str(), imm & 3, X(dst).c_str(),
                 (imm >> 2) & 3, X(dst).c_str(), (imm >> 4) & 3, X(dst).c_str(), (imm >> 6) & 3);
        return s;
    }
    case ZYDIS_MNEMONIC_LDMXCSR: case ZYDIS_MNEMONIC_VLDMXCSR: return "c->mxcsr=m32(ea);";
    case ZYDIS_MNEMONIC_STMXCSR: case ZYDIS_MNEMONIC_VSTMXCSR: return "w32(ea,c->mxcsr);";
    case ZYDIS_MNEMONIC_SFENCE: case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_MFENCE: return "__atomic_thread_fence(__ATOMIC_SEQ_CST);";
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2: case ZYDIS_MNEMONIC_PREFETCHW: case ZYDIS_MNEMONIC_PREFETCH:
    case ZYDIS_MNEMONIC_VZEROUPPER: case ZYDIS_MNEMONIC_EMMS: case ZYDIS_MNEMONIC_FEMMS:
        return ";";
    default:
        break;
    }
runtime: {
    st.via_runtime[ZydisMnemonicGetString(m)]++;
    int d, va_, vb, mem_bits;
    bool has_imm;
    uint32_t im;
    vec_operands(i, d, va_, vb, has_imm, im, mem_bits);
    std::string call = fmt("k64_vec(c,%s,%d,%d,%d,%d,%s,%d,%uu,%d);", hx(i.va).c_str(), (int)m, d, va_, vb, mk >= 0 ? "ea" : "0",
                           has_imm ? 1 : 0, im, mem_bits);
    if (m == ZYDIS_MNEMONIC_PTEST || m == ZYDIS_MNEMONIC_VPTEST) call += "K64FLOAD();";   // the helper sets the flags
    switch (m) {   // SSE4.2 string compares: flags, and ecx or xmm0 (a VEX write to xmm0 clears its upper half)
    case ZYDIS_MNEMONIC_PCMPISTRI: case ZYDIS_MNEMONIC_PCMPESTRI: case ZYDIS_MNEMONIC_PCMPISTRM: case ZYDIS_MNEMONIC_PCMPESTRM:
    case ZYDIS_MNEMONIC_VPCMPISTRI: case ZYDIS_MNEMONIC_VPCMPESTRI: case ZYDIS_MNEMONIC_VPCMPISTRM: case ZYDIS_MNEMONIC_VPCMPESTRM:
        call += "K64FLOAD();";
        if (m == ZYDIS_MNEMONIC_VPCMPISTRM || m == ZYDIS_MNEMONIC_VPCMPESTRM) call += "memset(&c->xh[0],0,16);";
        break;
    default: break;
    }
    return call;
}
}

// operands for k64_vec / k64_vec256: dst, and the two sources a and b. xmm/ymm 0-15, GPR 100+i (32-bit) or 200+i
// (64-bit), -2 memory, -1 none. SSE two-operand forms read the destination as their first source; a VEX form with
// a single source register passes it as both.
std::string Func::vec_operands(const Insn& i, int& d, int& va_, int& vb, bool& has_imm, uint32_t& imm, int& mem_bits) {
    const int nv = i.d.operand_count_visible;
    bool vex = i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX || i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX;
    int mk = mem_index(i);
    auto code = [&](int k) -> int {
        const auto& o = i.o[k];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) return -2;
        if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) return -1;
        int x = xmm(o.reg.value);
        if (x >= 0) return x;
        int g, b;
        bool h;
        if (gpr(o.reg.value, g, b, h)) return (b == 64 ? 200 : 100) + g;
        return -1;
    };
    std::vector<int> srcs;
    has_imm = false;
    imm = 0;
    for (int k = 1; k < nv; ++k) {
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) { has_imm = true; imm = (uint32_t)i.o[k].imm.value.u; continue; }
        srcs.push_back(code(k));
    }
    d = nv >= 1 ? code(0) : -1;
    va_ = -1;
    vb = -1;
    if (srcs.empty()) va_ = d;
    else if (srcs.size() == 1) { vb = srcs[0]; va_ = vex ? srcs[0] : d; }
    else { va_ = srcs[0]; vb = srcs[1]; }
    mem_bits = mk >= 0 ? i.o[mk].size : 0;
    return "";
}

// replaces whole-word `from` in s
static std::string replace_word(std::string s, const std::string& from, const std::string& to) {
    std::string out;
    auto word = [](char ch) { return std::isalnum((unsigned char)ch) || ch == '_'; };
    for (size_t p = 0; p < s.size();) {
        if (s.compare(p, from.size(), from) == 0 && (p == 0 || !word(s[p - 1])) && (p + from.size() >= s.size() || !word(s[p + from.size()]))) {
            out += to;
            p += from.size();
        } else out += s[p++];
    }
    return out;
}
static std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
    return s;
}

// Vector instructions. 128-bit forms: emit_vec128, then a VEX write to an xmm register clears its upper half.
// 256-bit forms that work lane by lane (most) run their 128-bit form on each half: the high half reads and writes
// c->xh and memory 16 bytes on. Those that cross lanes, and AVX-only instructions at either width, go to k64_vec256.
std::string Func::emit_vec(const Insn& i, Recomp64Stats& st) {
    const auto m = i.d.mnemonic;
    const int nv = i.d.operand_count_visible;
    if (m == ZYDIS_MNEMONIC_VZEROUPPER) return "memset(c->xh,0,sizeof c->xh);";
    if (m == ZYDIS_MNEMONIC_VZEROALL) return "memset(c->x,0,sizeof c->x);memset(c->xh,0,sizeof c->xh);";
    bool vex = i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX || i.d.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX;
    bool ymm = false;
    for (int k = 0; k < nv; ++k)
        if ((i.o[k].type == ZYDIS_OPERAND_TYPE_REGISTER && i.o[k].reg.value >= ZYDIS_REGISTER_YMM0 && i.o[k].reg.value <= ZYDIS_REGISTER_YMM15) ||
            (i.o[k].type == ZYDIS_OPERAND_TYPE_MEMORY && i.o[k].size == 256))
            ymm = true;
    std::string name = ZydisMnemonicGetString(m);
    std::string b = name.size() > 1 && name[0] == 'v' ? name.substr(1) : name;
    static const std::set<std::string> avx_only = {
        "broadcastss", "broadcastsd", "broadcastf128", "broadcasti128", "pbroadcastb", "pbroadcastw", "pbroadcastd", "pbroadcastq",
        "insertf128", "inserti128", "extractf128", "extracti128", "perm2f128", "perm2i128", "permq", "permpd", "permd", "permps",
        "permilps", "permilpd", "psllvd", "psllvq", "psrlvd", "psrlvq", "psravd", "pblendd", "maskmovps", "maskmovpd", "pmaskmovd",
        "pmaskmovq", "testps", "testpd", "cvtph2ps", "cvtps2ph"};
    static const std::set<std::string> cross = {   // 256-bit forms that don't split into two 128-bit ones
        "ptest", "cvtps2pd", "cvtdq2pd", "cvtpd2ps", "cvttpd2dq", "cvtpd2dq", "movmskps", "movmskpd", "pmovmskb"};
    bool shift_reg = (b == "psllw" || b == "pslld" || b == "psllq" || b == "psrlw" || b == "psrld" || b == "psrlq" || b == "psraw" ||
                      b == "psrad") && nv >= 3 && i.o[2].type != ZYDIS_OPERAND_TYPE_IMMEDIATE;
    if (m == ZYDIS_MNEMONIC_VBLENDVPS || m == ZYDIS_MNEMONIC_VBLENDVPD || m == ZYDIS_MNEMONIC_VPBLENDVB) {
        // dst = mask element negative ? src2 : src1, mask in the fourth operand
        int es = m == ZYDIS_MNEMONIC_VBLENDVPS ? 4 : m == ZYDIS_MNEMONIC_VBLENDVPD ? 8 : 1;
        int d = xmm(i.o[0].reg.value), a1 = xmm(i.o[1].reg.value), mkx = xmm(i.o[3].reg.value);
        bool mem2 = i.o[2].type == ZYDIS_OPERAND_TYPE_MEMORY;
        int s2 = mem2 ? -1 : xmm(i.o[2].reg.value);
        std::string code;
        for (int h = 0; h < (ymm ? 2 : 1); ++h) {
            const char* arr = h ? "xh" : "x";
            std::string b2 = mem2 ? fmt("m128(%s,&b_);", h ? "ea+16" : "ea") : fmt("b_=c->%s[%d];", arr, s2);
            code += fmt("{KX a_=c->%s[%d],b_,k_=c->%s[%d];%sfor(int e_=0;e_<%d;++e_)if(k_.b[e_*%d+%d]&0x80)memcpy(a_.b+e_*%d,b_.b+e_*%d,%d);c->%s[%d]=a_;}",
                        arr, a1, arr, mkx, b2.c_str(), 16 / es, es, es - 1, es, es, es, arr, d);
        }
        if (!ymm) code += fmt("memset(&c->xh[%d],0,16);", d);
        return code;
    }
    if (vex && (avx_only.count(b) || b.rfind("pmovzx", 0) == 0 || b.rfind("pmovsx", 0) == 0 || (ymm && (cross.count(b) || shift_reg)))) {
        st.via_runtime[name + (ymm ? "/256" : "")]++;
        int d, va_, vb, mem_bits;
        bool has_imm;
        uint32_t im;
        vec_operands(i, d, va_, vb, has_imm, im, mem_bits);
        std::string call = fmt("k64_vec256(c,%s,%d,%d,%d,%d,%s,%d,%uu,%d,%d);", hx(i.va).c_str(), (int)m, d, va_, vb,
                               mem_index(i) >= 0 ? "ea" : "0", has_imm ? 1 : 0, im, mem_bits, ymm ? 1 : 0);
        if (b == "ptest" || b == "testps" || b == "testpd") call += "K64FLOAD();";
        return call;
    }
    if (!ymm) {
        std::string code = emit_vec128(i, st);
        if (vex && nv >= 1 && i.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && i.o[0].reg.value >= ZYDIS_REGISTER_XMM0 &&
            i.o[0].reg.value <= ZYDIS_REGISTER_XMM15 && (i.o[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE))
            code += fmt("memset(&c->xh[%d],0,16);", (int)(i.o[0].reg.value - ZYDIS_REGISTER_XMM0));
        return code;
    }
    // lane by lane: the 128-bit form on each half (immediates that hold a bit per element give the high half its bits)
    Insn lo = i;
    for (int k = 0; k < nv; ++k) {
        auto& o = lo.o[k];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_YMM0 && o.reg.value <= ZYDIS_REGISTER_YMM15)
            o.reg.value = (ZydisRegister)(ZYDIS_REGISTER_XMM0 + (o.reg.value - ZYDIS_REGISTER_YMM0));
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.size == 256) o.size = 128;
    }
    Insn hi = lo;
    int shift = b == "blendps" ? 4 : b == "blendpd" || b == "shufpd" ? 2 : b == "mpsadbw" ? 3 : 0;
    if (shift)
        for (int k = 0; k < nv; ++k)
            if (hi.o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) hi.o[k].imm.value.u >>= shift;
    std::string cl = emit_vec128(lo, st), ch = emit_vec128(hi, st);
    if (ch.find("k64_vec(") != std::string::npos || ch.find("k64_unimpl") != std::string::npos)
        ch = "k64_swaph(c);" + replace_word(ch, "ea", "(ea+16)") + "k64_swaph(c);";   // the helper works on c->x
    else ch = replace_word(replace_all(ch, "c->x[", "c->xh["), "ea", "(ea+16)");
    return cl + ch;
}

// ------------------------------------------------------------------ main instruction emitter

std::string Func::emit_insn(const Insn& i, bool& term, Recomp64Stats& st) {
    term = false;
    const auto m = i.d.mnemonic;
    const uint64_t next = i.va + i.d.length;
    const int nv = i.d.operand_count_visible;
    int mk = mem_index(i);
    std::string pre;
    if (mk >= 0 && m != ZYDIS_MNEMONIC_LEA && m != ZYDIS_MNEMONIC_NOP) pre = "uint64_t ea=" + ea_expr(i, i.o[mk]) + ";";
    auto W = [&](int k, const std::string& v) { return wr(i, k, v); };
    auto R = [&](int k) { return rd(i, k); };
    const int s0 = nv >= 1 ? szc(i.o[0].size) : 3;
    const uint64_t msk = mask_of(nv >= 1 ? i.o[0].size : 64);
    const bool lock = (i.d.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    auto unimpl = [&]() {
        std::string n = ZydisMnemonicGetString(m);
        st.unimplemented[n]++;
        return fmt("k64_unimpl(c,%s,\"%s\");", hx(i.va).c_str(), n.c_str());
    };
    std::string b;

    // x87: interpreted by the runtime (MSVC x64 code barely uses it)
    // fcomi/fucomi set EFLAGS (the generated code's flags), so they're done here; the popping ones then pop through the runtime
    if (m == ZYDIS_MNEMONIC_FCOMI || m == ZYDIS_MNEMONIC_FUCOMI || m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) {
        int r1 = nv > 1 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER ? i.o[1].reg.value - ZYDIS_REGISTER_ST0 : 1;
        std::string s = fmt("{fx=k64comi(c->st[c->top&7],c->st[(c->top+%d)&7]);fk=KF64(K64F_EAGER,3);", r1);
        if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) s += fmt("k64_x87(c,%s,%d,0);", hx(i.va).c_str(), (int)ZYDIS_MNEMONIC_FSTP);
        return s + "}";
    }
    {   // fcmovcc: ST0 = ST(i) if the condition holds
        int cc = m == ZYDIS_MNEMONIC_FCMOVB ? 2 : m == ZYDIS_MNEMONIC_FCMOVNB ? 3 : m == ZYDIS_MNEMONIC_FCMOVE ? 4 : m == ZYDIS_MNEMONIC_FCMOVNE ? 5
               : m == ZYDIS_MNEMONIC_FCMOVBE ? 6 : m == ZYDIS_MNEMONIC_FCMOVNBE ? 7 : m == ZYDIS_MNEMONIC_FCMOVU ? 10 : m == ZYDIS_MNEMONIC_FCMOVNU ? 11 : -1;
        if (cc >= 0) {
            int r1 = nv > 1 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER ? i.o[1].reg.value - ZYDIS_REGISTER_ST0 : 1;
            return fmt("if(k64cond(%d,fk,fa,fb,fr,fx))c->st[c->top&7]=c->st[(c->top+%d)&7];", cc, r1);
        }
    }
    if (i.d.meta.isa_ext == ZYDIS_ISA_EXT_X87 || m == ZYDIS_MNEMONIC_FISTTP) {
        st.via_runtime[std::string("x87:") + ZydisMnemonicGetString(m)]++;
        int64_t opnd = 0;
        for (int k = 0; k < nv; ++k)
            if (i.o[k].type == ZYDIS_OPERAND_TYPE_REGISTER && i.o[k].reg.value >= ZYDIS_REGISTER_ST0 && i.o[k].reg.value <= ZYDIS_REGISTER_ST7)
                opnd |= (int64_t)(i.o[k].reg.value - ZYDIS_REGISTER_ST0) << (4 * k);
        int bits = mk >= 0 ? i.o[mk].size : 0;
        return "{" + pre + fmt("k64_x87(c,%s,%d|(%d<<10)|(%lld<<20),%s);", hx(i.va).c_str(), (int)m, bits >> 3, (long long)opnd,
                               mk >= 0 ? "ea" : "0") + "}";
    }
    // vector
    switch (i.d.meta.isa_ext) {
    case ZYDIS_ISA_EXT_SSE: case ZYDIS_ISA_EXT_SSE2: case ZYDIS_ISA_EXT_SSE3: case ZYDIS_ISA_EXT_SSSE3:
    case ZYDIS_ISA_EXT_SSE4: case ZYDIS_ISA_EXT_SSE4A: case ZYDIS_ISA_EXT_AVX: case ZYDIS_ISA_EXT_AVX2: case ZYDIS_ISA_EXT_FMA:
    case ZYDIS_ISA_EXT_F16C: case ZYDIS_ISA_EXT_MMX: case ZYDIS_ISA_EXT_AMD3DNOW: case ZYDIS_ISA_EXT_AMD3DNOW_PREFETCH:
    case ZYDIS_ISA_EXT_AES: case ZYDIS_ISA_EXT_PCLMULQDQ:
        if (m == ZYDIS_MNEMONIC_POPCNT) break;   // SSE4 by extension, but a GPR instruction (emitted below)
        if (i.d.meta.category != ZYDIS_CATEGORY_STRINGOP && m != ZYDIS_MNEMONIC_MOVSD && m != ZYDIS_MNEMONIC_CMPSD)
            return "{" + pre + emit_vec(i, st) + "}";
        if (m == ZYDIS_MNEMONIC_MOVSD || m == ZYDIS_MNEMONIC_CMPSD)
            if (nv >= 1 && i.o[0].type != ZYDIS_OPERAND_TYPE_REGISTER ? true : (nv >= 1 && xmm(i.o[0].reg.value) >= 0) || (nv >= 2 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER && xmm(i.o[1].reg.value) >= 0))
                if (i.d.meta.category != ZYDIS_CATEGORY_STRINGOP) return "{" + pre + emit_vec(i, st) + "}";
        break;
    default: break;
    }

    // control flow
    if (is_jcc(m)) return fmt("if(k64cond(%d,fk,fa,fb,fr,fx))%s", cc_of(m), goto_or_tail(target_of(i, 0)).c_str());
    if (is_loopish(m)) {
        std::string g = goto_or_tail(target_of(i, 0));
        const char* cx = i.d.address_width == 32 ? "(uint32_t)c->r[1]" : "c->r[1]";
        switch (m) {
        case ZYDIS_MNEMONIC_LOOP: return fmt("c->r[1]=%s-1;if(%s)%s", cx, cx, g.c_str());
        case ZYDIS_MNEMONIC_LOOPE: return fmt("c->r[1]=%s-1;if(%s&&k64cond(4,fk,fa,fb,fr,fx))%s", cx, cx, g.c_str());
        case ZYDIS_MNEMONIC_LOOPNE: return fmt("c->r[1]=%s-1;if(%s&&!k64cond(4,fk,fa,fb,fr,fx))%s", cx, cx, g.c_str());
        default: return fmt("if(!%s)%s", cx, g.c_str());
        }
    }
    if (m == ZYDIS_MNEMONIC_JMP) {
        term = true;
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return goto_or_tail(target_of(i, 0));
        uint64_t slot;
        if (rip_abs(i, i.o[0], slot)) {
            auto it = p_.iat_index.find(slot);
            if (it != p_.iat_index.end()) return fmt("{k64_import(c,%u);return;}", it->second);
        }
        b = "{" + pre + "uint64_t t=" + R(0) + ";";
        auto it = p_.tables.find(i.va);
        if (it != p_.tables.end()) {
            b += "switch(t){";
            std::set<uint64_t> done;
            for (uint64_t t : it->second)
                if (done.insert(t).second && has(t)) { labels_.insert(t); b += "case " + hx(t) + ":goto " + lname(t) + ";"; }
            b += "default:break;}";
            st.jump_tables++;
        } else {
            st.unresolved_jumps++;
            static const bool dump = std::getenv("KILN_DUMP_UNRESOLVED") != nullptr;   // va and operand kind, for finding missed tables
            if (dump) std::fprintf(stderr, "unresolved %llx %s\n", (unsigned long long)i.va, i.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER ? "reg" : "mem");
        }
        return b + "k64_jump(c,t);return;}";
    }
    if (m == ZYDIS_MNEMONIC_CALL) {
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint64_t t = target_of(i, 0);
            if (t == next) return "kpush64(c," + hx(next) + ");";
            if (p_.fstarts.count(t)) return "kpush64(c," + hx(next) + ");" + fname(t) + "(c);";
            return "kpush64(c," + hx(next) + ");k64_call(c," + hx(t) + ");";
        }
        uint64_t slot;
        if (rip_abs(i, i.o[0], slot)) {
            auto it = p_.iat_index.find(slot);
            if (it != p_.iat_index.end()) {
                if (p_.noreturn_iat.count(slot)) term = true;
                return "kpush64(c," + hx(next) + ");" + fmt("k64_import(c,%u);", it->second) + (term ? "return;" : "");
            }
        }
        return "{" + pre + "uint64_t t=" + R(0) + ";kpush64(c," + hx(next) + ");k64_call(c,t);}";
    }
    if (m == ZYDIS_MNEMONIC_RET) {
        term = true;
        uint64_t n = nv >= 1 ? i.o[0].imm.value.u : 0;
        return fmt("c->r[4]+=%lluull;return;", (unsigned long long)(8 + n));
    }
    if (ends_flow(m) || m == ZYDIS_MNEMONIC_SYSCALL || m == ZYDIS_MNEMONIC_SYSENTER) {
        term = true;
        return fmt("k64_fault(c,%s,\"%s\");return;", hx(i.va).c_str(), ZydisMnemonicGetString(m));
    }

    switch (m) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_ENDBR64: case ZYDIS_MNEMONIC_PREFETCHW:
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2:
    case ZYDIS_MNEMONIC_FWAIT:
        return ";";
    // Control-flow Enforcement (shadow stack) instructions sit in the hint space: on a CPU or a Windows without shadow
    // stacks they do nothing (rdssp leaves its register as it was, which code reads as "no shadow stack").
    // MSVC's setjmp reads the shadow stack pointer this way.
    case ZYDIS_MNEMONIC_RDSSPD: case ZYDIS_MNEMONIC_RDSSPQ: case ZYDIS_MNEMONIC_INCSSPD: case ZYDIS_MNEMONIC_INCSSPQ:
    case ZYDIS_MNEMONIC_ENDBR32:
        return ";";
    case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVZX:
        b = W(0, R(1));
        break;
    case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD: {
        int sb = i.o[1].size;
        const char* t = sb == 8 ? "int8_t" : sb == 16 ? "int16_t" : "int32_t";
        b = W(0, fmt("(uint64_t)(int64_t)(%s)(%s)", t, R(1).c_str()));
        break;
    }
    case ZYDIS_MNEMONIC_LEA:
        b = W(0, ea_expr(i, i.o[1], false));
        break;
    case ZYDIS_MNEMONIC_PUSH:
        if (i.o[0].size == 16) b = "{uint64_t v=" + R(0) + ";c->r[4]-=2;w16(c->r[4],(uint16_t)v);}";
        else b = "{uint64_t v=" + R(0) + ";kpush64(c,v);}";
        break;
    case ZYDIS_MNEMONIC_POP:
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY) b = "{uint64_t v=kpop64(c);uint64_t ea=" + ea_expr(i, i.o[0]) + ";w64(ea,v);}";
        else if (i.o[0].size == 16) b = "{uint64_t v=m16(c->r[4]);c->r[4]+=2;" + W(0, "v") + "}";
        else b = "{uint64_t v=kpop64(c);" + W(0, "v") + "}";
        return b;
    case ZYDIS_MNEMONIC_XCHG:
        if (mk >= 0) {
            int r = mk == 0 ? 1 : 0;
            int sz = i.o[mk].size;
            const char* t = sz == 8 ? "uint8_t" : sz == 16 ? "uint16_t" : sz == 32 ? "uint32_t" : "uint64_t";
            b = fmt("{%s o_=__atomic_exchange_n((%s*)(uintptr_t)ea,(%s)(%s),__ATOMIC_SEQ_CST);%s}", t, t, t, R(r).c_str(), W(r, "o_").c_str());
        } else {
            b = "{uint64_t a_=" + R(0) + ",b_=" + R(1) + ";" + W(0, "b_") + W(1, "a_") + "}";
        }
        break;
    case ZYDIS_MNEMONIC_CBW: b = "c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)(int16_t)(int8_t)c->r[0];"; break;
    case ZYDIS_MNEMONIC_CWDE: b = "c->r[0]=(uint32_t)(int32_t)(int16_t)c->r[0];"; break;
    case ZYDIS_MNEMONIC_CDQE: b = "c->r[0]=(uint64_t)(int64_t)(int32_t)c->r[0];"; break;
    case ZYDIS_MNEMONIC_CWD: b = "c->r[2]=(c->r[2]&~0xFFFFull)|(((int16_t)c->r[0]<0)?0xFFFFu:0u);"; break;
    case ZYDIS_MNEMONIC_CDQ: b = "c->r[2]=(uint32_t)((int32_t)c->r[0]>>31);"; break;
    case ZYDIS_MNEMONIC_CQO: b = "c->r[2]=(uint64_t)((int64_t)c->r[0]>>63);"; break;
    case ZYDIS_MNEMONIC_BSWAP:
        b = W(0, i.o[0].size == 64 ? "__builtin_bswap64(" + R(0) + ")" : "__builtin_bswap32((uint32_t)" + R(0) + ")");
        break;
    case ZYDIS_MNEMONIC_LEAVE: b = "c->r[4]=c->r[5];c->r[5]=kpop64(c);"; break;
    case ZYDIS_MNEMONIC_ENTER:
        if (i.o[1].imm.value.u != 0) { b = unimpl(); break; }    // nested frames: never seen in compiled code
        b = fmt("kpush64(c,c->r[5]);c->r[5]=c->r[4];c->r[4]-=%lluull;", (unsigned long long)i.o[0].imm.value.u); break;
    case ZYDIS_MNEMONIC_PUSHFQ: b = "kpush64(c,k64eflags(fk,fa,fb,fr,fx)|((uint64_t)c->df<<10)|0x200u);"; break;
    case ZYDIS_MNEMONIC_POPFQ: b = "{uint64_t v=kpop64(c);fx=v;fk=KF64(K64F_EAGER,3);c->df=(v>>10)&1;}"; break;
    case ZYDIS_MNEMONIC_SAHF: b = "fx=(k64eflags(fk,fa,fb,fr,fx)&KFL_OF)|((c->r[0]>>8)&0xD5u);fk=KF64(K64F_EAGER,3);"; break;
    case ZYDIS_MNEMONIC_LAHF: b = "c->r[0]=(c->r[0]&~0xFF00ull)|((k64eflags(fk,fa,fb,fr,fx)&0xFFu)<<8);"; break;
    case ZYDIS_MNEMONIC_CLC: b = "fx=k64eflags(fk,fa,fb,fr,fx)&~(uint64_t)KFL_CF;fk=KF64(K64F_EAGER,3);"; break;
    case ZYDIS_MNEMONIC_STC: b = "fx=k64eflags(fk,fa,fb,fr,fx)|KFL_CF;fk=KF64(K64F_EAGER,3);"; break;
    case ZYDIS_MNEMONIC_CMC: b = "fx=k64eflags(fk,fa,fb,fr,fx)^KFL_CF;fk=KF64(K64F_EAGER,3);"; break;
    case ZYDIS_MNEMONIC_CLD: b = "c->df=0;"; break;
    case ZYDIS_MNEMONIC_STD: b = "c->df=1;"; break;
    case ZYDIS_MNEMONIC_CPUID: b = "k64_cpuid(c);"; break;
    case ZYDIS_MNEMONIC_XGETBV: b = "c->r[0]=3;c->r[2]=0;"; break;      // x87 and SSE state only: no AVX
    case ZYDIS_MNEMONIC_RDTSC: b = "{uint64_t t=k64_rdtsc();c->r[0]=(uint32_t)t;c->r[2]=t>>32;}"; break;
    case ZYDIS_MNEMONIC_XLAT: b = "c->r[0]=(c->r[0]&~0xFFull)|m8(c->r[3]+(uint8_t)c->r[0]);"; break;

    case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_CMP:
    case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_TEST: {
        const char* op = m == ZYDIS_MNEMONIC_ADD ? "+" : (m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_CMP) ? "-"
                       : (m == ZYDIS_MNEMONIC_AND || m == ZYDIS_MNEMONIC_TEST) ? "&" : m == ZYDIS_MNEMONIC_OR ? "|" : "^";
        const char* kind = m == ZYDIS_MNEMONIC_ADD ? "K64F_ADD" : (m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_CMP) ? "K64F_SUB" : "K64F_LOGIC";
        bool store = m != ZYDIS_MNEMONIC_CMP && m != ZYDIS_MNEMONIC_TEST;
        // xor r, r: zero without reading
        if (m == ZYDIS_MNEMONIC_XOR && mk < 0 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER && i.o[0].reg.value == i.o[1].reg.value) {
            b = fmt("fa=0;fb=0;fr=0;fk=KF64(K64F_LOGIC,%d);", s0) + W(0, "0");
            break;
        }
        if (lock && mk == 0 && store && i.o[0].size >= 32) {
            const char* fn = m == ZYDIS_MNEMONIC_ADD ? "__atomic_fetch_add" : m == ZYDIS_MNEMONIC_SUB ? "__atomic_fetch_sub"
                           : m == ZYDIS_MNEMONIC_AND ? "__atomic_fetch_and" : m == ZYDIS_MNEMONIC_OR ? "__atomic_fetch_or" : "__atomic_fetch_xor";
            const char* t = i.o[0].size == 32 ? "uint32_t" : "uint64_t";
            b = fmt("fb=%s;fa=%s((%s*)(uintptr_t)ea,(%s)fb,__ATOMIC_SEQ_CST);fr=(fa%sfb)&%s;fk=KF64(%s,%d);", R(1).c_str(), fn, t, t,
                    op, hx(msk).c_str(), kind, s0);
            break;
        }
        b = fmt("fa=%s;fb=%s;fr=(fa%sfb)&%s;fk=KF64(%s,%d);", R(0).c_str(), R(1).c_str(), op, hx(msk).c_str(), kind, s0);
        if (store) b += W(0, "fr");
        break;
    }
    case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB:
        b = fmt("{uint64_t cin=k64cf(fk,fa,fb,fr,fx);uint64_t r_=%s(%d,%s,%s,cin,&fx);fk=KF64(K64F_EAGER,3);%s}",
                m == ZYDIS_MNEMONIC_ADC ? "k64adc" : "k64sbb", s0, R(0).c_str(), R(1).c_str(), W(0, "r_").c_str());
        break;
    case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
        bool inc = m == ZYDIS_MNEMONIC_INC;
        if (lock && mk == 0 && i.o[0].size >= 32) {
            const char* t = i.o[0].size == 32 ? "uint32_t" : "uint64_t";
            b = fmt("fx=k64cf(fk,fa,fb,fr,fx);fa=%s((%s*)(uintptr_t)ea,1,__ATOMIC_SEQ_CST);fr=(fa%s1)&%s;fk=KF64(%s,%d);",
                    inc ? "__atomic_fetch_add" : "__atomic_fetch_sub", t, inc ? "+" : "-", hx(msk).c_str(), inc ? "K64F_INC" : "K64F_DEC", s0);
            break;
        }
        b = fmt("fx=k64cf(fk,fa,fb,fr,fx);fa=%s;fr=(fa%s1)&%s;fk=KF64(%s,%d);", R(0).c_str(), inc ? "+" : "-", hx(msk).c_str(),
                inc ? "K64F_INC" : "K64F_DEC", s0);
        b += W(0, "fr");
        break;
    }
    case ZYDIS_MNEMONIC_NEG:
        b = fmt("fa=%s;fb=0;fr=(0-fa)&%s;fk=KF64(K64F_NEG,%d);", R(0).c_str(), hx(msk).c_str(), s0) + W(0, "fr");
        break;
    case ZYDIS_MNEMONIC_NOT:
        b = W(0, "~" + R(0));
        break;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
        const char* fn = m == ZYDIS_MNEMONIC_SHL ? "k64shl" : m == ZYDIS_MNEMONIC_SHR ? "k64shr" : "k64sar";
        std::string cnt = nv >= 2 ? R(1) : "1";
        // a 32-bit register destination is written (top half cleared) even when the count is 0
        std::string zero = (s0 == 2 && mk != 0) ? "else{" + W(0, R(0)) + "}" : "";
        b = fmt("{uint32_t n=(uint32_t)(%s)&%d;if(n){fa=%s;fr=%s(%d,fa,n,&fx);fk=KF64(K64F_SHIFT,%d);%s}%s}", cnt.c_str(),
                s0 == 3 ? 63 : 31, R(0).c_str(), fn, s0, s0, W(0, "fr").c_str(), zero.c_str());
        break;
    }
    // BMI2 shifts: dst = src shifted by a register count, flags untouched
    case ZYDIS_MNEMONIC_SHLX: case ZYDIS_MNEMONIC_SHRX: case ZYDIS_MNEMONIC_SARX: {
        const bool q = s0 == 3;
        const char* n = q ? "(uint32_t)(%s)&63" : "(uint32_t)(%s)&31";
        std::string cnt = fmt(n, R(2).c_str());
        std::string v = m == ZYDIS_MNEMONIC_SHLX ? (q ? "(%s)<<n_" : "(uint64_t)(uint32_t)((uint32_t)(%s)<<n_)")
                      : m == ZYDIS_MNEMONIC_SHRX ? (q ? "(%s)>>n_" : "(uint64_t)((uint32_t)(%s)>>n_)")
                      : (q ? "(uint64_t)((int64_t)(%s)>>n_)" : "(uint64_t)(uint32_t)((int32_t)(uint32_t)(%s)>>n_)");
        b = "{uint32_t n_=" + cnt + ";" + W(0, fmt(v.c_str(), R(1).c_str())) + "}";
        break;
    }
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: {
        const char* fn = m == ZYDIS_MNEMONIC_ROL ? "k64rol" : m == ZYDIS_MNEMONIC_ROR ? "k64ror" : m == ZYDIS_MNEMONIC_RCL ? "k64rcl" : "k64rcr";
        std::string cnt = nv >= 2 ? R(1) : "1";
        std::string zero = (s0 == 2 && mk != 0) ? "else{" + W(0, R(0)) + "}" : "";
        b = fmt("{uint32_t n=(uint32_t)(%s)&%d;if(n){uint64_t ef=k64eflags(fk,fa,fb,fr,fx);uint64_t r_=%s(%d,%s,n,&ef);fx=ef;fk=KF64(K64F_EAGER,3);%s}%s}",
                cnt.c_str(), s0 == 3 ? 63 : 31, fn, s0, R(0).c_str(), W(0, "r_").c_str(), zero.c_str());
        break;
    }
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD:
    {
        std::string zero = (s0 == 2 && mk != 0) ? "else{" + W(0, R(0)) + "}" : "";
        b = fmt("{uint32_t n=(uint32_t)(%s)&%d;if(n){fa=%s;fr=%s(%d,fa,%s,n,&fx);fk=KF64(K64F_SHIFT,%d);%s}%s}", R(2).c_str(),
                s0 == 3 ? 63 : 31, R(0).c_str(), m == ZYDIS_MNEMONIC_SHLD ? "k64shld" : "k64shrd", s0, R(1).c_str(), s0, W(0, "fr").c_str(), zero.c_str());
    }
        break;
    case ZYDIS_MNEMONIC_MUL: {
        int bb = i.o[0].size;
        if (bb == 64) b = fmt("{unsigned __int128 q=(unsigned __int128)c->r[0]*%s;c->r[0]=(uint64_t)q;c->r[2]=(uint64_t)(q>>64);fr=c->r[0];fx=c->r[2]!=0;fk=KF64(K64F_MUL,3);}", R(0).c_str());
        else if (bb == 32) b = fmt("{uint64_t q=(uint64_t)(uint32_t)c->r[0]*(uint32_t)%s;c->r[0]=(uint32_t)q;c->r[2]=q>>32;fr=c->r[0];fx=c->r[2]!=0;fk=KF64(K64F_MUL,2);}", R(0).c_str());
        else if (bb == 16) b = fmt("{uint32_t q=(uint32_t)(uint16_t)c->r[0]*(uint16_t)%s;c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;c->r[2]=(c->r[2]&~0xFFFFull)|(q>>16);fr=(uint16_t)q;fx=(q>>16)!=0;fk=KF64(K64F_MUL,1);}", R(0).c_str());
        else b = fmt("{uint32_t q=(uint32_t)(uint8_t)c->r[0]*(uint8_t)%s;c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;fr=(uint8_t)q;fx=(q>>8)!=0;fk=KF64(K64F_MUL,0);}", R(0).c_str());
        break;
    }
    case ZYDIS_MNEMONIC_IMUL: {
        int bb = i.o[0].size;
        if (nv == 1) {
            if (bb == 64) b = fmt("{__int128 q=(__int128)(int64_t)c->r[0]*(int64_t)%s;c->r[0]=(uint64_t)q;c->r[2]=(uint64_t)(q>>64);fr=c->r[0];fx=q!=(__int128)(int64_t)q;fk=KF64(K64F_MUL,3);}", R(0).c_str());
            else if (bb == 32) b = fmt("{int64_t q=(int64_t)(int32_t)c->r[0]*(int32_t)%s;c->r[0]=(uint32_t)q;c->r[2]=(uint32_t)((uint64_t)q>>32);fr=(uint32_t)q;fx=q!=(int64_t)(int32_t)q;fk=KF64(K64F_MUL,2);}", R(0).c_str());
            else if (bb == 16) b = fmt("{int32_t q=(int32_t)(int16_t)c->r[0]*(int16_t)%s;c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;c->r[2]=(c->r[2]&~0xFFFFull)|(uint16_t)(q>>16);fr=(uint16_t)q;fx=q!=(int16_t)q;fk=KF64(K64F_MUL,1);}", R(0).c_str());
            else b = fmt("{int32_t q=(int32_t)(int8_t)c->r[0]*(int8_t)%s;c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;fr=(uint8_t)q;fx=q!=(int8_t)q;fk=KF64(K64F_MUL,0);}", R(0).c_str());
        } else {
            std::string x = nv == 2 ? R(0) : R(1), y = nv == 2 ? R(1) : R(2);
            if (bb == 64) b = fmt("{__int128 q=(__int128)(int64_t)(%s)*(int64_t)(%s);fr=(uint64_t)q;fx=q!=(__int128)(int64_t)q;fk=KF64(K64F_MUL,3);%s}", x.c_str(), y.c_str(), W(0, "fr").c_str());
            else if (bb == 32) b = fmt("{int64_t q=(int64_t)(int32_t)(%s)*(int32_t)(%s);fr=(uint32_t)q;fx=q!=(int64_t)(int32_t)q;fk=KF64(K64F_MUL,2);%s}", x.c_str(), y.c_str(), W(0, "fr").c_str());
            else b = fmt("{int32_t q=(int32_t)(int16_t)(%s)*(int16_t)(%s);fr=(uint16_t)q;fx=q!=(int16_t)q;fk=KF64(K64F_MUL,1);%s}", x.c_str(), y.c_str(), W(0, "fr").c_str());
        }
        break;
    }
    case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: {
        int bb = i.o[0].size;
        bool sg = m == ZYDIS_MNEMONIC_IDIV;
        std::string dz = fmt("k64_fault(c,%s,\"divide error\");return;", hx(i.va).c_str());
        if (bb == 64) {
            // rdx:rax by a 64-bit divisor runs in the runtime: 128-bit division needs a helper the game library can't link
            if (sg) b = fmt("{int64_t d=(int64_t)%s;if(!d){%s}if(k64_idiv64(c,d)){%s}}", R(0).c_str(), dz.c_str(), dz.c_str());
            else b = fmt("{uint64_t d=%s;if(!d){%s}if(k64_udiv64(c,d)){%s}}", R(0).c_str(), dz.c_str(), dz.c_str());
        } else if (bb == 32) {
            if (sg) b = fmt("{int64_t n=(int64_t)(((uint64_t)(uint32_t)c->r[2]<<32)|(uint32_t)c->r[0]);int32_t d=(int32_t)%s;if(!d){%s}int64_t q=n/d;if(q!=(int32_t)q){%s}c->r[0]=(uint32_t)q;c->r[2]=(uint32_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
            else b = fmt("{uint64_t n=((uint64_t)(uint32_t)c->r[2]<<32)|(uint32_t)c->r[0];uint32_t d=(uint32_t)%s;if(!d){%s}uint64_t q=n/d;if(q>>32){%s}c->r[0]=(uint32_t)q;c->r[2]=(uint32_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
        } else if (bb == 16) {
            if (sg) b = fmt("{int32_t n=(int32_t)(((c->r[2]&0xFFFF)<<16)|(c->r[0]&0xFFFF));int16_t d=(int16_t)%s;if(!d){%s}int32_t q=n/d;if(q!=(int16_t)q){%s}c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;c->r[2]=(c->r[2]&~0xFFFFull)|(uint16_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
            else b = fmt("{uint32_t n=(uint32_t)(((c->r[2]&0xFFFF)<<16)|(c->r[0]&0xFFFF));uint16_t d=(uint16_t)%s;if(!d){%s}uint32_t q=n/d;if(q>>16){%s}c->r[0]=(c->r[0]&~0xFFFFull)|(uint16_t)q;c->r[2]=(c->r[2]&~0xFFFFull)|(uint16_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
        } else {
            if (sg) b = fmt("{int16_t n=(int16_t)c->r[0];int8_t d=(int8_t)%s;if(!d){%s}int16_t q=n/d;if(q!=(int8_t)q){%s}int16_t r_=n%%d;c->r[0]=(c->r[0]&~0xFFFFull)|(uint8_t)q|((uint64_t)(uint8_t)r_<<8);}", R(0).c_str(), dz.c_str(), dz.c_str());
            else b = fmt("{uint16_t n=(uint16_t)c->r[0];uint8_t d=(uint8_t)%s;if(!d){%s}uint16_t q=n/d;if(q>>8){%s}uint16_t r_=n%%d;c->r[0]=(c->r[0]&~0xFFFFull)|(uint8_t)q|((uint64_t)(uint8_t)r_<<8);}", R(0).c_str(), dz.c_str(), dz.c_str());
        }
        break;
    }
    case ZYDIS_MNEMONIC_XADD:
        if (mk == 0 && i.o[0].size >= 32) {
            const char* t = i.o[0].size == 32 ? "uint32_t" : "uint64_t";
            b = fmt("{fb=%s;fa=__atomic_fetch_add((%s*)(uintptr_t)ea,(%s)fb,__ATOMIC_SEQ_CST);fr=(fa+fb)&%s;fk=KF64(K64F_ADD,%d);%s}",
                    R(1).c_str(), t, t, hx(msk).c_str(), s0, W(1, "fa").c_str());
        } else {
            b = fmt("{fa=%s;fb=%s;fr=(fa+fb)&%s;fk=KF64(K64F_ADD,%d);%s%s}", R(0).c_str(), R(1).c_str(), hx(msk).c_str(), s0,
                    W(1, "fa").c_str(), W(0, "fr").c_str());
        }
        break;
    case ZYDIS_MNEMONIC_CMPXCHG: {
        int bb = i.o[0].size;
        if (mk == 0 && bb >= 16) {
            const char* t = bb == 16 ? "uint16_t" : bb == 32 ? "uint32_t" : "uint64_t";
            std::string acc = bb == 16 ? "(uint16_t)c->r[0]" : bb == 32 ? "(uint32_t)c->r[0]" : "c->r[0]";
            std::string set = bb == 16 ? "c->r[0]=(c->r[0]&~0xFFFFull)|e_;" : bb == 32 ? "c->r[0]=(uint32_t)e_;" : "c->r[0]=e_;";
            b = fmt("{%s e_=%s;int ok_=__atomic_compare_exchange_n((%s*)(uintptr_t)ea,&e_,(%s)(%s),0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);fa=%s;fb=e_;fr=(fa-fb)&%s;fk=KF64(K64F_SUB,%d);if(!ok_){%s}}",
                    t, acc.c_str(), t, t, R(1).c_str(), acc.c_str(), hx(msk).c_str(), s0, set.c_str());
        } else {
            std::string acc = s0 == 0 ? "(uint8_t)c->r[0]" : s0 == 1 ? "(uint16_t)c->r[0]" : s0 == 2 ? "(uint32_t)c->r[0]" : "c->r[0]";
            ZydisRegister accr = s0 == 0 ? ZYDIS_REGISTER_AL : s0 == 1 ? ZYDIS_REGISTER_AX : s0 == 2 ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_RAX;
            b = fmt("{uint64_t d_=%s;fa=%s;fb=d_;fr=(fa-fb)&%s;fk=KF64(K64F_SUB,%d);if(fr==0){%s}else{%s}}", R(0).c_str(), acc.c_str(),
                    hx(msk).c_str(), s0, W(0, R(1)).c_str(), reg_wr(accr, "d_").c_str());
        }
        break;
    }
    case ZYDIS_MNEMONIC_CMPXCHG16B:
        b = "{unsigned __int128 e_=((unsigned __int128)c->r[2]<<64)|c->r[0];unsigned __int128 n_=((unsigned __int128)c->r[1]<<64)|c->r[3];"
            "int ok_=__atomic_compare_exchange_n((unsigned __int128*)(uintptr_t)ea,&e_,n_,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);"
            "fx=k64eflags(fk,fa,fb,fr,fx)&~(uint64_t)KFL_ZF;if(ok_)fx|=KFL_ZF;else{c->r[0]=(uint64_t)e_;c->r[2]=(uint64_t)(e_>>64);}fk=KF64(K64F_EAGER,3);}";
        break;
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
        int bb = i.o[0].size;
        std::string bit = R(1);
        if (mk == 0 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER)   // a register bit offset can reach past the operand
            pre += fmt("ea+=(uint64_t)(((int64_t)%s(%s)>>%d)*%d);", bb == 64 ? "" : bb == 32 ? "(int32_t)" : "(int16_t)", bit.c_str(),
                       bb == 64 ? 6 : bb == 32 ? 5 : 4, bb / 8);
        b = fmt("{uint64_t v_=%s;uint32_t n=(uint32_t)(%s)&%d;uint64_t ef=k64eflags(fk,fa,fb,fr,fx);fx=(ef&~(uint64_t)KFL_CF)|((v_>>n)&1);fk=KF64(K64F_EAGER,3);",
                R(0).c_str(), bit.c_str(), bb - 1);
        if (m == ZYDIS_MNEMONIC_BTS) b += W(0, "v_|(1ull<<n)");
        if (m == ZYDIS_MNEMONIC_BTR) b += W(0, "v_&~(1ull<<n)");
        if (m == ZYDIS_MNEMONIC_BTC) b += W(0, "v_^(1ull<<n)");
        b += "}";
        break;
    }
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: {
        int bb = i.o[0].size;
        std::string r = m == ZYDIS_MNEMONIC_BSF ? "__builtin_ctzll(v_)" : fmt("63-__builtin_clzll(v_)");
        b = fmt("{uint64_t v_=%s&%s;uint64_t ef=k64eflags(fk,fa,fb,fr,fx);if(!v_){ef|=KFL_ZF;}else{ef&=~(uint64_t)KFL_ZF;%s}fx=ef;fk=KF64(K64F_EAGER,3);}",
                R(1).c_str(), hx(mask_of(bb)).c_str(), W(0, r).c_str());
        break;
    }
    // BMI1 / BMI2 (PS5 games are built for Zen 2, which has them). Flags as Intel documents each.
    case ZYDIS_MNEMONIC_ANDN: case ZYDIS_MNEMONIC_BEXTR: case ZYDIS_MNEMONIC_BZHI:
    case ZYDIS_MNEMONIC_BLSI: case ZYDIS_MNEMONIC_BLSR: case ZYDIS_MNEMONIC_BLSMSK: {
        int bb = i.o[0].size;
        std::string mk_ = hx(mask_of(bb)), top = hx(1ull << (bb - 1));
        std::string a = "(" + R(1) + "&" + mk_ + ")";
        std::string r, cf;
        if (m == ZYDIS_MNEMONIC_ANDN) { r = "(~" + a + "&" + R(2) + ")&" + mk_; cf = "0"; }
        else if (m == ZYDIS_MNEMONIC_BEXTR)
            r = fmt("({uint32_t s_=(uint32_t)%s&255,l_=((uint32_t)%s>>8)&255;uint64_t v_=s_<%d?%s>>s_:0;l_<64?v_&((1ull<<l_)-1):v_;})&%s",
                    R(2).c_str(), R(2).c_str(), bb, a.c_str(), mk_.c_str()), cf = "0";
        else if (m == ZYDIS_MNEMONIC_BZHI)
            r = fmt("({uint32_t n_=(uint32_t)%s&255;n_<%d?%s&((1ull<<n_)-1):%s;})", R(2).c_str(), bb, a.c_str(), a.c_str()),
            cf = fmt("(((uint32_t)%s&255)>%d)", R(2).c_str(), bb - 1);
        else if (m == ZYDIS_MNEMONIC_BLSI) r = "(" + a + "&(0-" + a + "))&" + mk_, cf = "(" + a + "!=0)";
        else if (m == ZYDIS_MNEMONIC_BLSR) r = "(" + a + "&(" + a + "-1))&" + mk_, cf = "(" + a + "==0)";
        else r = "(" + a + "^(" + a + "-1))&" + mk_, cf = "(" + a + "==0)";
        b = fmt("{uint64_t r_=%s;fx=(r_==0?KFL_ZF:0)|((r_&%s)?KFL_SF:0)|(%s?KFL_CF:0);fk=KF64(K64F_EAGER,3);%s}", r.c_str(), top.c_str(),
                cf.c_str(), W(0, "r_").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_RORX: {
        int bb = i.o[0].size;
        unsigned n = (unsigned)i.o[2].imm.value.u & (bb - 1);
        std::string a = "(" + R(1) + "&" + hx(mask_of(bb)) + ")";
        b = n ? W(0, fmt("((%s>>%u)|(%s<<%u))&%s", a.c_str(), n, a.c_str(), bb - n, hx(mask_of(bb)).c_str())) : W(0, a);
        break;
    }
    case ZYDIS_MNEMONIC_MULX: {   // hi:lo = rdx * src, no flags; the low half first, so hi wins when they're the same register
        if (i.o[0].size == 64)
            b = fmt("{unsigned __int128 q_=(unsigned __int128)c->r[2]*(uint64_t)%s;%s%s}", R(2).c_str(), W(1, "(uint64_t)q_").c_str(),
                    W(0, "(uint64_t)(q_>>64)").c_str());
        else
            b = fmt("{uint64_t q_=(uint64_t)(uint32_t)c->r[2]*(uint32_t)%s;%s%s}", R(2).c_str(), W(1, "(uint32_t)q_").c_str(),
                    W(0, "(q_>>32)").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_MOVBE: {
        int bb = i.o[0].size;
        std::string v = bb == 64 ? "__builtin_bswap64(" + R(1) + ")" : bb == 32 ? "__builtin_bswap32((uint32_t)" + R(1) + ")"
                                                                             : "__builtin_bswap16((uint16_t)" + R(1) + ")";
        b = W(0, v);
        break;
    }
    case ZYDIS_MNEMONIC_ADCX: case ZYDIS_MNEMONIC_ADOX: {   // add with carry through CF (ADCX) or OF (ADOX) only
        int bb = i.o[0].size;
        uint32_t bit = m == ZYDIS_MNEMONIC_ADCX ? 0x001u : 0x800u;
        std::string mk_ = hx(mask_of(bb));
        b = fmt("{uint64_t ef_=k64eflags(fk,fa,fb,fr,fx);uint64_t a_=%s&%s,s_=%s&%s,ci_=(ef_&%uu)?1:0;uint64_t r_=(a_+s_+ci_)&%s;"
                "int co_=%s;fx=(ef_&~(uint64_t)%uu)|(co_?%uu:0);fk=KF64(K64F_EAGER,3);%s}",
                R(0).c_str(), mk_.c_str(), R(1).c_str(), mk_.c_str(), bit, mk_.c_str(),
                bb == 64 ? "r_<a_||(ci_&&r_==a_)" : fmt("((a_+s_+ci_)>>%d)!=0", bb).c_str(), bit, bit, W(0, "r_").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_TZCNT: case ZYDIS_MNEMONIC_LZCNT: case ZYDIS_MNEMONIC_POPCNT: {
        int bb = i.o[0].size;
        std::string v = R(1) + "&" + hx(mask_of(bb));
        std::string r = m == ZYDIS_MNEMONIC_POPCNT ? "(uint64_t)__builtin_popcountll(v_)"
                      : m == ZYDIS_MNEMONIC_TZCNT ? fmt("(v_?(uint64_t)__builtin_ctzll(v_):%d)", bb)
                                                  : fmt("(v_?(uint64_t)(__builtin_clzll(v_)-%d):%d)", 64 - bb, bb);
        std::string cf = m == ZYDIS_MNEMONIC_POPCNT ? "0" : "(v_==0)";
        b = fmt("{uint64_t v_=%s;uint64_t r_=%s;fx=(r_==0?KFL_ZF:0)|(%s?KFL_CF:0);fk=KF64(K64F_EAGER,3);%s}", v.c_str(), r.c_str(),
                cf.c_str(), W(0, "r_").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_MOVSQ:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD: case ZYDIS_MNEMONIC_STOSQ:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD: case ZYDIS_MNEMONIC_CMPSQ:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD: case ZYDIS_MNEMONIC_SCASQ:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: case ZYDIS_MNEMONIC_LODSQ: {
        std::string n = ZydisMnemonicGetString(m);
        char last = n.back();
        int sz = last == 'b' ? 1 : last == 'w' ? 2 : last == 'd' ? 4 : 8;
        int fsz = sz == 1 ? 0 : sz == 2 ? 1 : sz == 4 ? 2 : 3;
        bool rep = (i.d.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
        bool repz = (i.d.attributes & (ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REP)) != 0;
        std::string base = n.substr(0, 4);
        if (base == "movs") b = fmt("k64_rep_movs(c,%d,%d);", sz, rep);
        else if (base == "stos") b = fmt("k64_rep_stos(c,%d,%d);", sz, rep);
        else if (base == "lods") b = fmt("k64_lods(c,%d,%d);", sz, rep);
        else if (base == "cmps") b = fmt("if(!%d||c->r[1]){fr=k64_rep_cmps(c,%d,%d,%d,&fa,&fb);fk=KF64(K64F_SUB,%d);}", rep, sz, rep, repz, fsz);
        else b = fmt("if(!%d||c->r[1]){fr=k64_rep_scas(c,%d,%d,%d,&fa,&fb);fk=KF64(K64F_SUB,%d);}", rep, sz, rep, repz, fsz);
        break;
    }
    default:
        if (cc_of(m) >= 0) {
            std::string mn = ZydisMnemonicGetString(m);
            if (mn.rfind("set", 0) == 0) { b = W(0, fmt("(uint64_t)k64cond(%d,fk,fa,fb,fr,fx)", cc_of(m))); break; }
            if (mn.rfind("cmov", 0) == 0) {
                // a 32-bit cmov always clears the top half of the destination, even when it doesn't move
                std::string keep = i.o[0].size == 32 ? "else{" + W(0, R(0)) + "}" : "";
                b = fmt("if(k64cond(%d,fk,fa,fb,fr,fx)){%s}%s", cc_of(m), W(0, R(1)).c_str(), keep.c_str());
                break;
            }
        }
        b = unimpl();
        break;
    }
    return "{" + pre + b + "}";
}

std::string Func::emit(Recomp64Stats& st, const std::map<uint64_t, std::string>& hooks) {
    // first pass: bodies (they decide which labels exist)
    std::vector<std::pair<uint64_t, std::string>> body;
    std::string tail;
    for (size_t k = 0; k < vas_.size(); ++k) {
        bool term = false;
        Insn in;
        decode(p_.pe.ptr_va(vas_[k]), 15, vas_[k], in);    // decoded once before, so this succeeds
        std::string s = emit_insn(in, term, st);
        uint64_t next = vas_[k] + in.d.length;
        if (!term && (k + 1 == vas_.size() || vas_[k + 1] != next)) {
            // falls through to code that isn't next in address order (or belongs to another function)
            if (has(next) && !(next != start_ && p_.fstarts.count(next))) { labels_.insert(next); s += "goto " + lname(next) + ";"; }
            else if (p_.fstarts.count(next)) s += "{" + fname(next) + "(c);return;}";
            else s += "{k64_jump(c," + hx(next) + ");return;}";
        }
        body.push_back({vas_[k], s});
    }
    std::string out = "void " + fname(start_) + "(K64* c){uint64_t fa=0,fb=0,fr=0,fx=0;int fk=KF64(K64F_LOGIC,3);(void)fa;(void)fb;(void)fr;(void)fx;(void)fk;\n";
    if (vas_.front() != start_) out += "goto " + lname(start_) + ";\n", labels_.insert(start_);
    for (auto& [va, s] : body) {
        auto h = hooks.find(va);
        if (labels_.count(va) || h != hooks.end()) out += lname(va) + ":;\n";
        if (h != hooks.end()) out += h->second + "\n";
        out += s + "\n";
    }
    out += "}\n";
    labels_.clear();
    return out;
}

// ------------------------------------------------------------------ exception handling metadata
// Functions whose unwind information names an exception handler (they can be the frame execution carries on in after
// an exception), and the addresses execution carries on at: a __try's __except block (__C_specific_handler's scope
// table) and the code after a catch (__CxxFrameHandler4's metadata; with the older handler, the catch funclet returns
// that address with a lea, which discovery already follows).
struct EhInfo { std::set<uint64_t> frames; std::set<uint64_t> continuations; };

// FH4's compressed unsigned integers: the low bits of the first byte give the length
static bool fh4_unsigned(const Pe64Image& pe, uint64_t& at, uint32_t& v) {
    static const int neg[16] = {1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5};
    static const int shift[16] = {25, 18, 25, 11, 25, 18, 25, 4, 25, 18, 25, 11, 25, 18, 25, 0};
    const uint8_t* q = pe.ptr_va(at);
    if (!q) return false;
    int n = neg[*q & 15];
    const uint8_t* e = pe.ptr_va(at + n - 4);
    if (!e || !pe.ptr_va(at + n - 1)) return false;
    uint32_t raw;
    std::memcpy(&raw, e, 4);
    v = raw >> shift[*q & 15];
    at += n;
    return true;
}
static bool fh4_int(const Pe64Image& pe, uint64_t& at, int32_t& v) {
    const uint8_t* q = pe.ptr_va(at);
    if (!q || !pe.ptr_va(at + 3)) return false;
    std::memcpy(&v, q, 4);
    at += 4;
    return true;
}
// FuncInfo4 at [fi] for the function starting at [fstart]: its catch continuations. False if it doesn't parse as one.
static bool fh4_continuations(const Pe64Image& pe, const std::set<uint64_t>& pdata, uint64_t fi, uint64_t fstart,
                              std::vector<uint64_t>& out, bool& separated) {
    const uint64_t base = pe.image_base();
    const uint8_t* h = pe.ptr_va(fi);
    if (!h || (*h & 0x80)) return false;
    separated = *h & 2;
    uint64_t at = fi + 1;
    uint32_t u;
    int32_t try_map = 0, i;
    if ((*h & 4) && !fh4_unsigned(pe, at, u)) return false;                // BBT flags
    if ((*h & 8) && (!fh4_int(pe, at, i) || !pe.ptr_va(base + (uint32_t)i))) return false;   // unwind map
    if ((*h & 16) && (!fh4_int(pe, at, try_map) || !pe.ptr_va(base + (uint32_t)try_map))) return false;
    if (!(*h & 16)) return true;
    uint64_t t = base + (uint32_t)try_map;
    uint32_t ntry;
    if (!fh4_unsigned(pe, t, ntry) || ntry > 4096) return false;
    for (uint32_t k = 0; k < ntry; ++k) {
        uint32_t lo, hi, high;
        int32_t handlers;
        if (!fh4_unsigned(pe, t, lo) || !fh4_unsigned(pe, t, hi) || !fh4_unsigned(pe, t, high) || !fh4_int(pe, t, handlers)) return false;
        uint64_t q = base + (uint32_t)handlers;
        uint32_t nh;
        if (!fh4_unsigned(pe, q, nh) || nh > 256) return false;
        for (uint32_t j = 0; j < nh; ++j) {
            const uint8_t* hh = pe.ptr_va(q);
            if (!hh) return false;
            uint8_t f = *hh;
            q++;
            if ((f & 1) && !fh4_unsigned(pe, q, u)) return false;      // adjectives
            if ((f & 2) && !fh4_int(pe, q, i)) return false;           // type
            if ((f & 4) && !fh4_unsigned(pe, q, u)) return false;      // catch object
            int32_t funclet;
            if (!fh4_int(pe, q, funclet) || !pdata.count(base + (uint32_t)funclet)) return false;   // the catch funclet
            for (int c = 0; c < ((f >> 4) & 3); ++c) {
                uint64_t cont;
                if (f & 8) { if (!fh4_int(pe, q, i)) return false; cont = base + (uint32_t)i; }
                else { if (!fh4_unsigned(pe, q, u)) return false; cont = fstart + u; }
                if (!pe.is_code_va(cont)) return false;
                out.push_back(cont);
            }
        }
    }
    return true;
}
static EhInfo collect_eh(const Pe64Image& pe, Recomp64Stats& st) {
    EhInfo eh;
    const uint64_t base = pe.image_base();
    std::set<uint64_t> pdata;
    for (const auto& f : pe.functions()) pdata.insert(base + f.begin);
    // each function with a handler, grouped by handler: (function start, handler data)
    struct Fn { uint64_t start, end, data; };
    std::map<uint64_t, std::vector<Fn>> by_handler;
    for (const auto& f : pe.functions()) {
        const uint8_t* u = pe.ptr_va(base + (f.unwind & ~1u));
        if (!u) continue;
        uint8_t flags = u[0] >> 3, count = u[2];
        if (!(flags & 3) || (flags & 4)) continue;          // no handler, or a chained chunk
        uint64_t hp = base + (f.unwind & ~1u) + 4 + ((count + 1u) & ~1u) * 2;
        const uint8_t* q = pe.ptr_va(hp);
        if (!q) continue;
        uint32_t handler;
        std::memcpy(&handler, q, 4);
        eh.frames.insert(base + f.begin);
        by_handler[base + handler].push_back({base + f.begin, base + f.end, hp + 4});
    }
    // __C_specific_handler's scope table: a count, then {begin, end, handler, jump target} per scope, all inside the
    // function (other handlers' data, such as the stack cookie check's, doesn't hold together as one)
    auto scope_table = [&](const Fn& f, std::vector<uint64_t>* jumps) {
        const uint8_t* q = pe.ptr_va(f.data);
        if (!q) return false;
        uint32_t n;
        std::memcpy(&n, q, 4);
        if (n < 1 || n > 256) return false;
        for (uint32_t k = 0; k < n; ++k) {
            const uint8_t* e = pe.ptr_va(f.data + 4 + 16 * k);
            if (!e || !pe.ptr_va(f.data + 4 + 16 * k + 15)) return false;
            uint32_t v[4];
            std::memcpy(v, e, 16);
            if (!(f.start <= base + v[0] && base + v[0] < base + v[1] && base + v[1] <= f.end)) return false;
            if (v[3] && !(f.start <= base + v[3] && base + v[3] < f.end)) return false;
            if (v[3] && jumps) jumps->push_back(base + v[3]);
        }
        return true;
    };
    for (auto& [handler, fns] : by_handler) {
        // what kind of handler: its first functions' data decides
        int fh4 = 0, scope = 0, n = 0;
        for (auto& f : fns) {
            if (n++ >= 8) break;
            const uint8_t* q = pe.ptr_va(f.data);
            if (!q) continue;
            uint32_t v;
            std::memcpy(&v, q, 4);
            std::vector<uint64_t> tmp;
            bool sep;
            if (scope_table(f, nullptr)) scope++;
            else if (pe.ptr_va(base + v) && !pe.is_code_va(base + v) && fh4_continuations(pe, pdata, base + v, f.start, tmp, sep)) fh4++;
        }
        int seen = std::min<int>(8, (int)fns.size());
        for (auto& f : fns) {
            const uint8_t* q = pe.ptr_va(f.data);
            if (!q) continue;
            uint32_t v;
            std::memcpy(&v, q, 4);
            uint64_t fstart = f.start;
            std::vector<uint64_t> jumps;
            if (scope * 2 > seen) {
                // a jump target is an __except block
                if (scope_table(f, &jumps)) for (uint64_t j : jumps) eh.continuations.insert(j);
            } else if (fh4 * 2 > seen) {
                std::vector<uint64_t> conts;
                bool sep = false;
                if (pe.ptr_va(base + v) && !pe.is_code_va(base + v) && fh4_continuations(pe, pdata, base + v, fstart, conts, sep) && !sep)
                    for (uint64_t c : conts) eh.continuations.insert(c);
            }
        }
    }
    st.eh_frames = eh.frames.size();
    st.eh_continuations = eh.continuations.size();
    return eh;
}

} // namespace

// ------------------------------------------------------------------ whole program

bool recompile64(const Pe64Image& pe, const Recomp64Options& opt, Recomp64Stats& st, std::string& err) {
    Program p(pe, opt.import_base);
    const uint64_t base = pe.image_base();
    const std::string pre = opt.module.empty() ? "k64_" : "k64_" + opt.module + "_";
    const std::string decls = pre + "decls.h";
    std::deque<uint64_t> todo;
    auto add = [&](uint64_t va) { if (p.code(va) && p.fstarts.insert(va).second) todo.push_back(va); };
    add(pe.entry_va());
    EhInfo eh;
    if (opt.eh) {
        eh = collect_eh(pe, st);
        for (uint64_t c : eh.continuations) add(c);
    }
    for (const auto& e : pe.exports())     // a DLL's exports are called from other modules and through GetProcAddress
        if (e.rva) add(base + e.rva);
    for (const auto& f : pe.functions())
        if (!f.parent) add(base + f.begin);
    // function pointers in data (vtables, callbacks): aligned qwords pointing at a known function start, or at
    // code that starts after padding (leaf functions have no .pdata entry)
    std::set<uint64_t> pdata_starts;
    std::map<uint64_t, uint64_t> pdata_ranges;   // begin -> end of every .pdata entry (chunks too)
    for (const auto& f : pe.functions()) {
        if (!f.parent) pdata_starts.insert(base + f.begin);
        pdata_ranges[base + f.begin] = base + f.end;
    }
    for (const auto& s : pe.sections()) {
        if (s.executable()) continue;
        uint64_t lo = base + s.rva, hi = lo + std::min(s.vsize, s.raw_size);
        for (uint64_t a = (lo + 7) & ~7ull; a + 8 <= hi; a += 8) {
            uint64_t v;
            std::memcpy(&v, pe.ptr_va(a), 8);
            if (v < p.text_lo || v >= p.text_hi || !p.code(v)) continue;
            if (pdata_starts.count(v)) { add(v); continue; }
            // functions without a .pdata entry are leaves (no stack frame); they sit between listed ones
            auto it = pdata_ranges.upper_bound(v);
            bool in_listed = it != pdata_ranges.begin() && v < std::prev(it)->second;
            if (in_listed) continue;
            // a PS5 module's relocated data holds many "base + small number" values that aren't code pointers; its
            // functions are all in .eh_frame except a few (DT_INIT, _start), so an unlisted one must follow int3 padding
            // (otherwise the code they point into, such as the eboot's DT_INIT, is cut into pieces and its flags lost)
            if (pe.ps5().is_ps5) {
                const uint8_t* prev = pe.ptr_va(v - 1);
                if (!prev || *prev != 0xCC) continue;
            }
            add(v);
        }
    }

    // discover every function body (call targets become functions too)
    std::map<uint64_t, std::unique_ptr<Func>> funcs;
    std::map<uint64_t, std::vector<uint64_t>> calls_of;   // selective: each function's direct calls
    uint64_t n = 0;
    while (!todo.empty()) {
        uint64_t va = todo.front();
        todo.pop_front();
        auto f = std::make_unique<Func>(p, va);
        std::vector<uint64_t> calls;
        f->discover(calls, st.bad_decodes);
        for (uint64_t t : calls) add(t);
        if (opt.selective) {
            // pointers to functions in the data it refers to (a lambda's invoker in a std::function-like table, a
            // vtable): built with it, as it may call them (a few qwords from each place, relocated)
            if (pe.ps5().is_ps5)
                for (uint64_t d : f->data_refs)
                    for (int k = 0; k < 8; ++k) {
                        const uint8_t* q = pe.ptr_va(d + 8 * k);
                        if (!q) break;
                        uint64_t v;
                        memcpy(&v, q, 8);
                        if (p.fstarts.count(v)) calls.push_back(v);
                    }
            calls_of[va] = calls;
        }
        funcs[va] = std::move(f);
        if (opt.progress && ++n % 2000 == 0) opt.progress("discovering", n, 0);
    }
    // a function discovered before a later one was found may have walked into it: rediscover those
    for (auto& [va, f] : funcs) {
        bool overlap = false;
        for (uint64_t a : f->insns()) if (a != va && p.fstarts.count(a)) { overlap = true; break; }
        if (overlap) {
            auto g = std::make_unique<Func>(p, va);
            std::vector<uint64_t> calls;
            uint64_t bad = 0;
            g->discover(calls, bad);
            f = std::move(g);
        }
    }

    mkdir(opt.out_dir.c_str(), 0755);
    // a file is only rewritten when its text changes (so a build recompiles only what changed)
    auto write_file = [&](const std::string& name, const std::string& text) -> bool {
        std::string path = opt.out_dir + "/" + name;
        if (FILE* i = std::fopen(path.c_str(), "rb")) {
            std::string old;
            char buf[65536];
            size_t got;
            while ((got = std::fread(buf, 1, sizeof buf, i)) > 0) old.append(buf, got);
            std::fclose(i);
            if (old == text) return true;
        }
        FILE* o = std::fopen(path.c_str(), "wb");
        if (!o) { err = "can't write " + name; return false; }
        bool ok = std::fwrite(text.data(), 1, text.size(), o) == text.size();
        ok = std::fclose(o) == 0 && ok;
        if (!ok) err = "can't write " + name + " (disk full?)";
        return ok;
    };
    // selective: the functions that get bodies (the chosen ones, then what they call, to only_depth calls deep)
    std::set<uint64_t> built;
    if (opt.selective) {
        std::vector<uint64_t> level;
        std::set<uint64_t> seeds(opt.only.begin(), opt.only.end());
        if (opt.siblings) {
            // a chosen function's siblings: the other functions in the same table of pointers (a vtable, callbacks),
            // the run of consecutive function pointers in data that holds it; they tend to be called soon after it
            std::vector<std::pair<uint64_t, uint64_t>> ptrs;   // (where, function), in address order
            for (const auto& sec : pe.sections()) {
                if (sec.executable()) continue;
                uint64_t lo = base + sec.rva, hi = lo + std::min(sec.vsize, sec.raw_size);
                for (uint64_t a = (lo + 7) & ~7ull; a + 8 <= hi; a += 8) {
                    uint64_t v;
                    std::memcpy(&v, pe.ptr_va(a), 8);
                    if (funcs.count(v)) ptrs.push_back({a, v});
                }
            }
            std::map<uint64_t, std::vector<size_t>> where;   // function -> its entries in ptrs
            for (size_t k = 0; k < ptrs.size(); ++k) where[ptrs[k].second].push_back(k);
            for (uint64_t f : opt.only) {
                auto it = where.find(f);
                if (it == where.end()) continue;
                for (size_t k : it->second) {
                    size_t lo = k, hi = k;
                    while (lo > 0 && k - lo < 64 && ptrs[lo - 1].first + 8 == ptrs[lo].first) --lo;
                    while (hi + 1 < ptrs.size() && hi - k < 64 && ptrs[hi].first + 8 == ptrs[hi + 1].first) ++hi;
                    for (size_t j = lo; j <= hi; ++j) seeds.insert(ptrs[j].second);
                }
            }
        }
        for (uint64_t va : seeds) if (funcs.count(va) && built.insert(va).second) level.push_back(va);
        for (int d = 0; d < opt.only_depth && !level.empty(); ++d) {
            std::vector<uint64_t> next;
            for (uint64_t va : level)
                for (uint64_t t : calls_of[va]) if (funcs.count(t) && built.insert(t).second) next.push_back(t);
            level.swap(next);
        }
        st.built = built.size();
    }
    // declarations
    {
        std::string h = "/* generated by PocketKiln: declarations of the recompiled functions */\n#include \"k64_rt.h\"\n";
        for (auto& [va, f] : funcs) h += "void " + fname(va) + "(K64* c);\n";
        if (opt.eh)
            h += "/* a resume point for Windows exceptions (k64_seh.cpp) */\n"
                 "typedef struct K64EhFrame { __attribute__((aligned(16))) unsigned char jb[512]; uint64_t rsp, resume; struct K64EhFrame* prev; } K64EhFrame;\n"
                 "int _setjmp(void* env) __attribute__((returns_twice));\n"
                 "void k64_eh_enter(K64* c, K64EhFrame* e);\nvoid k64_eh_leave(K64* c, K64EhFrame* e);\nvoid k64_eh_resume(K64* c, K64EhFrame* e);\n";
        h += opt.extra_decls;
        if (opt.selective) h += "void k64_not_built(K64* c, uint64_t va);\n";
        if (!write_file(decls, h)) return false;
    }
    // bodies
    std::string cur;
    uint64_t cur_insns = 0, done = 0;
    bool big = false;   // the file being written is one giant function's (below)
    auto flush = [&]() -> bool {
        if (cur.empty()) return true;
        char name[64];
        std::snprintf(name, sizeof name, "%s_%03llu.c", big ? "big" : "funcs", (unsigned long long)st.files);
        if (!write_file(pre + name, "#include \"" + decls + "\"\n" + cur)) return false;
        st.files++;
        cur.clear();
        cur_insns = 0;
        return true;
    };
    // A function far bigger than the rest (Mono's own compiler has two of 60,000 and more instructions) takes gigabytes
    // to optimise, more than a phone gives. It gets a file of its own, k64_..big_NNN.c, which is compiled without
    // optimising; there every block's address variable would have its own place on the stack, so they share one.
    constexpr size_t kBig = 40000;
    auto share_ea = [](std::string body) {
        const std::string decl = "uint64_t ea=", first = "uint64_t fa=0,";
        std::string out;
        out.reserve(body.size());
        size_t at = 0;
        for (size_t k; (k = body.find(decl, at)) != std::string::npos; at = k + 9) out.append(body, at, k - at);
        out.append(body, at, std::string::npos);
        if (size_t k = out.find(first); k != std::string::npos) out.insert(k, "uint64_t ea=0;(void)ea;");
        return out;
    };
    // selective: buckets by function order, each a fixed run of functions, so a file's set never shifts
    const uint64_t per_bucket = opt.selective ? (funcs.size() + opt.buckets - 1) / std::max<uint32_t>(opt.buckets, 1) : 0;
    uint64_t index = 0;
    for (auto& [va, f] : funcs) {
        if (f->insns().empty()) {   // nothing decodable there: something calls it, so it reports itself if reached
            cur += "void " + fname(va) + "(K64* c){k64_unimpl(c," + hx(va) + ",\"a function with no decodable code\");}\n";
            continue;
        }
        if (opt.selective) {
            if (index && index % per_bucket == 0 && !flush()) return false;
            ++index;
            if (!built.count(va)) {
                cur += "void " + fname(va) + "(K64* c){k64_not_built(c," + hx(va) + ");}\n";
                st.functions++;
                continue;
            }
        }
        const bool huge = !opt.selective && f->insns().size() >= kBig;
        if (huge) { if (!flush()) return false; big = true; }
        if (opt.eh && eh.frames.count(va)) {
            // the body under another name, and a function that sets the resume point around it
            std::string body = f->emit(st, opt.hooks);
            if (huge) body = share_ea(std::move(body));
            std::string name = fname(va), inner = "eb_" + name.substr(2);
            // (kept apart: inlined into the function that calls _setjmp, it would be compiled far worse)
            body.replace(0, 5 + name.size(), "static __attribute__((noinline)) void " + inner);
            cur += body;
            cur += "void " + name + "(K64* c){K64EhFrame e_;k64_eh_enter(c,&e_);if(_setjmp(e_.jb))k64_eh_resume(c,&e_);else " + inner +
                   "(c);k64_eh_leave(c,&e_);}\n";
        } else
        cur += huge ? share_ea(f->emit(st, opt.hooks)) : f->emit(st, opt.hooks);
        cur_insns += f->insns().size();
        st.instructions += f->insns().size();
        st.functions++;
        if (!opt.selective && (huge || cur_insns >= opt.insns_per_file) && !flush()) return false;
        big = false;
        if (opt.progress && ++done % 2000 == 0) opt.progress("writing", done, funcs.size());
    }
    if (!flush()) return false;
    // address -> function table, sorted for binary search
    {
        std::string sym = opt.module.empty() ? "k64_funcs" : "k64_funcs_" + opt.module;
        std::string nsym = opt.module.empty() ? "k64_nfuncs" : "k64_nfuncs_" + opt.module;
        std::string t = "#include \"" + decls + "\"\nconst struct { uint64_t va; K64Func fn; } " + sym + "[] = {\n";
        for (auto& [va, f] : funcs)
            if (!f->insns().empty()) t += "{" + hx(va) + "," + fname(va) + "},\n";
        t += "};\nconst uint64_t " + nsym + " = sizeof " + sym + " / sizeof *" + sym + ";\n";
        if (!write_file(pre + "table.c", t)) return false;
    }
    return true;
}

std::string recompile64_insn(const uint8_t* code, size_t len, uint64_t va, const std::string& name) {
    static Pe64Image empty;
    Program p(empty);
    Func f(p, va);
    Insn in;
    if (!decode(code, len, va, in)) return "";
    auto m = in.d.mnemonic;
    if (m == ZYDIS_MNEMONIC_CALL || m == ZYDIS_MNEMONIC_JMP || m == ZYDIS_MNEMONIC_RET || is_jcc(m) || is_loopish(m) || ends_flow(m))
        return "";
    Recomp64Stats st;
    bool term;
    std::string body = f.emit_insn(in, term, st);
    if (!st.unimplemented.empty()) return "";
    return "void " + name + "(K64* c){uint64_t fa=c->lfa,fb=c->lfb,fr=c->lfr,fx=c->lfx;int fk=c->lfk;\n" + body +
           "\nK64FSAVE();}\n";
}

} // namespace kiln
