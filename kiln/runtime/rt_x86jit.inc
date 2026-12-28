// PocketKiln runtime - code made at run time (rt_x86interp.cpp), its busy parts as ARM64 code. Part of that file.
// SPDX-License-Identifier: MIT
//
// The interpreter counts how often each block runs; one that is busy is translated to ARM64 here. Guest registers live
// in w19-w26 while translated code runs (x27: the KCpu, x28: guest memory, x29: the frame's JitCtx), so C helpers can
// be called without saving them. A translated block:
//  - first compares the bytes it was made from with what's there now, as the interpreter does (Mono patches its code);
//  - goes on to the next block through its Target's `code`, which is the way back to the interpreter until that block
//    is translated too: nothing in translated code is ever changed;
//  - keeps the x86 flags in ARM's when the instruction that reads them is in the same block, and stores what they'd be
//    worked out from only when something further on may read them.
// An instruction without a translation calls the interpreter's general(). A bad memory access is found by the place in
// the translated code it happened at (`at` in JitBlock); every instruction reaches memory before it changes anything.
struct JitCtx {   // (offsets are used by the translated code)
    uint32_t fk, ef, fa, fb, fres;   // the flags, as the interpreter keeps them
    uint32_t esp0;
    int32_t budget;                  // backward jumps and calls until the next look at whether to stop
    uint32_t cur;                    // the instruction a helper is running for
    Target** table;
};
constexpr int JIT_TABLE_BITS = 16;
constexpr int JIT_HOT = 24;
Target* g_jit_table[1 << JIT_TABLE_BITS];
inline uint32_t jit_hash(uint32_t va) { return (va >> 1 ^ va >> 14) & ((1u << JIT_TABLE_BITS) - 1); }

struct JitBlock { const uint8_t* end; std::vector<std::pair<uint32_t, uint32_t>> at; };   // code offset -> guest address
std::mutex g_jit_mu;
std::map<const uint8_t*, JitBlock>& jit_blocks() { static auto* m = new std::map<const uint8_t*, JitBlock>; return *m; }
uint8_t *g_jit_mem = nullptr, *g_jit_at = nullptr;
constexpr size_t JIT_SIZE = 96u << 20;
void *g_jit_leave = nullptr, *g_jit_to_interp = nullptr, *g_jit_call_out = nullptr;
uint64_t (*g_jit_enter)(KCpu*, void*, JitCtx*, uint8_t*) = nullptr;
std::atomic<uint32_t> g_jit_count{0};
enum JitExit : uint32_t { JX_ENTER, JX_TRANSFER, JX_CALL_OUT, JX_BUDGET, JX_TAIL, JX_CALL_FIND, JX_RETURN };

// ---------------------------------------------------------------- helpers the translated code calls
void jit_general(JitCtx* x, KCpu* c, const Op* op) {
    uint32_t f = ef_of(x->fk, x->ef, x->fa, x->fb, x->fres);
    general(c, *op->z, op->va, f);
    x->ef = f; x->fk = FK_EF;
}
uint32_t jit_cond(JitCtx* x, uint32_t cc) { return cond((int)cc, ef_of(x->fk, x->ef, x->fa, x->fb, x->fres)); }
void jit_f_sub8(JitCtx* x, uint32_t a, uint32_t b) { x->ef = f_sub(0, a, b, (a - b) & 0xFF); x->fk = FK_EF; }
void jit_f_sub16(JitCtx* x, uint32_t a, uint32_t b) { x->ef = f_sub(1, a, b, (a - b) & 0xFFFF); x->fk = FK_EF; }
void jit_f_logic8(JitCtx* x, uint32_t r) { x->ef = kzsp(0, r & 0xFF); x->fk = FK_EF; }
void jit_f_inc(JitCtx* x, uint32_t a) { uint32_t cf = ef_of(x->fk, x->ef, x->fa, x->fb, x->fres) & KFLAG_CF; x->ef = (f_add(2, a, 1, a + 1) & ~KFLAG_CF) | cf; x->fk = FK_EF; }
void jit_f_dec(JitCtx* x, uint32_t a) { uint32_t cf = ef_of(x->fk, x->ef, x->fa, x->fb, x->fres) & KFLAG_CF; x->ef = (f_sub(2, a, 1, a - 1) & ~KFLAG_CF) | cf; x->fk = FK_EF; }
void jit_f_shift(JitCtx* x, uint32_t v, uint32_t n, uint32_t kind) {
    uint32_t fx = 0, r = kind == 0 ? kshl(2, v, n, &fx) : kind == 1 ? kshr(2, v, n, &fx) : ksar(2, v, n, &fx);
    x->ef = kzsp(2, r) | (fx & 1) | ((fx & 2) ? KFLAG_OF : 0); x->fk = FK_EF;
}
void jit_f_mul(JitCtx* x, uint32_t a, uint32_t b) { int64_t p = (int64_t)(int32_t)a * (int32_t)b; x->ef = p != (int32_t)p ? (KFLAG_CF | KFLAG_OF) : 0; x->fk = FK_EF; }
void jit_f_fcomi(JitCtx* x, double a, double b) { x->ef = kfcomi(a, b); x->fk = FK_EF; }
void jit_fcompp(KCpu* c) { kfcc(c, *kst(c, 0), *kst(c, 1)); kfpop(c); kfpop(c); }
uint32_t jit_fnstsw(KCpu* c) { return kfnstsw(c); }

