// PocketKiln 64-bit runtime - x86-64 code that didn't exist when the game was recompiled, run by an interpreter.
// SPDX-License-Identifier: MIT
//
// The 64-bit counterpart of runtime/rt_x86interp.cpp: a Unity game whose scripts run on Mono has them compiled to
// machine code by Mono's JIT while it plays. A call or jump to an address no recompiled function starts at is run
// here on the same K64 state the recompiled code uses, until that code returns to its caller.
//
// - Code is decoded a block at a time (Zydis) into small operations with a handler each. A block keeps the bytes it was
//   made from, compared each time it's entered: Mono patches its code as it goes. Patched blocks are made again.
// - Flags are the runtime's lazy flags; ones overwritten before anything reads them aren't computed.
// - Calls to recompiled functions and the runtime's own go out as native calls; calls to more run-time code stay in the
//   loop.
// - Exceptions: Mono unwinds by loading a saved context (rsp and all) and jumping to the handler. Each entry here is a
//   frame that knows the guest stack pointer it was entered at; a jump with the stack above that belongs to an outer
//   frame, which is resumed with siglongjmp. A bad memory access or a division by zero in this code is given to the
//   game's vectored exception handlers, as Windows does (Mono makes a NullReferenceException of it).
#include "k64_host.h"

#include <Zydis/Zydis.h>

#include <atomic>
#include <cmath>
#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace k64 {

K64Func find_function(uint64_t va);            // k64_core.cpp
void* seh_top_get();                           // k64_seh.cpp: the recompiled code's resume points
void seh_top_set(void* top);
void seh_context_make(const K64* c, uint64_t rip, uint64_t at);       // a CONTEXT from the registers
uint64_t seh_context_take(K64* c, uint64_t at);                       // and back; returns rip
const std::vector<uint64_t>& vectored_handlers();                     // k64_mono.cpp

namespace {

constexpr uint8_t NOREG = 0xFF;
struct Block;
struct Target {                    // an address control goes to
    uint64_t va = 0;
    K64Func fn = nullptr;          // a recompiled function
    bool host = false;             // one of the runtime's own
    std::atomic<Block*> b{nullptr};
};
struct Insn { ZydisDecodedInstruction i; ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT]; int mem = -1; };
struct Op {
    uint16_t h = 0;
    uint8_t d = 0, s = 0;          // registers
    uint8_t base = NOREG, idx = NOREG, scale = 0, cc = 0;
    int64_t disp = 0;
    uint64_t imm = 0;
    uint64_t va = 0, next = 0;
    std::atomic<Target*> link{nullptr};
    const Insn* z = nullptr;
};
struct Block {
    uint64_t va = 0;
    uint32_t len = 0;
    std::vector<uint8_t> raw;
    Op* ops = nullptr;
};

