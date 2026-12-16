/* The parts of the C++ library (libc++) newer games call into rather than carry: std::string and
 * std::wstring, the standard exception classes, and a few helpers.
 *
 * std::string is libc++'s 32-bit layout, as the game's inlined code expects (12 bytes):
 *   short: byte 0 = size << 1 (low bit clear), characters from byte 1 (wstring: from byte 4): up to 10 (wstring 1) and a NUL
 *   long:  word 0 = allocated count | 1, word 1 = size, word 2 = pointer to the characters */
#include "rt.h"
#include <time.h>
void rt_define_data(const char *name, uint32_t addr);

#define IMP(n) void IMP_##n(CPU *c)

typedef struct { int cs, so, min_cap; } Kind;   /* character size, where short characters start, short capacity */
static const Kind KC = {1, 1, 11}, KW = {4, 4, 2};   /* min_cap counts the NUL */

static int s_long(uint32_t s) { return M[s] & 1; }
static uint32_t s_size(uint32_t s) { return s_long(s) ? LD32(s + 4) : (uint32_t)(M[s] >> 1); }
static uint32_t s_cap(const Kind *k, uint32_t s) { return s_long(s) ? (LD32(s) & ~1u) - 1 : (uint32_t)k->min_cap - 1; }
static uint32_t s_data(const Kind *k, uint32_t s) { return s_long(s) ? LD32(s + 8) : s + (uint32_t)k->so; }
static void put_ch(const Kind *k, uint32_t a, uint32_t ch) { if (k->cs == 1) M[a] = (uint8_t)ch; else ST32(a, ch); }
static uint32_t get_ch(const Kind *k, uint32_t a) { return k->cs == 1 ? M[a] : LD32(a); }
static void set_size(const Kind *k, uint32_t s, uint32_t n) {
    if (s_long(s)) ST32(s + 4, n); else M[s] = (uint8_t)(n << 1);
    put_ch(k, s_data(k, s) + n * (uint32_t)k->cs, 0);
}
static uint32_t recommend(const Kind *k, uint32_t n) {
    if (n < (uint32_t)k->min_cap) return (uint32_t)k->min_cap - 1;
    uint32_t a = k->cs == 1 ? 16 : 4;   /* libc++ rounds the allocation to 16 bytes */
    return ((n + 1 + a - 1) & ~(a - 1)) - 1;
}
/* makes room for n characters, keeping the current ones */
static void reserve_to(const Kind *k, uint32_t s, uint32_t n) {
    if (n <= s_cap(k, s)) return;
    uint32_t cap = recommend(k, n), sz = s_size(s), old = s_data(k, s), was_long = s_long(s);
    uint32_t p = gmalloc((cap + 1) * (uint32_t)k->cs);
    memcpy(M + p, M + old, (sz + 1) * (uint32_t)k->cs);
    if (was_long) gfree(old);
    ST32(s, (cap + 1) | 1); ST32(s + 4, sz); ST32(s + 8, p);
}
static void s_init(const Kind *k, uint32_t s, uint32_t src, uint32_t n, uint32_t reserve) {
    memset(M + s, 0, 12);
    if (reserve < n) reserve = n;
    if (reserve > (uint32_t)k->min_cap - 1) {
        uint32_t cap = recommend(k, reserve), p = gmalloc((cap + 1) * (uint32_t)k->cs);
        ST32(s, (cap + 1) | 1); ST32(s + 8, p);
    }
    if (n && src) memmove(M + s_data(k, s), M + src, n * (uint32_t)k->cs);
    set_size(k, s, n);
}
static void s_free(const Kind *k, uint32_t s) { if (s_long(s)) gfree(s_data(k, s)); (void)k; }
/* replaces [pos, pos+n1) with n2 characters from src (or n2 copies of ch when src is 0) */
static void s_replace(const Kind *k, uint32_t s, uint32_t pos, uint32_t n1, uint32_t src, uint32_t n2, uint32_t ch) {
    uint32_t sz = s_size(s);
    if (pos > sz) pos = sz;
    if (n1 > sz - pos) n1 = sz - pos;
    uint32_t cs = (uint32_t)k->cs;
    /* the source may be inside the string: take a copy first */
    uint8_t *tmp = NULL;
    if (src && n2) { tmp = malloc(n2 * cs); memcpy(tmp, M + src, n2 * cs); }
    uint32_t nsz = sz - n1 + n2;
    reserve_to(k, s, nsz);
    uint32_t d = s_data(k, s);
    memmove(M + d + (pos + n2) * cs, M + d + (pos + n1) * cs, (sz - pos - n1) * cs);
    if (tmp) { memcpy(M + d + pos * cs, tmp, n2 * cs); free(tmp); }
    else for (uint32_t i = 0; i < n2; i++) put_ch(k, d + (pos + i) * cs, ch);
    set_size(k, s, nsz);
}
static uint32_t cstrlen(uint32_t p) { return (uint32_t)strlen((const char *)M + p); }