// which flags matter: the carry, and the rest
enum { LF_C = 1, LF_O = 2, LF_ALL = 3 };
int flags_read(const Op& op, int fl) {
    if ((op.h >= H_JCC0 && op.h <= H_JCC15) || op.h == H_SETCC || op.h == H_CMOV)
        return op.cc == CC_B || op.cc == CC_AE ? LF_C : op.cc == CC_BE || op.cc == CC_A ? LF_ALL : LF_O;
    return fl & FL_READS ? LF_ALL : 0;
}
int flags_written(int fl) { return fl & FL_WRITES ? LF_ALL : fl & FL_PART ? LF_O : 0; }
// what the code at [va] may still read of the flags it's entered with
int flags_live_at(uint32_t va) {
    if (va < 0x10000 || va >= 0xFFE00000u || interp_compiled(va)) return LF_ALL;
    int live = 0, unknown = LF_ALL;
    for (int k = 0; k < 10; ++k) {
        Op op;
        Insn in;
        bool ends = false;
        if (!decode_one(va, &in)) return LF_ALL;
        op.va = va; op.next = va + in.i.length;
        int fl = choose(op, in, &ends);
        if (op.h >= H_JMP_D && op.h <= H_JMP_M) return live | unknown;
        live |= flags_read(op, fl) & unknown;
        if (ends && op.h >= H_JCC0 && op.h <= H_JCC15) return live | unknown;
        if (op.h == H_JECXZ || op.h == H_LOOP) return live | unknown;
        unknown &= ~flags_written(fl);
        if (!unknown || ends) return live | (ends && op.h == H_BAD ? unknown : 0);
        va = op.next;
    }
    return live | unknown;
}

// a shift of a 32-bit register by cl. (ARM's shifts take the count modulo 32 too; by 0, x86 leaves the flags alone, so
// it's translated only where nothing reads them after.) 0: not one; else the ARM instruction
uint32_t shift_by_cl(const Op& op) {
    if (op.h != H_GEN || !op.z) return 0;
    const Insn& in = *op.z;
    const ZydisMnemonic m = in.i.mnemonic;
    if (m != ZYDIS_MNEMONIC_SHL && m != ZYDIS_MNEMONIC_SHR && m != ZYDIS_MNEMONIC_SAR) return 0;
    if (in.mem >= 0 || in.o[0].size != 32 || in.o[1].type != ZYDIS_OPERAND_TYPE_REGISTER || in.o[1].reg.value != ZYDIS_REGISTER_CL) return 0;
    return m == ZYDIS_MNEMONIC_SHL ? 0x1AC02000 : m == ZYDIS_MNEMONIC_SHR ? 0x1AC02400 : 0x1AC02800;
}

struct Jit {
    std::vector<uint32_t> w;                                  // the code
    std::vector<uint64_t> lit; std::vector<std::pair<uint32_t, uint32_t>> lit_at;    // values kept after it, and the loads that need them
    std::vector<std::pair<uint32_t, uint32_t>> at;
    enum : uint32_t { ZR = 31, C = 27, MEM = 28, X = 29 };
    static uint32_t G(int r) { return 19 + (uint32_t)r; }

    uint32_t here() const { return (uint32_t)w.size(); }
    void e(uint32_t v) { w.push_back(v); }
    void movi(uint32_t d, uint32_t v) {
        if (v <= 0xFFFF) e(0x52800000 | v << 5 | d);
        else if (~v <= 0xFFFF) e(0x12800000 | (~v) << 5 | d);
        else if (!(v & 0xFFFF)) e(0x52A00000 | (v >> 16) << 5 | d);
        else { e(0x52800000 | (v & 0xFFFF) << 5 | d); e(0x72A00000 | (v >> 16) << 5 | d); }
    }
    void mov(uint32_t d, uint32_t s) { if (d != s) e(0x2A0003E0 | s << 16 | d); }
    void movx(uint32_t d, uint32_t s) { e(0xAA0003E0 | s << 16 | d); }
    void litx(uint32_t d, uint64_t v) { lit_at.push_back({here(), (uint32_t)lit.size()}); lit.push_back(v); e(0x58000000 | d); }
    void rrr(uint32_t op, uint32_t d, uint32_t n, uint32_t m) { e(op | m << 16 | n << 5 | d); }
    enum : uint32_t { ADD = 0x0B000000, ADDS = 0x2B000000, SUB = 0x4B000000, SUBS = 0x6B000000, AND = 0x0A000000, ORR = 0x2A000000, EOR = 0x4A000000,
                      BIC = 0x0A200000, LSLV = 0x1AC02000 };
    void addi(uint32_t d, uint32_t n, uint32_t v, uint32_t tmp = 15) {    // d = n + v (32 bits, flags untouched)
        if (!v) mov(d, n);
        else if (v < 4096) e(0x11000000 | v << 10 | n << 5 | d);
        else if (0 - v < 4096) e(0x51000000 | (0 - v) << 10 | n << 5 | d);
        else { movi(tmp, v); rrr(ADD, d, n, tmp); }
    }
    // guest memory at the address in wA
    enum : uint32_t { LD32 = 0xB8604800, ST32 = 0xB8204800, LD8 = 0x38604800, ST8 = 0x38204800, LD16 = 0x78604800, ST16 = 0x78204800,
                      LDS8 = 0x38E04800, LDS16 = 0x78E04800, LDFS = 0xBC604800, STFS = 0xBC204800, LDFD = 0xFC604800, STFD = 0xFC204800 };
    void m(uint32_t op, uint32_t t, uint32_t a) { e(op | a << 16 | MEM << 5 | t); }
    void ldrw(uint32_t t, uint32_t n, uint32_t off) { e(0xB9400000 | (off / 4) << 10 | n << 5 | t); }
    void strw(uint32_t t, uint32_t n, uint32_t off) { e(0xB9000000 | (off / 4) << 10 | n << 5 | t); }
    void ldrx(uint32_t t, uint32_t n, uint32_t off) { e(0xF9400000 | (off / 8) << 10 | n << 5 | t); }
    void ldpw(uint32_t a, uint32_t b, uint32_t n, uint32_t off) { e(0x29400000 | (off / 4) << 15 | b << 10 | n << 5 | a); }
    void stpw(uint32_t a, uint32_t b, uint32_t n, uint32_t off) { e(0x29000000 | (off / 4) << 15 | b << 10 | n << 5 | a); }
    void lsl(uint32_t d, uint32_t n, uint32_t s) { e(0x53000000 | ((32 - s) & 31) << 16 | (31 - s) << 10 | n << 5 | d); }
    void lsr(uint32_t d, uint32_t n, uint32_t s) { e(0x53007C00 | s << 16 | n << 5 | d); }
    void asr(uint32_t d, uint32_t n, uint32_t s) { e(0x13007C00 | s << 16 | n << 5 | d); }
    void uxtb(uint32_t d, uint32_t n) { e(0x53001C00 | n << 5 | d); }
    void uxth(uint32_t d, uint32_t n) { e(0x53003C00 | n << 5 | d); }
    void bfi8(uint32_t d, uint32_t n) { e(0x33001C00 | n << 5 | d); }
    void cmp0(uint32_t n) { e(0x7100001F | n << 5); }
    // jumps inside the block: made with a target to fill in, or to a place already passed
    uint32_t bcc(uint32_t cc) { e(0x54000000 | cc); return here() - 1; }
    uint32_t cbz(uint32_t t) { e(0x34000000 | t); return here() - 1; }
    uint32_t cbnz(uint32_t t) { e(0x35000000 | t); return here() - 1; }
    void land(uint32_t j) { w[j] |= ((here() - j) & 0x7FFFF) << 5; }
    void call(const void* f) { litx(16, (uint64_t)(uintptr_t)f); e(0xD63F0000 | 16 << 5); }
    void br(uint32_t r) { e(0xD61F0000 | r << 5); }

