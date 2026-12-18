// PocketKiln - differential tester for the x86-64 recompiler (runs on an x86-64 Linux host).
// Usage: kiln-fuzz64 <game.exe> [samples per form] [rounds] [filter mnemonic]
// (a PS5 module, eboot.bin or .prx, is taken too: it's read with Pe64Image::load_ps5)
//
// Takes the kinds of instruction the game actually uses (mnemonic + operand forms), runs each one on the
// real CPU and as recompiled C from the same random registers, flags, xmm registers and memory, and
// reports every difference. Memory operands point into a scratch buffer; RIP-relative and segment
// operands, control flow and instructions handed to runtime helpers aren't tested here.
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"
#include "kiln/recomp64.h"

#include <Zydis/Zydis.h>

#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

extern "C" void k64n_run(void* state, void* code);
extern "C" void k64n_back();

namespace {

struct State {
    uint64_t r[16];
    uint64_t flags;
    uint8_t x[16][16];
    uint32_t mxcsr;
    uint32_t pad;
    uint8_t xh[16][16];   // bits 128-255 of the ymm registers
};
static_assert(offsetof(State, flags) == 128 && offsetof(State, x) == 136 && offsetof(State, mxcsr) == 392 && offsetof(State, xh) == 400, "layout");

// the K64 layout as the generated C sees it (must match k64_rt.h)
struct K64 {
    uint64_t r[16];
    uint64_t gs_base, fs_base;
    uint32_t df, mxcsr;
    uint8_t x[16][16];
    double st[8];
    uint32_t top, ftag;
    uint16_t fcw, fsw;
    uint64_t lfa, lfb, lfr, lfx;
    int32_t lfk;
    uint32_t thread_id;
    void* host;
    uint8_t xh[16][16];
};

constexpr uint64_t SCRATCH = 0x7e0000000000ull;
constexpr size_t SCRATCH_SIZE = 4 << 20;
constexpr uint64_t BASEPTR = SCRATCH + (2 << 20);      // base registers point here (+/- displacement stays inside)
constexpr uint64_t STACKPTR = SCRATCH + (3 << 20);

sigjmp_buf g_jmp;
volatile int g_faulted;
void on_signal(int) { g_faulted = 1; siglongjmp(g_jmp, 1); }

struct Case {
    std::string key, text;
    std::vector<uint8_t> bytes;
    uint64_t va;
    uint16_t undefined_flags;
    std::set<int> base_regs, index_regs;    // registers used to address memory
    bool reads_rsp;
};

int gpr_index(ZydisRegister r) {
    if (r == ZYDIS_REGISTER_NONE) return -1;
    ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
    if (big >= ZYDIS_REGISTER_RAX && big <= ZYDIS_REGISTER_R15) return big - ZYDIS_REGISTER_RAX;
    return -1;
}

} // namespace

