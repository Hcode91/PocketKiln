// PocketKiln - the 16-bit recompiler: real-mode x86 (DOS / PC-98 programs) to C against runtime16/k16_rt.h.
//
// The programs are loaded where the runtime will load them (k16_dosload.h), so every address is known. Functions are
// found from the programs' entry points (and addresses learned from runs): a function is everything its entry reaches
// by jumps; calls make new functions. A function is named by its segment and offset (f_SSSS_OOOO), since near jumps
// and calls inside it are relative to its CS. Switch tables (jmp [bx+table] after a bounds check) are resolved;
// other indirect jumps and calls go through the runtime, which finds the function by address.
// SPDX-License-Identifier: MIT
#include "kiln/recomp16.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include "../runtime16/k16_dosload.h"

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

struct Insn {
    uint16_t off = 0;
    ZydisDecodedInstruction d{};
    ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT]{};
};

struct Func {
    uint16_t seg = 0, off = 0;
    std::map<uint16_t, Insn> insns;                     // by offset
    std::set<uint16_t> labels;                          // jump targets inside it
    std::map<uint16_t, std::vector<uint16_t>> tables;   // indirect jmp at offset -> its cases
    std::string name() const { return fmt("f_%04X_%04X", seg, off); }
};

class Recomp16 {
public:
    std::vector<uint8_t> mem = std::vector<uint8_t>(0x110000 + 16, 0);
    std::vector<std::pair<uint32_t, uint32_t>> images;
    std::set<uint32_t> smc;                              // self-modified bytes (linear)
    // the instruction being emitted: where its immediates and displacement are, if the program patches them
    const ZydisDecodedOperand* cur_ops = nullptr;
    uint32_t dyn_imm[2] = {0, 0}, dyn_disp = 0;
    unsigned dyn_imm_size[2] = {0, 0}, dyn_disp_size = 0;
    size_t smc_operands = 0;
    bool touches_smc(uint32_t a, unsigned bytes) const { for (unsigned k = 0; k < bytes; ++k) if (smc.count(a + k)) return true; return false; }   // where the programs' files were loaded (linear, end exclusive)
    bool in_image(uint32_t a) const { for (auto& r : images) if (a >= r.first && a < r.second) return true; return false; }
    std::map<uint64_t, Func> funcs;   // (seg << 16 | off)
    std::deque<std::pair<uint16_t, uint16_t>> queue;
    std::set<std::pair<uint16_t, uint16_t>> code_ranges;   // not used for bounds: everything is memory
    ZydisDecoder dec;
    std::string log;