// ---------------------------------------------------------------- handlers
#define ALU_FORMS(X, N) X(N##_RR32) X(N##_RR64) X(N##_RI32) X(N##_RI64) X(N##_RM32) X(N##_RM64) \
    X(N##_MR32) X(N##_MR64) X(N##_MI32) X(N##_MI64)
#define ALU_NF(X, N) X(N##_RR32n) X(N##_RR64n) X(N##_RI32n) X(N##_RI64n) X(N##_RM32n) X(N##_RM64n)
#define CCS(X, N) X(N##0) X(N##1) X(N##2) X(N##3) X(N##4) X(N##5) X(N##6) X(N##7) X(N##8) X(N##9) X(N##10) X(N##11) X(N##12) X(N##13) X(N##14) X(N##15)
#define FARITH(X, N) X(N##SS_RR) X(N##SS_RM) X(N##SD_RR) X(N##SD_RM)
#define HANDLERS(X) \
    X(BAD) X(GEN) X(NOP) X(FALL) \
    X(MOV_RR32) X(MOV_RR64) X(MOV_RI) X(LD32) X(LD64) X(ST32) X(ST64) X(ST8) X(ST16) X(STI8) X(STI16) X(STI32) X(STI64) \
    X(LD8Z) X(LD16Z) X(LD8S32) X(LD16S32) X(LD8S64) X(LD16S64) X(LD32S64) X(R8Z) X(R16Z) X(R8S32) X(R16S32) X(R8S64) X(R16S64) X(R32S64) \
    X(LEA32) X(LEA64) X(LEA64_BD) \
    ALU_FORMS(X, ADD) ALU_FORMS(X, SUB) ALU_FORMS(X, AND) ALU_FORMS(X, OR) ALU_FORMS(X, XOR) \
    ALU_NF(X, ADD) ALU_NF(X, SUB) ALU_NF(X, AND) ALU_NF(X, OR) ALU_NF(X, XOR) \
    X(CMP_RR32) X(CMP_RR64) X(CMP_RI32) X(CMP_RI64) X(CMP_RM32) X(CMP_RM64) X(CMP_MR32) X(CMP_MR64) X(CMP_MI32) X(CMP_MI64) X(CMP_MI8) X(CMP_MI16) \
    X(TEST_RR8) X(TEST_RR32) X(TEST_RR64) X(TEST_RI32) X(TEST_RI64) X(ZERO) X(ZEROf) \
    X(INC32) X(INC64) X(DEC32) X(DEC64) X(NEG32) X(NEG64) X(NOT32) X(NOT64) \
    X(SHL32) X(SHL64) X(SHR32) X(SHR64) X(SAR32) X(SAR64) X(SHL32n) X(SHL64n) X(SHR32n) X(SHR64n) X(SAR32n) X(SAR64n) \
    X(IMUL32_RR) X(IMUL64_RR) X(IMUL32_RM) X(IMUL64_RM) X(IMUL32_RRI) X(IMUL64_RRI) X(CDQ) X(CQO) \
    X(PUSH_R) X(PUSH_I) X(PUSH_M) X(POP_R) X(LEAVE) X(SETCC) X(CMOV32) X(CMOV64) \
    CCS(X, JCC) X(JMP_D) X(JMP_R) X(JMP_M) X(CALL_D) X(CALL_R) X(CALL_M) X(RET) \
    X(MOVSS_LD) X(MOVSS_ST) X(MOVSS_RR) X(MOVSD_LD) X(MOVSD_ST) X(MOVSD_RR) X(MOVAPS_RR) X(MOVAPS_LD) X(MOVAPS_ST) \
    X(MOVQ_XR) X(MOVQ_RX) X(MOVD_XR) X(MOVD_RX) X(XZERO) X(XORPS_RR) \
    FARITH(X, FADD) FARITH(X, FSUB) FARITH(X, FMUL) FARITH(X, FDIV) \
    X(CVTSS2SD_RR) X(CVTSS2SD_RM) X(CVTSD2SS_RR) X(CVTSD2SS_RM) X(CVTSI2SD32) X(CVTSI2SS32) X(CVTSI2SD64) X(CVTSI2SS64) \
    X(CVTTSD2SI32) X(CVTTSD2SI64) X(CVTTSS2SI32) X(UCOMISS_RR) X(UCOMISD_RR) X(UCOMISS_RM) X(UCOMISD_RM)
enum H : uint16_t {
#define X(n) H_##n,
    HANDLERS(X)
#undef X
    H_COUNT
};

// ---------------------------------------------------------------- frames
struct Frame {
    sigjmp_buf jb;                 // an unwind lands here
    sigjmp_buf fault_jb;           // a failed memory access by one of its instructions
    uint64_t rsp0;                 // the guest stack pointer at entry (the return address is there)
    Frame* prev;
    void* seh;
    uint64_t resume;
    const Op* volatile cur;        // the instruction being run (kept for ones that may fault)
    volatile uint64_t fault_at;
    volatile uint32_t fault_code;
};
thread_local Frame* t_frames = nullptr;
thread_local Frame* volatile t_live = nullptr;   // the frame running instructions right now (none while it calls out)

// ---------------------------------------------------------------- decoding
std::mutex g_mu;
std::unordered_map<uint64_t, Target*>& targets() { static auto* m = new std::unordered_map<uint64_t, Target*>; return *m; }
std::atomic<uint64_t> g_blocks{0};

struct Quick { uint64_t va; Target* t; };
constexpr int QUICK = 8192;
thread_local Quick* t_quick = nullptr;

// decoding takes locks and memory, and a collector may stop this thread at any point: hold the stop off meanwhile
struct NoStop {
    sigset_t old;
    NoStop() { sigset_t s; sigemptyset(&s); sigaddset(&s, SIGUSR2); pthread_sigmask(SIG_BLOCK, &s, &old); }
    ~NoStop() { pthread_sigmask(SIG_SETMASK, &old, nullptr); }
};

Target* target_slow(uint64_t va) {
    NoStop ns;
    std::lock_guard<std::mutex> lk(g_mu);
    Target*& t = targets()[va];
    if (!t) {
        t = new Target;
        t->va = va;
        if (is_thunk(va)) t->host = true;
        else if (K64Func f = find_function(va)) t->fn = f;
        else if (dxvk_owns(va)) t->host = true;
    }
    return t;
}
inline Target* target(Quick* q, uint64_t va) {
    Quick& e = q[(va >> 2 ^ va >> 15) & (QUICK - 1)];
    if (e.va == va && e.t) return e.t;
    e.t = target_slow(va);
    e.va = va;
    return e.t;
}

inline bool isg64(ZydisRegister r) { return r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15; }
inline bool isg32(ZydisRegister r) { return r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D; }
inline bool isg16(ZydisRegister r) { return r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W; }
inline bool isg8(ZydisRegister r) { return r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_R15B; }
inline bool isx(ZydisRegister r) { return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15; }
// 8-bit registers in Zydis' order: al cl dl bl ah ch dh bh spl bpl sil dil r8b..r15b
inline int g8(ZydisRegister r, bool* high) {
    int k = r - ZYDIS_REGISTER_AL;
    *high = k >= 4 && k < 8;
    return k < 4 ? k : k < 8 ? k - 4 : k - 4;
}
inline int gidx(ZydisRegister r) {
    if (isg64(r)) return r - ZYDIS_REGISTER_RAX;
    if (isg32(r)) return r - ZYDIS_REGISTER_EAX;
    if (isg16(r)) return r - ZYDIS_REGISTER_AX;
    bool h;
    return g8(r, &h);
}
inline bool low8(const ZydisDecodedOperand& o) { bool h; g8(o.reg.value, &h); return !h; }

int cc_of(ZydisMnemonic m) {
    switch (m) {
#define CC3(J, S, C, K) case ZYDIS_MNEMONIC_##J: case ZYDIS_MNEMONIC_##S: case ZYDIS_MNEMONIC_##C: return K;
    CC3(JO, SETO, CMOVO, C64_O) CC3(JNO, SETNO, CMOVNO, C64_NO) CC3(JB, SETB, CMOVB, C64_B) CC3(JNB, SETNB, CMOVNB, C64_AE)
    CC3(JZ, SETZ, CMOVZ, C64_E) CC3(JNZ, SETNZ, CMOVNZ, C64_NE) CC3(JBE, SETBE, CMOVBE, C64_BE) CC3(JNBE, SETNBE, CMOVNBE, C64_A)
    CC3(JS, SETS, CMOVS, C64_S) CC3(JNS, SETNS, CMOVNS, C64_NS) CC3(JP, SETP, CMOVP, C64_P) CC3(JNP, SETNP, CMOVNP, C64_NP)
    CC3(JL, SETL, CMOVL, C64_L) CC3(JNL, SETNL, CMOVNL, C64_GE) CC3(JLE, SETLE, CMOVLE, C64_LE) CC3(JNLE, SETNLE, CMOVNLE, C64_G)
#undef CC3
    default: return -1;
    }
}

enum { FL_NONE = 0, FL_WRITES = 1, FL_READS = 2 };

// Chooses the handler for one instruction; FL_* says what it does with the flags. *ends: it ends the block.
int choose(Op& op, const Insn& in, bool* ends) {
    const auto& i = in.i;
    const auto* o = in.o;
    const ZydisMnemonic m = i.mnemonic;
    const int nv = i.operand_count_visible;
    *ends = false;
    op.h = H_GEN;
    auto R = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_REGISTER; };
    auto M = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_MEMORY; };
    auto I = [&](int k) { return k < nv && o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE; };
    auto RX = [&](int k) { return R(k) && isx(o[k].reg.value); };
    auto RG = [&](int k) { return R(k) && (isg64(o[k].reg.value) || isg32(o[k].reg.value)); };
    const int bits = nv ? o[0].size : 0;
    const bool w = bits == 64, wide = bits == 32 || bits == 64;
    const uint64_t immsk = w ? ~0ull : 0xFFFFFFFFull;
    if (in.mem >= 0 || m == ZYDIS_MNEMONIC_LEA) {
        const auto& mo = o[in.mem >= 0 ? in.mem : 1];
        if (i.address_width != 64) return FL_WRITES | FL_READS;       // (rare: the general path works it out)
        op.disp = mo.mem.disp.has_displacement ? mo.mem.disp.value : 0;
        if (mo.mem.base == ZYDIS_REGISTER_RIP) op.disp += (int64_t)op.next;
        else if (mo.mem.base != ZYDIS_REGISTER_NONE) op.base = (uint8_t)gidx(mo.mem.base);
        if (mo.mem.index != ZYDIS_REGISTER_NONE) { op.idx = (uint8_t)gidx(mo.mem.index); op.scale = (uint8_t)__builtin_ctz(mo.mem.scale); }
        if (mo.mem.segment == ZYDIS_REGISTER_GS && m != ZYDIS_MNEMONIC_LEA) {   // K64 keeps gs_base right after r[15]
            if (op.base == NOREG) op.base = 16;
            else if (op.idx == NOREG) { op.idx = 16; op.scale = 0; }
            else return FL_WRITES | FL_READS;
        }
        if (mo.mem.segment == ZYDIS_REGISTER_FS && m != ZYDIS_MNEMONIC_LEA) return FL_WRITES | FL_READS;
    }
    if (R(0)) op.d = (uint8_t)(RX(0) ? o[0].reg.value - ZYDIS_REGISTER_XMM0 : (isg64(o[0].reg.value) || isg32(o[0].reg.value) || isg16(o[0].reg.value) || isg8(o[0].reg.value)) ? gidx(o[0].reg.value) : 0);
    if (R(1)) op.s = (uint8_t)(RX(1) ? o[1].reg.value - ZYDIS_REGISTER_XMM0 : (isg64(o[1].reg.value) || isg32(o[1].reg.value) || isg16(o[1].reg.value) || isg8(o[1].reg.value)) ? gidx(o[1].reg.value) : 0);
    if (I(1)) op.imm = (uint64_t)o[1].imm.value.s;
    const bool lock = (i.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    int cc = cc_of(m);
    if (cc >= 0) {
        op.cc = (uint8_t)cc;
        if (i.meta.category == ZYDIS_CATEGORY_COND_BR) {
            op.h = (uint16_t)(H_JCC0 + cc);
            op.imm = op.next + (uint64_t)o[0].imm.value.s;
            *ends = true;
            return FL_READS;
        }
        if (nv == 1 && R(0) && low8(o[0])) { op.h = H_SETCC; return FL_READS; }
        if (nv == 2 && RG(0) && RG(1)) { op.h = w ? H_CMOV64 : H_CMOV32; return FL_READS; }
        return FL_READS;
    }
    // op, with its forms in the handler list's order: RR32 RR64 RI32 RI64 RM32 RM64 MR32 MR64 MI32 MI64
    auto alu = [&](int first) -> bool {
        if (!wide || lock) return false;
        if (I(1)) op.imm &= immsk;
        if (R(0) && R(1)) op.h = (uint16_t)(first + w);
        else if (R(0) && I(1)) op.h = (uint16_t)(first + 2 + w);
        else if (R(0) && M(1)) op.h = (uint16_t)(first + 4 + w);
        else if (M(0) && R(1)) op.h = (uint16_t)(first + 6 + w);
        else if (M(0) && I(1)) op.h = (uint16_t)(first + 8 + w);
        else return false;
        return true;
    };
    switch (m) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2: op.h = H_NOP; return FL_NONE;
    case ZYDIS_MNEMONIC_MOV:
        if (RG(0) && RG(1)) op.h = w ? H_MOV_RR64 : H_MOV_RR32;
        else if (RG(0) && I(1)) { op.h = H_MOV_RI; op.imm &= immsk; }
        else if (RG(0) && M(1)) op.h = w ? H_LD64 : H_LD32;
        else if (M(0) && RG(1)) op.h = w ? H_ST64 : H_ST32;
        else if (M(0) && R(1) && bits == 16 && isg16(o[1].reg.value)) op.h = H_ST16;
        else if (M(0) && R(1) && bits == 8 && low8(o[1])) op.h = H_ST8;
        else if (M(0) && I(1)) op.h = bits == 8 ? H_STI8 : bits == 16 ? H_STI16 : bits == 32 ? H_STI32 : H_STI64;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVZX:
        if (!wide) return FL_NONE;
        if (M(1)) op.h = o[1].size == 8 ? H_LD8Z : H_LD16Z;
        else if (o[1].size == 16) op.h = H_R16Z;
        else if (low8(o[1])) op.h = H_R8Z;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD:
        if (!wide) return FL_NONE;
        if (M(1)) op.h = o[1].size == 8 ? (w ? H_LD8S64 : H_LD8S32) : o[1].size == 16 ? (w ? H_LD16S64 : H_LD16S32) : (w ? H_LD32S64 : H_LD32);
        else if (o[1].size == 32) op.h = w ? H_R32S64 : H_MOV_RR32;
        else if (o[1].size == 16) op.h = w ? H_R16S64 : H_R16S32;
        else if (low8(o[1])) op.h = w ? H_R8S64 : H_R8S32;
        return FL_NONE;
    case ZYDIS_MNEMONIC_LEA: if (wide) op.h = !w ? H_LEA32 : op.base != NOREG && op.idx == NOREG ? H_LEA64_BD : H_LEA64; return FL_NONE;
    case ZYDIS_MNEMONIC_ADD: alu(H_ADD_RR32); return FL_WRITES;
    case ZYDIS_MNEMONIC_SUB: alu(H_SUB_RR32); return FL_WRITES;
    case ZYDIS_MNEMONIC_AND: alu(H_AND_RR32); return FL_WRITES;
    case ZYDIS_MNEMONIC_OR: alu(H_OR_RR32); return FL_WRITES;
    case ZYDIS_MNEMONIC_XOR: if (RG(0) && RG(1) && op.d == op.s) op.h = H_ZEROf; else alu(H_XOR_RR32); return FL_WRITES;
    case ZYDIS_MNEMONIC_CMP:
        if (!alu(H_CMP_RR32) && M(0) && I(1)) { if (bits == 8) op.h = H_CMP_MI8; else if (bits == 16) op.h = H_CMP_MI16; }
        return FL_WRITES;
    case ZYDIS_MNEMONIC_TEST:
        if (RG(0) && RG(1)) op.h = w ? H_TEST_RR64 : H_TEST_RR32;
        else if (RG(0) && I(1)) { op.h = w ? H_TEST_RI64 : H_TEST_RI32; op.imm &= immsk; }
        else if (bits == 8 && R(0) && R(1) && low8(o[0]) && low8(o[1])) op.h = H_TEST_RR8;
        return FL_WRITES;
    case ZYDIS_MNEMONIC_INC: if (RG(0)) op.h = w ? H_INC64 : H_INC32; return FL_WRITES | FL_READS;
    case ZYDIS_MNEMONIC_DEC: if (RG(0)) op.h = w ? H_DEC64 : H_DEC32; return FL_WRITES | FL_READS;
    case ZYDIS_MNEMONIC_NEG: if (RG(0)) op.h = w ? H_NEG64 : H_NEG32; return FL_WRITES;
    case ZYDIS_MNEMONIC_NOT: if (RG(0)) op.h = w ? H_NOT64 : H_NOT32; return FL_NONE;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
        if (RG(0) && I(1)) {
            op.imm &= w ? 63 : 31;
            if (!op.imm) return FL_READS | FL_WRITES;
            op.h = (uint16_t)((m == ZYDIS_MNEMONIC_SHL ? H_SHL32 : m == ZYDIS_MNEMONIC_SHR ? H_SHR32 : H_SAR32) + w);
            return FL_WRITES;
        }
        return FL_READS | FL_WRITES;       // (by cl: none may change)
    case ZYDIS_MNEMONIC_IMUL:
        if (!wide || nv == 1) return FL_WRITES;
        if (nv == 2) { if (R(1)) op.h = w ? H_IMUL64_RR : H_IMUL32_RR; else if (M(1)) op.h = w ? H_IMUL64_RM : H_IMUL32_RM; }
        else if (R(1) && I(2)) { op.h = w ? H_IMUL64_RRI : H_IMUL32_RRI; op.imm = (uint64_t)o[2].imm.value.s; }
        return FL_WRITES;
    case ZYDIS_MNEMONIC_CDQ: op.h = H_CDQ; return FL_NONE;
    case ZYDIS_MNEMONIC_CQO: op.h = H_CQO; return FL_NONE;
    case ZYDIS_MNEMONIC_PUSH:
        if (R(0) && isg64(o[0].reg.value)) op.h = H_PUSH_R;
        else if (I(0)) { op.h = H_PUSH_I; op.imm = (uint64_t)o[0].imm.value.s; }
        else if (M(0) && bits == 64) op.h = H_PUSH_M;
        return FL_NONE;
    case ZYDIS_MNEMONIC_POP: if (R(0) && isg64(o[0].reg.value)) op.h = H_POP_R; return FL_NONE;
    case ZYDIS_MNEMONIC_LEAVE: op.h = H_LEAVE; return FL_NONE;
    case ZYDIS_MNEMONIC_JMP: case ZYDIS_MNEMONIC_CALL: {
        bool call = m == ZYDIS_MNEMONIC_CALL;
        *ends = true;
        if (I(0)) { op.imm = op.next + (uint64_t)o[0].imm.value.s; op.h = call ? H_CALL_D : H_JMP_D; }
        else if (R(0)) op.h = call ? H_CALL_R : H_JMP_R;
        else op.h = call ? H_CALL_M : H_JMP_M;
        return call ? FL_WRITES : FL_READS;      // (no flags survive a call: the calling convention)
    }
    case ZYDIS_MNEMONIC_RET: op.h = H_RET; op.imm = nv == 1 && I(0) ? (uint64_t)o[0].imm.value.u : 0; *ends = true; return FL_WRITES;
    // SSE
    case ZYDIS_MNEMONIC_MOVSS: op.h = M(1) ? H_MOVSS_LD : M(0) ? H_MOVSS_ST : H_MOVSS_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_MOVSD:
        if (i.meta.category == ZYDIS_CATEGORY_STRINGOP) return FL_NONE;
        op.h = M(1) ? H_MOVSD_LD : M(0) ? H_MOVSD_ST : H_MOVSD_RR;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU: case ZYDIS_MNEMONIC_LDDQU: case ZYDIS_MNEMONIC_MOVNTPS: case ZYDIS_MNEMONIC_MOVNTDQ:
        op.h = M(1) ? H_MOVAPS_LD : M(0) ? H_MOVAPS_ST : H_MOVAPS_RR;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVQ:
        if (RX(0) && R(1) && isg64(o[1].reg.value)) op.h = H_MOVQ_XR;
        else if (R(0) && isg64(o[0].reg.value) && RX(1)) op.h = H_MOVQ_RX;
        else if (RX(0) && M(1)) op.h = H_MOVSD_LD;
        else if (M(0) && RX(1)) op.h = H_MOVSD_ST;
        return FL_NONE;
    case ZYDIS_MNEMONIC_MOVD:
        if (RX(0) && RG(1)) op.h = H_MOVD_XR;
        else if (RG(0) && RX(1)) op.h = H_MOVD_RX;
        else if (RX(0) && M(1)) op.h = H_MOVSS_LD;
        else if (M(0) && RX(1)) op.h = H_MOVSS_ST;
        return FL_NONE;
    case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR:
        if (RX(0) && RX(1)) op.h = op.d == op.s ? H_XZERO : H_XORPS_RR;
        return FL_NONE;
#define FA(N, H) case ZYDIS_MNEMONIC_##N##SS: op.h = M(1) ? H_##H##SS_RM : H_##H##SS_RR; return FL_NONE; \
                 case ZYDIS_MNEMONIC_##N##SD: op.h = M(1) ? H_##H##SD_RM : H_##H##SD_RR; return FL_NONE;
    FA(ADD, FADD) FA(SUB, FSUB) FA(MUL, FMUL) FA(DIV, FDIV)
#undef FA
    case ZYDIS_MNEMONIC_CVTSS2SD: op.h = M(1) ? H_CVTSS2SD_RM : H_CVTSS2SD_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTSD2SS: op.h = M(1) ? H_CVTSD2SS_RM : H_CVTSD2SS_RR; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTSI2SD: if (R(1)) op.h = o[1].size == 64 ? H_CVTSI2SD64 : H_CVTSI2SD32; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTSI2SS: if (R(1)) op.h = o[1].size == 64 ? H_CVTSI2SS64 : H_CVTSI2SS32; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTTSD2SI: if (RX(1)) op.h = w ? H_CVTTSD2SI64 : H_CVTTSD2SI32; return FL_NONE;
    case ZYDIS_MNEMONIC_CVTTSS2SI: if (RX(1) && !w) op.h = H_CVTTSS2SI32; return FL_NONE;
    case ZYDIS_MNEMONIC_COMISS: case ZYDIS_MNEMONIC_UCOMISS: op.h = M(1) ? H_UCOMISS_RM : H_UCOMISS_RR; return FL_WRITES;
    case ZYDIS_MNEMONIC_COMISD: case ZYDIS_MNEMONIC_UCOMISD: op.h = M(1) ? H_UCOMISD_RM : H_UCOMISD_RR; return FL_WRITES;
    default: return FL_WRITES | FL_READS;    // (unknown to this pass: flags before it are kept)
    }
}

