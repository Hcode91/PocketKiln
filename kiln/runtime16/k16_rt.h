/* PocketKiln - the runtime that recompiled 16-bit (real mode, DOS / PC-98) code compiles against.
 *
 * Memory is the 1 MB (+64 KB) real-mode address space at K16MEM: segment * 16 + offset. Video memory goes through the
 * runtime while the PC-98's graphics hardware (the GRCG) transforms writes, so ordinary memory stays a plain access.
 * Flags are kept eagerly in c->fl (the code is small and the machines it ran on were slow).
 * SPDX-License-Identifier: MIT */
#ifndef K16_RT_H
#define K16_RT_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { K16_ES = 0, K16_CS = 1, K16_SS = 2, K16_DS = 3, K16_FS = 4, K16_GS = 5 };

typedef struct K16 {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint16_t sr[6];   /* es cs ss ds fs gs */
    uint32_t fl;      /* the flags register */
    void* host;
    uint32_t ret_ip;  /* the offset the last near/far ret popped: where the program goes on (it can differ from
                         the call's next instruction: push address + jmp, a routine that changes its return address) */
} K16;

typedef void (*K16Func)(K16*);

extern uint8_t* K16MEM;
extern volatile int k16_irq;            /* a hardware interrupt is waiting */
extern volatile uint8_t k16_vram_hook;  /* video memory writes go through the runtime (the GRCG is on) */

#define K16_CF 0x001u
#define K16_PF 0x004u
#define K16_AF 0x010u
#define K16_ZF 0x040u
#define K16_SF 0x080u
#define K16_IF 0x200u
#define K16_DF 0x400u
#define K16_OF 0x800u
#define K16_ARITH (K16_CF | K16_PF | K16_AF | K16_ZF | K16_SF | K16_OF)

#define K16_LIN(seg, off) ((((uint32_t)(uint16_t)(seg) << 4) + (uint32_t)(uint16_t)(off)) & 0x1FFFFFu)   /* up to FFFF:FFFF = 10FFEF */

/* runtime entry points */
void k16_vram_wr(uint32_t a, uint32_t v, int bytes);
uint32_t k16_vram_rd(uint32_t a, int bytes);
uint32_t k16_in(K16* c, uint32_t port, int bytes);
void k16_out(K16* c, uint32_t port, uint32_t v, int bytes);
void k16_int(K16* c, uint32_t n, uint32_t ret_ip);   /* software interrupt: DOS / BIOS, or a handler in the vector table */
void k16_irq_service(K16* c);                        /* deliver waiting hardware interrupts */
void k16_call_far(K16* c, uint32_t seg, uint32_t off, uint32_t ret_ip);   /* indirect / unknown targets */
void k16_call_near(K16* c, uint32_t off, uint32_t ret_ip);
void k16_jmp(K16* c, uint32_t seg, uint32_t off);                       /* a jump out of the function */
void k16_unimpl(K16* c, uint32_t lin, const char* what);
void k16_halt(K16* c);

static inline int k16_is_vram(uint32_t a) { return (a >= 0xA8000u && a < 0xC0000u) || (a >= 0xE0000u && a < 0xE8000u); }
static inline uint32_t rd8(uint32_t a) { if (k16_vram_hook && k16_is_vram(a)) return k16_vram_rd(a, 1); return K16MEM[a]; }
static inline uint32_t rd16(uint32_t a) { if (k16_vram_hook && k16_is_vram(a)) return k16_vram_rd(a, 2); uint16_t v; memcpy(&v, K16MEM + a, 2); return v; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, K16MEM + a, 4); return v; }
#ifdef K16_WATCH   /* debugging builds: writes to K16_WATCH_LO..HI call k16_watch_hit (break there in a debugger) */
void k16_watch_hit(uint32_t a, uint32_t v);
#define K16_W(a, v) do { if ((a) >= K16_WATCH_LO && (a) <= K16_WATCH_HI) k16_watch_hit((a), (v)); } while (0)
#else
#define K16_W(a, v) do { } while (0)
#endif
static inline void wr8(uint32_t a, uint32_t v) { K16_W(a, v); if (k16_vram_hook && k16_is_vram(a)) { k16_vram_wr(a, v, 1); return; } K16MEM[a] = (uint8_t)v; }
static inline void wr16(uint32_t a, uint32_t v) { K16_W(a, v); K16_W(a + 1, v >> 8); if (k16_vram_hook && k16_is_vram(a)) { k16_vram_wr(a, v, 2); return; } uint16_t x = (uint16_t)v; memcpy(K16MEM + a, &x, 2); }
static inline void wr32(uint32_t a, uint32_t v) { K16_W(a, v); memcpy(K16MEM + a, &v, 4); }

