// PocketKiln - x86 (i386) to C static recompiler
// SPDX-License-Identifier: MIT
#include "kiln/recomp.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kiln {
namespace {

struct Insn {
    ZydisDecodedInstruction d;
    ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT];
    uint32_t va;
};

std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

bool is_noreturn_import(const std::string& n) {
    static const char* names[] = {"ExitProcess", "ExitThread", "_exit", "exit", "abort", "TerminateProcess_noreturn",
                                  "_CxxThrowException", "FatalAppExitA", "RaiseException_noreturn"};
    for (auto* x : names)
        if (n == x) return true;
    return false;
}

int cc_of(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_CMOVO: return 0;
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_CMOVNO: return 1;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_FCMOVB: return 2;
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_FCMOVNB: return 3;
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_CMOVZ: case ZYDIS_MNEMONIC_FCMOVE: return 4;
    case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_CMOVNZ: case ZYDIS_MNEMONIC_FCMOVNE: return 5;
    case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_FCMOVBE: return 6;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_FCMOVNBE: return 7;
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_CMOVS: return 8;
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_CMOVNS: return 9;
    case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_FCMOVU: return 10;
    case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_FCMOVNU: return 11;
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_CMOVL: return 12;
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_CMOVNL: return 13;
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_CMOVLE: return 14;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return 15;
    default: return -1;
    }
}

bool is_jcc(ZydisMnemonic m) {
    return cc_of(m) >= 0 && (m == ZYDIS_MNEMONIC_JO || m == ZYDIS_MNEMONIC_JNO || m == ZYDIS_MNEMONIC_JB ||
                             m == ZYDIS_MNEMONIC_JNB || m == ZYDIS_MNEMONIC_JZ || m == ZYDIS_MNEMONIC_JNZ ||
                             m == ZYDIS_MNEMONIC_JBE || m == ZYDIS_MNEMONIC_JNBE || m == ZYDIS_MNEMONIC_JS ||
                             m == ZYDIS_MNEMONIC_JNS || m == ZYDIS_MNEMONIC_JP || m == ZYDIS_MNEMONIC_JNP ||
                             m == ZYDIS_MNEMONIC_JL || m == ZYDIS_MNEMONIC_JNL || m == ZYDIS_MNEMONIC_JLE ||
                             m == ZYDIS_MNEMONIC_JNLE);
}
bool is_loopish(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE || m == ZYDIS_MNEMONIC_LOOPNE ||
           m == ZYDIS_MNEMONIC_JECXZ || m == ZYDIS_MNEMONIC_JCXZ;
}

int szc(int bits) { return bits == 8 ? 0 : bits == 16 ? 1 : 2; }
const char* utype(int bits) { return bits == 8 ? "uint8_t" : bits == 16 ? "uint16_t" : "uint32_t"; }

// ------------------------------------------------------------------ flag liveness across calls
// Each recompiled function keeps the lazy flags in C locals. x86 code can read flags that a callee set
// (or that the caller set before a call), so a whole-program liveness analysis decides where the flags
// must go through KCpu: before calls whose target reads them, after calls whose result flags are read,
// and at returns whose flags some caller reads.
constexpr uint16_t KFL_ALL = 0x8D5; // CF PF AF ZF SF OF

struct FlagInfo {
    std::unordered_map<uint32_t, uint16_t> live_entry; // flags a function reads before writing them
    std::unordered_map<uint32_t, uint16_t> ret_live;   // flags some caller reads after the function returns
    uint16_t entry(uint32_t f) const { auto it = live_entry.find(f); return it == live_entry.end() ? 0 : it->second; }
    uint16_t ret(uint32_t f) const { auto it = ret_live.find(f); return it == ret_live.end() ? 0 : it->second; }
};

enum : uint8_t { NK_NORM, NK_RET, NK_TERM, NK_CALLF, NK_CALLX, NK_JMPF, NK_JMPX, NK_JCC, NK_JTAB };
struct FNode {
    uint32_t va;
    uint16_t r, w;
    uint8_t kind;
    uint8_t ext;          // JCC/loop: 0 = target internal, 1 = tail call to function tgt, 2 = unknown jump
    uint32_t tgt;         // CALLF / JMPF / JCC-tail target
    int s0 = -1, s1 = -1; // successors (fallthrough / branch)
    std::vector<int> tab; // JTAB successors
    bool tab_unresolved = false;
};
struct FGraph {
    uint32_t start;
    int entry = -1;
    std::vector<FNode> n;
};

uint16_t flags_read(const ZydisDecodedInstruction& d) { return d.cpu_flags ? (uint16_t)(d.cpu_flags->tested & KFL_ALL) : 0; }
uint16_t flags_written(const ZydisDecodedInstruction& d) {
    if (!d.cpu_flags) return 0;
    const auto* f = d.cpu_flags;
    return (uint16_t)((f->modified | f->set_0 | f->set_1 | f->undefined) & KFL_ALL);
}

// live-in per node; live_out of CALL nodes in out_call (indexed like n)
void local_liveness(const FGraph& g, const FlagInfo& fi, std::vector<uint16_t>& in, std::vector<uint16_t>& call_out) {
    size_t N = g.n.size();
    in.assign(N, 0);
    call_out.assign(N, 0);
    uint16_t retl = fi.ret(g.start);
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t k = N; k-- > 0;) {
            const FNode& x = g.n[k];
            auto li = [&](int j) -> uint16_t { return j >= 0 ? in[(size_t)j] : 0; };
            uint16_t v = 0;
            switch (x.kind) {
            case NK_NORM: v = (uint16_t)(x.r | ((li(x.s0) | li(x.s1)) & ~x.w)); break;
            case NK_RET: v = retl; break;
            case NK_TERM: v = 0; break;
            case NK_CALLF: v = fi.entry(x.tgt); call_out[k] = li(x.s0); break;
            case NK_CALLX: v = KFL_ALL; call_out[k] = li(x.s0); break;
            case NK_JMPF: v = fi.entry(x.tgt); break;
            case NK_JMPX: v = KFL_ALL; break;
            case NK_JCC: {
                uint16_t br = x.ext == 0 ? li(x.s1) : x.ext == 1 ? fi.entry(x.tgt) : KFL_ALL;
                v = (uint16_t)(x.r | ((li(x.s0) | br) & ~x.w));
                break;
            }
            case NK_JTAB: {
                uint16_t o = x.tab_unresolved ? KFL_ALL : 0;
                for (int j : x.tab) o |= li(j);
                v = (uint16_t)(x.r | o);
                break;
            }
            }
            if (v != in[k]) { in[k] = v; changed = true; }
        }
    }
}

class FuncEmitter {
public:
    FuncEmitter(const PeImage& pe, const std::set<uint32_t>& fstarts,
                const std::unordered_map<uint32_t, std::vector<uint32_t>>& tables, RecompStats& st)
        : pe_(pe), fstarts_(fstarts), tables_(tables), st_(st) {}

    std::string emit(uint32_t start);
    std::string emit_snippet(const uint8_t* code, size_t len, uint32_t va, const std::string& name, int* ninsns);
    void set_flag_info(const FlagInfo* fi) { fi_ = fi; }
    void set_import_targets(const std::map<uint32_t, uint32_t>* t) { imports_ = t; }
    // a call or jump through an IAT slot of another game module: the function it resolves to (0 if none)
    uint32_t import_target(const Insn& i) const {
        if (!imports_ || i.o[0].type != ZYDIS_OPERAND_TYPE_MEMORY) return 0;
        const auto& mo = i.o[0].mem;
        if (mo.base != ZYDIS_REGISTER_NONE || mo.index != ZYDIS_REGISTER_NONE) return 0;
        if (mo.segment != ZYDIS_REGISTER_DS && mo.segment != ZYDIS_REGISTER_NONE) return 0;
        auto it = imports_->find((uint32_t)mo.disp.value);
        return it == imports_->end() ? 0 : it->second;
    }
    // catch-block continuations: "mov eax, imm32; ret" in a code section with imm32 pointing at code
    void find_continuations();
    // decodes the function body (insns_) and returns its control-flow graph for the flag analysis
    FGraph graph(uint32_t start);

private:
    void discover(uint32_t start, std::set<uint32_t>& bad);
    FGraph build_graph() const;
    std::string fsave_before_call(uint32_t target) const {
        return fi_ && fi_->entry(target) ? "KFSAVE();" : "";
    }
    const char* fload_after_call(uint32_t va) const { return call_out_.count(va) ? "KFLOAD();" : ""; }
    const FlagInfo* fi_ = nullptr;
    std::unordered_map<uint32_t, uint16_t> call_out_; // va of call -> flags live after it returns

    // operand helpers
    std::string reg_rd(ZydisRegister r);
    std::string reg_wr(ZydisRegister r, const std::string& v);
    std::string ea_expr(const ZydisDecodedOperand& o, bool with_seg = true);
    std::string rd(const Insn& i, int k);              // integer read, zero-extended uint32_t
    std::string wr(const Insn& i, int k, const std::string& v);
    int bits(const Insn& i, int k) { return i.o[k].size; }
    bool has_mem(const Insn& i, int vis_only = 1);
    int mem_index(const Insn& i);
    std::string fmem_rd(const Insn& i, int k, bool integer);
    int sti(ZydisRegister r) { return r - ZYDIS_REGISTER_ST0; }
    std::string st(int i) { return fmt("(*kst(c,%d))", i); }

    std::string emit_insn(const Insn& i, bool& terminates);
    std::string emit_x87(const Insn& i);
    std::string emit_vec(const Insn& i);
    std::string unimpl(const Insn& i);
    std::string goto_or_call(uint32_t target);

    const PeImage& pe_;
    const std::set<uint32_t>& fstarts_;
    const std::unordered_map<uint32_t, std::vector<uint32_t>>& tables_;
    RecompStats& st_;
    uint32_t start_ = 0;
    std::map<uint32_t, Insn> insns_;
    std::set<uint32_t> labels_;
    std::set<uint32_t> conts_;
    std::set<uint32_t> resume_;   // Delphi try/finally: the pushed addresses this function's "ret"s can jump to
    bool delphi_ = false;
    std::map<uint32_t, std::vector<uint32_t>> seh_landings_;   // "push scopetable" address -> its __except landings
    const std::map<uint32_t, uint32_t>* imports_ = nullptr;
};

