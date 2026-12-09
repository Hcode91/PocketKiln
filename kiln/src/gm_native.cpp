// PocketKiln - GameMaker bytecode (data.win) to C, run by the recompiled GameMaker runner
// SPDX-License-Identifier: MIT
#include "kiln/gm_native.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <vector>

namespace kiln::gm {

namespace {

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

// ------------------------------------------------------------------ recognising the interpreter loop

struct I {
    uint64_t va = 0;
    ZydisDecodedInstruction d{};
    ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT]{};
    ZydisMnemonic m() const { return d.mnemonic; }
    uint64_t next() const { return va + d.length; }
};

// x86 encoding number of a general register (any width), or -1
int gpr(ZydisRegister r) {
    if (r == ZYDIS_REGISTER_NONE) return -1;
    ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
    if (big >= ZYDIS_REGISTER_RAX && big <= ZYDIS_REGISTER_R15) return big - ZYDIS_REGISTER_RAX;
    return -1;
}
bool is_reg(const ZydisDecodedOperand& o, int r = -2) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && gpr(o.reg.value) >= 0 && (r == -2 || gpr(o.reg.value) == r); }
bool is_mem(const ZydisDecodedOperand& o) { return o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.type == ZYDIS_MEMOP_TYPE_MEM; }
int mbase(const ZydisDecodedOperand& o) { return gpr(o.mem.base); }
int midx(const ZydisDecodedOperand& o) { return gpr(o.mem.index); }
int64_t mdisp(const ZydisDecodedOperand& o) { return o.mem.disp.has_displacement ? o.mem.disp.value : 0; }
bool rip_mem(const I& i, const ZydisDecodedOperand& o, uint64_t& a) {
    // (lea's operand is an address calculation, not a memory read)
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.base != ZYDIS_REGISTER_RIP) return false;
    a = i.next() + mdisp(o);
    return true;
}
uint64_t branch_target(const I& i) { return i.next() + i.o[0].imm.value.s; }

std::vector<I> decode_range(const Pe64Image& pe, uint64_t lo, uint64_t hi) {
    static ZydisDecoder dec;
    static bool init = false;
    if (!init) { ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64); init = true; }
    std::vector<I> out;
    for (uint64_t va = lo; va < hi;) {
        const uint8_t* p = pe.ptr_va(va);
        if (!p) break;
        I i;
        i.va = va;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, p, hi - va, &i.d, i.o))) { ++va; continue; }
        out.push_back(i);
        va += i.d.length;
    }
    return out;
}

bool read_u64(const Pe64Image& pe, uint64_t va, uint64_t& v) {
    const uint8_t* p = pe.ptr_va(va);
    if (!p) return false;
    std::memcpy(&v, p, 8);
    return true;
}

// The handler table: a qword table indexed by (opcode & 0x1f), addressed as [imagebase_reg + idx*8 + disp]
// right after an "and e?x, 0x1f".
bool find_handler_table(const Pe64Image& pe, GmVm& vm) {
    const uint64_t base = pe.image_base();
    for (const auto& f : pe.functions()) {
        auto ins = decode_range(pe, base + f.begin, base + f.end);
        for (size_t k = 1; k < ins.size(); ++k) {
            const I& i = ins[k];
            int mo = -1;
            for (int n = 0; n < i.d.operand_count_visible; ++n)
                if (is_mem(i.o[n]) && i.o[n].mem.scale == 8 && midx(i.o[n]) >= 0 && mbase(i.o[n]) >= 0 && mdisp(i.o[n]) > 0x1000) mo = n;
            if (mo < 0) continue;
            bool masked = false;
            for (size_t b = k >= 4 ? k - 4 : 0; b < k; ++b)
                if (ins[b].m() == ZYDIS_MNEMONIC_AND && ins[b].o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ins[b].o[1].imm.value.u == 0x1f &&
                    gpr(ins[b].o[0].reg.value) == midx(i.o[mo])) masked = true;
            if (!masked) continue;
            uint64_t t = base + mdisp(i.o[mo]);
            bool ok = true;
            for (int n = 0; n < 32 && ok; ++n) {
                uint64_t h;
                ok = read_u64(pe, t + 8 * n, h) && h >= base && pe.ptr_va(h);
                if (ok) vm.handlers[n] = h;
            }
            if (ok) { vm.handler_table = t; return true; }
        }
    }
    return false;
}

