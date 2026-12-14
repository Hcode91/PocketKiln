/* libc++ iostreams and locales for newer games: the library half of the stream classes the game builds
 * inline. Laid out as libc++ does on 32-bit ARM, because the game's own code reads these fields:
 *
 *   ios_base (72 bytes): vtable, fmtflags +4, precision +8, width +12, rdstate +16, exceptions +20,
 *                        rdbuf +24, locale +28, callbacks and arrays +32..+68
 *   basic_ios<char>:     ios_base, tie +72, fill +76
 *   basic_streambuf:     vtable, locale +4, eback +8, gptr +12, egptr +16, pbase +20, pptr +24, epptr +28
 *     its vtable: D1, D0, imbue, setbuf, seekoff, seekpos, sync, showmanyc, xsgetn, underflow, uflow,
 *     pbackfail, xsputn, overflow
 *   istream:             vtable, gcount +4, basic_ios virtual base (found from the vtable's vbase offset)
 *   ostream:             vtable, basic_ios virtual base
 *
 * A locale is a pointer to a table here: {magic, count, (id, facet) pairs}. Facets the game asks for
 * (ctype, numpunct, collate, codecvt, time_put) are native objects with vtables of native functions; a facet's
 * vtable begins D1, D0, __on_zero_shared, then its own virtual functions. */
#include "rt.h"
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <errno.h>
void rt_define_data(const char *name, uint32_t addr);

#define IMP(n) void IMP_##n(CPU *c)
#define I(n) IMP(n)

enum { GOOD = 0, BAD = 1, EOFB = 2, FAIL = 4 };
enum { F_BOOLALPHA = 1, F_DEC = 2, F_FIXED = 4, F_HEX = 8, F_INTERNAL = 16, F_LEFT = 32, F_OCT = 64, F_RIGHT = 128,
       F_SCIENTIFIC = 256, F_SHOWBASE = 512, F_SHOWPOINT = 1024, F_SHOWPOS = 2048, F_SKIPWS = 4096, F_UNITBUF = 8192,
       F_UPPERCASE = 16384 };
#define EOF_ 0xffffffffu

/* ------------------------------------------------------------------ calling the game's virtual functions */
static uint32_t vcall(CPU *c, uint32_t obj, uint32_t slot_off, int n, const uint32_t *a) {
    uint32_t fn = LD32(LD32(obj) + slot_off);
    uint32_t save[4] = {c->r[0], c->r[1], c->r[2], c->r[3]}, sp = c->r[13];
    uint32_t w[8]; w[0] = obj; for (int i = 0; i < n && i < 7; i++) w[1 + i] = a[i];
    int total = n + 1;
    if (total > 4) {
        c->r[13] = (sp - 4 * (uint32_t)(total - 4)) & ~7u;
        for (int i = 4; i < total; i++) ST32(c->r[13] + 4 * (uint32_t)(i - 4), w[i]);
    }
    for (int i = 0; i < 4; i++) c->r[i] = i < total ? w[i] : 0;
    call_guest(c, fn);
    uint32_t r = c->r[0];
    c->r[13] = sp; c->r[1] = save[1]; c->r[2] = save[2]; c->r[3] = save[3]; (void)save[0];
    return r;
}
/* streambuf operations, with the inline fast paths libc++ has */
static uint32_t sb_sgetc(CPU *c, uint32_t sb) {
    uint32_t g = LD32(sb + 12), e = LD32(sb + 16);
    if (g < e) return M[g];
    return vcall(c, sb, 36, 0, NULL);                       /* underflow */
}
static uint32_t sb_sbumpc(CPU *c, uint32_t sb) {
    uint32_t g = LD32(sb + 12), e = LD32(sb + 16);
    if (g < e) { ST32(sb + 12, g + 1); return M[g]; }
    return vcall(c, sb, 40, 0, NULL);                       /* uflow */
}
static uint32_t sb_sputn(CPU *c, uint32_t sb, const char *s, uint32_t n) {
    if (!n) return 0;
    uint32_t p = LD32(sb + 24), e = LD32(sb + 28);
    if (p + n <= e && p) { memcpy(M + p, s, n); ST32(sb + 24, p + n); return n; }
    uint32_t g = gmalloc(n); memcpy(M + g, s, n);
    uint32_t a[2] = {g, n};
    uint32_t r = vcall(c, sb, 48, 2, a);                    /* xsputn */
    gfree(g);
    return r;
}

/* ------------------------------------------------------------------ the ios of a stream */
static uint32_t ios_of(uint32_t stream) { return stream + LD32(LD32(stream) - 12); }   /* virtual base offset */
static void ios_setstate(CPU *c, uint32_t ios, uint32_t bits) {
    uint32_t st = LD32(ios + 16) | bits;
    if (!LD32(ios + 24)) st |= BAD;
    ST32(ios + 16, st);
    if (st & LD32(ios + 20)) rt_fatal(c, "a C++ stream raised an exception (state %x)", st);
}

/* ------------------------------------------------------------------ locales and facets */
#define LOC_MAGIC 0x4c4f4349u
#define LOC_SLOTS 24
static uint32_t classic_imp, classic_locale;
static uint32_t id_next = 1;
static uint32_t id_value(uint32_t id) {          /* locale::id {once flag, id}: numbered on first use */
    if (!LD32(id + 4)) ST32(id + 4, id_next++);
    return LD32(id + 4);
}
static uint32_t imp_new(uint32_t from) {
    uint32_t imp = gcalloc(1, 8 + 8 * LOC_SLOTS);
    ST32(imp, LOC_MAGIC);
    if (from) memcpy(M + imp + 4, M + from + 4, 4 + 8 * LOC_SLOTS);
    return imp;
}
static void imp_put(uint32_t imp, uint32_t idv, uint32_t facet) {
    uint32_t n = LD32(imp + 4);
    for (uint32_t i = 0; i < n; i++) if (LD32(imp + 8 + 8 * i) == idv) { ST32(imp + 12 + 8 * i, facet); return; }
    if (n < LOC_SLOTS) { ST32(imp + 8 + 8 * n, idv); ST32(imp + 12 + 8 * n, facet); ST32(imp + 4, n + 1); }
}
static uint32_t imp_get(uint32_t imp, uint32_t idv) {
    if (!imp || LD32(imp) != LOC_MAGIC) imp = classic_imp;
    uint32_t n = LD32(imp + 4);
    for (uint32_t i = 0; i < n; i++) if (LD32(imp + 8 + 8 * i) == idv) return LD32(imp + 12 + 8 * i);
    if (imp != classic_imp) return imp_get(classic_imp, idv);
    return 0;
}