void FuncEmitter::find_continuations() {
    conts_.clear();
    seh_landings_.clear();
    for (const auto& sec : pe_.sections()) {
        if (!sec.executable()) continue;
        const uint8_t* p = pe_.ptr_va(pe_.image_base() + sec.va);
        if (!p) continue;
        uint32_t n = std::min(sec.vsize, pe_.size_of_image() - sec.va);
        for (uint32_t k = 0; k + 6 <= n; ++k) {
            if (p[k] != 0xB8 || p[k + 5] != 0xC3) continue;
            uint32_t t;
            std::memcpy(&t, p + k + 1, 4);
            if (pe_.is_code_va(t)) conts_.insert(t);
        }
    }
    // Delphi: the except blocks of every exception frame ("push ebp; push handler; push fs:[reg]")
    if (image_is_delphi(pe_))
        for (const auto& sec : pe_.sections()) {
            if (!sec.executable()) continue;
            uint32_t base = pe_.image_base() + sec.va;
            const uint8_t* p = pe_.ptr_va(base);
            if (!p) continue;
            uint32_t n = std::min(sec.vsize, pe_.size_of_image() - sec.va);
            for (uint32_t k = 1; k + 8 <= n; ++k) {
                if (p[k] != 0x68 || p[k - 1] != 0x55 || p[k + 5] != 0x64) continue;
                uint32_t h;
                std::memcpy(&h, p + k + 1, 4);
                for (uint32_t t : delphi_handler(pe_, base + k, h).blocks) conts_.insert(t);
            }
        }
    // __except blocks (SEH3 / SEH4 scope tables, pushed by the function's prologue: "push scopetable" before
    // _except_handler3/4 or __SEH_prolog4): the handler address in each record with a filter is where execution
    // goes on after the filter accepts the exception. Visual C++'s own catch code (CallCatchBlock) runs every
    // catch block inside such an __except, so a "throw;" from a catch block lands on one.
    auto rd = [&](uint32_t va, uint32_t& v) {
        const uint8_t* q = pe_.ptr_va(va);
        if (!q || !pe_.ptr_va(va + 3)) return false;
        std::memcpy(&v, q, 4);
        return true;
    };
    auto scope_records = [&](uint32_t recs, uint32_t first_enclosing) {
        std::vector<uint32_t> found;
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t enc, filter, handler;
            if (!rd(recs + 12 * i, enc) || !rd(recs + 12 * i + 4, filter) || !rd(recs + 12 * i + 8, handler)) break;
            if (!(enc == first_enclosing || enc < i)) break;
            if (!pe_.is_code_va(handler)) break;
            if (filter && !pe_.is_code_va(filter) && filter != 1) break;
            if (filter) found.push_back(handler);
        }
        return found;
    };
    for (const auto& sec : pe_.sections()) {
        if (!sec.executable()) continue;
        const uint8_t* p = pe_.ptr_va(pe_.image_base() + sec.va);
        if (!p) continue;
        uint32_t n = std::min(sec.vsize, pe_.size_of_image() - sec.va);
        for (uint32_t k = 0; k + 5 <= n; ++k) {
            if (p[k] != 0x68) continue;
            uint32_t t;
            std::memcpy(&t, p + k + 1, 4);
            if (!pe_.ptr_va(t)) continue;   // (Microsoft's own DLLs keep these tables in .text)
            uint32_t gs, enc;
            // SEH4: 16 bytes of cookie offsets (GS -2 when there's no GS cookie), then {enclosing -2, filter, handler}
            std::vector<uint32_t> hs;
            if (rd(t, gs) && (gs == 0xFFFFFFFEu || (int32_t)gs < 0) && rd(t + 16, enc) && enc == 0xFFFFFFFEu)
                hs = scope_records(t + 16, 0xFFFFFFFEu);
            // SEH3: {enclosing -1, filter, handler} records straight away
            else if (rd(t, enc) && enc == 0xFFFFFFFFu)
                hs = scope_records(t, 0xFFFFFFFFu);
            for (uint32_t h : hs) conts_.insert(h);
            if (!hs.empty()) seh_landings_[pe_.image_base() + sec.va + k] = hs;
        }
    }
    // longjmp lands on the return address of a setjmp call the same way, so those are landing points too
    auto is_setjmp_iat = [&](uint32_t iat) {
        const PeImport* im = pe_.import_for_iat(iat);
        return im && (im->name == "_setjmp3" || im->name == "_setjmp" || im->name == "setjmp" || im->name == "_setjmpex");
    };
    std::set<uint32_t> thunks;
    for (int pass = 0; pass < 2; ++pass)
        for (const auto& sec : pe_.sections()) {
            if (!sec.executable()) continue;
            const uint32_t base = pe_.image_base() + sec.va;
            const uint8_t* p = pe_.ptr_va(base);
            if (!p) continue;
            uint32_t n = std::min(sec.vsize, pe_.size_of_image() - sec.va);
            for (uint32_t k = 0; k + 6 <= n; ++k) {
                uint32_t v;
                if (pass == 0) {   // jmp [iat] thunks
                    if (p[k] != 0xFF || p[k + 1] != 0x25) continue;
                    std::memcpy(&v, p + k + 2, 4);
                    if (is_setjmp_iat(v)) thunks.insert(base + k);
                } else if (p[k] == 0xFF && p[k + 1] == 0x15) {   // call [iat]
                    std::memcpy(&v, p + k + 2, 4);
                    if (is_setjmp_iat(v)) conts_.insert(base + k + 6);
                } else if (p[k] == 0xE8 && !thunks.empty()) {   // call thunk
                    std::memcpy(&v, p + k + 1, 4);
                    if (thunks.count(base + k + 5 + v)) conts_.insert(base + k + 5);
                }
            }
        }
}

std::string FuncEmitter::reg_rd(ZydisRegister r) {
    static const char* n32[] = {"c->eax", "c->ecx", "c->edx", "c->ebx", "c->esp", "c->ebp", "c->esi", "c->edi"};
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return n32[r - ZYDIS_REGISTER_EAX];
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) return fmt("(uint32_t)(uint16_t)%s", n32[r - ZYDIS_REGISTER_AX]);
    switch (r) {
    case ZYDIS_REGISTER_AL: return "(uint32_t)(uint8_t)c->eax";
    case ZYDIS_REGISTER_CL: return "(uint32_t)(uint8_t)c->ecx";
    case ZYDIS_REGISTER_DL: return "(uint32_t)(uint8_t)c->edx";
    case ZYDIS_REGISTER_BL: return "(uint32_t)(uint8_t)c->ebx";
    case ZYDIS_REGISTER_AH: return "(uint32_t)(uint8_t)(c->eax>>8)";
    case ZYDIS_REGISTER_CH: return "(uint32_t)(uint8_t)(c->ecx>>8)";
    case ZYDIS_REGISTER_DH: return "(uint32_t)(uint8_t)(c->edx>>8)";
    case ZYDIS_REGISTER_BH: return "(uint32_t)(uint8_t)(c->ebx>>8)";
    case ZYDIS_REGISTER_ES: case ZYDIS_REGISTER_DS: case ZYDIS_REGISTER_SS: return "0x23u";
    case ZYDIS_REGISTER_CS: return "0x1Bu";
    case ZYDIS_REGISTER_FS: return "0x3Bu";
    case ZYDIS_REGISTER_GS: return "0u";
    default: return "";
    }
}

std::string FuncEmitter::reg_wr(ZydisRegister r, const std::string& v) {
    static const char* n32[] = {"c->eax", "c->ecx", "c->edx", "c->ebx", "c->esp", "c->ebp", "c->esi", "c->edi"};
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return fmt("%s=(uint32_t)(%s);", n32[r - ZYDIS_REGISTER_EAX], v.c_str());
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) {
        const char* n = n32[r - ZYDIS_REGISTER_AX];
        return fmt("%s=(%s&0xFFFF0000u)|(uint16_t)(%s);", n, n, v.c_str());
    }
    const char* low = nullptr;
    const char* high = nullptr;
    switch (r) {
    case ZYDIS_REGISTER_AL: low = "c->eax"; break;
    case ZYDIS_REGISTER_CL: low = "c->ecx"; break;
    case ZYDIS_REGISTER_DL: low = "c->edx"; break;
    case ZYDIS_REGISTER_BL: low = "c->ebx"; break;
    case ZYDIS_REGISTER_AH: high = "c->eax"; break;
    case ZYDIS_REGISTER_CH: high = "c->ecx"; break;
    case ZYDIS_REGISTER_DH: high = "c->edx"; break;
    case ZYDIS_REGISTER_BH: high = "c->ebx"; break;
    default: return "/*segment write ignored*/;";
    }
    if (low) return fmt("%s=(%s&0xFFFFFF00u)|(uint8_t)(%s);", low, low, v.c_str());
    return fmt("%s=(%s&0xFFFF00FFu)|((uint32_t)(uint8_t)(%s)<<8);", high, high, v.c_str());
}

std::string FuncEmitter::ea_expr(const ZydisDecodedOperand& o, bool with_seg) {
    std::string e;
    auto add = [&](const std::string& s) {
        if (!e.empty()) e += "+";
        e += s;
    };
    if (with_seg && o.mem.segment == ZYDIS_REGISTER_FS) add("c->fs_base");
    if (o.mem.base != ZYDIS_REGISTER_NONE && o.mem.base != ZYDIS_REGISTER_EIP) add(reg_rd(o.mem.base));
    if (o.mem.index != ZYDIS_REGISTER_NONE) {
        if (o.mem.scale > 1) add(fmt("%s*%uu", reg_rd(o.mem.index).c_str(), o.mem.scale));
        else add(reg_rd(o.mem.index));
    }
    if (o.mem.disp.has_displacement || e.empty()) add(fmt("0x%08Xu", (uint32_t)o.mem.disp.value));
    return "(uint32_t)(" + e + ")";
}

bool FuncEmitter::has_mem(const Insn& i, int) {
    for (int k = 0; k < i.d.operand_count_visible; ++k)
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_MEMORY) return true;
    return false;
}
int FuncEmitter::mem_index(const Insn& i) {
    for (int k = 0; k < i.d.operand_count_visible; ++k)
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_MEMORY) return k;
    return -1;
}

std::string FuncEmitter::rd(const Insn& i, int k) {
    const auto& o = i.o[k];
    switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return reg_rd(o.reg.value);
    case ZYDIS_OPERAND_TYPE_MEMORY:
        if (o.size == 8) return "(uint32_t)rd8(ea)";
        if (o.size == 16) return "(uint32_t)rd16(ea)";
        return "rd32(ea)";
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
        uint32_t v = (uint32_t)o.imm.value.u;
        int b = i.d.operand_width ? i.d.operand_width : o.size;
        if (b == 8) v &= 0xFF;
        else if (b == 16) v &= 0xFFFF;
        return fmt("0x%Xu", v);
    }
    default: return "0u";
    }
}

std::string FuncEmitter::wr(const Insn& i, int k, const std::string& v) {
    const auto& o = i.o[k];
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) return reg_wr(o.reg.value, v);
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (o.size == 8) return fmt("wr8(ea,(uint8_t)(%s));", v.c_str());
        if (o.size == 16) return fmt("wr16(ea,(uint16_t)(%s));", v.c_str());
        return fmt("wr32(ea,(uint32_t)(%s));", v.c_str());
    }
    return "/*bad write*/;";
}

std::string FuncEmitter::fmem_rd(const Insn& i, int k, bool integer) {
    int b = i.o[k].size;
    if (integer) {
        if (b == 16) return "(double)(int16_t)rd16(ea)";
        if (b == 32) return "(double)(int32_t)rd32(ea)";
        return "(double)(int64_t)rd64(ea)";
    }
    if (b == 32) return "(double)rdf32(ea)";
    if (b == 64) return "rdf64(ea)";
    return "kiln_ld80(ea)";
}

std::string FuncEmitter::unimpl(const Insn& i) {
    std::string m = ZydisMnemonicGetString(i.d.mnemonic);
    st_.unimplemented[m]++;
    return fmt("kiln_unimpl(c,0x%08Xu,\"%s\");", i.va, m.c_str());
}

std::string FuncEmitter::goto_or_call(uint32_t t) {
    if (insns_.count(t)) {
        labels_.insert(t);
        return fmt("goto L_%08X;", t);
    }
    if (fstarts_.count(t)) return fmt("{%sf_%08X(c);return;}", fsave_before_call(t).c_str(), t);
    return fmt("{%skiln_jump(c,0x%08Xu);return;}", fi_ ? "KFSAVE();" : "", t);
}

