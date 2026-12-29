/* PocketKiln Wii U runtime - shared by recompiled Espresso code (32-bit big-endian PowerPC 750 with paired singles)
 * and the host runtime.
 * SPDX-License-Identifier: MIT
 *
 * Guest model: one Cafe OS process. Guest addresses are 32 bits inside a 4 GB host reservation at ESPMEM; memory is
 * big-endian. A floating-point register is a pair: f[n] is the double (and the first single), p[n] the second single.
 */
#ifndef ESP_RT_H
#define ESP_RT_H

#ifdef KILN_FREESTANDING
typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
#define memcpy __builtin_memcpy
#else
#include <stdint.h>
#include <string.h>
#endif

#ifdef __cplusplus
extern "C" {
#define ESP_RESTRICT
#else
#define ESP_RESTRICT restrict
#endif

typedef struct ESP {
    uint32_t r[32];
    double f[32], p[32];
    uint8_t cr[8];          /* one field each: LT 8, GT 4, EQ 2, SO 1 */
    uint32_t lr, ctr;
    uint32_t ca, so;        /* XER */
    uint32_t gqr[8];        /* how psq_l / psq_st convert */
    uint32_t reserve_addr, reserve_val;   /* lwarx (address | 1 while held) */
    uint32_t pc;            /* the guest address being entered through esp_call (logs) */
    uint32_t core;          /* the Wii U core this thread is on */
    void* host;
} ESP;

typedef void (*ESPFunc)(ESP*);
typedef struct EspTableEntry { uint32_t addr; ESPFunc fn; } EspTableEntry;
extern const EspTableEntry esp_table[];
extern const unsigned esp_table_n;

#ifdef KILN_ESP_CODE
/* Recompiled code: M_ is where the game's memory is, a local of each function; ESP_BACK, before each jump back, makes
 * the compiler read memory anew (another thread may have changed it). It costs no instruction. */
extern uint8_t* const ESPMEM;
#define ESP_ENTER uint8_t* M_ = ESPMEM;
#define ESP_BACK __asm__("" : "+r"(M_));
#define M8(a) esp_ld8(M_, (a))
#define M16(a) esp_ld16(M_, (a))
#define M32(a) esp_ld32(M_, (a))
#define S8(a, v) esp_st8(M_, (a), (v))
#define S16(a, v) esp_st16(M_, (a), (v))
#define S32(a, v) esp_st32(M_, (a), (v))
#define LF(a) esp_lfs(M_, (a))
#define SF(a, v) esp_stfs(M_, (a), (v))
#define LD(a) esp_lfd(M_, (a))
#define SD(a, v) esp_stfd(M_, (a), (v))
#endif
static inline uint8_t esp_ld8(const uint8_t* M, uint32_t a) { return M[a]; }
static inline uint16_t esp_ld16(const uint8_t* M, uint32_t a) { uint16_t v; memcpy(&v, M + a, 2); return __builtin_bswap16(v); }
static inline uint32_t esp_ld32(const uint8_t* M, uint32_t a) { uint32_t v; memcpy(&v, M + a, 4); return __builtin_bswap32(v); }
static inline uint64_t esp_ld64(const uint8_t* M, uint32_t a) { uint64_t v; memcpy(&v, M + a, 8); return __builtin_bswap64(v); }
static inline void esp_st8(uint8_t* M, uint32_t a, uint32_t v) { M[a] = (uint8_t)v; }
static inline void esp_st16(uint8_t* M, uint32_t a, uint32_t v) { uint16_t x = __builtin_bswap16((uint16_t)v); memcpy(M + a, &x, 2); }
static inline void esp_st32(uint8_t* M, uint32_t a, uint32_t v) { uint32_t x = __builtin_bswap32(v); memcpy(M + a, &x, 4); }
static inline void esp_st64(uint8_t* M, uint32_t a, uint64_t v) { uint64_t x = __builtin_bswap64(v); memcpy(M + a, &x, 8); }
/* Singles in memory <-> doubles in registers. The compiler copies whole structures through these registers, integers and
 * colours included, so a value that happens to look like a NaN has to come out with the very same bits: a processor's own
 * conversion would change one bit of some. */
static inline double esp_widen(uint32_t u) {
    if (__builtin_expect((u & 0x7F800000u) == 0x7F800000u, 0)) {
        uint64_t x = (uint64_t)(u & 0x80000000u) << 32 | 0x7FF0000000000000ull | (uint64_t)(u & 0x007FFFFFu) << 29;
        double d; memcpy(&d, &x, 8); return d;
    }
    float f; memcpy(&f, &u, 4); return (double)f;
}
static inline uint32_t esp_narrow(double d) {   /* stfs cuts off what a single hasn't room for; it doesn't round */
    uint64_t x; memcpy(&x, &d, 8);
    uint32_t e = (uint32_t)(x >> 52) & 0x7FF;
    if (__builtin_expect(e > 896 || !(x << 1), 1)) return (uint32_t)(x >> 32 & 0xC0000000u) | (uint32_t)(x >> 29 & 0x3FFFFFFFu);
    if (e < 874) return (uint32_t)(x >> 32 & 0x80000000u);
    return (uint32_t)(x >> 32 & 0x80000000u) | (uint32_t)(((x & 0xFFFFFFFFFFFFFull) | 0x10000000000000ull) >> (926 - e));
}
static inline double esp_lfs(const uint8_t* M, uint32_t a) { return esp_widen(esp_ld32(M, a)); }
static inline void esp_stfs(uint8_t* M, uint32_t a, double d) { esp_st32(M, a, esp_narrow(d)); }
static inline double esp_lfd(const uint8_t* M, uint32_t a) { uint64_t u = esp_ld64(M, a); double d; memcpy(&d, &u, 8); return d; }
static inline void esp_stfd(uint8_t* M, uint32_t a, double d) { uint64_t u; memcpy(&u, &d, 8); esp_st64(M, a, u); }
static inline uint64_t esp_bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline double esp_from_bits(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }

static inline uint8_t esp_cmps(int32_t a, int32_t b, uint32_t so) { return (uint8_t)((a < b ? 8 : a > b ? 4 : 2) | so); }
static inline uint8_t esp_cmpu(uint32_t a, uint32_t b, uint32_t so) { return (uint8_t)((a < b ? 8 : a > b ? 4 : 2) | so); }
static inline uint8_t esp_cmpf(double a, double b) { return a < b ? 8 : a > b ? 4 : a == b ? 2 : 1; }
#define CRB(n) ((c->cr[(n) >> 2] >> (3 - ((n) & 3))) & 1)
static inline void esp_crset(ESP* c, int n, int v) { int s = 3 - (n & 3); c->cr[n >> 2] = (uint8_t)((c->cr[n >> 2] & ~(1 << s)) | (v & 1) << s); }
static inline uint32_t esp_mfcr(const ESP* c) { uint32_t v = 0; for (int i = 0; i < 8; ++i) v = v << 4 | c->cr[i]; return v; }
static inline uint32_t esp_rotl(uint32_t x, uint32_t n) { n &= 31; return n ? (x << n) | (x >> (32 - n)) : x; }
static inline double esp_sgl(double d) { return (double)(float)d; }
static inline double esp_ftoi(double v, int zero) {   /* fctiw(z): the integer in the low word */
    int32_t i;
    if (v != v) i = (int32_t)0x80000000u;
    else if (v >= 2147483647.0) i = 0x7FFFFFFF;
    else if (v <= -2147483648.0) i = (int32_t)0x80000000u;
    else i = (int32_t)(zero ? v : __builtin_rint(v));
    return esp_from_bits(0xFFF8000000000000ull | (uint32_t)i);
}

/* runtime services called by generated code */
void esp_call(ESP* c, uint32_t addr);        /* an indirect call or jump: the function at addr, the game's or an import */
void esp_trap(ESP* c, uint32_t at);
void esp_syscall(ESP* c, uint32_t at);
void esp_unimpl(ESP* c, uint32_t at, const char* what);
uint64_t esp_mftb(void);
uint32_t esp_mfspr(ESP* c, uint32_t spr, uint32_t at);
void esp_mtspr(ESP* c, uint32_t spr, uint32_t v, uint32_t at);
uint32_t esp_lwarx(ESP* c, uint32_t a);
int esp_stwcx(ESP* c, uint32_t a, uint32_t v);
/* psq_l / psq_st through a register other than GQR0 (bytes and half-words, scaled) */
void esp_psq_l(ESP* c, int fd, uint32_t a, int one, int gqr);
void esp_psq_st(ESP* c, int fs, uint32_t a, int one, int gqr);
double esp_fres(double b);
double esp_frsqrte(double b);

#ifdef __cplusplus
}
#endif
#endif
