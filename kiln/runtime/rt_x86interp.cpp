// PocketKiln runtime - x86 code that didn't exist when the game was recompiled, run by an interpreter.
// SPDX-License-Identifier: MIT
//
// Recompiling ahead of time covers the code in a game's files. Some games also make code as they run: an old Unity
// game's scripts are compiled to x86 by Mono's JIT while it plays (and Mono writes its own call trampolines the same
// way). When a call or jump lands on an address no recompiled function starts at, the code there is run here, on the
// same KCpu state the recompiled code uses, until it returns to its caller. On ARM64, blocks that turn out busy are
// translated to the processor's own instructions (rt_x86jit.inc).
//
// - Calls from interpreted code to recompiled functions and to the runtime's own (imports) go through kiln_call;
//   calls to more run-time code stay in the loop (no host recursion).
// - Code is decoded a block at a time (Zydis), once, into small operations with a handler each, as the 64-bit
//   runtime's does (runtime64/k64_interp.cpp); a compare and the jump after it are one operation.
// - Exceptions: Mono unwinds by loading a saved context (esp and all) and jumping to the handler. Each entry here
//   is a frame that knows the guest stack pointer it was entered at; a jump with the stack above that belongs to
//   an outer frame, which is found and resumed with siglongjmp (the host frames between are dropped, as the guest's
//   were).
//
// Flags are worked out only when something reads them, and not kept at all when nothing does.
#include "kiln_rt.h"
#include "rt_host.h"
#include "kiln/debug_switches.h"

#include <Zydis/Zydis.h>

#include <atomic>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <mutex>
#include <cstddef>
#include <unordered_map>
#include <vector>
#include <map>
#include <csignal>
#include <pthread.h>

// The busy parts are translated to the phone's own instructions (rt_x86jit.inc)
#if defined(__aarch64__)
#define KILN_JIT 1
#include <sys/mman.h>
#include <ucontext.h>
#endif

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
    int mem = -1;   // which operand is the memory one
};

std::atomic<uint64_t> g_steps{0};