// ------------------------------------------------------------------ x87
std::string FuncEmitter::emit_x87(const Insn& i) {
    const auto m = i.d.mnemonic;
    const int nv = i.d.operand_count_visible;
    const int mk = mem_index(i);
    auto reg = [&](int k) { return sti(i.o[k].reg.value); };
    std::string s;

    // arithmetic family
    struct Ar { ZydisMnemonic m; const char* op; bool rev; bool pop; bool integer; };
    static const Ar ars[] = {
        {ZYDIS_MNEMONIC_FADD, "+", false, false, false}, {ZYDIS_MNEMONIC_FADDP, "+", false, true, false},
        {ZYDIS_MNEMONIC_FIADD, "+", false, false, true}, {ZYDIS_MNEMONIC_FSUB, "-", false, false, false},
        {ZYDIS_MNEMONIC_FSUBP, "-", false, true, false}, {ZYDIS_MNEMONIC_FISUB, "-", false, false, true},
        {ZYDIS_MNEMONIC_FSUBR, "-", true, false, false}, {ZYDIS_MNEMONIC_FSUBRP, "-", true, true, false},
        {ZYDIS_MNEMONIC_FISUBR, "-", true, false, true}, {ZYDIS_MNEMONIC_FMUL, "*", false, false, false},
        {ZYDIS_MNEMONIC_FMULP, "*", false, true, false}, {ZYDIS_MNEMONIC_FIMUL, "*", false, false, true},
        {ZYDIS_MNEMONIC_FDIV, "/", false, false, false}, {ZYDIS_MNEMONIC_FDIVP, "/", false, true, false},
        {ZYDIS_MNEMONIC_FIDIV, "/", false, false, true}, {ZYDIS_MNEMONIC_FDIVR, "/", true, false, false},
        {ZYDIS_MNEMONIC_FDIVRP, "/", true, true, false}, {ZYDIS_MNEMONIC_FIDIVR, "/", true, false, true},
    };
    for (const auto& a : ars) {
        if (a.m != m) continue;
        // kpc() applies the x87 precision control (Direct3D 9 runs the FPU in single precision)
        if (mk >= 0) {
            std::string v = fmem_rd(i, mk, a.integer);
            if (a.rev) s = fmt("%s=kpc(c,%s%s%s);", st(0).c_str(), v.c_str(), a.op, st(0).c_str());
            else s = fmt("%s=kpc(c,%s%s%s);", st(0).c_str(), st(0).c_str(), a.op, v.c_str());
        } else {
            int d = nv >= 2 ? reg(0) : 1, src = nv >= 2 ? reg(1) : 0;
            if (a.rev) s = fmt("%s=kpc(c,%s%s%s);", st(d).c_str(), st(src).c_str(), a.op, st(d).c_str());
            else s = fmt("%s=kpc(c,%s%s%s);", st(d).c_str(), st(d).c_str(), a.op, st(src).c_str());
        }
        if (a.pop) s += "kfpop(c);";
        return s;
    }

    switch (m) {
    case ZYDIS_MNEMONIC_FLD:
        if (mk >= 0) return fmt("kfpush(c,%s);", fmem_rd(i, mk, false).c_str());
        return fmt("{double v=%s;kfpush(c,v);}", st(reg(0)).c_str());
    case ZYDIS_MNEMONIC_FILD:
        // Delphi copies memory with fild/fistp qword: all 64 bits are kept (a double holds 53)
        if (delphi_ && i.o[mk].size == 64) return "kfild64(c,(int64_t)rd64(ea));";
        return fmt("kfpush(c,%s);", fmem_rd(i, mk, true).c_str());
    case ZYDIS_MNEMONIC_FST:
    case ZYDIS_MNEMONIC_FSTP: {
        if (mk >= 0) {
            int b = i.o[mk].size;
            if (b == 32) s = fmt("wrf32(ea,(float)%s);", st(0).c_str());
            else if (b == 64) s = fmt("wrf64(ea,%s);", st(0).c_str());
            else s = fmt("kiln_st80(ea,%s);", st(0).c_str());
        } else {
            s = fmt("%s=%s;", st(reg(0)).c_str(), st(0).c_str());
        }
        if (m == ZYDIS_MNEMONIC_FSTP) s += "kfpop(c);";
        return s;
    }
    case ZYDIS_MNEMONIC_FIST:
    case ZYDIS_MNEMONIC_FISTP:
    case ZYDIS_MNEMONIC_FISTTP: {
        int b = i.o[mk].size;
        std::string v = st(0);
        if (m == ZYDIS_MNEMONIC_FISTTP) {
            if (b == 16) s = fmt("wr16(ea,(uint16_t)(int16_t)trunc(%s));", v.c_str());
            else if (b == 32) s = fmt("wr32(ea,(uint32_t)(int32_t)trunc(%s));", v.c_str());
            else s = fmt("wr64(ea,(uint64_t)(int64_t)trunc(%s));", v.c_str());
        } else {
            if (b == 16) s = fmt("wr16(ea,(uint16_t)kfist16(c,%s));", v.c_str());
            else if (b == 32) s = fmt("wr32(ea,(uint32_t)kfist32(c,%s));", v.c_str());
            else if (delphi_) s = "wr64(ea,(uint64_t)kfistq(c));";
            else s = fmt("wr64(ea,(uint64_t)kfist64(c,%s));", v.c_str());
        }
        if (m != ZYDIS_MNEMONIC_FIST) s += "kfpop(c);";
        return s;
    }
    case ZYDIS_MNEMONIC_FBSTP: return "kfbstp(c,ea);";
    case ZYDIS_MNEMONIC_FLDZ: return "kfpush(c,0.0);";
    case ZYDIS_MNEMONIC_FLD1: return "kfpush(c,1.0);";
    case ZYDIS_MNEMONIC_FLDPI: return "kfpush(c,3.14159265358979323846);";
    case ZYDIS_MNEMONIC_FLDL2E: return "kfpush(c,1.44269504088896340736);";
    case ZYDIS_MNEMONIC_FLDL2T: return "kfpush(c,3.32192809488736234787);";
    case ZYDIS_MNEMONIC_FLDLG2: return "kfpush(c,0.30102999566398119521);";
    case ZYDIS_MNEMONIC_FLDLN2: return "kfpush(c,0.69314718055994530942);";
    case ZYDIS_MNEMONIC_FCHS: return fmt("%s=-%s;", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FABS: return fmt("%s=fabs(%s);", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FSQRT: return fmt("%s=kpc(c,sqrt(%s));", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FSIN: return fmt("%s=sin(%s);c->fsw&=~0x400;", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FCOS: return fmt("%s=cos(%s);c->fsw&=~0x400;", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FSINCOS: return fmt("{double v=%s;%s=sin(v);kfpush(c,cos(v));c->fsw&=~0x400;}", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FPTAN: return fmt("%s=tan(%s);kfpush(c,1.0);c->fsw&=~0x400;", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FPATAN: return fmt("%s=atan2(%s,%s);kfpop(c);", st(1).c_str(), st(1).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FRNDINT: return fmt("%s=kfround(c,%s);", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_F2XM1: return fmt("%s=exp2(%s)-1.0;", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FSCALE: return fmt("%s=ldexp(%s,(int)trunc(%s));", st(0).c_str(), st(0).c_str(), st(1).c_str());
    case ZYDIS_MNEMONIC_FYL2X: return fmt("%s=%s*log2(%s);kfpop(c);", st(1).c_str(), st(1).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FYL2XP1: return fmt("%s=%s*log2(%s+1.0);kfpop(c);", st(1).c_str(), st(1).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FPREM: return fmt("%s=fmod(%s,%s);c->fsw&=~0x4700;", st(0).c_str(), st(0).c_str(), st(1).c_str());
    case ZYDIS_MNEMONIC_FPREM1: return fmt("%s=remainder(%s,%s);c->fsw&=~0x4700;", st(0).c_str(), st(0).c_str(), st(1).c_str());
    case ZYDIS_MNEMONIC_FXTRACT: return fmt("{double v=%s;int e;double mt=frexp(v,&e);%s=(double)(e-1);kfpush(c,mt*2.0);}", st(0).c_str(), st(0).c_str());
    case ZYDIS_MNEMONIC_FXCH: {
        int k = nv >= 1 ? reg(0) : 1;
        if (nv == 2) k = reg(1) == 0 ? reg(0) : reg(1);
        return fmt("{double v=%s;%s=%s;%s=v;}", st(0).c_str(), st(0).c_str(), st(k).c_str(), st(k).c_str());
    }
    case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP:
    case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: {
        bool integer = m == ZYDIS_MNEMONIC_FICOM || m == ZYDIS_MNEMONIC_FICOMP;
        std::string src;
        if (mk >= 0) src = fmem_rd(i, mk, integer);
        else if (nv >= 1) src = st(reg(nv - 1) == 0 && nv == 2 ? reg(0) : reg(nv - 1));
        else src = st(1);
        s = fmt("kfcc(c,%s,%s);", st(0).c_str(), src.c_str());
        if (m == ZYDIS_MNEMONIC_FCOMP || m == ZYDIS_MNEMONIC_FUCOMP || m == ZYDIS_MNEMONIC_FICOMP) s += "kfpop(c);";
        return s;
    }
    case ZYDIS_MNEMONIC_FCOMPP: case ZYDIS_MNEMONIC_FUCOMPP:
        return fmt("kfcc(c,%s,%s);kfpop(c);kfpop(c);", st(0).c_str(), st(1).c_str());
    case ZYDIS_MNEMONIC_FTST: return fmt("kfcc(c,%s,0.0);", st(0).c_str());
    case ZYDIS_MNEMONIC_FXAM: return "kfxam(c);";
    case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP: {
        int k = nv == 2 ? reg(1) : 1;
        s = fmt("fx=kfcomi(%s,%s);fk=KF(KF_EAGER,2);", st(0).c_str(), st(k).c_str());
        if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) s += "kfpop(c);";
        return s;
    }
    case ZYDIS_MNEMONIC_FCMOVB: case ZYDIS_MNEMONIC_FCMOVNB: case ZYDIS_MNEMONIC_FCMOVE: case ZYDIS_MNEMONIC_FCMOVNE:
    case ZYDIS_MNEMONIC_FCMOVBE: case ZYDIS_MNEMONIC_FCMOVNBE: case ZYDIS_MNEMONIC_FCMOVU: case ZYDIS_MNEMONIC_FCMOVNU:
        return fmt("if(kcond(%d,fk,fa,fb,fr,fx))%s=%s;", cc_of(m), st(0).c_str(), st(reg(1)).c_str());
    case ZYDIS_MNEMONIC_FNSTSW:
        if (mk >= 0) return "wr16(ea,kfnstsw(c));";
        return "c->eax=(c->eax&0xFFFF0000u)|kfnstsw(c);";
    case ZYDIS_MNEMONIC_FNSTCW: return "wr16(ea,c->fcw);";
    case ZYDIS_MNEMONIC_FLDCW: return "c->fcw=rd16(ea);";
    case ZYDIS_MNEMONIC_FNINIT: return "c->fcw=0x37F;c->fsw=0;c->top=0;c->ftag=0;";
    case ZYDIS_MNEMONIC_FNCLEX: return "c->fsw&=0x7F00;";
    case ZYDIS_MNEMONIC_FFREE: return fmt("c->ftag&=~(1u<<((c->top+%d)&7));", reg(0));
    case ZYDIS_MNEMONIC_FFREEP: return fmt("c->ftag&=~(1u<<((c->top+%d)&7));kfpop(c);", reg(0));
    case ZYDIS_MNEMONIC_FINCSTP: return "c->top=(c->top+1)&7;";
    case ZYDIS_MNEMONIC_FDECSTP: return "c->top=(c->top-1)&7;";
    case ZYDIS_MNEMONIC_FNOP: case ZYDIS_MNEMONIC_FWAIT: return ";";
    case ZYDIS_MNEMONIC_FNSTENV: return "kiln_fpu_op(c,ea,1);";
    case ZYDIS_MNEMONIC_FLDENV: return "kiln_fpu_op(c,ea,2);";
    case ZYDIS_MNEMONIC_FNSAVE: return "kiln_fpu_op(c,ea,3);";
    case ZYDIS_MNEMONIC_FRSTOR: return "kiln_fpu_op(c,ea,4);";
    default: return unimpl(i);
    }
}

// ------------------------------------------------------------------ MMX / SSE
// Vector ops are routed to the runtime with an op id; the common moves are inlined.
std::string FuncEmitter::emit_vec(const Insn& i) {
    const auto m = i.d.mnemonic;
    const int nv = i.d.operand_count_visible;
    auto is_xmm = [](const ZydisDecodedOperand& o) {
        return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_XMM0 && o.reg.value <= ZYDIS_REGISTER_XMM7;
    };
    auto is_mm = [](const ZydisDecodedOperand& o) {
        return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_MM0 && o.reg.value <= ZYDIS_REGISTER_MM7;
    };
    auto vidx = [&](const ZydisDecodedOperand& o) -> int {
        if (is_xmm(o)) return o.reg.value - ZYDIS_REGISTER_XMM0;
        if (is_mm(o)) return o.reg.value - ZYDIS_REGISTER_MM0;
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            ZydisRegister b = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, o.reg.value);
            if (b >= ZYDIS_REGISTER_EAX && b <= ZYDIS_REGISTER_EDI) return 100 + (b - ZYDIS_REGISTER_EAX);
        }
        return -1;
    };
    bool mmx = (nv >= 1 && is_mm(i.o[0])) || (nv >= 2 && is_mm(i.o[1]));
    int dst = nv >= 1 ? vidx(i.o[0]) : -1;
    int src = nv >= 2 ? vidx(i.o[1]) : -1;
    int mk = mem_index(i);
    uint32_t imm = 0;
    for (int k = 0; k < nv; ++k)
        if (i.o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) imm = (uint32_t)i.o[k].imm.value.u;

    if (m == ZYDIS_MNEMONIC_MOVDQ2Q && dst >= 0 && src >= 0) return fmt("c->mm[%d]=c->xmm[%d].q[0];", dst, src);
    if (m == ZYDIS_MNEMONIC_MOVQ2DQ && dst >= 0 && src >= 0) return fmt("c->xmm[%d].q[0]=c->mm[%d];c->xmm[%d].q[1]=0;", dst, src, dst);

    // MMX <-> SSE conversions (the source can be memory, so these may have no mm operand)
    {
        auto i32 = [](const std::string& x, bool trunc) {   // out of range or NaN: 80000000h, as the CPU gives
            return fmt("((%s)!=(%s)||(%s)>=2147483648.0||(%s)<-2147483648.0?(uint32_t)0x80000000u:(uint32_t)(int32_t)%s(%s))",
                       x.c_str(), x.c_str(), x.c_str(), x.c_str(), trunc ? "" : "nearbyint", x.c_str());
        };
        if ((m == ZYDIS_MNEMONIC_CVTPI2PS || m == ZYDIS_MNEMONIC_CVTPI2PD) && dst >= 0 && dst < 8) {
            std::string v = mk == 1 ? "rd64(ea)" : fmt("c->mm[%d]", src);
            if (m == ZYDIS_MNEMONIC_CVTPI2PS)
                return fmt("{uint64_t v_=%s;c->xmm[%d].f[0]=(float)(int32_t)v_;c->xmm[%d].f[1]=(float)(int32_t)(v_>>32);}", v.c_str(), dst, dst);
            return fmt("{uint64_t v_=%s;c->xmm[%d].fd[0]=(double)(int32_t)v_;c->xmm[%d].fd[1]=(double)(int32_t)(v_>>32);}", v.c_str(), dst, dst);
        }
        if ((m == ZYDIS_MNEMONIC_CVTPS2PI || m == ZYDIS_MNEMONIC_CVTTPS2PI || m == ZYDIS_MNEMONIC_CVTPD2PI ||
             m == ZYDIS_MNEMONIC_CVTTPD2PI) && dst >= 0 && dst < 8) {
            bool trunc = m == ZYDIS_MNEMONIC_CVTTPS2PI || m == ZYDIS_MNEMONIC_CVTTPD2PI;
            bool pd = m == ZYDIS_MNEMONIC_CVTPD2PI || m == ZYDIS_MNEMONIC_CVTTPD2PI;
            std::string a, b, pre;
            if (pd) {
                pre = mk == 1 ? "double a_,b_;{uint64_t q_=rd64(ea);memcpy(&a_,&q_,8);q_=rd64(ea+8);memcpy(&b_,&q_,8);}"
                              : fmt("double a_=c->xmm[%d].fd[0],b_=c->xmm[%d].fd[1];", src, src);
            } else {
                pre = mk == 1 ? "double a_,b_;{uint32_t d_=rd32(ea);float f_;memcpy(&f_,&d_,4);a_=f_;d_=rd32(ea+4);memcpy(&f_,&d_,4);b_=f_;}"
                              : fmt("double a_=c->xmm[%d].f[0],b_=c->xmm[%d].f[1];", src, src);
            }
            return "{" + pre + fmt("c->mm[%d]=(uint64_t)%s|((uint64_t)%s<<32);}", dst, i32("a_", trunc).c_str(), i32("b_", trunc).c_str());
        }
    }
    // Fast inline paths for the most common moves
    if (!mmx) {
        if ((m == ZYDIS_MNEMONIC_MOVAPS || m == ZYDIS_MNEMONIC_MOVUPS || m == ZYDIS_MNEMONIC_MOVDQA ||
             m == ZYDIS_MNEMONIC_MOVDQU || m == ZYDIS_MNEMONIC_MOVAPD || m == ZYDIS_MNEMONIC_MOVUPD ||
             m == ZYDIS_MNEMONIC_MOVNTDQ || m == ZYDIS_MNEMONIC_MOVNTPS || m == ZYDIS_MNEMONIC_MOVNTPD ||
             m == ZYDIS_MNEMONIC_LDDQU || m == ZYDIS_MNEMONIC_MOVNTDQA)) {
            if (mk == 1) return fmt("rd128(ea,&c->xmm[%d]);", dst);
            if (mk == 0) return fmt("wr128(ea,&c->xmm[%d]);", src);
            return fmt("c->xmm[%d]=c->xmm[%d];", dst, src);
        }
        if (m == ZYDIS_MNEMONIC_MOVSS) {
            if (mk == 1) return fmt("c->xmm[%d].q[0]=0;c->xmm[%d].q[1]=0;c->xmm[%d].d[0]=rd32(ea);", dst, dst, dst);
            if (mk == 0) return fmt("wr32(ea,c->xmm[%d].d[0]);", src);
            return fmt("c->xmm[%d].d[0]=c->xmm[%d].d[0];", dst, src);
        }
        if (m == ZYDIS_MNEMONIC_MOVSD) {
            if (mk == 1) return fmt("c->xmm[%d].q[1]=0;c->xmm[%d].q[0]=rd64(ea);", dst, dst);
            if (mk == 0) return fmt("wr64(ea,c->xmm[%d].q[0]);", src);
            return fmt("c->xmm[%d].q[0]=c->xmm[%d].q[0];", dst, src);
        }
        if (m == ZYDIS_MNEMONIC_MOVQ) {
            if (mk == 1) return fmt("c->xmm[%d].q[1]=0;c->xmm[%d].q[0]=rd64(ea);", dst, dst);
            if (mk == 0) return fmt("wr64(ea,c->xmm[%d].q[0]);", src);
            return fmt("c->xmm[%d].q[1]=0;c->xmm[%d].q[0]=c->xmm[%d].q[0];", dst, dst, src);
        }
        if (m == ZYDIS_MNEMONIC_MOVD) {
            if (dst >= 0 && dst < 8) { // xmm <- r/m32
                std::string v = mk == 1 ? "rd32(ea)" : reg_rd(i.o[1].reg.value);
                return fmt("c->xmm[%d].q[1]=0;c->xmm[%d].q[0]=%s;", dst, dst, v.c_str());
            }
            if (mk == 0) return fmt("wr32(ea,c->xmm[%d].d[0]);", src);
            return reg_wr(i.o[0].reg.value, fmt("c->xmm[%d].d[0]", src));
        }
        if (m == ZYDIS_MNEMONIC_MOVLPD || m == ZYDIS_MNEMONIC_MOVLPS) {
            if (mk == 0) return fmt("wr64(ea,c->xmm[%d].q[0]);", src);
            if (mk == 1) return fmt("c->xmm[%d].q[0]=rd64(ea);", dst);
        }
        if (m == ZYDIS_MNEMONIC_MOVHPD || m == ZYDIS_MNEMONIC_MOVHPS) {
            if (mk == 0) return fmt("wr64(ea,c->xmm[%d].q[1]);", src);
            if (mk == 1) return fmt("c->xmm[%d].q[1]=rd64(ea);", dst);
        }
        if (m == ZYDIS_MNEMONIC_XORPS || m == ZYDIS_MNEMONIC_PXOR || m == ZYDIS_MNEMONIC_XORPD) {
            if (mk < 0 && dst == src) return fmt("c->xmm[%d].q[0]=0;c->xmm[%d].q[1]=0;", dst, dst);
        }
    } else {
        if (m == ZYDIS_MNEMONIC_MOVQ) {
            if (mk == 1) return fmt("c->mm[%d]=rd64(ea);", dst);
            if (mk == 0) return fmt("wr64(ea,c->mm[%d]);", src);
            return fmt("c->mm[%d]=c->mm[%d];", dst, src);
        }
        if (m == ZYDIS_MNEMONIC_MOVD) {
            if (dst >= 0 && dst < 8) {
                std::string v = mk == 1 ? "rd32(ea)" : reg_rd(i.o[1].reg.value);
                return fmt("c->mm[%d]=(uint64_t)%s;", dst, v.c_str());
            }
            if (mk == 0) return fmt("wr32(ea,(uint32_t)c->mm[%d]);", src);
            return reg_wr(i.o[0].reg.value, fmt("(uint32_t)c->mm[%d]", src));
        }
        if (m == ZYDIS_MNEMONIC_MOVNTQ && mk == 0) return fmt("wr64(ea,c->mm[%d]);", src);
        if (m == ZYDIS_MNEMONIC_EMMS) return ";";
    }
    if (m == ZYDIS_MNEMONIC_EMMS || m == ZYDIS_MNEMONIC_FEMMS) return ";";
    if (m == ZYDIS_MNEMONIC_LDMXCSR) return "c->mxcsr=rd32(ea);";
    if (m == ZYDIS_MNEMONIC_STMXCSR) return "wr32(ea,c->mxcsr);";
    if (m == ZYDIS_MNEMONIC_PREFETCHNTA || m == ZYDIS_MNEMONIC_PREFETCHT0 || m == ZYDIS_MNEMONIC_PREFETCHT1 ||
        m == ZYDIS_MNEMONIC_PREFETCHT2 || m == ZYDIS_MNEMONIC_SFENCE || m == ZYDIS_MNEMONIC_LFENCE ||
        m == ZYDIS_MNEMONIC_MFENCE)
        return ";";

    // Everything else: runtime helper keyed by mnemonic id
    std::string name = ZydisMnemonicGetString(m);
    st_.unimplemented[std::string(mmx ? "mmx:" : "sse:") + name] += 0; // record presence (implemented in runtime)
    // flags-producing compares
    if (m == ZYDIS_MNEMONIC_COMISS || m == ZYDIS_MNEMONIC_UCOMISS || m == ZYDIS_MNEMONIC_COMISD || m == ZYDIS_MNEMONIC_UCOMISD) {
        bool dbl = m == ZYDIS_MNEMONIC_COMISD || m == ZYDIS_MNEMONIC_UCOMISD;
        std::string a = dbl ? fmt("c->xmm[%d].fd[0]", dst) : fmt("(double)c->xmm[%d].f[0]", dst);
        std::string b = mk == 1 ? (dbl ? "rdf64(ea)" : "(double)rdf32(ea)")
                                : (dbl ? fmt("c->xmm[%d].fd[0]", src) : fmt("(double)c->xmm[%d].f[0]", src));
        return fmt("fx=kfcomi(%s,%s);fk=KF(KF_EAGER,2);", a.c_str(), b.c_str());
    }
    // conversions producing a GPR
    if (dst >= 100) {
        // MMX sources (pextrw r32, mm / pmovmskb r32, mm) read the 64-bit mm registers, not xmm
        if (mmx) return fmt("kiln_mmx_op(c,0x%08Xu,%d,%d,%d,%s,%d,%uu);", i.va, (int)m, dst, src, mk >= 0 ? "ea" : "0", mk >= 0 ? 1 : 0, imm);
        return fmt("kiln_sse_op(c,0x%08Xu,%d,%d,%d,%s,%d,%uu);", i.va, (int)m, dst, src, mk >= 0 ? "ea" : "0", mk >= 0 ? 1 : 0, imm);
    }
    if (mmx) return fmt("kiln_mmx_op(c,0x%08Xu,%d,%d,%d,%s,%d,%uu);", i.va, (int)m, dst, src, mk >= 0 ? "ea" : "0", mk >= 0 ? 1 : 0, imm);
    return fmt("kiln_sse_op(c,0x%08Xu,%d,%d,%d,%s,%d,%uu);", i.va, (int)m, dst, src, mk >= 0 ? "ea" : "0", mk >= 0 ? 1 : 0, imm);
}

// ------------------------------------------------------------------ main instruction emitter
std::string FuncEmitter::emit_insn(const Insn& i, bool& term) {
    term = false;
    const auto m = i.d.mnemonic;
    const uint32_t next = i.va + i.d.length;
    const int nv = i.d.operand_count_visible;
    std::string pre;
    int mk = mem_index(i);
    if (mk >= 0 && m != ZYDIS_MNEMONIC_LEA && m != ZYDIS_MNEMONIC_POP) pre = "uint32_t ea=" + ea_expr(i.o[mk]) + ";";
    auto W = [&](int k, const std::string& v) { return wr(i, k, v); };
    auto R = [&](int k) { return rd(i, k); };
    const int s0 = nv >= 1 ? szc(i.o[0].size) : 2;
    const bool lock = (i.d.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    std::string b;

    // x87
    if (i.d.meta.isa_ext == ZYDIS_ISA_EXT_X87 || m == ZYDIS_MNEMONIC_FISTTP) return "{" + pre + emit_x87(i) + "}";
    // vector
    if (i.d.meta.isa_ext == ZYDIS_ISA_EXT_MMX || i.d.meta.isa_ext == ZYDIS_ISA_EXT_SSE ||
        i.d.meta.isa_ext == ZYDIS_ISA_EXT_SSE2 || i.d.meta.isa_ext == ZYDIS_ISA_EXT_SSE3 ||
        i.d.meta.isa_ext == ZYDIS_ISA_EXT_SSSE3 || i.d.meta.isa_ext == ZYDIS_ISA_EXT_SSE4 ||
        i.d.meta.isa_ext == ZYDIS_ISA_EXT_AMD3DNOW)
        if (i.d.meta.category != ZYDIS_CATEGORY_STRINGOP) return "{" + pre + emit_vec(i) + "}";

    // control flow -----------------------------------------------------
    if (is_jcc(m)) {
        ZyanU64 t;
        ZydisCalcAbsoluteAddress(&i.d, &i.o[0], i.va, &t);
        return fmt("if(kcond(%d,fk,fa,fb,fr,fx))%s", cc_of(m), goto_or_call((uint32_t)t).c_str());
    }
    if (is_loopish(m)) {
        ZyanU64 t;
        ZydisCalcAbsoluteAddress(&i.d, &i.o[0], i.va, &t);
        std::string g = goto_or_call((uint32_t)t);
        switch (m) {
        case ZYDIS_MNEMONIC_LOOP: return "if(--c->ecx)" + g;
        case ZYDIS_MNEMONIC_LOOPE: return "if(--c->ecx&&kcond(4,fk,fa,fb,fr,fx))" + g;
        case ZYDIS_MNEMONIC_LOOPNE: return "if(--c->ecx&&!kcond(4,fk,fa,fb,fr,fx))" + g;
        case ZYDIS_MNEMONIC_JCXZ: return "if(!(uint16_t)c->ecx)" + g;
        default: return "if(!c->ecx)" + g;
        }
    }
    if (m == ZYDIS_MNEMONIC_JMP) {
        term = true;
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            ZyanU64 t;
            ZydisCalcAbsoluteAddress(&i.d, &i.o[0], i.va, &t);
            uint32_t tg = (uint32_t)t;
            if (tg != start_ && fstarts_.count(tg)) return fmt("{%sf_%08X(c);return;}", fsave_before_call(tg).c_str(), tg);
            return goto_or_call(tg);
        }
        if (uint32_t tg = import_target(i)) return fmt("{%sf_%08X(c);return;}", fi_ ? "KFSAVE();" : "", tg);
        b = "{" + pre + "uint32_t t=" + R(0) + ";";
        auto it = tables_.find(i.va);
        if (it != tables_.end()) {
            b += "switch(t){";
            std::set<uint32_t> done;
            for (uint32_t tg : it->second) {
                if (!done.insert(tg).second) continue;
                if (insns_.count(tg)) { labels_.insert(tg); b += fmt("case 0x%08Xu:goto L_%08X;", tg, tg); }
            }
            b += "default:break;}";
        }
        b += fi_ ? "KFSAVE();kiln_jump(c,t);return;}" : "kiln_jump(c,t);return;}";
        return b;
    }
    if (m == ZYDIS_MNEMONIC_CALL) {
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            ZyanU64 t;
            ZydisCalcAbsoluteAddress(&i.d, &i.o[0], i.va, &t);
            uint32_t tg = (uint32_t)t;
            if (tg == next) return fmt("kpush(c,0x%08Xu);", next);
            if (fstarts_.count(tg)) return fmt("kpush(c,0x%08Xu);%sf_%08X(c);%s", next, fsave_before_call(tg).c_str(), tg, fload_after_call(i.va));
            return fmt("kpush(c,0x%08Xu);%skiln_call(c,0x%08Xu);%s", next, fi_ ? "KFSAVE();" : "", tg, fload_after_call(i.va));
        }
        if (uint32_t tg = import_target(i))
            return fmt("kpush(c,0x%08Xu);%sf_%08X(c);%s", next, fi_ ? "KFSAVE();" : "", tg, fload_after_call(i.va));
        return "{" + pre + "uint32_t t=" + R(0) + fmt(";kpush(c,0x%08Xu);%skiln_call(c,t);%s}", next, fi_ ? "KFSAVE();" : "", fload_after_call(i.va));
    }
    if (m == ZYDIS_MNEMONIC_RET) {
        term = true;
        uint32_t n = nv >= 1 ? (uint32_t)i.o[0].imm.value.u : 0;
        // Delphi's interface method stubs: "push target; ...; xchg [esp], eax; ret" is a jump to the target
        if (!n && delphi_) {
            auto pv = insns_.find(i.va - 3);
            if (pv != insns_.end() && pv->second.d.mnemonic == ZYDIS_MNEMONIC_XCHG && pv->second.d.length == 3 &&
                pv->second.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && pv->second.o[0].mem.base == ZYDIS_REGISTER_ESP &&
                pv->second.o[0].mem.index == ZYDIS_REGISTER_NONE && pv->second.o[0].mem.disp.value == 0)
                return fmt("{uint32_t t=kpop(c);%skiln_jump(c,t);return;}", fi_ ? "KFSAVE();" : "");
        }
        if (!n && !resume_.empty()) {
            // Delphi's try/finally: this "ret" may be the jump to the address pushed before the finally code
            std::string sw = "switch(rd32(c->esp)){";
            for (uint32_t t : resume_) sw += fmt("case 0x%08Xu:c->esp+=4u;%s", t, goto_or_call(t).c_str());
            return sw + fmt("}%sc->esp+=4u;return;", fi_ && fi_->ret(start_) ? "KFSAVE();" : "");
        }
        return fmt("%sc->esp+=%uu;return;", fi_ && fi_->ret(start_) ? "KFSAVE();" : "", 4 + n);
    }
    if (m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_HLT || m == ZYDIS_MNEMONIC_UD2 || m == ZYDIS_MNEMONIC_INT ||
        m == ZYDIS_MNEMONIC_INTO || m == ZYDIS_MNEMONIC_IRETD) {
        term = true;
        return fmt("kiln_fault(c,0x%08Xu,\"%s\");return;", i.va, ZydisMnemonicGetString(m));
    }

    // data movement ------------------------------------------------------
    switch (m) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE:
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2:
        return ";";
    case ZYDIS_MNEMONIC_MOV:
        b = W(0, R(1));
        break;
    case ZYDIS_MNEMONIC_MOVZX:
        b = W(0, R(1));
        break;
    case ZYDIS_MNEMONIC_MOVSX: {
        int sb = i.o[1].size;
        b = W(0, fmt("(uint32_t)(int32_t)(%s)(%s)", sb == 8 ? "int8_t" : "int16_t", R(1).c_str()));
        break;
    }
    case ZYDIS_MNEMONIC_LEA:
        b = W(0, ea_expr(i.o[1], false));
        break;
    case ZYDIS_MNEMONIC_PUSH:
        if (i.o[0].size == 16) b = "{uint32_t v=" + R(0) + ";c->esp-=2;wr16(c->esp,(uint16_t)v);}";
        else b = "{uint32_t v=" + R(0) + ";kpush(c,v);}";
        break;
    case ZYDIS_MNEMONIC_POP:
        if (i.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY)
            b = "{uint32_t v=kpop(c);uint32_t ea=" + ea_expr(i.o[0]) + ";wr32(ea,v);}";
        else if (i.o[0].size == 16) b = "{uint32_t v=rd16(c->esp);c->esp+=2;" + W(0, "v") + "}";
        else b = "{uint32_t v=kpop(c);" + W(0, "v") + "}";
        break;
    case ZYDIS_MNEMONIC_XCHG:
        if (lock || mk >= 0) {
            int r = mk == 0 ? 1 : 0;
            b = fmt("{uint32_t v=%s;", R(r).c_str());
            if (i.o[mk].size == 32) b += "uint32_t o=__atomic_exchange_n((uint32_t*)(KMEM+ea),v,__ATOMIC_SEQ_CST);";
            else b += "uint32_t o=" + R(mk) + ";" + W(mk, "v");
            b += W(r, "o") + "}";
        } else {
            b = "{uint32_t a=" + R(0) + ",bb=" + R(1) + ";" + W(0, "bb") + W(1, "a") + "}";
        }
        break;
    case ZYDIS_MNEMONIC_CDQ: b = "c->edx=(uint32_t)((int32_t)c->eax>>31);"; break;
    case ZYDIS_MNEMONIC_CWDE: b = "c->eax=(uint32_t)(int32_t)(int16_t)c->eax;"; break;
    case ZYDIS_MNEMONIC_CBW: b = "c->eax=(c->eax&0xFFFF0000u)|(uint16_t)(int16_t)(int8_t)c->eax;"; break;
    case ZYDIS_MNEMONIC_CWD: b = "c->edx=(c->edx&0xFFFF0000u)|(((int16_t)c->eax<0)?0xFFFFu:0u);"; break;
    case ZYDIS_MNEMONIC_BSWAP: b = W(0, fmt("__builtin_bswap32(%s)", R(0).c_str())); break;
    case ZYDIS_MNEMONIC_LEAVE: b = "c->esp=c->ebp;c->ebp=kpop(c);"; break;
    case ZYDIS_MNEMONIC_ENTER: {
        uint32_t sz = (uint32_t)i.o[0].imm.value.u;
        b = fmt("kpush(c,c->ebp);c->ebp=c->esp;c->esp-=%uu;", sz);
        break;
    }
    case ZYDIS_MNEMONIC_PUSHAD:
        b = "{uint32_t t=c->esp;kpush(c,c->eax);kpush(c,c->ecx);kpush(c,c->edx);kpush(c,c->ebx);kpush(c,t);kpush(c,c->ebp);kpush(c,c->esi);kpush(c,c->edi);}";
        break;
    case ZYDIS_MNEMONIC_POPAD:
        b = "c->edi=kpop(c);c->esi=kpop(c);c->ebp=kpop(c);kpop(c);c->ebx=kpop(c);c->edx=kpop(c);c->ecx=kpop(c);c->eax=kpop(c);";
        break;
    case ZYDIS_MNEMONIC_PUSHFD:
        b = "kpush(c,keflags(fk,fa,fb,fr,fx)|(c->df<<10)|0x200u);";
        break;
    case ZYDIS_MNEMONIC_POPFD:
        b = "{uint32_t v=kpop(c);fx=v;fk=KF(KF_EAGER,2);c->df=(v>>10)&1;}";
        break;
    // the 16-bit forms (an operand-size prefix): Remedy's renderer checks for CPUID with "pushfw / pop eax", which on a
    // real CPU mixes the flags with stack bytes; done byte for byte, the check comes out as it does there
    case ZYDIS_MNEMONIC_PUSHF:
        b = "{c->esp-=2;wr16(c->esp,(uint16_t)(keflags(fk,fa,fb,fr,fx)|(c->df<<10)|0x202u));}";
        break;
    case ZYDIS_MNEMONIC_POPF:
        b = "{uint32_t v=rd16(c->esp);c->esp+=2;fx=v;fk=KF(KF_EAGER,2);c->df=(v>>10)&1;}";
        break;
    case ZYDIS_MNEMONIC_PUSHA:
        b = "{uint32_t t=c->esp;uint32_t r[8]={c->eax,c->ecx,c->edx,c->ebx,t,c->ebp,c->esi,c->edi};"
            "for(int k=0;k<8;k++){c->esp-=2;wr16(c->esp,(uint16_t)r[k]);}}";
        break;
    case ZYDIS_MNEMONIC_POPA:
        b = "{uint32_t*r[8]={&c->edi,&c->esi,&c->ebp,0,&c->ebx,&c->edx,&c->ecx,&c->eax};"
            "for(int k=0;k<8;k++){uint16_t v=rd16(c->esp);c->esp+=2;if(r[k])*r[k]=(*r[k]&0xFFFF0000u)|v;}}";
        break;
    case ZYDIS_MNEMONIC_SAHF:
        b = "fx=(keflags(fk,fa,fb,fr,fx)&KFLAG_OF)|((c->eax>>8)&0xD5u);fk=KF(KF_EAGER,2);";
        break;
    case ZYDIS_MNEMONIC_LAHF:
        b = "c->eax=(c->eax&0xFFFF00FFu)|((keflags(fk,fa,fb,fr,fx)&0xFFu)<<8);";
        break;
    case ZYDIS_MNEMONIC_CLC: b = "fx=keflags(fk,fa,fb,fr,fx)&~KFLAG_CF;fk=KF(KF_EAGER,2);"; break;
    case ZYDIS_MNEMONIC_STC: b = "fx=keflags(fk,fa,fb,fr,fx)|KFLAG_CF;fk=KF(KF_EAGER,2);"; break;
    case ZYDIS_MNEMONIC_CMC: b = "fx=keflags(fk,fa,fb,fr,fx)^KFLAG_CF;fk=KF(KF_EAGER,2);"; break;
    case ZYDIS_MNEMONIC_CLD: b = "c->df=0;"; break;
    case ZYDIS_MNEMONIC_STD: b = "c->df=1;"; break;
    case ZYDIS_MNEMONIC_CPUID: b = "kiln_cpuid(c);"; break;
    case ZYDIS_MNEMONIC_RDTSC: b = "{uint64_t t=kiln_rdtsc();c->eax=(uint32_t)t;c->edx=(uint32_t)(t>>32);}"; break;
    case ZYDIS_MNEMONIC_XLAT: b = "c->eax=(c->eax&0xFFFFFF00u)|rd8(c->ebx+(uint8_t)c->eax);"; break;

    // arithmetic -------------------------------------------------------
    case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_CMP:
    case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_TEST: {
        const char* op = m == ZYDIS_MNEMONIC_ADD ? "+" : (m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_CMP) ? "-"
                       : (m == ZYDIS_MNEMONIC_AND || m == ZYDIS_MNEMONIC_TEST) ? "&" : m == ZYDIS_MNEMONIC_OR ? "|" : "^";
        const char* kind = m == ZYDIS_MNEMONIC_ADD ? "KF_ADD" : (m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_CMP) ? "KF_SUB" : "KF_LOGIC";
        bool store = m != ZYDIS_MNEMONIC_CMP && m != ZYDIS_MNEMONIC_TEST;
        if (lock && mk == 0 && i.o[0].size == 32 && store) {
            const char* fn = m == ZYDIS_MNEMONIC_ADD ? "__atomic_fetch_add" : m == ZYDIS_MNEMONIC_SUB ? "__atomic_fetch_sub"
                           : m == ZYDIS_MNEMONIC_AND ? "__atomic_fetch_and" : m == ZYDIS_MNEMONIC_OR ? "__atomic_fetch_or" : "__atomic_fetch_xor";
            b = fmt("fb=%s;fa=%s((uint32_t*)(KMEM+ea),fb,__ATOMIC_SEQ_CST);fr=fa%sfb;fk=KF(%s,2);", R(1).c_str(), fn, op, kind);
            break;
        }
        b = fmt("fa=%s;fb=%s;fr=(fa%sfb)&0x%Xu;fk=KF(%s,%d);", R(0).c_str(), R(1).c_str(), op,
                s0 == 0 ? 0xFF : s0 == 1 ? 0xFFFF : 0xFFFFFFFFu, kind, s0);
        if (store) b += W(0, "fr");
        break;
    }
    case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB:
        b = fmt("{uint32_t cin=kcf(fk,fa,fb,fr,fx);uint32_t r=%s(%d,%s,%s,cin,&fx);fk=KF(KF_EAGER,2);%s}",
                m == ZYDIS_MNEMONIC_ADC ? "kadc" : "ksbb", s0, R(0).c_str(), R(1).c_str(), W(0, "r").c_str());
        break;
    case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
        bool inc = m == ZYDIS_MNEMONIC_INC;
        if (lock && mk == 0 && i.o[0].size == 32) {
            b = fmt("fx=kcf(fk,fa,fb,fr,fx);fa=%s((uint32_t*)(KMEM+ea),1u,__ATOMIC_SEQ_CST);fr=fa%s1u;fk=KF(%s,2);",
                    inc ? "__atomic_fetch_add" : "__atomic_fetch_sub", inc ? "+" : "-", inc ? "KF_INC" : "KF_DEC");
            break;
        }
        b = fmt("fx=kcf(fk,fa,fb,fr,fx);fa=%s;fr=(fa%s1u)&0x%Xu;fk=KF(%s,%d);", R(0).c_str(), inc ? "+" : "-",
                s0 == 0 ? 0xFF : s0 == 1 ? 0xFFFF : 0xFFFFFFFFu, inc ? "KF_INC" : "KF_DEC", s0);
        b += W(0, "fr");
        break;
    }
    case ZYDIS_MNEMONIC_NEG:
        b = fmt("fa=%s;fb=0;fr=(0u-fa)&0x%Xu;fk=KF(KF_NEG,%d);", R(0).c_str(), s0 == 0 ? 0xFF : s0 == 1 ? 0xFFFF : 0xFFFFFFFFu, s0);
        b += W(0, "fr");
        break;
    case ZYDIS_MNEMONIC_NOT:
        b = W(0, "~" + R(0));
        break;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
        const char* fn = m == ZYDIS_MNEMONIC_SHL ? "kshl" : m == ZYDIS_MNEMONIC_SHR ? "kshr" : "ksar";
        std::string cnt = nv >= 2 ? R(1) : "1u";
        b = fmt("{uint32_t n=(%s)&31u;if(n){fa=%s;fr=%s(%d,fa,n,&fx);fk=KF(KF_SHIFT,%d);%s}}", cnt.c_str(), R(0).c_str(), fn,
                s0, s0, W(0, "fr").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: {
        const char* fn = m == ZYDIS_MNEMONIC_ROL ? "krol" : m == ZYDIS_MNEMONIC_ROR ? "kror" : m == ZYDIS_MNEMONIC_RCL ? "krcl" : "krcr";
        std::string cnt = nv >= 2 ? R(1) : "1u";
        b = fmt("{uint32_t n=(%s)&31u;if(n){uint32_t ef=keflags(fk,fa,fb,fr,fx);uint32_t r=%s(%d,%s,n,&ef);fx=ef;fk=KF(KF_EAGER,2);%s}}",
                cnt.c_str(), fn, s0, R(0).c_str(), W(0, "r").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
        if (i.o[0].size != 32) { b = unimpl(i); break; }
        b = fmt("{uint32_t n=(%s)&31u;if(n){fa=%s;fr=%s(fa,%s,n,&fx);fk=KF(KF_SHIFT,2);%s}}", R(2).c_str(), R(0).c_str(),
                m == ZYDIS_MNEMONIC_SHLD ? "kshld" : "kshrd", R(1).c_str(), W(0, "fr").c_str());
        break;
    }
    case ZYDIS_MNEMONIC_MUL: {
        int bb = i.o[0].size;
        if (bb == 32) b = fmt("{uint64_t q=(uint64_t)c->eax*%s;c->eax=(uint32_t)q;c->edx=(uint32_t)(q>>32);fr=c->eax;fx=c->edx!=0;fk=KF(KF_MUL,2);}", R(0).c_str());
        else if (bb == 16) b = fmt("{uint32_t q=(uint32_t)(uint16_t)c->eax*%s;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;c->edx=(c->edx&0xFFFF0000u)|(q>>16);fr=q;fx=(q>>16)!=0;fk=KF(KF_MUL,1);}", R(0).c_str());
        else b = fmt("{uint32_t q=(uint32_t)(uint8_t)c->eax*%s;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;fr=q;fx=(q>>8)!=0;fk=KF(KF_MUL,0);}", R(0).c_str());
        break;
    }
    case ZYDIS_MNEMONIC_IMUL: {
        if (nv == 1) {
            int bb = i.o[0].size;
            if (bb == 32) b = fmt("{int64_t q=(int64_t)(int32_t)c->eax*(int32_t)%s;c->eax=(uint32_t)q;c->edx=(uint32_t)((uint64_t)q>>32);fr=c->eax;fx=q!=(int64_t)(int32_t)q;fk=KF(KF_MUL,2);}", R(0).c_str());
            else if (bb == 16) b = fmt("{int32_t q=(int32_t)(int16_t)c->eax*(int16_t)%s;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;c->edx=(c->edx&0xFFFF0000u)|(uint16_t)(q>>16);fr=q;fx=q!=(int16_t)q;fk=KF(KF_MUL,1);}", R(0).c_str());
            else b = fmt("{int32_t q=(int32_t)(int8_t)c->eax*(int8_t)%s;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;fr=q;fx=q!=(int8_t)q;fk=KF(KF_MUL,0);}", R(0).c_str());
        } else {
            std::string x = nv == 2 ? R(0) : R(1);
            std::string y = nv == 2 ? R(1) : R(2);
            int bb = i.o[0].size;
            if (bb == 32)
                b = fmt("{int64_t q=(int64_t)(int32_t)(%s)*(int32_t)(%s);fr=(uint32_t)q;fx=q!=(int64_t)(int32_t)q;fk=KF(KF_MUL,2);%s}",
                        x.c_str(), y.c_str(), W(0, "fr").c_str());
            else
                b = fmt("{int32_t q=(int32_t)(int16_t)(%s)*(int16_t)(%s);fr=(uint16_t)q;fx=q!=(int16_t)q;fk=KF(KF_MUL,1);%s}",
                        x.c_str(), y.c_str(), W(0, "fr").c_str());
        }
        break;
    }
    case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: {
        int bb = i.o[0].size;
        bool sg = m == ZYDIS_MNEMONIC_IDIV;
        std::string dz = fmt("kiln_fault(c,0x%08Xu,\"divide error\");return;", i.va);
        if (bb == 32) {
            if (sg) b = fmt("{int64_t n=(int64_t)(((uint64_t)c->edx<<32)|c->eax);int32_t d=(int32_t)%s;if(!d){%s}int64_t q=n/d;if(q!=(int32_t)q){%s}c->eax=(uint32_t)q;c->edx=(uint32_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
            else b = fmt("{uint64_t n=((uint64_t)c->edx<<32)|c->eax;uint32_t d=%s;if(!d){%s}uint64_t q=n/d;if(q>>32){%s}c->eax=(uint32_t)q;c->edx=(uint32_t)(n%%d);}", R(0).c_str(), dz.c_str(), dz.c_str());
        } else if (bb == 16) {
            if (sg) b = fmt("{int32_t n=(int32_t)(((c->edx&0xFFFFu)<<16)|(c->eax&0xFFFFu));int16_t d=(int16_t)%s;if(!d){%s}int32_t q=n/d;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;c->edx=(c->edx&0xFFFF0000u)|(uint16_t)(n%%d);}", R(0).c_str(), dz.c_str());
            else b = fmt("{uint32_t n=((c->edx&0xFFFFu)<<16)|(c->eax&0xFFFFu);uint16_t d=(uint16_t)%s;if(!d){%s}uint32_t q=n/d;c->eax=(c->eax&0xFFFF0000u)|(uint16_t)q;c->edx=(c->edx&0xFFFF0000u)|(uint16_t)(n%%d);}", R(0).c_str(), dz.c_str());
        } else {
            if (sg) b = fmt("{int16_t n=(int16_t)c->eax;int8_t d=(int8_t)%s;if(!d){%s}int16_t q=n/d;int16_t r=n%%d;c->eax=(c->eax&0xFFFF0000u)|(uint8_t)q|((uint32_t)(uint8_t)r<<8);}", R(0).c_str(), dz.c_str());
            else b = fmt("{uint16_t n=(uint16_t)c->eax;uint8_t d=(uint8_t)%s;if(!d){%s}uint16_t q=n/d;uint16_t r=n%%d;c->eax=(c->eax&0xFFFF0000u)|(uint8_t)q|((uint32_t)(uint8_t)r<<8);}", R(0).c_str(), dz.c_str());
        }
        break;
    }
    case ZYDIS_MNEMONIC_XADD:
        if (lock && mk == 0 && i.o[0].size == 32) {
            b = fmt("{fb=%s;fa=__atomic_fetch_add((uint32_t*)(KMEM+ea),fb,__ATOMIC_SEQ_CST);fr=fa+fb;fk=KF(KF_ADD,2);%s}", R(1).c_str(), W(1, "fa").c_str());
        } else {
            b = fmt("{fa=%s;fb=%s;fr=(fa+fb)&0x%Xu;fk=KF(KF_ADD,%d);%s%s}", R(0).c_str(), R(1).c_str(),
                    s0 == 0 ? 0xFF : s0 == 1 ? 0xFFFF : 0xFFFFFFFFu, s0, W(1, "fa").c_str(), W(0, "fr").c_str());
        }
        break;
    case ZYDIS_MNEMONIC_CMPXCHG:
        if (mk == 0 && i.o[0].size == 32) {
            b = fmt("{uint32_t exp=c->eax;uint32_t nv=%s;int ok=__atomic_compare_exchange_n((uint32_t*)(KMEM+ea),&exp,nv,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);fa=c->eax;fb=exp;fr=fa-fb;fk=KF(KF_SUB,2);if(!ok)c->eax=exp;}", R(1).c_str());
        } else {
            b = fmt("{uint32_t d=%s;fa=%s;fb=d;fr=(fa-fb)&0x%Xu;fk=KF(KF_SUB,%d);if(fr==0){%s}else{%s}}", R(0).c_str(),
                    s0 == 0 ? "(uint8_t)c->eax" : s0 == 1 ? "(uint16_t)c->eax" : "c->eax",
                    s0 == 0 ? 0xFF : s0 == 1 ? 0xFFFF : 0xFFFFFFFFu, s0, W(0, R(1)).c_str(),
                    s0 == 0 ? reg_wr(ZYDIS_REGISTER_AL, "d").c_str() : s0 == 1 ? reg_wr(ZYDIS_REGISTER_AX, "d").c_str() : reg_wr(ZYDIS_REGISTER_EAX, "d").c_str());
        }
        break;
    case ZYDIS_MNEMONIC_CMPXCHG8B:
        // edx:eax against the qword: equal, it becomes ecx:ebx (ZF set); otherwise edx:eax takes it (ZF clear). Atomic
        // (it's used with lock for 64-bit atomics and lock-free lists); only ZF changes.
        if (mk == 0)
            b = "{uint64_t exp=((uint64_t)c->edx<<32)|c->eax;uint64_t nv=((uint64_t)c->ecx<<32)|c->ebx;"
                "int ok;if(!(ea&7))ok=__atomic_compare_exchange_n((uint64_t*)(KMEM+ea),&exp,nv,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);"
                "else{uint64_t cur;memcpy(&cur,KMEM+ea,8);ok=cur==exp;if(ok)memcpy(KMEM+ea,&nv,8);else exp=cur;}"   // (unaligned: ARM can't do it atomically)
                "fx=(keflags(fk,fa,fb,fr,fx)&~KFLAG_ZF)|(ok?KFLAG_ZF:0u);fk=KF(KF_EAGER,2);"
                "if(!ok){c->eax=(uint32_t)exp;c->edx=(uint32_t)(exp>>32);}}";
        break;
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
        int bb = i.o[0].size;
        std::string bit = R(1);
        if (mk == 0 && i.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            // bit offset may address beyond the dword
            pre += fmt("{int32_t bo=(int32_t)%s;ea+=(uint32_t)((bo>>5)*4);}", bit.c_str());
        }
        b = fmt("{uint32_t v=%s;uint32_t n=(%s)&%du;uint32_t ef=keflags(fk,fa,fb,fr,fx);ef=(ef&~KFLAG_CF)|((v>>n)&1u);fx=ef;fk=KF(KF_EAGER,2);",
                R(0).c_str(), bit.c_str(), bb - 1);
        if (m == ZYDIS_MNEMONIC_BTS) b += W(0, "v|(1u<<n)");
        if (m == ZYDIS_MNEMONIC_BTR) b += W(0, "v&~(1u<<n)");
        if (m == ZYDIS_MNEMONIC_BTC) b += W(0, "v^(1u<<n)");
        b += "}";
        break;
    }
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR:
        b = fmt("{uint32_t v=%s;uint32_t ef=keflags(fk,fa,fb,fr,fx);if(!v){ef|=KFLAG_ZF;}else{ef&=~KFLAG_ZF;%s}fx=ef;fk=KF(KF_EAGER,2);}",
                R(1).c_str(), W(0, m == ZYDIS_MNEMONIC_BSF ? "__builtin_ctz(v)" : "31-__builtin_clz(v)").c_str());
        break;

    // string ops ---------------------------------------------------------
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: {
        int sz = (m == ZYDIS_MNEMONIC_MOVSB || m == ZYDIS_MNEMONIC_STOSB || m == ZYDIS_MNEMONIC_CMPSB || m == ZYDIS_MNEMONIC_SCASB || m == ZYDIS_MNEMONIC_LODSB) ? 1
               : (m == ZYDIS_MNEMONIC_MOVSW || m == ZYDIS_MNEMONIC_STOSW || m == ZYDIS_MNEMONIC_CMPSW || m == ZYDIS_MNEMONIC_SCASW || m == ZYDIS_MNEMONIC_LODSW) ? 2 : 4;
        bool rep = (i.d.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
        bool repz = (i.d.attributes & ZYDIS_ATTRIB_HAS_REPE) != 0 || (i.d.attributes & ZYDIS_ATTRIB_HAS_REP) != 0;
        int fsz = sz == 1 ? 0 : sz == 2 ? 1 : 2;
        if (m == ZYDIS_MNEMONIC_MOVSB || m == ZYDIS_MNEMONIC_MOVSW || m == ZYDIS_MNEMONIC_MOVSD) b = fmt("kiln_rep_movs(c,%d,%d);", sz, rep);
        else if (m == ZYDIS_MNEMONIC_STOSB || m == ZYDIS_MNEMONIC_STOSW || m == ZYDIS_MNEMONIC_STOSD) b = fmt("kiln_rep_stos(c,%d,%d);", sz, rep);
        else if (m == ZYDIS_MNEMONIC_LODSB || m == ZYDIS_MNEMONIC_LODSW || m == ZYDIS_MNEMONIC_LODSD) b = fmt("kiln_lods(c,%d,%d);", sz, rep);
        else if (m == ZYDIS_MNEMONIC_CMPSB || m == ZYDIS_MNEMONIC_CMPSW || m == ZYDIS_MNEMONIC_CMPSD)
            b = fmt("{if(!%d||c->ecx){fr=kiln_rep_cmps(c,%d,%d,%d,&fa,&fb);fk=KF(KF_SUB,%d);}}", rep, sz, rep, repz, fsz);
        else
            b = fmt("{if(!%d||c->ecx){fr=kiln_rep_scas(c,%d,%d,%d,&fa,&fb);fk=KF(KF_SUB,%d);}}", rep, sz, rep, repz, fsz);
        break;
    }

    default:
        if (cc_of(m) >= 0) {
            // SETcc / CMOVcc
            std::string mn = ZydisMnemonicGetString(m);
            if (mn.rfind("set", 0) == 0) { b = W(0, fmt("kcond(%d,fk,fa,fb,fr,fx)", cc_of(m))); break; }
            if (mn.rfind("cmov", 0) == 0) { b = fmt("if(kcond(%d,fk,fa,fb,fr,fx)){%s}", cc_of(m), W(0, R(1)).c_str()); break; }
        }
        b = unimpl(i);
        break;
    }
    return "{" + pre + b + "}";
}

void FuncEmitter::discover(uint32_t start, std::set<uint32_t>& bad) {
    static thread_local ZydisDecoder dec = [] {
        ZydisDecoder d;
        ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        return d;
    }();
    std::deque<uint32_t> work{start};
    auto walk = [&]() {
    while (!work.empty()) {
        uint32_t va = work.front();
        work.pop_front();
        while (true) {
            if (insns_.count(va) || !pe_.is_code_va(va)) break;
            const uint8_t* p = pe_.ptr_va(va);
            Insn in;
            in.va = va;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, p, 15, &in.d, in.o))) { bad.insert(va); break; }
            insns_.emplace(va, in);
            const auto m = in.d.mnemonic;
            uint32_t next = va + in.d.length;
            if (delphi_ && m == ZYDIS_MNEMONIC_PUSH && in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                delphi_resume_label(pe_, va, (uint32_t)in.o[0].imm.value.u)) {
                uint32_t t = (uint32_t)in.o[0].imm.value.u;
                resume_.insert(t);
                if (!fstarts_.count(t)) work.push_back(t);
            }
            // Delphi's except blocks belong to the routine that set up their exception frame
            if (delphi_ && m == ZYDIS_MNEMONIC_PUSH && in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                for (uint32_t t : delphi_handler(pe_, va, (uint32_t)in.o[0].imm.value.u).blocks) work.push_back(t);
            if (m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_HLT || m == ZYDIS_MNEMONIC_UD2 ||
                m == ZYDIS_MNEMONIC_IRETD)
                break;
            if (is_jcc(m) || is_loopish(m)) {
                ZyanU64 t;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&in.d, &in.o[0], va, &t))) work.push_back((uint32_t)t);
                va = next;
                continue;
            }
            if (m == ZYDIS_MNEMONIC_JMP) {
                if (in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 t;
                    ZydisCalcAbsoluteAddress(&in.d, &in.o[0], va, &t);
                    if ((uint32_t)t == start || !fstarts_.count((uint32_t)t)) work.push_back((uint32_t)t);
                } else {
                    auto it = tables_.find(va);
                    if (it != tables_.end())
                        for (uint32_t t : it->second) work.push_back(t);
                }
                break;
            }
            if (m == ZYDIS_MNEMONIC_CALL && in.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                in.o[0].mem.base == ZYDIS_REGISTER_NONE && in.o[0].mem.index == ZYDIS_REGISTER_NONE) {
                const PeImport* im = pe_.import_for_iat((uint32_t)in.o[0].mem.disp.value);
                if (im && is_noreturn_import(im->name)) break;
            }
            va = next;
        }
    }
    };
    walk();
    // A catch block's continuation can be a function start of its own (it is the target of "mov eax, imm; ret"),
    // so the walk above stops short of it. When the code there runs straight back into this body, it belongs to
    // this function: take it in, so the function gets the landing point that the continuation jumps to.
    if (conts_.empty() || insns_.empty()) return;
    // An __except block is often placed after the end of its function; it belongs to the function that set up its
    // scope table ("push scopetable" in this body), wherever it lies
    for (bool more = true; more;) {
        more = false;
        for (const auto& [push, hs] : seh_landings_) {
            if (!insns_.count(push)) continue;
            for (uint32_t h : hs)
                if (!insns_.count(h) && pe_.is_code_va(h)) { work.push_back(h); walk(); more = true; }
        }
    }
    for (bool more = true; more;) {
        more = false;
        for (uint32_t t : conts_) {
            if (insns_.count(t) || !pe_.is_code_va(t)) continue;
            uint32_t lo = insns_.begin()->first, hi = insns_.rbegin()->first;
            if (t < lo || t > hi) continue;
            bool joins = false;
            uint32_t va = t;
            for (int n = 0; n < 32 && !joins; ++n) {
                const uint8_t* p = pe_.ptr_va(va);
                ZydisDecodedInstruction d;
                ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT];
                if (!p || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, p, 15, &d, o))) break;
                if (d.mnemonic == ZYDIS_MNEMONIC_JMP || is_jcc(d.mnemonic)) {
                    ZyanU64 tg;
                    if (o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d, &o[0], va, &tg)) &&
                        insns_.count((uint32_t)tg))
                        joins = true;
                    if (d.mnemonic == ZYDIS_MNEMONIC_JMP) break;
                }
                if (d.mnemonic == ZYDIS_MNEMONIC_RET || d.mnemonic == ZYDIS_MNEMONIC_CALL) break;
                va += d.length;
                if (insns_.count(va)) joins = true;
            }
            if (!joins) continue;
            work.push_back(t);
            walk();
            more = true;
        }
    }
}

