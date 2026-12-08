/* PocketKiln - differential test harness: runs recompiled instruction snippets on given states.
 * Input  (stdin-like file): for each test: u32 regs[8], u32 eflags, u32 df, u8 xmm[8][16], u64 mm[8],
 *                            u32 npages, then npages * (u32 addr, u8 data[4096])
 * Output: same layout after execution, plus u32 status (0 ok, 1 fault, 2 unimplemented).
 * SPDX-License-Identifier: MIT */
#include "kiln_rt.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

uint32_t kiln_test_eflags_in, kiln_test_eflags_out;
__thread uint32_t kiln_ring[4096];
__thread uint32_t kiln_ring_i;

static jmp_buf g_jb;
void kiln_call(KCpu* c, uint32_t t) { (void)c; (void)t; longjmp(g_jb, 3); }
void kiln_jump(KCpu* c, uint32_t t) { (void)c; (void)t; longjmp(g_jb, 3); }
void kiln_unimpl(KCpu* c, uint32_t va, const char* w) { (void)c; (void)va; (void)w; longjmp(g_jb, 2); }
void kiln_fault(KCpu* c, uint32_t va, const char* w) { (void)c; (void)va; (void)w; longjmp(g_jb, 1); }

extern const int kiln_ntests;
extern void (*const kiln_tests[])(KCpu*);

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    void* p = mmap(KMEM, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (p != KMEM) { perror("mmap"); return 1; }
    FILE* in = fopen(argv[1], "rb");
    FILE* out = fopen(argv[2], "wb");
    static uint8_t page[4096];
    for (int t = 0; t < kiln_ntests; ++t) {
        KCpu cpu;
        memset(&cpu, 0, sizeof cpu);
        uint32_t regs[8], ef, df, np;
        if (fread(regs, 4, 8, in) != 8) break;
        fread(&ef, 4, 1, in);
        fread(&df, 4, 1, in);
        fread(cpu.xmm, 16, 8, in);
        fread(cpu.mm, 8, 8, in);
        fread(&np, 4, 1, in);
        uint32_t addrs[16];
        for (uint32_t k = 0; k < np; ++k) {
            fread(&addrs[k], 4, 1, in);
            fread(page, 1, 4096, in);
            memcpy(KMEM + addrs[k], page, 4096);
        }
        cpu.eax = regs[0]; cpu.ecx = regs[1]; cpu.edx = regs[2]; cpu.ebx = regs[3];
        cpu.esp = regs[4]; cpu.ebp = regs[5]; cpu.esi = regs[6]; cpu.edi = regs[7];
        cpu.df = df;
        cpu.fcw = 0x27F;
        cpu.mxcsr = 0x1F80;
        kiln_test_eflags_in = ef;
        kiln_test_eflags_out = ef;
        uint32_t status = (uint32_t)setjmp(g_jb);
        if (status == 0) kiln_tests[t](&cpu);
        regs[0] = cpu.eax; regs[1] = cpu.ecx; regs[2] = cpu.edx; regs[3] = cpu.ebx;
        regs[4] = cpu.esp; regs[5] = cpu.ebp; regs[6] = cpu.esi; regs[7] = cpu.edi;
        fwrite(regs, 4, 8, out);
        fwrite(&kiln_test_eflags_out, 4, 1, out);
        fwrite(&cpu.df, 4, 1, out);
        fwrite(cpu.xmm, 16, 8, out);
        fwrite(cpu.mm, 8, 8, out);
        fwrite(&np, 4, 1, out);
        for (uint32_t k = 0; k < np; ++k) {
            fwrite(&addrs[k], 4, 1, out);
            fwrite(KMEM + addrs[k], 1, 4096, out);
        }
        fwrite(&status, 4, 1, out);
    }
    fclose(in);
    fclose(out);
    return 0;
}