#define STR_(x) __ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE##x
#define KSTR_(x) __ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE##x
#define WSTR_(x) __ZNSt3__112basic_stringIwNS_11char_traitsIwEENS_9allocatorIwEEE##x
#define I(n) IMP(n)

I(STR_(6__initEPKcm)) { s_init(&KC, ARG(c, 0), ARG(c, 1), ARG(c, 2), 0); }
I(STR_(6__initEPKcmm)) { s_init(&KC, ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3)); }
I(STR_(6__initEmc)) { uint32_t s = ARG(c, 0); s_init(&KC, s, 0, 0, ARG(c, 1)); s_replace(&KC, s, 0, 0, 0, ARG(c, 1), ARG(c, 2) & 0xff); }
I(STR_(C1ERKS5_)) { uint32_t o = ARG(c, 1); s_init(&KC, ARG(c, 0), s_data(&KC, o), s_size(o), 0); RET(c, ARG(c, 0)); }
I(STR_(C1ERKS5_mmRKS4_)) {   /* (this, str, pos, n, alloc) */
    uint32_t o = ARG(c, 1), pos = ARG(c, 2), n = ARG(c, 3), sz = s_size(o);
    if (pos > sz) rt_fatal(c, "std::string: substring position %u past the end (%u)", pos, sz);
    if (n > sz - pos) n = sz - pos;
    s_init(&KC, ARG(c, 0), s_data(&KC, o) + pos, n, 0); RET(c, ARG(c, 0));
}
I(STR_(D1Ev)) { s_free(&KC, ARG(c, 0)); RET(c, ARG(c, 0)); }
I(STR_(aSERKS5_)) { uint32_t s = ARG(c, 0), o = ARG(c, 1); if (s != o) s_replace(&KC, s, 0, s_size(s), s_data(&KC, o), s_size(o), 0); RET(c, s); }
I(STR_(aSEc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, 0, s_size(s), 0, 1, ARG(c, 1) & 0xff); RET(c, s); }
I(STR_(6appendEPKc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, s_size(s), 0, ARG(c, 1), cstrlen(ARG(c, 1)), 0); RET(c, s); }
I(STR_(6appendEPKcm)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, s_size(s), 0, ARG(c, 1), ARG(c, 2), 0); RET(c, s); }
I(STR_(6appendEmc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, s_size(s), 0, 0, ARG(c, 1), ARG(c, 2) & 0xff); RET(c, s); }
I(STR_(6assignEPKc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, 0, s_size(s), ARG(c, 1), cstrlen(ARG(c, 1)), 0); RET(c, s); }
I(STR_(6assignEPKcm)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, 0, s_size(s), ARG(c, 1), ARG(c, 2), 0); RET(c, s); }
I(STR_(6insertEmPKc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), 0, ARG(c, 2), cstrlen(ARG(c, 2)), 0); RET(c, s); }
I(STR_(6insertEmPKcm)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), 0, ARG(c, 2), ARG(c, 3), 0); RET(c, s); }
I(STR_(6insertEmmc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), 0, 0, ARG(c, 2), ARG(c, 3) & 0xff); RET(c, s); }
I(STR_(5eraseEmm)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), ARG(c, 2), 0, 0, 0); RET(c, s); }
I(STR_(7replaceEmmPKc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), ARG(c, 2), ARG(c, 3), cstrlen(ARG(c, 3)), 0); RET(c, s); }
I(STR_(7replaceEmmPKcm)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4), 0); RET(c, s); }
I(STR_(6resizeEmc)) {
    uint32_t s = ARG(c, 0), n = ARG(c, 1), sz = s_size(s);
    if (n > sz) s_replace(&KC, s, sz, 0, 0, n - sz, ARG(c, 2) & 0xff); else set_size(&KC, s, n);
}
I(STR_(7reserveEm)) { reserve_to(&KC, ARG(c, 0), ARG(c, 1)); }
I(STR_(9push_backEc)) { uint32_t s = ARG(c, 0); s_replace(&KC, s, s_size(s), 0, 0, 1, ARG(c, 1) & 0xff); }
I(STR_(2atEm)) { uint32_t s = ARG(c, 0); if (ARG(c, 1) >= s_size(s)) rt_fatal(c, "std::string::at(%u) past the end", ARG(c, 1)); RET(c, s_data(&KC, s) + ARG(c, 1)); }
I(KSTR_(2atEm)) { uint32_t s = ARG(c, 0); if (ARG(c, 1) >= s_size(s)) rt_fatal(c, "std::string::at(%u) past the end", ARG(c, 1)); RET(c, s_data(&KC, s) + ARG(c, 1)); }
/* __grow_by(old_cap, delta_cap, old_sz, n_copy, n_del, n_add): a bigger buffer keeping the first n_copy
 * characters and the tail after n_del, with room for n_add between; the caller writes those and the size */