struct Frame {
    sigjmp_buf jb;
    uint32_t esp0;       // the guest stack pointer at entry (the return address is there)
    Frame* prev;
    void* seh;           // the recompiled code's landing points at entry
    uint32_t resume;     // where to go on after an unwind lands here
    sigjmp_buf fault_jb;         // where a bad memory access by an instruction of this frame's lands (from the signal)
    volatile uint32_t cur;       // the instruction being run
    volatile uint32_t fault_at;  // the address it couldn't reach
#ifdef KILN_JIT
    struct JitCtx* jit = nullptr;
#endif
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

// ---------------------------------------------------------------- the general path: any one instruction, except jumps
void general(KCpu* c, const Insn& in, uint32_t eip, uint32_t& ef) {
    const Insn* inp = &in;
    const ZydisDecodedOperand* o = in.o;
    const uint32_t ea = in.mem >= 0 ? ea_of(c, o[in.mem]) : 0;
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
}

// ---------------------------------------------------------------- blocks: code decoded once, into small operations
// A run of instructions up to a jump is a block, kept by address with the bytes it was made from, which are compared
// each time it's entered: Mono patches its code as it goes (a trampoline's call becomes a direct call once the method
// is compiled), and a patched block is made again. Each operation has a handler; ones without go through general().
constexpr uint8_t NOREG = 0xFF;
struct Block;
struct Target {                  // an address control goes to
    uint32_t va = 0;
    bool out = false;            // a recompiled function, or one of the runtime's own: not interpreted
    std::atomic<void*> code{nullptr};   // (rt_x86jit.inc) where translated code goes on for it
    std::atomic<Block*> b{nullptr};
};
struct Op {
    uint16_t h = 0;
    uint8_t d = 0, s = 0;        // registers
    uint8_t base = NOREG, idx = NOREG, scale = 0, cc = 0;
    uint32_t disp = 0, imm = 0;
    uint32_t va = 0, next = 0, to = 0;   // its address, the one after it, and where a direct jump or call goes
    std::atomic<Target*> link{nullptr};
    const Insn* z = nullptr;
};
struct Block {
    uint32_t len = 0, n = 0, hits = 0;
    void* code = nullptr;        // its translation, once it's busy
    std::vector<uint8_t> raw;
    Op* ops = nullptr;
};

#define ALU_FORMS(X, N) X(N##_RR) X(N##_RI) X(N##_RM) X(N##_MR) X(N##_MI) X(N##_RRn) X(N##_RIn) X(N##_RMn) X(N##_MRn) X(N##_MIn)
#define CCS(X, N) X(N##0) X(N##1) X(N##2) X(N##3) X(N##4) X(N##5) X(N##6) X(N##7) X(N##8) X(N##9) X(N##10) X(N##11) X(N##12) X(N##13) X(N##14) X(N##15)
#define FORMS_F(X, N) X(N##_M32) X(N##_M64) X(N##_ST) X(N##_STP)
#define FARITH(X, N) X(N##SS_RR) X(N##SS_RM) X(N##SD_RR) X(N##SD_RM)
#define HANDLERS(X) \
    X(BAD) X(GEN) X(NOP) X(FALL) \
    X(MOV_RR) X(MOV_RI) X(LD) X(LDB) X(ST) X(STB) X(ST8) X(ST16) X(STI8) X(STI16) X(STI) \
    X(LD8Z) X(LD16Z) X(LD8S) X(LD16S) X(R8Z) X(R16Z) X(R8S) X(R16S) X(LEA) X(LEAB) X(LD8) X(MOVI8) X(MOV8) \
    ALU_FORMS(X, ADD) ALU_FORMS(X, SUB) ALU_FORMS(X, AND) ALU_FORMS(X, OR) ALU_FORMS(X, XOR) \
    X(CMP_RR) X(CMP_RI) X(CMP_RM) X(CMP_MR) X(CMP_MI) X(CMP_MI8) X(CMP_MI16) X(CMP_RI8) X(TEST_RR8) X(TEST_RR) X(TEST_RI) X(ZERO) X(ZEROn) \
    X(INC) X(DEC) X(INCn) X(DECn) X(NEG) X(NEGn) X(NOT) X(SHL) X(SHR) X(SAR) X(SHLn) X(SHRn) X(SARn) \
    X(IMUL_RR) X(IMUL_RM) X(IMUL_RRI) X(CDQ) X(PUSH_R) X(PUSH_I) X(PUSH_M) X(POP_R) X(LEAVE) X(SETCC) X(CMOV) \
    CCS(X, JCC) CCS(X, JRR) CCS(X, JRI) CCS(X, JRM) CCS(X, JMR) CCS(X, JMI) CCS(X, JT) \
    X(JMP_D) X(JMP_R) X(JMP_M) X(CALL_D) X(CALL_R) X(CALL_M) X(RET) X(JECXZ) X(LOOP) \
    X(FLD_M32) X(FLD_M64) X(FLD_ST) X(FILD32) X(FST_M32) X(FST_M64) X(FSTP_M32) X(FSTP_M64) X(FSTP_ST) X(FLD1) X(FLDZ) \
    FORMS_F(X, FADD) FORMS_F(X, FSUB) FORMS_F(X, FSUBR) FORMS_F(X, FMUL) FORMS_F(X, FDIV) FORMS_F(X, FDIVR) X(FCHS) X(FCOMI) X(FCOMIP) \
    X(MOVSS_LD) X(MOVSS_ST) X(MOVSS_RR) X(MOVSD_LD) X(MOVSD_ST) X(MOVSD_RR) X(MOVAPS_RR) \
    FARITH(X, XADD) FARITH(X, XSUB) FARITH(X, XMUL) FARITH(X, XDIV) X(CVTSS2SD_RR) X(CVTSS2SD_RM) X(CVTSD2SS_RR) X(CVTSD2SS_RM) X(CVTSI2SD)
enum H : uint16_t {
#define X(n) H_##n,
    HANDLERS(X)
#undef X
    H_COUNT
};

std::mutex g_mu;
std::unordered_map<uint32_t, Target*>& targets() { static auto* m = new std::unordered_map<uint32_t, Target*>; return *m; }

struct Quick { uint32_t va; Target* t; };
constexpr int QUICK = 8192;
thread_local Quick* t_quick = nullptr;

#ifdef KILN_JIT
extern void *g_jit_to_interp, *g_jit_call_out;   // rt_x86jit.inc
#endif
Target* target_slow(uint32_t va) {
    std::lock_guard<std::mutex> lk(g_mu);
    Target*& t = targets()[va];
    if (!t) {
        t = new Target;
        t->va = va;
        t->out = va >= 0xFFE00000u || interp_compiled(va);
#ifdef KILN_JIT
        t->code.store(t->out ? g_jit_call_out : g_jit_to_interp, std::memory_order_relaxed);
#endif
    }
    return t;
}
inline Target* target(Quick* q, uint32_t va) {
    Quick& e = q[(va >> 1 ^ va >> 14) & (QUICK - 1)];
    if (e.va == va && e.t) return e.t;
    e.t = target_slow(va);
    e.va = va;
    return e.t;
}

// what an instruction does with the flags. FL_PART: writes all but the carry (inc and dec)
enum { FL_NONE = 0, FL_WRITES = 1, FL_READS = 2, FL_PART = 4 };

// Chooses the handler for one instruction. *ends: it ends the block.
int choose(Op& op, const Insn& in, bool* ends) {
    const auto& i = in.i;
    const auto* o = in.o;
    const ZydisMnemonic m = i.mnemonic;
    const int nv = i.operand_count_visible, ANY = FL_WRITES | FL_READS;
    *ends = false;
    op.h = H_GEN;
    auto R = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_REGISTER; };
    auto M = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_MEMORY; };
    auto I = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE; };
    auto R32 = [&](int k) { return R(k) && is32(o[k].reg.value); };
    auto R8L = [&](int k) { return R(k) && o[k].reg.value >= ZYDIS_REGISTER_AL && o[k].reg.value <= ZYDIS_REGISTER_BL; };
    auto num = [&](int k) -> uint8_t {
        ZydisRegister r = o[k].reg.value;
        return (uint8_t)(is32(r) ? r - ZYDIS_REGISTER_EAX : is16(r) ? r - ZYDIS_REGISTER_AX : is8(r) ? (r - ZYDIS_REGISTER_AL) & 3
             : is_xmm(o[k]) ? r - ZYDIS_REGISTER_XMM0 : is_st(o[k]) ? r - ZYDIS_REGISTER_ST0 : 0);
    };
    // jumps first: they always have a handler of their own
    const int cc = cc_of(m);
    if (cc >= 0 && i.meta.category == ZYDIS_CATEGORY_COND_BR) {
        op.h = (uint16_t)(H_JCC0 + cc); op.cc = (uint8_t)cc;
        op.to = op.next + (uint32_t)o[0].imm.value.s;
        *ends = true;
        return FL_READS;
    }
    if (m == ZYDIS_MNEMONIC_JECXZ || m == ZYDIS_MNEMONIC_JCXZ || m == ZYDIS_MNEMONIC_LOOP) {
        op.h = m == ZYDIS_MNEMONIC_LOOP ? H_LOOP : H_JECXZ;
        op.to = op.next + (uint32_t)o[0].imm.value.s;
        *ends = true;
        return FL_READS;
    }
    const bool jump = m == ZYDIS_MNEMONIC_JMP || m == ZYDIS_MNEMONIC_CALL;
    bool plain_ea = true;        // the handlers' EA() can work the address out
    if (in.mem >= 0 || m == ZYDIS_MNEMONIC_LEA) {
        const auto& mo = o[in.mem >= 0 ? in.mem : 1].mem;
        op.disp = mo.disp.has_displacement ? (uint32_t)mo.disp.value : 0;
        if (mo.base != ZYDIS_REGISTER_NONE) { if (is32(mo.base)) op.base = (uint8_t)(mo.base - ZYDIS_REGISTER_EAX); else plain_ea = false; }
        if (mo.index != ZYDIS_REGISTER_NONE) {
            if (is32(mo.index)) { op.idx = (uint8_t)(mo.index - ZYDIS_REGISTER_EAX); op.scale = (uint8_t)__builtin_ctz(mo.scale); } else plain_ea = false;
        }
        if (mo.segment == ZYDIS_REGISTER_FS && m != ZYDIS_MNEMONIC_LEA) {   // KCpu keeps fs_base two places after edi
            if (op.base == NOREG) op.base = 9;
            else if (op.idx == NOREG) { op.idx = 9; op.scale = 0; }
            else plain_ea = false;
        }
    }
    if (jump) {
        bool call = m == ZYDIS_MNEMONIC_CALL;
        *ends = true;
        if (I(0)) { op.to = op.next + (uint32_t)o[0].imm.value.s; op.h = call ? H_CALL_D : H_JMP_D; }
        else if (R32(0)) { op.d = num(0); op.h = call ? H_CALL_R : H_JMP_R; }
        else if (M(0) && plain_ea && o[0].size == 32) op.h = call ? H_CALL_M : H_JMP_M;
        else op.h = H_BAD;
        return call ? FL_WRITES : FL_READS;      // (no flags survive a call: the calling convention)
    }
    if (m == ZYDIS_MNEMONIC_RET) { op.h = H_RET; op.imm = I(0) ? (uint32_t)o[0].imm.value.u : 0; *ends = true; return FL_WRITES; }

    const int bits = nv ? o[0].size : 0;
    const bool w = bits == 32;
    if (R(0)) op.d = num(0);
    if (R(1)) op.s = num(1);
    if (I(1)) op.imm = (uint32_t)o[1].imm.value.s;
    const bool lock = (i.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    // flags for the general path, by instruction: what it isn't sure of keeps the flags before it
    auto gen = [&](int fl) { op.h = H_GEN; return fl; };
    if (!plain_ea) return gen(ANY);
    if (cc >= 0) {
        op.cc = (uint8_t)cc;
        if (nv == 1 && R8L(0)) op.h = H_SETCC;
        else if (nv == 2 && R32(0) && R32(1)) op.h = H_CMOV;
        return FL_READS;
    }
    auto alu = [&](int first) {
        if (!w || lock) return false;
        if (R(0) && R(1)) op.h = (uint16_t)first;
        else if (R(0) && I(1)) op.h = (uint16_t)(first + 1);
        else if (R(0) && M(1)) op.h = (uint16_t)(first + 2);
        else if (M(0) && R(1)) op.h = (uint16_t)(first + 3);
        else if (M(0) && I(1)) op.h = (uint16_t)(first + 4);
        else return false;
        return true;
    };
    // x87 arithmetic: memory (32 or 64 bits), or a register with st0 the source, popped or not; the rest is general
    auto fa = [&](int first, bool pop) {
        if (M(0)) { if (!pop && (bits == 32 || bits == 64)) op.h = (uint16_t)(first + (bits == 64)); }
        else if (is_st(o[0]) && is_st(o[1])) { op.d = num(0); op.s = num(1); op.h = (uint16_t)(first + 2 + pop); }
        return FL_NONE;
    };
    const bool byte_base = op.base != NOREG && op.idx == NOREG;    // [register + number], the usual form
    switch (m) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: op.h = H_NOP; return FL_NONE;
    case ZYDIS_MNEMONIC_MOV:
        if (R32(0) && R32(1)) op.h = H_MOV_RR;
        else if (R32(0) && I(1)) op.h = H_MOV_RI;
        else if (R32(0) && M(1)) op.h = byte_base ? H_LDB : H_LD;
        else if (M(0) && R32(1)) op.h = byte_base ? H_STB : H_ST;
        else if (M(0) && R(1) && is16(o[1].reg.value)) op.h = H_ST16;
        else if (M(0) && R8L(1)) op.h = H_ST8;
        else if (M(0) && I(1)) op.h = bits == 8 ? H_STI8 : bits == 16 ? H_STI16 : H_STI;
        else if (R8L(0) && M(1)) op.h = H_LD8;
        else if (R8L(0) && I(1)) op.h = H_MOVI8;
        else if (R8L(0) && R8L(1)) op.h = H_MOV8;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVZX:
        if (!w) return FL_NONE;
        if (M(1)) op.h = o[1].size == 8 ? H_LD8Z : H_LD16Z;
        else if (o[1].size == 16) op.h = H_R16Z;
        else if (R8L(1)) op.h = H_R8Z;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVSX:
        if (!w) return FL_NONE;
        if (M(1)) op.h = o[1].size == 8 ? H_LD8S : H_LD16S;
        else if (o[1].size == 16) op.h = H_R16S;
        else if (R8L(1)) op.h = H_R8S;
        return FL_NONE;
    case ZYDIS_MNEMONIC_LEA: if (w) op.h = byte_base ? H_LEAB : H_LEA; return FL_NONE;
    case ZYDIS_MNEMONIC_ADD: alu(H_ADD_RR); return FL_WRITES;
    case ZYDIS_MNEMONIC_SUB: alu(H_SUB_RR); return FL_WRITES;
    case ZYDIS_MNEMONIC_AND: alu(H_AND_RR); return FL_WRITES;
    case ZYDIS_MNEMONIC_OR: alu(H_OR_RR); return FL_WRITES;
    case ZYDIS_MNEMONIC_XOR: if (R32(0) && R32(1) && op.d == op.s) op.h = H_ZERO; else alu(H_XOR_RR); return FL_WRITES;
    case ZYDIS_MNEMONIC_CMP:
        if (!alu(H_CMP_RR)) {
            if (M(0) && I(1)) { if (bits == 8) op.h = H_CMP_MI8; else if (bits == 16) op.h = H_CMP_MI16; }
            else if (R8L(0) && I(1)) op.h = H_CMP_RI8;
        }
        return FL_WRITES;
    case ZYDIS_MNEMONIC_TEST:
        if (R32(0) && R32(1)) op.h = H_TEST_RR;
        else if (R32(0) && I(1)) op.h = H_TEST_RI;
        else if (R8L(0) && R8L(1)) op.h = H_TEST_RR8;
        return FL_WRITES;
    case ZYDIS_MNEMONIC_INC: if (R32(0)) { op.h = H_INC; return FL_PART; } return ANY;
    case ZYDIS_MNEMONIC_DEC: if (R32(0)) { op.h = H_DEC; return FL_PART; } return ANY;
    case ZYDIS_MNEMONIC_NEG: if (R32(0)) op.h = H_NEG; return FL_WRITES;
    case ZYDIS_MNEMONIC_NOT: if (R32(0)) op.h = H_NOT; return FL_NONE;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
        if (R32(0) && I(1) && (op.imm & 31)) {
            op.imm &= 31;
            op.h = m == ZYDIS_MNEMONIC_SHL ? H_SHL : m == ZYDIS_MNEMONIC_SHR ? H_SHR : H_SAR;
            return FL_WRITES;
        }
        return ANY;                              // (by cl: none may change)
    case ZYDIS_MNEMONIC_IMUL:
        if (!w || nv == 1) return FL_WRITES;
        if (nv == 2) { if (R(1)) op.h = H_IMUL_RR; else if (M(1)) op.h = H_IMUL_RM; }
        else if (R(1) && I(2)) { op.h = H_IMUL_RRI; op.imm = (uint32_t)o[2].imm.value.s; }
        return FL_WRITES;
    case ZYDIS_MNEMONIC_CDQ: op.h = H_CDQ; return FL_NONE;
    case ZYDIS_MNEMONIC_PUSH:
        if (R32(0)) op.h = H_PUSH_R;
        else if (I(0) && i.operand_width == 32) { op.h = H_PUSH_I; op.imm = (uint32_t)o[0].imm.value.s; }
        else if (M(0) && w) op.h = H_PUSH_M;
        return FL_NONE;
    case ZYDIS_MNEMONIC_POP: if (R32(0)) op.h = H_POP_R; return FL_NONE;
    case ZYDIS_MNEMONIC_LEAVE: op.h = H_LEAVE; return FL_NONE;
    // x87
    case ZYDIS_MNEMONIC_FLD:
        if (M(0)) { if (bits == 32) op.h = H_FLD_M32; else if (bits == 64) op.h = H_FLD_M64; }
        else if (is_st(o[0])) op.h = H_FLD_ST;
        return FL_NONE;
    case ZYDIS_MNEMONIC_FILD: if (bits == 32) op.h = H_FILD32; return FL_NONE;
    case ZYDIS_MNEMONIC_FST: if (M(0)) op.h = bits == 32 ? H_FST_M32 : H_FST_M64; return FL_NONE;
    case ZYDIS_MNEMONIC_FSTP:
        if (M(0)) { if (bits == 32) op.h = H_FSTP_M32; else if (bits == 64) op.h = H_FSTP_M64; }
        else if (is_st(o[0])) op.h = H_FSTP_ST;
        return FL_NONE;
    case ZYDIS_MNEMONIC_FLD1: op.h = H_FLD1; return FL_NONE;
    case ZYDIS_MNEMONIC_FLDZ: op.h = H_FLDZ; return FL_NONE;
    case ZYDIS_MNEMONIC_FADD: return fa(H_FADD_M32, false);
    case ZYDIS_MNEMONIC_FADDP: return fa(H_FADD_M32, true);
    case ZYDIS_MNEMONIC_FSUB: return fa(H_FSUB_M32, false);
    case ZYDIS_MNEMONIC_FSUBP: return fa(H_FSUB_M32, true);
    case ZYDIS_MNEMONIC_FSUBR: return fa(H_FSUBR_M32, false);
    case ZYDIS_MNEMONIC_FSUBRP: return fa(H_FSUBR_M32, true);
    case ZYDIS_MNEMONIC_FMUL: return fa(H_FMUL_M32, false);
    case ZYDIS_MNEMONIC_FMULP: return fa(H_FMUL_M32, true);
    case ZYDIS_MNEMONIC_FDIV: return fa(H_FDIV_M32, false);
    case ZYDIS_MNEMONIC_FDIVP: return fa(H_FDIV_M32, true);
    case ZYDIS_MNEMONIC_FDIVR: return fa(H_FDIVR_M32, false);
    case ZYDIS_MNEMONIC_FDIVRP: return fa(H_FDIVR_M32, true);
    case ZYDIS_MNEMONIC_FCHS: op.h = H_FCHS; return FL_NONE;
    case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMIP: {
        int k = 1;
        for (int q = 0; q < i.operand_count; ++q) if (is_st(o[q]) && st_index(o[q]) != 0) k = st_index(o[q]);
        op.s = (uint8_t)k;
        op.h = m == ZYDIS_MNEMONIC_FCOMI || m == ZYDIS_MNEMONIC_FUCOMI ? H_FCOMI : H_FCOMIP;
        return FL_WRITES;
    }
    case ZYDIS_MNEMONIC_FNSTCW: case ZYDIS_MNEMONIC_FLDCW: case ZYDIS_MNEMONIC_FISTP: case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FABS:
    case ZYDIS_MNEMONIC_FSQRT: case ZYDIS_MNEMONIC_FXCH: case ZYDIS_MNEMONIC_FNSTSW: return FL_NONE;
    // SSE
    case ZYDIS_MNEMONIC_MOVSS: op.h = M(1) ? H_MOVSS_LD : M(0) ? H_MOVSS_ST : H_MOVSS_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_MOVSD:
        if (i.meta.category == ZYDIS_CATEGORY_STRINGOP) return FL_NONE;
        op.h = M(1) ? H_MOVSD_LD : M(0) ? H_MOVSD_ST : H_MOVSD_RR;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD:
        if (is_xmm(o[0]) && is_xmm(o[1])) op.h = H_MOVAPS_RR;
        return FL_NONE;
#define FA(N) case ZYDIS_MNEMONIC_##N##SS: op.h = M(1) ? H_X##N##SS_RM : H_X##N##SS_RR; return FL_NONE; \
              case ZYDIS_MNEMONIC_##N##SD: op.h = M(1) ? H_X##N##SD_RM : H_X##N##SD_RR; return FL_NONE;
    FA(ADD) FA(SUB) FA(MUL) FA(DIV)
#undef FA
    case ZYDIS_MNEMONIC_CVTSS2SD: op.h = M(1) ? H_CVTSS2SD_RM : H_CVTSS2SD_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTSD2SS: op.h = M(1) ? H_CVTSD2SS_RM : H_CVTSD2SS_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTSI2SD: if (R32(1)) op.h = H_CVTSI2SD; return FL_NONE;
    default: return ANY;
    }
}