/* native facets: {vtable, refs, ...}; their vtables hold native functions */
static uint32_t vtable_of(int n, GuestFn *fns, const char *name) {
    uint32_t t = gcalloc(1, 8 + 4 * (uint32_t)n);
    for (int i = 0; i < n; i++) ST32(t + 8 + 4 * (uint32_t)i, fns[i] ? native_address(fns[i], name) : 0);
    return t + 8;
}
static void f_dtor(CPU *c) { (void)c; }
static void f_dtor_delete(CPU *c) { (void)c; }   /* the shared facets live for good */
/* ctype<char>: {vtable, refs, mask table, del}; vtable: D1, D0, __on_zero_shared, toupper, toupper[], tolower, tolower[],
 * widen, widen[], narrow, narrow[] */
static void ct_toupper(CPU *c) { c->r[0] = (uint32_t)toupper((int)(int8_t)c->r[1]) & 0xff; }
static void ct_toupper_r(CPU *c) { for (uint32_t p = c->r[1]; p < c->r[2]; p++) M[p] = (uint8_t)toupper(M[p]); c->r[0] = c->r[2]; }
static void ct_tolower(CPU *c) { c->r[0] = (uint32_t)tolower((int)(int8_t)c->r[1]) & 0xff; }
static void ct_tolower_r(CPU *c) { for (uint32_t p = c->r[1]; p < c->r[2]; p++) M[p] = (uint8_t)tolower(M[p]); c->r[0] = c->r[2]; }
static void ct_widen(CPU *c) { c->r[0] = c->r[1] & 0xff; }
static void ct_widen_r(CPU *c) { memmove(M + c->r[3], M + c->r[1], c->r[2] - c->r[1]); c->r[0] = c->r[2]; }
static void ct_narrow(CPU *c) { c->r[0] = c->r[1] & 0xff; }
static void ct_narrow_r(CPU *c) { uint32_t to = LD32(c->r[13]); memmove(M + to, M + c->r[1], c->r[2] - c->r[1]); c->r[0] = c->r[2]; }
/* numpunct<char>: D1, D0, decimal_point, thousands_sep, grouping (string), truename, falsename */
static void np_point(CPU *c) { c->r[0] = '.'; }
static void np_sep(CPU *c) { c->r[0] = ','; }
static void str_put(uint32_t s, const char *v) {   /* a short std::string */
    size_t n = strlen(v); memset(M + s, 0, 12); M[s] = (uint8_t)(n << 1); memcpy(M + s + 1, v, n);
}
static void np_grouping(CPU *c) { str_put(c->r[0], ""); }    /* (result, this) */
static void np_true(CPU *c) { str_put(c->r[0], "true"); }
static void np_false(CPU *c) { str_put(c->r[0], "false"); }
/* collate<char>: D1, D0, compare, transform (string), hash */
static void co_compare(CPU *c) {   /* (this, lo1, hi1, lo2, hi2) */
    uint32_t a = c->r[1], ae = c->r[2], b = c->r[3], be = LD32(c->r[13]);
    uint32_t n1 = ae - a, n2 = be - b, n = n1 < n2 ? n1 : n2;
    int r = memcmp(M + a, M + b, n);
    c->r[0] = r < 0 ? (uint32_t)-1 : r > 0 ? 1 : n1 < n2 ? (uint32_t)-1 : n1 > n2;
}
static void co_transform(CPU *c) {   /* (result, this, lo, hi) */
    uint32_t r = c->r[0], lo = c->r[2], hi = c->r[3], n = hi - lo;
    memset(M + r, 0, 12);
    if (n <= 10) { M[r] = (uint8_t)(n << 1); memcpy(M + r + 1, M + lo, n); }
    else { uint32_t cap = (n + 16) & ~15u, p = gmalloc(cap); memcpy(M + p, M + lo, n); M[p + n] = 0; ST32(r, cap | 1); ST32(r + 4, n); ST32(r + 8, p); }
}
static void co_hash(CPU *c) { uint32_t h = 0; for (uint32_t p = c->r[1]; p < c->r[2]; p++) h = h * 31 + M[p]; c->r[0] = h; }
/* codecvt<char, char>: everything is "no conversion" */
/* do_out / do_in (this, state, from, from_end, &from_next, to, to_end, &to_next): nothing converted,
   so both "next" pointers stay at the start, as libc++ does */
static void cc_out(CPU *c) {
    if (ARG(c, 4)) ST32(ARG(c, 4), ARG(c, 2));
    if (ARG(c, 7)) ST32(ARG(c, 7), ARG(c, 5));
    c->r[0] = 3;
}
/* do_unshift (this, state, to, to_end, &to_next) */
static void cc_unshift(CPU *c) { if (ARG(c, 4)) ST32(ARG(c, 4), ARG(c, 2)); c->r[0] = 3; }
static void cc_true(CPU *c) { c->r[0] = 1; }
static void cc_zero(CPU *c) { c->r[0] = 0; }
static void cc_one(CPU *c) { c->r[0] = 1; }
/* time_put<char>: D1, D0, do_put */
static uint32_t timeput_put_impl(CPU *c, uint32_t sb, uint32_t tm, const char *pat, size_t plen);

static uint32_t fac_ctype, fac_numpunct, fac_collate, fac_codecvt, fac_timeput;
static uint32_t id_ctype, id_numpunct, id_collate, id_codecvt, id_timeput;
static uint32_t make_facet(uint32_t vt, uint32_t extra) { uint32_t f = gcalloc(1, 16 + extra); ST32(f, vt); ST32(f + 4, 0x7fffffff); return f; }
static void tp_do_put(CPU *c);