// the same handler without the flags, when nothing reads them
uint16_t without_flags(uint16_t h) {
    if (h >= H_ADD_RR32 && h <= H_XOR_MI64) {
        int k = (h - H_ADD_RR32) / 10, f = (h - H_ADD_RR32) % 10;
        if (f < 6) return (uint16_t)(H_ADD_RR32n + 6 * k + f);
    }
    if (h >= H_SHL32 && h <= H_SAR64) return (uint16_t)(H_SHL32n + (h - H_SHL32));
    if (h == H_ZEROf) return H_ZERO;
    return h;
}

Block* build(Target* t) {
    NoStop ns;
    static ZydisDecoder dec;
    static std::once_flag once;
    std::call_once(once, [] { ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64); });
    constexpr int MAX = 64;
    auto* b = new Block;
    b->va = t->va;
    auto* ops = new Op[MAX + 1];
    uint8_t fl[MAX + 1] = {};
    int n = 0;
    uint64_t va = t->va;
    bool ends = false;
    while (n < MAX && !ends) {
        uint8_t raw[15];
        // (not past the end of mapped memory: code in the last bytes of a page)
        size_t have = 15;
        uint64_t page_end = (va | 4095) + 1;
        if (page_end - va < 15) {
            size_t first = (size_t)(page_end - va);
            std::memcpy(raw, (const void*)va, first);
            ZydisDecodedInstruction probe;
            have = ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&dec, nullptr, raw, first, &probe)) ? first : 15;
        }
        if (have == 15) std::memcpy(raw, (const void*)va, 15);
        auto* in = new Insn;
        Op& op = ops[n];
        op.va = va;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, raw, have, &in->i, in->o))) {
            delete in;
            op.h = H_BAD;
            op.next = va;
            ends = true;
            ++n;
            va += 1;
            break;
        }
        for (int k = 0; k < in->i.operand_count_visible; ++k)
            if (in->o[k].type == ZYDIS_OPERAND_TYPE_MEMORY && in->o[k].mem.type != ZYDIS_MEMOP_TYPE_AGEN) { in->mem = k; break; }
        op.next = va + in->i.length;
        op.z = in;
        fl[n] = (uint8_t)choose(op, *in, &ends);
        if (op.h != H_GEN) { op.z = nullptr; delete in; }
        va = op.next;
        ++n;
    }
    if (!ends) { ops[n].h = H_FALL; ops[n].va = va; ops[n].next = va; ops[n].imm = va; fl[n] = FL_READS; ++n; }
    bool live = true;
    for (int k = n - 1; k >= 0; --k) {
        if ((fl[k] & FL_WRITES) && !live) ops[k].h = without_flags(ops[k].h);
        if (fl[k] & FL_WRITES) live = false;
        if (fl[k] & FL_READS) live = true;
    }
    b->ops = ops;
    b->len = (uint32_t)(va - t->va);
    b->raw.assign((const uint8_t*)t->va, (const uint8_t*)va);
    t->b.store(b, std::memory_order_release);      // (an old one is left: another thread may be in it)
    g_blocks.fetch_add(1, std::memory_order_relaxed);
    return b;
}
inline bool same(const uint8_t* a, const uint8_t* b, uint32_t n) {
    while (n >= 8) { uint64_t x, y; std::memcpy(&x, a, 8); std::memcpy(&y, b, 8); if (x != y) return false; a += 8; b += 8; n -= 8; }
    while (n) { if (*a++ != *b++) return false; --n; }
    return true;
}
inline Block* block_of(Target* t) {
    Block* b = t->b.load(std::memory_order_acquire);
    if (__builtin_expect(b && same(b->raw.data(), (const uint8_t*)t->va, b->len), 1)) return b;
    return build(t);
}

// ---------------------------------------------------------------- the general path: instructions without a handler
[[noreturn]] void cant(K64* c, uint64_t va, const char* why) {
    char bytes[64] = "";
    for (int k = 0; k < 15; ++k) std::snprintf(bytes + 3 * k, 4, "%02X ", m8(va + k));
    fatal("code made at run time: %s at %#llx [%s] rax=%#llx rcx=%#llx rdx=%#llx rsp=%#llx", why, (unsigned long long)va, bytes,
          (unsigned long long)c->r[0], (unsigned long long)c->r[1], (unsigned long long)c->r[2], (unsigned long long)c->r[4]);
}
inline int szk(int bits) { return bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : 3; }
inline uint64_t reg_get(K64* c, ZydisRegister r) {
    if (isg64(r)) return c->r[r - ZYDIS_REGISTER_RAX];
    if (isg32(r)) return (uint32_t)c->r[r - ZYDIS_REGISTER_EAX];
    if (isg16(r)) return (uint16_t)c->r[r - ZYDIS_REGISTER_AX];
    if (isg8(r)) { bool h; int k = g8(r, &h); return (c->r[k] >> (h ? 8 : 0)) & 0xFF; }
    return 0;
}
inline void reg_set(K64* c, ZydisRegister r, uint64_t v) {
    if (isg64(r)) c->r[r - ZYDIS_REGISTER_RAX] = v;
    else if (isg32(r)) c->r[r - ZYDIS_REGISTER_EAX] = (uint32_t)v;
    else if (isg16(r)) { uint64_t& x = c->r[r - ZYDIS_REGISTER_AX]; x = (x & ~0xFFFFull) | (v & 0xFFFF); }
    else if (isg8(r)) {
        bool h;
        int k = g8(r, &h);
        uint64_t& x = c->r[k];
        x = h ? (x & ~0xFF00ull) | ((v & 0xFF) << 8) : (x & ~0xFFull) | (v & 0xFF);
    }
}
uint64_t ea_of(K64* c, const Op& op, const ZydisDecodedOperand& o) {
    uint64_t a = o.mem.disp.has_displacement ? (uint64_t)o.mem.disp.value : 0;
    if (o.mem.base == ZYDIS_REGISTER_RIP || o.mem.base == ZYDIS_REGISTER_EIP) a += op.next;
    else if (o.mem.base != ZYDIS_REGISTER_NONE) a += reg_get(c, o.mem.base);
    if (o.mem.index != ZYDIS_REGISTER_NONE) a += reg_get(c, o.mem.index) * o.mem.scale;
    if (op.z->i.address_width == 32) a = (uint32_t)a;
    if (o.mem.segment == ZYDIS_REGISTER_GS) a += c->gs_base;
    if (o.mem.segment == ZYDIS_REGISTER_FS) a += c->fs_base;
    return a;
}
inline uint64_t mem_get(uint64_t a, int bits) { return bits == 8 ? m8(a) : bits == 16 ? m16(a) : bits == 32 ? m32(a) : m64(a); }
inline void mem_set(uint64_t a, int bits, uint64_t v) { if (bits == 8) w8(a, (uint8_t)v); else if (bits == 16) w16(a, (uint16_t)v); else if (bits == 32) w32(a, (uint32_t)v); else w64(a, v); }
inline uint64_t op_get(K64* c, const ZydisDecodedOperand& o, uint64_t ea) {
    switch (o.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: return reg_get(c, o.reg.value);
    case ZYDIS_OPERAND_TYPE_MEMORY: return mem_get(ea, o.size);
    case ZYDIS_OPERAND_TYPE_IMMEDIATE: return o.imm.value.u;
    default: return 0;
    }
}
inline void op_set(K64* c, const ZydisDecodedOperand& o, uint64_t ea, uint64_t v) {
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) reg_set(c, o.reg.value, v);
    else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) mem_set(ea, o.size, v);
}
inline void flags(K64* c, int kind, int sz, uint64_t a, uint64_t b, uint64_t r, uint64_t x) { c->lfa = a; c->lfb = b; c->lfr = r; c->lfx = x; c->lfk = KF64(kind, sz); }
inline void eager(K64* c, uint64_t f) { c->lfx = f; c->lfr = 0; c->lfk = KF64(K64F_EAGER, 3); }
inline uint64_t eflags(K64* c) { return k64eflags(c->lfk, c->lfa, c->lfb, c->lfr, c->lfx); }
inline int cond(K64* c, int cc) { return k64cond(cc, c->lfk, c->lfa, c->lfb, c->lfr, c->lfx); }