    void leave(uint32_t kind) { movi(0, kind); litx(16, (uint64_t)(uintptr_t)g_jit_leave); br(16); }     // (w1: the address it's about)
    void out_regs() { for (uint32_t k = 0; k < 4; ++k) stpw(19 + 2 * k, 20 + 2 * k, C, 8 * k); }
    void in_regs() { for (uint32_t k = 0; k < 4; ++k) ldpw(19 + 2 * k, 20 + 2 * k, C, 8 * k); }

    // the address of a memory operand: the register it's in (w9, or a guest register)
    uint32_t ea(const Op& op) {
        auto reg = [&](uint32_t r, uint32_t tmp) { if (r < 8) return G((int)r); ldrw(tmp, C, 4 * r); return tmp; };
        if (op.base == NOREG && op.idx == NOREG) { movi(9, op.disp); return 9; }
        uint32_t r;
        if (op.base != NOREG && op.idx == NOREG) r = reg(op.base, 9);
        else if (op.base == NOREG) { uint32_t i = reg(op.idx, 9); if (op.scale) { lsl(9, i, op.scale); r = 9; } else r = i; }
        else { uint32_t b = reg(op.base, 9), i = reg(op.idx, 10); e(ADD | i << 16 | (uint32_t)op.scale << 10 | b << 5 | 9); r = 9; }
        if (op.disp) { addi(9, r, op.disp, 10); r = 9; }
        return r;
    }

    // ---- flags
    enum Kind { K_NONE, K_SUB, K_ADD, K_INC, K_ZS, K_FCMP };
    Kind native = K_NONE;        // what ARM's flags hold now
    static int arm_cc(Kind k, int cc) {   // the ARM condition for an x86 one, or -1
        static const int8_t sub[16] = {6, 7, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12};
        static const int8_t add[16] = {6, 7, 2, 3, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12};
        static const int8_t inc[16] = {6, 7, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12};
        static const int8_t zs[16] = {-1, -1, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, -1, -1, -1, -1};
        static const int8_t fc[16] = {-1, -1, 11, 10, -1, -1, 13, 12, -1, -1, 6, 7, -1, -1, -1, -1};
        return k == K_SUB ? sub[cc] : k == K_ADD ? add[cc] : k == K_INC ? inc[cc] : k == K_ZS ? zs[cc] : k == K_FCMP ? fc[cc] : -1;
    }
    std::vector<Op*> ops;
    std::vector<int> fl, live;   // live: which flags are read after each instruction
    int live_out = 0;
    // does the instruction's translation leave ARM's flags alone?
    static bool keeps_native(uint16_t h) {
        if (h == H_GEN || h == H_FCOMIP || h == H_FCOMI) return false;   // (a shift by cl does, but it's only asked with flags live)
        return (h >= H_MOV_RR && h <= H_MOV8) || (h >= H_NOP && h <= H_FALL) || h == H_SETCC || h == H_CMOV || (h >= H_PUSH_R && h <= H_LEAVE) || h == H_CDQ ||
               h == H_NOT || h == H_SHLn || h == H_SHRn || h == H_SARn || h == H_INCn || h == H_DECn || h == H_NEGn || h == H_ZEROn ||
               (h >= H_FLD_M32 && h <= H_FCHS) || (h >= H_JCC0 && h <= H_JCC15) ||
               (h >= H_ADD_RR && h <= H_XOR_MIn && (h - H_ADD_RR) % 10 >= 5);
    }
    // must what instruction k's flags come from be stored? (no, when every reader can use ARM's)
    bool must_save(size_t k, Kind kind) {
        int want = live[k];
        for (size_t j = k + 1; j < ops.size(); ++j) {
            if (!want) return false;
            int rd = flags_read(*ops[j], fl[j]) & want;
            if (rd) {
                bool simple = (ops[j]->h >= H_JCC0 && ops[j]->h <= H_JCC15) || ops[j]->h == H_SETCC || ops[j]->h == H_CMOV;
                if (!simple || arm_cc(kind, ops[j]->cc) < 0) return true;
            }
            want &= ~flags_written(fl[j]);
            if (!keeps_native(ops[j]->h) && (want & live[j])) kind = K_NONE;
        }
        return (want & live_out) != 0;
    }
    void save_kind(FlagKind k, uint32_t res) { movi(14, k); strw(res, X, offsetof(JitCtx, fres)); strw(14, X, offsetof(JitCtx, fk)); }
    void save_ab(uint32_t a, uint32_t b) { stpw(a, b, X, offsetof(JitCtx, fa)); }

    // branches taken on condition cc: the place to land it
    uint32_t branch(int cc) {
        int a = arm_cc(native, cc);
        if (a >= 0) return bcc((uint32_t)a);
        movx(0, X); movi(1, (uint32_t)cc); call((void*)jit_cond); native = K_NONE;
        return cbnz(0);
    }