FGraph FuncEmitter::graph(uint32_t start) {
    start_ = start;
    insns_.clear();
    std::set<uint32_t> bad;
    discover(start, bad);
    return build_graph();
}

FGraph FuncEmitter::build_graph() const {
    FGraph g;
    g.start = start_;
    std::unordered_map<uint32_t, int> idx;
    for (auto& [va, in] : insns_) { idx[va] = (int)g.n.size(); g.n.push_back(FNode{va}); }
    auto at = [&](uint32_t va) { auto it = idx.find(va); return it == idx.end() ? -1 : it->second; };
    g.entry = at(start_);
    for (auto& [va, in] : insns_) {
        FNode& x = g.n[(size_t)at(va)];
        const auto m = in.d.mnemonic;
        uint32_t next = va + in.d.length;
        x.r = flags_read(in.d);
        x.w = flags_written(in.d);
        x.kind = NK_NORM;
        x.s0 = at(next);
        if (m == ZYDIS_MNEMONIC_RET) { x.kind = NK_RET; x.s0 = -1; continue; }
        if (m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_HLT || m == ZYDIS_MNEMONIC_UD2 || m == ZYDIS_MNEMONIC_INT ||
            m == ZYDIS_MNEMONIC_INTO || m == ZYDIS_MNEMONIC_IRETD) { x.kind = NK_TERM; x.s0 = -1; continue; }
        if (m == ZYDIS_MNEMONIC_CALL) {
            x.r = x.w = 0;
            if (in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                ZyanU64 t;
                ZydisCalcAbsoluteAddress(&in.d, &in.o[0], va, &t);
                uint32_t tg = (uint32_t)t;
                if (tg == next) continue; // call $+5
                if (fstarts_.count(tg)) { x.kind = NK_CALLF; x.tgt = tg; continue; }
            }
            x.kind = NK_CALLX;
            continue;
        }
        if (m == ZYDIS_MNEMONIC_JMP) {
            x.s0 = -1;
            if (in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                ZyanU64 t;
                ZydisCalcAbsoluteAddress(&in.d, &in.o[0], va, &t);
                uint32_t tg = (uint32_t)t;
                if (tg != start_ && fstarts_.count(tg)) { x.kind = NK_JMPF; x.tgt = tg; }
                else if (at(tg) >= 0) { x.kind = NK_NORM; x.s0 = at(tg); }
                else if (fstarts_.count(tg)) { x.kind = NK_JMPF; x.tgt = tg; }
                else x.kind = NK_JMPX;
                continue;
            }
            x.kind = NK_JTAB;
            auto it = tables_.find(va);
            if (it == tables_.end()) { x.tab_unresolved = true; continue; }
            for (uint32_t tg : it->second) { int j = at(tg); if (j >= 0) x.tab.push_back(j); else x.tab_unresolved = true; }
            continue;
        }
        if (is_jcc(m) || is_loopish(m)) {
            x.kind = NK_JCC;
            ZyanU64 t;
            ZydisCalcAbsoluteAddress(&in.d, &in.o[0], va, &t);
            uint32_t tg = (uint32_t)t;
            if (at(tg) >= 0) { x.ext = 0; x.s1 = at(tg); }
            else if (fstarts_.count(tg)) { x.ext = 1; x.tgt = tg; }
            else x.ext = 2;
            continue;
        }
    }
    return g;
}