// The fast loop: ... call HREG ; mov SP, rax ; mov [rsp+a], rax ; movsxd rX, [VM+idx] ; mov rY, [VM+handlers] ;
// mov HREG, [rY+rX*8] ; mov [rsp+b], HREG ; ... cmp byte [rip+flag], 0 ; ... je TOP. At TOP: mov eZ, [VM+pc] ;
// cmp eZ, [VM+end].
bool match_loop(const Pe64Image& pe, const std::vector<I>& ins, size_t k, GmVm& vm) {
    const I& call = ins[k];
    if (call.m() != ZYDIS_MNEMONIC_CALL || !is_reg(call.o[0]) || k + 9 >= ins.size()) return false;
    int h = gpr(call.o[0].reg.value);
    const I *a = &ins[k + 1], *b = &ins[k + 2], *ci = &ins[k + 3], *d = &ins[k + 4], *e = &ins[k + 5], *f = &ins[k + 6];
    if (a->m() != ZYDIS_MNEMONIC_MOV || !is_reg(a->o[0]) || !is_reg(a->o[1], 0)) return false;
    int sp = gpr(a->o[0].reg.value);
    if (b->m() != ZYDIS_MNEMONIC_MOV || !is_mem(b->o[0]) || mbase(b->o[0]) != 4 || !is_reg(b->o[1], 0)) return false;
    if (ci->m() != ZYDIS_MNEMONIC_MOVSXD || !is_mem(ci->o[1])) return false;
    int vmr = mbase(ci->o[1]);
    if (d->m() != ZYDIS_MNEMONIC_MOV || !is_mem(d->o[1]) || mbase(d->o[1]) != vmr) return false;
    if (e->m() != ZYDIS_MNEMONIC_MOV || !is_reg(e->o[0], h) || !is_mem(e->o[1]) || e->o[1].mem.scale != 8) return false;
    if (f->m() != ZYDIS_MNEMONIC_MOV || !is_mem(f->o[0]) || mbase(f->o[0]) != 4 || !is_reg(f->o[1], h)) return false;
    vm.h_reg = h;
    vm.sp_reg = sp;
    vm.vm_reg = vmr;
    vm.sp_spill = (int32_t)mdisp(b->o[0]);
    vm.idx_off = (int32_t)mdisp(ci->o[1]);
    vm.handlers_off = (int32_t)mdisp(d->o[1]);
    vm.h_spill = (int32_t)mdisp(f->o[0]);
    vm.ret_addr = call.next();
    // the exception check and the jump back to the top
    vm.exc_check = 0;
    for (size_t n = k + 7; n < ins.size() && n < k + 14; ++n) {
        const I& x = ins[n];
        uint64_t fl;
        if (!vm.exc_check && x.m() == ZYDIS_MNEMONIC_CMP && rip_mem(x, x.o[0], fl) && x.o[0].size == 8 &&
            x.o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && x.o[1].imm.value.u == 0) { vm.exc_check = x.va; vm.exc_flag = fl; continue; }
        if (vm.exc_check && x.m() == ZYDIS_MNEMONIC_JZ) { vm.loop_top = branch_target(x); break; }
    }
    if (!vm.exc_check || !vm.loop_top) return false;
    // the loop's top
    size_t t = 0;
    while (t < ins.size() && ins[t].va != vm.loop_top) ++t;
    if (t + 2 >= ins.size()) return false;
    const I &p0 = ins[t], &p1 = ins[t + 1];
    if (p0.m() != ZYDIS_MNEMONIC_MOV || !is_mem(p0.o[1]) || mbase(p0.o[1]) != vmr) return false;
    if (p1.m() != ZYDIS_MNEMONIC_CMP || !is_mem(p1.o[1]) || mbase(p1.o[1]) != vmr) return false;
    vm.pc_off = (int32_t)mdisp(p0.o[1]);
    vm.end_off = (int32_t)mdisp(p1.o[1]);
    // between the top and the call: the stack limit, the current instruction, the code pointer, the size table
    for (size_t n = t; n < k; ++n) {
        const I& x = ins[n];
        if (x.m() == ZYDIS_MNEMONIC_MOV && is_reg(x.o[0]) && is_mem(x.o[1]) && mbase(x.o[1]) == vmr && x.o[0].size == 64 && !vm.stack_off) {
            vm.stack_off = (int32_t)mdisp(x.o[1]);
            if (n + 1 < k && ins[n + 1].m() == ZYDIS_MNEMONIC_LEA) vm.margin = (int32_t)mdisp(ins[n + 1].o[1]);
        }
        if (x.m() == ZYDIS_MNEMONIC_MOV && is_mem(x.o[0]) && mbase(x.o[0]) == vmr && x.o[0].size == 32 && !vm.cur_off) vm.cur_off = (int32_t)mdisp(x.o[0]);
        if (x.m() == ZYDIS_MNEMONIC_ADD && is_reg(x.o[0]) && is_mem(x.o[1]) && mbase(x.o[1]) == vmr) vm.code_off = (int32_t)mdisp(x.o[1]);
        if (x.m() == ZYDIS_MNEMONIC_MOV && is_mem(x.o[1]) && x.o[1].mem.scale == 4 && midx(x.o[1]) >= 0 && mdisp(x.o[1]) == 0) vm.size_reg = mbase(x.o[1]);
    }
    // the size table's address: the last "lea SIZE_REG, [rip+x]" before the top, or right after the call
    for (size_t n = 0; n < ins.size(); ++n) {
        const I& x = ins[n];
        uint64_t a;
        if (x.m() == ZYDIS_MNEMONIC_LEA && is_reg(x.o[0], vm.size_reg) && rip_mem(x, x.o[1], a)) vm.size_table = a;
    }
    return vm.stack_off && vm.cur_off && vm.code_off && vm.margin && vm.size_reg >= 0 && vm.size_table;
}

} // namespace

