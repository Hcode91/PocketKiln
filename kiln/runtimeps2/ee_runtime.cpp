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
static std::vector<uint32_t> g_missing;

void register_table(const EeTableEntry* t, unsigned n) { g_tables.push_back({t, n}); }

EeFunc lookup(uint32_t addr) {
    addr &= 0x1FFFFFFF;
    for (auto& [t, n] : g_tables) {
        const EeTableEntry* e = std::lower_bound(t, t + n, addr, [](const EeTableEntry& x, uint32_t a) { return x.addr < a; });
        if (e != t + n && e->addr == addr) return e->fn;
    }
    return nullptr;
}

static void missing(Ee* c, uint32_t addr, const char* how) {
    log("EE code to recompile: %08X (%s, ra %08X, thread %d)", addr, how, (uint32_t)c->r[31].d[0], c->id);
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

void ee_unimpl(Ee* c, uint32_t at, const char* what) {
    fatal("instruction not done yet at %08X: %s (thread %d)", at, what, c->id);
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
