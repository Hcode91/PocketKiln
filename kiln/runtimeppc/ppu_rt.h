/* PocketKiln PS3 runtime - shared by recompiled Cell PPU code (PowerPC 64, big-endian) and the host runtime.
 * SPDX-License-Identifier: MIT
 *
 * Guest model: a CellOS LV2 process. Guest addresses are 32 bits (PS3 games use a 32-bit effective address
 * space) inside a 4 GB host reservation at PPUMEM; values in memory are big-endian, so every load and store
 * swaps bytes. Vector registers hold the 128-bit value in host order: big-endian element i of a vector is at
 * index (count - 1 - i) of the host arrays (VB/VH/VW/VF below), so lane-wise operations need no shuffling.
 */
#ifndef PPU_RT_H
#define PPU_RT_H

#ifdef KILN_FREESTANDING
typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __SIZE_TYPE__ size_t;
#define memcpy __builtin_memcpy
#define memset __builtin_memset
#define fabs __builtin_fabs
#define fabsf __builtin_fabsf
#define sqrt __builtin_sqrt
#define sqrtf __builtin_sqrtf
#define floor __builtin_floor
#define ceil __builtin_ceil
#define trunc __builtin_trunc
#define nearbyint __builtin_nearbyint
#define floorf __builtin_floorf
#define ceilf __builtin_ceilf
#define truncf __builtin_truncf
#define nearbyintf __builtin_nearbyintf
#define fmaf __builtin_fmaf
#define fma __builtin_fma
double exp2(double);   /* from the player library's libm */
double log2(double);
#define isnan(x) __builtin_isnan(x)
#define INT32_MIN (-2147483647 - 1)
#define INT64_MIN (-9223372036854775807LL - 1)
#define INT64_MAX 9223372036854775807LL
#else
#include <stdint.h>
#include <string.h>
#include <math.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef union PV {
    uint8_t u8[16];
    int8_t s8[16];
    uint16_t u16[8];
    int16_t s16[8];
    uint32_t u32[4];
    int32_t s32[4];
    float f32[4];
    uint64_t u64[2];
} PV;
#define VB(v, i) ((v).u8[15 - (i)])
#define VSB(v, i) ((v).s8[15 - (i)])
#define VH(v, i) ((v).u16[7 - (i)])
#define VSH(v, i) ((v).s16[7 - (i)])
#define VW(v, i) ((v).u32[3 - (i)])
#define VSW(v, i) ((v).s32[3 - (i)])
#define VF(v, i) ((v).f32[3 - (i)])

typedef struct PPU {
    uint64_t r[32];
    double f[32];
    PV v[32];
    uint32_t cr;            /* CR0 in bits 31-28 ... CR7 in bits 3-0; each field LT GT EQ SO */
    uint32_t so, ov, ca;    /* XER bits */
    uint32_t xer_bytes;     /* XER low 7 bits (lswx/stswx counts) */
    uint64_t lr, ctr;
    uint32_t fpscr, vscr;   /* vscr: bit 0 SAT, bit 16 NJ */
    uint32_t reserve_addr;  /* lwarx/ldarx reservation (address | 1 when held) */
    uint64_t reserve_val;
    uint32_t pc;            /* the guest address of the function being entered (indirect calls, logs) */
    uint32_t id;            /* the PPU thread's id */
    void* host;
} PPU;

typedef void (*PPUFunc)(PPU*);
typedef struct PpuTableEntry { uint32_t addr; PPUFunc fn; } PpuTableEntry;
extern const PpuTableEntry ppu_table[];
extern const unsigned ppu_table_n;

#ifdef KILN_PPU_CODE
/* Recompiled code. The game's memory and the PPU's registers (c, which every function takes as `restrict`) never
 * overlap, and the C compiler has to know: otherwise each store to the game's memory might have changed a register, and
 * nothing stays in the phone's own registers from one instruction to the next.
 * M_ is where the memory is, a local variable in each function (PPU_ENTER makes it). PPU_BACK, before each jump back,
 * has the compiler take it for a new value: what a loop reads is read again each time round, as it has to be when
 * another thread is to change it. It costs no instruction. */