template <typename T> T swap_mem(uint64_t a, T v) {
    if (!(a & (sizeof(T) - 1))) return __atomic_exchange_n((T*)a, v, __ATOMIC_SEQ_CST);
    T old; std::memcpy(&old, (void*)a, sizeof(T)); std::memcpy((void*)a, &v, sizeof(T)); return old;
}
// a locked read-modify-write: [f] gives the new value; returns the old
template <typename F> uint64_t rmw(uint64_t a, int bits, F f) {
    auto go = [&](auto z) -> uint64_t {
        using T = decltype(z);
        if (a & (sizeof(T) - 1)) { T old; std::memcpy(&old, (void*)a, sizeof(T)); T nv = (T)f(old); std::memcpy((void*)a, &nv, sizeof(T)); return old; }
        T old = __atomic_load_n((T*)a, __ATOMIC_SEQ_CST);
        while (!__atomic_compare_exchange_n((T*)a, &old, (T)f(old), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        return old;
    };
    return bits == 8 ? go(uint8_t{}) : bits == 16 ? go(uint16_t{}) : bits == 32 ? go(uint32_t{}) : go(uint64_t{});
}

// operands for k64_vec, as the recompiler gives them (recomp64.cpp, vec_operands; no VEX forms: games are told there's no AVX)
int vcode(const ZydisDecodedOperand& o) {
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) return -2;
    if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) return -1;
    if (isx(o.reg.value)) return o.reg.value - ZYDIS_REGISTER_XMM0;
    if (isg64(o.reg.value)) return 200 + gidx(o.reg.value);
    if (isg32(o.reg.value) || isg16(o.reg.value) || isg8(o.reg.value)) return 100 + gidx(o.reg.value);
    return -1;
}