void streams_setup(void) {
    /* every facet's vtable starts D1, D0, __on_zero_shared (from __shared_count) */
    GuestFn ct[] = {f_dtor, f_dtor_delete, f_dtor, ct_toupper, ct_toupper_r, ct_tolower, ct_tolower_r, ct_widen, ct_widen_r, ct_narrow, ct_narrow_r};
    GuestFn np[] = {f_dtor, f_dtor_delete, f_dtor, np_point, np_sep, np_grouping, np_true, np_false};
    GuestFn co[] = {f_dtor, f_dtor_delete, f_dtor, co_compare, co_transform, co_hash};
    /* codecvt: D1, D0, do_out, do_in, do_unshift, do_encoding, do_always_noconv, do_length, do_max_length */
    GuestFn cc[] = {f_dtor, f_dtor_delete, f_dtor, cc_out, cc_out, cc_unshift, cc_one, cc_true, cc_zero, cc_one};
    GuestFn tp[] = {f_dtor, f_dtor_delete, f_dtor, tp_do_put};
    fac_ctype = make_facet(vtable_of(11, ct, "ctype<char>"), 0);
    extern uint32_t rune_table_addr(void);
    ST32(fac_ctype + 8, rune_table_addr());          /* the classic table: _DefaultRuneLocale's __runetype */
    fac_numpunct = make_facet(vtable_of(8, np, "numpunct<char>"), 0);
    fac_collate = make_facet(vtable_of(6, co, "collate<char>"), 0);
    fac_codecvt = make_facet(vtable_of(10, cc, "codecvt<char>"), 0);
    fac_timeput = make_facet(vtable_of(4, tp, "time_put<char>"), 0);
    uint32_t ids = gcalloc(5, 8);
    id_ctype = ids; id_numpunct = ids + 8; id_collate = ids + 16; id_codecvt = ids + 24; id_timeput = ids + 32;
    rt_define_data("__ZNSt3__15ctypeIcE2idE", id_ctype);
    rt_define_data("__ZNSt3__18numpunctIcE2idE", id_numpunct);
    rt_define_data("__ZNSt3__17collateIcE2idE", id_collate);
    rt_define_data("__ZNSt3__17codecvtIcc11__mbstate_tE2idE", id_codecvt);
    rt_define_data("__ZNSt3__18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE", id_timeput);
    classic_imp = imp_new(0);
    imp_put(classic_imp, id_value(id_ctype), fac_ctype);
    imp_put(classic_imp, id_value(id_numpunct), fac_numpunct);
    imp_put(classic_imp, id_value(id_collate), fac_collate);
    imp_put(classic_imp, id_value(id_codecvt), fac_codecvt);
    imp_put(classic_imp, id_value(id_timeput), fac_timeput);
    classic_locale = gcalloc(1, 4); ST32(classic_locale, classic_imp);
    extern void streams_setup_cout(void); streams_setup_cout();
}

I(__ZNSt3__16localeC1Ev) { ST32(ARG(c, 0), classic_imp); RET(c, ARG(c, 0)); }
I(__ZNSt3__16localeC1ERKS0_) { ST32(ARG(c, 0), LD32(ARG(c, 1))); RET(c, ARG(c, 0)); }
I(__ZNSt3__16localeD1Ev) { RET(c, ARG(c, 0)); }
I(__ZNSt3__16localeaSERKS0_) { ST32(ARG(c, 0), LD32(ARG(c, 1))); RET(c, ARG(c, 0)); }
I(__ZNSt3__16locale7classicEv) { RET(c, classic_locale); }
I(__ZNKSt3__16locale4nameEv) { str_put(ARG(c, 0), "C"); }   /* (result, this) */
I(__ZNKSt3__16locale9has_facetERNS0_2idE) { RET(c, imp_get(LD32(ARG(c, 0)), id_value(ARG(c, 1))) != 0); }
I(__ZNKSt3__16locale9use_facetERNS0_2idE) {
    uint32_t f = imp_get(LD32(ARG(c, 0)), id_value(ARG(c, 1)));
    if (!f) rt_fatal(c, "std::use_facet: the locale has no facet with id %u (from %08x)", id_value(ARG(c, 1)), c->r[14]);
    RET(c, f);
}
I(__ZNSt3__16locale2id5__getEv) { RET(c, id_value(ARG(c, 0))); }
/* locale(const locale& other, Facet* f) installs f under id: (this, other, facet, id) */
I(__ZNSt3__16locale14__install_ctorERKS0_PNS0_5facetEl) {
    uint32_t imp = imp_new(LD32(ARG(c, 1)) && LD32(LD32(ARG(c, 1))) == LOC_MAGIC ? LD32(ARG(c, 1)) : classic_imp);
    if (ARG(c, 2)) imp_put(imp, ARG(c, 3), ARG(c, 2));
    ST32(ARG(c, 0), imp);
}
I(__ZNSt3__16locale5facet16__on_zero_sharedEv) { uint32_t f = ARG(c, 0); if (f) vcall(c, f, 4, 0, NULL); }   /* delete this (D0) */
I(__ZNSt3__16locale5facetD2Ev) { RET(c, ARG(c, 0)); }
I(__ZNSt3__17codecvtIwc11__mbstate_tEC2Em) { ST32(ARG(c, 0) + 4, ARG(c, 1) - 1); RET(c, ARG(c, 0)); }
I(__ZNSt3__17codecvtIwc11__mbstate_tED2Ev) { RET(c, ARG(c, 0)); }

