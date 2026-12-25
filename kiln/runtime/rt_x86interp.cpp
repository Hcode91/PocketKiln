// PocketKiln runtime - x86 code that didn't exist when the game was recompiled, run by an interpreter.
// SPDX-License-Identifier: MIT
//
// Recompiling ahead of time covers the code in a game's files. Some games also make code as they run: an old Unity
// game's scripts are compiled to x86 by Mono's JIT while it plays (and Mono writes its own call trampolines the same
// way). When a call or jump lands on an address no recompiled function starts at, the code there is run here, one
// instruction at a time, on the same KCpu state the recompiled code uses, until it returns to its caller.
//
// - Calls from interpreted code to recompiled functions and to the runtime's own (imports) go through kiln_call;
//   calls to more run-time code stay in the loop (no host recursion).
// - Instructions are decoded once (Zydis) and kept by address with their bytes, which are compared before each use:
//   Mono patches its code as it goes (a trampoline's call becomes a direct call once the method is compiled).
// - Exceptions: Mono unwinds by loading a saved context (esp and all) and jumping to the handler. Each entry here
//   is a frame that knows the guest stack pointer it was entered at; a jump with the stack above that belongs to
//   an outer frame, which is found and resumed with siglongjmp (the host frames between are dropped, as the guest's
//   were).
//
// Flags are kept as an EFLAGS word (the recompiled code's lazy flags are a compile-time device).
#include "kiln_rt.h"
#include "rt_host.h"
#include "kiln/debug_switches.h"

#include <Zydis/Zydis.h>

#include <atomic>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <csignal>
#include <pthread.h>

namespace krt {

const std::vector<uint32_t>& vectored_handlers();   // rt_unity.cpp: the game's (AddVectoredExceptionHandler)
void interp_stop_point();            // rt_core.cpp: another thread may be asking this one to stop
bool interp_compiled(uint32_t va);   // rt_core.cpp: a recompiled function starts there
void* interp_seh_get();           // rt_core.cpp: the thread's list of exception landing points
void interp_seh_set(void* head);

namespace {

struct Insn {
    ZydisDecodedInstruction i;
    ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT];
    uint8_t raw[15];
    int mem = -1;   // which operand is the memory one
};

std::shared_mutex g_code_m;
std::unordered_map<uint32_t, Insn*> g_code;
std::atomic<uint64_t> g_steps{0};

const Insn* decode_at(uint32_t va) {
    static thread_local struct { uint32_t va; const Insn* in; } quick[8192];
    auto& q = quick[(va ^ (va >> 13)) & 8191];
    if (q.va == va && q.in && memcmp(KMEM + va, q.in->raw, q.in->i.length) == 0) return q.in;
    {
        std::shared_lock<std::shared_mutex> lk(g_code_m);
        auto it = g_code.find(va);
        if (it != g_code.end() && memcmp(KMEM + va, it->second->raw, it->second->i.length) == 0) { q.va = va; q.in = it->second; return q.in; }
    }
    static ZydisDecoder dec;
    static std::once_flag once;
    std::call_once(once, [] { ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32); });
    Insn* in = new Insn();
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, KMEM + va, 15, &in->i, in->o))) { delete in; return nullptr; }
    memcpy(in->raw, KMEM + va, in->i.length);
    for (int k = 0; k < in->i.operand_count; ++k)
        if (in->o[k].type == ZYDIS_OPERAND_TYPE_MEMORY && in->o[k].mem.type != ZYDIS_MEMOP_TYPE_AGEN) { in->mem = k; break; }
    std::unique_lock<std::shared_mutex> lk(g_code_m);
    g_code[va] = in;   // (a patched instruction's old decoding is left: another thread may still be reading it)
    q.va = va; q.in = in;
    return in;
}

struct Frame {
    sigjmp_buf jb;
    uint32_t esp0;       // the guest stack pointer at entry (the return address is there)
    Frame* prev;
    void* seh;           // the recompiled code's landing points at entry
    uint32_t resume;     // where to go on after an unwind lands here
    uint32_t ef;         // EFLAGS
    sigjmp_buf fault_jb;         // where a bad memory access by an instruction of this frame's lands (from the signal)
    volatile uint32_t cur;       // the instruction being run
    volatile uint32_t fault_at;  // the address it couldn't reach
};
thread_local Frame* t_frames = nullptr;
thread_local Frame* volatile t_live = nullptr;   // the frame running an instruction right now (none while it calls out)

// A bad memory access by interpreted code is the guest's own exception: managed code uses a null object and Mono
// turns the fault into a NullReferenceException through its vectored handler. The handlers are given the fault
// (EXCEPTION_POINTERS, as Windows makes them) and change the context to where the program goes on; that place is
// returned.
uint32_t deliver_fault(KCpu* c, uint32_t eip, uint32_t addr) {
    const uint32_t esp = c->esp;
    // KILN_INTERP_FAULTS=1: each one logged, with the managed method it's in when the game's Mono can say (mono_pmip)
    static const bool say = kiln_switch("KILN_INTERP_FAULTS") != nullptr;
    if (say) {
        std::string where;
        if (const GameModuleInfo* mono = game_module_named("mono.dll"))
            if (uint32_t pmip = game_module_export(*mono, "mono_pmip")) {
                c->esp = (esp - 0x2000) & ~15u;
                uint32_t str = call_guest(c, pmip, {eip}, true);
                if (str) where = gstr(str, 300);
                c->esp = esp;
            }
        log("interpreted code: access to %08X failed at %08X %s", addr, eip, where.c_str());
    }
    const uint32_t ctx = (esp - 0x1000) & ~15u, rec = ctx - 0x60, ptrs = rec - 0x10;
    memset(KMEM + ptrs, 0, 0x10 + 0x60 + 0x2D0);
    wr32(rec, 0xC0000005u); wr32(rec + 12, eip); wr32(rec + 16, 2); wr32(rec + 24, addr);
    wr32(ctx, 0x10007);
    wr32(ctx + 0x8C, 0x2B); wr32(ctx + 0x90, 0x53); wr32(ctx + 0x94, 0x2B); wr32(ctx + 0x98, 0x2B);
    wr32(ctx + 0x9C, c->edi); wr32(ctx + 0xA0, c->esi); wr32(ctx + 0xA4, c->ebx); wr32(ctx + 0xA8, c->edx); wr32(ctx + 0xAC, c->ecx);
    wr32(ctx + 0xB0, c->eax); wr32(ctx + 0xB4, c->ebp); wr32(ctx + 0xB8, eip); wr32(ctx + 0xBC, 0x23); wr32(ctx + 0xC0, 0x202);
    wr32(ctx + 0xC4, esp); wr32(ctx + 0xC8, 0x2B);
    wr32(ptrs, rec); wr32(ptrs + 4, ctx);
    for (uint32_t h : vectored_handlers()) {
        c->esp = ptrs - 16;
        uint32_t r = call_guest(c, h, {ptrs});
        if (r == 0xFFFFFFFFu) {   // EXCEPTION_CONTINUE_EXECUTION: with the context as the handler left it
            c->edi = rd32(ctx + 0x9C); c->esi = rd32(ctx + 0xA0); c->ebx = rd32(ctx + 0xA4); c->edx = rd32(ctx + 0xA8); c->ecx = rd32(ctx + 0xAC);
            c->eax = rd32(ctx + 0xB0); c->ebp = rd32(ctx + 0xB4); c->esp = rd32(ctx + 0xC4);
            return rd32(ctx + 0xB8);
        }
    }
    c->esp = esp;
    fatal("code made at run time: a memory access at %08X failed (instruction at %08X) and no handler of the game's took it", addr, eip);
}

