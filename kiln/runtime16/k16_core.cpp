// PocketKiln - the runtime for recompiled 16-bit (DOS / PC-98) programs: memory, calls by address, interrupts
// (DOS, the PC-98 BIOS and mouse, or handlers programs install), and the PC-98's hardware (k16_pc98.cpp).
// SPDX-License-Identifier: MIT
#include "k16_host.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
struct K16Entry { uint32_t lin; uint16_t seg, off; K16Func fn; };
extern const K16Entry k16_table[];
extern const unsigned k16_table_n;
}

uint8_t* K16MEM = nullptr;
volatile int k16_irq = 0;
extern "C" { uint32_t k16_last_int = 0, k16_last_ax = 0; void k16_watch_check(K16* c, const char* where); }   // (debugging: the last software interrupt)
volatile uint8_t k16_vram_hook = 0;

namespace k16 {

Machine g;

void log(const char* f, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    std::fprintf(stderr, "[kiln16] %s\n", b);
    if (g.log_hook) g.log_hook(b);
}
[[noreturn]] void fatal(const char* f, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    log("FATAL: %s", b);
    std::fflush(stderr);
    if (const char* d = getenv("KILN_DUMP")) if (FILE* o = std::fopen(d, "wb")) { std::fwrite(K16MEM, 1, 0x110000, o); std::fclose(o); }
    if (g.fatal_hook) g.fatal_hook(b);
    std::_Exit(3);
}

// ---- functions by address
static K16Func find(uint16_t seg, uint16_t off) {
    uint32_t lin = K16_LIN(seg, off);
    unsigned lo = 0, hi = k16_table_n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (k16_table[mid].lin < lin) lo = mid + 1; else hi = mid;
    }
    for (unsigned i = lo; i < k16_table_n && k16_table[i].lin == lin; ++i)
        if (k16_table[i].seg == seg) return k16_table[i].fn;
    if (lo < k16_table_n && k16_table[lo].lin == lin) return k16_table[lo].fn;   // same code, another segment:offset
    return nullptr;
}
static void not_built(uint16_t seg, uint16_t off, const char* how) {
    if (const char* f = getenv("KILN_NOT_BUILT")) {
        if (FILE* o = std::fopen(f, "a")) { std::fprintf(o, "%04X:%04X\n", seg, off); std::fclose(o); }
    }
    fatal("%s %04X:%04X: that function isn't built yet", how, seg, off);
}
void run(K16* c, uint16_t seg, uint16_t off) {
    K16Func f = find(seg, off);
    if (!f) not_built(seg, off, "running");
    c->sr[K16_CS] = seg;
    f(c);
}

} // namespace k16

using namespace k16;

extern "C" {

void k16_call_near(K16* c, uint32_t off, uint32_t ret_ip) {
    k16_push16(c, ret_ip);
    K16Func f = find(c->sr[K16_CS], (uint16_t)off);
    if (!f) {
        char how[96];
        std::snprintf(how, sizeof how, "a call (returning to %04X:%04X, bx %04X si %04X) to", c->sr[K16_CS], (unsigned)ret_ip & 0xFFFF,
                      (unsigned)(c->ebx & 0xFFFF), (unsigned)(c->esi & 0xFFFF));
        not_built(c->sr[K16_CS], (uint16_t)off, how);
    }
    f(c);
}
void k16_call_far(K16* c, uint32_t seg, uint32_t off, uint32_t ret_ip) {
    k16_push16(c, c->sr[K16_CS]);
    k16_push16(c, ret_ip);
    K16Func f = find((uint16_t)seg, (uint16_t)off);
    if (!f) not_built((uint16_t)seg, (uint16_t)off, "a far call to");
    c->sr[K16_CS] = (uint16_t)seg;
    f(c);
}
void k16_jmp(K16* c, uint32_t seg, uint32_t off) {
    K16Func f = find((uint16_t)seg, (uint16_t)off);
    if (!f) {
        char how[112];
        std::snprintf(how, sizeof how, "a jump (from %04X, ds %04X di %04X ax %04X bx %04X) to", c->sr[K16_CS], c->sr[K16_DS],
                      (unsigned)(c->edi & 0xFFFF), (unsigned)(c->eax & 0xFFFF), (unsigned)(c->ebx & 0xFFFF));
        not_built((uint16_t)seg, (uint16_t)off, how);
    }
    c->sr[K16_CS] = (uint16_t)seg;
    f(c);
}
void k16_unimpl(K16* c, uint32_t lin, const char* what) {
    (void)c;
    fatal("%05X: the instruction %s isn't supported yet", lin, what);
}
void k16_halt(K16* c) { k16_irq_wait(c); }

// a software interrupt: a handler a program installed (in the vector table, pointing at recompiled code outside the
// runtime's own stubs), else the runtime's DOS / BIOS
void k16_int(K16* c, uint32_t n, uint32_t ret_ip) {
    n &= 0xFF;
    k16_watch_check(c, "an int call");
    if (n != 0x18 && n != 0x33) { k16_last_int = n; k16_last_ax = c->eax & 0xFFFF; }
    static const bool trace = getenv("KILN_TRACE") != nullptr;
    if (trace) log("int %02Xh ax %04X bx %04X cx %04X dx %04X ds %04X es %04X from %04X:%04X", n, c->eax & 0xFFFF, c->ebx & 0xFFFF,
                   c->ecx & 0xFFFF, c->edx & 0xFFFF, c->sr[K16_DS], c->sr[K16_ES], c->sr[K16_CS], ret_ip);
    uint16_t off = (uint16_t)(K16MEM[n * 4] | K16MEM[n * 4 + 1] << 8), seg = (uint16_t)(K16MEM[n * 4 + 2] | K16MEM[n * 4 + 3] << 8);
    if (seg != K16_STUB_SEG && (seg || off)) {
        k16_push16(c, c->fl);
        k16_push16(c, c->sr[K16_CS]);
        k16_push16(c, ret_ip);
        c->fl &= ~(K16_IF | 0x100u);
        K16Func f = find(seg, off);
        if (!f) not_built(seg, off, "an interrupt handler at");
        c->sr[K16_CS] = seg;
        f(c);   // its iret pops the flags and CS
        return;
    }
    if (!k16_bios_int(c, n)) log("int %02Xh (ah %02X) isn't handled", n, (c->eax >> 8) & 0xFF);
    if (g.exited) k16_program_ended();
}

} // extern "C"