std::string FuncEmitter::emit(uint32_t start) {
    static thread_local ZydisDecoder dec = [] {
        ZydisDecoder d;
        ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
        return d;
    }();
    start_ = start;
    insns_.clear();
    labels_.clear();
    resume_.clear();
    delphi_ = image_is_delphi(pe_);
    call_out_.clear();

    // 1. discover the function body (same rules as the analyser)
    std::set<uint32_t> bad;
    discover(start, bad);
    if (fi_) {
        FGraph g = build_graph();
        std::vector<uint16_t> in, cout_;
        local_liveness(g, *fi_, in, cout_);
        for (size_t k = 0; k < g.n.size(); ++k)
            if (cout_[k]) call_out_[g.n[k].va] = cout_[k];
    }

    // 2. emit
    std::vector<std::pair<uint32_t, std::string>> body;
    body.reserve(insns_.size());
    std::vector<uint32_t> order;
    for (auto& [va, in] : insns_) order.push_back(va);
    for (size_t k = 0; k < order.size(); ++k) {
        const Insn& in = insns_[order[k]];
        bool term = false;
        std::string code = emit_insn(in, term);
        uint32_t fall = in.va + in.d.length;
        if (!term) {
            bool next_is_fall = k + 1 < order.size() && order[k + 1] == fall;
            if (!next_is_fall) {
                if (insns_.count(fall)) { labels_.insert(fall); code += fmt("goto L_%08X;", fall); }
                else if (bad.count(fall)) code += fmt("kiln_fault(c,0x%08Xu,\"invalid instruction\");return;", fall);
                else code += "return;"; // after a no-return call
            }
        }
        body.emplace_back(in.va, std::move(code));
        st_.instructions++;
    }

    // The entry point is not necessarily the lowest address in the body.
    bool entry_first = !body.empty() && body.front().first == start;
    if (!entry_first) labels_.insert(start);
    std::string out;
    out.reserve(body.size() * 80);
    out += fmt("void f_%08X(KCpu*__restrict c){\nuint32_t fa=0,fb=0,fr=0,fx=0;int fk=KF(KF_LOGIC,2);KFENTRY(0x%08Xu);%s\n", start, start,
               fi_ && fi_->entry(start) ? "KFLOAD();" : "");
    // exception landing point for catch continuations inside this function
    std::vector<uint32_t> conts;
    for (uint32_t t : conts_)
        if (insns_.count(t)) conts.push_back(t);
    if (!conts.empty()) {
        std::string list, cases;
        for (uint32_t t : conts) {
            labels_.insert(t);
            list += fmt("0x%08Xu,", t);
            cases += fmt("case 0x%08Xu:goto L_%08X;", t, t);
        }
        out += fmt("static const uint32_t ksc[]={%s};KSehRec ksr __attribute__((cleanup(kiln_seh_pop)));kiln_seh_push(c,&ksr,ksc,%zu);\n"
                   "if(__builtin_expect(sigsetjmp(ksr.jb,0),0)){fa=fb=fr=fx=0;fk=KF(KF_LOGIC,2);switch(ksr.target){%sdefault:break;}"
                   "kiln_fault(c,ksr.target,\"bad exception continuation\");return;}\n",
                   list.c_str(), conts.size(), cases.c_str());
        st_.seh_funcs++;
    }
    if (body.empty()) {
        out += fmt("kiln_fault(c,0x%08Xu,\"function could not be decoded\");\n}\n", start);
        return out;
    }
    if (!entry_first) out += fmt("goto L_%08X;\n", start);
    for (auto& [va, code] : body) {
        if (labels_.count(va)) out += fmt("L_%08X:;", va);
        out += code;
        out += fmt("/*%08X*/\n", va);
    }
    out += "}\n";
    return out;
}

