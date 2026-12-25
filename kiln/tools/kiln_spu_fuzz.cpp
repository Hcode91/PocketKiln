// PocketKiln - kiln-spu-fuzz [rounds]: checks recompiled SPU code against the interpreter. Each round makes a run of
// random SPU instructions (every kind the recompiler translates, apart from branches), recompiles it to C, builds that
// with the system's C compiler, and runs it and the interpreter from the same random registers and local store; they
// must end the same. Desktop only (needs cc and dlopen).
// SPDX-License-Identifier: MIT
#include "kiln/recomp_spu.h"
#include "../runtimeppc/spu_core.h"

#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <unistd.h>

using namespace ps3;

// the game library symbols the runtime refers to
extern "C" const PpuTableEntry ppu_table[] = {{0, nullptr}};
extern "C" const unsigned ppu_table_n = 0;

namespace {

std::mt19937 rng(1);
uint32_t rnd() { return rng(); }

// a random instruction of a kind the recompiler translates (no branches, channels or stops)
uint32_t random_insn() {
    static const uint32_t rrr[] = {0x8, 0xB, 0xC, 0xD, 0xE, 0xF};
    static const uint32_t ri10[] = {0x34, 0x24, 0x1C, 0x1D, 0x0C, 0x0D, 0x14, 0x15, 0x16, 0x04, 0x05, 0x06, 0x44, 0x45, 0x46,
                                    0x74, 0x75, 0x7C, 0x7D, 0x7E, 0x4C, 0x4D, 0x4E, 0x5C, 0x5D, 0x5E};
    static const uint32_t ri16[] = {0x081, 0x083, 0x082, 0x0C1, 0x065, 0x061, 0x067, 0x041, 0x047};
    static const uint32_t rr[] = {
        0x0C0, 0x0C8, 0x040, 0x048, 0x0C2, 0x042, 0x340, 0x341, 0x342, 0x343, 0x3C4, 0x3CC, 0x3C5, 0x3C6, 0x3CE, 0x3C7, 0x346, 0x34E,
        0x0C1, 0x2C1, 0x041, 0x2C9, 0x241, 0x0C9, 0x049, 0x249, 0x0D3, 0x053, 0x253, 0x3C0, 0x3C8, 0x3D0, 0x240, 0x248, 0x250,
        0x2C0, 0x2C8, 0x2D0, 0x05B, 0x05F, 0x058, 0x05C, 0x059, 0x05D, 0x05A, 0x05E, 0x2C4, 0x2C5, 0x2C6, 0x3C2, 0x2C2, 0x3CA,
        0x2CA, 0x3D4, 0x2CC, 0x2CD, 0x2CE, 0x35C, 0x35D, 0x35E, 0x35F, 0x1F0, 0x2A5, 0x2B4, 0x2B6, 0x2AE, 0x2A6, 0x1B0, 0x1B1,
        0x1B2, 0x1B4, 0x1B5, 0x1B6, 0x1B8, 0x1B9, 0x3B8, 0x3B9, 0x07B, 0x07F, 0x078, 0x07C, 0x079, 0x07D, 0x07A, 0x07E, 0x1C4,
        0x144, 0x1F4, 0x1F5, 0x1F6, 0x1F7, 0x1D4, 0x1D5, 0x1D6, 0x1D7, 0x1DB, 0x1FB, 0x1DF, 0x1FF, 0x1CF, 0x1D8, 0x1F8, 0x1DC,
        0x1FC, 0x1CC, 0x1D9, 0x1F9, 0x1DD, 0x1FD, 0x1CD, 0x398, 0x001, 0x201};
    uint32_t r = rnd() & 0x1FFFFF;   // random register / immediate fields
    switch (rnd() % 6) {
    case 0: return rrr[rnd() % 6] << 28 | (rnd() & 0x0FFFFFFF);
    case 1: return 0x21u << 25 | (rnd() & 0x1FFFFFF);   // ila
    case 2: return ri10[rnd() % (sizeof ri10 / 4)] << 24 | (rnd() & 0xFFFFFF);
    case 3: return ri16[rnd() % (sizeof ri16 / 4)] << 23 | (rnd() & 0x7FFFFF);
    case 4: {   // conversions, by the scales that mean something (2^0 to 2^127)
        uint32_t op = rnd() % 4, i8 = op < 2 ? 46 + rnd() % 128 : 29 + rnd() % 127;
        return (0x1D8u + op) << 22 | i8 << 14 | (rnd() & 0x3FFF);
    }
    default: {
        uint32_t op = rr[rnd() % (sizeof rr / 4)];
        // (double precision only now and then, and on its own: which NaN comes out depends on the host compiler, and
        // what's then worked out from its bits differs without anything being wrong)
        static const bool dbl = getenv("KILN_FUZZ_DOUBLES") != nullptr;
        if (!dbl && ((op >= 0x2CC && op <= 0x2CE) || (op >= 0x35C && op <= 0x35F) || op == 0x3B8 || op == 0x3B9)) op = 0x2C4;
        return op << 21 | r;
    }
    }
}

bool same(const SpuCore& a, const SpuCore& b, std::string& what) {
    // a lane that's a NaN both ways counts as the same: which NaN comes out of an operation on two NaNs depends on how
    // the host compiler ordered the operands (the SPU itself has no NaNs in single precision)
    auto nan = [](uint32_t v) { return (v & 0x7F800000u) == 0x7F800000u && (v & 0x7FFFFF); };
    for (int i = 0; i < 128; ++i)
        if (memcmp(&a.r[i], &b.r[i], 16)) {
            bool ok = true;
            for (int k = 0; k < 4; ++k) ok &= a.r[i].u32[k] == b.r[i].u32[k] || (nan(a.r[i].u32[k]) && nan(b.r[i].u32[k]));
            if (ok) continue;
            char buf[160];
            snprintf(buf, sizeof buf, "r%d: %08X %08X %08X %08X vs %08X %08X %08X %08X", i, VW(a.r[i], 0), VW(a.r[i], 1), VW(a.r[i], 2),
                     VW(a.r[i], 3), VW(b.r[i], 0), VW(b.r[i], 1), VW(b.r[i], 2), VW(b.r[i], 3));
            what = buf;
            return false;
        }
    for (uint32_t k = 0; k < LS_SIZE; k += 4) {
        uint32_t x = a.ls32(k), y = b.ls32(k);
        if (x != y && !(nan(x) && nan(y))) {
            char buf[80];
            snprintf(buf, sizeof buf, "local store %05X: %08X vs %08X", k, x, y);
            what = buf;
            return false;
        }
    }
    if (a.pc != b.pc) { what = "pc"; return false; }
    return true;
}

static int serial = 0;

// runs the code both ways from the same random state (seed); "" when they agree
std::string trial(const std::vector<uint32_t>& body, uint32_t seed, const std::string& dir, int id) {
    const uint32_t LO = 0x20000;   // code at 0x20000; random data everywhere else
    std::vector<uint32_t> words = body;
    words.push_back(0x00000000);   // stop
    std::vector<uint8_t> code;
    for (uint32_t w : words) { code.push_back(w >> 24); code.push_back(w >> 16); code.push_back(w >> 8); code.push_back(w); }
    std::string cpath = dir + "/s.c", so = dir + "/s" + std::to_string(id) + "_" + std::to_string(serial++) + ".so";
    std::ofstream(cpath) << kiln::recomp_spu_section(LO, code, 0);
    std::string cmd = std::string("clang -O2 -mssse3 -w -shared -fPIC -I") + KILN_RUNTIMEPPC_DIR + " " + cpath + " -o " + so;
    if (system(cmd.c_str())) return "the C didn't build";
    void* h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    auto fn = h ? (void (*)(SpuState*))dlsym(h, "spu_s0") : nullptr;
    unlink(so.c_str());
    if (!fn) return std::string("dlopen: ") + dlerror();

    std::mt19937 data(seed);
    auto ref = std::make_unique<SpuCore>(), rec = std::make_unique<SpuCore>();   // no sections: both interpret
    // no NaNs or infinities in the data: the SPU has none in single precision, and host NaN payloads depend on the compiler
    auto finite = [](uint32_t v) { return (v & 0x7F800000u) == 0x7F800000u ? v ^ 0x00800000u : v; };
    for (uint32_t i = 0; i < LS_SIZE; i += 4) ref->ls32w(i, finite(data()));
    for (int i = 0; i < 128; ++i) for (int k = 0; k < 4; ++k) {
        uint32_t v = data();
        if (data() % 4 == 0) v &= 0x3FFF0;   // some small values (addresses, shift counts)
        if (data() % 8 == 0) v = 0x3F800000 + (data() & 0x7FFFFF) - (data() % 2 ? 0x1000000 : 0);   // some ordinary floats
        ref->r[i].u32[k] = finite(v);
    }
    memcpy(ref->ls + LO, code.data(), code.size());
    memcpy(rec->r, ref->r, sizeof ref->r);
    memcpy(rec->ls, ref->ls, LS_SIZE);
    ref->pc = rec->pc = LO;
    ref->on_stop = [](SpuCore&, uint32_t) { return false; };
    rec->on_stop = [](SpuCore&, uint32_t) { return false; };
    ref->run(0);
    // recompiled code runs until the stop (or a store into its own code), then the interpreter does one step
    uint32_t guard = 0;
    while (!rec->stopped && guard++ < 100000) {
        if (rec->pc >= LO && rec->pc < LO + code.size() && !memcmp(rec->ls + LO, code.data(), code.size())) {
            rec->budget = 1000;
            rec->code_written = 0;
            { SpuFpMode fp; fn(rec.get()); }
        }
        rec->run(1);
    }
    dlclose(h);
    std::string what;
    return same(*ref, *rec, what) ? "" : what;
}

}  // namespace