extern uint8_t* const PPUMEM;
#define PPU_BACK __asm__("" : "+r"(M_));
#define ld8(a) ppu_ld8(M_, (a))
#define ld16(a) ppu_ld16(M_, (a))
#define ld32(a) ppu_ld32(M_, (a))
#define ld64(a) ppu_ld64(M_, (a))
#define st8(a, v) ppu_st8(M_, (a), (v))
#define st16(a, v) ppu_st16(M_, (a), (v))
#define st32(a, v) ppu_st32(M_, (a), (v))
#define st64(a, v) ppu_st64(M_, (a), (v))
#define ldf32(a) ppu_ldf32(M_, (a))
#define ldf64(a) ppu_ldf64(M_, (a))
#define stf32(a, f) ppu_stf32(M_, (a), (f))
#define stf64(a, d) ppu_stf64(M_, (a), (d))
static inline uint8_t ppu_ld8(const uint8_t* M, uint32_t a) { return M[a]; }
static inline uint16_t ppu_ld16(const uint8_t* M, uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return __builtin_bswap16(v); }
static inline uint32_t ppu_ld32(const uint8_t* M, uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return __builtin_bswap32(v); }
static inline uint64_t ppu_ld64(const uint8_t* M, uint32_t a) { uint64_t v; memcpy(&v, M + a, 8); return __builtin_bswap64(v); }
static inline void ppu_st8(uint8_t* M, uint32_t a, uint32_t v) { M[a] = (uint8_t)v; }
static inline void ppu_st16(uint8_t* M, uint32_t a, uint32_t v) { uint16_t x = __builtin_bswap16((uint16_t)v); memcpy(M + a, &x, 2); }
static inline void ppu_st32(uint8_t* M, uint32_t a, uint32_t v) { uint32_t x = __builtin_bswap32(v); memcpy(M + a, &x, 4); }
static inline void ppu_st64(uint8_t* M, uint32_t a, uint64_t v) { uint64_t x = __builtin_bswap64(v); memcpy(M + a, &x, 8); }
static inline float ppu_ldf32(const uint8_t* M, uint32_t a) { uint32_t u = ppu_ld32(M, a); float f; memcpy(&f, &u, 4); return f; }
static inline double ppu_ldf64(const uint8_t* M, uint32_t a) { uint64_t u = ppu_ld64(M, a); double d; memcpy(&d, &u, 8); return d; }
static inline void ppu_stf32(uint8_t* M, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); ppu_st32(M, a, u); }
static inline void ppu_stf64(uint8_t* M, uint32_t a, double d) { uint64_t u; memcpy(&u, &d, 8); ppu_st64(M, a, u); }
#else
extern uint8_t* PPUMEM;

static inline uint8_t ld8(uint32_t a) { return PPUMEM[a]; }
static inline uint16_t ld16(uint32_t a) { uint16_t v; memcpy(&v, PPUMEM + a, 2); return __builtin_bswap16(v); }
static inline uint32_t ld32(uint32_t a) { uint32_t v; memcpy(&v, PPUMEM + a, 4); return __builtin_bswap32(v); }
static inline uint64_t ld64(uint32_t a) { uint64_t v; memcpy(&v, PPUMEM + a, 8); return __builtin_bswap64(v); }
static inline void st8(uint32_t a, uint32_t v) { PPUMEM[a] = (uint8_t)v; }
static inline void st16(uint32_t a, uint32_t v) { uint16_t x = __builtin_bswap16((uint16_t)v); memcpy(PPUMEM + a, &x, 2); }
static inline void st32(uint32_t a, uint32_t v) { uint32_t x = __builtin_bswap32(v); memcpy(PPUMEM + a, &x, 4); }
static inline void st64(uint32_t a, uint64_t v) { uint64_t x = __builtin_bswap64(v); memcpy(PPUMEM + a, &x, 8); }
static inline float ldf32(uint32_t a) { uint32_t u = ld32(a); float f; memcpy(&f, &u, 4); return f; }
static inline double ldf64(uint32_t a) { uint64_t u = ld64(a); double d; memcpy(&d, &u, 8); return d; }
static inline void stf32(uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); st32(a, u); }
static inline void stf64(uint32_t a, double d) { uint64_t u; memcpy(&u, &d, 8); st64(a, u); }
/* a 16-byte vector at a (aligned by the caller): big-endian bytes -> the host-order value */
static inline void ldv(uint32_t a, PV* v) {
    const uint8_t* p = PPUMEM + a;
    for (int i = 0; i < 16; ++i) v->u8[15 - i] = p[i];
}
static inline void stv(uint32_t a, const PV* v) {
    uint8_t* p = PPUMEM + a;
    for (int i = 0; i < 16; ++i) p[i] = v->u8[15 - i];
}
#endif