inline uint32_t& r32(KCpu* c, ZydisRegister r) { return (&c->eax)[r - ZYDIS_REGISTER_EAX]; }
inline bool is32(ZydisRegister r) { return r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI; }
inline bool is16(ZydisRegister r) { return r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI; }
inline bool is8(ZydisRegister r) { return r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BH; }

inline uint32_t reg_get(KCpu* c, ZydisRegister r) {
    if (is32(r)) return r32(c, r);
    if (is16(r)) return (&c->eax)[r - ZYDIS_REGISTER_AX] & 0xFFFF;
    if (is8(r)) { int k = r - ZYDIS_REGISTER_AL; return k < 4 ? (&c->eax)[k] & 0xFF : ((&c->eax)[k - 4] >> 8) & 0xFF; }
    return 0;
}
inline void reg_set(KCpu* c, ZydisRegister r, uint32_t v) {
    if (is32(r)) r32(c, r) = v;
    else if (is16(r)) { uint32_t& x = (&c->eax)[r - ZYDIS_REGISTER_AX]; x = (x & 0xFFFF0000u) | (v & 0xFFFF); }
    else if (is8(r)) {
        int k = r - ZYDIS_REGISTER_AL;
        if (k < 4) { uint32_t& x = (&c->eax)[k]; x = (x & 0xFFFFFF00u) | (v & 0xFF); }
        else { uint32_t& x = (&c->eax)[k - 4]; x = (x & 0xFFFF00FFu) | ((v & 0xFF) << 8); }
    }
}
inline uint32_t ea_of(KCpu* c, const ZydisDecodedOperand& o) {
    uint32_t a = o.mem.disp.has_displacement ? (uint32_t)o.mem.disp.value : 0;
    if (o.mem.base != ZYDIS_REGISTER_NONE) a += reg_get(c, o.mem.base);
    if (o.mem.index != ZYDIS_REGISTER_NONE) a += reg_get(c, o.mem.index) * o.mem.scale;
    if (o.mem.segment == ZYDIS_REGISTER_FS) a += c->fs_base;
    return a;
}
inline int szk(int bits) { return bits == 8 ? 0 : bits == 16 ? 1 : 2; }
inline uint32_t mem_get(uint32_t a, int bits) { return bits == 8 ? rd8(a) : bits == 16 ? rd16(a) : rd32(a); }
inline void mem_set(uint32_t a, int bits, uint32_t v) { if (bits == 8) wr8(a, (uint8_t)v); else if (bits == 16) wr16(a, (uint16_t)v); else wr32(a, v); }

inline uint32_t op_get(KCpu* c, const ZydisDecodedOperand& o, uint32_t ea) {
    switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return reg_get(c, o.reg.value);
    case ZYDIS_OPERAND_TYPE_MEMORY: return mem_get(ea, o.size);
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: return (uint32_t)o.imm.value.u;
    default: return 0;
    }
}
inline void op_set(KCpu* c, const ZydisDecodedOperand& o, uint32_t ea, uint32_t v) {
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) reg_set(c, o.reg.value, v);
    else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) mem_set(ea, o.size, v);
}

// EFLAGS after the common operations
inline uint32_t f_add(int sz, uint32_t a, uint32_t b, uint32_t r) {
    uint32_t f = kzsp(sz, r), m = kmask(sz);
    if ((r & m) < (a & m)) f |= KFLAG_CF;
    if (~(a ^ b) & (a ^ r) & ksign(sz)) f |= KFLAG_OF;
    if ((a ^ b ^ r) & 0x10) f |= KFLAG_AF;
    return f;
}
inline uint32_t f_sub(int sz, uint32_t a, uint32_t b, uint32_t r) {
    uint32_t f = kzsp(sz, r), m = kmask(sz);
    if ((a & m) < (b & m)) f |= KFLAG_CF;
    if ((a ^ b) & (a ^ r) & ksign(sz)) f |= KFLAG_OF;
    if ((a ^ b ^ r) & 0x10) f |= KFLAG_AF;
    return f;
}
inline bool cond(int cc, uint32_t ef) {
    bool cf = ef & KFLAG_CF, zf = ef & KFLAG_ZF, sf = ef & KFLAG_SF, of = ef & KFLAG_OF, pf = ef & KFLAG_PF;
    switch (cc) {
    case CC_O: return of;   case CC_NO: return !of;
    case CC_B: return cf;   case CC_AE: return !cf;
    case CC_E: return zf;   case CC_NE: return !zf;
    case CC_BE: return cf || zf; case CC_A: return !cf && !zf;
    case CC_S: return sf;   case CC_NS: return !sf;
    case CC_P: return pf;   case CC_NP: return !pf;
    case CC_L: return sf != of; case CC_GE: return sf == of;
    case CC_LE: return zf || sf != of;
    default: return !zf && sf == of;
    }
}
// the condition of a jcc / setcc / cmovcc (-1: not one)
int cc_of(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_CMOVO: return CC_O;
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_CMOVNO: return CC_NO;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_CMOVB: return CC_B;
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_CMOVNB: return CC_AE;
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_CMOVZ: return CC_E;
    case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_CMOVNZ: return CC_NE;
    case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_CMOVBE: return CC_BE;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: return CC_A;
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_CMOVS: return CC_S;
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_CMOVNS: return CC_NS;
    case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_CMOVP: return CC_P;
    case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_CMOVNP: return CC_NP;
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_CMOVL: return CC_L;
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_CMOVNL: return CC_GE;
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_CMOVLE: return CC_LE;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return CC_G;
    default: return -1;
    }
}

inline int st_index(const ZydisDecodedOperand& o) { return o.reg.value - ZYDIS_REGISTER_ST0; }
inline bool is_st(const ZydisDecodedOperand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_ST0 && o.reg.value <= ZYDIS_REGISTER_ST7; }
inline bool is_xmm(const ZydisDecodedOperand& o) { return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_XMM0 && o.reg.value <= ZYDIS_REGISTER_XMM7; }
inline KXmm& xmm(KCpu* c, const ZydisDecodedOperand& o) { return c->xmm[o.reg.value - ZYDIS_REGISTER_XMM0]; }
// a float operand of an x87 instruction read from memory (real or, for the fi* forms, a whole number)
inline double fmem(const Insn& in, uint32_t ea, bool whole) {
    int bits = in.o[in.mem].size;
    if (whole) return bits == 16 ? (double)(int16_t)rd16(ea) : bits == 32 ? (double)(int32_t)rd32(ea) : (double)(int64_t)rd64(ea);
    return bits == 32 ? (double)rdf32(ea) : bits == 64 ? rdf64(ea) : kiln_ld80(ea);
}

[[noreturn]] void cant(KCpu* c, uint32_t eip, const Insn* in, const char* why) {
    char bytes[64] = "";
    for (int k = 0; k < 12; ++k) snprintf(bytes + 3 * k, 4, "%02X ", rd8(eip + k));
    fatal("code made at run time: %s at %08X (%s) [%s] eax=%08X ecx=%08X edx=%08X esp=%08X", why, eip,
          in ? ZydisMnemonicGetString(in->i.mnemonic) : "?", bytes, c->eax, c->ecx, c->edx, c->esp);
}