    // ---- where to go next
    void budget(uint32_t to) {   // (w1: to)
        ldrw(9, X, offsetof(JitCtx, budget));
        e(0x51000400 | 9 << 5 | 9);
        strw(9, X, offsetof(JitCtx, budget));
        uint32_t j = here(); e(0x36F80000 | 9);         // tbz w9, #31
        movi(1, to); leave(JX_BUDGET);
        w[j] |= ((here() - j) & 0x3FFF) << 5;
    }
    void chain(uint32_t va, uint32_t from, bool is_call = false) {
        Target* T = target_slow(va);
        if (T->out) { movi(1, va); leave(is_call ? JX_CALL_OUT : JX_TAIL); return; }
        if (is_call || va <= from) budget(va);
        movi(1, va);
        litx(9, (uint64_t)(uintptr_t)&T->code);
        ldrx(9, 9, 0);
        br(9);
    }
    void find(uint32_t miss) {   // to the block at w1, if it's known; otherwise out with [miss]
        lsr(9, 1, 1);
        e(EOR | 1 << 22 | 1 << 16 | 14 << 10 | 9 << 5 | 9);                        // eor w9, w9, w1, lsr #14
        e(0x53000000 | (JIT_TABLE_BITS - 1) << 10 | 9 << 5 | 9);                  // its low bits
        ldrx(10, X, offsetof(JitCtx, table));
        e(0xF8607800 | 9 << 16 | 10 << 5 | 10);                                    // ldr x10, [x10, x9, lsl #3]
        uint32_t j1 = here(); e(0xB4000000 | 10);                                  // cbz x10
        ldrw(11, 10, offsetof(Target, va));
        rrr(EOR, 11, 11, 1);
        uint32_t j2 = cbnz(11);
        ldrx(9, 10, offsetof(Target, code));
        br(9);
        w[j1] |= ((here() - j1) & 0x7FFFF) << 5;
        land(j2);
        leave(miss);
    }

    // ---- x87: st(i)'s place is worked out from the KCpu each time
    void st_place(uint32_t i) {  // w9: its number, x10: the array
        ldrw(9, C, offsetof(KCpu, top));
        if (i) { e(0x11000000 | i << 10 | 9 << 5 | 9); e(0x12000800 | 9 << 5 | 9); }
        e(0x91000000 | (uint32_t)offsetof(KCpu, st) << 10 | C << 5 | 10);
    }
    void st_ld(uint32_t d, uint32_t i) { st_place(i); e(0xFC605800 | 9 << 16 | 10 << 5 | d); }
    void st_st(uint32_t d, uint32_t i) { st_place(i); e(0xFC205800 | 9 << 16 | 10 << 5 | d); }
    void tag(bool set) {         // the tag bit of register w9
        movi(11, 1); rrr(LSLV, 11, 11, 9);
        ldrw(12, C, offsetof(KCpu, ftag)); rrr(set ? ORR : BIC, 12, 12, 11); strw(12, C, offsetof(KCpu, ftag));
    }
    void fpush(uint32_t d) {
        ldrw(9, C, offsetof(KCpu, top)); e(0x51000400 | 9 << 5 | 9); e(0x12000800 | 9 << 5 | 9); strw(9, C, offsetof(KCpu, top));
        e(0x91000000 | (uint32_t)offsetof(KCpu, st) << 10 | C << 5 | 10);
        e(0xFC205800 | 9 << 16 | 10 << 5 | d);
        tag(true);
        ldrw(12, C, offsetof(KCpu, sti_ok)); rrr(BIC, 12, 12, 11); strw(12, C, offsetof(KCpu, sti_ok));
    }
    void fpop() {
        ldrw(9, C, offsetof(KCpu, top));
        tag(false);
        e(0x11000400 | 9 << 5 | 9); e(0x12000800 | 9 << 5 | 9); strw(9, C, offsetof(KCpu, top));
    }
    void f_round(uint32_t d) {   // to single precision when the control word says so
        e(0x79400000 | (uint32_t)(offsetof(KCpu, fcw) / 2) << 10 | C << 5 | 11);   // ldrh w11
        e(0x53082400 | 11 << 5 | 11);                                             // ubfx w11, w11, #8, #2
        uint32_t j = cbnz(11);
        e(0x1E624000 | d << 5 | d); e(0x1E22C000 | d << 5 | d);
        land(j);
    }

    void general_call(const Op& op) {
        out_regs();
        movi(9, op.va); strw(9, X, offsetof(JitCtx, cur));
        movx(0, X); movx(1, C); litx(2, (uint64_t)(uintptr_t)&op);
        call((void*)jit_general);
        in_regs();
        native = K_NONE;
    }

    // op d, a, b with x86's flags for it as asked: 'want' in ARM's flags, 'save' stored
    void alu(int kind, uint32_t d, uint32_t a, uint32_t b, bool want, bool save) {   // 0 add, 1 sub, 2 and, 3 or, 4 xor
        if (save) save_ab(a, b);
        static const uint32_t plain[] = {ADD, SUB, AND, ORR, EOR};
        if (kind < 2) rrr(want ? (kind ? SUBS : ADDS) : plain[kind], d, a, b);
        else { rrr(plain[kind], d, a, b); if (want) cmp0(d); }
        if (want) native = kind == 0 ? K_ADD : K_SUB;
        if (save) save_kind(kind == 0 ? FK_ADD : kind == 1 ? FK_SUB : FK_LOGIC, d);
    }

    bool one(size_t k, uint32_t block_va);
    void* block(uint32_t va);
};