    Recomp16() { ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_16, ZYDIS_STACK_WIDTH_16); }

    void add(uint16_t seg, uint16_t off) {
        uint64_t k = (uint64_t)seg << 16 | off;
        if (funcs.count(k)) return;
        funcs[k].seg = seg;
        funcs[k].off = off;
        queue.push_back({seg, off});
    }

    bool decode(uint16_t seg, uint16_t off, Insn& in) {
        uint32_t a = K16_LIN_C(seg, off);
        if (a >= 0x110000) return false;
        in.off = off;
        size_t avail = std::min<size_t>(15, 0x110000 - a);
        return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, &mem[a], avail, &in.d, in.o));
    }
    static uint32_t K16_LIN_C(uint32_t seg, uint32_t off) { return (((seg & 0xFFFF) << 4) + (off & 0xFFFF)) & 0x1FFFFF; }   // up to FFFF:FFFF = 10FFEF

    // a switch table for the indirect jmp at i: jmp [reg + table] (cs: or ds: with ds == cs not known, so cs: only, or a
    // .COM / tiny program) after "cmp reg, N / ja" (word entries; with "shl reg,1" between, N + 1 entries)
    bool switch_table(Func& f, const Insn& i, std::vector<uint16_t>& cases) {
        const ZydisDecodedOperand& o = i.o[0];
        if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.size != 16) return false;
        if (o.mem.index != ZYDIS_REGISTER_NONE && o.mem.base != ZYDIS_REGISTER_NONE) return false;
        ZydisRegister r = o.mem.base != ZYDIS_REGISTER_NONE ? o.mem.base : o.mem.index;
        if (r == ZYDIS_REGISTER_NONE) return false;
        if (o.mem.segment != ZYDIS_REGISTER_CS) return false;   // (a ds: table would need ds's value)
        uint16_t table = (uint16_t)o.mem.disp.value;
        // look back a few instructions for the bound
        int n = -1;
        bool doubled = false;
        auto it = f.insns.find(i.off);
        for (int back = 0; back < 8 && it != f.insns.begin(); ++back) {
            --it;
            const Insn& p = it->second;
            if (p.d.mnemonic == ZYDIS_MNEMONIC_SHL && p.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_16, p.o[0].reg.value) == ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_16, r))
                doubled = true;
            if (p.d.mnemonic == ZYDIS_MNEMONIC_ADD && p.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && p.o[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                p.o[0].reg.value == r && p.o[1].reg.value == r)
                doubled = true;
            if (p.d.mnemonic == ZYDIS_MNEMONIC_CMP && p.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && p.o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                n = (int)p.o[1].imm.value.u + 1;
                break;
            }
        }
        if (n <= 0 || n > 512) return false;
        int step = doubled ? 1 : 2;   // (an index not doubled counts bytes: entries every 2)
        (void)step;
        for (int k = 0; k < n; ++k) {
            uint32_t a = K16_LIN_C(f.seg, (uint16_t)(table + 2 * k));
            cases.push_back((uint16_t)(mem[a] | mem[a + 1] << 8));
        }
        return true;
    }

    // call cs:[reg(+disp)] with reg loaded from a constant shortly before (mov si,TABLE ... add si,ax): a table of
    // near handlers (a script interpreter's opcodes, say) in the code segment; each one becomes a function
    void call_table(Func& f, uint16_t off, const Insn& in) {
        const auto& o = in.o[0];
        if (o.mem.segment != ZYDIS_REGISTER_CS || o.mem.index != ZYDIS_REGISTER_NONE || o.size != 16) return;
        ZydisRegister base = o.mem.base;
        if (base != ZYDIS_REGISTER_SI && base != ZYDIS_REGISTER_DI && base != ZYDIS_REGISTER_BX) return;
        auto it = f.insns.find(off);
        int back = 0;
        int64_t table = -1;
        while (it != f.insns.begin() && back++ < 8) {
            --it;
            const Insn& p = it->second;
            if (p.d.mnemonic == ZYDIS_MNEMONIC_MOV && p.o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && p.o[0].reg.value == base) {
                if (p.o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) table = (uint16_t)p.o[1].imm.value.u;
                break;
            }
        }
        if (table < 0) return;
        uint16_t at = (uint16_t)(table + (o.mem.disp.has_displacement ? o.mem.disp.value : 0));
        uint32_t lowest = 0x10000;
        for (int k = 0; k < 256; ++k) {
            uint16_t p = (uint16_t)(at + 2 * k);
            if (p >= lowest || (uint32_t)p + 2 > 0x10000) break;                 // ran into the first handler
            uint32_t a = K16_LIN_C(f.seg, p);
            uint16_t t = (uint16_t)(mem[a] | mem[a + 1] << 8);
            if (t < 0x0100 || (t >= at && t < (uint16_t)(at + 2 * k + 2))) break;  // not a handler (or inside the table)
            Insn probe;
            uint32_t ta = K16_LIN_C(f.seg, t);
            if (!in_image(ta) || (mem[ta] == 0 && mem[ta + 1] == 0) || !decode(f.seg, t, probe)) break;
            if (t > at) lowest = std::min<uint32_t>(lowest, t);
            add(f.seg, t);
        }
    }

    bool dos_exit_before(const Func& f, uint16_t off) {
        auto it = f.insns.find(off);
        for (int back = 0; it != f.insns.begin() && back < 3; ++back) {
            --it;
            const Insn& p = it->second;
            if (p.d.mnemonic != ZYDIS_MNEMONIC_MOV || p.o[0].type != ZYDIS_OPERAND_TYPE_REGISTER || p.o[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) continue;
            if (p.o[0].reg.value == ZYDIS_REGISTER_AX) return ((p.o[1].imm.value.u >> 8) & 0xFF) == 0x4C;
            if (p.o[0].reg.value == ZYDIS_REGISTER_AH) return (p.o[1].imm.value.u & 0xFF) == 0x4C;
        }
        return false;
    }

    void walk(Func& f) {
        std::deque<uint16_t> work{f.off};
        std::set<uint16_t> seen;
        while (!work.empty()) {
            uint16_t off = work.front();
            work.pop_front();
            while (true) {
                if (seen.count(off)) break;
                seen.insert(off);
                Insn in;
                if (!decode(f.seg, off, in)) { log += fmt("%04X:%04X: doesn't decode\n", f.seg, off); break; }
                f.insns[off] = in;
                uint16_t next = (uint16_t)(off + in.d.length);
                auto m = in.d.mnemonic;
                bool imm = in.o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
                if (m == ZYDIS_MNEMONIC_JMP) {
                    if (imm && in.o[0].imm.is_relative) {
                        uint16_t t = (uint16_t)(next + in.o[0].imm.value.s);
                        f.labels.insert(t);
                        work.push_back(t);
                    } else if (in.o[0].type == ZYDIS_OPERAND_TYPE_POINTER) {
                        add(in.o[0].ptr.segment, (uint16_t)in.o[0].ptr.offset);
                    } else if (in.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                        std::vector<uint16_t> cases;
                        if (switch_table(f, in, cases)) {
                            f.tables[off] = cases;
                            for (uint16_t t : cases) { f.labels.insert(t); work.push_back(t); }
                        }
                    }
                    break;
                }
                if (in.d.meta.category == ZYDIS_CATEGORY_COND_BR || m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE ||
                    m == ZYDIS_MNEMONIC_LOOPNE || m == ZYDIS_MNEMONIC_JCXZ || m == ZYDIS_MNEMONIC_JECXZ) {
                    uint16_t t = (uint16_t)(next + in.o[0].imm.value.s);
                    f.labels.insert(t);
                    work.push_back(t);
                }
                if (m == ZYDIS_MNEMONIC_CALL) {
                    if (imm && in.o[0].imm.is_relative) add(f.seg, (uint16_t)(next + in.o[0].imm.value.s));
                    else if (in.o[0].type == ZYDIS_OPERAND_TYPE_POINTER) add(in.o[0].ptr.segment, (uint16_t)in.o[0].ptr.offset);
                    else if (in.o[0].type == ZYDIS_OPERAND_TYPE_MEMORY) call_table(f, off, in);
                }
                if (m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_IRET || m == ZYDIS_MNEMONIC_HLT ||
                    (m == ZYDIS_MNEMONIC_INT && in.o[0].imm.value.u == 0x20)) break;
                // int 21h with ah=4Ch (set just before) ends the program: what follows is often data (a handler table)
                if (m == ZYDIS_MNEMONIC_INT && in.o[0].imm.value.u == 0x21 && dos_exit_before(f, off)) break;
                off = next;
                f.labels.insert(off);   // (a fall-through target: cheap, and lets the emitter jump anywhere)
            }
        }
    }

    void discover() {
        while (!queue.empty()) {
            auto [s, o] = queue.front();
            queue.pop_front();
            walk(funcs[(uint64_t)s << 16 | o]);
        }
    }

    // ---- emission
    std::string reg_rd(ZydisRegister r) {
        static const char* n[] = {"c->eax", "c->ecx", "c->edx", "c->ebx", "c->esp", "c->ebp", "c->esi", "c->edi"};
        if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return n[r - ZYDIS_REGISTER_EAX];
        if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) return fmt("(%s&0xFFFFu)", n[r - ZYDIS_REGISTER_AX]);
        if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL) return fmt("(%s&0xFFu)", n[r - ZYDIS_REGISTER_AL]);
        if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) return fmt("((%s>>8)&0xFFu)", n[r - ZYDIS_REGISTER_AH]);
        int s = sreg(r);
        if (s >= 0) return fmt("(uint32_t)c->sr[%d]", s);
        return "";
    }
    static int sreg(ZydisRegister r) {
        switch (r) {
        case ZYDIS_REGISTER_ES: return 0; case ZYDIS_REGISTER_CS: return 1; case ZYDIS_REGISTER_SS: return 2;
        case ZYDIS_REGISTER_DS: return 3; case ZYDIS_REGISTER_FS: return 4; case ZYDIS_REGISTER_GS: return 5;
        default: return -1;
        }
    }
    std::string reg_wr(ZydisRegister r, const std::string& v) {
        static const char* n[] = {"c->eax", "c->ecx", "c->edx", "c->ebx", "c->esp", "c->ebp", "c->esi", "c->edi"};
        if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return fmt("%s=(uint32_t)(%s);", n[r - ZYDIS_REGISTER_EAX], v.c_str());
        if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) { const char* x = n[r - ZYDIS_REGISTER_AX]; return fmt("%s=(%s&0xFFFF0000u)|((uint32_t)(%s)&0xFFFFu);", x, x, v.c_str()); }
        if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL) { const char* x = n[r - ZYDIS_REGISTER_AL]; return fmt("%s=(%s&0xFFFFFF00u)|((uint32_t)(%s)&0xFFu);", x, x, v.c_str()); }
        if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) { const char* x = n[r - ZYDIS_REGISTER_AH]; return fmt("%s=(%s&0xFFFF00FFu)|(((uint32_t)(%s)&0xFFu)<<8);", x, x, v.c_str()); }
        int s = sreg(r);
        if (s >= 0) return fmt("c->sr[%d]=(uint16_t)(%s);", s, v.c_str());
        return "/*?reg*/;";
    }
    std::string ea(const ZydisDecodedOperand& o) {
        std::string e;
        auto addp = [&](const std::string& s) { if (!e.empty()) e += "+"; e += s; };
        if (o.mem.base != ZYDIS_REGISTER_NONE) addp(reg_rd(o.mem.base));
        if (o.mem.index != ZYDIS_REGISTER_NONE) addp(o.mem.scale > 1 ? fmt("%s*%u", reg_rd(o.mem.index).c_str(), o.mem.scale) : reg_rd(o.mem.index));
        if (dyn_disp && o.mem.disp.has_displacement)   // patched by the program itself
            addp(dyn_disp_size == 8 ? fmt("(uint32_t)(int32_t)(int8_t)rd8(0x%05Xu)", dyn_disp) : fmt("(uint32_t)rd16(0x%05Xu)", dyn_disp));
        else if (o.mem.disp.has_displacement || e.empty()) addp(fmt("0x%Xu", (uint32_t)o.mem.disp.value));
        int s = sreg(o.mem.segment);
        if (s < 0) s = 3;
        bool a32 = o.mem.base >= ZYDIS_REGISTER_EAX && o.mem.base <= ZYDIS_REGISTER_EDI;
        return fmt("K16_LIN(c->sr[%d],%s(%s))", s, a32 ? "(uint32_t)" : "(uint16_t)", e.c_str());
    }
    static int width(const ZydisDecodedOperand& o) { return o.size / 8; }
    std::string rd(const ZydisDecodedOperand& o) {
        switch (o.type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: return reg_rd(o.reg.value);
        case ZYDIS_OPERAND_TYPE_IMMEDIATE: {
            int which = 0;   // the instruction's first or second immediate
            if (cur_ops) for (const ZydisDecodedOperand* q = cur_ops; q < &o; ++q) if (q->type == ZYDIS_OPERAND_TYPE_IMMEDIATE) which = 1;
            if (dyn_imm[which]) {   // patched by the program itself: read it from memory
                uint32_t a = dyn_imm[which];
                if (dyn_imm_size[which] == 8) return o.imm.is_signed && o.size > 8 ? fmt("((uint32_t)(int32_t)(int8_t)rd8(0x%05Xu))", a) : fmt("((uint32_t)rd8(0x%05Xu))", a);
                if (dyn_imm_size[which] == 16) return o.imm.is_signed && o.size > 16 ? fmt("((uint32_t)(int32_t)(int16_t)rd16(0x%05Xu))", a) : fmt("((uint32_t)rd16(0x%05Xu))", a);
                return fmt("((uint32_t)rd32(0x%05Xu))", a);
            }
        }
            // a sign-extended byte (83 /7 ib, 6A ib...) counts at the operation's width, which the helpers mask to
            if (o.imm.is_signed && o.size < 32) return fmt("0x%Xu", (uint32_t)o.imm.value.s);
            return fmt("0x%Xu", (uint32_t)(o.imm.value.u & (o.size >= 32 ? 0xFFFFFFFFull : (1ull << o.size) - 1)));
        case ZYDIS_OPERAND_TYPE_MEMORY: {
            int w = width(o);
            return fmt("rd%d(%s)", w == 1 ? 8 : w == 2 ? 16 : 32, ea(o).c_str());
        }
        default: return "0u";
        }
    }
    std::string wr(const ZydisDecodedOperand& o, const std::string& v) {
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) return reg_wr(o.reg.value, v);
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            int w = width(o);
            return fmt("wr%d(%s,%s);", w == 1 ? 8 : w == 2 ? 16 : 32, ea(o).c_str(), v.c_str());
        }
        return "/*?dst*/;";
    }
    // a memory operand read and written: its address computed once
    std::string rmw(const ZydisDecodedOperand& o, const std::string& fn) {   // fn(old) -> new, with "X" for old
        if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) {
            std::string e = fn;
            size_t p;
            while ((p = e.find("@X")) != std::string::npos) e.replace(p, 2, rd(o));
            return wr(o, e);
        }
        int w = width(o);
        const char* b = w == 1 ? "8" : w == 2 ? "16" : "32";
        std::string e = fn;
        size_t p;
        std::string old = fmt("rd%s(m_)", b);
        while ((p = e.find("@X")) != std::string::npos) e.replace(p, 2, old);
        return fmt("{uint32_t m_=%s;wr%s(m_,%s);}", ea(o).c_str(), b, e.c_str());
    }

    std::string target_name(uint16_t seg, uint16_t off) { return fmt("f_%04X_%04X", seg, off); }

    std::string emit_insn(Func& f, const Insn& i, std::set<std::string>& decls) {
        cur_ops = i.o;
        dyn_imm[0] = dyn_imm[1] = dyn_disp = 0;
        if (!smc.empty()) {
            uint32_t at = K16_LIN_C(f.seg, i.off);
            for (int k = 0; k < 2; ++k)
                if (i.d.raw.imm[k].size && !i.d.raw.imm[k].is_relative && touches_smc(at + i.d.raw.imm[k].offset, i.d.raw.imm[k].size / 8)) {
                    dyn_imm[k] = at + i.d.raw.imm[k].offset; dyn_imm_size[k] = i.d.raw.imm[k].size; ++smc_operands;
                }
            if (i.d.raw.disp.size && touches_smc(at + i.d.raw.disp.offset, i.d.raw.disp.size / 8)) {
                dyn_disp = at + i.d.raw.disp.offset; dyn_disp_size = i.d.raw.disp.size; ++smc_operands;
            }
        }
        const auto& d = i.d;
        const ZydisDecodedOperand* o = i.o;
        uint16_t next = (uint16_t)(i.off + d.length);
        int w = o[0].size / 8;
        auto m = d.mnemonic;
        std::string W = std::to_string(w ? w : 2);
        bool rep = d.attributes & ZYDIS_ATTRIB_HAS_REP, repe = d.attributes & ZYDIS_ATTRIB_HAS_REPE, repne = d.attributes & ZYDIS_ATTRIB_HAS_REPNE;
        auto lin_self = fmt("0x%05Xu", K16_LIN_C(f.seg, i.off));
        auto unimpl = [&](const char* what) { return fmt("k16_unimpl(c,%s,\"%s\");return;", lin_self.c_str(), what); };
        switch (m) {
        case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_BOUND: return ";";
        case ZYDIS_MNEMONIC_MOV:
            return wr(o[0], rd(o[1]));
        case ZYDIS_MNEMONIC_MOVZX: return wr(o[0], rd(o[1]));
        case ZYDIS_MNEMONIC_MOVSX: {
            int sw = o[1].size;
            return wr(o[0], fmt("(uint32_t)(int32_t)(%s)(%s)", sw == 8 ? "int8_t" : "int16_t", rd(o[1]).c_str()));
        }
        case ZYDIS_MNEMONIC_LEA: {
            std::string e;
            auto addp = [&](const std::string& s) { if (!e.empty()) e += "+"; e += s; };
            if (o[1].mem.base != ZYDIS_REGISTER_NONE) addp(reg_rd(o[1].mem.base));
            if (o[1].mem.index != ZYDIS_REGISTER_NONE) addp(o[1].mem.scale > 1 ? fmt("%s*%u", reg_rd(o[1].mem.index).c_str(), o[1].mem.scale) : reg_rd(o[1].mem.index));
            if (o[1].mem.disp.has_displacement || e.empty()) addp(fmt("0x%Xu", (uint32_t)o[1].mem.disp.value));
            return wr(o[0], "(" + e + ")");
        }
        case ZYDIS_MNEMONIC_XCHG:
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY || o[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const ZydisDecodedOperand& mo = o[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? o[0] : o[1];
                const ZydisDecodedOperand& ro = o[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? o[1] : o[0];
                return fmt("{uint32_t m_=%s;uint32_t t_=rd%d(m_);wr%d(m_,%s);%s}", ea(mo).c_str(), mo.size, mo.size, rd(ro).c_str(), reg_wr(ro.reg.value, "t_").c_str());
            }
            return fmt("{uint32_t t_=%s;%s%s}", rd(o[0]).c_str(), wr(o[0], rd(o[1])).c_str(), wr(o[1], "t_").c_str());
        case ZYDIS_MNEMONIC_PUSH: {
            std::string v = o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && o[0].reg.value == ZYDIS_REGISTER_SP ? "(c->esp&0xFFFFu)" : rd(o[0]);
            return o[0].size == 32 ? fmt("k16_push32(c,%s);", v.c_str()) : fmt("k16_push16(c,%s);", v.c_str());
        }
        case ZYDIS_MNEMONIC_POP:
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY) return fmt("{uint32_t v_=k16_pop%d(c);%s}", o[0].size == 32 ? 32 : 16, wr(o[0], "v_").c_str());
            return fmt("{uint32_t v_=k16_pop%d(c);%s}", o[0].size == 32 ? 32 : 16, wr(o[0], "v_").c_str());
        case ZYDIS_MNEMONIC_PUSHA: return "{uint32_t s_=c->esp&0xFFFFu;k16_push16(c,c->eax);k16_push16(c,c->ecx);k16_push16(c,c->edx);k16_push16(c,c->ebx);k16_push16(c,s_);k16_push16(c,c->ebp);k16_push16(c,c->esi);k16_push16(c,c->edi);}";
        case ZYDIS_MNEMONIC_POPA:
            return "{c->edi=(c->edi&0xFFFF0000u)|k16_pop16(c);c->esi=(c->esi&0xFFFF0000u)|k16_pop16(c);c->ebp=(c->ebp&0xFFFF0000u)|k16_pop16(c);k16_pop16(c);"
                   "c->ebx=(c->ebx&0xFFFF0000u)|k16_pop16(c);c->edx=(c->edx&0xFFFF0000u)|k16_pop16(c);c->ecx=(c->ecx&0xFFFF0000u)|k16_pop16(c);c->eax=(c->eax&0xFFFF0000u)|k16_pop16(c);}";
        case ZYDIS_MNEMONIC_PUSHAD: return "{uint32_t s_=c->esp;k16_push32(c,c->eax);k16_push32(c,c->ecx);k16_push32(c,c->edx);k16_push32(c,c->ebx);k16_push32(c,s_);k16_push32(c,c->ebp);k16_push32(c,c->esi);k16_push32(c,c->edi);}";
        case ZYDIS_MNEMONIC_POPAD: return "{c->edi=k16_pop32(c);c->esi=k16_pop32(c);c->ebp=k16_pop32(c);k16_pop32(c);c->ebx=k16_pop32(c);c->edx=k16_pop32(c);c->ecx=k16_pop32(c);c->eax=k16_pop32(c);}";
        case ZYDIS_MNEMONIC_PUSHF: return "k16_push16(c,(c->fl&0x0FD5u)|0xF002u);";
        case ZYDIS_MNEMONIC_PUSHFD: return "k16_push32(c,(c->fl&0x0FD5u)|0x2u);";
        case ZYDIS_MNEMONIC_POPF: return "c->fl=k16_pop16(c)&0x0FD5u;if(k16_irq&&(c->fl&K16_IF))k16_irq_service(c);";
        case ZYDIS_MNEMONIC_POPFD: return "c->fl=k16_pop32(c)&0x0FD5u;";
        case ZYDIS_MNEMONIC_LAHF: return reg_wr(ZYDIS_REGISTER_AH, "(c->fl&0xD5u)|2u");
        case ZYDIS_MNEMONIC_SAHF: return "c->fl=(c->fl&~0xD5u)|((c->eax>>8)&0xD5u);";
        case ZYDIS_MNEMONIC_ADD: return rmw(o[0], fmt("k16_add(c,@X,%s,0,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_ADC: return rmw(o[0], fmt("k16_add(c,@X,%s,(c->fl&K16_CF)?1u:0u,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_SUB: return rmw(o[0], fmt("k16_sub(c,@X,%s,0,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_SBB: return rmw(o[0], fmt("k16_sub(c,@X,%s,(c->fl&K16_CF)?1u:0u,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_CMP: return fmt("k16_sub(c,%s,%s,0,%d);", rd(o[0]).c_str(), rd(o[1]).c_str(), w);
        case ZYDIS_MNEMONIC_AND: return rmw(o[0], fmt("k16_logic(c,@X&%s,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_OR: return rmw(o[0], fmt("k16_logic(c,@X|%s,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_XOR: return rmw(o[0], fmt("k16_logic(c,@X^%s,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_TEST: return fmt("k16_logic(c,%s&%s,%d);", rd(o[0]).c_str(), rd(o[1]).c_str(), w);
        case ZYDIS_MNEMONIC_INC: return rmw(o[0], fmt("k16_inc(c,@X,%d)", w));
        case ZYDIS_MNEMONIC_DEC: return rmw(o[0], fmt("k16_dec(c,@X,%d)", w));
        case ZYDIS_MNEMONIC_NEG: return rmw(o[0], fmt("k16_sub(c,0,@X,0,%d)", w));
        case ZYDIS_MNEMONIC_NOT: return rmw(o[0], fmt("(~@X)&0x%Xu", w == 1 ? 0xFF : w == 2 ? 0xFFFF : 0xFFFFFFFFu));
        case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR:
        case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
            int op = m == ZYDIS_MNEMONIC_ROL ? 0 : m == ZYDIS_MNEMONIC_ROR ? 1 : m == ZYDIS_MNEMONIC_RCL ? 2 : m == ZYDIS_MNEMONIC_RCR ? 3 : m == ZYDIS_MNEMONIC_SHL ? 4 : m == ZYDIS_MNEMONIC_SHR ? 5 : 7;
            std::string n = d.operand_count_visible > 1 ? rd(o[1]) : "1u";
            return rmw(o[0], fmt("k16_shift(c,%d,@X,(%s)&31u,%d)", op, n.c_str(), w));
        }
        case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
            bool l = m == ZYDIS_MNEMONIC_SHLD;
            int bits = o[0].size;
            return rmw(o[0], fmt("({uint32_t n_=(%s)&31u,a_=@X,b_=%s,r_=a_;if(n_){r_=%s;r_&=0x%Xu;k16_szp(c,r_,%d);c->fl=(c->fl&~K16_CF)|((%s)&1u?K16_CF:0u);}r_;})",
                rd(o[2]).c_str(), rd(o[1]).c_str(),
                l ? fmt("(uint32_t)(((uint64_t)a_<<n_)|((uint64_t)b_>>(%d-n_)))", bits).c_str() : fmt("(uint32_t)(((uint64_t)a_>>n_)|((uint64_t)b_<<(%d-n_)))", bits).c_str(),
                bits == 16 ? 0xFFFF : 0xFFFFFFFFu, bits / 8, l ? fmt("a_>>(%d-n_)", bits).c_str() : "a_>>(n_-1)"));
        }
        case ZYDIS_MNEMONIC_MUL: case ZYDIS_MNEMONIC_IMUL:
            if (d.operand_count_visible == 1) {
                bool s = m == ZYDIS_MNEMONIC_IMUL;
                std::string v = rd(o[0]);
                if (w == 1) return fmt("{uint32_t r_=%s;%s int ov_=%s;c->fl=(c->fl&~(K16_CF|K16_OF))|(ov_?K16_CF|K16_OF:0u);}",
                    s ? fmt("(uint32_t)((int32_t)(int8_t)c->eax*(int32_t)(int8_t)(%s))", v.c_str()).c_str() : fmt("(c->eax&0xFFu)*(%s)", v.c_str()).c_str(),
                    reg_wr(ZYDIS_REGISTER_AX, "r_").c_str(), s ? "(int32_t)(int16_t)r_!=(int32_t)(int8_t)r_" : "(r_&0xFF00u)!=0");
                if (w == 2) return fmt("{uint32_t r_=%s;%s%s int ov_=%s;c->fl=(c->fl&~(K16_CF|K16_OF))|(ov_?K16_CF|K16_OF:0u);}",
                    s ? fmt("(uint32_t)((int32_t)(int16_t)c->eax*(int32_t)(int16_t)(%s))", v.c_str()).c_str() : fmt("(c->eax&0xFFFFu)*(%s)", v.c_str()).c_str(),
                    reg_wr(ZYDIS_REGISTER_AX, "r_").c_str(), reg_wr(ZYDIS_REGISTER_DX, "r_>>16").c_str(), s ? "(int32_t)r_!=(int32_t)(int16_t)r_" : "(r_>>16)!=0");
                return fmt("{uint64_t r_=%s;c->eax=(uint32_t)r_;c->edx=(uint32_t)(r_>>32);int ov_=%s;c->fl=(c->fl&~(K16_CF|K16_OF))|(ov_?K16_CF|K16_OF:0u);}",
                    s ? fmt("(uint64_t)((int64_t)(int32_t)c->eax*(int64_t)(int32_t)(%s))", v.c_str()).c_str() : fmt("(uint64_t)c->eax*(%s)", v.c_str()).c_str(),
                    s ? "(int64_t)r_!=(int64_t)(int32_t)r_" : "(r_>>32)!=0");
            } else {
                std::string a = d.operand_count_visible == 3 ? rd(o[1]) : rd(o[0]);
                std::string b = d.operand_count_visible == 3 ? rd(o[2]) : rd(o[1]);
                const char* t = w == 2 ? "int16_t" : "int32_t";
                return fmt("{int64_t r_=(int64_t)(%s)(%s)*(int64_t)(%s)(%s);%s int ov_=r_!=(int64_t)(%s)r_;c->fl=(c->fl&~(K16_CF|K16_OF))|(ov_?K16_CF|K16_OF:0u);}",
                    t, a.c_str(), t, b.c_str(), wr(o[0], "(uint32_t)r_").c_str(), t);
            }
        case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: {
            bool s = m == ZYDIS_MNEMONIC_IDIV;
            std::string v = rd(o[0]);
            if (w == 1) return s
                ? fmt("{int32_t d_=(int8_t)(%s);int32_t n_=(int16_t)c->eax;if(!d_){k16_int(c,0,0x%X);}else{int32_t q_=n_/d_,r_=n_%%d_;%s%s}}", v.c_str(), next, reg_wr(ZYDIS_REGISTER_AL, "(uint32_t)q_").c_str(), reg_wr(ZYDIS_REGISTER_AH, "(uint32_t)r_").c_str())
                : fmt("{uint32_t d_=%s;uint32_t n_=c->eax&0xFFFFu;if(!d_){k16_int(c,0,0x%X);}else{%s%s}}", v.c_str(), next, reg_wr(ZYDIS_REGISTER_AL, "n_/d_").c_str(), reg_wr(ZYDIS_REGISTER_AH, "n_%d_").c_str());
            if (w == 2) return s
                ? fmt("{int32_t d_=(int16_t)(%s);int32_t n_=(int32_t)(((c->edx&0xFFFFu)<<16)|(c->eax&0xFFFFu));if(!d_){k16_int(c,0,0x%X);}else{int32_t q_=n_/d_,r_=n_%%d_;%s%s}}", v.c_str(), next, reg_wr(ZYDIS_REGISTER_AX, "(uint32_t)q_").c_str(), reg_wr(ZYDIS_REGISTER_DX, "(uint32_t)r_").c_str())
                : fmt("{uint32_t d_=%s;uint32_t n_=((c->edx&0xFFFFu)<<16)|(c->eax&0xFFFFu);if(!d_){k16_int(c,0,0x%X);}else{%s%s}}", v.c_str(), next, reg_wr(ZYDIS_REGISTER_AX, "n_/d_").c_str(), reg_wr(ZYDIS_REGISTER_DX, "n_%d_").c_str());
            return s
                ? fmt("{int64_t d_=(int32_t)(%s);int64_t n_=(int64_t)(((uint64_t)c->edx<<32)|c->eax);if(!d_){k16_int(c,0,0x%X);}else{c->eax=(uint32_t)(n_/d_);c->edx=(uint32_t)(n_%%d_);}}", v.c_str(), next)
                : fmt("{uint64_t d_=%s;uint64_t n_=((uint64_t)c->edx<<32)|c->eax;if(!d_){k16_int(c,0,0x%X);}else{c->eax=(uint32_t)(n_/d_);c->edx=(uint32_t)(n_%%d_);}}", v.c_str(), next);
        }
        case ZYDIS_MNEMONIC_CBW: return reg_wr(ZYDIS_REGISTER_AX, "(uint32_t)(int32_t)(int8_t)c->eax");
        case ZYDIS_MNEMONIC_CWDE: return "c->eax=(uint32_t)(int32_t)(int16_t)c->eax;";
        case ZYDIS_MNEMONIC_CWD: return reg_wr(ZYDIS_REGISTER_DX, "((int16_t)c->eax<0)?0xFFFFu:0u");
        case ZYDIS_MNEMONIC_CDQ: return "c->edx=((int32_t)c->eax<0)?0xFFFFFFFFu:0u;";
        case ZYDIS_MNEMONIC_CLC: return "c->fl&=~K16_CF;";
        case ZYDIS_MNEMONIC_STC: return "c->fl|=K16_CF;";
        case ZYDIS_MNEMONIC_CMC: return "c->fl^=K16_CF;";
        case ZYDIS_MNEMONIC_CLD: return "c->fl&=~K16_DF;";
        case ZYDIS_MNEMONIC_STD: return "c->fl|=K16_DF;";
        case ZYDIS_MNEMONIC_CLI: return "c->fl&=~K16_IF;";
        case ZYDIS_MNEMONIC_STI: return "c->fl|=K16_IF;if(k16_irq)k16_irq_service(c);";
        case ZYDIS_MNEMONIC_HLT: return "k16_halt(c);";
        case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_SETNB:
        case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETNP:
        case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETZ:
            return wr(o[0], fmt("(uint32_t)k16_cond(c,%d)", d.opcode & 0xF));
        case ZYDIS_MNEMONIC_XLAT: {
            int s = sreg(o[1].mem.segment);
            return reg_wr(ZYDIS_REGISTER_AL, fmt("rd8(K16_LIN(c->sr[%d],(uint16_t)(c->ebx+(c->eax&0xFFu))))", s < 0 ? 3 : s));
        }
        case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_LES: case ZYDIS_MNEMONIC_LSS: case ZYDIS_MNEMONIC_LFS: case ZYDIS_MNEMONIC_LGS: {
            int s = m == ZYDIS_MNEMONIC_LDS ? 3 : m == ZYDIS_MNEMONIC_LES ? 0 : m == ZYDIS_MNEMONIC_LSS ? 2 : m == ZYDIS_MNEMONIC_LFS ? 4 : 5;
            int ow = o[0].size / 8;
            return fmt("{uint32_t m_=%s;uint32_t o_=rd%d(m_);c->sr[%d]=(uint16_t)rd16(m_+%d);%s}", ea(o[1]).c_str(), ow * 8, s, ow, reg_wr(o[0].reg.value, "o_").c_str());
        }
        case ZYDIS_MNEMONIC_ENTER: {
            uint32_t size = (uint32_t)o[0].imm.value.u, level = (uint32_t)o[1].imm.value.u & 31;
            if (level) return unimpl("enter with nesting");
            return fmt("{k16_push16(c,c->ebp);c->ebp=(c->ebp&0xFFFF0000u)|(c->esp&0xFFFFu);c->esp=(c->esp&0xFFFF0000u)|(uint16_t)(c->esp-%u);}", size);
        }
        case ZYDIS_MNEMONIC_LEAVE: return "c->esp=(c->esp&0xFFFF0000u)|(c->ebp&0xFFFFu);c->ebp=(c->ebp&0xFFFF0000u)|k16_pop16(c);";
        case ZYDIS_MNEMONIC_IN: return wr(o[0], fmt("k16_in(c,%s,%d)", rd(o[1]).c_str(), w));
        case ZYDIS_MNEMONIC_OUT: return fmt("k16_out(c,%s,%s,%d);", rd(o[0]).c_str(), rd(o[1]).c_str(), o[1].size / 8);
        case ZYDIS_MNEMONIC_INT: return fmt("k16_int(c,0x%Xu,0x%Xu);", (uint32_t)o[0].imm.value.u, next);
        case ZYDIS_MNEMONIC_INT3: return fmt("k16_int(c,3u,0x%Xu);", next);
        case ZYDIS_MNEMONIC_INTO: return fmt("if(c->fl&K16_OF)k16_int(c,4u,0x%Xu);", next);
        case ZYDIS_MNEMONIC_DAA: return "{uint32_t a_=c->eax&0xFFu,cf_=c->fl&K16_CF;if((a_&0xF)>9||(c->fl&K16_AF)){a_+=6;c->fl|=K16_AF;}else c->fl&=~K16_AF;if((c->eax&0xFFu)>0x99||cf_){a_+=0x60;c->fl|=K16_CF;}else c->fl&=~K16_CF;c->eax=(c->eax&~0xFFu)|(a_&0xFFu);k16_szp(c,a_,1);}";
        case ZYDIS_MNEMONIC_DAS: return "{uint32_t a_=c->eax&0xFFu,o_=a_,cf_=c->fl&K16_CF;if((a_&0xF)>9||(c->fl&K16_AF)){a_-=6;c->fl|=K16_AF;}else c->fl&=~K16_AF;if(o_>0x99||cf_){a_-=0x60;c->fl|=K16_CF;}else c->fl&=~K16_CF;c->eax=(c->eax&~0xFFu)|(a_&0xFFu);k16_szp(c,a_,1);}";
        case ZYDIS_MNEMONIC_AAA: return "{if((c->eax&0xFu)>9||(c->fl&K16_AF)){c->eax=(c->eax&0xFFFF0000u)|((c->eax+0x106u)&0xFF0Fu);c->fl|=K16_AF|K16_CF;}else{c->eax&=0xFFFFFF0Fu;c->fl&=~(K16_AF|K16_CF);}}";
        case ZYDIS_MNEMONIC_AAS: return "{if((c->eax&0xFu)>9||(c->fl&K16_AF)){c->eax=(c->eax&0xFFFF0000u)|((c->eax-6u-0x100u)&0xFF0Fu);c->fl|=K16_AF|K16_CF;}else{c->eax&=0xFFFFFF0Fu;c->fl&=~(K16_AF|K16_CF);}}";
        case ZYDIS_MNEMONIC_AAM: return fmt("{uint32_t b_=0x%Xu,a_=c->eax&0xFFu;if(!b_){k16_int(c,0,0x%X);}else{c->eax=(c->eax&0xFFFF0000u)|((a_/b_)<<8)|(a_%%b_);k16_szp(c,a_%%b_,1);}}", (uint32_t)o[0].imm.value.u, next);
        case ZYDIS_MNEMONIC_AAD: return fmt("{uint32_t a_=(((c->eax>>8)&0xFFu)*0x%Xu+(c->eax&0xFFu))&0xFFu;c->eax=(c->eax&0xFFFF0000u)|a_;k16_szp(c,a_,1);}", (uint32_t)o[0].imm.value.u);
        case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && o[1].type == ZYDIS_OPERAND_TYPE_REGISTER) return unimpl("bt on memory with a register bit");
            std::string bit = fmt("((%s)&%uu)", rd(o[1]).c_str(), o[0].size - 1);
            const char* op = m == ZYDIS_MNEMONIC_BTS ? "@X|(1u<<b_)" : m == ZYDIS_MNEMONIC_BTR ? "@X&~(1u<<b_)" : m == ZYDIS_MNEMONIC_BTC ? "@X^(1u<<b_)" : nullptr;
            std::string s = fmt("{uint32_t b_=%s;c->fl=(c->fl&~K16_CF)|(((%s)>>b_)&1u?K16_CF:0u);", bit.c_str(), rd(o[0]).c_str());
            if (op) s += rmw(o[0], op);
            return s + "}";
        }
        // string instructions
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
        case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
        case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
        case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
        case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSW: case ZYDIS_MNEMONIC_OUTSB: case ZYDIS_MNEMONIC_OUTSW: {
            // the size: the operand the instruction works on
            int sz = 1;
            for (int k = 0; k < d.operand_count; ++k) if (o[k].type == ZYDIS_OPERAND_TYPE_MEMORY) { sz = o[k].size / 8; break; }
            if (m == ZYDIS_MNEMONIC_OUTSB || m == ZYDIS_MNEMONIC_INSB) sz = 1;
            if (m == ZYDIS_MNEMONIC_OUTSW || m == ZYDIS_MNEMONIC_INSW) sz = 2;
            int srcseg = 3;
            for (int k = 0; k < d.operand_count; ++k)
                if (o[k].type == ZYDIS_OPERAND_TYPE_MEMORY && (o[k].mem.base == ZYDIS_REGISTER_SI || o[k].mem.base == ZYDIS_REGISTER_ESI)) { int s = sreg(o[k].mem.segment); if (s >= 0) srcseg = s; }
            std::string si = fmt("K16_LIN(c->sr[%d],c->esi)", srcseg), di = "K16_LIN(c->sr[0],c->edi)";
            std::string step = fmt("((c->fl&K16_DF)?(uint16_t)-%d:%du)", sz, sz);
            std::string adv_si = fmt("c->esi=(c->esi&0xFFFF0000u)|(uint16_t)(c->esi+%s);", step.c_str());
            std::string adv_di = fmt("c->edi=(c->edi&0xFFFF0000u)|(uint16_t)(c->edi+%s);", step.c_str());
            int b = sz * 8;
            std::string acc = sz == 1 ? "AL" : sz == 2 ? "AX" : "EAX";
            ZydisRegister ar = sz == 1 ? ZYDIS_REGISTER_AL : sz == 2 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_EAX;
            std::string body;
            bool cmp = false;
            switch (m) {
            case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
                body = fmt("wr%d(%s,rd%d(%s));", b, di.c_str(), b, si.c_str()) + adv_si + adv_di; break;
            case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
                body = fmt("wr%d(%s,%s);", b, di.c_str(), reg_rd(ar).c_str()) + adv_di; break;
            case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
                body = reg_wr(ar, fmt("rd%d(%s)", b, si.c_str())) + adv_si; break;
            case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
                body = fmt("k16_sub(c,rd%d(%s),rd%d(%s),0,%d);", b, si.c_str(), b, di.c_str(), sz) + adv_si + adv_di; cmp = true; break;
            case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
                body = fmt("k16_sub(c,%s,rd%d(%s),0,%d);", reg_rd(ar).c_str(), b, di.c_str(), sz) + adv_di; cmp = true; break;
            case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSW:
                body = fmt("wr%d(%s,k16_in(c,c->edx&0xFFFFu,%d));", b, di.c_str(), sz) + adv_di; break;
            default:   // outs
                body = fmt("k16_out(c,c->edx&0xFFFFu,rd%d(%s),%d);", b, si.c_str(), sz) + adv_si; break;
            }
            (void)acc;
            if (!(rep || repe || repne)) return "{" + body + "}";
            std::string stop = cmp ? (repne ? "if(c->fl&K16_ZF)break;" : "if(!(c->fl&K16_ZF))break;") : "";
            return "while(c->ecx&0xFFFFu){" + body + "c->ecx=(c->ecx&0xFFFF0000u)|(uint16_t)(c->ecx-1u);" + stop + "}";
        }
        default:
            break;
        }
        return unimpl(ZydisMnemonicGetString(m));
    }

    void emit_func(Func& f, std::string& out, std::set<std::string>& decls) {
        out += fmt("void %s(K16*c){\n", f.name().c_str());
        if (f.insns.empty()) { out += fmt("k16_unimpl(c,0x%05Xu,\"no code\");}\n", K16_LIN_C(f.seg, f.off)); return; }
        // the entry is the first instruction emitted; others follow in address order, with gotos
        out += fmt("goto L_%04X;\n", f.off);
        // K_R: where a ret went that wasn't back to its call (push address + jmp [table]: a command interpreter's
        // handlers "returning" into its loop): the call sites' next instructions, and constants naming one of its
        // instructions (an address it pushes); anywhere else: on up to its caller
        std::set<uint16_t> resume;
        for (auto& [off, in] : f.insns)
            for (unsigned k = 0; k < in.d.operand_count_visible; ++k)
                if (in.o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && !in.o[k].imm.is_relative && in.o[k].size == 16 &&
                    f.insns.count((uint16_t)in.o[k].imm.value.u) && (uint16_t)in.o[k].imm.value.u != off)
                    resume.insert((uint16_t)in.o[k].imm.value.u);
        for (auto& [off, in] : f.insns) {
            out += fmt("L_%04X:", off);
            uint16_t next = (uint16_t)(off + in.d.length);
            auto m = in.d.mnemonic;
            const ZydisDecodedOperand* o = in.o;
            std::string body;
            auto jump = [&](uint16_t t) -> std::string {
                std::string poll = t <= off ? "if(k16_irq&&(c->fl&K16_IF))k16_irq_service(c);" : "";
                if (f.insns.count(t)) return poll + fmt("goto L_%04X;", t);
                return poll + fmt("k16_jmp(c,0x%04Xu,0x%04Xu);goto K_R;", f.seg, t);
            };
            auto fall = [&]() -> std::string {
                if (f.insns.count(next)) return "";   // the next one follows (address order) or is reached by goto below
                return fmt("k16_jmp(c,0x%04Xu,0x%04Xu);goto K_R;", f.seg, next);
            };
            if (m == ZYDIS_MNEMONIC_JMP) {
                if (o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) body = jump((uint16_t)(next + o[0].imm.value.s));
                else if (o[0].type == ZYDIS_OPERAND_TYPE_POINTER) {
                    decls.insert(target_name(o[0].ptr.segment, (uint16_t)o[0].ptr.offset));
                    body = fmt("c->sr[1]=0x%04Xu;%s(c);return;", o[0].ptr.segment, target_name(o[0].ptr.segment, (uint16_t)o[0].ptr.offset).c_str());
                } else if (f.tables.count(off)) {
                    body = fmt("switch(%s){", rd(o[0]).c_str());
                    std::set<uint16_t> done;
                    for (uint16_t t : f.tables[off]) if (done.insert(t).second) body += fmt("case 0x%04Xu:goto L_%04X;", t, t);
                    body += fmt("default:k16_jmp(c,c->sr[1],%s);goto K_R;}", rd(o[0]).c_str());
                } else if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && o[0].size == 32) {   // jmp far [mem]
                    body = fmt("{uint32_t m_=%s;uint32_t o_=rd16(m_),s_=rd16(m_+2);k16_jmp(c,s_,o_);goto K_R;}", ea(o[0]).c_str());
                } else {
                    body = fmt("k16_jmp(c,c->sr[1],%s);goto K_R;", rd(o[0]).c_str());
                }
            } else if (in.d.meta.category == ZYDIS_CATEGORY_COND_BR && m != ZYDIS_MNEMONIC_LOOP && m != ZYDIS_MNEMONIC_LOOPE && m != ZYDIS_MNEMONIC_LOOPNE) {
                uint16_t t = (uint16_t)(next + o[0].imm.value.s);
                if (m == ZYDIS_MNEMONIC_JCXZ) body = fmt("if(!(c->ecx&0xFFFFu)){%s}", jump(t).c_str());
                else if (m == ZYDIS_MNEMONIC_JECXZ) body = fmt("if(!c->ecx){%s}", jump(t).c_str());
                else body = fmt("if(k16_cond(c,%d)){%s}", condcode(m), jump(t).c_str());
                body += fall();
            } else if (m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE || m == ZYDIS_MNEMONIC_LOOPNE) {
                uint16_t t = (uint16_t)(next + o[0].imm.value.s);
                std::string cnd = m == ZYDIS_MNEMONIC_LOOP ? "" : m == ZYDIS_MNEMONIC_LOOPE ? "&&(c->fl&K16_ZF)" : "&&!(c->fl&K16_ZF)";
                body = fmt("c->ecx=(c->ecx&0xFFFF0000u)|(uint16_t)(c->ecx-1u);if((c->ecx&0xFFFFu)%s){%s}", cnd.c_str(), jump(t).c_str()) + fall();
            } else if (m == ZYDIS_MNEMONIC_CALL) {
                if (o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    uint16_t t = (uint16_t)(next + o[0].imm.value.s);
                    decls.insert(target_name(f.seg, t));
                    body = fmt("k16_push16(c,0x%04Xu);%s(c);", next, target_name(f.seg, t).c_str());
                } else if (o[0].type == ZYDIS_OPERAND_TYPE_POINTER) {
                    decls.insert(target_name(o[0].ptr.segment, (uint16_t)o[0].ptr.offset));
                    body = fmt("k16_push16(c,c->sr[1]);k16_push16(c,0x%04Xu);c->sr[1]=0x%04Xu;%s(c);", next, o[0].ptr.segment,
                               target_name(o[0].ptr.segment, (uint16_t)o[0].ptr.offset).c_str());
                } else if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && o[0].size == 32) {   // call far [mem]
                    body = fmt("{uint32_t m_=%s;uint32_t o_=rd16(m_),s_=rd16(m_+2);k16_call_far(c,s_,o_,0x%04Xu);}", ea(o[0]).c_str(), next);
                } else {
                    body = fmt("k16_call_near(c,%s,0x%04Xu);", rd(o[0]).c_str(), next);
                }
                body += fmt("if(c->ret_ip!=0x%04Xu)goto K_R;", next);   // (its ret went somewhere else)
                resume.insert(next);
                body += fall();
            } else if (m == ZYDIS_MNEMONIC_RET) {
                uint32_t n = in.d.operand_count_visible ? (uint32_t)o[0].imm.value.u : 0;
                bool far = in.d.opcode == 0xCA || in.d.opcode == 0xCB;
                body = far ? "c->ret_ip=k16_pop16(c);c->sr[1]=(uint16_t)k16_pop16(c);" : "c->ret_ip=k16_pop16(c);";
                if (n) body += fmt("c->esp=(c->esp&0xFFFF0000u)|(uint16_t)(c->esp+%u);", n);
                body += "return;";
            } else if (m == ZYDIS_MNEMONIC_IRET || m == ZYDIS_MNEMONIC_IRETD) {
                body = "c->ret_ip=k16_pop16(c);c->sr[1]=(uint16_t)k16_pop16(c);c->fl=k16_pop16(c)&0x0FD5u;return;";
            } else if (m == ZYDIS_MNEMONIC_INT && o[0].imm.value.u == 0x20) {
                body = fmt("k16_int(c,0x20u,0x%04Xu);return;", next);
            } else {
                body = emit_insn(f, in, decls) + fall();
            }
            out += body + "\n";
        }
        out += "K_R:switch(c->ret_ip){";
        for (uint16_t r : resume) if (f.insns.count(r)) out += fmt("case 0x%04Xu:goto L_%04X;", r, r);
        out += "default:return;}\n}\n";
    }
    static int condcode(ZydisMnemonic m) {
        switch (m) {
        case ZYDIS_MNEMONIC_JO: return 0; case ZYDIS_MNEMONIC_JNO: return 1; case ZYDIS_MNEMONIC_JB: return 2; case ZYDIS_MNEMONIC_JNB: return 3;
        case ZYDIS_MNEMONIC_JZ: return 4; case ZYDIS_MNEMONIC_JNZ: return 5; case ZYDIS_MNEMONIC_JBE: return 6; case ZYDIS_MNEMONIC_JNBE: return 7;
        case ZYDIS_MNEMONIC_JS: return 8; case ZYDIS_MNEMONIC_JNS: return 9; case ZYDIS_MNEMONIC_JP: return 10; case ZYDIS_MNEMONIC_JNP: return 11;
        case ZYDIS_MNEMONIC_JL: return 12; case ZYDIS_MNEMONIC_JNL: return 13; case ZYDIS_MNEMONIC_JLE: return 14; default: return 15;
        }
    }
};

}  // namespace

static bool load_programs(Recomp16& r, const Recomp16Input& in, std::string& report, std::string& err) {
    for (const auto& p : in.programs) {
        std::ifstream fi(p.path, std::ios::binary);
        if (!fi) { err = "can't read " + p.path; return false; }
        std::vector<uint8_t> file((std::istreambuf_iterator<char>(fi)), {});
        bool com = p.path.size() > 4 && (p.path.substr(p.path.size() - 4) == ".COM" || p.path.substr(p.path.size() - 4) == ".com");
        K16Load l = k16_dos_load(r.mem.data(), file.data(), (uint32_t)file.size(), p.psp, com);
        if (l.err) { err = p.path + ": " + l.err; return false; }
        r.images.push_back({(uint32_t)p.psp * 16 + 0x100, (uint32_t)p.psp * 16 + 0x100 + (uint32_t)file.size()});
        r.add(l.cs, l.ip);
        report += fmt("%s: PSP %04X, entry %04X:%04X\n", p.path.c_str(), p.psp, l.cs, l.ip);
    }
    for (auto& e : in.entries) r.add(e.first, e.second);
    return true;
}

bool recomp16(const Recomp16Input& in, const std::string& out_dir, std::string& report, std::string& err) {
    Recomp16 r;
    if (!load_programs(r, in, report, err)) return false;
    // bytes the programs patch in themselves: an instruction's operand there is read from memory when it runs (the
    // original value while installing, the patched one after), not built in as a constant
    for (auto& p : in.patches) if (r.mem[p.first] != p.second) r.smc.insert(p.first);
    r.discover();
    // emit: functions in files of ~200
    std::vector<Func*> fs;
    for (auto& kv : r.funcs) fs.push_back(&kv.second);
    size_t per = 200, nfiles = (fs.size() + per - 1) / per;
    size_t insns = 0;
    for (size_t k = 0; k < nfiles; ++k) {
        std::string body;
        std::set<std::string> decls;
        for (size_t i = k * per; i < std::min(fs.size(), (k + 1) * per); ++i) { r.emit_func(*fs[i], body, decls); insns += fs[i]->insns.size(); }
        std::string head = "#include \"k16_rt.h\"\n";
        for (auto& dn : decls) head += "void " + dn + "(K16*);\n";
        std::string path = fmt("%s/k16_funcs_%03zu.c", out_dir.c_str(), k);
        std::string all = head + body;
        std::ifstream old(path, std::ios::binary);
        std::string prev((std::istreambuf_iterator<char>(old)), {});
        if (prev != all) { std::ofstream o(path, std::ios::binary); o << all; }
    }
    // the table: every function by linear address (sorted), for indirect calls and interrupt handlers
    std::vector<std::pair<uint32_t, Func*>> byl;
    for (Func* f : fs) byl.push_back({Recomp16::K16_LIN_C(f->seg, f->off), f});
    std::sort(byl.begin(), byl.end(), [](auto& a, auto& b) { return a.first < b.first; });
    std::string t = "#include \"k16_rt.h\"\n";
    for (auto& b : byl) t += "void " + b.second->name() + "(K16*);\n";
    t += "const struct { uint32_t lin; uint16_t seg, off; K16Func fn; } k16_table[] = {\n";
    for (auto& b : byl) t += fmt("{0x%05Xu,0x%04Xu,0x%04Xu,%s},\n", b.first, b.second->seg, b.second->off, b.second->name().c_str());
    t += "};\nconst unsigned k16_table_n = sizeof k16_table / sizeof k16_table[0];\n";
    std::ofstream(out_dir + "/k16_table.c", std::ios::binary) << t;
    if (r.smc_operands) report += fmt("%zu operands are read from memory (the programs patch them in themselves)\n", r.smc_operands);
    report += fmt("%zu functions, %zu instructions\n", fs.size(), insns) + r.log;
    return true;
}

} // namespace kiln