// x87 arithmetic: 0 add, 1 sub, 2 subr, 3 mul, 4 div, 5 divr
inline double farith(KCpu* c, int k, double a, double b) {
    switch (k) {
    case 0: return kpc(c, a + b);
    case 1: return kpc(c, a - b);
    case 2: return kpc(c, b - a);
    case 3: return kpc(c, a * b);
    case 4: return kpc(c, a / b);
    default: return kpc(c, b / a);
    }
}

}  // namespace

// Runs the code at [eip], entered as by a call (the return address is on the guest's stack), until it returns there.
void interp_run(KCpu* c, uint32_t eip) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) log("code made at run time (first at %08X): interpreted", eip);
    Frame fr;
    fr.esp0 = c->esp;
    fr.prev = t_frames;
    fr.seh = interp_seh_get();
    fr.ef = 2;
    const uint32_t ret_to = rd32(c->esp);
    t_frames = &fr;
    volatile bool faulted = false;
    if (sigsetjmp(fr.jb, 0)) {   // an unwind (an exception's handler in this frame's code) landed here
        t_frames = &fr;
        interp_seh_set(fr.seh);
        eip = fr.resume;
    }
    if (sigsetjmp(fr.fault_jb, 0)) {   // an instruction's memory access failed (jumped to from the signal's handler)
        sigset_t set;
        sigemptyset(&set); sigaddset(&set, SIGSEGV); sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        t_frames = &fr;
        faulted = true;
    }
    uint32_t ef = fr.ef;
    uint64_t steps = 0;

    // a transfer of control to [t]: true when this frame is done (the code returned to its caller)
    auto leave_or_unwind = [&](uint32_t t) -> bool {
        if (c->esp <= fr.esp0) return false;
        if (t == ret_to) return true;
        // the stack is above this frame's entry and the target isn't its caller: a frame further out owns it
        Frame* p = fr.prev;
        while (p && p->esp0 < c->esp) p = p->prev;
        if (!p) return false;   // (none: carry on here, the stack is the code's own business)
        p->resume = t;
        p->ef = ef;
        t_live = nullptr;
        g_steps.fetch_add(steps, std::memory_order_relaxed);
        siglongjmp(p->jb, 1);
    };
    // true when [t] is code the interpreter doesn't run: a recompiled function, or the runtime's own
    auto compiled = [&](uint32_t t) { return t >= 0xFFE00000u || interp_compiled(t); };

    if (faulted) {
        faulted = false;
        t_live = nullptr;
        eip = deliver_fault(c, fr.cur, fr.fault_at);
        ef = 2;
        if (leave_or_unwind(eip)) goto done;
    }
    t_live = &fr;
    for (;;) {
        fr.cur = eip;
        const Insn* inp = decode_at(eip);
        if (!inp) cant(c, eip, nullptr, "bytes that aren't an instruction");
        const Insn& in = *inp;
        const ZydisDecodedOperand* o = in.o;
        const uint32_t next = eip + in.i.length;
        const uint32_t ea = in.mem >= 0 ? ea_of(c, o[in.mem]) : 0;
        if ((++steps & 1023) == 0) interp_stop_point();
        const ZydisMnemonic m = in.i.mnemonic;
        const int bits = o[0].size, sz = szk(bits);
        const bool rep = (in.i.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;

        switch (m) {
        // ---------------------------------------------------------------- moves
        case ZYDIS_MNEMONIC_MOV:
            if (o[0].type == ZYDIS_OPERAND_TYPE_REGISTER && o[0].reg.value >= ZYDIS_REGISTER_ES && o[0].reg.value <= ZYDIS_REGISTER_GS) break;
            if (o[1].type == ZYDIS_OPERAND_TYPE_REGISTER && o[1].reg.value >= ZYDIS_REGISTER_ES && o[1].reg.value <= ZYDIS_REGISTER_GS) { op_set(c, o[0], ea, 0x23); break; }
            op_set(c, o[0], ea, op_get(c, o[1], ea));
            break;
        case ZYDIS_MNEMONIC_MOVZX: op_set(c, o[0], ea, op_get(c, o[1], ea)); break;
        case ZYDIS_MNEMONIC_MOVSX: op_set(c, o[0], ea, (uint32_t)ksext(szk(o[1].size), op_get(c, o[1], ea))); break;
        case ZYDIS_MNEMONIC_LEA: op_set(c, o[0], 0, ea_of(c, o[1])); break;
        case ZYDIS_MNEMONIC_XCHG: { uint32_t a = op_get(c, o[0], ea), b = op_get(c, o[1], ea); op_set(c, o[0], ea, b); op_set(c, o[1], ea, a); break; }
        case ZYDIS_MNEMONIC_PUSH: { uint32_t v = op_get(c, o[0], ea); if (bits == 16) { c->esp -= 2; wr16(c->esp, (uint16_t)v); } else kpush(c, o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint32_t)o[0].imm.value.s : v); break; }
        case ZYDIS_MNEMONIC_POP: { uint32_t v = kpop(c); op_set(c, o[0], in.mem >= 0 ? ea_of(c, o[in.mem]) : 0, v); break; }
        case ZYDIS_MNEMONIC_PUSHAD: { uint32_t s = c->esp; kpush(c, c->eax); kpush(c, c->ecx); kpush(c, c->edx); kpush(c, c->ebx); kpush(c, s); kpush(c, c->ebp); kpush(c, c->esi); kpush(c, c->edi); break; }
        case ZYDIS_MNEMONIC_POPAD: c->edi = kpop(c); c->esi = kpop(c); c->ebp = kpop(c); kpop(c); c->ebx = kpop(c); c->edx = kpop(c); c->ecx = kpop(c); c->eax = kpop(c); break;
        case ZYDIS_MNEMONIC_PUSHFD: kpush(c, (ef & 0x8D5u) | 0x202u | (c->df ? 0x400u : 0)); break;
        case ZYDIS_MNEMONIC_POPFD: { uint32_t v = kpop(c); ef = v & 0x8D5u; c->df = (v >> 10) & 1; break; }
        case ZYDIS_MNEMONIC_LEAVE: c->esp = c->ebp; c->ebp = kpop(c); break;
        case ZYDIS_MNEMONIC_CDQ: c->edx = (c->eax & 0x80000000u) ? 0xFFFFFFFFu : 0; break;
        case ZYDIS_MNEMONIC_CWDE: c->eax = (uint32_t)(int32_t)(int16_t)c->eax; break;
        case ZYDIS_MNEMONIC_CBW: c->eax = (c->eax & 0xFFFF0000u) | (uint16_t)(int16_t)(int8_t)c->eax; break;
        case ZYDIS_MNEMONIC_CWD: c->edx = (c->edx & 0xFFFF0000u) | ((c->eax & 0x8000) ? 0xFFFFu : 0); break;
        case ZYDIS_MNEMONIC_BSWAP: reg_set(c, o[0].reg.value, __builtin_bswap32(reg_get(c, o[0].reg.value))); break;
        case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_FWAIT: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_MFENCE:
        case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_SFENCE: case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0:
            break;
        case ZYDIS_MNEMONIC_CLD: c->df = 0; break;
        case ZYDIS_MNEMONIC_STD: c->df = 1; break;
        case ZYDIS_MNEMONIC_CLC: ef &= ~KFLAG_CF; break;
        case ZYDIS_MNEMONIC_STC: ef |= KFLAG_CF; break;
        case ZYDIS_MNEMONIC_CMC: ef ^= KFLAG_CF; break;
        case ZYDIS_MNEMONIC_SAHF: ef = (ef & ~0xD5u) | ((c->eax >> 8) & 0xD5u); break;
        case ZYDIS_MNEMONIC_LAHF: c->eax = (c->eax & 0xFFFF00FFu) | (((ef & 0xD5u) | 2u) << 8); break;
        case ZYDIS_MNEMONIC_CPUID: kiln_cpuid(c); break;
        case ZYDIS_MNEMONIC_RDTSC: { uint64_t t = kiln_rdtsc(); c->eax = (uint32_t)t; c->edx = (uint32_t)(t >> 32); break; }

        // ---------------------------------------------------------------- arithmetic and logic
        case ZYDIS_MNEMONIC_ADD: { uint32_t a = op_get(c, o[0], ea), b = op_get(c, o[1], ea), r = (a + b) & kmask(sz); op_set(c, o[0], ea, r); ef = f_add(sz, a, b, r); break; }
        case ZYDIS_MNEMONIC_SUB: { uint32_t a = op_get(c, o[0], ea), b = op_get(c, o[1], ea), r = (a - b) & kmask(sz); op_set(c, o[0], ea, r); ef = f_sub(sz, a, b, r); break; }
        case ZYDIS_MNEMONIC_CMP: { uint32_t a = op_get(c, o[0], ea), b = op_get(c, o[1], ea); ef = f_sub(sz, a, b, (a - b) & kmask(sz)); break; }
        case ZYDIS_MNEMONIC_ADC: { uint32_t f; uint32_t r = kadc(sz, op_get(c, o[0], ea), op_get(c, o[1], ea), ef & 1, &f); op_set(c, o[0], ea, r); ef = f; break; }
        case ZYDIS_MNEMONIC_SBB: { uint32_t f; uint32_t r = ksbb(sz, op_get(c, o[0], ea), op_get(c, o[1], ea), ef & 1, &f); op_set(c, o[0], ea, r); ef = f; break; }
        case ZYDIS_MNEMONIC_AND: { uint32_t r = op_get(c, o[0], ea) & op_get(c, o[1], ea); op_set(c, o[0], ea, r); ef = kzsp(sz, r); break; }
        case ZYDIS_MNEMONIC_OR: { uint32_t r = op_get(c, o[0], ea) | op_get(c, o[1], ea); op_set(c, o[0], ea, r); ef = kzsp(sz, r); break; }
        case ZYDIS_MNEMONIC_XOR: { uint32_t r = op_get(c, o[0], ea) ^ op_get(c, o[1], ea); op_set(c, o[0], ea, r); ef = kzsp(sz, r); break; }
        case ZYDIS_MNEMONIC_TEST: ef = kzsp(sz, op_get(c, o[0], ea) & op_get(c, o[1], ea)); break;
        case ZYDIS_MNEMONIC_NOT: op_set(c, o[0], ea, ~op_get(c, o[0], ea)); break;
        case ZYDIS_MNEMONIC_NEG: { uint32_t a = op_get(c, o[0], ea), r = (0 - a) & kmask(sz); op_set(c, o[0], ea, r); ef = f_sub(sz, 0, a, r); break; }
        case ZYDIS_MNEMONIC_INC: { uint32_t a = op_get(c, o[0], ea), r = (a + 1) & kmask(sz); op_set(c, o[0], ea, r); ef = (f_add(sz, a, 1, r) & ~KFLAG_CF) | (ef & KFLAG_CF); break; }
        case ZYDIS_MNEMONIC_DEC: { uint32_t a = op_get(c, o[0], ea), r = (a - 1) & kmask(sz); op_set(c, o[0], ea, r); ef = (f_sub(sz, a, 1, r) & ~KFLAG_CF) | (ef & KFLAG_CF); break; }
        case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
            uint32_t n = op_get(c, o[1], ea) & 31;
            if (!n) break;
            uint32_t v = op_get(c, o[0], ea), fx = 0;
            uint32_t r = m == ZYDIS_MNEMONIC_SHL ? kshl(sz, v, n, &fx) : m == ZYDIS_MNEMONIC_SHR ? kshr(sz, v, n, &fx) : ksar(sz, v, n, &fx);
            op_set(c, o[0], ea, r);
            ef = kzsp(sz, r) | (fx & 1) | ((fx & 2) ? KFLAG_OF : 0);
            break;
        }
        case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: {
            uint32_t n = op_get(c, o[1], ea) & 31;
            if (!n) break;
            uint32_t v = op_get(c, o[0], ea);
            uint32_t r = m == ZYDIS_MNEMONIC_ROL ? krol(sz, v, n, &ef) : m == ZYDIS_MNEMONIC_ROR ? kror(sz, v, n, &ef) : m == ZYDIS_MNEMONIC_RCL ? krcl(sz, v, n, &ef) : krcr(sz, v, n, &ef);
            op_set(c, o[0], ea, r);
            break;
        }
        case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
            uint32_t n = op_get(c, o[2], ea) & 31;
            if (!n) break;
            if (bits != 32) cant(c, eip, inp, "a 16-bit double shift");
            uint32_t fx = 0, d = op_get(c, o[0], ea), s = op_get(c, o[1], ea);
            uint32_t r = m == ZYDIS_MNEMONIC_SHLD ? kshld(d, s, n, &fx) : kshrd(d, s, n, &fx);
            op_set(c, o[0], ea, r);
            ef = kzsp(2, r) | (fx & 1) | ((fx & 2) ? KFLAG_OF : 0);
            break;
        }
        case ZYDIS_MNEMONIC_IMUL: {
            if (in.i.operand_count_visible == 1) {   // edx:eax = eax * r/m
                if (bits == 32) { int64_t p = (int64_t)(int32_t)c->eax * (int32_t)op_get(c, o[0], ea); c->eax = (uint32_t)p; c->edx = (uint32_t)(p >> 32); ef = (p != (int32_t)p) ? (KFLAG_CF | KFLAG_OF) : 0; }
                else if (bits == 16) { int32_t p = (int16_t)c->eax * (int16_t)op_get(c, o[0], ea); reg_set(c, ZYDIS_REGISTER_AX, (uint32_t)p); reg_set(c, ZYDIS_REGISTER_DX, (uint32_t)p >> 16); ef = (p != (int16_t)p) ? (KFLAG_CF | KFLAG_OF) : 0; }
                else { int32_t p = (int8_t)c->eax * (int8_t)op_get(c, o[0], ea); reg_set(c, ZYDIS_REGISTER_AX, (uint32_t)p); ef = (p != (int8_t)p) ? (KFLAG_CF | KFLAG_OF) : 0; }
            } else {
                int32_t a = ksext(sz, op_get(c, o[in.i.operand_count_visible == 3 ? 1 : 0], ea));
                int32_t b = in.i.operand_count_visible == 3 ? (int32_t)o[2].imm.value.s : ksext(sz, op_get(c, o[1], ea));
                int64_t p = (int64_t)a * b;
                op_set(c, o[0], ea, (uint32_t)p);
                ef = (p != ksext(sz, (uint32_t)p)) ? (KFLAG_CF | KFLAG_OF) : 0;
            }
            break;
        }
        case ZYDIS_MNEMONIC_MUL: {
            if (bits == 32) { uint64_t p = (uint64_t)c->eax * op_get(c, o[0], ea); c->eax = (uint32_t)p; c->edx = (uint32_t)(p >> 32); ef = c->edx ? (KFLAG_CF | KFLAG_OF) : 0; }
            else if (bits == 16) { uint32_t p = (c->eax & 0xFFFF) * op_get(c, o[0], ea); reg_set(c, ZYDIS_REGISTER_AX, p); reg_set(c, ZYDIS_REGISTER_DX, p >> 16); ef = (p >> 16) ? (KFLAG_CF | KFLAG_OF) : 0; }
            else { uint32_t p = (c->eax & 0xFF) * op_get(c, o[0], ea); reg_set(c, ZYDIS_REGISTER_AX, p); ef = (p >> 8) ? (KFLAG_CF | KFLAG_OF) : 0; }
            break;
        }
        case ZYDIS_MNEMONIC_DIV: {
            uint32_t d = op_get(c, o[0], ea);
            if (!d) cant(c, eip, inp, "a division by zero");
            if (bits == 32) { uint64_t n = ((uint64_t)c->edx << 32) | c->eax; c->eax = (uint32_t)(n / d); c->edx = (uint32_t)(n % d); }
            else if (bits == 16) { uint32_t n = ((c->edx & 0xFFFF) << 16) | (c->eax & 0xFFFF); reg_set(c, ZYDIS_REGISTER_AX, n / d); reg_set(c, ZYDIS_REGISTER_DX, n % d); }
            else { uint32_t n = c->eax & 0xFFFF; reg_set(c, ZYDIS_REGISTER_AL, n / d); reg_set(c, ZYDIS_REGISTER_AH, n % d); }
            break;
        }
        case ZYDIS_MNEMONIC_IDIV: {
            int32_t d = ksext(sz, op_get(c, o[0], ea));
            if (!d) cant(c, eip, inp, "a division by zero");
            if (bits == 32) {
                int64_t n = (int64_t)(((uint64_t)c->edx << 32) | c->eax);
                if (n == INT64_MIN && d == -1) cant(c, eip, inp, "a division that overflows");
                c->eax = (uint32_t)(n / d); c->edx = (uint32_t)(n % d);
            } else if (bits == 16) { int32_t n = (int32_t)(((c->edx & 0xFFFF) << 16) | (c->eax & 0xFFFF)); reg_set(c, ZYDIS_REGISTER_AX, (uint32_t)(n / d)); reg_set(c, ZYDIS_REGISTER_DX, (uint32_t)(n % d)); }
            else { int32_t n = (int16_t)c->eax; reg_set(c, ZYDIS_REGISTER_AL, (uint32_t)(n / d)); reg_set(c, ZYDIS_REGISTER_AH, (uint32_t)(n % d)); }
            break;
        }
        case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
            uint32_t n = op_get(c, o[1], ea);
            uint32_t a = ea;
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && o[1].type == ZYDIS_OPERAND_TYPE_REGISTER) a += ((int32_t)n >> 5) * 4;   // (a bit index past the word)
            n &= (uint32_t)bits - 1;
            uint32_t v = op_get(c, o[0], a), bit = 1u << n;
            ef = (ef & ~KFLAG_CF) | ((v & bit) ? KFLAG_CF : 0);
            if (m == ZYDIS_MNEMONIC_BTS) op_set(c, o[0], a, v | bit);
            else if (m == ZYDIS_MNEMONIC_BTR) op_set(c, o[0], a, v & ~bit);
            else if (m == ZYDIS_MNEMONIC_BTC) op_set(c, o[0], a, v ^ bit);
            break;
        }
        case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: {
            uint32_t v = op_get(c, o[1], ea) & kmask(sz);
            if (!v) { ef |= KFLAG_ZF; break; }
            ef &= ~KFLAG_ZF;
            op_set(c, o[0], ea, m == ZYDIS_MNEMONIC_BSF ? (uint32_t)__builtin_ctz(v) : 31u - (uint32_t)__builtin_clz(v));
            break;
        }
        case ZYDIS_MNEMONIC_CMPXCHG: {   // (lock or not: the runtime's guest threads aren't stopped mid-instruction by each other here)
            uint32_t acc = bits == 32 ? c->eax : reg_get(c, bits == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_AL);
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && bits == 32 && !(ea & 3)) {   // (unaligned: ARM's atomics can't)
                uint32_t expect = acc;
                bool ok = __atomic_compare_exchange_n((uint32_t*)(KMEM + ea), &expect, op_get(c, o[1], ea), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                ef = f_sub(sz, acc, expect, (acc - expect));
                if (!ok) c->eax = expect;
            } else {
                uint32_t cur = op_get(c, o[0], ea);
                ef = f_sub(sz, acc, cur, (acc - cur) & kmask(sz));
                if (cur == acc) op_set(c, o[0], ea, op_get(c, o[1], ea));
                else reg_set(c, bits == 32 ? ZYDIS_REGISTER_EAX : bits == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_AL, cur);
            }
            break;
        }
        case ZYDIS_MNEMONIC_XADD: {
            uint32_t b = op_get(c, o[1], ea), a;
            if (o[0].type == ZYDIS_OPERAND_TYPE_MEMORY && bits == 32 && !(ea & 3)) a = __atomic_fetch_add((uint32_t*)(KMEM + ea), b, __ATOMIC_SEQ_CST);
            else { a = op_get(c, o[0], ea); op_set(c, o[0], ea, (a + b) & kmask(sz)); }
            op_set(c, o[1], ea, a);
            ef = f_add(sz, a, b, (a + b) & kmask(sz));
            break;
        }

        // ---------------------------------------------------------------- strings
        case ZYDIS_MNEMONIC_MOVSB: kiln_rep_movs(c, 1, rep); break;
        case ZYDIS_MNEMONIC_MOVSW: kiln_rep_movs(c, 2, rep); break;
        case ZYDIS_MNEMONIC_MOVSD:
            if (in.i.opcode == 0xA5) { kiln_rep_movs(c, 4, rep); break; }
            // (the SSE2 movsd: a double)
            if (is_xmm(o[0]) && is_xmm(o[1])) xmm(c, o[0]).q[0] = xmm(c, o[1]).q[0];
            else if (is_xmm(o[0])) { xmm(c, o[0]).q[0] = rd64(ea); xmm(c, o[0]).q[1] = 0; }
            else wr64(ea, xmm(c, o[1]).q[0]);
            break;
        case ZYDIS_MNEMONIC_STOSB: kiln_rep_stos(c, 1, rep); break;
        case ZYDIS_MNEMONIC_STOSW: kiln_rep_stos(c, 2, rep); break;
        case ZYDIS_MNEMONIC_STOSD: kiln_rep_stos(c, 4, rep); break;
        case ZYDIS_MNEMONIC_LODSB: kiln_lods(c, 1, rep); break;
        case ZYDIS_MNEMONIC_LODSW: kiln_lods(c, 2, rep); break;
        case ZYDIS_MNEMONIC_LODSD: kiln_lods(c, 4, rep); break;
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD: {
            int size = (m == ZYDIS_MNEMONIC_CMPSB || m == ZYDIS_MNEMONIC_SCASB) ? 1 : (m == ZYDIS_MNEMONIC_SCASD) ? 4 : 2;
            bool repz = (in.i.attributes & ZYDIS_ATTRIB_HAS_REPE) != 0;
            uint32_t fa = 0, fb = 0;
            if (rep && !c->ecx) break;
            if (m == ZYDIS_MNEMONIC_CMPSB || m == ZYDIS_MNEMONIC_CMPSW) kiln_rep_cmps(c, size, rep, repz, &fa, &fb);
            else kiln_rep_scas(c, size, rep, repz, &fa, &fb);
            int s2 = size == 1 ? 0 : size == 2 ? 1 : 2;
            ef = f_sub(s2, fa, fb, (fa - fb) & kmask(s2));
            break;
        }

        // ---------------------------------------------------------------- conditions
        case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_SETZ:
        case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETNS:
        case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETLE:
        case ZYDIS_MNEMONIC_SETNLE:
            op_set(c, o[0], ea, cond(cc_of(m), ef) ? 1 : 0);
            break;
        case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVNO: case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVZ:
        case ZYDIS_MNEMONIC_CMOVNZ: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_CMOVNS:
        case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVLE:
        case ZYDIS_MNEMONIC_CMOVNLE:
            if (cond(cc_of(m), ef)) op_set(c, o[0], ea, op_get(c, o[1], ea));
            break;

        // ---------------------------------------------------------------- control
        case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JZ:
        case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_JNS:
        case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JLE:
        case ZYDIS_MNEMONIC_JNLE:
            if (cond(cc_of(m), ef)) { eip = next + (uint32_t)o[0].imm.value.s; continue; }
            break;
        case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
            if (!c->ecx) { eip = next + (uint32_t)o[0].imm.value.s; continue; }
            break;
        case ZYDIS_MNEMONIC_LOOP:
            if (--c->ecx) { eip = next + (uint32_t)o[0].imm.value.s; continue; }
            break;
        case ZYDIS_MNEMONIC_CALL: {
            uint32_t t = o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? next + (uint32_t)o[0].imm.value.s : op_get(c, o[0], ea);
            kpush(c, next);
            if (compiled(t)) {
                fr.ef = ef;
                t_live = nullptr;
                kiln_call(c, t);   // (it returns here; an unwind into this frame comes back through sigsetjmp above)
                t_live = &fr;
                eip = next;
            } else eip = t;
            continue;
        }
        case ZYDIS_MNEMONIC_JMP: {
            uint32_t t = o[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? next + (uint32_t)o[0].imm.value.s : op_get(c, o[0], ea);
            if (compiled(t)) {
                // a tail call: the function returns to whoever this code would have returned to
                uint32_t back = rd32(c->esp);
                fr.ef = ef;
                t_live = nullptr;
                kiln_call(c, t);
                t_live = &fr;
                if (leave_or_unwind(back)) goto done;
                eip = back;
                continue;
            }
            if (leave_or_unwind(t)) goto done;
            eip = t;
            continue;
        }
        case ZYDIS_MNEMONIC_RET: {
            uint32_t t = kpop(c);
            if (in.i.operand_count_visible == 1) c->esp += (uint32_t)o[0].imm.value.u;
            if (leave_or_unwind(t)) goto done;
            if (compiled(t) || t == KRET_MAGIC) cant(c, eip, inp, "a return into compiled code that isn't this code's caller");
            eip = t;
            continue;
        }
        case ZYDIS_MNEMONIC_INT3: cant(c, eip, inp, "a breakpoint");

        // ---------------------------------------------------------------- x87
        case ZYDIS_MNEMONIC_FLD: if (in.mem >= 0) kfpush(c, fmem(in, ea, false)); else { double v = *kst(c, st_index(o[0])); kfpush(c, v); } break;
        case ZYDIS_MNEMONIC_FILD: if (o[in.mem].size == 64) kfild64(c, (int64_t)rd64(ea)); else kfpush(c, fmem(in, ea, true)); break;
        case ZYDIS_MNEMONIC_FST: case ZYDIS_MNEMONIC_FSTP:
            if (in.mem >= 0) {
                int b = o[in.mem].size;
                if (b == 32) wrf32(ea, (float)*kst(c, 0)); else if (b == 64) wrf64(ea, *kst(c, 0)); else kiln_st80(ea, *kst(c, 0));
            } else { int k = st_index(o[0]); *kst(c, k) = *kst(c, 0); c->ftag |= 1u << ((c->top + k) & 7); }
            if (m == ZYDIS_MNEMONIC_FSTP) kfpop(c);
            break;
        case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FISTP: case ZYDIS_MNEMONIC_FISTTP: {
            int b = o[in.mem].size;
            double v = *kst(c, 0);
            if (m == ZYDIS_MNEMONIC_FISTTP) {
                double t = trunc(v);
                if (b == 16) wr16(ea, (t >= -32768.0 && t <= 32767.0) ? (uint16_t)(int16_t)t : 0x8000);
                else if (b == 32) wr32(ea, (t >= -2147483648.0 && t <= 2147483647.0) ? (uint32_t)(int32_t)t : 0x80000000u);
                else wr64(ea, (t >= -9223372036854775808.0 && t < 9223372036854775808.0) ? (uint64_t)(int64_t)t : 0x8000000000000000ull);
            } else if (b == 16) wr16(ea, (uint16_t)kfist16(c, v));
            else if (b == 32) wr32(ea, (uint32_t)kfist32(c, v));
            else wr64(ea, (uint64_t)kfistq(c));
            if (m != ZYDIS_MNEMONIC_FIST) kfpop(c);
            break;
        }
        case ZYDIS_MNEMONIC_FLD1: kfpush(c, 1.0); break;
        case ZYDIS_MNEMONIC_FLDZ: kfpush(c, 0.0); break;
        case ZYDIS_MNEMONIC_FLDPI: kfpush(c, 3.14159265358979323846); break;
        case ZYDIS_MNEMONIC_FLDL2E: kfpush(c, 1.44269504088896340736); break;
        case ZYDIS_MNEMONIC_FLDL2T: kfpush(c, 3.32192809488736234787); break;
        case ZYDIS_MNEMONIC_FLDLG2: kfpush(c, 0.30102999566398119521); break;
        case ZYDIS_MNEMONIC_FLDLN2: kfpush(c, 0.69314718055994530942); break;
        case ZYDIS_MNEMONIC_FADD: case ZYDIS_MNEMONIC_FSUB: case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FDIV: case ZYDIS_MNEMONIC_FDIVR:
        case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FSUBP: case ZYDIS_MNEMONIC_FSUBRP: case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FDIVRP:
        case ZYDIS_MNEMONIC_FIADD: case ZYDIS_MNEMONIC_FISUB: case ZYDIS_MNEMONIC_FISUBR: case ZYDIS_MNEMONIC_FIMUL: case ZYDIS_MNEMONIC_FIDIV: case ZYDIS_MNEMONIC_FIDIVR: {
            int k; bool pop = false, whole = false;
            switch (m) {
            case ZYDIS_MNEMONIC_FADD: k = 0; break; case ZYDIS_MNEMONIC_FADDP: k = 0; pop = true; break; case ZYDIS_MNEMONIC_FIADD: k = 0; whole = true; break;
            case ZYDIS_MNEMONIC_FSUB: k = 1; break; case ZYDIS_MNEMONIC_FSUBP: k = 1; pop = true; break; case ZYDIS_MNEMONIC_FISUB: k = 1; whole = true; break;
            case ZYDIS_MNEMONIC_FSUBR: k = 2; break; case ZYDIS_MNEMONIC_FSUBRP: k = 2; pop = true; break; case ZYDIS_MNEMONIC_FISUBR: k = 2; whole = true; break;
            case ZYDIS_MNEMONIC_FMUL: k = 3; break; case ZYDIS_MNEMONIC_FMULP: k = 3; pop = true; break; case ZYDIS_MNEMONIC_FIMUL: k = 3; whole = true; break;
            case ZYDIS_MNEMONIC_FDIV: k = 4; break; case ZYDIS_MNEMONIC_FDIVP: k = 4; pop = true; break; case ZYDIS_MNEMONIC_FIDIV: k = 4; whole = true; break;
            default: k = 5; if (m == ZYDIS_MNEMONIC_FDIVRP) pop = true; if (m == ZYDIS_MNEMONIC_FIDIVR) whole = true; break;
            }
            if (in.mem >= 0) *kst(c, 0) = farith(c, k, *kst(c, 0), fmem(in, ea, whole));
            else {
                int d = st_index(o[0]), s = st_index(o[1]);
                *kst(c, d) = farith(c, k, *kst(c, d), *kst(c, s));
            }
            c->sti_ok = 0;
            if (pop) kfpop(c);
            break;
        }
        case ZYDIS_MNEMONIC_FCHS: *kst(c, 0) = -*kst(c, 0); c->sti_ok = 0; break;
        case ZYDIS_MNEMONIC_FABS: *kst(c, 0) = fabs(*kst(c, 0)); c->sti_ok = 0; break;
        case ZYDIS_MNEMONIC_FSQRT: *kst(c, 0) = kpc(c, sqrt(*kst(c, 0))); c->sti_ok = 0; break;
        case ZYDIS_MNEMONIC_FSIN: *kst(c, 0) = sin(*kst(c, 0)); c->fsw &= ~0x0400; break;
        case ZYDIS_MNEMONIC_FCOS: *kst(c, 0) = cos(*kst(c, 0)); c->fsw &= ~0x0400; break;
        case ZYDIS_MNEMONIC_FSINCOS: { double v = *kst(c, 0); *kst(c, 0) = sin(v); kfpush(c, cos(v)); c->fsw &= ~0x0400; break; }
        case ZYDIS_MNEMONIC_FPTAN: *kst(c, 0) = tan(*kst(c, 0)); kfpush(c, 1.0); c->fsw &= ~0x0400; break;
        case ZYDIS_MNEMONIC_FPATAN: { double x = kfpop(c); *kst(c, 0) = atan2(*kst(c, 0), x); break; }
        case ZYDIS_MNEMONIC_FYL2X: { double x = kfpop(c); *kst(c, 0) = *kst(c, 0) * log2(x); break; }
        case ZYDIS_MNEMONIC_FYL2XP1: { double x = kfpop(c); *kst(c, 0) = *kst(c, 0) * log2(x + 1.0); break; }
        case ZYDIS_MNEMONIC_F2XM1: *kst(c, 0) = exp2(*kst(c, 0)) - 1.0; break;
        case ZYDIS_MNEMONIC_FSCALE: *kst(c, 0) = ldexp(*kst(c, 0), (int)trunc(*kst(c, 1))); break;
        case ZYDIS_MNEMONIC_FRNDINT: *kst(c, 0) = kfround(c, *kst(c, 0)); break;
        case ZYDIS_MNEMONIC_FPREM: *kst(c, 0) = fmod(*kst(c, 0), *kst(c, 1)); c->fsw &= ~0x4700; break;
        case ZYDIS_MNEMONIC_FPREM1: *kst(c, 0) = remainder(*kst(c, 0), *kst(c, 1)); c->fsw &= ~0x4700; break;
        case ZYDIS_MNEMONIC_FXCH: { int k = in.i.operand_count_visible ? st_index(o[0]) : 1; if (k == 0 && in.i.operand_count > 1) k = st_index(o[1]); double t = *kst(c, 0); *kst(c, 0) = *kst(c, k); *kst(c, k) = t; c->sti_ok = 0; break; }
        case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP:
        case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: {
            double b;
            if (in.mem >= 0) b = fmem(in, ea, m == ZYDIS_MNEMONIC_FICOM || m == ZYDIS_MNEMONIC_FICOMP);
            else { int k = 1; for (int q = 0; q < in.i.operand_count; ++q) if (is_st(o[q]) && st_index(o[q]) != 0) k = st_index(o[q]); b = *kst(c, k); }
            kfcc(c, *kst(c, 0), b);
            if (m == ZYDIS_MNEMONIC_FCOMP || m == ZYDIS_MNEMONIC_FUCOMP || m == ZYDIS_MNEMONIC_FICOMP) kfpop(c);
            break;
        }
        case ZYDIS_MNEMONIC_FCOMPP: case ZYDIS_MNEMONIC_FUCOMPP: kfcc(c, *kst(c, 0), *kst(c, 1)); kfpop(c); kfpop(c); break;
        case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP: {
            int k = 1; for (int q = 0; q < in.i.operand_count; ++q) if (is_st(o[q]) && st_index(o[q]) != 0) k = st_index(o[q]);
            ef = kfcomi(*kst(c, 0), *kst(c, k));
            if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) kfpop(c);
            break;
        }
        case ZYDIS_MNEMONIC_FTST: kfcc(c, *kst(c, 0), 0.0); break;
        case ZYDIS_MNEMONIC_FXAM: kfxam(c); break;
        case ZYDIS_MNEMONIC_FNSTSW: if (in.mem >= 0) wr16(ea, kfnstsw(c)); else reg_set(c, ZYDIS_REGISTER_AX, kfnstsw(c)); break;
        case ZYDIS_MNEMONIC_FNSTCW: wr16(ea, c->fcw); break;
        case ZYDIS_MNEMONIC_FLDCW: c->fcw = rd16(ea); break;
        case ZYDIS_MNEMONIC_FNINIT: c->fcw = 0x037F; c->fsw = 0; c->top = 0; c->ftag = 0; c->sti_ok = 0; break;
        case ZYDIS_MNEMONIC_FNCLEX: c->fsw &= ~0x80FFu; break;
        case ZYDIS_MNEMONIC_FFREE: c->ftag &= ~(1u << ((c->top + st_index(o[0])) & 7)); break;
        case ZYDIS_MNEMONIC_FINCSTP: c->top = (c->top + 1) & 7; break;
        case ZYDIS_MNEMONIC_FDECSTP: c->top = (c->top - 1) & 7; break;
        case ZYDIS_MNEMONIC_FNOP: break;

        // ---------------------------------------------------------------- SSE (the few a JIT uses for floats)
        case ZYDIS_MNEMONIC_MOVSS:
            if (is_xmm(o[0]) && is_xmm(o[1])) xmm(c, o[0]).d[0] = xmm(c, o[1]).d[0];
            else if (is_xmm(o[0])) { KXmm& x = xmm(c, o[0]); x.q[0] = x.q[1] = 0; x.d[0] = rd32(ea); }
            else wr32(ea, xmm(c, o[1]).d[0]);
            break;
        case ZYDIS_MNEMONIC_MOVD:
            if (is_xmm(o[0])) { KXmm& x = xmm(c, o[0]); x.q[0] = x.q[1] = 0; x.d[0] = op_get(c, o[1], ea); }
            else if (is_xmm(o[1])) op_set(c, o[0], ea, xmm(c, o[1]).d[0]);
            else cant(c, eip, inp, "an MMX move");
            break;
        case ZYDIS_MNEMONIC_MOVQ:
            if (is_xmm(o[0]) && is_xmm(o[1])) { xmm(c, o[0]).q[0] = xmm(c, o[1]).q[0]; xmm(c, o[0]).q[1] = 0; }
            else if (is_xmm(o[0])) { xmm(c, o[0]).q[0] = rd64(ea); xmm(c, o[0]).q[1] = 0; }
            else if (is_xmm(o[1])) wr64(ea, xmm(c, o[1]).q[0]);
            else cant(c, eip, inp, "an MMX move");
            break;
        case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD: case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU:
            if (is_xmm(o[0]) && is_xmm(o[1])) xmm(c, o[0]) = xmm(c, o[1]);
            else if (is_xmm(o[0])) rd128(ea, &xmm(c, o[0]));
            else wr128(ea, &xmm(c, o[1]));
            break;
        case ZYDIS_MNEMONIC_CVTTSD2SI: case ZYDIS_MNEMONIC_CVTSD2SI: {
            double v = is_xmm(o[1]) ? xmm(c, o[1]).fd[0] : rdf64(ea);
            if (m == ZYDIS_MNEMONIC_CVTSD2SI) v = nearbyint(v); else v = trunc(v);
            reg_set(c, o[0].reg.value, (v >= -2147483648.0 && v <= 2147483647.0) ? (uint32_t)(int32_t)v : 0x80000000u);
            break;
        }
        case ZYDIS_MNEMONIC_CVTTSS2SI: case ZYDIS_MNEMONIC_CVTSS2SI: {
            double v = is_xmm(o[1]) ? xmm(c, o[1]).f[0] : rdf32(ea);
            if (m == ZYDIS_MNEMONIC_CVTSS2SI) v = nearbyint(v); else v = trunc(v);
            reg_set(c, o[0].reg.value, (v >= -2147483648.0 && v <= 2147483647.0) ? (uint32_t)(int32_t)v : 0x80000000u);
            break;
        }
        case ZYDIS_MNEMONIC_CVTSI2SD: xmm(c, o[0]).fd[0] = (double)(int32_t)op_get(c, o[1], ea); break;
        case ZYDIS_MNEMONIC_CVTSI2SS: xmm(c, o[0]).f[0] = (float)(int32_t)op_get(c, o[1], ea); break;
        case ZYDIS_MNEMONIC_CVTSD2SS: xmm(c, o[0]).f[0] = (float)(is_xmm(o[1]) ? xmm(c, o[1]).fd[0] : rdf64(ea)); break;
        case ZYDIS_MNEMONIC_CVTSS2SD: xmm(c, o[0]).fd[0] = (double)(is_xmm(o[1]) ? xmm(c, o[1]).f[0] : rdf32(ea)); break;
        case ZYDIS_MNEMONIC_ADDSD: case ZYDIS_MNEMONIC_SUBSD: case ZYDIS_MNEMONIC_MULSD: case ZYDIS_MNEMONIC_DIVSD: case ZYDIS_MNEMONIC_SQRTSD: {
            double b = is_xmm(o[1]) ? xmm(c, o[1]).fd[0] : rdf64(ea); double& a = xmm(c, o[0]).fd[0];
            a = m == ZYDIS_MNEMONIC_ADDSD ? a + b : m == ZYDIS_MNEMONIC_SUBSD ? a - b : m == ZYDIS_MNEMONIC_MULSD ? a * b : m == ZYDIS_MNEMONIC_DIVSD ? a / b : sqrt(b);
            break;
        }
        case ZYDIS_MNEMONIC_ADDSS: case ZYDIS_MNEMONIC_SUBSS: case ZYDIS_MNEMONIC_MULSS: case ZYDIS_MNEMONIC_DIVSS: case ZYDIS_MNEMONIC_SQRTSS: {
            float b = is_xmm(o[1]) ? xmm(c, o[1]).f[0] : rdf32(ea); float& a = xmm(c, o[0]).f[0];
            a = m == ZYDIS_MNEMONIC_ADDSS ? a + b : m == ZYDIS_MNEMONIC_SUBSS ? a - b : m == ZYDIS_MNEMONIC_MULSS ? a * b : m == ZYDIS_MNEMONIC_DIVSS ? a / b : sqrtf(b);
            break;
        }
        case ZYDIS_MNEMONIC_COMISD: case ZYDIS_MNEMONIC_UCOMISD: ef = kfcomi(xmm(c, o[0]).fd[0], is_xmm(o[1]) ? xmm(c, o[1]).fd[0] : rdf64(ea)); break;
        case ZYDIS_MNEMONIC_COMISS: case ZYDIS_MNEMONIC_UCOMISS: ef = kfcomi(xmm(c, o[0]).f[0], is_xmm(o[1]) ? xmm(c, o[1]).f[0] : rdf32(ea)); break;
        case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR: case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDPD: case ZYDIS_MNEMONIC_PAND: {
            if (!is_xmm(o[0])) cant(c, eip, inp, "an MMX instruction");
            KXmm b; if (is_xmm(o[1])) b = xmm(c, o[1]); else rd128(ea, &b);
            KXmm& a = xmm(c, o[0]);
            bool x = m == ZYDIS_MNEMONIC_XORPS || m == ZYDIS_MNEMONIC_XORPD || m == ZYDIS_MNEMONIC_PXOR;
            a.q[0] = x ? a.q[0] ^ b.q[0] : a.q[0] & b.q[0];
            a.q[1] = x ? a.q[1] ^ b.q[1] : a.q[1] & b.q[1];
            break;
        }
        case ZYDIS_MNEMONIC_STMXCSR: wr32(ea, c->mxcsr); break;
        case ZYDIS_MNEMONIC_LDMXCSR: c->mxcsr = rd32(ea); break;

        default: cant(c, eip, inp, "an instruction the interpreter doesn't know yet");
        }
        eip = next;
    }
done:
    t_live = nullptr;
    t_frames = fr.prev;
    g_steps.fetch_add(steps, std::memory_order_relaxed);
}

// From the signal handler: a guest address couldn't be reached. If an interpreted instruction did it, its frame takes
// over (this doesn't return); otherwise false, and the fault is the crash it looks like.
bool interp_fault(uint32_t guest_addr) {
    Frame* f = t_live;
    if (!f || vectored_handlers().empty()) return false;
    f->fault_at = guest_addr;
    siglongjmp(f->fault_jb, 1);
}

uint64_t interp_steps() { return g_steps.load(std::memory_order_relaxed); }

}  // namespace krt