// the same handler without the flags, when nothing reads them
uint16_t without_flags(uint16_t h) {
    if (h >= H_ADD_RR && h <= H_XOR_MIn && (h - H_ADD_RR) % 10 < 5) return (uint16_t)(h + 5);
    switch (h) {
    case H_SHL: return H_SHLn; case H_SHR: return H_SHRn; case H_SAR: return H_SARn;
    case H_INC: return H_INCn; case H_DEC: return H_DECn; case H_NEG: return H_NEGn; case H_ZERO: return H_ZEROn;
    default: return h;
    }
}
// a compare (or test) and the conditional jump after it, as one: the jump's handler, or 0
uint16_t fused(uint16_t cmp) {
    switch (cmp) {
    case H_CMP_RR: return H_JRR0; case H_CMP_RI: return H_JRI0; case H_CMP_RM: return H_JRM0; case H_CMP_MR: return H_JMR0;
    case H_CMP_MI: return H_JMI0; case H_TEST_RR: return H_JT0;
    default: return 0;
    }
}

// one instruction, read from guest memory (not past the end of a page unless it goes there). false: not an instruction
bool decode_one(uint32_t va, Insn* in) {
    static ZydisDecoder dec;
    static std::once_flag once;
    std::call_once(once, [] { ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32); });
    uint8_t raw[15];
    uint32_t have = 15, left = 4096 - (va & 4095);
    if (left < 15) {
        memcpy(raw, KMEM + va, left);
        ZydisDecodedInstruction probe;
        have = ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&dec, nullptr, raw, left, &probe)) ? left : 15;
    }
    if (have == 15) memcpy(raw, KMEM + va, 15);
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, raw, have, &in->i, in->o))) return false;
    in->mem = -1;
    for (int k = 0; k < in->i.operand_count; ++k)
        if (in->o[k].type == ZYDIS_OPERAND_TYPE_MEMORY && in->o[k].mem.type != ZYDIS_MEMOP_TYPE_AGEN) { in->mem = k; break; }
    return true;
}
constexpr int BLOCK_MAX = 64;
// the instructions from [start] up to a jump, into ops (room for BLOCK_MAX + 1): how many. *end: the address after them
int decode_run(uint32_t start, Op* tmp, uint8_t* fl, uint32_t* end) {
    int n = 0;
    uint32_t va = start;
    bool ends = false;
    while (n < BLOCK_MAX && !ends) {
        auto* in = new Insn;
        Op& op = tmp[n];
        op.va = va;
        if (!decode_one(va, in)) {
            delete in;
            op.h = H_BAD;
            op.next = ++va;
            ends = true;
            ++n;
            break;
        }
        op.next = va + in->i.length;
        op.z = in;
        fl[n] = (uint8_t)choose(op, *in, &ends);
        if (op.h != H_GEN) { op.z = nullptr; delete in; }
        va = op.next;
        ++n;
    }
    if (!ends) { tmp[n].h = H_FALL; tmp[n].va = va; tmp[n].next = va; tmp[n].to = va; fl[n] = FL_READS; ++n; }
    *end = va;
    return n;
}