/* __codecvt_utf8<wchar_t>: {vtable, refs, max code +8, mode +12}; results: ok 0, partial 1, error 2, noconv 3 */
#define CU(x) __ZNKSt3__114__codecvt_utf8IwE##x
I(CU(6do_outER11__mbstate_tPKwS5_RS5_PcS7_RS7_)) {   /* (this, state, frm, frm_end, &frm_nxt, to, to_end, &to_nxt) */
    uint32_t f = ARG(c, 2), fe = ARG(c, 3), fn = ARG(c, 4), t = ARG(c, 5), te = ARG(c, 6), tn = ARG(c, 7), r = 0;
    for (; f < fe; f += 4) {
        uint32_t u = LD32(f); uint8_t b[4]; int n;
        if (u < 0x80) { b[0] = (uint8_t)u; n = 1; }
        else if (u < 0x800) { b[0] = (uint8_t)(0xc0 | u >> 6); b[1] = (uint8_t)(0x80 | (u & 63)); n = 2; }
        else if (u < 0x10000) { b[0] = (uint8_t)(0xe0 | u >> 12); b[1] = (uint8_t)(0x80 | (u >> 6 & 63)); b[2] = (uint8_t)(0x80 | (u & 63)); n = 3; }
        else if (u < 0x110000) { b[0] = (uint8_t)(0xf0 | u >> 18); b[1] = (uint8_t)(0x80 | (u >> 12 & 63)); b[2] = (uint8_t)(0x80 | (u >> 6 & 63)); b[3] = (uint8_t)(0x80 | (u & 63)); n = 4; }
        else { r = 2; break; }
        if (t + (uint32_t)n > te) { r = 1; break; }
        memcpy(M + t, b, (size_t)n); t += (uint32_t)n;
    }
    ST32(fn, f); ST32(tn, t); RET(c, r);
}
I(CU(5do_inER11__mbstate_tPKcS5_RS5_PwS7_RS7_)) {
    uint32_t f = ARG(c, 2), fe = ARG(c, 3), fn = ARG(c, 4), t = ARG(c, 5), te = ARG(c, 6), tn = ARG(c, 7), r = 0;
    while (f < fe) {
        if (t + 4 > te) { r = 1; break; }
        uint8_t b = M[f]; uint32_t u; int n;
        if (b < 0x80) { u = b; n = 1; } else if (b >> 5 == 6) { u = b & 31; n = 2; } else if (b >> 4 == 14) { u = b & 15; n = 3; }
        else if (b >> 3 == 30) { u = b & 7; n = 4; } else { r = 2; break; }
        if (f + (uint32_t)n > fe) { r = 1; break; }
        for (int k = 1; k < n; k++) u = u << 6 | (M[f + (uint32_t)k] & 63);
        ST32(t, u); t += 4; f += (uint32_t)n;
    }
    ST32(fn, f); ST32(tn, t); RET(c, r);
}
I(CU(10do_unshiftER11__mbstate_tPcS4_RS4_)) { ST32(ARG(c, 4), ARG(c, 2)); RET(c, 3); }
I(CU(11do_encodingEv)) { RET(c, 0); }
I(CU(16do_always_noconvEv)) { RET(c, 0); }
I(CU(13do_max_lengthEv)) { RET(c, 4); }
I(CU(9do_lengthER11__mbstate_tPKcS5_m)) {   /* (this, state, frm, end, max) */
    uint32_t f = ARG(c, 2), e = ARG(c, 3), mx = ARG(c, 4), k = 0, s = f;
    while (f < e && k < mx) {
        uint8_t b = M[f]; uint32_t n = b < 0x80 ? 1 : b >> 5 == 6 ? 2 : b >> 4 == 14 ? 3 : 4;
        if (f + n > e) break;
        f += n; k++;
    }
    RET(c, f - s);
}

/* ------------------------------------------------------------------ ios_base and basic_ios */
I(__ZNSt3__18ios_base4initEPv) {
    uint32_t ios = ARG(c, 0), sb = ARG(c, 1);
    memset(M + ios + 4, 0, 68);
    ST32(ios + 24, sb);
    ST32(ios + 16, sb ? GOOD : BAD);
    ST32(ios + 4, F_SKIPWS | F_DEC);
    ST32(ios + 8, 6);
    ST32(ios + 28, classic_imp);
}
I(__ZNSt3__18ios_base5clearEj) {
    uint32_t ios = ARG(c, 0), st = ARG(c, 1) | (LD32(ios + 24) ? 0 : BAD);
    ST32(ios + 16, st);
    if (st & LD32(ios + 20)) rt_fatal(c, "a C++ stream raised an exception (state %x, from %08x)", st, c->r[14]);
}
I(__ZNKSt3__18ios_base6getlocEv) { ST32(ARG(c, 0), LD32(ARG(c, 1) + 28) ? LD32(ARG(c, 1) + 28) : classic_imp); }   /* (result, this) */
I(__ZNSt3__18ios_base5imbueERKNS_6localeE) {   /* (result, this, &locale): returns the old one */
    uint32_t ios = ARG(c, 1), old = LD32(ios + 28);
    ST32(ios + 28, LD32(ARG(c, 2)));
    ST32(ARG(c, 0), old ? old : classic_imp);
}
I(__ZNSt3__19basic_iosIcNS_11char_traitsIcEEED2Ev) { RET(c, ARG(c, 0)); }

/* ------------------------------------------------------------------ basic_streambuf: the defaults */
#define SB(x) __ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE##x
I(SB(C2Ev)) { uint32_t s = ARG(c, 0); ST32(s + 4, classic_imp); memset(M + s + 8, 0, 24); RET(c, s); }
I(SB(D2Ev)) { RET(c, ARG(c, 0)); }
I(SB(4syncEv)) { RET(c, 0); }
I(SB(5imbueERKNS_6localeE)) { }
I(SB(6setbufEPci)) { RET(c, ARG(c, 0)); }
I(SB(9showmanycEv)) { RET(c, 0); }
I(SB(8overflowEi)) { RET(c, EOF_); }
I(SB(9pbackfailEi)) { RET(c, EOF_); }
I(SB(5uflowEv)) {
    uint32_t sb = ARG(c, 0);
    if (vcall(c, sb, 36, 0, NULL) == EOF_) { RET(c, EOF_); return; }   /* underflow */
    uint32_t g = LD32(sb + 12); ST32(sb + 12, g + 1); RET(c, M[g]);
}
I(SB(6xsgetnEPci)) {
    uint32_t sb = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), i = 0;
    while (i < n) {
        uint32_t g = LD32(sb + 12), e = LD32(sb + 16);
        if (g < e) { uint32_t k = e - g < n - i ? e - g : n - i; memcpy(M + s + i, M + g, k); ST32(sb + 12, g + k); i += k; continue; }
        uint32_t ch = vcall(c, sb, 40, 0, NULL);   /* uflow */
        if (ch == EOF_) break;
        M[s + i++] = (uint8_t)ch;
    }
    RET(c, i);
}
I(SB(6xsputnEPKci)) {
    uint32_t sb = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), i = 0;
    while (i < n) {
        uint32_t p = LD32(sb + 24), e = LD32(sb + 28);
        if (p < e) { uint32_t k = e - p < n - i ? e - p : n - i; memcpy(M + p, M + s + i, k); ST32(sb + 24, p + k); i += k; continue; }
        uint32_t a = M[s + i];
        if (vcall(c, sb, 52, 1, &a) == EOF_) break;   /* overflow */
        i++;
    }
    RET(c, i);
}
/* seekoff / seekpos return an fpos (136 bytes: mbstate, then the 64-bit offset at +128) through r0 */
static void pos_fail(uint32_t ret) { memset(M + ret, 0, 136); ST32(ret + 128, 0xffffffffu); ST32(ret + 132, 0xffffffffu); }
I(SB(7seekoffExNS_8ios_base7seekdirEj)) { pos_fail(ARG(c, 0)); }
I(SB(7seekposENS_4fposI11__mbstate_tEEj)) { pos_fail(ARG(c, 0)); }