I(STR_(9__grow_byEmmmmmm)) {
    uint32_t s = ARG(c, 0), old_cap = ARG(c, 1), delta = ARG(c, 2), old_sz = ARG(c, 3);
    uint32_t n_copy = ARG(c, 4), n_del = ARG(c, 5), n_add = ARG(c, 6);
    uint32_t old = s_data(&KC, s), was_long = s_long(s);
    uint32_t cap = recommend(&KC, old_cap + delta > 2 * old_cap ? old_cap + delta : 2 * old_cap);
    uint32_t p = gmalloc(cap + 1);
    if (n_copy) memcpy(M + p, M + old, n_copy);
    uint32_t tail = old_sz - n_del - n_copy;
    if (tail) memcpy(M + p + n_copy + n_add, M + old + n_copy + n_del, tail);
    if (was_long) gfree(old);
    ST32(s, (cap + 1) | 1); ST32(s + 8, p);
}
I(KSTR_(4findEcm)) {
    uint32_t s = ARG(c, 0), ch = ARG(c, 1) & 0xff, pos = ARG(c, 2), sz = s_size(s), d = s_data(&KC, s);
    for (uint32_t i = pos; i < sz; i++) if (M[d + i] == ch) { RET(c, i); return; }
    RET(c, 0xffffffffu);
}
I(KSTR_(5rfindEcm)) {
    uint32_t s = ARG(c, 0), ch = ARG(c, 1) & 0xff, pos = ARG(c, 2), sz = s_size(s), d = s_data(&KC, s);
    if (!sz) { RET(c, 0xffffffffu); return; }
    if (pos >= sz) pos = sz - 1;
    for (uint32_t i = pos + 1; i-- > 0;) if (M[d + i] == ch) { RET(c, i); return; }
    RET(c, 0xffffffffu);
}
static int cmp_n(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
    uint32_t n = an < bn ? an : bn;
    int r = memcmp(M + a, M + b, n);
    if (r) return r < 0 ? -1 : 1;
    return an < bn ? -1 : an > bn ? 1 : 0;
}
I(KSTR_(7compareEPKc)) { uint32_t s = ARG(c, 0); RET(c, (uint32_t)cmp_n(s_data(&KC, s), s_size(s), ARG(c, 1), cstrlen(ARG(c, 1)))); }
static uint32_t sub_cmp(CPU *c, uint32_t s, uint32_t pos, uint32_t n1, uint32_t p, uint32_t n2) {
    uint32_t sz = s_size(s);
    if (pos > sz) rt_fatal(c, "std::string::compare: position %u past the end", pos);
    if (n1 > sz - pos) n1 = sz - pos;
    return (uint32_t)cmp_n(s_data(&KC, s) + pos, n1, p, n2);
}
I(KSTR_(7compareEmmPKc)) { RET(c, sub_cmp(c, ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), cstrlen(ARG(c, 3)))); }
I(KSTR_(7compareEmmPKcm)) { RET(c, sub_cmp(c, ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), ARG(c, 4))); }