Block* build(Target* t) {
    Op tmp[BLOCK_MAX + 1];
    uint8_t fl[BLOCK_MAX + 1] = {};
    uint32_t va = t->va;
    const int n0 = decode_run(t->va, tmp, fl, &va);
    int n = n0;
    bool live = true;
    for (int k = n - 1; k >= 0; --k) {
        if ((fl[k] & (FL_WRITES | FL_PART)) && !live) tmp[k].h = without_flags(tmp[k].h);
        if (fl[k] & FL_WRITES) live = false;
        if (fl[k] & FL_READS) live = true;
    }
    auto* b = new Block;
    b->n = (uint32_t)n;
    if (n >= 2 && tmp[n - 1].h >= H_JCC0 && tmp[n - 1].h <= H_JCC15) {
        if (uint16_t f = fused(tmp[n - 2].h)) {
            tmp[n - 2].h = (uint16_t)(f + tmp[n - 1].cc);
            tmp[n - 2].to = tmp[n - 1].to;
            tmp[n - 2].next = tmp[n - 1].next;
            --n;
        }
    }
    b->ops = new Op[n];
    for (int k = 0; k < n; ++k) {
        Op &a = b->ops[k], &x = tmp[k];
        a.h = x.h; a.d = x.d; a.s = x.s; a.base = x.base; a.idx = x.idx; a.scale = x.scale; a.cc = x.cc;
        a.disp = x.disp; a.imm = x.imm; a.va = x.va; a.next = x.next; a.to = x.to; a.z = x.z;
    }
    b->len = va - t->va;
    b->raw.assign(KMEM + t->va, KMEM + va);
#ifdef KILN_JIT
    if (t->b.load(std::memory_order_relaxed)) t->code.store(g_jit_to_interp, std::memory_order_release);   // (its code changed)
#endif
    t->b.store(b, std::memory_order_release);      // (an old one is left: another thread may be in it)
    return b;
}
inline bool same(const uint8_t* a, const uint8_t* b, uint32_t n) {
    while (n >= 8) { uint64_t x, y; memcpy(&x, a, 8); memcpy(&y, b, 8); if (x != y) return false; a += 8; b += 8; n -= 8; }
    while (n) { if (*a++ != *b++) return false; --n; }
    return true;
}
inline Block* block_of(Target* t) {
    Block* b = t->b.load(std::memory_order_acquire);
    if (__builtin_expect(b && same(b->raw.data(), KMEM + t->va, b->len), 1)) return b;
    return build(t);
}