int main(int argc, char** argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 20;
    std::string dir = "/tmp/kiln-spu-fuzz";
    if (system(("mkdir -p " + dir).c_str())) return 1;
    int failures = 0;
    int from = argc > 2 ? atoi(argv[2]) : 0;   // (rounds before this one are only counted through)
    for (int round = 0; round < rounds && failures < 5; ++round) {
        std::vector<uint32_t> body;
        for (int i = 0; i < 256; ++i) body.push_back(random_insn());
        uint32_t seed = rnd();
        if (round < from) continue;
        std::string bad = trial(body, seed, dir, round);
        if (bad.empty()) continue;
        ++failures;
        std::fprintf(stderr, "round %d: %s\n", round, bad.c_str());
        if (getenv("KILN_FUZZ_BODY")) for (size_t k = 0; k < body.size(); ++k) std::fprintf(stderr, "  %zu %08X\n", k, body[k]);
        if (getenv("KILN_FUZZ_ALL"))   // the first length of it that differs (what differed can be written over again later)
            for (size_t k = 1; k <= body.size(); ++k) {
                std::string r = trial(std::vector<uint32_t>(body.begin(), body.begin() + k), seed, dir, round);
                if (r.empty()) continue;
                std::fprintf(stderr, "  first at %zu (%08X): %s\n", k - 1, body[k - 1], r.c_str());
                break;
            }
        // the shortest run that still differs: its last instruction is the one
        size_t lo = 1, hi = body.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (trial(std::vector<uint32_t>(body.begin(), body.begin() + mid), seed, dir, round).empty()) lo = mid + 1; else hi = mid;
        }
        std::vector<uint32_t> part(body.begin(), body.begin() + lo);
        std::fprintf(stderr, "round %d: instruction %zu (%08X) differs: %s\n", round, lo - 1, body[lo - 1], trial(part, seed, dir, round).c_str());
        if (getenv("KILN_FUZZ_MIN")) {   // drop instructions while it still differs: the few that make it
            std::vector<uint32_t> cur = part;
            for (size_t k = 0; k < cur.size();) {
                std::vector<uint32_t> t = cur;
                t.erase(t.begin() + k);
                if (!trial(t, seed, dir, round).empty()) cur = t; else ++k;
            }
            for (uint32_t w : cur) std::fprintf(stderr, "  needed: %08X\n", w);
            std::fprintf(stderr, "  -> %s\n", trial(cur, seed, dir, round).c_str());
        }
        if (getenv("KILN_FUZZ_ONE")) {   // each instruction of the failing run on its own (same starting state): which one
            for (size_t k = 0; k < lo; ++k) {
                std::string r = trial({body[k]}, seed, dir, round);
                if (!r.empty()) std::fprintf(stderr, "  alone: %zu (%08X): %s\n", k, body[k], r.c_str());
            }
        }
    }
    std::printf("%d rounds, %d failures\n", rounds, failures);
    return failures ? 1 : 0;
}