I(WSTR_(6__initEPKwm)) { s_init(&KW, ARG(c, 0), ARG(c, 1), ARG(c, 2), 0); }
I(WSTR_(9push_backEw)) { uint32_t s = ARG(c, 0); s_replace(&KW, s, s_size(s), 0, 0, 1, ARG(c, 1)); }
I(WSTR_(C1ERKS5_)) { uint32_t o = ARG(c, 1); s_init(&KW, ARG(c, 0), s_data(&KW, o), s_size(o), 0); RET(c, ARG(c, 0)); }
I(WSTR_(D1Ev)) { s_free(&KW, ARG(c, 0)); RET(c, ARG(c, 0)); }
I(WSTR_(aSERKS5_)) { uint32_t s = ARG(c, 0), o = ARG(c, 1); if (s != o) s_replace(&KW, s, 0, s_size(s), s_data(&KW, o), s_size(o), 0); RET(c, s); }

/* std::to_string: the result (a std::string) is returned through r0 */
static void to_string_fmt(CPU *c, const char *fmt, uint32_t v) {
    char b[32]; int n = snprintf(b, sizeof b, fmt, v);
    uint32_t t = gstrdup(b); s_init(&KC, ARG(c, 0), t, (uint32_t)n, 0); gfree(t);
}
IMP(__ZNSt3__19to_stringEi) { to_string_fmt(c, "%d", ARG(c, 1)); }
IMP(__ZNSt3__19to_stringEj) { to_string_fmt(c, "%u", ARG(c, 1)); }
IMP(__ZNSt3__19to_stringEl) { to_string_fmt(c, "%d", ARG(c, 1)); }