bool gm_find_vm(const Pe64Image& pe, GmVm& vm, std::string& why) {
    if (!find_handler_table(pe, vm)) { why = "no bytecode handler table"; return false; }
    const uint64_t base = pe.image_base();
    for (const auto& f : pe.functions()) {
        if (f.parent) continue;
        uint64_t lo = base + f.begin, hi = base + f.end;
        // the function's chunks too: the loop and its top may be split
        for (const auto& g : pe.functions())
            if (g.parent == f.begin) hi = std::max(hi, base + g.end);
        auto ins = decode_range(pe, lo, hi);
        for (size_t k = 0; k < ins.size(); ++k) {
            GmVm cand = vm;
            if (match_loop(pe, ins, k, cand)) {
                for (int n = 0; n < 16; ++n) {
                    const uint8_t* p = pe.ptr_va(cand.size_table + 4 * n);
                    if (!p) { why = "size table outside the image"; return false; }
                    std::memcpy(&cand.sizes[n], p, 4);
                }
                vm = cand;
                return true;
            }
        }
    }
    why = "no interpreter loop";
    return false;
}

// ------------------------------------------------------------------ the bytecode as C

namespace {

uint64_t fnv(uint64_t h, uint32_t v) {
    for (int k = 0; k < 4; ++k) { h ^= (v >> (8 * k)) & 0xFF; h *= 1099511628211ull; }
    return h;
}

struct Blob {
    uint32_t file_off, length;
    std::vector<std::pair<uint32_t, uint32_t>> insns;   // (pc, word)
    uint64_t hash;
};

} // namespace

std::map<uint64_t, std::string> gm_hooks(const GmVm& vm) {
    std::map<uint64_t, std::string> h;
    h[vm.loop_top] = fmt("if(k64gm_top(c))goto L_%llX;", (unsigned long long)vm.exc_check);
    h[vm.exc_check] = "";   // (just needs a label)
    return h;
}

std::string gm_hook_decls() { return "int k64gm_top(K64* c);\n"; }