std::string FuncEmitter::emit_snippet(const uint8_t* code, size_t len, uint32_t va, const std::string& name, int* ninsns) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    insns_.clear();
    labels_.clear();
    start_ = va;
    std::string out = "void " + name + "(KCpu*__restrict c){\nuint32_t fa=0,fb=0,fr=0,fx=kiln_test_eflags_in;int fk=KF(KF_EAGER,2);\n";
    size_t off = 0;
    int n = 0;
    while (off < len) {
        Insn in;
        in.va = va + (uint32_t)off;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code + off, len - off, &in.d, in.o))) break;
        bool term = false;
        out += emit_insn(in, term) + "\n";
        off += in.d.length;
        n++;
        if (term) break;
    }
    out += "kiln_test_eflags_out=keflags(fk,fa,fb,fr,fx);\n}\n";
    if (ninsns) *ninsns = n;
    return out;
}

} // namespace

std::string recompile_snippet(const uint8_t* code, size_t len, uint32_t va, const std::string& name, int* ninsns) {
    static PeImage dummy;
    static std::set<uint32_t> fs;
    static std::unordered_map<uint32_t, std::vector<uint32_t>> tb;
    static RecompStats st;
    FuncEmitter em(dummy, fs, tb, st);
    return em.emit_snippet(code, len, va, name, ninsns);
}