// Translates instruction k. false: it has no translation (general() runs it)
bool Jit::one(size_t k, uint32_t block_va) {
    const Op& op = *ops[k];
    const uint32_t d = G(op.d & 7), s = G(op.s & 7);
    const uint16_t h = op.h;
    const bool want = live[k] != 0;
    if (h >= H_JCC0 && h <= H_JCC15) {
        uint32_t j = branch(op.cc);
        chain(op.next, block_va);
        land(j);
        chain(op.to, block_va);
        return true;
    }
    if (h >= H_ADD_RR && h <= H_XOR_MIn) {
        const int kind = (h - H_ADD_RR) / 10, form = (h - H_ADD_RR) % 10 % 5;
        const bool save = want && must_save(k, kind == 0 ? K_ADD : K_SUB);
        switch (form) {
        case 0: alu(kind, d, d, s, want, save); break;
        case 1:
            if (kind < 2 && !want) { addi(d, d, kind ? 0 - op.imm : op.imm); break; }
            if (kind < 2 && !save && op.imm < 4096) { e((kind ? 0x71000000u : 0x31000000u) | op.imm << 10 | d << 5 | d); native = kind ? K_SUB : K_ADD; break; }
            movi(10, op.imm); alu(kind, d, d, 10, want, save); break;
        case 2: m(LD32, 10, ea(op)); alu(kind, d, d, 10, want, save); break;
        default: {
            uint32_t a = ea(op);
            m(LD32, 11, a);
            if (form == 4) movi(10, op.imm);
            alu(kind, 12, 11, form == 4 ? 10 : s, want, save);
            m(ST32, 12, a);
        } }
        return true;
    }
    auto cmp = [&](uint32_t a, uint32_t b) {
        if (!want) return;
        const bool save = must_save(k, K_SUB);
        if (save) { save_ab(a, b); rrr(SUB, 13, a, b); save_kind(FK_SUB, 13); }
        rrr(SUBS, ZR, a, b); native = K_SUB;
    };
    auto small = [&](uint32_t a, uint32_t imm, int bits) {    // a compare of 8 or 16 bits: at the top of the word
        if (!want) return;
        if (must_save(k, K_SUB)) { mov(1, a); movi(2, imm); movx(0, X); stpw(1, 2, X, offsetof(JitCtx, fa)); call(bits == 8 ? (void*)jit_f_sub8 : (void*)jit_f_sub16); ldpw(1, 2, X, offsetof(JitCtx, fa)); a = 1; }
        lsl(11, a, 32 - (uint32_t)bits); movi(12, imm << (32 - bits)); rrr(SUBS, ZR, 11, 12); native = K_SUB;
    };
    auto st_arith = [&](int kind, uint32_t dst, uint32_t a, uint32_t b) {   // 0 add, 1 sub, 2 subr, 3 mul, 4 div, 5 divr
        static const uint32_t f[] = {0x1E602800, 0x1E603800, 0x1E603800, 0x1E600800, 0x1E601800, 0x1E601800};
        if (kind == 2 || kind == 5) std::swap(a, b);
        rrr(f[kind], dst, a, b);
        f_round(dst);
    };
    if (h >= H_FADD_M32 && h <= H_FDIVR_STP) {
        const int kind = (h - H_FADD_M32) / 4, form = (h - H_FADD_M32) % 4;
        if (form < 2) {
            uint32_t a = ea(op);
            if (form == 0) { m(LDFS, 1, a); e(0x1E22C000 | 1 << 5 | 1); } else m(LDFD, 1, a);
            st_ld(0, 0);
            st_arith(kind, 0, 0, 1);
            st_st(0, 0);
        } else {
            st_ld(1, op.s); st_ld(0, op.d);
            st_arith(kind, 0, 0, 1);
            st_st(0, op.d);
        }
        strw(ZR, C, offsetof(KCpu, sti_ok));
        if (form == 3) fpop();
        return true;
    }
    switch (h) {
    case H_NOP: return true;
    case H_FALL: chain(op.to, block_va); return true;
    case H_MOV_RR: mov(d, s); return true;
    case H_MOV_RI: movi(d, op.imm); return true;
    case H_LD: case H_LDB: m(LD32, d, ea(op)); return true;
    case H_ST: case H_STB: m(ST32, s, ea(op)); return true;
    case H_ST8: m(ST8, s, ea(op)); return true;
    case H_ST16: m(ST16, s, ea(op)); return true;
    case H_STI8: case H_STI16: case H_STI: {
        uint32_t a = ea(op), v = h == H_STI8 ? op.imm & 0xFF : h == H_STI16 ? op.imm & 0xFFFF : op.imm, r = ZR;
        if (v) { movi(10, v); r = 10; }
        m(h == H_STI8 ? ST8 : h == H_STI16 ? ST16 : ST32, r, a);
        return true;
    }
    case H_LD8Z: m(LD8, d, ea(op)); return true;
    case H_LD16Z: m(LD16, d, ea(op)); return true;
    case H_LD8S: m(LDS8, d, ea(op)); return true;
    case H_LD16S: m(LDS16, d, ea(op)); return true;
    case H_R8Z: uxtb(d, s); return true;
    case H_R16Z: uxth(d, s); return true;
    case H_R8S: e(0x13001C00 | s << 5 | d); return true;
    case H_R16S: e(0x13003C00 | s << 5 | d); return true;
    case H_LEA: case H_LEAB: mov(d, ea(op)); return true;
    case H_LD8: m(LD8, 10, ea(op)); bfi8(d, 10); return true;
    case H_MOVI8: movi(10, op.imm & 0xFF); bfi8(d, 10); return true;
    case H_MOV8: bfi8(d, s); return true;
    case H_CMP_RR: cmp(d, s); return true;
    case H_CMP_RI:
        if (want && op.imm < 4096 && !must_save(k, K_SUB)) { e(0x7100001F | op.imm << 10 | d << 5); native = K_SUB; }
        else if (want) { movi(10, op.imm); cmp(d, 10); }
        return true;
    case H_CMP_RM: m(LD32, 10, ea(op)); cmp(d, 10); return true;
    case H_CMP_MR: m(LD32, 10, ea(op)); cmp(10, s); return true;
    case H_CMP_MI: m(LD32, 11, ea(op)); if (want) { movi(10, op.imm); cmp(11, 10); } return true;
    case H_CMP_MI8: m(LD8, 10, ea(op)); small(10, op.imm & 0xFF, 8); return true;
    case H_CMP_MI16: m(LD16, 10, ea(op)); small(10, op.imm & 0xFFFF, 16); return true;
    case H_CMP_RI8: if (want) { uxtb(10, d); small(10, op.imm & 0xFF, 8); } return true;
    case H_TEST_RR8:
        if (!want) return true;
        rrr(AND, 10, d, s);
        if (must_save(k, K_SUB)) { strw(10, X, offsetof(JitCtx, fa)); movx(0, X); mov(1, 10); call((void*)jit_f_logic8); ldrw(10, X, offsetof(JitCtx, fa)); }
        lsl(10, 10, 24); cmp0(10); native = K_SUB;
        return true;
    case H_TEST_RR: case H_TEST_RI: {
        if (!want) return true;
        const bool save = must_save(k, K_SUB);
        if (h == H_TEST_RI) { movi(10, op.imm); rrr(AND, 10, d, 10); } else if (d == s) mov(10, d); else rrr(AND, 10, d, s);
        cmp0(10); native = K_SUB;
        if (save) save_kind(FK_LOGIC, 10);
        return true;
    }
    case H_ZERO: case H_ZEROn:
        e(0x52800000 | d);
        if (want) { if (must_save(k, K_SUB)) save_kind(FK_LOGIC, ZR); cmp0(d); native = K_SUB; }
        return true;
    case H_INC: case H_DEC: case H_INCn: case H_DECn: {
        const bool dec = h == H_DEC || h == H_DECn;
        if (!want) { e((dec ? 0x51000400u : 0x11000400u) | d << 5 | d); return true; }
        if (must_save(k, K_INC)) { movx(0, X); mov(1, d); call(dec ? (void*)jit_f_dec : (void*)jit_f_inc); }
        e((dec ? 0x71000400u : 0x31000400u) | d << 5 | d); native = K_INC;
        return true;
    }
    case H_NEG: case H_NEGn:
        if (want && must_save(k, K_SUB)) { save_ab(ZR, d); rrr(SUBS, d, ZR, d); save_kind(FK_SUB, d); }
        else rrr(want ? SUBS : SUB, d, ZR, d);
        if (want) native = K_SUB;
        return true;
    case H_NOT: e(0x2A2003E0 | d << 16 | d); return true;
    case H_SHL: case H_SHR: case H_SAR: case H_SHLn: case H_SHRn: case H_SARn: {
        const int kind = h == H_SHL || h == H_SHLn ? 0 : h == H_SHR || h == H_SHRn ? 1 : 2;
        if (want && must_save(k, K_ZS)) { movx(0, X); mov(1, d); movi(2, op.imm); movi(3, (uint32_t)kind); call((void*)jit_f_shift); }
        if (kind == 0) lsl(d, d, op.imm); else if (kind == 1) lsr(d, d, op.imm); else asr(d, d, op.imm);
        if (want) { cmp0(d); native = K_ZS; }
        return true;
    }
    case H_IMUL_RR: case H_IMUL_RM: case H_IMUL_RRI: {
        uint32_t a = h == H_IMUL_RRI ? s : d, b = s;
        if (h == H_IMUL_RM) { m(LD32, 10, ea(op)); b = 10; }
        if (h == H_IMUL_RRI) { movi(10, op.imm); b = 10; }
        e(0x1B007C00 | b << 16 | a << 5 | 13);
        if (want) { strw(13, X, offsetof(JitCtx, fres)); mov(2, b); mov(1, a); movx(0, X); call((void*)jit_f_mul); ldrw(13, X, offsetof(JitCtx, fres)); native = K_NONE; }
        mov(d, 13);
        return true;
    }
    case H_CDQ: asr(G(2), G(0), 31); return true;
    case H_PUSH_R: e(0x51001000 | G(4) << 5 | 9); m(ST32, d, 9); mov(G(4), 9); return true;
    case H_PUSH_I: movi(10, op.imm); e(0x51001000 | G(4) << 5 | 9); m(ST32, 10, 9); mov(G(4), 9); return true;
    case H_PUSH_M: m(LD32, 11, ea(op)); e(0x51001000 | G(4) << 5 | 9); m(ST32, 11, 9); mov(G(4), 9); return true;
    case H_POP_R: m(LD32, 10, G(4)); e(0x11001000 | G(4) << 5 | G(4)); mov(d, 10); return true;
    case H_LEAVE: m(LD32, 10, G(5)); e(0x11001000 | G(5) << 5 | G(4)); mov(G(5), 10); return true;
    case H_SETCC: case H_CMOV: {
        int a = arm_cc(native, op.cc);
        if (a < 0) { movx(0, X); movi(1, op.cc); call((void*)jit_cond); native = K_NONE; }
        if (h == H_SETCC) { if (a >= 0) e(0x1A9F07E0 | ((uint32_t)a ^ 1) << 12 | 0); bfi8(d, 0); }
        else if (a >= 0) e(0x1A800000 | d << 16 | (uint32_t)a << 12 | s << 5 | d);
        else { uint32_t j = cbz(0); mov(d, s); land(j); }
        return true;
    }
    case H_JMP_D: {
        ldrw(9, X, offsetof(JitCtx, esp0));
        rrr(SUBS, ZR, G(4), 9);
        uint32_t j = bcc(9);                                // b.ls: still inside this frame
        movi(1, op.to); leave(JX_TRANSFER);
        land(j);
        chain(op.to, block_va);
        return true;
    }
    case H_JMP_R: mov(1, d); leave(JX_TRANSFER); return true;
    case H_JMP_M: m(LD32, 1, ea(op)); leave(JX_TRANSFER); return true;
    case H_CALL_D: case H_CALL_R: case H_CALL_M:
        if (h == H_CALL_R) mov(1, d);
        if (h == H_CALL_M) m(LD32, 1, ea(op));
        movi(10, op.next); e(0x51001000 | G(4) << 5 | 9); m(ST32, 10, 9); mov(G(4), 9);
        if (h == H_CALL_D) chain(op.to, block_va, true); else find(JX_CALL_FIND);
        return true;
    case H_RET: {
        m(LD32, 1, G(4));
        addi(G(4), G(4), 4 + op.imm);
        ldrw(9, X, offsetof(JitCtx, esp0));
        rrr(SUBS, ZR, G(4), 9);
        uint32_t j = bcc(9);                                // b.ls: still inside this frame
        leave(JX_RETURN);
        land(j);
        find(JX_ENTER);
        return true;
    }
    case H_JECXZ: { uint32_t j = cbz(G(1)); chain(op.next, block_va); land(j); chain(op.to, block_va); return true; }
    case H_LOOP: { e(0x51000400 | G(1) << 5 | G(1)); uint32_t j = cbnz(G(1)); chain(op.next, block_va); land(j); chain(op.to, block_va); return true; }
    case H_FLD_M32: m(LDFS, 0, ea(op)); e(0x1E22C000); fpush(0); return true;
    case H_FLD_M64: m(LDFD, 0, ea(op)); fpush(0); return true;
    case H_FLD_ST: st_ld(0, op.d); fpush(0); return true;
    case H_FILD32: m(LD32, 11, ea(op)); e(0x1E620000 | 11 << 5); fpush(0); return true;
    case H_FST_M32: case H_FSTP_M32: case H_FST_M64: case H_FSTP_M64: {
        uint32_t a = ea(op);
        if (a == 9) { mov(13, 9); a = 13; }
        st_ld(0, 0);
        if (h == H_FST_M32 || h == H_FSTP_M32) { e(0x1E624000); m(STFS, 0, a); } else m(STFD, 0, a);
        if (h == H_FSTP_M32 || h == H_FSTP_M64) fpop();
        return true;
    }
    case H_FSTP_ST: if (op.d) { st_ld(0, 0); st_st(0, op.d); tag(true); } fpop(); return true;
    case H_FLD1: e(0x1E6E1000); fpush(0); return true;
    case H_FLDZ: e(0x9E6703E0); fpush(0); return true;
    case H_FCHS: st_ld(0, 0); e(0x1E614000); st_st(0, 0); strw(ZR, C, offsetof(KCpu, sti_ok)); return true;
    case H_FCOMI: case H_FCOMIP:
        st_ld(0, 0); st_ld(1, op.s);
        if (want && must_save(k, K_FCMP)) { movx(0, X); call((void*)jit_f_fcomi); st_ld(0, 0); st_ld(1, op.s); }
        if (h == H_FCOMIP) fpop();
        if (want) { e(0x1E602000 | 1 << 16); native = K_FCMP; }
        return true;
    default: break;
    }
    if (h == H_GEN) {
        if (uint32_t sh = want ? 0 : shift_by_cl(op)) { rrr(sh, d, d, G(1)); return true; }
        const ZydisMnemonic mn = op.z->i.mnemonic;
        if (mn == ZYDIS_MNEMONIC_FCOMPP || mn == ZYDIS_MNEMONIC_FUCOMPP) { movx(0, C); call((void*)jit_fcompp); native = K_NONE; return true; }
        if (mn == ZYDIS_MNEMONIC_FNSTSW && op.z->mem < 0) { movx(0, C); call((void*)jit_fnstsw); e(0x33003C00 | 0 << 5 | G(0)); native = K_NONE; return true; }
    }
    return false;
}

