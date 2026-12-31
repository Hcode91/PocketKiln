// PocketRelic engine - one emulated 32-bit ARM CPU on dynarmic (see cpu.h): guest calls,
// memory callbacks, and svc thunks that run host functions.
#include "cpu.h"

#include <cstring>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>

namespace po {

namespace {
thread_local Cpu *t_current = nullptr;
}

// CP15: only the thread register (TLS pointer) and the barrier operations old ARM code uses.
struct Cp15 final : public Dynarmic::A32::Coprocessor {
    using CoprocReg = Dynarmic::A32::CoprocReg;
    uint32_t *tls;
    uint32_t sink = 0;
    explicit Cp15(uint32_t *t) : tls(t) {}
    std::optional<Callback> CompileInternalOperation(bool, unsigned, CoprocReg, CoprocReg, CoprocReg, unsigned) override { return std::nullopt; }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned op1, CoprocReg crn, CoprocReg crm, unsigned op2) override {
        if (!two && op1 == 0 && crn == CoprocReg::C7) return &sink;  // CP15 DMB/DSB/ISB
        (void)crm, (void)op2;
        return {};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, CoprocReg) override { return {}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned op1, CoprocReg crn, CoprocReg crm, unsigned op2) override {
        if (!two && op1 == 0 && crn == CoprocReg::C13 && crm == CoprocReg::C0 && (op2 == 3 || op2 == 2)) return tls;
        return {};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, CoprocReg) override { return {}; }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<std::uint8_t>) override { return std::nullopt; }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<std::uint8_t>) override { return std::nullopt; }
};

struct Cpu::Impl final : public Dynarmic::A32::UserCallbacks {
    Cpu &cpu;
    Runtime &rt;
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    size_t proc_id = 0;