// Whole-program fixed point for flag liveness across calls / returns (see FlagInfo).
template <class Hle>
FlagInfo analyse_flags(const PeImage& pe, const std::set<uint32_t>& fstarts,
                       const std::unordered_map<uint32_t, std::vector<uint32_t>>& tables, const Hle& hle) {
    FlagInfo fi;
    RecompStats st;
    FuncEmitter em(pe, fstarts, tables, st);
    std::vector<FGraph> gs;
    gs.reserve(fstarts.size());
    for (uint32_t va : fstarts)
        if (!hle.count(va)) gs.push_back(em.graph(va));
    bool changed = true;
    for (int iter = 0; changed && iter < 64; ++iter) {
        changed = false;
        for (auto& g : gs) {
            std::vector<uint16_t> in, co;
            local_liveness(g, fi, in, co);
            uint16_t e = g.entry >= 0 ? in[(size_t)g.entry] : 0;
            if (e & ~fi.entry(g.start)) { fi.live_entry[g.start] |= e; changed = true; }
            uint16_t rl = fi.ret(g.start);
            for (size_t k = 0; k < g.n.size(); ++k) {
                const FNode& x = g.n[k];
                if (x.kind == NK_CALLF && co[k] && (co[k] & ~fi.ret(x.tgt))) { fi.ret_live[x.tgt] |= co[k]; changed = true; }
                if ((x.kind == NK_JMPF || (x.kind == NK_JCC && x.ext == 1)) && rl && (rl & ~fi.ret(x.tgt))) {
                    fi.ret_live[x.tgt] |= rl;
                    changed = true;
                }
            }
        }
    }
    return fi;
}

