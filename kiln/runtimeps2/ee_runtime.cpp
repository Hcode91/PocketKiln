// PocketKiln PS2 runtime - memory, the code table, and the services recompiled code calls.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <mutex>

uint8_t* EE_RAM;
uint8_t* EE_SPR;
VuRegs* EE_VU0;

namespace ps2 {

int g_trace = 0;
int g_eie = 1;
static std::mutex g_log_mu;

void log(const char* f, ...) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    va_list ap;
    va_start(ap, f);
    std::fputs("[ps2] ", stderr);
    std::vfprintf(stderr, f, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

void fatal(const char* f, ...) {
    {
        std::lock_guard<std::mutex> lk(g_log_mu);
        va_list ap;
        va_start(ap, f);
        std::fputs("[ps2] FATAL: ", stderr);
        std::vfprintf(stderr, f, ap);
        std::fputc('\n', stderr);
        va_end(ap);
    }
    std::fflush(stderr);
    std::abort();
}

std::string cstr(uint32_t a, size_t max) {
    std::string s;
    for (size_t i = 0; i < max; ++i) {
        uint8_t ch = LB(a + (uint32_t)i);
        if (!ch) break;
        s += (char)ch;
    }
    return s;
}

// ---- the table ----
static std::vector<std::pair<const EeTableEntry*, unsigned>> g_tables;
static std::vector<const EeOverlay*> g_overlays;

void register_table(const EeTableEntry* t, unsigned n) { g_tables.push_back({t, n}); }
void register_overlay(const EeOverlay* o) { g_overlays.push_back(o); }

static EeFunc find_in(const EeTableEntry* t, unsigned n, uint32_t addr) {
    const EeTableEntry* e = std::lower_bound(t, t + n, addr, [](const EeTableEntry& x, uint32_t a) { return x.addr < a; });
    return e != t + n && e->addr == addr ? e->fn : nullptr;
}

// an overlay is where its header (the start of its file, as loaded) is
static bool overlay_at(const EeOverlay* o, uint32_t base) {
    if (base + o->size > 0x02000000u) return false;
    // the loader rebases the header's own pointers (words 1, 3, 5, 6, 7) once it has run: either form matches
    for (size_t i = 0; i < sizeof o->head / sizeof o->head[0]; ++i) {
        uint32_t want = o->head[i], have;
        std::memcpy(&have, EE_RAM + base + 4 * i, 4);
        bool ptr = i == 1 || i == 3 || i >= 5;
        if (have != want && !(ptr && have == want + base)) return false;
    }
    return true;
}

EeFunc lookup(uint32_t addr) {
    addr &= 0x1FFFFFFF;
    for (auto& [t, n] : g_tables)
        if (EeFunc f = find_in(t, n, addr)) return f;
    // code loaded at run time: an overlay already found here, or one whose header is just before the address
    for (const EeOverlay* o : g_overlays) {
        uint32_t b = *o->base;
        if (b && addr >= b && addr < b + o->code_end && overlay_at(o, b))
            if (EeFunc f = find_in(o->table, *o->table_n, addr - b)) return f;
    }
    if (addr >= 0x02000000u) return nullptr;
    for (uint32_t b = addr & ~15u, lim = addr > 0x180000 ? addr - 0x180000 : 0; b > lim; b -= 16) {
        if (std::memcmp(EE_RAM + b, "SNR2", 4) != 0) continue;
        for (const EeOverlay* o : g_overlays) {
            if (!overlay_at(o, b) || addr - b >= o->code_end) continue;
            if (*o->base != b) log("overlay %s is at %08X", o->name, b);
            *o->base = b;
            return find_in(o->table, *o->table_n, addr - b);
        }
        break;
    }
    return nullptr;
}

static void missing(Ee* c, uint32_t addr, const char* how) {
    log("EE code to recompile: %08X (%s, ra %08X, thread %d)", addr, how, (uint32_t)c->r[31].d[0], c->id);
    uint32_t a = addr & 0x1FFFFFFF;
    for (uint32_t b = a & ~15u, lim = a > 0x400000 ? a - 0x400000 : 0; a < 0x02000000u && b > lim; b -= 16)
        if (std::memcmp(EE_RAM + b, "SNR2", 4) == 0) {
            log("the nearest SNR2 header before it is at %08X (+%X); no overlay of the build matches it", b, a - b);
            break;
        }
    if (const char* d = std::getenv("KILN_PS2_DUMP")) {   // the EE's memory, for working out what was loaded
        if (FILE* f = std::fopen(d, "wb")) { std::fwrite(EE_RAM, 1, 0x02000000u, f); std::fclose(f); }
    }
    fatal("the game ran code that wasn't recompiled (%08X)", addr);
}

void run_at(Ee* c, uint32_t pc) {
    for (;;) {
        if (pc == EXIT_MAGIC) return;
        EeFunc f = lookup(pc);
        if (!f) missing(c, pc, "jump");
        c->ret = EXIT_MAGIC;
        f(c);
        pc = c->ret;
    }
}

} // namespace ps2

using namespace ps2;

extern "C" {

void ee_call(Ee* c, uint32_t addr) {
    if (g_trace >= 3) log("call %08X", addr);
    EeFunc f = lookup(addr);
    if (!f) missing(c, addr, "call");
    f(c);
}

void ee_jr(Ee* c, uint32_t addr) {
    if (addr == EXIT_MAGIC) { c->ret = addr; return; }
    EeFunc f = lookup(addr);
    if (f) { f(c); return; }
    c->ret = addr;   // a return address further up (or code the table doesn't know: the dispatcher says so)
}

void ee_tick(Ee* c) { ps2::tick(c); }

void ee_syscall(Ee* c, uint32_t at) {
    (void)at;
    ps2::syscall(c, (int)(int32_t)c->r[3].w[0]);
}

void ee_break(Ee* c, uint32_t at) {
    log("break at %08X (ra %08X)", at, (uint32_t)c->r[31].d[0]);
}

// a function the game's config lets the player do itself (its "hle" list): 1 if it did, with v0 and ret set
int ee_hle(Ee* c, const char* name) { return ps2::hle_call(c, name) ? 1 : 0; }

void ee_unimpl(Ee* c, uint32_t at, const char* what) {
    fatal("instruction not done yet at %08X: %s (thread %d)", at, what, c->id);
}

// an instruction the game's run-time linker filled in: its immediate as it is in memory now
void ee_dyn(Ee* c, uint32_t at) {
    uint32_t w = LW(at);
    int op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31;
    int32_t imm = (int16_t)(w & 0xFFFF);
    uint64_t S = c->r[rs].d[0];
    uint32_t a = (uint32_t)S + (uint32_t)imm;
    auto set = [&](uint64_t v) { if (rt) c->r[rt].d[0] = v; };
    switch (op) {
    case 0x0F: set(SX32(w << 16)); return;                                   // lui
    case 0x09: set(SX32((uint32_t)S + (uint32_t)imm)); return;               // addiu
    case 0x19: set(S + (uint64_t)(int64_t)imm); return;                      // daddiu
    case 0x0D: set(S | (w & 0xFFFF)); return;                                // ori
    case 0x0C: set(S & (w & 0xFFFF)); return;                                // andi
    case 0x0E: set(S ^ (w & 0xFFFF)); return;                                // xori
    case 0x0A: set((int64_t)S < (int64_t)imm); return;                       // slti
    case 0x0B: set(S < (uint64_t)(int64_t)imm); return;                      // sltiu
    case 0x20: set((uint64_t)(int64_t)(int8_t)LB(a)); return;
    case 0x21: set((uint64_t)(int64_t)(int16_t)LH(a)); return;
    case 0x23: set(SX32(LW(a))); return;
    case 0x24: set(LB(a)); return;
    case 0x25: set(LH(a)); return;
    case 0x27: set(LW(a)); return;
    case 0x37: set(LD(a)); return;
    case 0x1E: if (rt) LQ(a, &c->r[rt]); return;
    case 0x28: SB(a, (uint8_t)c->r[rt].d[0]); return;
    case 0x29: SH(a, (uint16_t)c->r[rt].d[0]); return;
    case 0x2B: SW(a, (uint32_t)c->r[rt].d[0]); return;
    case 0x3F: SD(a, c->r[rt].d[0]); return;
    case 0x1F: SQ(a, &c->r[rt]); return;
    case 0x31: c->fpr.u[rt] = LW(a); return;                                 // lwc1
    case 0x39: SW(a, c->fpr.u[rt]); return;                                  // swc1
    case 0x36: if (rt) LQ(a, &EE_VU0->vf[rt]); return;                       // lqc2
    case 0x3E: SQ(a, &EE_VU0->vf[rt]); return;                               // sqc2
    }
    fatal("a linked instruction at %08X (%08X) isn't done yet", at, w);
}

uint32_t ee_mfc0(Ee* c, int r) {
    (void)c;
    switch (r) {
    case 9: return (uint32_t)cycles();          // Count
    case 12: return 0x70000C13 | (g_eie ? 0x10000u : 0);   // Status: EIE as EI / DI left it
    case 15: return 0x2E20;                     // PRId: the R5900
    case 16: return 0x73003463;                 // Config
    default: return 0;
    }
}

static uint32_t g_epc, g_errorepc;
void ee_mtc0(Ee* c, int r, uint32_t v) {
    (void)c;
    if (r == 12) g_eie = (v >> 16) & 1;
    else if (r == 14) g_epc = v;
    else if (r == 30) g_errorepc = v;
}
// eret: kernel-mode code of the game's returns this way (to ErrorEPC when it set it up, else EPC)
uint32_t ee_eret(Ee* c) { (void)c; uint32_t t = g_errorepc ? g_errorepc : g_epc; g_errorepc = 0; return t; }
void ee_ei(Ee* c) { (void)c; g_eie = 1; }
void ee_di(Ee* c) { (void)c; g_eie = 0; }
int ee_bc0(Ee* c) { (void)c; return 1; }   // CPCOND0: DMA done (transfers finish at once here)
int ee_bc2(Ee* c) { (void)c; return 0; }   // VU0 running: never, it runs to the end when started

uint32_t ee_read_slow(uint32_t a, int size) {
    uint32_t seg = a >> 28;
    if (seg == 3) {   // RAM through the uncached-accelerated window (0x30000000)
        uint32_t v = 0;
        std::memcpy(&v, EE_RAM + (a & 0x1FFFFFF), size);
        return v;
    }
    return hw_read(a & 0x1FFFFFFF, size);
}
uint64_t ee_read64_slow(uint32_t a) {
    uint32_t seg = a >> 28;
    if (seg == 3) { uint64_t v; std::memcpy(&v, EE_RAM + (a & 0x1FFFFF8), 8); return v; }
    return hw_read(a & 0x1FFFFFFF, 4) | (uint64_t)hw_read((a & 0x1FFFFFFF) + 4, 4) << 32;
}
void ee_read128_slow(uint32_t a, EeR* v) {
    if ((a >> 28) == 3) { std::memcpy(v, EE_RAM + (a & 0x1FFFFF0), 16); return; }
    hw_read128(a & 0x1FFFFFFF, v);
}
void ee_write_slow(uint32_t a, uint32_t v, int size) {
    uint32_t seg = a >> 28;
    if (seg == 3) { std::memcpy(EE_RAM + (a & 0x1FFFFFF), &v, size); return; }
    hw_write(a & 0x1FFFFFFF, v, size);
}
void ee_write64_slow(uint32_t a, uint64_t v) {
    if ((a >> 28) == 3) { std::memcpy(EE_RAM + (a & 0x1FFFFF8), &v, 8); return; }
    hw_write(a & 0x1FFFFFFF, v, 8);
}
void ee_write128_slow(uint32_t a, const EeR* v) {
    if ((a >> 28) == 3) { std::memcpy(EE_RAM + (a & 0x1FFFFF0), v, 16); return; }
    hw_write128(a & 0x1FFFFFFF, v);
}

} // extern "C"