// returns 0, or a Windows exception code (a division's)
uint32_t general(K64* c, const Op& op) {
    const Insn& in = *op.z;
    const auto* o = in.o;
    const ZydisMnemonic m = in.i.mnemonic;
    const int nv = in.i.operand_count_visible;
    const uint64_t ea = in.mem >= 0 ? ea_of(c, op, o[in.mem]) : 0;
    const int bits = nv ? o[0].size : in.i.operand_width, sz = szk(bits);
    const uint64_t msk = kmask64(sz);
    const bool rep = (in.i.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
    const bool lock = in.mem == 0 && (in.i.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    auto src = [&](int k) { return o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint64_t)o[k].imm.value.s & msk : op_get(c, o[k], ea); };
    int cc = cc_of(m);
    if (cc >= 0) {
        if (in.i.meta.category == ZYDIS_CATEGORY_CMOV) { uint64_t v = op_get(c, o[1], ea); op_set(c, o[0], 0, cond(c, cc) ? v : op_get(c, o[0], 0)); }
        else op_set(c, o[0], ea, cond(c, cc) ? 1 : 0);
        return 0;
    }
    if (in.i.meta.isa_ext == ZYDIS_ISA_EXT_X87 || m == ZYDIS_MNEMONIC_FISTTP) {
        if (m == ZYDIS_MNEMONIC_FCOMI || m == ZYDIS_MNEMONIC_FUCOMI || m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) {
            int r1 = nv > 1 ? o[1].reg.value - ZYDIS_REGISTER_ST0 : 1;
            eager(c, k64comi(c->st[c->top & 7], c->st[(c->top + r1) & 7]));
            if (m == ZYDIS_MNEMONIC_FCOMIP || m == ZYDIS_MNEMONIC_FUCOMIP) k64_x87(c, op.va, ZYDIS_MNEMONIC_FSTP, 0);
            return 0;
        }
        int st = 0;
        for (int k = 0; k < nv; ++k)
            if (o[k].type == ZYDIS_OPERAND_TYPE_REGISTER && o[k].reg.value >= ZYDIS_REGISTER_ST0 && o[k].reg.value <= ZYDIS_REGISTER_ST7)
                st |= (o[k].reg.value - ZYDIS_REGISTER_ST0) << (4 * k);
        k64_x87(c, op.va, (int)m | ((in.mem >= 0 ? o[in.mem].size >> 3 : 0) << 10) | (st << 20), ea);
        return 0;
    }
    switch (m) {
    case ZYDIS_MNEMONIC_MOV: op_set(c, o[0], ea, o[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? src(1) : op_get(c, o[1], ea)); return 0;
    case ZYDIS_MNEMONIC_MOVZX: op_set(c, o[0], ea, op_get(c, o[1], ea)); return 0;
    case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD: op_set(c, o[0], ea, (uint64_t)ksx64(szk(o[1].size), op_get(c, o[1], ea)) & msk); return 0;
    case ZYDIS_MNEMONIC_LEA: op_set(c, o[0], 0, ea_of(c, op, o[1])); return 0;
    case ZYDIS_MNEMONIC_XCHG: {
        if (in.mem < 0) { uint64_t a = op_get(c, o[0], 0), b = op_get(c, o[1], 0); op_set(c, o[0], 0, b); op_set(c, o[1], 0, a); return 0; }
        const auto& ro = o[in.mem ? 0 : 1];
        uint64_t v = op_get(c, ro, 0);
        uint64_t old = bits == 8 ? swap_mem<uint8_t>(ea, (uint8_t)v) : bits == 16 ? swap_mem<uint16_t>(ea, (uint16_t)v) : bits == 32 ? swap_mem<uint32_t>(ea, (uint32_t)v) : swap_mem<uint64_t>(ea, v);
        op_set(c, ro, 0, old);
        return 0;
    }
    case ZYDIS_MNEMONIC_PUSH: { uint64_t v = op_get(c, o[0], ea); if (bits == 16) { w16(c->r[4] - 2, (uint16_t)v); c->r[4] -= 2; } else kpush64(c, v); return 0; }
    case ZYDIS_MNEMONIC_POP: { uint64_t v = bits == 16 ? m16(c->r[4]) : m64(c->r[4]); c->r[4] += bits == 16 ? 2 : 8; op_set(c, o[0], in.mem >= 0 ? ea_of(c, op, o[in.mem]) : 0, v); return 0; }
    case ZYDIS_MNEMONIC_PUSHFQ: kpush64(c, eflags(c) | 0x202u | (c->df ? 0x400u : 0)); return 0;
    case ZYDIS_MNEMONIC_POPFQ: { uint64_t v = kpop64(c); eager(c, v & 0x8D5u); c->df = (v >> 10) & 1; return 0; }
    case ZYDIS_MNEMONIC_CDQE: c->r[0] = (uint64_t)(int64_t)(int32_t)c->r[0]; return 0;
    case ZYDIS_MNEMONIC_CWDE: c->r[0] = (uint32_t)(int32_t)(int16_t)c->r[0]; return 0;
    case ZYDIS_MNEMONIC_CBW: reg_set(c, ZYDIS_REGISTER_AX, (uint64_t)(int64_t)(int8_t)c->r[0]); return 0;
    case ZYDIS_MNEMONIC_CWD: reg_set(c, ZYDIS_REGISTER_DX, (c->r[0] & 0x8000) ? 0xFFFF : 0); return 0;
    case ZYDIS_MNEMONIC_BSWAP: op_set(c, o[0], 0, bits == 64 ? __builtin_bswap64(op_get(c, o[0], 0)) : __builtin_bswap32((uint32_t)op_get(c, o[0], 0))); return 0;
    case ZYDIS_MNEMONIC_CLD: c->df = 0; return 0;
    case ZYDIS_MNEMONIC_STD: c->df = 1; return 0;
    case ZYDIS_MNEMONIC_CLC: eager(c, eflags(c) & ~(uint64_t)KFL_CF); return 0;
    case ZYDIS_MNEMONIC_STC: eager(c, eflags(c) | KFL_CF); return 0;
    case ZYDIS_MNEMONIC_CMC: eager(c, eflags(c) ^ KFL_CF); return 0;
    case ZYDIS_MNEMONIC_SAHF: eager(c, (eflags(c) & ~0xD5ull) | ((c->r[0] >> 8) & 0xD5)); return 0;
    case ZYDIS_MNEMONIC_LAHF: reg_set(c, ZYDIS_REGISTER_AH, (eflags(c) & 0xD5) | 2); return 0;
    case ZYDIS_MNEMONIC_CPUID: k64_cpuid(c); return 0;
    case ZYDIS_MNEMONIC_RDTSC: { uint64_t t = k64_rdtsc(); c->r[0] = (uint32_t)t; c->r[2] = t >> 32; return 0; }
    case ZYDIS_MNEMONIC_MFENCE: case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_SFENCE: __atomic_thread_fence(__ATOMIC_SEQ_CST); return 0;

    case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: {
        uint64_t b = src(1), a;
        auto f = [&](uint64_t x) { return m == ZYDIS_MNEMONIC_ADD ? x + b : m == ZYDIS_MNEMONIC_SUB ? x - b : m == ZYDIS_MNEMONIC_AND ? x & b : m == ZYDIS_MNEMONIC_OR ? x | b : x ^ b; };
        if (lock) a = rmw(ea, bits, f);
        else { a = op_get(c, o[0], ea); op_set(c, o[0], ea, f(a) & msk); }
        flags(c, m == ZYDIS_MNEMONIC_ADD ? K64F_ADD : m == ZYDIS_MNEMONIC_SUB ? K64F_SUB : K64F_LOGIC, sz, a, b, f(a) & msk, 0);
        return 0;
    }
    case ZYDIS_MNEMONIC_CMP: { uint64_t a = op_get(c, o[0], ea), b = src(1); flags(c, K64F_SUB, sz, a, b, (a - b) & msk, 0); return 0; }
    case ZYDIS_MNEMONIC_TEST: { uint64_t r = op_get(c, o[0], ea) & src(1); flags(c, K64F_LOGIC, sz, 0, 0, r, 0); return 0; }
    case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB: {
        uint64_t fx, cin = eflags(c) & 1, a = op_get(c, o[0], ea), b = src(1);
        uint64_t r = m == ZYDIS_MNEMONIC_ADC ? k64adc(sz, a, b, cin, &fx) : k64sbb(sz, a, b, cin, &fx);
        op_set(c, o[0], ea, r);
        eager(c, fx);
        return 0;
    }
    case ZYDIS_MNEMONIC_NOT: if (lock) rmw(ea, bits, [](uint64_t x) { return ~x; }); else op_set(c, o[0], ea, ~op_get(c, o[0], ea) & msk); return 0;
    case ZYDIS_MNEMONIC_NEG: { uint64_t a = op_get(c, o[0], ea), r = (0 - a) & msk; op_set(c, o[0], ea, r); flags(c, K64F_NEG, sz, a, 0, r, 0); return 0; }
    case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
        uint64_t d = m == ZYDIS_MNEMONIC_INC ? 1 : ~0ull, cf = eflags(c) & 1, a;
        if (lock) a = rmw(ea, bits, [&](uint64_t x) { return x + d; });
        else { a = op_get(c, o[0], ea); op_set(c, o[0], ea, (a + d) & msk); }
        flags(c, m == ZYDIS_MNEMONIC_INC ? K64F_INC : K64F_DEC, sz, a, 1, (a + d) & msk, cf);
        return 0;
    }
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
        uint32_t n = (uint32_t)op_get(c, o[1], ea) & (bits == 64 ? 63 : 31);
        if (!n) { if (bits == 32) op_set(c, o[0], ea, op_get(c, o[0], ea)); return 0; }
        uint64_t v = op_get(c, o[0], ea), fx;
        uint64_t r = m == ZYDIS_MNEMONIC_SHL ? k64shl(sz, v, n, &fx) : m == ZYDIS_MNEMONIC_SHR ? k64shr(sz, v, n, &fx) : k64sar(sz, v, n, &fx);
        op_set(c, o[0], ea, r);
        flags(c, K64F_SHIFT, sz, 0, 0, r, fx);
        return 0;
    }
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: {
        uint32_t n = (uint32_t)op_get(c, o[1], ea) & (bits == 64 ? 63 : 31);
        if (!n) return 0;
        uint64_t v = op_get(c, o[0], ea), ef = eflags(c);
        uint64_t r = m == ZYDIS_MNEMONIC_ROL ? k64rol(sz, v, n, &ef) : m == ZYDIS_MNEMONIC_ROR ? k64ror(sz, v, n, &ef) : m == ZYDIS_MNEMONIC_RCL ? k64rcl(sz, v, n, &ef) : k64rcr(sz, v, n, &ef);
        op_set(c, o[0], ea, r);
        eager(c, ef);
        return 0;
    }
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
        uint32_t n = (uint32_t)op_get(c, o[2], ea) & (bits == 64 ? 63 : 31);
        if (!n) return 0;
        uint64_t fx, d = op_get(c, o[0], ea), s = op_get(c, o[1], ea);
        uint64_t r = m == ZYDIS_MNEMONIC_SHLD ? k64shld(sz, d, s, n, &fx) : k64shrd(sz, d, s, n, &fx);
        op_set(c, o[0], ea, r);
        flags(c, K64F_SHIFT, sz, 0, 0, r, fx);
        return 0;
    }
    case ZYDIS_MNEMONIC_IMUL: {
        if (nv == 1) {
            int64_t s = ksx64(sz, op_get(c, o[0], ea));
            if (bits == 64) { __int128 p = (__int128)(int64_t)c->r[0] * s; c->r[0] = (uint64_t)p; c->r[2] = (uint64_t)(p >> 64); flags(c, K64F_MUL, 3, 0, 0, (uint64_t)p, p != (int64_t)p); }
            else {
                int64_t p = ksx64(sz, c->r[0]) * s;
                if (bits == 32) { c->r[0] = (uint32_t)p; c->r[2] = (uint32_t)(p >> 32); }
                else if (bits == 16) { reg_set(c, ZYDIS_REGISTER_AX, (uint64_t)p); reg_set(c, ZYDIS_REGISTER_DX, (uint64_t)p >> 16); }
                else reg_set(c, ZYDIS_REGISTER_AX, (uint64_t)p);
                flags(c, K64F_MUL, sz, 0, 0, (uint64_t)p, p != ksx64(sz, (uint64_t)p));
            }
            return 0;
        }
        int64_t a = ksx64(sz, op_get(c, o[nv == 3 ? 1 : 0], ea)), b = nv == 3 ? o[2].imm.value.s : ksx64(sz, op_get(c, o[1], ea));
        __int128 p = (__int128)a * b;
        op_set(c, o[0], 0, (uint64_t)p & msk);
        flags(c, K64F_MUL, sz, 0, 0, (uint64_t)p & msk, p != ksx64(sz, (uint64_t)p));
        return 0;
    }
    case ZYDIS_MNEMONIC_MUL: {
        uint64_t s = op_get(c, o[0], ea);
        if (bits == 64) { unsigned __int128 p = (unsigned __int128)c->r[0] * s; c->r[0] = (uint64_t)p; c->r[2] = (uint64_t)(p >> 64); flags(c, K64F_MUL, 3, 0, 0, (uint64_t)p, c->r[2] != 0); return 0; }
        uint64_t p = (c->r[0] & msk) * s;
        if (bits == 32) { c->r[0] = (uint32_t)p; c->r[2] = p >> 32; }
        else if (bits == 16) { reg_set(c, ZYDIS_REGISTER_AX, p); reg_set(c, ZYDIS_REGISTER_DX, p >> 16); }
        else reg_set(c, ZYDIS_REGISTER_AX, p);
        flags(c, K64F_MUL, sz, 0, 0, p, (p >> bits) != 0);
        return 0;
    }
    case ZYDIS_MNEMONIC_DIV: {
        uint64_t d = op_get(c, o[0], ea);
        if (!d) return 0xC0000094u;
        if (bits == 64) { if (c->r[2] >= d) return 0xC0000095u; k64_udiv64(c, d); }
        else if (bits == 32) { uint64_t n = (c->r[2] << 32) | (uint32_t)c->r[0]; if (n / d > 0xFFFFFFFFu) return 0xC0000095u; c->r[0] = n / d; c->r[2] = n % d; }
        else if (bits == 16) { uint32_t n = (uint32_t)(((c->r[2] & 0xFFFF) << 16) | (c->r[0] & 0xFFFF)); if (n / d > 0xFFFF) return 0xC0000095u; reg_set(c, ZYDIS_REGISTER_AX, n / d); reg_set(c, ZYDIS_REGISTER_DX, n % d); }
        else { uint32_t n = c->r[0] & 0xFFFF; if (n / d > 0xFF) return 0xC0000095u; reg_set(c, ZYDIS_REGISTER_AL, n / d); reg_set(c, ZYDIS_REGISTER_AH, n % d); }
        return 0;
    }
    case ZYDIS_MNEMONIC_IDIV: {
        int64_t d = ksx64(sz, op_get(c, o[0], ea));
        if (!d) return 0xC0000094u;
        if (bits == 64) { if (d == -1 && c->r[0] == 1ull << 63 && c->r[2] == ~0ull) return 0xC0000095u; if (k64_idiv64(c, d)) return 0xC0000095u; return 0; }
        int64_t n = bits == 32 ? (int64_t)((c->r[2] << 32) | (uint32_t)c->r[0]) : bits == 16 ? (int64_t)(int32_t)(((c->r[2] & 0xFFFF) << 16) | (c->r[0] & 0xFFFF)) : (int64_t)(int16_t)c->r[0];
        if (n == INT64_MIN && d == -1) return 0xC0000095u;
        int64_t q = n / d, r = n % d;
        if (q != ksx64(sz, (uint64_t)q)) return 0xC0000095u;
        if (bits == 32) { c->r[0] = (uint32_t)q; c->r[2] = (uint32_t)r; }
        else if (bits == 16) { reg_set(c, ZYDIS_REGISTER_AX, (uint64_t)q); reg_set(c, ZYDIS_REGISTER_DX, (uint64_t)r); }
        else { reg_set(c, ZYDIS_REGISTER_AL, (uint64_t)q); reg_set(c, ZYDIS_REGISTER_AH, (uint64_t)r); }
        return 0;
    }
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
        uint64_t n = op_get(c, o[1], ea), a = ea;
        if (in.mem == 0 && o[1].type == ZYDIS_OPERAND_TYPE_REGISTER) a += (uint64_t)((ksx64(sz, n) >> (bits == 64 ? 6 : bits == 32 ? 5 : 4)) * (bits / 8));
        n &= (uint64_t)bits - 1;
        uint64_t bit = 1ull << n, v;
        auto f = [&](uint64_t x) { return m == ZYDIS_MNEMONIC_BTS ? x | bit : m == ZYDIS_MNEMONIC_BTR ? x & ~bit : m == ZYDIS_MNEMONIC_BTC ? x ^ bit : x; };
        if (lock) v = rmw(a, bits, f);
        else { v = op_get(c, o[0], a); if (m != ZYDIS_MNEMONIC_BT) op_set(c, o[0], a, f(v)); }
        eager(c, (eflags(c) & ~(uint64_t)KFL_CF) | ((v >> n) & 1));
        return 0;
    }
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: case ZYDIS_MNEMONIC_TZCNT: case ZYDIS_MNEMONIC_LZCNT: {
        // (the game is told there's no BMI: tzcnt and lzcnt are what older CPUs run them as, bsf and bsr)
        uint64_t v = op_get(c, o[1], ea);
        uint64_t ef = eflags(c) & ~(uint64_t)KFL_ZF;
        if (!v) { eager(c, ef | KFL_ZF); return 0; }
        eager(c, ef);
        op_set(c, o[0], 0, m == ZYDIS_MNEMONIC_BSF || m == ZYDIS_MNEMONIC_TZCNT ? (uint64_t)__builtin_ctzll(v) : 63ull - (uint64_t)__builtin_clzll(v));
        return 0;
    }
    case ZYDIS_MNEMONIC_POPCNT: { uint64_t v = op_get(c, o[1], ea); op_set(c, o[0], 0, (uint64_t)__builtin_popcountll(v)); eager(c, v ? 0 : KFL_ZF); return 0; }
    case ZYDIS_MNEMONIC_CMPXCHG: {
        uint64_t acc = c->r[0] & msk, nw = op_get(c, o[1], ea), cur;
        if (in.mem == 0 && !(ea & (uint64_t)(bits / 8 - 1))) {
            auto go = [&](auto z) -> uint64_t { using T = decltype(z); T e = (T)acc; __atomic_compare_exchange_n((T*)ea, &e, (T)nw, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return e; };
            cur = bits == 8 ? go(uint8_t{}) : bits == 16 ? go(uint16_t{}) : bits == 32 ? go(uint32_t{}) : go(uint64_t{});
        } else { cur = op_get(c, o[0], ea); if (cur == acc) op_set(c, o[0], ea, nw); }
        flags(c, K64F_SUB, sz, acc, cur, (acc - cur) & msk, 0);
        if (cur != acc) reg_set(c, bits == 64 ? ZYDIS_REGISTER_RAX : bits == 32 ? ZYDIS_REGISTER_EAX : bits == 16 ? ZYDIS_REGISTER_AX : ZYDIS_REGISTER_AL, cur);
        return 0;
    }
    case ZYDIS_MNEMONIC_CMPXCHG16B: {
        unsigned __int128 e = ((unsigned __int128)c->r[2] << 64) | c->r[0], n = ((unsigned __int128)c->r[1] << 64) | c->r[3];
        bool ok = __atomic_compare_exchange_n((unsigned __int128*)ea, &e, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!ok) { c->r[0] = (uint64_t)e; c->r[2] = (uint64_t)(e >> 64); }
        eager(c, (eflags(c) & ~(uint64_t)KFL_ZF) | (ok ? KFL_ZF : 0));
        return 0;
    }
    case ZYDIS_MNEMONIC_XADD: {
        uint64_t b = op_get(c, o[1], ea), a;
        if (in.mem == 0) a = rmw(ea, bits, [&](uint64_t x) { return x + b; });
        else { a = op_get(c, o[0], 0); }
        op_set(c, o[1], 0, a);
        if (in.mem != 0) op_set(c, o[0], 0, (a + b) & msk);
        flags(c, K64F_ADD, sz, a, b, (a + b) & msk, 0);
        return 0;
    }
    // strings
    case ZYDIS_MNEMONIC_MOVSB: k64_rep_movs(c, 1, rep); return 0;
    case ZYDIS_MNEMONIC_MOVSW: k64_rep_movs(c, 2, rep); return 0;
    case ZYDIS_MNEMONIC_MOVSD: k64_rep_movs(c, 4, rep); return 0;      // (the SSE2 one has a handler)
    case ZYDIS_MNEMONIC_MOVSQ: k64_rep_movs(c, 8, rep); return 0;
    case ZYDIS_MNEMONIC_STOSB: k64_rep_stos(c, 1, rep); return 0;
    case ZYDIS_MNEMONIC_STOSW: k64_rep_stos(c, 2, rep); return 0;
    case ZYDIS_MNEMONIC_STOSD: k64_rep_stos(c, 4, rep); return 0;
    case ZYDIS_MNEMONIC_STOSQ: k64_rep_stos(c, 8, rep); return 0;
    case ZYDIS_MNEMONIC_CVTSI2SD: c->x[op.d].fd[0] = o[1].size == 64 ? (double)(int64_t)m64(ea) : (double)(int32_t)m32(ea); return 0;
    case ZYDIS_MNEMONIC_CVTSI2SS: c->x[op.d].f[0] = o[1].size == 64 ? (float)(int64_t)m64(ea) : (float)(int32_t)m32(ea); return 0;
    case ZYDIS_MNEMONIC_CVTTSS2SI: case ZYDIS_MNEMONIC_CVTTSD2SI: case ZYDIS_MNEMONIC_CVTSS2SI: case ZYDIS_MNEMONIC_CVTSD2SI: {
        bool dbl = m == ZYDIS_MNEMONIC_CVTTSD2SI || m == ZYDIS_MNEMONIC_CVTSD2SI;
        double v = in.mem >= 0 ? (dbl ? mf64(ea) : (double)mf32(ea)) : dbl ? c->x[op.s].fd[0] : (double)c->x[op.s].f[0];
        if (m == ZYDIS_MNEMONIC_CVTSS2SI || m == ZYDIS_MNEMONIC_CVTSD2SI) v = k64round(c, v);
        op_set(c, o[0], 0, bits == 64 ? (uint64_t)k64cvt64(v) : (uint32_t)k64cvt32(v));
        return 0;
    }
    case ZYDIS_MNEMONIC_LDMXCSR: c->mxcsr = m32(ea); return 0;
    case ZYDIS_MNEMONIC_STMXCSR: w32(ea, c->mxcsr); return 0;
    default: break;
    }
    // the rest of SSE: what the recompiler writes inline first, then the runtime's helper
    if (nv >= 2 && (isx(o[0].type == ZYDIS_OPERAND_TYPE_REGISTER ? o[0].reg.value : ZYDIS_REGISTER_NONE) ||
                    isx(o[1].type == ZYDIS_OPERAND_TYPE_REGISTER ? o[1].reg.value : ZYDIS_REGISTER_NONE))) {
        const uint32_t imm = nv > 2 && o[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint32_t)o[2].imm.value.u : 0;
        KX& d = c->x[op.d];
        auto b128 = [&] { KX b; if (in.mem == 1) m128(ea, &b); else b = c->x[op.s]; return b; };
        switch (m) {
        case ZYDIS_MNEMONIC_MOVQ: { uint64_t v = c->x[op.s].q[0]; d.q[0] = v; d.q[1] = 0; return 0; }
        case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVLPD: if (in.mem == 0) w64(ea, c->x[op.s].q[0]); else d.q[0] = m64(ea); return 0;
        case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVHPD: if (in.mem == 0) w64(ea, c->x[op.s].q[1]); else d.q[1] = m64(ea); return 0;
        case ZYDIS_MNEMONIC_MOVLHPS: d.q[1] = c->x[op.s].q[0]; return 0;
        case ZYDIS_MNEMONIC_MOVHLPS: d.q[0] = c->x[op.s].q[1]; return 0;
        case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR: { KX b = b128(); d.q[0] ^= b.q[0]; d.q[1] ^= b.q[1]; return 0; }
        case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDPD: case ZYDIS_MNEMONIC_PAND: { KX b = b128(); d.q[0] &= b.q[0]; d.q[1] &= b.q[1]; return 0; }
        case ZYDIS_MNEMONIC_ORPS: case ZYDIS_MNEMONIC_ORPD: case ZYDIS_MNEMONIC_POR: { KX b = b128(); d.q[0] |= b.q[0]; d.q[1] |= b.q[1]; return 0; }
        case ZYDIS_MNEMONIC_ANDNPS: case ZYDIS_MNEMONIC_ANDNPD: case ZYDIS_MNEMONIC_PANDN: { KX b = b128(); d.q[0] = ~d.q[0] & b.q[0]; d.q[1] = ~d.q[1] & b.q[1]; return 0; }
        case ZYDIS_MNEMONIC_MINSS: d.f[0] = k64minf(d.f[0], in.mem == 1 ? mf32(ea) : c->x[op.s].f[0]); return 0;
        case ZYDIS_MNEMONIC_MAXSS: d.f[0] = k64maxf(d.f[0], in.mem == 1 ? mf32(ea) : c->x[op.s].f[0]); return 0;
        case ZYDIS_MNEMONIC_MINSD: d.fd[0] = k64mind(d.fd[0], in.mem == 1 ? mf64(ea) : c->x[op.s].fd[0]); return 0;
        case ZYDIS_MNEMONIC_MAXSD: d.fd[0] = k64maxd(d.fd[0], in.mem == 1 ? mf64(ea) : c->x[op.s].fd[0]); return 0;
        case ZYDIS_MNEMONIC_SQRTSS: d.f[0] = sqrtf(in.mem == 1 ? mf32(ea) : c->x[op.s].f[0]); return 0;
        case ZYDIS_MNEMONIC_SQRTSD: d.fd[0] = sqrt(in.mem == 1 ? mf64(ea) : c->x[op.s].fd[0]); return 0;
#define PK(N, OPR) case ZYDIS_MNEMONIC_##N##PS: { KX b = b128(); for (int k = 0; k < 4; ++k) d.f[k] = d.f[k] OPR b.f[k]; return 0; } \
                   case ZYDIS_MNEMONIC_##N##PD: { KX b = b128(); for (int k = 0; k < 2; ++k) d.fd[k] = d.fd[k] OPR b.fd[k]; return 0; }
        PK(ADD, +) PK(SUB, -) PK(MUL, *) PK(DIV, /)
#undef PK
        case ZYDIS_MNEMONIC_CVTDQ2PD: { int32_t a = in.mem == 1 ? (int32_t)m32(ea) : c->x[op.s].sd[0], b = in.mem == 1 ? (int32_t)m32(ea + 4) : c->x[op.s].sd[1]; d.fd[0] = a; d.fd[1] = b; return 0; }
        case ZYDIS_MNEMONIC_CVTDQ2PS: { KX b = b128(); for (int k = 0; k < 4; ++k) d.f[k] = (float)b.sd[k]; return 0; }
        case ZYDIS_MNEMONIC_CVTPS2PD: { float a = in.mem == 1 ? mf32(ea) : c->x[op.s].f[0], b = in.mem == 1 ? mf32(ea + 4) : c->x[op.s].f[1]; d.fd[0] = a; d.fd[1] = b; return 0; }
        case ZYDIS_MNEMONIC_UNPCKLPS: { KX b = b128(), a = d; d.d[0] = a.d[0]; d.d[1] = b.d[0]; d.d[2] = a.d[1]; d.d[3] = b.d[1]; return 0; }
        case ZYDIS_MNEMONIC_UNPCKLPD: case ZYDIS_MNEMONIC_PUNPCKLQDQ: d.q[1] = in.mem == 1 ? m64(ea) : c->x[op.s].q[0]; return 0;
        case ZYDIS_MNEMONIC_SHUFPS: { KX b = b128(), a = d; d.d[0] = a.d[imm & 3]; d.d[1] = a.d[(imm >> 2) & 3]; d.d[2] = b.d[(imm >> 4) & 3]; d.d[3] = b.d[(imm >> 6) & 3]; return 0; }
        case ZYDIS_MNEMONIC_PSHUFD: { KX b = b128(); for (int k = 0; k < 4; ++k) d.d[k] = b.d[(imm >> (2 * k)) & 3]; return 0; }
        default: break;
        }
        int srcs[3], ns = 0, has = 0;
        uint32_t im = 0;
        for (int k = 1; k < nv; ++k) {
            if (o[k].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) { has = 1; im = (uint32_t)o[k].imm.value.u; }
            else if (ns < 3) srcs[ns++] = vcode(o[k]);
        }
        int dd = vcode(o[0]), a = ns >= 2 ? srcs[0] : dd, b = ns >= 2 ? srcs[1] : ns == 1 ? srcs[0] : -1;
        k64_vec(c, op.va, (int)m, dd, a, b, ea, has, im, in.mem >= 0 ? o[in.mem].size : 0);
        return 0;
    }
    static const char* name = nullptr;
    name = ZydisMnemonicGetString(m);
    cant(c, op.va, name ? name : "an instruction it doesn't know");
}