/* ------------------------------------------------------------------ errors: what() strings live at +4 */
static void err_init(uint32_t self, const char *msg) { ST32(self + 4, gstrdup(msg)); }
IMP(__ZNSt11logic_errorC2EPKc) { err_init(ARG(c, 0), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
IMP(__ZNSt11logic_errorC2ERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE) {
    uint32_t s = ARG(c, 1); uint32_t n = s_size(s), g = gmalloc(n + 1);
    memcpy(M + g, M + s_data(&KC, s), n); M[g + n] = 0; ST32(ARG(c, 0) + 4, g); RET(c, ARG(c, 0));
}
IMP(__ZNSt13runtime_errorC1EPKc) { err_init(ARG(c, 0), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
IMP(__ZNSt13runtime_errorC2EPKc) { err_init(ARG(c, 0), STR(ARG(c, 1))); RET(c, ARG(c, 0)); }
IMP(__ZNSt13runtime_errorC2ERKS_) { ST32(ARG(c, 0) + 4, LD32(ARG(c, 1) + 4)); RET(c, ARG(c, 0)); }
IMP(__ZNSt13runtime_errorD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt13runtime_errorD2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt12length_errorD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt13bad_exceptionD2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt9bad_allocC1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt9bad_allocC2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt9bad_allocD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt9bad_allocD2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt9exceptionD2Ev) { RET(c, ARG(c, 0)); }
static uint32_t const_str(const char *s) { static uint32_t cache[8]; static const char *keys[8]; for (int i = 0; i < 8; i++) { if (keys[i] == s) return cache[i]; if (!keys[i]) { keys[i] = s; return cache[i] = gstrdup(s); } } return gstrdup(s); }
IMP(__ZNKSt11logic_error4whatEv) { RET(c, LD32(ARG(c, 0) + 4)); }
IMP(__ZNKSt13runtime_error4whatEv) { RET(c, LD32(ARG(c, 0) + 4)); }
IMP(__ZNKSt13bad_exception4whatEv) { RET(c, const_str("std::bad_exception")); }
IMP(__ZNKSt9bad_alloc4whatEv) { RET(c, const_str("std::bad_alloc")); }
IMP(__ZNKSt9exception4whatEv) { RET(c, const_str("std::exception")); }
IMP(__ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv) { rt_fatal(c, "std::vector: length_error (from %08x)", c->r[14]); }
IMP(__ZNKSt3__120__vector_base_commonILb1EE20__throw_out_of_rangeEv) { rt_fatal(c, "std::vector: out_of_range (from %08x)", c->r[14]); }
IMP(__ZNKSt3__121__basic_string_commonILb1EE20__throw_length_errorEv) { rt_fatal(c, "std::string: length_error (from %08x)", c->r[14]); }
IMP(__ZNKSt3__121__basic_string_commonILb1EE20__throw_out_of_rangeEv) { rt_fatal(c, "std::string: out_of_range (from %08x)", c->r[14]); }
IMP(__ZNSt3__120__throw_system_errorEiPKc) { rt_fatal(c, "std::system_error %d: %s (from %08x)", (int)ARG(c, 0), STR(ARG(c, 1)), c->r[14]); }

/* ------------------------------------------------------------------ small helpers */
IMP(__ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILx1ELx1000000000EEEEE) {
    int64_t ns = (int64_t)(LD32(ARG(c, 0)) | (uint64_t)LD32(ARG(c, 0) + 4) << 32);
    if (ns > 0) { struct timespec t = {(time_t)(ns / 1000000000), (long)(ns % 1000000000)}; nanosleep(&t, NULL); }
}
IMP(__ZNSt3__112__next_primeEm) {   /* the next prime >= n (hash table sizes) */
    uint32_t n = ARG(c, 0); if (n < 2) { RET(c, 2); return; }
    for (;; n++) { int p = 1; for (uint32_t d = 2; d * d <= n; d++) if (n % d == 0) { p = 0; break; } if (p) { RET(c, n); return; } }
}
IMP(__ZNSt3__113random_deviceC1ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE) { RET(c, ARG(c, 0)); }
IMP(__ZNSt3__113random_deviceD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt3__113random_deviceclEv) { RET(c, ((uint32_t)rand() << 16) ^ (uint32_t)rand()); }

/* ------------------------------------------------------------------ shared_ptr's control block
 * __shared_weak_count: {vtable, shared owners - 1, weak owners - 1}; vtable: D1, D0, __on_zero_shared,
 * __get_deleter, __on_zero_shared_weak */
static uint32_t *aw(uint32_t a) { return (uint32_t *)(M + a); }
#define SWC(x) __ZNSt3__119__shared_weak_count##x
static void release_weak(CPU *c, uint32_t t) {
    if (__atomic_load_n(aw(t + 8), __ATOMIC_ACQUIRE) == 0 || (int32_t)__atomic_sub_fetch(aw(t + 8), 1, __ATOMIC_ACQ_REL) == -1)
        call_guest4(c, LD32(LD32(t) + 16), t, 0, 0, 0);
}
I(SWC(12__add_sharedEv)) { __atomic_add_fetch(aw(ARG(c, 0) + 4), 1, __ATOMIC_RELAXED); }
I(SWC(10__add_weakEv)) { __atomic_add_fetch(aw(ARG(c, 0) + 8), 1, __ATOMIC_RELAXED); }
I(SWC(16__release_sharedEv)) {
    uint32_t t = ARG(c, 0);
    if ((int32_t)__atomic_sub_fetch(aw(t + 4), 1, __ATOMIC_ACQ_REL) == -1) {
        call_guest4(c, LD32(LD32(t) + 8), t, 0, 0, 0);
        release_weak(c, t);
    }
}
I(SWC(14__release_weakEv)) { release_weak(c, ARG(c, 0)); }
I(SWC(4lockEv)) {
    uint32_t t = ARG(c, 0), n = __atomic_load_n(aw(t + 4), __ATOMIC_RELAXED);
    while (n != 0xffffffffu) if (__atomic_compare_exchange_n(aw(t + 4), &n, n + 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { RET(c, t); return; }
    RET(c, 0);
}
I(SWC(D2Ev)) { RET(c, ARG(c, 0)); }
IMP(__ZNKSt3__119__shared_weak_count13__get_deleterERKSt9type_info) { RET(c, 0); }

/* ------------------------------------------------------------------ sorting (instantiated in the library for these types) */
static int cmp_s8(const void *a, const void *b) { return *(const int8_t *)a - *(const int8_t *)b; }
static int cmp_u8(const void *a, const void *b) { return *(const uint8_t *)a - *(const uint8_t *)b; }
static int cmp_s32(const void *a, const void *b) { int32_t x = *(const int32_t *)a, y = *(const int32_t *)b; return x < y ? -1 : x > y; }
IMP(__ZNSt3__16__sortIRNS_6__lessIccEEPcEEvT0_S5_T_) { qsort(PTR(ARG(c, 0)), ARG(c, 1) - ARG(c, 0), 1, cmp_s8); }
IMP(__ZNSt3__16__sortIRNS_6__lessIhhEEPhEEvT0_S5_T_) { qsort(PTR(ARG(c, 0)), ARG(c, 1) - ARG(c, 0), 1, cmp_u8); }
IMP(__ZNSt3__16__sortIRNS_6__lessIllEEPlEEvT0_S5_T_) { qsort(PTR(ARG(c, 0)), (ARG(c, 1) - ARG(c, 0)) / 4, 4, cmp_s32); }

/* ------------------------------------------------------------------ clocks: time_points come back through r0 */
static void put64(uint32_t a, int64_t v) { ST32(a, (uint32_t)v); ST32(a + 4, (uint32_t)((uint64_t)v >> 32)); }
IMP(__ZNSt3__16chrono12steady_clock3nowEv) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); put64(ARG(c, 0), (int64_t)t.tv_sec * 1000000000 + t.tv_nsec); }
IMP(__ZNSt3__16chrono12system_clock3nowEv) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); put64(ARG(c, 0), (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000); }
IMP(__ZNSt3__16chrono12system_clock9to_time_tERKNS0_10time_pointIS1_NS0_8durationIxNS_5ratioILx1ELx1000000EEEEEEE) {
    int64_t us = (int64_t)(LD32(ARG(c, 0)) | (uint64_t)LD32(ARG(c, 0) + 4) << 32); RET(c, (uint32_t)(us / 1000000));
}

/* ------------------------------------------------------------------ odds and ends */
IMP(__ZNSt3__18__rs_getEv) { RET(c, 0); }
IMP(__ZNSt3__112__rs_defaultD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt3__112__rs_defaultclEv) { RET(c, ((uint32_t)rand() << 16) ^ (uint32_t)rand()); }
IMP(__ZNSt12out_of_rangeD1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt12out_of_rangeD2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt8bad_castC2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt8bad_castD2Ev) { RET(c, ARG(c, 0)); }
IMP(__ZnwmRKSt9nothrow_t) { RET(c, gmalloc(ARG(c, 0) ? ARG(c, 0) : 1)); }
IMP(__ZnamRKSt9nothrow_t) { RET(c, gmalloc(ARG(c, 0) ? ARG(c, 0) : 1)); }
IMP(__ZSt9terminatev) { rt_fatal(c, "std::terminate (from %08x)", c->r[14]); }
IMP(__ZNSt3__120__get_collation_nameEPKc) { RET(c, 0); }

/* typeinfo objects {vtable, name} and vtables for the standard exceptions (thrown types get reported by name) */
void stdcxx_setup(void);   /* stdcxx.c: GNU libstdc++, for games from the iOS 3 SDK */
void cxx_setup(void) {
    stdcxx_setup();
    static const char *const ti[][2] = {{"__ZTISt12length_error", "St12length_error"}, {"__ZTISt13bad_exception", "St13bad_exception"},
        {"__ZTISt13runtime_error", "St13runtime_error"}, {"__ZTISt9bad_alloc", "St9bad_alloc"}, {"__ZTISt9exception", "St9exception"},
        {"__ZTISt12out_of_range", "St12out_of_range"}, {"__ZTISt11logic_error", "St11logic_error"}};
    for (unsigned i = 0; i < sizeof ti / sizeof *ti; i++) { uint32_t t = gcalloc(1, 16); ST32(t + 4, gstrdup(ti[i][1])); rt_define_data(ti[i][0], t); }
    static const char *const vt[] = {"__ZTVSt12length_error", "__ZTVSt12out_of_range", "__ZTVSt13runtime_error", "__ZTVSt11logic_error"};
    for (unsigned i = 0; i < sizeof vt / sizeof *vt; i++) rt_define_data(vt[i], gcalloc(1, 64));
    /* locale facet ids and std::nothrow: objects that only need an address */
    static const char *const objs[] = {"__ZSt7nothrow"};   /* (the facet ids are streams.c's) */
    for (unsigned i = 0; i < sizeof objs / sizeof *objs; i++) rt_define_data(objs[i], gcalloc(1, 16));
}