/* CR helpers: field n's 4 bits from a signed / unsigned compare */
static inline void cr_set(PPU* c, int n, uint32_t bits) {
    int sh = 28 - 4 * n;
    c->cr = (c->cr & ~(0xFu << sh)) | ((bits & 0xF) << sh);
}
static inline void cr_cmp_s(PPU* c, int n, int64_t a, int64_t b) { cr_set(c, n, (a < b ? 8 : a > b ? 4 : 2) | c->so); }
static inline void cr_cmp_u(PPU* c, int n, uint64_t a, uint64_t b) { cr_set(c, n, (a < b ? 8 : a > b ? 4 : 2) | c->so); }
static inline void cr0_rc(PPU* c, uint64_t v) { cr_cmp_s(c, 0, (int64_t)v, 0); }
static inline int cr_bit(PPU* c, int bit) { return (c->cr >> (31 - bit)) & 1; }
static inline void cr_setbit(PPU* c, int bit, int v) { c->cr = (c->cr & ~(1u << (31 - bit))) | ((uint32_t)(v & 1) << (31 - bit)); }
static inline void cr_fcmp(PPU* c, int n, double a, double b) {
    cr_set(c, n, isnan(a) || isnan(b) ? 1 : a < b ? 8 : a > b ? 4 : 2);
}

static inline uint32_t rotl32(uint32_t x, uint32_t n) { n &= 31; return n ? (x << n) | (x >> (32 - n)) : x; }
static inline uint64_t rotl64(uint64_t x, uint32_t n) { n &= 63; return n ? (x << n) | (x >> (64 - n)) : x; }
/* rlwinm-style mask from mb to me (big-endian bit numbering, wraps) */
static inline uint64_t mask64(uint32_t mb, uint32_t me) {
    uint64_t a = ~0ull >> mb, b = ~0ull << (63 - me);
    return mb <= me ? (a & b) : (a | b);
}

/* function-entry tracing (KILN_PS3_FTRACE): off unless the runtime turns it on */
extern int ppu_trace_flag;
void ppu_trace_enter(PPU* c, uint32_t addr);
#if defined(KILN_PPU_CODE) && defined(KILN_FREESTANDING)
#define PPU_ENTER(a) uint8_t* M_ = PPUMEM;   /* (the phone's: nothing traces there) */
#elif defined(KILN_PPU_CODE)
#define PPU_ENTER(a) uint8_t* M_ = PPUMEM; do { if (__builtin_expect(ppu_trace_flag, 0)) ppu_trace_enter(c, (a)); } while (0)
#else
#define PPU_ENTER(a) do { if (__builtin_expect(ppu_trace_flag, 0)) ppu_trace_enter(c, (a)); } while (0)
#endif
/* runtime services called by generated code */
void ppu_call(PPU* c, uint32_t addr);        /* bctrl / an indirect call: the function at addr (or an import) */
void ppu_jump(PPU* c, uint32_t addr);        /* bctr out of the function: the same, as a tail call */
void ppu_syscall(PPU* c);                    /* sc: LV2 system call r11 */
void ppu_trap(PPU* c, uint32_t at);          /* tw/td that fired */
void ppu_unimpl(PPU* c, uint32_t at, const char* what);
uint64_t ppu_mftb(void);                     /* the time base (79.8 MHz) */
uint64_t ppu_mfspr(PPU* c, uint32_t spr, uint32_t at);
void ppu_mtspr(PPU* c, uint32_t spr, uint64_t v, uint32_t at);
int ppu_stcx32(PPU* c, uint32_t a, uint32_t v);   /* stwcx.: 1 if stored */
int ppu_stcx64(PPU* c, uint32_t a, uint64_t v);
uint32_t ppu_lwarx(PPU* c, uint32_t a);
uint64_t ppu_ldarx(PPU* c, uint32_t a);
void ppu_vmx(PPU* c, uint32_t insn, uint32_t at);   /* AltiVec instructions done by the runtime */
void ppu_dcbz(uint32_t a);

#ifdef __cplusplus
}
#endif
#endif