    ~Impl() { jit.reset(); rt.release_processor_id(proc_id); }
    Impl(Cpu &c) : cpu(c), rt(c.rt) {
        Dynarmic::A32::UserConfig cfg;
        cfg.callbacks = this;
        cfg.processor_id = proc_id = rt.next_processor_id();
        cfg.global_monitor = rt.monitor.get();
        cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(rt.mem.base());
        cfg.fastmem_exclusive_access = true;
        cfg.recompile_on_fastmem_failure = true;
        cfg.enable_cycle_counting = false;
        cfg.define_unpredictable_behaviour = true;
        cfg.arch_version = Dynarmic::A32::ArchVersion::v7;
        cfg.code_cache_size = 64 * 1024 * 1024;
        cfg.coprocessors[15] = std::make_shared<Cp15>(&c.tls);
        if (rt.precise_faults) {
            // Mono turns a fault on a null object into a NullReferenceException, so a fault has to stop at the exact
            // instruction with every register in place.
            cfg.check_halt_on_memory_access = true;
            cfg.recompile_on_fastmem_failure = false;
            cfg.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        jit = std::make_unique<Dynarmic::A32::Jit>(cfg);
    }

    // Slow-path memory callbacks. Plain accesses only get here when fastmem faults (unmapped guest memory), but the
    // ARM64 translator also sends every exclusive access (ldrex/strex) this way, whose memory is there.
    uint32_t fault_addr = 0;
    bool fault(uint32_t a) {
        if (!rt.precise_faults || !rt.on_fault) return false;
        fault_addr = a;
        jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        return true;
    }
    template <typename T> T rd(uint32_t a) {
        if (rt.mem.usable(a, sizeof(T))) {
            T v;
            std::memcpy(&v, rt.mem.host(a), sizeof v);
            return v;
        }
        if (fault(a)) return 0;
        rt.stop(StopReason::BadMemory, "game read unmapped memory at 0x" + hex(a) + " (pc 0x" + hex(jit->Regs()[15]) + ")");
        jit->HaltExecution();
        return 0;
    }
    template <typename T> bool swap(uint32_t a, T v, T expected) {
        if (!rt.mem.usable(a, sizeof(T))) { wr(a, v); return false; }
        return __atomic_compare_exchange_n(rt.mem.ptr<T>(a), &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    template <typename T> void wr(uint32_t a, T v) {
        if (rt.mem.usable(a, sizeof(T))) { std::memcpy(rt.mem.host(a), &v, sizeof v); return; }
        if (fault(a)) return;
        rt.stop(StopReason::BadMemory, "game wrote unmapped memory at 0x" + hex(a) + " (pc 0x" + hex(jit->Regs()[15]) + ")");
        jit->HaltExecution();
    }
    static std::string hex(uint32_t v) {
        char b[16];
        snprintf(b, sizeof b, "%08x", v);
        return b;
    }

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr a) override {
        // a call to nowhere (a function the game didn't find): an undefined instruction, so it ends in ExceptionRaised
        if (!rt.mem.usable(a, 4)) return (jit->Cpsr() & 0x20) ? 0xde00de00u : 0xe7f000f0u;
        uint32_t v;
        std::memcpy(&v, rt.mem.host(a), 4);
        return v;
    }
    std::uint8_t MemoryRead8(Dynarmic::A32::VAddr a) override { return rd<uint8_t>(a); }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr a) override { return rd<uint16_t>(a); }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr a) override { return rd<uint32_t>(a); }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr a) override { return rd<uint64_t>(a); }
    void MemoryWrite8(Dynarmic::A32::VAddr a, std::uint8_t v) override { wr(a, v); }
    void MemoryWrite16(Dynarmic::A32::VAddr a, std::uint16_t v) override { wr(a, v); }
    void MemoryWrite32(Dynarmic::A32::VAddr a, std::uint32_t v) override { wr(a, v); }
    void MemoryWrite64(Dynarmic::A32::VAddr a, std::uint64_t v) override { wr(a, v); }
    bool MemoryWriteExclusive8(Dynarmic::A32::VAddr a, std::uint8_t v, std::uint8_t e) override { return swap(a, v, e); }
    bool MemoryWriteExclusive16(Dynarmic::A32::VAddr a, std::uint16_t v, std::uint16_t e) override { return swap(a, v, e); }
    bool MemoryWriteExclusive32(Dynarmic::A32::VAddr a, std::uint32_t v, std::uint32_t e) override { return swap(a, v, e); }
    bool MemoryWriteExclusive64(Dynarmic::A32::VAddr a, std::uint64_t v, std::uint64_t e) override { return swap(a, v, e); }

    void InterpreterFallback(Dynarmic::A32::VAddr pc, size_t) override {
        rt.stop(StopReason::CpuException, "unsupported instruction at 0x" + hex(pc));
        jit->HaltExecution();
    }
    void CallSVC(std::uint32_t swi) override { rt.dispatch(cpu, swi); }
    void ExceptionRaised(Dynarmic::A32::VAddr pc, Dynarmic::A32::Exception e) override {
        rt.stop(StopReason::CpuException,
                "CPU exception " + std::to_string(static_cast<int>(e)) + " at 0x" + hex(pc) + " (called from 0x" + hex(jit->Regs()[14]) + ")");
        jit->HaltExecution();
    }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1ull << 40; }
};

Cpu::Cpu(Runtime &r, gaddr stack_top) : rt(r), impl_(std::make_unique<Impl>(*this)), stack_top_(stack_top) {
    errno_addr = rt.malloc(4);
    rt.add_cpu(this);
}

Cpu::~Cpu() { rt.remove_cpu(this); }

void Cpu::interrupt() {
    impl_->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    if (Cpu *c = child_ptr_.load()) c->interrupt();
}
void Cpu::unwind_thread() {
    unwinding = true;
    halt();
}
void Cpu::invalidate(gaddr start, uint32_t size) { impl_->jit->InvalidateCacheRange(start, size); }
uint32_t Cpu::cpsr() const { return impl_->jit->Cpsr(); }
void Cpu::set_cpsr(uint32_t v) { impl_->jit->SetCpsr(v); }

Cpu *Cpu::current() { return t_current; }
void Cpu::halt() { impl_->jit->HaltExecution(); }

uint32_t &Cpu::reg(int i) { return impl_->jit->Regs()[i]; }
uint32_t Cpu::sp() { return reg(13); }
uint32_t &Cpu::ext(int i) { return impl_->jit->ExtRegs()[i]; }