/* the stack: SS:SP, 16-bit */
static inline void k16_push16(K16* c, uint32_t v) { uint16_t sp = (uint16_t)(c->esp - 2); c->esp = (c->esp & 0xFFFF0000u) | sp; wr16(K16_LIN(c->sr[K16_SS], sp), v); }
static inline uint32_t k16_pop16(K16* c) { uint16_t sp = (uint16_t)c->esp; uint32_t v = rd16(K16_LIN(c->sr[K16_SS], sp)); c->esp = (c->esp & 0xFFFF0000u) | (uint16_t)(sp + 2); return v; }
static inline void k16_push32(K16* c, uint32_t v) { k16_push16(c, v >> 16); k16_push16(c, v & 0xFFFF); }
static inline uint32_t k16_pop32(K16* c) { uint32_t lo = k16_pop16(c); return lo | (k16_pop16(c) << 16); }

/* flags */
static inline uint32_t k16_parity(uint32_t r) { r &= 0xFF; r ^= r >> 4; r &= 0xF; return ((0x6996u >> r) & 1) ? 0 : K16_PF; }
static inline uint32_t k16_mask(int w) { return w == 1 ? 0xFFu : w == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t k16_sign(int w) { return w == 1 ? 0x80u : w == 2 ? 0x8000u : 0x80000000u; }
static inline void k16_szp(K16* c, uint32_t r, int w) {
    r &= k16_mask(w);
    c->fl = (c->fl & ~(K16_ZF | K16_SF | K16_PF)) | (r ? 0 : K16_ZF) | ((r & k16_sign(w)) ? K16_SF : 0) | k16_parity(r);
}
static inline uint32_t k16_add(K16* c, uint32_t a, uint32_t b, uint32_t cin, int w) {
    uint32_t m = k16_mask(w);
    a &= m; b &= m;
    uint64_t r64 = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)r64 & m;
    c->fl &= ~K16_ARITH;
    if (r64 > m) c->fl |= K16_CF;
    if (((a ^ r) & (b ^ r)) & k16_sign(w)) c->fl |= K16_OF;
    if ((a ^ b ^ r) & 0x10) c->fl |= K16_AF;
    k16_szp(c, r, w);
    return r;
}
static inline uint32_t k16_sub(K16* c, uint32_t a, uint32_t b, uint32_t bin, int w) {
    uint32_t m = k16_mask(w);
    a &= m; b &= m;
    uint32_t r = (a - b - bin) & m;
    c->fl &= ~K16_ARITH;
    if ((uint64_t)b + bin > a) c->fl |= K16_CF;
    if (((a ^ b) & (a ^ r)) & k16_sign(w)) c->fl |= K16_OF;
    if ((a ^ b ^ r) & 0x10) c->fl |= K16_AF;
    k16_szp(c, r, w);
    return r;
}
static inline uint32_t k16_logic(K16* c, uint32_t r, int w) {
    r &= k16_mask(w);
    c->fl &= ~K16_ARITH;
    k16_szp(c, r, w);
    return r;
}
/* inc / dec keep CF */
static inline uint32_t k16_inc(K16* c, uint32_t a, int w) { uint32_t cf = c->fl & K16_CF; uint32_t r = k16_add(c, a, 1, 0, w); c->fl = (c->fl & ~K16_CF) | cf; return r; }
static inline uint32_t k16_dec(K16* c, uint32_t a, int w) { uint32_t cf = c->fl & K16_CF; uint32_t r = k16_sub(c, a, 1, 0, w); c->fl = (c->fl & ~K16_CF) | cf; return r; }