// runtime entry points the generated code may reference (tests that need them are skipped)
extern "C" {
void k64_fault(void*, uint64_t, const char*) { g_faulted = 2; siglongjmp(g_jmp, 1); }
void k64_unimpl(void*, uint64_t, const char*) { g_faulted = 3; siglongjmp(g_jmp, 1); }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <game.exe> [samples per form] [rounds] [mnemonic]\n", argv[0]); return 2; }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int per_form = argc > 2 ? std::atoi(argv[2]) : 3;
    int rounds = argc > 3 ? std::atoi(argv[3]) : 40;
    std::string only = argc > 4 ? argv[4] : "";
    kiln::Pe64Image pe;
    std::string in = argv[1];
    auto ends = [&](const char* x) { size_t n = std::strlen(x); return in.size() >= n && in.compare(in.size() - n, n, x) == 0; };
    bool ps5 = ends(".bin") || ends(".prx") || ends(".sprx") || ends(".elf");
    if (!(ps5 ? pe.load_ps5(in, 0x800000000ull) : pe.load(in))) { std::fprintf(stderr, "error: %s\n", pe.error().c_str()); return 1; }

    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    ZydisFormatter fmtr;
    ZydisFormatterInit(&fmtr, ZYDIS_FORMATTER_STYLE_INTEL);

    // collect instruction forms
    std::map<std::string, std::vector<Case>> forms;
    for (const auto& f : pe.functions()) {
        for (uint32_t r = f.begin; r < f.end;) {
            ZydisDecodedInstruction in;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            if (ZYAN_FAILED(ZydisDecoderDecodeFull(&dec, pe.mapped() + r, f.end - r, &in, ops))) { r++; continue; }
            uint64_t va = pe.image_base() + r;
            r += in.length;
            bool skip = false;
            Case c;
            c.reads_rsp = false;
            std::string key = ZydisMnemonicGetString(in.mnemonic);
            // popf can set the trap flag from random stack data; privileged and I/O instructions fault anyway
            if (in.mnemonic == ZYDIS_MNEMONIC_RSQRTSS || in.mnemonic == ZYDIS_MNEMONIC_RSQRTPS || in.mnemonic == ZYDIS_MNEMONIC_RCPSS ||
                in.mnemonic == ZYDIS_MNEMONIC_RCPPS || in.mnemonic == ZYDIS_MNEMONIC_VRSQRTSS || in.mnemonic == ZYDIS_MNEMONIC_VRSQRTPS ||
                in.mnemonic == ZYDIS_MNEMONIC_VRCPSS || in.mnemonic == ZYDIS_MNEMONIC_VRCPPS ||
                (!ps5 && (in.meta.isa_ext == ZYDIS_ISA_EXT_AVX || in.meta.isa_ext == ZYDIS_ISA_EXT_AVX2)) ||
                in.mnemonic == ZYDIS_MNEMONIC_PCMPISTRI || in.mnemonic == ZYDIS_MNEMONIC_PCMPISTRM || in.mnemonic == ZYDIS_MNEMONIC_FEMMS ||
                in.mnemonic == ZYDIS_MNEMONIC_VPCMPISTRI || in.mnemonic == ZYDIS_MNEMONIC_VPCMPISTRM)
                continue;   // approximations, and extensions the CPU we report doesn't have (a PS5 module: AVX/AVX2 are tested)
            if (in.mnemonic == ZYDIS_MNEMONIC_XGETBV || in.mnemonic == ZYDIS_MNEMONIC_LDMXCSR || in.mnemonic == ZYDIS_MNEMONIC_VLDMXCSR)
                continue;   // deliberate differences: no AVX state reported; random MXCSR values fault
            if (in.mnemonic == ZYDIS_MNEMONIC_MOV && (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(ops[0].reg.value) == ZYDIS_REGCLASS_SEGMENT ||
                ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(ops[1].reg.value) == ZYDIS_REGCLASS_SEGMENT))
                continue;   // segment registers hold Windows values, not the test host's
            if (in.mnemonic == ZYDIS_MNEMONIC_POPFQ || in.mnemonic == ZYDIS_MNEMONIC_POPF || in.meta.category == ZYDIS_CATEGORY_IO ||
                in.meta.category == ZYDIS_CATEGORY_IOSTRINGOP || in.meta.category == ZYDIS_CATEGORY_SYSTEM ||
                in.meta.category == ZYDIS_CATEGORY_INTERRUPT)
                continue;
            if (!only.empty() && key != only) continue;
            for (int k = 0; k < in.operand_count; ++k) {
                const auto& o = ops[k];
                if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    if (o.mem.base == ZYDIS_REGISTER_RIP || o.mem.segment == ZYDIS_REGISTER_GS || o.mem.segment == ZYDIS_REGISTER_FS) skip = true;
                    int b = gpr_index(o.mem.base), x = gpr_index(o.mem.index);
                    if (b >= 0) c.base_regs.insert(b);
                    if (x >= 0) c.index_regs.insert(x);
                    if (b == 4 || x == 4) c.reads_rsp = true;
                    if (std::llabs((long long)o.mem.disp.value) > (1 << 19)) skip = true;
                }
                if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.reg.value == ZYDIS_REGISTER_RSP || o.reg.value == ZYDIS_REGISTER_ESP)) c.reads_rsp = true;
            }
            if (skip) continue;
            for (int k = 0; k < in.operand_count_visible; ++k) {
                const auto& o = ops[k];
                char t = o.type == ZYDIS_OPERAND_TYPE_REGISTER ? 'r' : o.type == ZYDIS_OPERAND_TYPE_MEMORY ? 'm' : o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? 'i' : '?';
                key += " ";
                key += t;
                key += std::to_string(o.size);
                if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    ZydisRegisterClass cl = ZydisRegisterGetClass(o.reg.value);
                    if (cl == ZYDIS_REGCLASS_XMM) key += "x";
                    if (o.reg.value >= ZYDIS_REGISTER_AH && o.reg.value <= ZYDIS_REGISTER_BH) key += "h";
                }
            }
            if (in.attributes & ZYDIS_ATTRIB_HAS_LOCK) key += " lock";
            if (in.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) key += " rep";
            if (in.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX) key += " vex";
            auto& v = forms[key];
            if ((int)v.size() >= per_form) continue;
            c.key = key;
            c.bytes.assign(pe.mapped() + (va - pe.image_base()), pe.mapped() + (va - pe.image_base()) + in.length);
            c.va = va;
            c.undefined_flags = in.cpu_flags ? (uint16_t)in.cpu_flags->undefined : 0;
            char buf[256];
            ZydisFormatterFormatInstruction(&fmtr, &in, ops, in.operand_count_visible, buf, sizeof buf, va, nullptr);
            c.text = buf;
            v.push_back(c);
        }
    }

    // generate and compile the C side
    std::vector<Case*> cases;
    std::string src = "#include \"k64_rt.h\"\n";
    for (auto& [k, v] : forms)
        for (auto& c : v) {
            std::string fn = "t_" + std::to_string(cases.size());
            std::string body = kiln::recompile64_insn(c.bytes.data(), c.bytes.size(), c.va, fn);
            if (body.empty()) continue;
            // only self-contained translations: no runtime helpers other than faults
            bool helper = false;
            for (const char* h : {"k64_x87(", "k64_cpuid(", "k64_rdtsc(", "k64_call(", "k64_jump(", "k64_import("})
                if (body.find(h) != std::string::npos) helper = true;
            if (helper) continue;
            src += body;
            cases.push_back(&c);
        }
    src += "uint64_t k64_test_eflags(int fk,uint64_t a,uint64_t b,uint64_t r,uint64_t x){return k64eflags(fk,a,b,r,x);}\n";
    src += "typedef void (*TF)(K64*);\nTF tests[] = {";
    for (size_t k = 0; k < cases.size(); ++k) src += "t_" + std::to_string(k) + ",";
    src += "};\n";
    std::string dir = "/tmp/kiln-fuzz64";
    if (std::system(("mkdir -p " + dir).c_str()) != 0) return 1;
    FILE* o = std::fopen((dir + "/tests.c").c_str(), "wb");
    std::fwrite(src.data(), 1, src.size(), o);
    std::fclose(o);
    const char* inc = std::getenv("K64_INCLUDE");
    std::string cmd = "clang -O1 -w -shared -fPIC -I" + std::string(inc ? inc : ".") + " " + dir + "/tests.c -o " + dir + "/tests.so -latomic";
    if (std::system(cmd.c_str()) != 0) { std::fprintf(stderr, "compile failed: %s\n", cmd.c_str()); return 1; }
    void* so = dlopen((dir + "/tests.so").c_str(), RTLD_NOW);
    if (!so) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    auto tests = (void (**)(K64*))dlsym(so, "tests");
    auto test_eflags = (uint64_t(*)(int, uint64_t, uint64_t, uint64_t, uint64_t))dlsym(so, "k64_test_eflags");

    // scratch memory and an executable buffer
    uint8_t* mem = (uint8_t*)mmap((void*)SCRATCH, SCRATCH_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem != (uint8_t*)SCRATCH) { std::perror("mmap scratch"); return 1; }
    uint8_t* code = (uint8_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    std::vector<uint8_t> mem_init(SCRATCH_SIZE), mem_native(SCRATCH_SIZE);
    stack_t ss;
    ss.ss_sp = std::malloc(1 << 16);
    ss.ss_size = 1 << 16;
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGTRAP, &sa, nullptr);

    std::mt19937_64 rng(1234);
    auto rand_reg = [&]() -> uint64_t {
        switch (rng() % 6) {
        case 0: return rng() & 0xFF;
        case 1: return rng() & 0xFFFFFFFF;
        case 2: return (uint64_t)(int64_t)(int32_t)rng();
        case 3: return rng() % 5;
        default: return rng();
        }
    };
    auto rand_xmm = [&](uint8_t* x) {
        int kind = rng() % 4;
        for (int k = 0; k < 4; ++k) {
            uint32_t v;
            if (kind == 0) { float f = (float)((int64_t)(rng() % 2000000) - 1000000) / 997.0f; std::memcpy(&v, &f, 4); }
            else v = (uint32_t)rng();
            std::memcpy(x + 4 * k, &v, 4);
        }
        if (kind == 1) { double d[2] = {(double)((int64_t)(rng() % 2000000) - 1000000) / 37.0, (double)((int64_t)(rng() % 20000)) / 3.0}; std::memcpy(x, d, 16); }
    };
    const uint64_t FLAGMASK = 0x8D5;
    int failures = 0, tested = 0, faults_both = 0;
    std::map<std::string, int> fail_by_key;
    for (size_t t = 0; t < cases.size(); ++t) {
        Case& c = *cases[t];
        // code buffer: instruction, then jmp [rip+0] to k64n_back
        std::memcpy(code, c.bytes.data(), c.bytes.size());
        uint8_t* p = code + c.bytes.size();
        p[0] = 0xFF; p[1] = 0x25; std::memset(p + 2, 0, 4);
        uint64_t back = (uint64_t)&k64n_back;
        std::memcpy(p + 6, &back, 8);
        for (int round = 0; round < rounds; ++round) {
            State s {};
            for (int k = 0; k < 16; ++k) s.r[k] = rand_reg();
            for (int k : c.index_regs) s.r[k] = rng() % 64;
            for (int k : c.base_regs) s.r[k] = BASEPTR + (rng() % 4096) * 16;   // 16-aligned, as the game's own pointers are for aligned SSE
            s.r[4] = STACKPTR - (rng() % 256) * 16;
            s.flags = 0x202 | (rng() & FLAGMASK);
            for (int k = 0; k < 16; ++k) rand_xmm(s.x[k]);
            for (int k = 0; k < 16; ++k) rand_xmm(s.xh[k]);
            s.mxcsr = 0x1F80;
            for (size_t k = 0; k < SCRATCH_SIZE; k += 8) { uint64_t v = rng(); std::memcpy(&mem_init[k], &v, 8); }

            // native
            std::memcpy(mem, mem_init.data(), SCRATCH_SIZE);
            State n = s;
            g_faulted = 0;
            if (sigsetjmp(g_jmp, 1) == 0) k64n_run(&n, code);
            int nf = g_faulted;
            std::memcpy(mem_native.data(), mem, SCRATCH_SIZE);

            // recompiled
            std::memcpy(mem, mem_init.data(), SCRATCH_SIZE);
            K64 k {};
            std::memcpy(k.r, s.r, sizeof k.r);
            std::memcpy(k.x, s.x, sizeof k.x);
            std::memcpy(k.xh, s.xh, sizeof k.xh);
            k.mxcsr = 0x1F80;
            k.df = 0;
            k.lfk = 8 * 4 + 3;   // KF64(K64F_EAGER, 3)
            k.lfx = s.flags & FLAGMASK;
            g_faulted = 0;
            if (sigsetjmp(g_jmp, 1) == 0) tests[t](&k);
            int kf = g_faulted;
            tested++;
            if (nf || kf) {
                if (nf && kf) { faults_both++; continue; }
                if (fail_by_key[c.key]++ < 2)
                    std::printf("FAULT %s  [%s]  native=%d recompiled=%d\n", c.text.c_str(), c.key.c_str(), nf, kf);
                failures++;
                break;
            }
            // flags from the lazy state, computed the same way the generated code would
            uint64_t kflags = test_eflags(k.lfk, k.lfa, k.lfb, k.lfr, k.lfx);
            uint64_t cmp_mask = FLAGMASK & ~(uint64_t)c.undefined_flags;
            std::string diff;
            for (int r = 0; r < 16; ++r)
                if (n.r[r] != k.r[r]) diff += "r" + std::to_string(r) + " ";
            if ((n.flags & cmp_mask) != (kflags & cmp_mask)) {
                char b[64];
                std::snprintf(b, sizeof b, "flags(%03llx vs %03llx) ", (unsigned long long)(n.flags & cmp_mask), (unsigned long long)(kflags & cmp_mask));
                diff += b;
            }
            for (int x = 0; x < 16; ++x)
                if (std::memcmp(n.x[x], k.x[x], 16) != 0) diff += "xmm" + std::to_string(x) + " ";
            for (int x = 0; x < 16; ++x)
                if (std::memcmp(n.xh[x], k.xh[x], 16) != 0) diff += "ymm" + std::to_string(x) + "-high ";
            if (std::memcmp(mem_native.data(), mem, SCRATCH_SIZE) != 0) diff += "memory ";
            if (!diff.empty()) {
                if (fail_by_key[c.key]++ < 2) {
                    std::printf("DIFF %s  [%s]: %s\n", c.text.c_str(), c.key.c_str(), diff.c_str());
                    for (int r = 0; r < 16; ++r)
                        if (n.r[r] != k.r[r]) std::printf("   r%d in %016llx native %016llx recompiled %016llx\n", r, (unsigned long long)s.r[r], (unsigned long long)n.r[r], (unsigned long long)k.r[r]);
                }
                failures++;
                break;
            }
        }
    }
    std::printf("%zu forms, %zu cases tested x %d rounds (%d runs, %d faulted on both): %d failing cases in %zu forms\n", forms.size(), cases.size(),
                rounds, tested, faults_both, failures, fail_by_key.size());
    return failures ? 1 : 0;
}
