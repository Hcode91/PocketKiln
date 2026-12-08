/* PocketKiln - function-level differential test harness.
 * Runs whole recompiled game functions on given states.
 * Input per test:  u32 regs[8], u32 fcw, u32 npages, npages * (u32 addr, u8 data[4096])
 * Output per test: u32 regs[8], u32 status (0 ok, 1 fault, 2 unimplemented, 3 left the function),
 *                  u32 x87 depth, double st[8] (st0 first), then the pages.
 * SPDX-License-Identifier: MIT */
#include "kiln_rt.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <signal.h>
#include <sys/time.h>

uint32_t kiln_test_eflags_in, kiln_test_eflags_out;
uint32_t kiln_watch_addr;
void kiln_watch_check(uint32_t a) { (void)a; }
__thread uint32_t kiln_ring[4096];
__thread uint32_t kiln_ring_i;

static sigjmp_buf g_jb;
static void on_alarm(int s) { (void)s; siglongjmp(g_jb, 5); }
#ifdef KILN_FULL_GAME
/* calls go through the real game function table (linked from libgame.a); anything else leaves the test */
struct KEnt { uint32_t va; void (*fn)(KCpu*); };
extern const unsigned kiln_func_count;
extern const struct KEnt kiln_funcs[];
static void (*lookup(uint32_t t))(KCpu*) {
    unsigned lo = 0, hi = kiln_func_count;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (kiln_funcs[m].va < t) lo = m + 1; else hi = m; }
    return lo < kiln_func_count && kiln_funcs[lo].va == t ? kiln_funcs[lo].fn : 0;
}
static int g_depth;
void kiln_call(KCpu* c, uint32_t t) {
    void (*f)(KCpu*) = lookup(t);
    if (!f) siglongjmp(g_jb, 3);
    if (++g_depth > 300) siglongjmp(g_jb, 5);
    f(c);
    --g_depth;
}
void kiln_jump(KCpu* c, uint32_t t) { kiln_call(c, t); }
void kiln_hle_task_yield(KCpu* c) { (void)c; siglongjmp(g_jb, 3); }
void kiln_hle_task_resume(KCpu* c) { (void)c; siglongjmp(g_jb, 3); }
#else
void kiln_call(KCpu* c, uint32_t t) { (void)c; (void)t; siglongjmp(g_jb, 3); }
void kiln_jump(KCpu* c, uint32_t t) { (void)c; (void)t; siglongjmp(g_jb, 3); }
#endif
void kiln_unimpl(KCpu* c, uint32_t va, const char* w) { (void)c; (void)va; (void)w; siglongjmp(g_jb, 2); }
void kiln_fault(KCpu* c, uint32_t va, const char* w) { (void)c; (void)va; (void)w; siglongjmp(g_jb, 1); }

extern const int kiln_ntests;
extern void (*const kiln_tests[])(KCpu*);

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    void* p = mmap(KMEM, 0x100010000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (p != KMEM) { perror("mmap"); return 1; }
    FILE* in = fopen(argv[1], "rb");
    FILE* out = fopen(argv[2], "wb");
    static uint32_t addrs[4096];
    for (int t = 0; t < kiln_ntests; ++t) {
        static KCpu cpu;
        memset(&cpu, 0, sizeof cpu);
        uint32_t regs[8], fcw, np;
        if (fread(regs, 4, 8, in) != 8) break;
        fread(&fcw, 4, 1, in);
        fread(&np, 4, 1, in);
        for (uint32_t k = 0; k < np; ++k) {
            fread(&addrs[k], 4, 1, in);
            fread(KMEM + addrs[k], 1, 4096, in);
        }
        cpu.eax = regs[0]; cpu.ecx = regs[1]; cpu.edx = regs[2]; cpu.ebx = regs[3];
        cpu.esp = regs[4]; cpu.ebp = regs[5]; cpu.esi = regs[6]; cpu.edi = regs[7];
        cpu.fcw = fcw;
        cpu.mxcsr = 0x1F80;
        signal(SIGALRM, on_alarm);
        struct itimerval it = {{0, 0}, {0, 200000}};
#ifdef KILN_FULL_GAME
        g_depth = 0;
#endif
        uint32_t status = (uint32_t)sigsetjmp(g_jb, 1);
        if (status == 0) { setitimer(ITIMER_REAL, &it, NULL); kiln_tests[t](&cpu); }
        struct itimerval off = {{0, 0}, {0, 0}};
        setitimer(ITIMER_REAL, &off, NULL);
        regs[0] = cpu.eax; regs[1] = cpu.ecx; regs[2] = cpu.edx; regs[3] = cpu.ebx;
        regs[4] = cpu.esp; regs[5] = cpu.ebp; regs[6] = cpu.esi; regs[7] = cpu.edi;
        fwrite(regs, 4, 8, out);
        fwrite(&status, 4, 1, out);
        uint32_t depth = 0;
        double st[8];
        for (int k = 0; k < 8; ++k) {
            if (cpu.ftag & (1u << ((cpu.top + k) & 7))) depth = k + 1;
            st[k] = *kst(&cpu, k);
        }
        fwrite(&depth, 4, 1, out);
        fwrite(st, 8, 8, out);
        for (uint32_t k = 0; k < np; ++k) {
            fwrite(KMEM + addrs[k], 1, 4096, out);
            memset(KMEM + addrs[k], 0, 4096);
        }
    }
    fclose(in);
    fclose(out);
    return 0;
}