void* Jit::block(uint32_t va) {
    auto* tmp = new Op[BLOCK_MAX + 1];
    uint8_t f[BLOCK_MAX + 1] = {};
    uint32_t end = va;
    const int n = decode_run(va, tmp, f, &end);
    const uint32_t len = end - va;
    std::vector<uint8_t> raw(KMEM + va, KMEM + va + len);
    if (tmp[n - 1].h == H_BAD) { for (int k = 0; k < n; ++k) delete tmp[k].z; delete[] tmp; return nullptr; }
    for (int k = 0; k < n; ++k) { ops.push_back(&tmp[k]); fl.push_back(f[k]); }
    // which flags are read after each instruction
    const Op& last = tmp[n - 1];
    const bool two = (last.h >= H_JCC0 && last.h <= H_JCC15) || last.h == H_JECXZ || last.h == H_LOOP;
    if (two) live_out = flags_live_at(last.next) | flags_live_at(last.to);
    else if (last.h == H_FALL || last.h == H_JMP_D) live_out = flags_live_at(last.to);
    else if (last.h == H_JMP_R || last.h == H_JMP_M) live_out = LF_ALL;
    if (last.h == H_FALL || last.h == H_JMP_D || last.h == H_JECXZ || last.h == H_LOOP) fl[n - 1] = 0;   // (they read none themselves)
    live.resize(n);
    int l = live_out;
    for (int k = n - 1; k >= 0; --k) {
        live[k] = l;
        if (!l && shift_by_cl(tmp[k])) fl[k] = 0;      // (then it needs none before it either)
        if (k == n - 1 && last.h >= H_JMP_D && last.h <= H_RET) { if (last.h >= H_CALL_D) l = 0; continue; }
        l &= ~flags_written(fl[k]);
        l |= flags_read(tmp[k], fl[k]);
    }

    // the bytes it's made from, as they are now?
    movi(9, va); e(0x8B000000 | 9 << 16 | MEM << 5 | 9);          // x9: the code
    uint32_t off = 0;
    const uint32_t rawlit = here(); e(0);                         // adr x14, the copy (filled in below)
    movx(12, ZR);
    if (len >= 16) {
        for (; off + 16 <= len; off += 16) {
            uint32_t v = off ? 1 : 0;
            e(0x3DC00000 | (off / 16) << 10 | 9 << 5 | v); e(0x3DC00000 | (off / 16) << 10 | 14 << 5 | 2);
            e(0x6E201C00 | 2 << 16 | v << 5 | v);
            if (off) e(0x4EA01C00 | 1 << 16 | 0 << 5 | 0);
        }
        e(0x9E660000 | 0 << 5 | 12); e(0x4E183C00 | 0 << 5 | 13); e(0xAA000000 | 13 << 16 | 12 << 5 | 12);
    }
    auto rest = [&](uint32_t at_, uint32_t op_, uint32_t op_lit) { e(op_ | at_ << 12 | 9 << 5 | 10); e(op_lit | at_ << 12 | 14 << 5 | 11); e(0xCA000000 | 11 << 16 | 10 << 5 | 10); e(0xAA000000 | 10 << 16 | 12 << 5 | 12); };
    if (off && off < len) { e(0x91000000 | off << 10 | 9 << 5 | 9); e(0x91000000 | off << 10 | 14 << 5 | 14); }
    uint32_t left = len - off, o = 0;                             // (under 16)
    if (left & 8) { rest(o, 0xF8400000, 0xF8400000); o += 8; }    // ldur x, w, h, b
    if (left & 4) { rest(o, 0xB8400000, 0xB8400000); o += 4; }
    if (left & 2) { rest(o, 0x78400000, 0x78400000); o += 2; }
    if (left & 1) rest(o, 0x38400000, 0x38400000);
    uint32_t ok = here(); e(0xB4000000 | 12);                     // cbz x12
    movi(1, va); leave(JX_ENTER);
    w[ok] |= ((here() - ok) & 0x7FFFF) << 5;

    // without the flags where nothing reads them, as the interpreter's blocks; then each instruction
    for (int k = 0; k < n; ++k) if ((fl[k] & (FL_WRITES | FL_PART)) && !live[k]) tmp[k].h = without_flags(tmp[k].h);
    for (int k = 0; k < n; ++k) {
        at.push_back({here(), tmp[k].va});
        if (!one((size_t)k, va)) {
            if (!tmp[k].z) { auto* in = new Insn; decode_one(tmp[k].va, in); tmp[k].z = in; }
            // (its Op stays: the translated code hands it to general())
            auto* keep = new Op;
            keep->va = tmp[k].va; keep->next = tmp[k].next; keep->z = tmp[k].z; tmp[k].z = nullptr;
            general_call(*keep);
        }
    }
    for (int k = 0; k < n; ++k) delete tmp[k].z;
    delete[] tmp;

    // into place: the code, its values, the copy of the bytes
    if (w.size() & 1) e(0xD503201F);
    const uint32_t code_n = here();
    for (auto& [p, q] : lit_at) w[p] |= ((code_n + 2 * q - p) & 0x7FFFF) << 5;
    uint32_t raw_at = 4 * code_n + 8 * (uint32_t)lit.size();
    raw_at = (raw_at + 15) & ~15u;
    { uint32_t delta = raw_at - 4 * rawlit; w[rawlit] = 0x10000000 | (delta & 3) << 29 | (delta >> 2 & 0x7FFFF) << 5 | 14; }
    const size_t total = (raw_at + len + 15 + 16) & ~(size_t)15;
    if ((size_t)(g_jit_at - g_jit_mem) + total > JIT_SIZE) return nullptr;
    uint8_t* p = g_jit_at;
    g_jit_at += total;
    memcpy(p, w.data(), 4 * code_n);
    memcpy(p + 4 * code_n, lit.data(), 8 * lit.size());
    memcpy(p + raw_at, raw.data(), len);
    __builtin___clear_cache((char*)p, (char*)p + total);
    JitBlock& b = jit_blocks()[p];
    b.end = p + 4 * code_n;
    for (auto& [o, g] : at) b.at.push_back({4 * o, g});
    return p;
}