// Flags are worked out when something reads them: the kind of the last operation and its values are kept
enum FlagKind : uint32_t { FK_EF, FK_ADD, FK_SUB, FK_LOGIC };
inline uint32_t ef_of(uint32_t fk, uint32_t ef, uint32_t a, uint32_t b, uint32_t r) {
    return fk == FK_EF ? ef : fk == FK_ADD ? f_add(2, a, b, r) : fk == FK_SUB ? f_sub(2, a, b, r) : kzsp(2, r);
}
template <int CC> inline bool sub_cc(uint32_t a, uint32_t b) {
    switch (CC) {
    case CC_O: return ((a ^ b) & (a ^ (a - b))) >> 31;
    case CC_NO: return !(((a ^ b) & (a ^ (a - b))) >> 31);
    case CC_B: return a < b;   case CC_AE: return a >= b;
    case CC_E: return a == b;  case CC_NE: return a != b;
    case CC_BE: return a <= b; case CC_A: return a > b;
    case CC_S: return (int32_t)(a - b) < 0; case CC_NS: return (int32_t)(a - b) >= 0;
    case CC_P: case CC_NP: return cond(CC, f_sub(2, a, b, a - b));
    case CC_L: return (int32_t)a < (int32_t)b;   case CC_GE: return (int32_t)a >= (int32_t)b;
    case CC_LE: return (int32_t)a <= (int32_t)b; default: return (int32_t)a > (int32_t)b;
    }
}
template <int CC> inline bool any_cc(uint32_t fk, uint32_t ef, uint32_t a, uint32_t b, uint32_t r) {
    if (fk == FK_SUB) return sub_cc<CC>(a, b);
    if (fk == FK_LOGIC && CC != CC_P && CC != CC_NP) return sub_cc<CC>(r, 0);   // (no carry, no overflow: as against 0)
    return cond(CC, ef_of(fk, ef, a, b, r));
}
#ifdef KILN_JIT
#include "rt_x86jit.inc"
#endif

bool any_cc_n(int cc, uint32_t fk, uint32_t ef, uint32_t a, uint32_t b, uint32_t r) { return cond(cc, ef_of(fk, ef, a, b, r)); }

}  // namespace

// Runs the code at [start], entered as by a call (the return address is on the guest's stack), until it returns there.
void interp_run(KCpu* c, uint32_t start) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) log("code made at run time (first at %08X): interpreted", start);
    if (!t_quick) t_quick = new Quick[QUICK]();
    Quick* const q = t_quick;
    Frame fr;
    fr.esp0 = c->esp;
    fr.prev = t_frames;
    fr.seh = interp_seh_get();
    fr.resume = start;
    const uint32_t ret_to = rd32(c->esp);
    t_frames = &fr;
    volatile bool faulted = false;
    if (sigsetjmp(fr.jb, 0)) {   // an unwind (an exception's handler in this frame's code) landed here
        t_frames = &fr;
        interp_seh_set(fr.seh);
    }
    if (sigsetjmp(fr.fault_jb, 0)) {   // an instruction's memory access failed (jumped to from the signal's handler)
        sigset_t set;
        sigemptyset(&set); sigaddset(&set, SIGSEGV); sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        t_frames = &fr;
        faulted = true;
    }
    uint32_t t = fr.resume;
    uint32_t ef = 2, fk = FK_EF, fa = 0, fb = 0, fres = 0;
    uint64_t steps = 0;
    uint32_t entered = 0;
    const Op* op;
    const Block* blk;
    Target* T;
    static_assert(offsetof(KCpu, fs_base) == 36, "fs_base: operand 9");
#ifdef KILN_JIT
    static std::once_flag jit_once;
    std::call_once(jit_once, jit_init);
    JitCtx jx;
    jx.esp0 = fr.esp0; jx.cur = 0; jx.budget = 512; jx.table = g_jit_table;
    fr.jit = &jx;
#endif
    uint32_t* const r = &c->eax;

    static const void* const L[H_COUNT] = {
#define X(n) &&L_##n,
        HANDLERS(X)
#undef X
    };
#define DISPATCH goto *L[op->h]
#define NEXT do { ++op; DISPATCH; } while (0)
#define AT() (fr.cur = op->va, __atomic_signal_fence(__ATOMIC_SEQ_CST))
#define EA() (AT(), op->disp + (op->base == NOREG ? 0 : r[op->base]) + (op->idx == NOREG ? 0 : r[op->idx] << op->scale))
#define EAB() (AT(), op->disp + r[op->base])
#define FLAGS(k, a_, b_, r_) (fk = (k), fa = (a_), fb = (b_), fres = (r_))
#define EF() ef_of(fk, ef, fa, fb, fres)
#define SETEF(v) (ef = (v), fk = FK_EF)

    if (faulted) {
        faulted = false;
        t_live = nullptr;
        t = deliver_fault(c, fr.cur, fr.fault_at);
        t_live = &fr;
        goto transfer;
    }
    t_live = &fr;
    T = target(q, t);
    goto enter;

    // a jump or return to [t]: out of this frame when the stack is above its entry
