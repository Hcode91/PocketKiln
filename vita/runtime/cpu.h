/* The guest CPU for PS Vita games: the iPhone runtime's ARMv7 CPU (ios/runtime/cpu.h) plus an exclusive
   monitor, since a Vita game's threads run at the same time: LDREX remembers the address and the value
   it read, and STREX succeeds only if the word still holds that value (a compare-and-swap). */
#pragma once
#define CPU_EXTRA_FIELDS uint32_t ex_addr; uint32_t stack_base; uint64_t ex_val; uint32_t stack_size; void *thread;
#include "../../ios/runtime/cpu.h"

#define VITA_EXCL(bits, T)                                                                      \
static inline uint32_t LDREX##bits(CPU *c, uint32_t a) {                                       \
    T v = __atomic_load_n((T *)(M + a), __ATOMIC_SEQ_CST); c->ex_addr = a; c->ex_val = v; return v; } \
static inline uint32_t STREX##bits(CPU *c, uint32_t a, uint32_t v) {                           \
    if (c->ex_addr != a) return 1;                                                             \
    c->ex_addr = 0xffffffffu; T old = (T)c->ex_val;                                            \
    return __atomic_compare_exchange_n((T *)(M + a), &old, (T)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1; }
VITA_EXCL(8, uint8_t)
VITA_EXCL(16, uint16_t)
VITA_EXCL(32, uint32_t)
static inline uint64_t LDREX64(CPU *c, uint32_t a) {
    uint64_t v = __atomic_load_n((uint64_t *)(M + a), __ATOMIC_SEQ_CST); c->ex_addr = a; c->ex_val = v; return v;
}
static inline uint32_t STREX64(CPU *c, uint32_t a, uint64_t v) {
    if (c->ex_addr != a) return 1;
    c->ex_addr = 0xffffffffu; uint64_t old = c->ex_val;
    return __atomic_compare_exchange_n((uint64_t *)(M + a), &old, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}