uint32_t Cpu::arg(int i) {
    if (i < 4) return reg(i);
    return rt.mem.read32(sp() + 4 * (i - 4));
}
uint64_t Cpu::arg64(int r) {
    uint32_t lo, hi;
    if (r < 4) {
        lo = reg(r);
        hi = r + 1 < 4 ? reg(r + 1) : rt.mem.read32(sp());
    } else {
        lo = arg(r);
        hi = arg(r + 1);
    }
    return lo | (static_cast<uint64_t>(hi) << 32);
}
float Cpu::argf(int i) {
    uint32_t v = arg(i);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
double Cpu::argd(int r) {
    uint64_t v = arg64(r);
    double d;
    std::memcpy(&d, &v, 8);
    return d;
}
void Cpu::ret(uint32_t v) { reg(0) = v; }
void Cpu::ret64(uint64_t v) {
    reg(0) = static_cast<uint32_t>(v);
    reg(1) = static_cast<uint32_t>(v >> 32);
}
void Cpu::retf(float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    reg(0) = u;
}
void Cpu::retd(double v) {
    uint64_t u;
    std::memcpy(&u, &v, 8);
    ret64(u);
}

void Cpu::set_errno(int e) { rt.mem.write32(errno_addr, static_cast<uint32_t>(e)); }

void Cpu::set_return(gaddr pc, gaddr sp, const uint32_t callee_saved[8]) {
    for (int i = 0; i < 8; i++) reg(4 + i) = callee_saved[i];
    reg(13) = sp;
    reg(14) = pc;  // the thunk's "bx lr" jumps here
}

uint64_t Cpu::call(gaddr fn, const std::vector<uint32_t> &args) {
    if (running_) {
        // Host code (e.g. qsort, pthread_once) calling back into the game:
        // use a child CPU whose stack starts below our current stack pointer.
        // The game's garbage collector looks for pointers on the stack, so the registers go there too.
        gaddr below = (sp() - 256) & ~7u;
        for (int i = 0; i < 15; i++) rt.mem.write32(below + 64 + 4 * i, reg(i));
        return call_at(below, fn, args);
    }
    auto &jit = *impl_->jit;
    std::array<uint32_t, 16> saved = jit.Regs();
    uint32_t saved_cpsr = jit.Cpsr();

    auto &r = jit.Regs();
    uint32_t sp = stack_top_;
    size_t nstack = args.size() > 4 ? args.size() - 4 : 0;
    sp -= static_cast<uint32_t>(nstack * 4);
    sp &= ~7u;
    for (size_t i = 0; i < args.size(); i++) {
        if (i < 4) r[i] = args[i];
        else rt.mem.write32(sp + static_cast<uint32_t>(4 * (i - 4)), args[i]);
    }
    r[13] = sp;
    r[14] = rt.return_sentinel();
    r[15] = fn & ~1u;
    jit.SetCpsr(0x10 | ((fn & 1) ? 0x20 : 0));  // user mode, Thumb bit from address
    jit.SetFpscr(0);

    Cpu *prev = t_current;
    t_current = this;
    running_ = true;
    while (rt.stop_reason == StopReason::None && !unwinding) {
        Dynarmic::HaltReason why = jit.Run();
        if (returned || unwinding) break;
        running_ = false;  // the CPU is stopped between two instructions: it can run a handler itself
        if (rt.on_fault && Dynarmic::Has(why, Dynarmic::HaltReason::MemoryAbort)) rt.on_fault(*this, impl_->fault_addr);
        if (rt.on_interrupt) rt.on_interrupt(*this);
        running_ = true;
    }
    returned = false;
    running_ = false;
    t_current = prev;

    uint64_t result = r[0] | (static_cast<uint64_t>(r[1]) << 32);
    jit.Regs() = saved;
    jit.SetCpsr(saved_cpsr);
    return result;
}

uint64_t Cpu::call_at(gaddr stack_top, gaddr fn, const std::vector<uint32_t> &args) {
    if (running_) {
        if (!child_) {
            child_ = std::make_unique<Cpu>(rt, 0);
            child_ptr_ = child_.get();
        }
        child_->tls = tls;
        child_->errno_addr = errno_addr;
        uint64_t r = child_->call_at(stack_top, fn, args);
        if (child_->unwinding) unwind_thread();
        return r;
    }
    gaddr keep = stack_top_;
    stack_top_ = stack_top;
    uint64_t r = call(fn, args);
    stack_top_ = keep;
    return r;
}

}  // namespace po