/* shifts and rotates (count already masked to 5 bits; a zero count leaves the flags) */
static inline uint32_t k16_shift(K16* c, int op, uint32_t a, uint32_t n, int w) {
    uint32_t m = k16_mask(w), sb = k16_sign(w), bits = (uint32_t)w * 8;
    a &= m;
    if (!n) return a;
    uint32_t r = a, cf = 0;
    switch (op) {
    case 0: /* rol */ n %= bits; r = n ? ((a << n) | (a >> (bits - n))) & m : a; cf = r & 1;
        c->fl = (c->fl & ~(K16_CF | K16_OF)) | (cf ? K16_CF : 0) | ((((r & sb) != 0) ^ cf) ? K16_OF : 0); return r;
    case 1: /* ror */ n %= bits; r = n ? ((a >> n) | (a << (bits - n))) & m : a; cf = (r & sb) != 0;
        c->fl = (c->fl & ~(K16_CF | K16_OF)) | (cf ? K16_CF : 0) | ((((r & sb) != 0) ^ ((r & (sb >> 1)) != 0)) ? K16_OF : 0); return r;
    case 2: /* rcl */ { uint32_t cy = (c->fl & K16_CF) ? 1 : 0; n %= bits + 1; for (uint32_t i = 0; i < n; ++i) { uint32_t out = (r & sb) != 0; r = ((r << 1) | cy) & m; cy = out; }
        c->fl = (c->fl & ~(K16_CF | K16_OF)) | (cy ? K16_CF : 0) | ((((r & sb) != 0) ^ cy) ? K16_OF : 0); return r; }
    case 3: /* rcr */ { uint32_t cy = (c->fl & K16_CF) ? 1 : 0; n %= bits + 1; uint32_t of = (((a & sb) != 0) ^ cy); for (uint32_t i = 0; i < n; ++i) { uint32_t out = r & 1; r = (r >> 1) | (cy ? sb : 0); cy = out; }
        c->fl = (c->fl & ~(K16_CF | K16_OF)) | (cy ? K16_CF : 0) | (of ? K16_OF : 0); return r; }
    case 4: case 6: /* shl */ cf = n <= bits ? (uint32_t)(((uint64_t)a << (n - 1)) >> (bits - 1)) & 1 : 0; r = n < bits ? (a << n) & m : 0;
        c->fl &= ~K16_ARITH; k16_szp(c, r, w); c->fl |= (cf ? K16_CF : 0) | ((((r & sb) != 0) ^ cf) ? K16_OF : 0); return r;
    case 5: /* shr */ cf = n <= bits ? (a >> (n - 1)) & 1 : 0; r = n < bits ? a >> n : 0;
        c->fl &= ~K16_ARITH; k16_szp(c, r, w); c->fl |= (cf ? K16_CF : 0) | ((a & sb) ? K16_OF : 0); return r;
    default: /* sar */ { int64_t s = (w == 1) ? (int8_t)a : (w == 2) ? (int16_t)a : (int32_t)a; uint32_t k = n < bits ? n : bits - 1;
        cf = (uint32_t)(s >> (k - (n < bits ? 1 : 0))) & 1; if (n >= bits) cf = (s < 0); r = (uint32_t)(s >> k) & m;
        c->fl &= ~K16_ARITH; k16_szp(c, r, w); c->fl |= cf ? K16_CF : 0; return r; }
    }
}

/* conditions (the jcc / setcc / loopcc codes 0-15) */
static inline int k16_cond(const K16* c, int cc) {
    uint32_t f = c->fl;
    int r;
    switch (cc >> 1) {
    case 0: r = (f & K16_OF) != 0; break;
    case 1: r = (f & K16_CF) != 0; break;
    case 2: r = (f & K16_ZF) != 0; break;
    case 3: r = (f & (K16_CF | K16_ZF)) != 0; break;
    case 4: r = (f & K16_SF) != 0; break;
    case 5: r = (f & K16_PF) != 0; break;
    case 6: r = ((f & K16_SF) != 0) != ((f & K16_OF) != 0); break;
    default: r = (f & K16_ZF) || (((f & K16_SF) != 0) != ((f & K16_OF) != 0)); break;
    }
    return (cc & 1) ? !r : r;
}

#ifdef __cplusplus
}
#endif
#endif