/* ------------------------------------------------------------------ ostream */
#define OS(x) __ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE##x
/* sentry {bool ok, ostream &os} */
I(OS(6sentryC1ERS3_)) {
    uint32_t s = ARG(c, 0), os = ARG(c, 1), ios = ios_of(os);
    ST32(s + 4, os);
    M[s] = LD32(ios + 16) == GOOD;
    RET(c, s);
}
I(OS(6sentryD1Ev)) { RET(c, ARG(c, 0)); }
/* writes s with the stream's width, fill and adjustment */
static void put_field(CPU *c, uint32_t os, const char *s, size_t n, int numeric) {
    uint32_t ios = ios_of(os), sb = LD32(ios + 24);
    if (LD32(ios + 16) != GOOD || !sb) { ios_setstate(c, ios, FAIL); return; }
    uint32_t fl = LD32(ios + 4), w = LD32(ios + 12), fill = LD32(ios + 76);
    if (fill == EOF_ || !fill) fill = ' ';
    char buf[512]; size_t k = 0;
    size_t pad = w > n ? w - n : 0;
    if (pad > 256) pad = 256;
    if (pad && (fl & F_LEFT)) { memcpy(buf, s, n < 255 ? n : 255); k = n < 255 ? n : 255; memset(buf + k, (int)fill, pad); k += pad; }
    else if (pad && (fl & F_INTERNAL) && numeric && n && (s[0] == '-' || s[0] == '+')) { buf[0] = s[0]; memset(buf + 1, (int)fill, pad); memcpy(buf + 1 + pad, s + 1, n - 1); k = n + pad; }
    else if (pad) { memset(buf, (int)fill, pad); memcpy(buf + pad, s, n < 255 ? n : 255); k = pad + (n < 255 ? n : 255); }
    else { if (sb_sputn(c, sb, s, (uint32_t)n) != n) ios_setstate(c, ios, BAD); ST32(ios + 12, 0); return; }
    if (sb_sputn(c, sb, buf, (uint32_t)k) != k) ios_setstate(c, ios, BAD);
    ST32(ios + 12, 0);
}
static void put_int(CPU *c, uint32_t os, int64_t v, int is_signed) {
    uint32_t fl = LD32(ios_of(os) + 4);
    char b[64]; int n;
    uint64_t u = (uint64_t)v;
    if (fl & F_HEX) n = snprintf(b, sizeof b, (fl & F_UPPERCASE) ? ((fl & F_SHOWBASE) && u ? "0X%llX" : "%llX") : ((fl & F_SHOWBASE) && u ? "0x%llx" : "%llx"), (unsigned long long)u);
    else if (fl & F_OCT) n = snprintf(b, sizeof b, (fl & F_SHOWBASE) && u ? "0%llo" : "%llo", (unsigned long long)u);
    else if (is_signed) n = snprintf(b, sizeof b, (fl & F_SHOWPOS) ? "%+lld" : "%lld", (long long)v);
    else n = snprintf(b, sizeof b, (fl & F_SHOWPOS) ? "+%llu" : "%llu", (unsigned long long)u);
    put_field(c, os, b, (size_t)n, 1);
    RET(c, os);
}
static void put_double(CPU *c, uint32_t os, double d) {
    uint32_t ios = ios_of(os), fl = LD32(ios + 4); int prec = (int)LD32(ios + 8);
    char fmt[16], *f = fmt, b[512];
    *f++ = '%'; if (fl & F_SHOWPOS) *f++ = '+'; if (fl & F_SHOWPOINT) *f++ = '#';
    uint32_t ff = fl & (F_FIXED | F_SCIENTIFIC);
    *f++ = '.'; *f++ = '*';
    *f++ = ff == F_FIXED ? 'f' : ff == F_SCIENTIFIC ? ((fl & F_UPPERCASE) ? 'E' : 'e') : ff == (F_FIXED | F_SCIENTIFIC) ? 'a' : ((fl & F_UPPERCASE) ? 'G' : 'g');
    *f = 0;
    int n = snprintf(b, sizeof b, fmt, prec, d);
    put_field(c, os, b, (size_t)n, 1);
    RET(c, os);
}
I(OS(lsEi)) { put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1); }
I(OS(lsEl)) { put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1); }
I(OS(lsEs)) { put_int(c, ARG(c, 0), (int16_t)ARG(c, 1), 1); }
I(OS(lsEj)) { put_int(c, ARG(c, 0), ARG(c, 1), 0); }
I(OS(lsEm)) { put_int(c, ARG(c, 0), ARG(c, 1), 0); }
I(OS(lsEt)) { put_int(c, ARG(c, 0), (uint16_t)ARG(c, 1), 0); }
I(OS(lsEx)) { put_int(c, ARG(c, 0), (int64_t)ARG64(c, 1), 1); }
I(OS(lsEy)) { put_int(c, ARG(c, 0), (int64_t)ARG64(c, 1), 0); }
I(OS(lsEd)) { put_double(c, ARG(c, 0), ARGD(c, 1)); }
I(OS(lsEf)) { put_double(c, ARG(c, 0), ARGF(c, 1)); }
I(OS(lsEb)) {
    uint32_t os = ARG(c, 0);
    if (LD32(ios_of(os) + 4) & F_BOOLALPHA) { const char *s = ARG(c, 1) & 0xff ? "true" : "false"; put_field(c, os, s, strlen(s), 0); }
    else put_field(c, os, ARG(c, 1) & 0xff ? "1" : "0", 1, 1);
    RET(c, os);
}
I(OS(lsEPKv)) { char b[16]; int n = snprintf(b, sizeof b, "0x%x", ARG(c, 1)); put_field(c, ARG(c, 0), b, (size_t)n, 1); RET(c, ARG(c, 0)); }
I(OS(lsEPNS_15basic_streambufIcS2_EE)) {   /* copies everything from another streambuf */
    uint32_t os = ARG(c, 0), from = ARG(c, 1), ios = ios_of(os), sb = LD32(ios + 24), n = 0;
    if (!from) { ios_setstate(c, ios, BAD); RET(c, os); return; }
    for (;;) {
        uint32_t ch = sb_sbumpc(c, from);
        if (ch == EOF_) break;
        char b = (char)ch;
        if (sb_sputn(c, sb, &b, 1) != 1) break;
        n++;
    }
    if (!n) ios_setstate(c, ios, FAIL);
    RET(c, os);
}
I(OS(3putEc)) {
    uint32_t os = ARG(c, 0), ios = ios_of(os), sb = LD32(ios + 24);
    char b = (char)ARG(c, 1);
    if (!sb || sb_sputn(c, sb, &b, 1) != 1) ios_setstate(c, ios, BAD);
    RET(c, os);
}
I(OS(5writeEPKci)) {
    uint32_t os = ARG(c, 0), ios = ios_of(os), sb = LD32(ios + 24), n = ARG(c, 2);
    if (n && (!sb || sb_sputn(c, sb, (const char *)M + ARG(c, 1), n) != n)) ios_setstate(c, ios, BAD);
    RET(c, os);
}
I(OS(5flushEv)) {
    uint32_t os = ARG(c, 0), ios = ios_of(os), sb = LD32(ios + 24);
    if (sb && vcall(c, sb, 24, 0, NULL) == EOF_) ios_setstate(c, ios, BAD);   /* sync */
    RET(c, os);
}
I(OS(D1Ev)) { RET(c, ARG(c, 0)); }
I(OS(D2Ev)) { RET(c, ARG(c, 0)); }
I(OS(D0Ev)) { gfree(ARG(c, 0)); }
I(__ZTv0_n12_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED1Ev) { RET(c, ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }
I(__ZTv0_n12_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED0Ev) { gfree(ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }

/* ------------------------------------------------------------------ istream */
#define IS(x) __ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE##x
static int is_space(uint32_t ch) { return ch == ' ' || (ch >= 9 && ch <= 13); }
/* sentry {bool ok}: skips white space unless told not to */
static int is_sentry(CPU *c, uint32_t is, int noskip) {
    uint32_t ios = ios_of(is), sb = LD32(ios + 24);
    if (LD32(ios + 16) != GOOD) { ios_setstate(c, ios, FAIL); return 0; }
    if (!noskip && (LD32(ios + 4) & F_SKIPWS)) {
        for (;;) {
            uint32_t ch = sb_sgetc(c, sb);
            if (ch == EOF_) { ios_setstate(c, ios, EOFB | FAIL); return 0; }
            if (!is_space(ch)) break;
            sb_sbumpc(c, sb);
        }
    }
    return 1;
}
I(IS(6sentryC1ERS3_b)) { uint32_t s = ARG(c, 0); M[s] = (uint8_t)is_sentry(c, ARG(c, 1), (int)(ARG(c, 2) & 0xff)); RET(c, s); }
/* reads a number token into buf */
static int read_token(CPU *c, uint32_t is, char *buf, int max, int is_float) {
    uint32_t ios = ios_of(is), sb = LD32(ios + 24);
    if (!is_sentry(c, is, 0)) return 0;
    int n = 0;
    for (;;) {
        uint32_t ch = sb_sgetc(c, sb);
        if (ch == EOF_) { ios_setstate(c, ios, EOFB); break; }
        int ok = isdigit((int)ch) || ((ch == '-' || ch == '+') && n == 0) || (is_float && (ch == '.' || ch == 'e' || ch == 'E' ||
                 ((ch == '-' || ch == '+') && n && (buf[n - 1] == 'e' || buf[n - 1] == 'E')))) ||
                 ((LD32(ios + 4) & F_HEX) && isxdigit((int)ch)) || (n == 1 && buf[0] == '0' && (ch == 'x' || ch == 'X'));
        if (!ok || n >= max - 1) break;
        buf[n++] = (char)ch; sb_sbumpc(c, sb);
    }
    buf[n] = 0;
    if (!n) { ios_setstate(c, ios, FAIL); return 0; }
    return 1;
}
static void get_int(CPU *c, int bytes, int is_signed) {
    uint32_t is = ARG(c, 0), out = ARG(c, 1); char b[80];
    if (read_token(c, is, b, sizeof b, 0)) {
        int base = (LD32(ios_of(is) + 4) & F_HEX) ? 16 : (LD32(ios_of(is) + 4) & F_OCT) ? 8 : 10;
        errno = 0;
        uint64_t v = is_signed ? (uint64_t)strtoll(b, NULL, base) : strtoull(b, NULL, base);
        if (errno) ios_setstate(c, ios_of(is), FAIL);
        if (bytes == 8) { ST32(out, (uint32_t)v); ST32(out + 4, (uint32_t)(v >> 32)); }
        else if (bytes == 2) ST16(out, (uint32_t)v);
        else ST32(out, (uint32_t)v);
    }
    RET(c, is);
}
I(IS(rsERi)) { get_int(c, 4, 1); }
I(IS(rsERl)) { get_int(c, 4, 1); }
I(IS(rsERj)) { get_int(c, 4, 0); }
I(IS(rsERt)) { get_int(c, 2, 0); }
I(IS(rsERx)) { get_int(c, 8, 1); }
I(IS(rsERy)) { get_int(c, 8, 0); }
I(IS(rsERd)) { uint32_t is = ARG(c, 0); char b[80]; if (read_token(c, is, b, sizeof b, 1)) { double d = strtod(b, NULL); memcpy(M + ARG(c, 1), &d, 8); } RET(c, is); }
I(IS(rsERf)) { uint32_t is = ARG(c, 0); char b[80]; if (read_token(c, is, b, sizeof b, 1)) { float f = strtof(b, NULL); memcpy(M + ARG(c, 1), &f, 4); } RET(c, is); }
I(IS(rsERb)) {
    uint32_t is = ARG(c, 0); char b[80];
    if (read_token(c, is, b, sizeof b, 0)) { long v = strtol(b, NULL, 10); if (v == 0 || v == 1) M[ARG(c, 1)] = (uint8_t)v; else ios_setstate(c, ios_of(is), FAIL); }
    RET(c, is);
}
I(IS(4readEPci)) {
    uint32_t is = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), ios = ios_of(is), sb = LD32(ios + 24);
    ST32(is + 4, 0);
    if (!is_sentry(c, is, 1)) { RET(c, is); return; }
    uint32_t a[2] = {s, n};
    uint32_t got = vcall(c, sb, 32, 2, a);   /* xsgetn */
    ST32(is + 4, got);
    if (got != n) ios_setstate(c, ios, EOFB | FAIL);
    RET(c, is);
}
I(IS(6ignoreEii)) {   /* (n, delim) */
    uint32_t is = ARG(c, 0), n = ARG(c, 1), delim = ARG(c, 2), ios = ios_of(is), sb = LD32(ios + 24), k = 0;
    ST32(is + 4, 0);
    if (!is_sentry(c, is, 1)) { RET(c, is); return; }
    while (n == 0x7fffffffu || k < n) {
        uint32_t ch = sb_sbumpc(c, sb);
        if (ch == EOF_) { ios_setstate(c, ios, EOFB); break; }
        k++;
        if (ch == (delim & 0xff) && delim != EOF_) break;
    }
    ST32(is + 4, k);
    RET(c, is);
}
I(IS(7getlineEPcic)) {   /* (s, n, delim) */
    uint32_t is = ARG(c, 0), s = ARG(c, 1), n = ARG(c, 2), delim = ARG(c, 3) & 0xff, ios = ios_of(is), sb = LD32(ios + 24), k = 0, got = 0;
    ST32(is + 4, 0);
    if (is_sentry(c, is, 1)) {
        for (;;) {
            uint32_t ch = sb_sgetc(c, sb);
            if (ch == EOF_) { ios_setstate(c, ios, EOFB); break; }
            if (ch == delim) { sb_sbumpc(c, sb); got++; break; }
            if (k + 1 >= n) { ios_setstate(c, ios, FAIL); break; }
            M[s + k++] = (uint8_t)ch; sb_sbumpc(c, sb); got++;
        }
    }
    if (n) M[s + k] = 0;
    if (!got) ios_setstate(c, ios, FAIL);
    ST32(is + 4, got);
    RET(c, is);
}
/* seeking through the buffer's seekoff: (sret, this, off lo, off hi, way, which) */
static int64_t do_seekoff(CPU *c, uint32_t sb, int64_t off, uint32_t way) {
    uint32_t ret = gmalloc(136);
    uint32_t a[5] = {sb, (uint32_t)off, (uint32_t)((uint64_t)off >> 32), way, 8 /* in */};
    /* seekoff's first argument is the return slot: call it by hand */
    uint32_t fn = LD32(LD32(sb) + 16);
    uint32_t save[4] = {c->r[0], c->r[1], c->r[2], c->r[3]}, sp = c->r[13];
    c->r[13] = (sp - 8) & ~7u; ST32(c->r[13], a[3]); ST32(c->r[13] + 4, a[4]);
    c->r[0] = ret; c->r[1] = a[0]; c->r[2] = a[1]; c->r[3] = a[2];
    call_guest(c, fn);
    c->r[13] = sp; c->r[1] = save[1]; c->r[2] = save[2]; c->r[3] = save[3]; (void)save[0];
    int64_t r = (int64_t)(LD32(ret + 128) | (uint64_t)LD32(ret + 132) << 32);
    gfree(ret);
    return r;
}
I(IS(5tellgEv)) {   /* returns an fpos through r0: (result, this) */
    uint32_t res = ARG(c, 0), is = ARG(c, 1), ios = ios_of(is), sb = LD32(ios + 24);
    int64_t p = -1;
    if (!(LD32(ios + 16) & (BAD | FAIL)) && sb) p = do_seekoff(c, sb, 0, 1 /* cur */);
    memset(M + res, 0, 136); ST32(res + 128, (uint32_t)p); ST32(res + 132, (uint32_t)((uint64_t)p >> 32));
}
I(IS(5seekgExNS_8ios_base7seekdirE)) {   /* (this, off in r1:r2, dir) */
    uint32_t is = ARG(c, 0), ios = ios_of(is), sb = LD32(ios + 24);
    ST32(ios + 16, LD32(ios + 16) & ~EOFB);
    if (!(LD32(ios + 16) & (BAD | FAIL)) && sb && do_seekoff(c, sb, (int64_t)ARG64(c, 1), ARG(c, 3)) == -1) ios_setstate(c, ios, FAIL);
    RET(c, is);
}
I(IS(5seekgENS_4fposI11__mbstate_tEE)) {   /* (this, fpos by value: its offset is words 32-33 of it) */
    uint32_t is = ARG(c, 0), ios = ios_of(is), sb = LD32(ios + 24);
    int64_t off = (int64_t)(ARG(c, 33) | (uint64_t)ARG(c, 34) << 32);
    ST32(ios + 16, LD32(ios + 16) & ~EOFB);
    if (!(LD32(ios + 16) & (BAD | FAIL)) && sb && do_seekoff(c, sb, off, 0 /* beg */) == -1) ios_setstate(c, ios, FAIL);
    RET(c, is);
}
I(IS(D1Ev)) { RET(c, ARG(c, 0)); }
I(IS(D2Ev)) { RET(c, ARG(c, 0)); }
I(IS(D0Ev)) { gfree(ARG(c, 0)); }
I(__ZTv0_n12_NSt3__113basic_istreamIcNS_11char_traitsIcEEED1Ev) { RET(c, ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }
I(__ZTv0_n12_NSt3__113basic_istreamIcNS_11char_traitsIcEEED0Ev) { gfree(ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }
#define IOS(x) __ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEE##x
I(IOS(D1Ev)) { RET(c, ARG(c, 0)); }
I(IOS(D2Ev)) { RET(c, ARG(c, 0)); }
I(IOS(D0Ev)) { gfree(ARG(c, 0)); }
I(__ZThn8_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev) { RET(c, ARG(c, 0) - 8); }
I(__ZThn8_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev) { gfree(ARG(c, 0) - 8); }
I(__ZTv0_n12_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev) { RET(c, ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }
I(__ZTv0_n12_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev) { gfree(ARG(c, 0) + LD32(LD32(ARG(c, 0)) - 12)); }

/* ------------------------------------------------------------------ time_put */
static uint32_t timeput_put_impl(CPU *c, uint32_t sb, uint32_t tm, const char *pat, size_t plen) {
    struct tm t; memset(&t, 0, sizeof t);
    int *v[9] = {&t.tm_sec, &t.tm_min, &t.tm_hour, &t.tm_mday, &t.tm_mon, &t.tm_year, &t.tm_wday, &t.tm_yday, &t.tm_isdst};
    for (int i = 0; i < 9; i++) *v[i] = (int)LD32(tm + 4 * (uint32_t)i);
    char fmt[256], out[512];
    if (plen > 255) plen = 255;
    memcpy(fmt, pat, plen); fmt[plen] = 0;
    size_t n = strftime(out, sizeof out, fmt, &t);
    if (sb) sb_sputn(c, sb, out, (uint32_t)n);
    return sb;
}
/* time_put::put(iterator s, ios&, fill, const tm*, pattern, pattern end): (this, s, ios, fill, tm, pb, pe) */
I(__ZNKSt3__18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE3putES4_RNS_8ios_baseEcPK2tmPKcSC_) {
    uint32_t pb = ARG(c, 5), pe = ARG(c, 6);
    RET(c, timeput_put_impl(c, ARG(c, 1), ARG(c, 4), (const char *)M + pb, pe - pb));
}
/* do_put(s, ios, fill, tm, format, modifier) */
static void tp_do_put(CPU *c) {
    char f[3] = {'%', (char)ARG(c, 5), 0};
    char g[4] = {'%', (char)ARG(c, 6), (char)ARG(c, 5), 0};
    c->r[0] = timeput_put_impl(c, ARG(c, 1), ARG(c, 4), ARG(c, 6) ? g : f, ARG(c, 6) ? 3 : 2);
}

/* regex helpers */
I(__ZNSt3__115__get_classnameEPKcb) {   /* (name, icase) -> ctype mask */
    const char *n = STR(ARG(c, 0)); uint32_t m = 0;
    if (!strcmp(n, "alpha")) m = 0x100; else if (!strcmp(n, "digit") || !strcmp(n, "d")) m = 0x400;
    else if (!strcmp(n, "alnum") || !strcmp(n, "w")) m = 0x500; else if (!strcmp(n, "space") || !strcmp(n, "s")) m = 0x4000;
    else if (!strcmp(n, "upper")) m = 0x8000; else if (!strcmp(n, "lower")) m = 0x1000; else if (!strcmp(n, "punct")) m = 0x2000;
    else if (!strcmp(n, "xdigit")) m = 0x10000; else if (!strcmp(n, "blank")) m = 0x20000; else if (!strcmp(n, "cntrl")) m = 0x200;
    RET(c, m);
}
I(__ZNKSt3__123__match_any_but_newlineIcE6__execERNS_7__stateIcEE) { rt_fatal(c, "std::regex '.' isn't supported yet (from %08x)", c->r[14]); }

/* ------------------------------------------------------------------ the stream vtables, and std::cout */
static void cout_xsputn(CPU *c) {   /* (this, s, n) */
    extern void out_console(const char *s);
    uint32_t n = c->r[2]; char *b = malloc(n + 1); memcpy(b, M + c->r[1], n); b[n] = 0;
    out_console(b); free(b); c->r[0] = n;
}
static void cout_overflow(CPU *c) { extern void out_console(const char *s); char b[2] = {(char)c->r[1], 0}; if (c->r[1] != EOF_) out_console(b); c->r[0] = c->r[1] == EOF_ ? 0 : c->r[1]; }
static void sb_zero(CPU *c) { c->r[0] = 0; }
static void sb_eof(CPU *c) { c->r[0] = EOF_; }
static void sb_self(CPU *c) { (void)c; }
static void sb_seek(CPU *c) { pos_fail(c->r[0]); }
static void os_d1(CPU *c) { (void)c; }
static void os_d0(CPU *c) { gfree(c->r[0]); }
static void thunk_d1(CPU *c) { c->r[0] += LD32(LD32(c->r[0]) - 12); }
static void thunk_d0(CPU *c) { gfree(c->r[0] + LD32(LD32(c->r[0]) - 12)); }
/* a stream vtable: {vbase offset, 0, typeinfo, D1, D0} then the basic_ios part {vcall -off, -off, typeinfo, thunk D1, thunk D0} */
static uint32_t stream_vtable(uint32_t vbase) {
    uint32_t t = gcalloc(1, 40);
    ST32(t, vbase); ST32(t + 4, 0); ST32(t + 8, 0);
    ST32(t + 12, native_address(os_d1, "~stream")); ST32(t + 16, native_address(os_d0, "~stream (deleting)"));
    ST32(t + 20, (uint32_t)-(int32_t)vbase); ST32(t + 24, (uint32_t)-(int32_t)vbase); ST32(t + 28, 0);
    ST32(t + 32, native_address(thunk_d1, "~stream thunk")); ST32(t + 36, native_address(thunk_d0, "~stream thunk (deleting)"));
    return t;
}
void streams_setup_cout(void) {
    uint32_t vt_os = stream_vtable(4), vt_is = stream_vtable(8);
    uint32_t vt_ios = gcalloc(1, 20);
    ST32(vt_ios + 8, native_address(os_d1, "~basic_ios")); ST32(vt_ios + 12, native_address(os_d1, "~basic_ios (deleting)"));
    rt_define_data("__ZTVNSt3__113basic_ostreamIcNS_11char_traitsIcEEEE", vt_os);
    rt_define_data("__ZTVNSt3__113basic_istreamIcNS_11char_traitsIcEEEE", vt_is);
    rt_define_data("__ZTVNSt3__19basic_iosIcNS_11char_traitsIcEEEE", vt_ios);
    /* cout: an ostream whose buffer writes to the log */
    GuestFn sbf[14] = {sb_self, sb_self, sb_self, sb_self, sb_seek, sb_seek, sb_zero, sb_zero, sb_zero, sb_eof, sb_eof, sb_eof, cout_xsputn, cout_overflow};
    uint32_t sb = gcalloc(1, 32); ST32(sb, vtable_of(14, sbf, "cout streambuf")); ST32(sb + 4, classic_imp);
    uint32_t os = gcalloc(1, 4 + 80);
    ST32(os, vt_os + 12);
    uint32_t ios = os + 4;
    ST32(ios, vt_os + 32);
    ST32(ios + 4, F_SKIPWS | F_DEC); ST32(ios + 8, 6); ST32(ios + 24, sb); ST32(ios + 28, classic_imp); ST32(ios + 76, ' ');
    rt_define_data("__ZNSt3__14coutE", os);
}
