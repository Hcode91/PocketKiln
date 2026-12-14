#include "cpu.h"
#include <sys/mman.h>
uint8_t *M;
static int trapped;
void trap(CPU *c, uint32_t at) { (void)c; (void)at; trapped = 1; }
int init(void) { M = mmap(0, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); return M != MAP_FAILED; }
uint8_t *mem(void) { return M; }
int run(uint32_t w, uint32_t *r, uint64_t *d, uint32_t *fpscr) {
    CPU c; memset(&c, 0, sizeof c);
    memcpy(c.r, r, 64); memcpy(c.f.dw, d, 256); c.fpscr = *fpscr;
    trapped = 0; neon(&c, w);
    memcpy(r, c.r, 64); memcpy(d, c.f.dw, 256); *fpscr = c.fpscr;
    return trapped;
}