std::string recompile_function(const PeImage& pe, const Analyser& an, uint32_t va) {
    std::set<uint32_t> fstarts;
    for (const auto& [v, f] : an.functions()) fstarts.insert(v);
    std::unordered_map<uint32_t, std::vector<uint32_t>> tables;
    for (const auto& jt : an.jump_tables()) tables[jt.jump_va].insert(tables[jt.jump_va].end(), jt.targets.begin(), jt.targets.end());
    static FlagInfo fi;
    static bool have = false;
    if (!have) { fi = analyse_flags(pe, fstarts, tables, std::set<uint32_t>{}); have = true; }
    RecompStats st;
    FuncEmitter em(pe, fstarts, tables, st);
    em.set_flag_info(&fi);
    em.find_continuations();
    return em.emit(va);
}

bool recompile(const PeImage& pe, const Analyser& an, const RecompOptions& opt, RecompStats& st, std::string& err) {
    std::set<uint32_t> fstarts;
    for (const auto& [va, f] : an.functions()) fstarts.insert(va);
    std::unordered_map<uint32_t, std::vector<uint32_t>> tables;
    for (const auto& jt : an.jump_tables()) {
        auto& v = tables[jt.jump_va];
        v.insert(v.end(), jt.targets.begin(), jt.targets.end());
    }

    const std::string pre = opt.module.empty() ? "" : opt.module + "_";
    const std::string decls = pre + "k_decls.h";
    const std::string sfx = opt.module.empty() ? "" : "_" + opt.module;
    auto open = [&](const std::string& name) -> FILE* {
        FILE* f = std::fopen((opt.out_dir + "/" + pre + name).c_str(), "wb");
        if (!f) err = "cannot write " + opt.out_dir + "/" + name;
        return f;
    };

    // prototypes
    FILE* h = open("k_decls.h");
    if (!h) return false;
    std::fprintf(h, "/* Generated by PocketKiln. Do not distribute: derived from a game binary. */\n#pragma once\n#include \"kiln_rt.h\"\n");
    for (uint32_t va : fstarts) std::fprintf(h, "void f_%08X(KCpu*);\n", va);
    {   // functions of the game's other modules called directly through imports
        std::set<uint32_t> ext;
        for (auto& [slot, va] : opt.import_targets) if (!fstarts.count(va)) ext.insert(va);
        for (uint32_t va : ext) std::fprintf(h, "void f_%08X(KCpu*);\n", va);
    }
    for (auto& [va, name] : opt.hle) std::fprintf(h, "void kiln_hle_%s(KCpu*);\n", name.c_str());
    std::fclose(h);

    // table
    FILE* t = open("k_table.c");
    if (!t) return false;
    std::fprintf(t, "#include \"%s\"\nconst unsigned kiln_func_count%s=%zu;\nconst struct {uint32_t va;KFunc fn;} kiln_funcs%s[]={\n",
                 decls.c_str(), sfx.c_str(), fstarts.size(), sfx.c_str());
    for (uint32_t va : fstarts) std::fprintf(t, "{0x%08Xu,f_%08X},\n", va, va);
    std::fprintf(t, "};\n");
    std::fclose(t);

    if (opt.progress) opt.progress("flag analysis", 0, 1);
    FlagInfo fi = analyse_flags(pe, fstarts, tables, opt.hle);
    size_t ne = 0, nr = 0;
    for (auto& [k, v] : fi.live_entry) ne += v != 0;
    for (auto& [k, v] : fi.ret_live) nr += v != 0;
    st.flag_entry_funcs = ne;
    st.flag_ret_funcs = nr;
    FuncEmitter em(pe, fstarts, tables, st);
    em.set_flag_info(&fi);
    em.set_import_targets(&opt.import_targets);
    em.find_continuations();
    FILE* cur = nullptr;
    uint32_t in_file = 0;
    uint64_t done = 0;
    for (uint32_t va : fstarts) {
        if (!cur || in_file >= opt.funcs_per_file) {
            if (cur) std::fclose(cur);
            cur = open(fmt("k_funcs_%03llu.c", (unsigned long long)st.files));
            if (!cur) return false;
            std::fprintf(cur, "/* Generated by PocketKiln. Do not distribute: derived from a game binary. */\n#include \"%s\"\n", decls.c_str());
            st.files++;
            in_file = 0;
        }
        auto hl = opt.hle.find(va);
        std::string code = hl != opt.hle.end()
            ? fmt("void f_%08X(KCpu*__restrict c){kiln_hle_%s(c);}\n", va, hl->second.c_str())
            : em.emit(va);
        st.c_bytes += code.size();
        std::fwrite(code.data(), 1, code.size(), cur);
        in_file++;
        st.functions++;
        if (opt.progress && (++done % 1000) == 0) opt.progress("recompile", done, fstarts.size());
    }
    if (cur) std::fclose(cur);
    return true;
}

} // namespace kiln