bool gm_native(const DataWin& dw, const GmVm& vm, const std::string& out_dir, GmNativeStats& st, std::string& err) {
    // whole blobs: the entry at offset 0 of each (a script's nested functions start later in the same blob)
    std::vector<Blob> blobs;
    for (const auto& e : dw.code()) {
        if (e.offset != 0 || e.length == 0) continue;
        std::vector<Insn> v;
        std::string why;
        if (!dw.decode(e, v, why)) { st.skipped++; continue; }
        Blob b{e.blob, e.length, {}, 0};
        uint64_t h = fnv(1469598103934665603ull, e.length);
        bool ok = true;
        for (const auto& in : v) {
            if (in.addr >= e.length) break;
            // the runtime's instruction length must agree with the decoder's
            uint32_t len = 4 + ((in.raw >> 30) & 1 ? vm.sizes[(in.raw >> 16) & 0xF] : 0);
            if (len != in.length) { ok = false; break; }
            b.insns.push_back({in.addr, in.raw});
            h = fnv(h, in.raw);
        }
        if (!ok || b.insns.empty()) { st.skipped++; continue; }
        b.hash = h;
        blobs.push_back(std::move(b));
    }
    st.blobs = blobs.size();
    mkdir(out_dir.c_str(), 0755);

    auto H = [](uint64_t v) { return fmt("0x%llXull", (unsigned long long)v); };
    const std::string pre =
        "/* generated by PocketKiln from the game's data.win: its bytecode as C (see kiln/src/gm_native.cpp) */\n"
        "#include \"k64_decls.h\"\n"
        "#define GM_STACK (*(uint64_t*)(vm+" + std::to_string(vm.stack_off) + ")+" + std::to_string(vm.margin) + ")\n"
        "#define GM_PC (*(int32_t*)(vm+" + std::to_string(vm.pc_off) + "))\n"
        "#define GM_CUR (*(int32_t*)(vm+" + std::to_string(vm.cur_off) + "))\n"
        "#define GM_END (*(int32_t*)(vm+" + std::to_string(vm.end_off) + "))\n"
        "#define GM_CODE (*(uint8_t**)(vm+" + std::to_string(vm.code_off) + "))\n"
        "#define GM_IDX (*(int32_t*)(vm+" + std::to_string(vm.idx_off) + "))\n"
        "#define GM_HANDLERS (*(uint64_t**)(vm+" + std::to_string(vm.handlers_off) + "))\n"
        "#define GM_EXC (*(volatile uint8_t*)" + H(vm.exc_flag) + ")\n"
        // one instruction: what the interpreter loop does for it, in a shared function so each instruction is a single
        // call (big blobs stay quick to compile). The runner may have picked a specialised handler for an instruction:
        // the usual one is called directly, others through h. Returns 0 next instruction, 1 exception thrown, 2 the
        // pc changed (a branch), 3 hand back to the interpreter (the stack needs growing), 4 the VM switched to other
        // code (a script call or return): the hook finds the native code for that.
        "int gm_step(K64* c,uint64_t vm,uint8_t* code,int32_t pc,int32_t npc,uint32_t w,uint64_t def,K64Func deff,uint64_t* spp,uint64_t* hp);\n"
        "#define GI(PC,NPC,W,DEF) I_##PC: if((s_=gm_step(c,vm,code,PC,NPC,W,0x##DEF##ull,f_##DEF,&sp,&h)))goto ex;\n"
        "#define GM_BEGIN(N) int gm_##N(K64* c,uint64_t vm,uint8_t* code,uint64_t sp,uint64_t h){int r=0,s_=0; disp: switch(GM_PC){\n"
        "";

    // one native function per distinct blob (identical bytecode, e.g. repeated small events, shares one)
    std::map<uint64_t, size_t> unique;   // hash -> index into blobs of the one emitted
    std::string cur, table;
    uint64_t cur_insns = 0;
    auto flush = [&]() -> bool {
        if (cur.empty()) return true;
        std::string name = out_dir + fmt("/gm_native_%03llu.c", (unsigned long long)st.files);
        FILE* o = std::fopen(name.c_str(), "wb");
        if (!o) { err = "can't write " + name; return false; }
        std::fwrite(pre.data(), 1, pre.size(), o);
        std::fwrite(cur.data(), 1, cur.size(), o);
        std::fclose(o);
        st.files++;
        cur.clear();
        cur_insns = 0;
        return true;
    };
    std::string decls;
    for (size_t n = 0; n < blobs.size(); ++n) {
        const Blob& b = blobs[n];
        if (unique.count(b.hash)) continue;
        unique[b.hash] = n;
        std::string fn = fmt("gm_%zu", n);
        decls += "int " + fn + "(K64* c,uint64_t vm,uint8_t* code,uint64_t sp,uint64_t h);\n";
        std::string body = fmt("GM_BEGIN(%zu)\n", n);
        for (const auto& [pc, w] : b.insns) body += fmt("case %u:goto I_%u;", pc, pc);
        body += "\ndefault:goto out;}\n";
        for (size_t k = 0; k < b.insns.size(); ++k) {
            auto [pc, w] = b.insns[k];
            uint32_t len = 4 + ((w >> 30) & 1 ? vm.sizes[(w >> 16) & 0xF] : 0);
            body += fmt("GI(%u,%u,0x%08Xu,%llX)\n", pc, pc + len, w, (unsigned long long)vm.handlers[(w >> 24) & 0x1F]);
        }
        // past the last instruction: the loop sees pc >= end and finishes
        body += "goto out;\nex: if(s_==2)goto disp; if(s_==1)r=1; if(s_==4)r=2;\nout: c->r[" + std::to_string(vm.sp_reg) + "]=sp; *(uint64_t*)(c->r[4]+" + std::to_string(vm.sp_spill) +
                ")=sp; c->r[" + std::to_string(vm.h_reg) + "]=h; *(uint64_t*)(c->r[4]+" + std::to_string(vm.h_spill) +
                ")=h; c->r[" + std::to_string(vm.size_reg) + "]=" + H(vm.size_table) + "; return r;}\n";
        cur += body;
        cur_insns += b.insns.size();
        st.instructions += b.insns.size();
        if (cur_insns >= 20000 && !flush()) return false;
    }
    if (!flush()) return false;
    st.unique = unique.size();

    // the table: blobs by (length, hash), and the hook the interpreter loop calls at its top
    std::vector<std::pair<uint64_t, size_t>> rows;
    for (const auto& b : blobs) rows.push_back({b.hash, unique[b.hash]});
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    // the step function every instruction calls lives here: this file is compiled optimised, the blob files (long
    // chains of calls and branches, slow to optimise and with little to gain) without optimisation
    std::string macros = pre.substr(pre.find("#define GM_STACK"));
    macros = macros.substr(0, macros.find("int gm_step("));
    std::string t = "/* generated by PocketKiln from the game's data.win: finding the native code for a bytecode blob */\n"
                    "#include \"k64_decls.h\"\n" + macros +
        "int gm_step(K64* c,uint64_t vm,uint8_t* code,int32_t pc,int32_t npc,uint32_t w,"
        "uint64_t def,K64Func deff,uint64_t* spp,uint64_t* hp){\n"
        " uint64_t sp=*spp,h=*hp; int32_t end_=GM_END; if(sp<GM_STACK)return 3; GM_CUR=pc; GM_PC=npc; c->r[1]=w; c->r[2]=sp;"
        " c->r[8]=(uint64_t)(code+pc+4); c->r[9]=vm; kpush64(c," + H(vm.ret_addr) + ");"
        " if(h==def)deff(c); else k64_call(c,h); *spp=c->r[0];"
        " {int32_t ix_=GM_IDX; *hp=GM_HANDLERS[ix_]; GM_IDX=ix_+1;}"
        // a call into a script switches this same VM state to the script's code (and ret switches back): then the
        // loop's top finds the native code for that
        " if(GM_EXC)return 1; if(GM_CODE!=code||GM_END!=end_)return 4; return GM_PC!=npc?2:0;}\n" + decls +
                    "typedef int (*GmFn)(K64*,uint64_t,uint8_t*,uint64_t,uint64_t);\n"
                    "static const struct { uint64_t hash; GmFn fn; } gm_blobs[] = {\n";
    for (auto& [h, n] : rows) t += fmt("{0x%llXull,gm_%zu},\n", (unsigned long long)h, n);
    t += "};\n";
    t += fmt("static const uint32_t gm_sizes[16]={");
    for (int n = 0; n < 16; ++n) t += fmt("%u,", vm.sizes[n]);
    t += "};\n";
    t += "static uint64_t gm_hash(const uint8_t* code, int32_t end) {\n"
         "    uint64_t h = 1469598103934665603ull;\n"
         "    for (int k = 0; k < 4; ++k) { h ^= ((uint32_t)end >> (8 * k)) & 0xFF; h *= 1099511628211ull; }\n"
         "    for (int32_t pc = 0; pc < end;) {\n"
         "        uint32_t w = *(const uint32_t*)(code + pc);\n"
         "        for (int k = 0; k < 4; ++k) { h ^= (w >> (8 * k)) & 0xFF; h *= 1099511628211ull; }\n"
         "        pc += 4 + ((w >> 30) & 1 ? gm_sizes[(w >> 16) & 0xF] : 0);\n"
         "    }\n"
         "    return h;\n"
         "}\n"
         "static GmFn gm_lookup(const uint8_t* code, int32_t end) {\n"
         "    uint64_t h = gm_hash(code, end);\n"
         "    size_t lo = 0, hi = sizeof gm_blobs / sizeof *gm_blobs;\n"
         "    while (lo < hi) { size_t m = (lo + hi) / 2; if (gm_blobs[m].hash < h) lo = m + 1; else hi = m; }\n"
         "    return lo < sizeof gm_blobs / sizeof *gm_blobs && gm_blobs[lo].hash == h ? gm_blobs[lo].fn : 0;\n"
         "}\n"
         "/* (code pointer, end) -> native function (0: none, run by the interpreter). A buffer can be run with different\n"
         "   ends (an entry that's a prefix of a longer one), so both are the key. */\n"
         "static struct { uint64_t code; int32_t end; GmFn fn; } gm_cache[16384];\n"
         "/* the interpreter loop's top: runs native code for whatever the VM is running, for as long as it can. Returns 1\n"
         "   when an exception was thrown (the loop's exception check runs next), else 0 (the loop carries on). */\n"
         "int k64gm_top(K64* c) {\n";
    t += fmt("    uint64_t vm = c->r[%d];\n", vm.vm_reg);
    t += "    for (;;) {\n";
    t += fmt("    uint8_t* code = *(uint8_t**)(vm + %d);\n", vm.code_off);
    t += fmt("    int32_t pc = *(int32_t*)(vm + %d), end = *(int32_t*)(vm + %d);\n", vm.pc_off, vm.end_off);
    t += "    if (pc >= end || !code) return 0;\n"
         "    size_t s = (((uint64_t)code >> 3) ^ (uint32_t)end * 2654435761u) & 16383;\n"
         "    int probes = 0;\n"
         "    while (gm_cache[s].code && (gm_cache[s].code != (uint64_t)code || gm_cache[s].end != end) && ++probes < 64) s = (s + 1) & 16383;\n"
         "    GmFn fn;\n"
         "    if (probes >= 64) fn = gm_lookup(code, end);   /* (a crowded cache: look it up every time) */\n"
         "    else {\n"
         "        if (!gm_cache[s].code) { gm_cache[s].fn = gm_lookup(code, end); gm_cache[s].end = end; gm_cache[s].code = (uint64_t)code; }\n"
         "        fn = gm_cache[s].fn;\n"
         "    }\n"
         "    if (!fn) return 0;\n";
    t += fmt("    int r = fn(c, vm, code, c->r[%d], c->r[%d]);\n", vm.sp_reg, vm.h_reg);
    t += "    if (r != 2) return r;\n    }\n}\n";
    FILE* o = std::fopen((out_dir + "/gm_native_table.c").c_str(), "wb");
    if (!o) { err = "can't write gm_native_table.c"; return false; }
    std::fwrite(t.data(), 1, t.size(), o);
    std::fclose(o);
    return true;
}

} // namespace kiln::gm