transfer:
    if (c->esp > fr.esp0) {
        if (t == ret_to) goto done;
        // the target isn't this code's caller: a frame further out owns the stack there
        Frame* p = fr.prev;
        while (p && p->esp0 < c->esp) p = p->prev;
        if (p) {                 // (none: carry on here, the stack is the code's own business)
            p->resume = t;
            t_live = nullptr;
            g_steps.fetch_add(steps, std::memory_order_relaxed);
            siglongjmp(p->jb, 1);
        }
    }
    T = target(q, t);
enter:
    if ((++entered & 127) == 0) interp_stop_point();
    fr.cur = T->va;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    blk = block_of(T);
#ifdef KILN_JIT
    if (blk->code || (++const_cast<Block*>(blk)->hits == JIT_HOT && (const_cast<Block*>(blk)->code = jit_compile(T->va)))) goto translated;
#endif
    steps += blk->n;
    op = blk->ops;
    DISPATCH;

#ifdef KILN_JIT
translated: {
        T->code.store(blk->code, std::memory_order_release);
        g_jit_table[jit_hash(T->va)] = T;
        jx.fk = fk; jx.ef = ef; jx.fa = fa; jx.fb = fb; jx.fres = fres;
        const uint64_t why = g_jit_enter(c, blk->code, &jx, KMEM);
        jx.cur = 0;
        fk = jx.fk; ef = jx.ef; fa = jx.fa; fb = jx.fb; fres = jx.fres;
        t = (uint32_t)(why >> 32);
        switch ((uint32_t)why) {
        case JX_BUDGET: jx.budget = 512; interp_stop_point(); T = target(q, t); goto enter;
        case JX_TRANSFER:
            T = target(q, t);
            if (T->out) goto tail;
            if (r[4] > fr.esp0) goto transfer;
            goto enter;
        case JX_RETURN: goto transfer;
        case JX_TAIL: goto tail;
        case JX_CALL_FIND: case JX_CALL_OUT:
            T = target(q, t);
            if (T->out) {
                const uint32_t nx = rd32(r[4]);   // (the return address it pushed)
                t_live = nullptr;
                kiln_call(c, t);
                t_live = &fr;
                T = target(q, nx);
            }
            goto enter;
        default: T = target(q, t); goto enter;
        }
    }
#endif

L_BAD: cant(c, op->va, nullptr, "bytes that aren't an instruction it knows");
L_GEN: { uint32_t f = EF(); AT(); general(c, *op->z, op->va, f); SETEF(f); NEXT; }
L_NOP: NEXT;
L_FALL: goto direct;

L_MOV_RR: r[op->d] = r[op->s]; NEXT;
L_MOV_RI: r[op->d] = op->imm; NEXT;
L_LD: r[op->d] = rd32(EA()); NEXT;
L_LDB: r[op->d] = rd32(EAB()); NEXT;
L_ST: wr32(EA(), r[op->s]); NEXT;
L_STB: wr32(EAB(), r[op->s]); NEXT;
L_ST8: wr8(EA(), (uint8_t)r[op->s]); NEXT;
L_ST16: wr16(EA(), (uint16_t)r[op->s]); NEXT;
L_STI8: wr8(EA(), (uint8_t)op->imm); NEXT;
L_STI16: wr16(EA(), (uint16_t)op->imm); NEXT;
L_STI: wr32(EA(), op->imm); NEXT;
L_LD8Z: r[op->d] = rd8(EA()); NEXT;
L_LD16Z: r[op->d] = rd16(EA()); NEXT;
L_LD8S: r[op->d] = (uint32_t)(int32_t)(int8_t)rd8(EA()); NEXT;
L_LD16S: r[op->d] = (uint32_t)(int32_t)(int16_t)rd16(EA()); NEXT;
L_R8Z: r[op->d] = (uint8_t)r[op->s]; NEXT;
L_R16Z: r[op->d] = (uint16_t)r[op->s]; NEXT;
L_R8S: r[op->d] = (uint32_t)(int32_t)(int8_t)r[op->s]; NEXT;
L_R16S: r[op->d] = (uint32_t)(int32_t)(int16_t)r[op->s]; NEXT;
L_LEA: r[op->d] = op->disp + (op->base == NOREG ? 0 : r[op->base]) + (op->idx == NOREG ? 0 : r[op->idx] << op->scale); NEXT;
L_LEAB: r[op->d] = op->disp + r[op->base]; NEXT;
L_LD8: { uint8_t v = rd8(EA()); r[op->d] = (r[op->d] & 0xFFFFFF00u) | v; NEXT; }
L_MOVI8: r[op->d] = (r[op->d] & 0xFFFFFF00u) | (op->imm & 0xFF); NEXT;
L_MOV8: r[op->d] = (r[op->d] & 0xFFFFFF00u) | (r[op->s] & 0xFF); NEXT;

#define ALU(N, K, E) \
L_##N##_RR: { uint32_t a = r[op->d], b = r[op->s], v = (E); FLAGS(K, a, b, v); r[op->d] = v; NEXT; } \
L_##N##_RI: { uint32_t a = r[op->d], b = op->imm, v = (E); FLAGS(K, a, b, v); r[op->d] = v; NEXT; } \
L_##N##_RM: { uint32_t b = rd32(EA()), a = r[op->d], v = (E); FLAGS(K, a, b, v); r[op->d] = v; NEXT; } \
L_##N##_MR: { uint32_t ea = EA(), a = rd32(ea), b = r[op->s], v = (E); wr32(ea, v); FLAGS(K, a, b, v); NEXT; } \
L_##N##_MI: { uint32_t ea = EA(), a = rd32(ea), b = op->imm, v = (E); wr32(ea, v); FLAGS(K, a, b, v); NEXT; } \
L_##N##_RRn: { uint32_t a = r[op->d], b = r[op->s]; r[op->d] = (E); NEXT; } \
L_##N##_RIn: { uint32_t a = r[op->d], b = op->imm; r[op->d] = (E); NEXT; } \
L_##N##_RMn: { uint32_t b = rd32(EA()), a = r[op->d]; r[op->d] = (E); NEXT; } \
L_##N##_MRn: { uint32_t ea = EA(), a = rd32(ea), b = r[op->s]; wr32(ea, (E)); NEXT; } \
L_##N##_MIn: { uint32_t ea = EA(), a = rd32(ea), b = op->imm; wr32(ea, (E)); NEXT; }
    ALU(ADD, FK_ADD, a + b) ALU(SUB, FK_SUB, a - b) ALU(AND, FK_LOGIC, a & b) ALU(OR, FK_LOGIC, a | b) ALU(XOR, FK_LOGIC, a ^ b)