// ---------------------------------------------------------------- the guest's own exceptions
// Gives a fault to the game's vectored handlers (EXCEPTION_POINTERS, as Windows makes them); they change the context to
// where the program goes on, which is returned.
uint64_t deliver_fault(K64* c, uint64_t rip, uint64_t addr, uint32_t code) {
    static const bool say = std::getenv("KILN_INTERP_FAULTS") != nullptr;
    if (say) log("interpreted code: exception %#x at %#llx (address %#llx)", code, (unsigned long long)rip, (unsigned long long)addr);
    const uint64_t rsp = c->r[4];
    const uint64_t ctx = (rsp - 0x1000) & ~15ull, rec = ctx - 0xA0, ptrs = rec - 0x10;
    std::memset((void*)ptrs, 0, 0xB0);
    w32(rec, code);
    w64(rec + 0x10, rip);
    if (code == 0xC0000005u) { w32(rec + 0x18, 2); w64(rec + 0x28, addr); }
    seh_context_make(c, rip, ctx);
    w64(ptrs, rec);
    w64(ptrs + 8, ctx);
    for (uint64_t h : vectored_handlers()) {
        c->r[4] = ptrs - 16;
        uint32_t r = (uint32_t)call_guest(h, {ptrs});
        if (r == 0xFFFFFFFFu) return seh_context_take(c, ctx);     // EXCEPTION_CONTINUE_EXECUTION
    }
    c->r[4] = rsp;
    fatal("code made at run time: exception %#x at %#llx (address %#llx) and no handler of the game's took it", code,
          (unsigned long long)rip, (unsigned long long)addr);
}

struct sigaction g_old_segv, g_old_bus;
void on_fault(int sig, siginfo_t* si, void* uc) {
    Frame* f = t_live;
    if (f && !vectored_handlers().empty()) {
        f->fault_at = (uint64_t)si->si_addr;
        f->fault_code = 0xC0000005u;
        siglongjmp(f->fault_jb, 1);
    }
    struct sigaction& old = sig == SIGSEGV ? g_old_segv : g_old_bus;
    if (old.sa_flags & SA_SIGINFO) { if (old.sa_sigaction) { old.sa_sigaction(sig, si, uc); return; } }
    else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) { old.sa_handler(sig); return; }
    signal(sig, SIG_DFL);
}

} // namespace