void jit_init() {
    void* p = mmap(nullptr, JIT_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { log("code made at run time: this phone gives no memory for translated code; it's all interpreted"); return; }
    g_jit_mem = g_jit_at = (uint8_t*)p;
    auto put = [&](Jit& j) {
        if (j.w.size() & 1) j.e(0xD503201F);
        for (auto& [a, q] : j.lit_at) j.w[a] |= ((j.here() + 2 * q - a) & 0x7FFFF) << 5;
        uint8_t* at = g_jit_at;
        memcpy(at, j.w.data(), 4 * j.w.size());
        memcpy(at + 4 * j.w.size(), j.lit.data(), 8 * j.lit.size());
        g_jit_at += (4 * j.w.size() + 8 * j.lit.size() + 15) & ~(size_t)15;
        return (void*)at;
    };
    {   // in: (KCpu*, code, JitCtx*, guest memory)
        Jit j;
        j.e(0xA9BA7BFD);                                                    // stp x29, x30, [sp, #-96]!
        for (uint32_t k = 0; k < 5; ++k) j.e(0xA9000000 | (2 + 2 * k) << 15 | (20 + 2 * k) << 10 | 31 << 5 | (19 + 2 * k));
        j.movx(Jit::C, 0); j.movx(Jit::X, 2); j.movx(Jit::MEM, 3);
        j.in_regs();
        j.br(1);
        g_jit_enter = (uint64_t (*)(KCpu*, void*, JitCtx*, uint8_t*))put(j);
    }
    {   // out: w0 why, w1 the guest address
        Jit j;
        j.out_regs();
        j.e(0x2A0103E1);                                                    // mov w1, w1
        j.e(0xAA000000 | 1 << 16 | 32 << 10 | 0 << 5 | 0);                  // x0 |= x1 << 32
        for (uint32_t k = 0; k < 5; ++k) j.e(0xA9400000 | (2 + 2 * k) << 15 | (20 + 2 * k) << 10 | 31 << 5 | (19 + 2 * k));
        j.e(0xA8C67BFD);                                                    // ldp x29, x30, [sp], #96
        j.e(0xD65F03C0);
        g_jit_leave = put(j);
    }
    { Jit j; j.leave(JX_ENTER); g_jit_to_interp = put(j); }
    { Jit j; j.leave(JX_CALL_OUT); g_jit_call_out = put(j); }
    __builtin___clear_cache((char*)g_jit_mem, (char*)g_jit_at);
}

// a busy block's translation (null: it hasn't one)
void* jit_compile(uint32_t va) {
    std::lock_guard<std::mutex> lk(g_jit_mu);
    if (!g_jit_mem) return nullptr;
    Jit j;
    void* p = j.block(va);
    if (p && g_jit_count.fetch_add(1) == 0) log("code made at run time: busy parts translated to ARM64");
    return p;
}

// From the signal's handler: when [pc] is in translated code, the guest instruction there
bool jit_where(const uint8_t* pc, uint32_t* va) {
    if (!g_jit_mem || pc < g_jit_mem || pc >= g_jit_at) return false;
    std::lock_guard<std::mutex> lk(g_jit_mu);
    auto it = jit_blocks().upper_bound(pc);
    if (it == jit_blocks().begin()) return false;
    --it;
    if (pc >= it->second.end) return false;
    const uint32_t off = (uint32_t)(pc - it->first);
    bool found = false;
    for (auto& [o, g] : it->second.at) { if (o > off) break; *va = g; found = true; }
    return found;
}