L_CMP_RR: { uint32_t a = r[op->d], b = r[op->s]; FLAGS(FK_SUB, a, b, a - b); NEXT; }
L_CMP_RI: { uint32_t a = r[op->d], b = op->imm; FLAGS(FK_SUB, a, b, a - b); NEXT; }
L_CMP_RM: { uint32_t b = rd32(EA()), a = r[op->d]; FLAGS(FK_SUB, a, b, a - b); NEXT; }
L_CMP_MR: { uint32_t a = rd32(EA()), b = r[op->s]; FLAGS(FK_SUB, a, b, a - b); NEXT; }
L_CMP_MI: { uint32_t a = rd32(EA()), b = op->imm; FLAGS(FK_SUB, a, b, a - b); NEXT; }
L_CMP_MI8: { uint32_t a = rd8(EA()), b = op->imm & 0xFF; SETEF(f_sub(0, a, b, (a - b) & 0xFF)); NEXT; }
L_CMP_MI16: { uint32_t a = rd16(EA()), b = op->imm & 0xFFFF; SETEF(f_sub(1, a, b, (a - b) & 0xFFFF)); NEXT; }
L_CMP_RI8: { uint32_t a = r[op->d] & 0xFF, b = op->imm & 0xFF; SETEF(f_sub(0, a, b, (a - b) & 0xFF)); NEXT; }
L_TEST_RR8: SETEF(kzsp(0, r[op->d] & r[op->s] & 0xFF)); NEXT;
L_TEST_RR: FLAGS(FK_LOGIC, 0, 0, r[op->d] & r[op->s]); NEXT;
L_TEST_RI: FLAGS(FK_LOGIC, 0, 0, r[op->d] & op->imm); NEXT;
L_ZERO: FLAGS(FK_LOGIC, 0, 0, 0); r[op->d] = 0; NEXT;
L_ZEROn: r[op->d] = 0; NEXT;
L_INC: { uint32_t cf = EF() & KFLAG_CF, a = r[op->d], v = a + 1; SETEF((f_add(2, a, 1, v) & ~KFLAG_CF) | cf); r[op->d] = v; NEXT; }
L_DEC: { uint32_t cf = EF() & KFLAG_CF, a = r[op->d], v = a - 1; SETEF((f_sub(2, a, 1, v) & ~KFLAG_CF) | cf); r[op->d] = v; NEXT; }
L_INCn: ++r[op->d]; NEXT;
L_DECn: --r[op->d]; NEXT;
L_NEG: { uint32_t a = r[op->d], v = 0 - a; FLAGS(FK_SUB, 0, a, v); r[op->d] = v; NEXT; }
L_NEGn: r[op->d] = 0 - r[op->d]; NEXT;
L_NOT: r[op->d] = ~r[op->d]; NEXT;
#define SHIFT(N, F) \
L_##N: { uint32_t fx = 0, v = F(2, r[op->d], op->imm, &fx); SETEF(kzsp(2, v) | (fx & 1) | ((fx & 2) ? KFLAG_OF : 0)); r[op->d] = v; NEXT; }
    SHIFT(SHL, kshl) SHIFT(SHR, kshr) SHIFT(SAR, ksar)
L_SHLn: r[op->d] <<= op->imm; NEXT;
L_SHRn: r[op->d] >>= op->imm; NEXT;
L_SARn: r[op->d] = (uint32_t)((int32_t)r[op->d] >> op->imm); NEXT;
#define MUL(A_, B_) { int64_t p = (int64_t)(int32_t)(A_) * (int32_t)(B_); SETEF(p != (int32_t)p ? (KFLAG_CF | KFLAG_OF) : 0); r[op->d] = (uint32_t)p; NEXT; }
L_IMUL_RR: MUL(r[op->d], r[op->s])
L_IMUL_RM: { uint32_t b = rd32(EA()); MUL(r[op->d], b) }
L_IMUL_RRI: MUL(r[op->s], op->imm)
L_CDQ: r[2] = (uint32_t)((int32_t)r[0] >> 31); NEXT;

L_PUSH_R: { uint32_t v = r[op->d]; AT(); wr32(r[4] - 4, v); r[4] -= 4; NEXT; }
L_PUSH_I: AT(); wr32(r[4] - 4, op->imm); r[4] -= 4; NEXT;
L_PUSH_M: { uint32_t v = rd32(EA()); wr32(r[4] - 4, v); r[4] -= 4; NEXT; }
L_POP_R: { AT(); uint32_t v = rd32(r[4]); r[4] += 4; r[op->d] = v; NEXT; }
L_LEAVE: { AT(); uint32_t bp = r[5], v = rd32(bp); r[4] = bp + 4; r[5] = v; NEXT; }
L_SETCC: { uint32_t v = any_cc_n(op->cc, fk, ef, fa, fb, fres); r[op->d] = (r[op->d] & 0xFFFFFF00u) | v; NEXT; }
L_CMOV: if (any_cc_n(op->cc, fk, ef, fa, fb, fres)) r[op->d] = r[op->s]; NEXT;

#define JC(n) \
L_JCC##n: if (any_cc<n>(fk, ef, fa, fb, fres)) goto direct; goto fallthrough; \
L_JRR##n: { uint32_t a = r[op->d], b = r[op->s]; FLAGS(FK_SUB, a, b, a - b); if (sub_cc<n>(a, b)) goto direct; goto fallthrough; } \
L_JRI##n: { uint32_t a = r[op->d], b = op->imm; FLAGS(FK_SUB, a, b, a - b); if (sub_cc<n>(a, b)) goto direct; goto fallthrough; } \
L_JRM##n: { uint32_t b = rd32(EA()), a = r[op->d]; FLAGS(FK_SUB, a, b, a - b); if (sub_cc<n>(a, b)) goto direct; goto fallthrough; } \
L_JMR##n: { uint32_t a = rd32(EA()), b = r[op->s]; FLAGS(FK_SUB, a, b, a - b); if (sub_cc<n>(a, b)) goto direct; goto fallthrough; } \
L_JMI##n: { uint32_t a = rd32(EA()), b = op->imm; FLAGS(FK_SUB, a, b, a - b); if (sub_cc<n>(a, b)) goto direct; goto fallthrough; } \
L_JT##n: { uint32_t v = r[op->d] & r[op->s]; FLAGS(FK_LOGIC, 0, 0, v); if (any_cc<n>(FK_LOGIC, 0, 0, 0, v)) goto direct; goto fallthrough; }
    JC(0) JC(1) JC(2) JC(3) JC(4) JC(5) JC(6) JC(7) JC(8) JC(9) JC(10) JC(11) JC(12) JC(13) JC(14) JC(15)
L_JECXZ: if (!r[1]) goto direct; goto fallthrough;
L_LOOP: if (--r[1]) goto direct; goto fallthrough;
fallthrough:
    T = target(q, op->next);
    goto enter;
direct:                                // to op->to, an address known when the block was made
    T = op->link.load(std::memory_order_acquire);
    if (__builtin_expect(!T, 0)) { T = target(q, op->to); const_cast<Op*>(op)->link.store(T, std::memory_order_release); }
    if (__builtin_expect(T->out, 0)) { t = op->to; goto tail; }
    goto enter;
L_JMP_D:
    if (__builtin_expect(r[4] > fr.esp0, 0)) { t = op->to; goto jump; }
    goto direct;
L_JMP_R: t = r[op->d]; goto jump;
L_JMP_M: t = rd32(EA()); goto jump;
jump:
    T = target(q, t);
    if (T->out) goto tail;
    if (r[4] > fr.esp0) goto transfer;
    goto enter;
tail:                                  // a tail call: the function returns to whoever this code would have returned to
    {
        const uint32_t back = rd32(r[4]);
        t_live = nullptr;
        kiln_call(c, t);
        t_live = &fr;
        t = back;
        goto transfer;
    }