bool g_runtime_code = false;
void interp_enable() {
    g_runtime_code = true;
    struct sigaction sa{};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
}

// Runs the code at [rip], entered as by a call (the return address is on the guest's stack), until it returns there.
void interp_run(K64* c, uint64_t rip) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) log("code made at run time (first at %#llx): interpreted", (unsigned long long)rip);
    if (!t_quick) t_quick = (Quick*)std::calloc(QUICK, sizeof(Quick));
    Quick* const q = t_quick;
    Frame fr;
    fr.rsp0 = c->r[4];
    fr.prev = t_frames;
    fr.seh = seh_top_get();
    fr.cur = nullptr;
    const uint64_t ret_to = m64(c->r[4]);
    t_frames = &fr;
    volatile bool faulted = false;
    volatile uint64_t start = rip;
    if (sigsetjmp(fr.jb, 0)) {         // an unwind landed in this frame
        t_frames = &fr;
        seh_top_set(fr.seh);
        k64_import_jumped_out();
        start = fr.resume;
    }
    if (sigsetjmp(fr.fault_jb, 0)) {   // an instruction faulted (jumped to from the signal's handler, or from below)
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGSEGV); sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        t_frames = &fr;
        faulted = true;
    }
    uint64_t t = start;                // where to go on
    const Op* op;
    Target* T;
    Frame* volatile& live = t_live;
    static_assert(offsetof(K64, gs_base) == 128, "gs_base follows r[15]: operand 16");
    const uint64_t* const R0 = (const uint64_t*)c;

    static const void* const L[H_COUNT] = {
#define X(n) &&L_##n,
        HANDLERS(X)
#undef X
    };
#define DISPATCH goto *L[op->h]
#define NEXT do { ++op; DISPATCH; } while (0)
#define r (c->r)
#define EA() (fr.cur = op, __atomic_signal_fence(__ATOMIC_SEQ_CST), \
              (uint64_t)op->disp + (op->base == NOREG ? 0 : R0[op->base]) + (op->idx == NOREG ? 0 : R0[op->idx] << op->scale))
#define SAVEF(k, a_, b_, r_) (c->lfa = (a_), c->lfb = (b_), c->lfr = (r_), c->lfk = (k))

    if (faulted) {
        faulted = false;
        live = nullptr;
        t = deliver_fault(c, fr.cur->va, fr.fault_at, fr.fault_code);
        live = &fr;
        goto transfer;
    }
    live = &fr;
    T = target(q, t);
    goto enter;

    // a jump or return to [t]: out of this frame when the stack is above its entry
transfer:
    if (r[4] > fr.rsp0) {
        if (t == ret_to) goto done;
        Frame* p = fr.prev;
        while (p && p->rsp0 < r[4]) p = p->prev;
        if (p) {
            p->resume = t;
            live = nullptr;
            siglongjmp(p->jb, 1);
        }
    }
    T = target(q, t);
    if (T->fn || T->host) {            // a tail call: it returns to whoever this code would have returned to
        uint64_t back = m64(r[4]);
        live = nullptr;
        if (T->fn) T->fn(c); else k64_call(c, T->va);
        live = &fr;
        t = back;
        goto transfer;
    }
enter:
    op = block_of(T)->ops;
    DISPATCH;

L_BAD: cant(c, op->va, "bytes that aren't an instruction");
L_GEN: {
        fr.cur = op;
        uint32_t e = general(c, *op);
        if (__builtin_expect(e != 0, 0)) { fr.fault_at = 0; fr.fault_code = e; siglongjmp(fr.fault_jb, 1); }
        NEXT;
    }
L_NOP: NEXT;
L_FALL: goto direct;

L_MOV_RR32: r[op->d] = (uint32_t)r[op->s]; NEXT;
L_MOV_RR64: r[op->d] = r[op->s]; NEXT;
L_MOV_RI: r[op->d] = op->imm; NEXT;
L_LD32: r[op->d] = m32(EA()); NEXT;
L_LD64: r[op->d] = m64(EA()); NEXT;
L_ST32: w32(EA(), (uint32_t)r[op->s]); NEXT;
L_ST64: w64(EA(), r[op->s]); NEXT;
L_ST8: w8(EA(), (uint8_t)r[op->s]); NEXT;
L_ST16: w16(EA(), (uint16_t)r[op->s]); NEXT;
L_STI8: w8(EA(), (uint8_t)op->imm); NEXT;
L_STI16: w16(EA(), (uint16_t)op->imm); NEXT;
L_STI32: w32(EA(), (uint32_t)op->imm); NEXT;
L_STI64: w64(EA(), op->imm); NEXT;
L_LD8Z: r[op->d] = m8(EA()); NEXT;
L_LD16Z: r[op->d] = m16(EA()); NEXT;
L_LD8S32: r[op->d] = (uint32_t)(int8_t)m8(EA()); NEXT;
L_LD16S32: r[op->d] = (uint32_t)(int16_t)m16(EA()); NEXT;
L_LD8S64: r[op->d] = (uint64_t)(int8_t)m8(EA()); NEXT;
L_LD16S64: r[op->d] = (uint64_t)(int16_t)m16(EA()); NEXT;
L_LD32S64: r[op->d] = (uint64_t)(int32_t)m32(EA()); NEXT;
L_R8Z: r[op->d] = (uint8_t)r[op->s]; NEXT;
L_R16Z: r[op->d] = (uint16_t)r[op->s]; NEXT;
L_R8S32: r[op->d] = (uint32_t)(int8_t)r[op->s]; NEXT;
L_R16S32: r[op->d] = (uint32_t)(int16_t)r[op->s]; NEXT;
L_R8S64: r[op->d] = (uint64_t)(int8_t)r[op->s]; NEXT;
L_R16S64: r[op->d] = (uint64_t)(int16_t)r[op->s]; NEXT;
L_R32S64: r[op->d] = (uint64_t)(int32_t)r[op->s]; NEXT;
L_LEA32: r[op->d] = (uint32_t)EA(); NEXT;
L_LEA64: r[op->d] = EA(); NEXT;
L_LEA64_BD: r[op->d] = r[op->base] + (uint64_t)op->disp; NEXT;

#define ALU1(N, K, T_, B, E) \
L_##N##_RR##B: { T_ a = (T_)r[op->d], b = (T_)r[op->s], v = (T_)(E); SAVEF(KF64(K, B == 64 ? 3 : 2), a, b, v); r[op->d] = v; NEXT; } \
L_##N##_RI##B: { T_ a = (T_)r[op->d], b = (T_)op->imm, v = (T_)(E); SAVEF(KF64(K, B == 64 ? 3 : 2), a, b, v); r[op->d] = v; NEXT; } \
L_##N##_RM##B: { T_ b = m##B(EA()), a = (T_)r[op->d], v = (T_)(E); SAVEF(KF64(K, B == 64 ? 3 : 2), a, b, v); r[op->d] = v; NEXT; } \
L_##N##_MR##B: { uint64_t ea = EA(); T_ a = m##B(ea), b = (T_)r[op->s], v = (T_)(E); w##B(ea, v); SAVEF(KF64(K, B == 64 ? 3 : 2), a, b, v); NEXT; } \
L_##N##_MI##B: { uint64_t ea = EA(); T_ a = m##B(ea), b = (T_)op->imm, v = (T_)(E); w##B(ea, v); SAVEF(KF64(K, B == 64 ? 3 : 2), a, b, v); NEXT; } \
L_##N##_RR##B##n: { T_ a = (T_)r[op->d], b = (T_)r[op->s]; r[op->d] = (T_)(E); NEXT; } \
L_##N##_RI##B##n: { T_ a = (T_)r[op->d], b = (T_)op->imm; r[op->d] = (T_)(E); NEXT; } \
L_##N##_RM##B##n: { T_ b = m##B(EA()), a = (T_)r[op->d]; r[op->d] = (T_)(E); NEXT; }
#define ALU(N, K, E) ALU1(N, K, uint32_t, 32, E) ALU1(N, K, uint64_t, 64, E)
    ALU(ADD, K64F_ADD, a + b) ALU(SUB, K64F_SUB, a - b) ALU(AND, K64F_LOGIC, a & b) ALU(OR, K64F_LOGIC, a | b) ALU(XOR, K64F_LOGIC, a ^ b)
#define CMPS(T_, B) \
L_CMP_RR##B: { T_ a = (T_)r[op->d], b = (T_)r[op->s]; SAVEF(KF64(K64F_SUB, B == 64 ? 3 : 2), a, b, (T_)(a - b)); NEXT; } \
L_CMP_RI##B: { T_ a = (T_)r[op->d], b = (T_)op->imm; SAVEF(KF64(K64F_SUB, B == 64 ? 3 : 2), a, b, (T_)(a - b)); NEXT; } \
L_CMP_RM##B: { T_ b = m##B(EA()), a = (T_)r[op->d]; SAVEF(KF64(K64F_SUB, B == 64 ? 3 : 2), a, b, (T_)(a - b)); NEXT; } \
L_CMP_MR##B: { T_ a = m##B(EA()), b = (T_)r[op->s]; SAVEF(KF64(K64F_SUB, B == 64 ? 3 : 2), a, b, (T_)(a - b)); NEXT; } \
L_CMP_MI##B: { T_ a = m##B(EA()), b = (T_)op->imm; SAVEF(KF64(K64F_SUB, B == 64 ? 3 : 2), a, b, (T_)(a - b)); NEXT; }
    CMPS(uint32_t, 32) CMPS(uint64_t, 64)
L_CMP_MI8: { uint8_t a = m8(EA()), b = (uint8_t)op->imm; SAVEF(KF64(K64F_SUB, 0), a, b, (uint8_t)(a - b)); NEXT; }
L_CMP_MI16: { uint16_t a = m16(EA()), b = (uint16_t)op->imm; SAVEF(KF64(K64F_SUB, 1), a, b, (uint16_t)(a - b)); NEXT; }
L_TEST_RR8: SAVEF(KF64(K64F_LOGIC, 0), 0, 0, r[op->d] & r[op->s] & 0xFF); NEXT;
L_TEST_RR32: SAVEF(KF64(K64F_LOGIC, 2), 0, 0, (uint32_t)(r[op->d] & r[op->s])); NEXT;
L_TEST_RR64: SAVEF(KF64(K64F_LOGIC, 3), 0, 0, r[op->d] & r[op->s]); NEXT;
L_TEST_RI32: SAVEF(KF64(K64F_LOGIC, 2), 0, 0, (uint32_t)(r[op->d] & op->imm)); NEXT;
L_TEST_RI64: SAVEF(KF64(K64F_LOGIC, 3), 0, 0, r[op->d] & op->imm); NEXT;
L_ZEROf: SAVEF(KF64(K64F_LOGIC, 3), 0, 0, 0); r[op->d] = 0; NEXT;
L_ZERO: r[op->d] = 0; NEXT;