L_CALL_D:
    T = op->link.load(std::memory_order_acquire);
    if (__builtin_expect(!T, 0)) { T = target(q, op->to); const_cast<Op*>(op)->link.store(T, std::memory_order_release); }
    AT();
    goto call;
L_CALL_R: T = target(q, r[op->d]); AT(); goto call;
L_CALL_M: { uint32_t to = rd32(EA()); T = target(q, to); goto call; }
call:
    wr32(r[4] - 4, op->next);
    r[4] -= 4;
    if (T->out) {
        const uint32_t nx = op->next;
        t_live = nullptr;
        kiln_call(c, T->va);           // (it returns here; an unwind into this frame comes back through sigsetjmp above)
        t_live = &fr;
        T = target(q, nx);
    }
    goto enter;
L_RET: {
        AT();
        t = rd32(r[4]);
        r[4] += 4 + op->imm;
        if (__builtin_expect(r[4] > fr.esp0, 0)) goto transfer;
        T = target(q, t);
        if (__builtin_expect(T->out, 0)) cant(c, op->va, nullptr, "a return into compiled code that isn't this code's caller");
        goto enter;
    }

L_FLD_M32: kfpush(c, rdf32(EA())); NEXT;
L_FLD_M64: kfpush(c, rdf64(EA())); NEXT;
L_FLD_ST: { double v = *kst(c, op->d); kfpush(c, v); NEXT; }
L_FILD32: kfpush(c, (double)(int32_t)rd32(EA())); NEXT;
L_FST_M32: wrf32(EA(), (float)*kst(c, 0)); NEXT;
L_FST_M64: wrf64(EA(), *kst(c, 0)); NEXT;
L_FSTP_M32: wrf32(EA(), (float)*kst(c, 0)); kfpop(c); NEXT;
L_FSTP_M64: wrf64(EA(), *kst(c, 0)); kfpop(c); NEXT;
L_FSTP_ST: *kst(c, op->d) = *kst(c, 0); c->ftag |= 1u << ((c->top + op->d) & 7); kfpop(c); NEXT;
L_FLD1: kfpush(c, 1.0); NEXT;
L_FLDZ: kfpush(c, 0.0); NEXT;
#define FX(N, E) \
L_##N##_M32: { double b = rdf32(EA()), a = *kst(c, 0); *kst(c, 0) = kpc(c, (E)); c->sti_ok = 0; NEXT; } \
L_##N##_M64: { double b = rdf64(EA()), a = *kst(c, 0); *kst(c, 0) = kpc(c, (E)); c->sti_ok = 0; NEXT; } \
L_##N##_ST: { double b = *kst(c, op->s), a = *kst(c, op->d); *kst(c, op->d) = kpc(c, (E)); c->sti_ok = 0; NEXT; } \
L_##N##_STP: { double b = *kst(c, op->s), a = *kst(c, op->d); *kst(c, op->d) = kpc(c, (E)); c->sti_ok = 0; kfpop(c); NEXT; }
    FX(FADD, a + b) FX(FSUB, a - b) FX(FSUBR, b - a) FX(FMUL, a * b) FX(FDIV, a / b) FX(FDIVR, b / a)
L_FCHS: *kst(c, 0) = -*kst(c, 0); c->sti_ok = 0; NEXT;
L_FCOMI: SETEF(kfcomi(*kst(c, 0), *kst(c, op->s))); NEXT;
L_FCOMIP: SETEF(kfcomi(*kst(c, 0), *kst(c, op->s))); kfpop(c); NEXT;

L_MOVSS_LD: { uint32_t v = rd32(EA()); c->xmm[op->d].q[0] = v; c->xmm[op->d].q[1] = 0; NEXT; }
L_MOVSS_ST: wr32(EA(), c->xmm[op->s].d[0]); NEXT;
L_MOVSS_RR: c->xmm[op->d].d[0] = c->xmm[op->s].d[0]; NEXT;
L_MOVSD_LD: { uint64_t v = rd64(EA()); c->xmm[op->d].q[0] = v; c->xmm[op->d].q[1] = 0; NEXT; }
L_MOVSD_ST: wr64(EA(), c->xmm[op->s].q[0]); NEXT;
L_MOVSD_RR: c->xmm[op->d].q[0] = c->xmm[op->s].q[0]; NEXT;
L_MOVAPS_RR: c->xmm[op->d] = c->xmm[op->s]; NEXT;
#define XA(N, O) \
L_##N##SS_RR: c->xmm[op->d].f[0] = c->xmm[op->d].f[0] O c->xmm[op->s].f[0]; NEXT; \
L_##N##SS_RM: { float b = rdf32(EA()); c->xmm[op->d].f[0] = c->xmm[op->d].f[0] O b; NEXT; } \
L_##N##SD_RR: c->xmm[op->d].fd[0] = c->xmm[op->d].fd[0] O c->xmm[op->s].fd[0]; NEXT; \
L_##N##SD_RM: { double b = rdf64(EA()); c->xmm[op->d].fd[0] = c->xmm[op->d].fd[0] O b; NEXT; }
    XA(XADD, +) XA(XSUB, -) XA(XMUL, *) XA(XDIV, /)
L_CVTSS2SD_RR: c->xmm[op->d].fd[0] = c->xmm[op->s].f[0]; NEXT;
L_CVTSS2SD_RM: c->xmm[op->d].fd[0] = rdf32(EA()); NEXT;
L_CVTSD2SS_RR: c->xmm[op->d].f[0] = (float)c->xmm[op->s].fd[0]; NEXT;
L_CVTSD2SS_RM: c->xmm[op->d].f[0] = (float)rdf64(EA()); NEXT;
L_CVTSI2SD: c->xmm[op->d].fd[0] = (int32_t)r[op->s]; NEXT;

done:
    t_live = nullptr;
    t_frames = fr.prev;
    g_steps.fetch_add(steps, std::memory_order_relaxed);
}

// From the signal handler: a guest address couldn't be reached. If an interpreted (or translated) instruction did it,
// its frame takes over (this doesn't return); otherwise false, and the fault is the crash it looks like.
bool interp_fault(uint32_t guest_addr, void* context) {
    Frame* f = t_live;
    if (!f || vectored_handlers().empty()) return false;
#ifdef KILN_JIT
    // translated code has the guest's registers in the processor's; a helper it called has them in the KCpu already
    auto& mc = ((ucontext_t*)context)->uc_mcontext;
    uint32_t va = 0;
    if (jit_where((const uint8_t*)(uintptr_t)mc.pc, &va)) {
        KCpu* c = (KCpu*)(uintptr_t)mc.regs[27];
        for (int k = 0; k < 8; ++k) (&c->eax)[k] = (uint32_t)mc.regs[19 + k];
        f->cur = va;
    } else if (f->jit && f->jit->cur) f->cur = f->jit->cur;
#else
    (void)context;
#endif
    f->fault_at = guest_addr;
    siglongjmp(f->fault_jb, 1);
}

uint64_t interp_steps() { return g_steps.load(std::memory_order_relaxed); }

}  // namespace krt