#define UN(T_, B, S) \
L_INC##B: { uint64_t cf = (uint64_t)k64cf(c->lfk, c->lfa, c->lfb, c->lfr, c->lfx); T_ a = (T_)r[op->d], v = (T_)(a + 1); SAVEF(KF64(K64F_INC, S), a, 1, v); c->lfx = cf; r[op->d] = v; NEXT; } \
L_DEC##B: { uint64_t cf = (uint64_t)k64cf(c->lfk, c->lfa, c->lfb, c->lfr, c->lfx); T_ a = (T_)r[op->d], v = (T_)(a - 1); SAVEF(KF64(K64F_DEC, S), a, 1, v); c->lfx = cf; r[op->d] = v; NEXT; } \
L_NEG##B: { T_ a = (T_)r[op->d], v = (T_)(0 - a); SAVEF(KF64(K64F_NEG, S), a, 0, v); r[op->d] = v; NEXT; } \
L_NOT##B: r[op->d] = (T_)~r[op->d]; NEXT; \
L_SHL##B: { uint64_t fx, v = k64shl(S, r[op->d], (uint32_t)op->imm, &fx); SAVEF(KF64(K64F_SHIFT, S), 0, 0, v); c->lfx = fx; r[op->d] = v; NEXT; } \
L_SHR##B: { uint64_t fx, v = k64shr(S, r[op->d], (uint32_t)op->imm, &fx); SAVEF(KF64(K64F_SHIFT, S), 0, 0, v); c->lfx = fx; r[op->d] = v; NEXT; } \
L_SAR##B: { uint64_t fx, v = k64sar(S, r[op->d], (uint32_t)op->imm, &fx); SAVEF(KF64(K64F_SHIFT, S), 0, 0, v); c->lfx = fx; r[op->d] = v; NEXT; } \
L_SHL##B##n: r[op->d] = (T_)((T_)r[op->d] << op->imm); NEXT; \
L_SHR##B##n: r[op->d] = (T_)((T_)r[op->d] >> op->imm); NEXT; \
L_SAR##B##n: r[op->d] = (T_)((std::make_signed_t<T_>)r[op->d] >> op->imm); NEXT;
    UN(uint32_t, 32, 2) UN(uint64_t, 64, 3)
#define MUL32(A_, B_) { int64_t p = (int64_t)(int32_t)(A_) * (int32_t)(B_); SAVEF(KF64(K64F_MUL, 2), 0, 0, (uint32_t)p); c->lfx = p != (int32_t)p; r[op->d] = (uint32_t)p; NEXT; }
#define MUL64(A_, B_) { int64_t p; bool ov = __builtin_mul_overflow((int64_t)(A_), (int64_t)(B_), &p); SAVEF(KF64(K64F_MUL, 3), 0, 0, (uint64_t)p); c->lfx = ov; r[op->d] = (uint64_t)p; NEXT; }
L_IMUL32_RR: MUL32(r[op->d], r[op->s])
L_IMUL64_RR: MUL64(r[op->d], r[op->s])
L_IMUL32_RM: { uint32_t b = m32(EA()); MUL32(r[op->d], b) }
L_IMUL64_RM: { uint64_t b = m64(EA()); MUL64(r[op->d], b) }
L_IMUL32_RRI: MUL32(r[op->s], op->imm)
L_IMUL64_RRI: MUL64(r[op->s], op->imm)
L_CDQ: r[2] = (uint32_t)((int32_t)r[0] >> 31); NEXT;
L_CQO: r[2] = (uint64_t)((int64_t)r[0] >> 63); NEXT;

L_PUSH_R: { uint64_t v = r[op->d]; fr.cur = op; std::memcpy((void*)(r[4] - 8), &v, 8); r[4] -= 8; NEXT; }
L_PUSH_I: { uint64_t v = op->imm; fr.cur = op; std::memcpy((void*)(r[4] - 8), &v, 8); r[4] -= 8; NEXT; }
L_PUSH_M: { uint64_t v = m64(EA()); std::memcpy((void*)(r[4] - 8), &v, 8); r[4] -= 8; NEXT; }
L_POP_R: { uint64_t sp = r[4], v; std::memcpy(&v, (void*)sp, 8); r[4] = sp + 8; r[op->d] = v; NEXT; }
L_LEAVE: { uint64_t bp = r[5], v; fr.cur = op; std::memcpy(&v, (void*)bp, 8); r[4] = bp + 8; r[5] = v; NEXT; }
L_SETCC: { uint64_t& x = r[op->d]; x = (x & ~0xFFull) | (uint64_t)cond(c, op->cc); NEXT; }
L_CMOV32: r[op->d] = (uint32_t)(cond(c, op->cc) ? r[op->s] : r[op->d]); NEXT;
L_CMOV64: if (cond(c, op->cc)) r[op->d] = r[op->s]; NEXT;

#define JC(n) L_JCC##n: if (k64cond(n, c->lfk, c->lfa, c->lfb, c->lfr, c->lfx)) goto direct; goto fallthrough;
    JC(0) JC(1) JC(2) JC(3) JC(4) JC(5) JC(6) JC(7) JC(8) JC(9) JC(10) JC(11) JC(12) JC(13) JC(14) JC(15)
fallthrough:
    T = target(q, op->next);
    goto enter;
direct:                                // to op->imm, an address known when the block was made
    T = op->link.load(std::memory_order_acquire);
    if (__builtin_expect(!T, 0)) { T = target(q, op->imm); const_cast<Op*>(op)->link.store(T, std::memory_order_release); }
    if (__builtin_expect(T->fn != nullptr || T->host, 0)) { t = op->imm; goto transfer; }
    goto enter;
L_JMP_D:                               // (Mono's tail jumps between methods go this way too: the stack is this frame's own)
    if (r[4] > fr.rsp0) { t = op->imm; goto transfer; }
    goto direct;
L_JMP_R: t = r[op->d]; goto transfer;
L_JMP_M: t = m64(EA()); goto transfer;
L_CALL_D:
    T = op->link.load(std::memory_order_acquire);
    if (__builtin_expect(!T, 0)) { T = target(q, op->imm); const_cast<Op*>(op)->link.store(T, std::memory_order_release); }
    goto call;
L_CALL_R: T = target(q, r[op->d]); goto call;
L_CALL_M: T = target(q, m64(EA())); goto call;
call:
    r[4] -= 8;
    { uint64_t nx = op->next; std::memcpy((void*)r[4], &nx, 8); }
    if (T->fn || T->host) {
        const Op* at = op;
        live = nullptr;
        if (T->fn) T->fn(c); else k64_call(c, T->va);
        live = &fr;                    // (an unwind into this frame comes back through sigsetjmp above)
        T = target(q, at->next);
    }
    goto enter;
L_RET: {
        uint64_t sp = r[4];
        std::memcpy(&t, (void*)sp, 8);
        r[4] = sp + 8 + op->imm;
        if (__builtin_expect(r[4] > fr.rsp0, 0)) goto transfer;
        T = target(q, t);
        if (__builtin_expect(T->fn || T->host, 0)) cant(c, op->va, "a return into compiled code that isn't this code's caller");
        goto enter;
    }

L_MOVSS_LD: { uint32_t v = m32(EA()); c->x[op->d].q[0] = v; c->x[op->d].q[1] = 0; NEXT; }
L_MOVSS_ST: w32(EA(), c->x[op->s].d[0]); NEXT;
L_MOVSS_RR: c->x[op->d].d[0] = c->x[op->s].d[0]; NEXT;
L_MOVSD_LD: { uint64_t v = m64(EA()); c->x[op->d].q[0] = v; c->x[op->d].q[1] = 0; NEXT; }
L_MOVSD_ST: w64(EA(), c->x[op->s].q[0]); NEXT;
L_MOVSD_RR: c->x[op->d].q[0] = c->x[op->s].q[0]; NEXT;
L_MOVAPS_RR: c->x[op->d] = c->x[op->s]; NEXT;
L_MOVAPS_LD: { KX v; m128(EA(), &v); c->x[op->d] = v; NEXT; }
L_MOVAPS_ST: w128(EA(), &c->x[op->s]); NEXT;
L_MOVQ_XR: c->x[op->d].q[0] = r[op->s]; c->x[op->d].q[1] = 0; NEXT;
L_MOVQ_RX: r[op->d] = c->x[op->s].q[0]; NEXT;
L_MOVD_XR: c->x[op->d].q[0] = (uint32_t)r[op->s]; c->x[op->d].q[1] = 0; NEXT;
L_MOVD_RX: r[op->d] = c->x[op->s].d[0]; NEXT;
L_XZERO: c->x[op->d].q[0] = c->x[op->d].q[1] = 0; NEXT;
L_XORPS_RR: c->x[op->d].q[0] ^= c->x[op->s].q[0]; c->x[op->d].q[1] ^= c->x[op->s].q[1]; NEXT;
#define FA(N, O) \
L_##N##SS_RR: c->x[op->d].f[0] = c->x[op->d].f[0] O c->x[op->s].f[0]; NEXT; \
L_##N##SS_RM: { float b = mf32(EA()); c->x[op->d].f[0] = c->x[op->d].f[0] O b; NEXT; } \
L_##N##SD_RR: c->x[op->d].fd[0] = c->x[op->d].fd[0] O c->x[op->s].fd[0]; NEXT; \
L_##N##SD_RM: { double b = mf64(EA()); c->x[op->d].fd[0] = c->x[op->d].fd[0] O b; NEXT; }
    FA(FADD, +) FA(FSUB, -) FA(FMUL, *) FA(FDIV, /)
L_CVTSS2SD_RR: c->x[op->d].fd[0] = c->x[op->s].f[0]; NEXT;
L_CVTSS2SD_RM: c->x[op->d].fd[0] = mf32(EA()); NEXT;
L_CVTSD2SS_RR: c->x[op->d].f[0] = (float)c->x[op->s].fd[0]; NEXT;
L_CVTSD2SS_RM: c->x[op->d].f[0] = (float)mf64(EA()); NEXT;
L_CVTSI2SD32: c->x[op->d].fd[0] = (int32_t)r[op->s]; NEXT;
L_CVTSI2SS32: c->x[op->d].f[0] = (float)(int32_t)r[op->s]; NEXT;
L_CVTSI2SD64: c->x[op->d].fd[0] = (double)(int64_t)r[op->s]; NEXT;
L_CVTSI2SS64: c->x[op->d].f[0] = (float)(int64_t)r[op->s]; NEXT;
L_CVTTSD2SI32: r[op->d] = (uint32_t)k64cvt32(c->x[op->s].fd[0]); NEXT;
L_CVTTSD2SI64: r[op->d] = (uint64_t)k64cvt64(c->x[op->s].fd[0]); NEXT;
L_CVTTSS2SI32: r[op->d] = (uint32_t)k64cvt32(c->x[op->s].f[0]); NEXT;
#define EAGER(v) (c->lfx = (v), c->lfr = 0, c->lfk = KF64(K64F_EAGER, 3))
L_UCOMISS_RR: EAGER(k64comi(c->x[op->d].f[0], c->x[op->s].f[0])); NEXT;
L_UCOMISD_RR: EAGER(k64comi(c->x[op->d].fd[0], c->x[op->s].fd[0])); NEXT;
L_UCOMISS_RM: { float b = mf32(EA()); EAGER(k64comi(c->x[op->d].f[0], b)); NEXT; }
L_UCOMISD_RM: { double b = mf64(EA()); EAGER(k64comi(c->x[op->d].fd[0], b)); NEXT; }
#undef r

done:
    live = nullptr;
    t_frames = fr.prev;
}

uint64_t interp_blocks() { return g_blocks.load(std::memory_order_relaxed); }

} // namespace k64
