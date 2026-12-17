/* The parts of GNU libstdc++ that games built with the iOS 3 SDK (GCC 4.2) call into rather than carry: libc++'s
 * predecessor on iOS, with its own layouts, which the games' inlined code relies on. (cxx.c is libc++, for newer games.)
 *
 * std::string ("Ss"): one word, a pointer to the characters. A header ("rep") sits just before them:
 *   [length][capacity][refcount] then the characters and a NUL. Copies share a rep (copy-on-write): refcount 0 is one
 *   owner, n is n + 1 owners, -1 is "leaked" (someone holds a reference to a character, so never shared). Empty strings
 *   all point into _S_empty_rep_storage, which is never freed. Reps come from operator new, as the game frees them.
 * std::map / std::set nodes ("_Rb_tree_node_base"): [colour (0 red, 1 black)][parent][left][right]. The tree's header
 *   node is red; its parent is the root, its left the leftmost node, its right the rightmost.
 * std::list nodes ("_List_node_base"): [next][prev], a ring through the list's own node.
 * std::wstring ("SbIw..."): the same with 4-byte characters (wchar_t), its own empty rep.
 * iostreams: see the section further down.
 * Constructors and destructors return `this` (the ARM C++ ABI). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void rt_define_data(const char *name, uint32_t addr);
uint32_t import_address(const char *name);

#define IMP(n) void IMP_##n(CPU *c)

static uint32_t g_empty, g_wempty;   /* _S_empty_rep_storage for string and wstring: [0][0][0] and a NUL */
/* Every helper takes the character size: 1 for std::string, 4 for std::wstring (wchar_t is 4 bytes on iOS).
   Lengths and capacities count characters. */
static uint32_t empty_of(int es) { return (es == 1 ? g_empty : g_wempty) + 12; }
static uint32_t empty_chars(void) { return empty_of(1); }

/* ------------------------------------------------------------------ reps */
static uint32_t rep_len(uint32_t p) { return LD32(p - 12); }
static uint32_t rep_cap(uint32_t p) { return LD32(p - 8); }
static int32_t rep_refs(uint32_t p) { return (int32_t)LD32(p - 4); }
static int is_empty_rep(uint32_t p) { return p == g_empty + 12 || p == g_wempty + 12; }

static uint32_t rep_new_es(uint32_t cap, int es) {
    uint32_t r = gmalloc(12 + (cap + 1) * (uint32_t)es);
    ST32(r, 0); ST32(r + 4, cap); ST32(r + 8, 0);
    memset(M + r + 12, 0, (size_t)es);
    return r + 12;
}
static uint32_t rep_new(uint32_t cap) { return rep_new_es(cap, 1); }
static void rep_set_len_es(uint32_t p, uint32_t n, int es) {
    if (!is_empty_rep(p)) { ST32(p - 12, n); memset(M + p + n * (uint32_t)es, 0, (size_t)es); }
}
static void rep_set_len(uint32_t p, uint32_t n) { rep_set_len_es(p, n, 1); }
static void rep_dispose(uint32_t p) {
    if (!p || is_empty_rep(p)) return;
    int32_t r = rep_refs(p);
    if (r <= 0) gfree(p - 12);
    else ST32(p - 4, (uint32_t)(r - 1));
}
/* a string of these characters (host copy: may come from the string being changed) */
static uint32_t make_es(const uint8_t *src, uint32_t n, uint32_t cap, int es) {
    if (!n && !cap) return empty_of(es);
    uint32_t p = rep_new_es(cap > n ? cap : n, es);
    if (n) memcpy(M + p, src, n * (size_t)es);
    rep_set_len_es(p, n, es);
    return p;
}
static uint32_t make(const uint8_t *src, uint32_t n, uint32_t cap) { return make_es(src, n, cap, 1); }
/* the string's characters for sharing with a new copy */
static uint32_t share_es(uint32_t p, int es) {
    if (is_empty_rep(p)) return p;
    if (rep_refs(p) < 0) return make_es(M + p, rep_len(p), 0, es);   /* leaked: never shared */
    ST32(p - 4, (uint32_t)(rep_refs(p) + 1));
    return p;
}
static uint32_t share(uint32_t p) { return share_es(p, 1); }
static uint32_t grow_to(uint32_t old_cap, uint32_t want) { uint32_t c2 = old_cap * 2; return want > c2 ? want : c2; }

/* replaces characters [pos, pos + del) of the string at s with `n` characters from src (a host copy is taken;
   src NULL leaves the new characters for the caller to fill, as _M_mutate does) */
static void splice_es(uint32_t s, uint32_t pos, uint32_t del, const uint8_t *src, uint32_t n, int es) {
    uint32_t p = LD32(s), len = rep_len(p), E = (uint32_t)es;
    if (pos > len) pos = len;
    if (del > len - pos) del = len - pos;
    uint32_t nl = len - del + n;
    uint8_t *tmp = n && src ? malloc((size_t)n * E) : NULL;
    if (tmp) memcpy(tmp, src, (size_t)n * E);
    if (!is_empty_rep(p) && rep_refs(p) <= 0 && nl <= rep_cap(p)) {
        memmove(M + p + (pos + n) * E, M + p + (pos + del) * E, (size_t)(len - pos - del) * E);
        if (tmp) memcpy(M + p + pos * E, tmp, (size_t)n * E);
        ST32(p - 4, 0);   /* changed: shareable again (a leaked string stops being leaked, as in libstdc++) */
        rep_set_len_es(p, nl, es);
    } else {
        uint32_t q = nl ? rep_new_es(grow_to(is_empty_rep(p) ? 0 : rep_cap(p), nl), es) : empty_of(es);
        if (nl) {
            memcpy(M + q, M + p, (size_t)pos * E);
            if (tmp) memcpy(M + q + pos * E, tmp, (size_t)n * E);
            memcpy(M + q + (pos + n) * E, M + p + (pos + del) * E, (size_t)(len - pos - del) * E);
            rep_set_len_es(q, nl, es);
        }
        rep_dispose(p);
        ST32(s, q);
    }
    free(tmp);
}
static void splice(uint32_t s, uint32_t pos, uint32_t del, const uint8_t *src, uint32_t n) { splice_es(s, pos, del, src, n, 1); }
/* the string gets a rep of its own that nobody else shares, marked leaked (a character reference is handed out) */
static void leak_es(uint32_t s, int es) {
    uint32_t p = LD32(s);
    if (is_empty_rep(p) || rep_refs(p) < 0) return;
    if (rep_refs(p) > 0) { uint32_t q = make_es(M + p, rep_len(p), rep_cap(p), es); rep_dispose(p); ST32(s, q); p = q; }
    ST32(p - 4, 0xFFFFFFFFu);
}
static void leak(uint32_t s) { leak_es(s, 1); }
static int cmp_bytes(const uint8_t *a, uint32_t na, const uint8_t *b, uint32_t nb) {
    uint32_t n = na < nb ? na : nb;
    int r = n ? memcmp(a, b, n) : 0;
    return r ? r : (int)(na - nb);
}
static uint32_t ch_at(uint32_t p, uint32_t i, int es) { return es == 1 ? M[p + i] : LD32(p + 4 * i); }
static int cmp_chars(uint32_t a, uint32_t na, uint32_t b, uint32_t nb, int es) {   /* guest addresses */
    if (es == 1) return cmp_bytes(M + a, na, M + b, nb);
    uint32_t n = na < nb ? na : nb;
    for (uint32_t i = 0; i < n; i++) {
        int32_t x = (int32_t)LD32(a + 4 * i), y = (int32_t)LD32(b + 4 * i);
        if (x != y) return x < y ? -1 : 1;
    }
    return na < nb ? -1 : na > nb;
}
static uint32_t wlen(uint32_t a) { uint32_t n = 0; if (a) while (LD32(a + 4 * n)) n++; return n; }
static uint32_t slen_es(uint32_t a, int es) { return es == 1 ? (a ? (uint32_t)strlen(STR(a)) : 0) : wlen(a); }

/* ------------------------------------------------------------------ std::string */
IMP(__ZNSsC1EPKcRKSaIcE) {   /* string(const char*, const allocator&) */
    uint32_t s = ARG(c, 0), src = ARG(c, 1);
    uint32_t n = src ? (uint32_t)strlen(STR(src)) : 0;
    ST32(s, make(M + src, n, 0));
    RET(c, s);
}
IMP(__ZNSsC1EPKcmRKSaIcE) {   /* string(const char*, size_type, const allocator&) */
    uint32_t s = ARG(c, 0), src = ARG(c, 1), n = ARG(c, 2);
    ST32(s, make(M + src, n, 0));
    RET(c, s);
}
IMP(__ZNSsC1ERKSs) { uint32_t s = ARG(c, 0); ST32(s, share(LD32(ARG(c, 1)))); RET(c, s); }
IMP(__ZNSsD2Ev) { uint32_t s = ARG(c, 0); rep_dispose(LD32(s)); RET(c, s); }
IMP(__ZNKSs4findEPKcm) {   /* find(const char*, pos) const */
    uint32_t p = LD32(ARG(c, 0)), pos = ARG(c, 2), len = rep_len(p);
    const char *needle = STR(ARG(c, 1));
    uint32_t n = needle ? (uint32_t)strlen(needle) : 0;
    if (!n) { RET(c, pos <= len ? pos : 0xFFFFFFFFu); return; }
    for (uint32_t i = pos; i + n <= len; i++)
        if (!memcmp(M + p + i, needle, n)) { RET(c, i); return; }
    RET(c, 0xFFFFFFFFu);
}
IMP(__ZNKSs6substrEmm) {   /* result (hidden), this, pos, n */
    uint32_t out = ARG(c, 0), p = LD32(ARG(c, 1)), pos = ARG(c, 2), n = ARG(c, 3), len = rep_len(p);
    if (pos > len) rt_fatal(c, "std::string::substr: out of range (%u > %u)", pos, len);
    if (n > len - pos) n = len - pos;
    ST32(out, make(M + p + pos, n, 0));
}
IMP(__ZNKSs7compareEPKc) {
    uint32_t p = LD32(ARG(c, 0));
    const char *o = STR(ARG(c, 1));
    RET(c, (uint32_t)cmp_bytes(M + p, rep_len(p), (const uint8_t *)o, o ? (uint32_t)strlen(o) : 0));
}
IMP(__ZNKSs7compareERKSs) {
    uint32_t p = LD32(ARG(c, 0)), q = LD32(ARG(c, 1));
    RET(c, (uint32_t)cmp_bytes(M + p, rep_len(p), M + q, rep_len(q)));
}
IMP(__ZNSs2atEm) {
    uint32_t s = ARG(c, 0), i = ARG(c, 1);
    if (i >= rep_len(LD32(s))) rt_fatal(c, "std::string::at: out of range (%u)", i);
    leak(s);
    RET(c, LD32(s) + i);
}
IMP(__ZNSsixEm) { uint32_t s = ARG(c, 0); leak(s); RET(c, LD32(s) + ARG(c, 1)); }
IMP(__ZNSs6appendEPKcm) { uint32_t s = ARG(c, 0); splice(s, rep_len(LD32(s)), 0, M + ARG(c, 1), ARG(c, 2)); RET(c, s); }
IMP(__ZNSs6appendERKSs) {
    uint32_t s = ARG(c, 0), q = LD32(ARG(c, 1));
    splice(s, rep_len(LD32(s)), 0, M + q, rep_len(q));
    RET(c, s);
}
IMP(__ZNSs6appendEmc) {   /* append(n, ch) */
    uint32_t s = ARG(c, 0), n = ARG(c, 1);
    uint8_t *tmp = malloc(n ? n : 1);
    memset(tmp, (int)(ARG(c, 2) & 0xff), n);
    splice(s, rep_len(LD32(s)), 0, tmp, n);
    free(tmp);
    RET(c, s);
}
IMP(__ZNSs6assignEPKcm) { uint32_t s = ARG(c, 0); splice(s, 0, rep_len(LD32(s)), M + ARG(c, 1), ARG(c, 2)); RET(c, s); }
IMP(__ZNSs6assignERKSs) {
    uint32_t s = ARG(c, 0), p = LD32(s), q = LD32(ARG(c, 1));
    if (p != q) { uint32_t n = share(q); rep_dispose(p); ST32(s, n); }
    RET(c, s);
}
IMP(__ZNSs6insertEmRKSsmm) {   /* insert(pos1, const string& str, pos2, n) */
    uint32_t s = ARG(c, 0), pos1 = ARG(c, 1), q = LD32(ARG(c, 2)), pos2 = ARG(c, 3), n = ARG(c, 4), ql = rep_len(q);
    if (pos1 > rep_len(LD32(s)) || pos2 > ql) rt_fatal(c, "std::string::insert: out of range");
    if (n > ql - pos2) n = ql - pos2;
    splice(s, pos1, 0, M + q + pos2, n);
    RET(c, s);
}
IMP(__ZNSs6resizeEmc) {   /* resize(n, ch) */
    uint32_t s = ARG(c, 0), n = ARG(c, 1), len = rep_len(LD32(s));
    if (n < len) splice(s, n, len - n, NULL, 0);
    else if (n > len) {
        uint8_t *tmp = malloc(n - len);
        memset(tmp, (int)(ARG(c, 2) & 0xff), n - len);
        splice(s, len, 0, tmp, n - len);
        free(tmp);
    }
}
IMP(__ZNSs7reserveEm) {
    uint32_t s = ARG(c, 0), want = ARG(c, 1), p = LD32(s), len = rep_len(p);
    if (want < len) want = len;
    if (!want || (!is_empty_rep(p) && rep_refs(p) <= 0 && want <= rep_cap(p))) return;
    uint32_t q = make(M + p, len, want);
    rep_dispose(p);
    ST32(s, q);
}
IMP(__ZNSs9push_backEc) { uint32_t s = ARG(c, 0); uint8_t ch = (uint8_t)ARG(c, 1); splice(s, rep_len(LD32(s)), 0, &ch, 1); }

IMP(__ZNKSt9basic_iosIcSt11char_traitsIcEE5widenEc) { RET(c, ARG(c, 1) & 0xff); }
IMP(__ZNSt8ios_base4InitC1Ev) { RET(c, ARG(c, 0)); }
IMP(__ZNSt8ios_base4InitD1Ev) { RET(c, ARG(c, 0)); }

IMP(__ZSt17__throw_bad_allocv) { rt_fatal(c, "std::bad_alloc (from %08x)", c->r[14]); }
IMP(__ZSt20__throw_length_errorPKc) { rt_fatal(c, "std::length_error: %s (from %08x)", STR(ARG(c, 0)) ? STR(ARG(c, 0)) : "", c->r[14]); }
IMP(__ZSt20__throw_out_of_rangePKc) { rt_fatal(c, "std::out_of_range: %s (from %08x)", STR(ARG(c, 0)) ? STR(ARG(c, 0)) : "", c->r[14]); }

/* ------------------------------------------------------------------ std::list */
#define NEXT(n) LD32(n)
#define PREV(n) LD32((n) + 4)
#define SET_NEXT(n, v) ST32(n, v)
#define SET_PREV(n, v) ST32((n) + 4, v)
IMP(__ZNSt15_List_node_base4hookEPS_) {   /* this goes in before `pos` */
    uint32_t n = ARG(c, 0), pos = ARG(c, 1), before = PREV(pos);
    SET_NEXT(n, pos); SET_PREV(n, before);
    SET_NEXT(before, n); SET_PREV(pos, n);
}
IMP(__ZNSt15_List_node_base6unhookEv) {
    uint32_t n = ARG(c, 0), a = PREV(n), b = NEXT(n);
    SET_NEXT(a, b); SET_PREV(b, a);
}
IMP(__ZNSt15_List_node_base8transferEPS_S0_) {   /* moves [first, last) in before this */
    uint32_t pos = ARG(c, 0), first = ARG(c, 1), last = ARG(c, 2);
    if (pos == last || first == last) return;
    uint32_t tail = PREV(last), before_first = PREV(first), before_pos = PREV(pos);
    /* take the run out */
    SET_NEXT(before_first, last); SET_PREV(last, before_first);
    /* and put it in */
    SET_NEXT(before_pos, first); SET_PREV(first, before_pos);
    SET_NEXT(tail, pos); SET_PREV(pos, tail);
}

/* ------------------------------------------------------------------ std::map / std::set (red-black tree) */
enum { RED = 0, BLACK = 1 };
#define COL(n) LD32(n)
#define PAR(n) LD32((n) + 4)
#define LEFT(n) LD32((n) + 8)
#define RIGHT(n) LD32((n) + 12)
#define SET_COL(n, v) ST32(n, v)
#define SET_PAR(n, v) ST32((n) + 4, v)
#define SET_LEFT(n, v) ST32((n) + 8, v)
#define SET_RIGHT(n, v) ST32((n) + 12, v)

static uint32_t tree_min(uint32_t x) { while (LEFT(x)) x = LEFT(x); return x; }
static uint32_t tree_max(uint32_t x) { while (RIGHT(x)) x = RIGHT(x); return x; }
static uint32_t rb_next(uint32_t x) {
    if (RIGHT(x)) return tree_min(RIGHT(x));
    uint32_t y = PAR(x);
    while (x == RIGHT(y)) { x = y; y = PAR(y); }
    if (RIGHT(x) != y) x = y;   /* (the header: the rightmost node's next) */
    return x;
}
static uint32_t rb_prev(uint32_t x) {
    if (COL(x) == RED && PAR(PAR(x)) == x) return RIGHT(x);   /* the header (end()): back to the rightmost */
    if (LEFT(x)) return tree_max(LEFT(x));
    uint32_t y = PAR(x);
    while (x == LEFT(y)) { x = y; y = PAR(y); }
    return y;
}
IMP(__ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base) { RET(c, rb_next(ARG(c, 0))); }
IMP(__ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base) { RET(c, rb_next(ARG(c, 0))); }
IMP(__ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base) { RET(c, rb_prev(ARG(c, 0))); }

/* rotations; the root is the header's parent */
static void rot_left(uint32_t x, uint32_t header) {
    uint32_t y = RIGHT(x);
    SET_RIGHT(x, LEFT(y));
    if (LEFT(y)) SET_PAR(LEFT(y), x);
    SET_PAR(y, PAR(x));
    if (x == PAR(header)) SET_PAR(header, y);
    else if (x == LEFT(PAR(x))) SET_LEFT(PAR(x), y);
    else SET_RIGHT(PAR(x), y);
    SET_LEFT(y, x);
    SET_PAR(x, y);
}
static void rot_right(uint32_t x, uint32_t header) {
    uint32_t y = LEFT(x);
    SET_LEFT(x, RIGHT(y));
    if (RIGHT(y)) SET_PAR(RIGHT(y), x);
    SET_PAR(y, PAR(x));
    if (x == PAR(header)) SET_PAR(header, y);
    else if (x == RIGHT(PAR(x))) SET_RIGHT(PAR(x), y);
    else SET_LEFT(PAR(x), y);
    SET_RIGHT(y, x);
    SET_PAR(x, y);
}
/* x goes in as a child of p (on the left if insert_left), then the colours are put right */
IMP(__ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_) {
    int insert_left = (ARG(c, 0) & 0xff) != 0;
    uint32_t x = ARG(c, 1), p = ARG(c, 2), header = ARG(c, 3);
    SET_PAR(x, p); SET_LEFT(x, 0); SET_RIGHT(x, 0); SET_COL(x, RED);
    if (insert_left) {
        SET_LEFT(p, x);   /* (when p is the header: the first node, also the leftmost) */
        if (p == header) { SET_PAR(header, x); SET_RIGHT(header, x); }
        else if (p == LEFT(header)) SET_LEFT(header, x);
    } else {
        SET_RIGHT(p, x);
        if (p == RIGHT(header)) SET_RIGHT(header, x);
    }
    while (x != PAR(header) && COL(PAR(x)) == RED) {
        uint32_t xp = PAR(x), xpp = PAR(xp);
        if (xp == LEFT(xpp)) {
            uint32_t y = RIGHT(xpp);
            if (y && COL(y) == RED) { SET_COL(xp, BLACK); SET_COL(y, BLACK); SET_COL(xpp, RED); x = xpp; }
            else {
                if (x == RIGHT(xp)) { x = xp; rot_left(x, header); xp = PAR(x); }
                SET_COL(xp, BLACK); SET_COL(xpp, RED);
                rot_right(xpp, header);
            }
        } else {
            uint32_t y = LEFT(xpp);
            if (y && COL(y) == RED) { SET_COL(xp, BLACK); SET_COL(y, BLACK); SET_COL(xpp, RED); x = xpp; }
            else {
                if (x == LEFT(xp)) { x = xp; rot_right(x, header); xp = PAR(x); }
                SET_COL(xp, BLACK); SET_COL(xpp, RED);
                rot_left(xpp, header);
            }
        }
    }
    SET_COL(PAR(header), BLACK);
}
/* takes node z out of the tree (moving its successor into its place, never copying values), puts the colours right,
 * and returns z for the caller to free */
IMP(__ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_) {
    uint32_t z = ARG(c, 0), header = ARG(c, 1);
    uint32_t y = z, x, xp;
    if (!LEFT(y)) x = RIGHT(y);
    else if (!RIGHT(y)) x = LEFT(y);
    else { y = tree_min(RIGHT(y)); x = RIGHT(y); }
    if (y != z) {
        /* y (z's successor, no left child) takes z's place */
        SET_PAR(LEFT(z), y);
        SET_LEFT(y, LEFT(z));
        if (y != RIGHT(z)) {
            xp = PAR(y);
            if (x) SET_PAR(x, PAR(y));
            SET_LEFT(PAR(y), x);
            SET_RIGHT(y, RIGHT(z));
            SET_PAR(RIGHT(z), y);
        } else xp = y;
        if (PAR(header) == z) SET_PAR(header, y);
        else if (LEFT(PAR(z)) == z) SET_LEFT(PAR(z), y);
        else SET_RIGHT(PAR(z), y);
        SET_PAR(y, PAR(z));
        uint32_t col = COL(y); SET_COL(y, COL(z)); SET_COL(z, col);
        y = z;   /* y is now the node actually removed (with z's old colour) */
    } else {
        xp = PAR(y);
        if (x) SET_PAR(x, PAR(y));
        if (PAR(header) == z) SET_PAR(header, x);
        else if (LEFT(PAR(z)) == z) SET_LEFT(PAR(z), x);
        else SET_RIGHT(PAR(z), x);
        if (LEFT(header) == z) SET_LEFT(header, RIGHT(z) ? tree_min(x) : PAR(z));
        if (RIGHT(header) == z) SET_RIGHT(header, LEFT(z) ? tree_max(x) : PAR(z));
    }
    if (COL(y) != RED) {
        while (x != PAR(header) && (!x || COL(x) == BLACK)) {
            if (x == LEFT(xp)) {
                uint32_t w = RIGHT(xp);
                if (COL(w) == RED) { SET_COL(w, BLACK); SET_COL(xp, RED); rot_left(xp, header); w = RIGHT(xp); }
                if ((!LEFT(w) || COL(LEFT(w)) == BLACK) && (!RIGHT(w) || COL(RIGHT(w)) == BLACK)) {
                    SET_COL(w, RED); x = xp; xp = PAR(xp);
                } else {
                    if (!RIGHT(w) || COL(RIGHT(w)) == BLACK) { SET_COL(LEFT(w), BLACK); SET_COL(w, RED); rot_right(w, header); w = RIGHT(xp); }
                    SET_COL(w, COL(xp)); SET_COL(xp, BLACK);
                    if (RIGHT(w)) SET_COL(RIGHT(w), BLACK);
                    rot_left(xp, header);
                    break;
                }
            } else {
                uint32_t w = LEFT(xp);
                if (COL(w) == RED) { SET_COL(w, BLACK); SET_COL(xp, RED); rot_right(xp, header); w = LEFT(xp); }
                if ((!RIGHT(w) || COL(RIGHT(w)) == BLACK) && (!LEFT(w) || COL(LEFT(w)) == BLACK)) {
                    SET_COL(w, RED); x = xp; xp = PAR(xp);
                } else {
                    if (!LEFT(w) || COL(LEFT(w)) == BLACK) { SET_COL(RIGHT(w), BLACK); SET_COL(w, RED); rot_left(w, header); w = LEFT(xp); }
                    SET_COL(w, COL(xp)); SET_COL(xp, BLACK);
                    if (LEFT(w)) SET_COL(LEFT(w), BLACK);
                    rot_right(xp, header);
                    break;
                }
            }
        }
        if (x) SET_COL(x, BLACK);
    }
    RET(c, y);
}

/* ------------------------------------------------------------------ dynamic_cast */
/* type_info objects: [vtable + 8][name]; __si_class_type_info adds [base]; __vmi_class_type_info adds
 * [flags][count] then per base [type][offset << 8 | flags (1 virtual, 2 public)] */
static uint32_t vt_si, vt_vmi;
static uint32_t find_sub(uint32_t ti, uint32_t obj, uint32_t want, int depth) {
    if (!ti || depth > 64) return 0;
    if (ti == want) return obj;
    uint32_t kind = LD32(ti) - 8;
    if (kind == vt_si) return find_sub(LD32(ti + 8), obj, want, depth + 1);
    if (kind == vt_vmi) {
        uint32_t n = LD32(ti + 12);
        for (uint32_t i = 0; i < n && i < 256; i++) {
            uint32_t bt = LD32(ti + 16 + 8 * i), of = LD32(ti + 20 + 8 * i);
            int32_t off = (int32_t)of >> 8;
            if (of & 1) off = (int32_t)LD32(LD32(obj) + (uint32_t)off);   /* virtual base: its offset is in the vtable */
            uint32_t r = find_sub(bt, obj + (uint32_t)off, want, depth + 1);
            if (r) return r;
        }
    }
    return 0;
}
IMP(___dynamic_cast) {   /* (object, its static type, the wanted type, hint) */
    uint32_t src = ARG(c, 0), want = ARG(c, 2);
    if (!src) { RET(c, 0); return; }
    if (!vt_si) { vt_si = import_address("__ZTVN10__cxxabiv120__si_class_type_infoE"); vt_vmi = import_address("__ZTVN10__cxxabiv121__vmi_class_type_infoE"); }
    uint32_t vt = LD32(src);
    uint32_t whole = src + LD32(vt - 8);   /* offset to the most derived object */
    RET(c, find_sub(LD32(vt - 4), whole, want, 0));
}
IMP(__ZNSsD1Ev) { uint32_t s = ARG(c, 0); rep_dispose(LD32(s)); RET(c, s); }

/* ------------------------------------------------------------------ both strings: the shared code */
#define NPOS 0xFFFFFFFFu
static int in_set(uint32_t set, uint32_t n, uint32_t ch, int es) {
    for (uint32_t i = 0; i < n; i++) if (ch_at(set, i, es) == ch) return 1;
    return 0;
}
static uint32_t s_find(uint32_t p, uint32_t needle, uint32_t pos, uint32_t n, int es) {
    uint32_t len = rep_len(p);
    if (!n) return pos <= len ? pos : NPOS;
    for (uint32_t i = pos; i + n <= len && i + n > i; i++)
        if (!cmp_chars(p + i * (uint32_t)es, n, needle, n, es)) return i;
    return NPOS;
}
static uint32_t s_find_first_not_of(uint32_t p, uint32_t set, uint32_t pos, uint32_t n, int es) {
    for (uint32_t i = pos, len = rep_len(p); i < len; i++) if (!in_set(set, n, ch_at(p, i, es), es)) return i;
    return NPOS;
}
static uint32_t s_find_last_not_of(uint32_t p, uint32_t set, uint32_t pos, uint32_t n, int es) {
    uint32_t size = rep_len(p);
    if (!size) return NPOS;
    if (--size > pos) size = pos;
    do { if (!in_set(set, n, ch_at(p, size, es), es)) return size; } while (size-- != 0);
    return NPOS;
}
static uint32_t s_rfind_ch(uint32_t p, uint32_t ch, uint32_t pos, int es) {
    uint32_t size = rep_len(p);
    if (!size) return NPOS;
    if (--size > pos) size = pos;
    for (++size; size-- > 0;) if (ch_at(p, size, es) == ch) return size;
    return NPOS;
}
static void s_check(CPU *c, uint32_t pos, uint32_t len, const char *what) {
    if (pos > len) rt_fatal(c, "std::basic_string::%s: out of range (%u > %u, from %08x)", what, pos, len, c->r[14]);
}
/* _M_mutate(pos, len1, len2): room for len2 characters in place of len1 at pos, the string unshared */
static void s_mutate(uint32_t s, uint32_t pos, uint32_t len1, uint32_t len2, int es) { splice_es(s, pos, len1, NULL, len2, es); }
static void s_fill(uint32_t p, uint32_t pos, uint32_t n, uint32_t ch, int es) {
    for (uint32_t i = 0; i < n; i++) { if (es == 1) M[p + pos + i] = (uint8_t)ch; else ST32(p + 4 * (pos + i), ch); }
}

/* ------------------------------------------------------------------ std::string: the rest */
IMP(__ZNKSs4findEPKcmm) { RET(c, s_find(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 1)); }
IMP(__ZNKSs17find_first_not_ofEPKcmm) { RET(c, s_find_first_not_of(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 1)); }
IMP(__ZNKSs16find_last_not_ofEPKcmm) { RET(c, s_find_last_not_of(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 1)); }
IMP(__ZNSs12_M_leak_hardEv) { leak(ARG(c, 0)); }
IMP(__ZNSs9_M_mutateEmmm) { s_mutate(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), 1); }
IMP(__ZNSs6insertEmPKcm) {   /* insert(pos, const char*, n) */
    uint32_t s = ARG(c, 0), pos = ARG(c, 1);
    s_check(c, pos, rep_len(LD32(s)), "insert");
    splice(s, pos, 0, M + ARG(c, 2), ARG(c, 3));
    RET(c, s);
}
IMP(__ZNSsC1ERKSsmm) {   /* string(const string&, pos, n) */
    uint32_t s = ARG(c, 0), q = LD32(ARG(c, 1)), pos = ARG(c, 2), n = ARG(c, 3), len = rep_len(q);
    s_check(c, pos, len, "basic_string");
    if (n > len - pos) n = len - pos;
    ST32(s, make(M + q + pos, n, 0));
    RET(c, s);
}
/* _Rep::_S_create(capacity, old_capacity, alloc): a rep (its header) of at least that capacity, length unset */
IMP(__ZNSs4_Rep9_S_createEmmRKSaIcE) {
    uint32_t cap = ARG(c, 0), old = ARG(c, 1);
    if (cap > old && cap < 2 * old) cap = 2 * old;
    RET(c, rep_new(cap) - 12);
}
IMP(__ZSt19__throw_logic_errorPKc) { rt_fatal(c, "std::logic_error: %s (from %08x)", STR(ARG(c, 0)) ? STR(ARG(c, 0)) : "", c->r[14]); }

/* ------------------------------------------------------------------ std::wstring (wchar_t is 4 bytes) */
#define W(name) IMP(__ZNSbIwSt11char_traitsIwESaIwEE##name)
#define WK(name) IMP(__ZNKSbIwSt11char_traitsIwESaIwEE##name)
WK(4findEPKwmm) { RET(c, s_find(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 4)); }
WK(4findEwm) {   /* find(ch, pos) */
    uint32_t p = LD32(ARG(c, 0)), len = rep_len(p);
    for (uint32_t i = ARG(c, 2); i < len; i++) if (LD32(p + 4 * i) == ARG(c, 1)) { RET(c, i); return; }
    RET(c, NPOS);
}
WK(5rfindEwm) { RET(c, s_rfind_ch(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), 4)); }
WK(17find_first_not_ofEPKwmm) { RET(c, s_find_first_not_of(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 4)); }
WK(16find_last_not_ofEPKwmm) { RET(c, s_find_last_not_of(LD32(ARG(c, 0)), ARG(c, 1), ARG(c, 2), ARG(c, 3), 4)); }
WK(7compareEPKw) { uint32_t p = LD32(ARG(c, 0)), o = ARG(c, 1); RET(c, (uint32_t)cmp_chars(p, rep_len(p), o, wlen(o), 4)); }
W(12_M_leak_hardEv) { leak_es(ARG(c, 0), 4); }
W(9_M_mutateEmmm) { s_mutate(ARG(c, 0), ARG(c, 1), ARG(c, 2), ARG(c, 3), 4); }
W(14_M_replace_auxEmmmw) {   /* (pos, n1, n2, ch): n1 characters at pos become n2 copies of ch */
    uint32_t s = ARG(c, 0), pos = ARG(c, 1), n1 = ARG(c, 2), n2 = ARG(c, 3), ch = LD32(c->r[13]);
    uint32_t len = rep_len(LD32(s));
    s_check(c, pos, len, "replace");
    if (n1 > len - pos) n1 = len - pos;
    s_mutate(s, pos, n1, n2, 4);
    s_fill(LD32(s), pos, n2, ch, 4);
    RET(c, s);
}
W(4_Rep10_M_destroyERKS1_) { if (ARG(c, 0) != g_wempty) gfree(ARG(c, 0)); }
W(6appendEPKwm) { uint32_t s = ARG(c, 0); splice_es(s, rep_len(LD32(s)), 0, M + ARG(c, 1), ARG(c, 2), 4); RET(c, s); }
W(6appendERKS2_) { uint32_t s = ARG(c, 0), q = LD32(ARG(c, 1)); splice_es(s, rep_len(LD32(s)), 0, M + q, rep_len(q), 4); RET(c, s); }
W(6appendEmw) {   /* append(n, ch) */
    uint32_t s = ARG(c, 0), n = ARG(c, 1), len = rep_len(LD32(s));
    s_mutate(s, len, 0, n, 4); s_fill(LD32(s), len, n, ARG(c, 2), 4);
    RET(c, s);
}
W(6assignEPKwm) { uint32_t s = ARG(c, 0); splice_es(s, 0, rep_len(LD32(s)), M + ARG(c, 1), ARG(c, 2), 4); RET(c, s); }
W(6assignERKS2_) {
    uint32_t s = ARG(c, 0), p = LD32(s), q = LD32(ARG(c, 1));
    if (p != q) { uint32_t n = share_es(q, 4); rep_dispose(p); ST32(s, n); }
    RET(c, s);
}
W(7replaceEmmPKwm) {   /* replace(pos, n1, const wchar_t*, n2) */
    uint32_t s = ARG(c, 0), pos = ARG(c, 1), n1 = ARG(c, 2), src = ARG(c, 3), n2 = LD32(c->r[13]);
    s_check(c, pos, rep_len(LD32(s)), "replace");
    splice_es(s, pos, n1, M + src, n2, 4);
    RET(c, s);
}
W(7reserveEm) {
    uint32_t s = ARG(c, 0), want = ARG(c, 1), p = LD32(s), len = rep_len(p);
    if (want < len) want = len;
    if (!want || (!is_empty_rep(p) && rep_refs(p) <= 0 && want <= rep_cap(p))) return;
    uint32_t q = make_es(M + p, len, want, 4);
    rep_dispose(p);
    ST32(s, q);
}
W(C1EPKwRKS1_) { uint32_t s = ARG(c, 0), src = ARG(c, 1); ST32(s, make_es(M + src, wlen(src), 0, 4)); RET(c, s); }
W(C1ERKS2_) { uint32_t s = ARG(c, 0); ST32(s, share_es(LD32(ARG(c, 1)), 4)); RET(c, s); }
W(C1ERKS2_mm) {   /* wstring(const wstring&, pos, n) */
    uint32_t s = ARG(c, 0), q = LD32(ARG(c, 1)), pos = ARG(c, 2), n = ARG(c, 3), len = rep_len(q);
    s_check(c, pos, len, "basic_string");
    if (n > len - pos) n = len - pos;
    ST32(s, make_es(M + q + 4 * pos, n, 0, 4));
    RET(c, s);
}


/* ------------------------------------------------------------------ iostreams (GNU layouts)
 * The game builds stream objects with its own inlined constructors, from the library's vtables and VTTs (made
 * here from gnu_vtables.inc), and calls the library for the rest. Layouts (32-bit):
 *   ios_base (112): vtable, precision +4, width +8, flags +12, exceptions +16, state +20, callbacks +24,
 *                   word_zero +28, local words +36, word_size +100, words +104, locale +108
 *   basic_ios:      tie +112, fill +116 (a char, or a 4-byte wchar_t), fill_init +117 / +120, rdbuf +120 / +124,
 *                   ctype, num_put, num_get after it (136 / 140 bytes)
 *   basic_streambuf (32): vtable, eback +4, gptr +8, egptr +12, pbase +16, pptr +20, epptr +24, locale +28;
 *                   vtable D1, D0, imbue, setbuf, seekoff, seekpos, sync, showmanyc, xsgetn, underflow, uflow,
 *                   pbackfail, xsputn, overflow
 *   basic_stringbuf: streambuf, mode +32, string +36 (40 bytes)
 *   istream: vtable, gcount +4; ostream: vtable; iostream: istream, ostream at +8; basic_ios is their virtual
 *   base, found through the vtable. ostringstream: ostream, stringbuf at +4, ios at +44; istringstream:
 *   istream, stringbuf at +8; stringstream: iostream, stringbuf at +12, ios at +52.
 * A string stream's text lives in its string's rep: the get area is [data, data + length), the put area
 * [data, data + capacity) once the rep is the buffer's own; past the length, the put pointer marks the text. */
enum { ST_GOOD = 0, ST_BAD = 1, ST_EOF = 2, ST_FAIL = 4 };
enum { FL_DEC = 2, FL_HEX = 8, FL_INTERNAL = 16, FL_LEFT = 32, FL_OCT = 64, FL_SHOWBASE = 512, FL_SHOWPOS = 2048,
       FL_SKIPWS = 4096, FL_UPPERCASE = 16384, FL_BASEFIELD = 74 };
enum { OM_APP = 1, OM_ATE = 2, OM_IN = 8, OM_OUT = 16 };
#define G_EOF 0xFFFFFFFFu
static uint32_t g_locale_imp;   /* what a std::locale points to: nothing reads into it */
static uint32_t vt_stringbuf[2], vt_ostringstream, vt_basic_ios[2];   /* [char, wchar_t] */
static int esi(int es) { return es == 4; }
static uint32_t ios_rdbuf_off(int es) { return es == 1 ? 120 : 124; }

static uint32_t gvcall(CPU *c, uint32_t obj, uint32_t slot_off, int n, const uint32_t *a) {
    uint32_t fn = LD32(LD32(obj) + slot_off);
    uint32_t save[3] = {c->r[1], c->r[2], c->r[3]}, sp = c->r[13];
    c->r[0] = obj;
    for (int i = 0; i < 3; i++) c->r[1 + i] = i < n ? a[i] : 0;
    call_guest(c, fn);
    uint32_t r = c->r[0];
    c->r[13] = sp; c->r[1] = save[0]; c->r[2] = save[1]; c->r[3] = save[2];
    return r;
}
static uint32_t ios_of(uint32_t stream) { return stream + LD32(LD32(stream) - 12); }   /* the virtual base */
static void ios_add_state(uint32_t ios, uint32_t bits, int es) {
    uint32_t st = LD32(ios + 20) | bits;
    if (!LD32(ios + ios_rdbuf_off(es))) st |= ST_BAD;
    ST32(ios + 20, st);
}

/* --- streambuf operations from outside (the fast paths libstdc++ has inline, else the virtual functions) */
static uint32_t gsb_sgetc(CPU *c, uint32_t sb, int es) {
    uint32_t g = LD32(sb + 8), e = LD32(sb + 12);
    if (g < e) return ch_at(g, 0, es);
    return gvcall(c, sb, 36, 0, NULL);   /* underflow */
}
static uint32_t gsb_sbumpc(CPU *c, uint32_t sb, int es) {
    uint32_t g = LD32(sb + 8), e = LD32(sb + 12);
    if (g < e) { ST32(sb + 8, g + (uint32_t)es); return ch_at(g, 0, es); }
    return gvcall(c, sb, 40, 0, NULL);   /* uflow */
}
static uint32_t gsb_sputn(CPU *c, uint32_t sb, const uint32_t *ch, uint32_t n, int es) {
    if (!n) return 0;
    uint32_t p = LD32(sb + 20), e = LD32(sb + 24), E = (uint32_t)es;
    if (p && p + n * E <= e) {
        for (uint32_t i = 0; i < n; i++) { if (es == 1) M[p + i] = (uint8_t)ch[i]; else ST32(p + 4 * i, ch[i]); }
        ST32(sb + 20, p + n * E);
        return n;
    }
    uint32_t g = gmalloc(n * E);
    for (uint32_t i = 0; i < n; i++) { if (es == 1) M[g + i] = (uint8_t)ch[i]; else ST32(g + 4 * i, ch[i]); }
    uint32_t a[2] = {g, n};
    uint32_t r = gvcall(c, sb, 48, 2, a);   /* xsputn */
    gfree(g);
    return r;
}

/* --- basic_streambuf's own virtual functions (a buffer with no source or sink) */
static void gsb_nop(CPU *c) { (void)c; }
static void gsb_zero(CPU *c) { c->r[0] = 0; }
static void gsb_eof(CPU *c) { c->r[0] = G_EOF; }
static void gsb_seek_fail(CPU *c) {   /* (pos_type result, this, ...): pos_type(-1) */
    uint32_t r = c->r[0]; ST32(r, 0xFFFFFFFFu); ST32(r + 4, 0xFFFFFFFFu); memset(M + r + 8, 0, 128);
}
static void gsb_setbuf(CPU *c) { (void)c; }   /* returns this, already in r0 */
static uint32_t gsb_xsgetn_impl(CPU *c, uint32_t sb, uint32_t dst, uint32_t n, int es) {
    uint32_t got = 0;
    while (got < n) {
        uint32_t ch = gsb_sbumpc(c, sb, es);
        if (ch == G_EOF) break;
        if (es == 1) M[dst + got] = (uint8_t)ch; else ST32(dst + 4 * got, ch);
        got++;
    }
    return got;
}
static uint32_t gsb_xsputn_impl(CPU *c, uint32_t sb, uint32_t src, uint32_t n, int es) {
    uint32_t put = 0;
    for (; put < n; put++) {
        uint32_t ch = ch_at(src, put, es), p = LD32(sb + 20);
        if (p && p < LD32(sb + 24)) { if (es == 1) M[p] = (uint8_t)ch; else ST32(p, ch); ST32(sb + 20, p + (uint32_t)es); }
        else { uint32_t a[1] = {ch}; if (gvcall(c, sb, 52, 1, a) == G_EOF) break; }   /* overflow */
    }
    return put;
}
static void gsb_xsgetn_c(CPU *c) { c->r[0] = gsb_xsgetn_impl(c, c->r[0], c->r[1], c->r[2], 1); }
static void gsb_xsgetn_w(CPU *c) { c->r[0] = gsb_xsgetn_impl(c, c->r[0], c->r[1], c->r[2], 4); }
static void gsb_xsputn_c(CPU *c) { c->r[0] = gsb_xsputn_impl(c, c->r[0], c->r[1], c->r[2], 1); }
static void gsb_xsputn_w(CPU *c) { c->r[0] = gsb_xsputn_impl(c, c->r[0], c->r[1], c->r[2], 4); }
static void gsb_uflow_c(CPU *c) {   /* underflow, then the character is taken */
    uint32_t sb = c->r[0], r = gvcall(c, sb, 36, 0, NULL);
    if (r != G_EOF) ST32(sb + 8, LD32(sb + 8) + 1);
    c->r[0] = r;
}
static void gsb_uflow_w(CPU *c) {
    uint32_t sb = c->r[0], r = gvcall(c, sb, 36, 0, NULL);
    if (r != G_EOF) ST32(sb + 8, LD32(sb + 8) + 4);
    c->r[0] = r;
}

/* --- basic_stringbuf */
static void ssb_point(uint32_t sb, uint32_t gofs, uint32_t pofs, int es) {
    uint32_t p = LD32(sb + 36), len = rep_len(p), E = (uint32_t)es;
    int own = !is_empty_rep(p) && rep_refs(p) <= 0;
    uint32_t cap = own ? rep_cap(p) : len;
    if (gofs > len) gofs = len;
    if (pofs > cap) pofs = cap;
    ST32(sb + 4, p); ST32(sb + 8, p + gofs * E); ST32(sb + 12, p + len * E);
    if (LD32(sb + 32) & OM_OUT) { ST32(sb + 16, p); ST32(sb + 20, p + pofs * E); ST32(sb + 24, own ? p + cap * E : p + pofs * E); }
    else { ST32(sb + 16, 0); ST32(sb + 20, 0); ST32(sb + 24, 0); }
}
static uint32_t ssb_gofs(uint32_t sb, int es) { uint32_t e = LD32(sb + 4); return e ? (LD32(sb + 8) - e) / (uint32_t)es : 0; }
static uint32_t ssb_pofs(uint32_t sb, int es) { uint32_t b = LD32(sb + 16); return b ? (LD32(sb + 20) - b) / (uint32_t)es : 0; }
/* characters written through the put pointer past the string's length become part of it */
static void ssb_take_writes(uint32_t sb, int es) {
    uint32_t p = LD32(sb + 36), b = LD32(sb + 16);
    if (!b || b != p || is_empty_rep(p)) return;
    uint32_t w = (LD32(sb + 20) - b) / (uint32_t)es;
    if (w > rep_len(p) && w <= rep_cap(p)) rep_set_len_es(p, w, es);
}
static uint32_t ssb_write(uint32_t sb, const uint8_t *src, uint32_t n, int es) {   /* at the put pointer */
    if (!(LD32(sb + 32) & OM_OUT)) return 0;
    ssb_take_writes(sb, es);
    uint32_t gofs = ssb_gofs(sb, es), pofs = ssb_pofs(sb, es), s = sb + 36, len = rep_len(LD32(s));
    if (pofs > len) pofs = len;
    uint32_t over = len - pofs < n ? len - pofs : n;
    splice_es(s, pofs, over, src, n, es);   /* overwrites what's past the put pointer, appends the rest */
    ssb_point(sb, gofs, pofs + n, es);
    return n;
}
static void ssb_overflow(CPU *c, int es) {
    uint32_t sb = c->r[0], ch = c->r[1];
    if (ch == G_EOF) { c->r[0] = 0; return; }
    uint8_t b[4]; if (es == 1) b[0] = (uint8_t)ch; else memcpy(b, &ch, 4);
    c->r[0] = ssb_write(sb, b, 1, es) ? ch : G_EOF;
}
static void ssb_overflow_c(CPU *c) { ssb_overflow(c, 1); }
static void ssb_overflow_w(CPU *c) { ssb_overflow(c, 4); }
static void ssb_xsputn(CPU *c, int es) {
    uint32_t sb = c->r[0], n = c->r[2];
    uint8_t *tmp = malloc((size_t)n * (size_t)es + 1); memcpy(tmp, M + c->r[1], (size_t)n * (size_t)es);
    c->r[0] = ssb_write(sb, tmp, n, es);
    free(tmp);
}
static void ssb_xsputn_c(CPU *c) { ssb_xsputn(c, 1); }
static void ssb_xsputn_w(CPU *c) { ssb_xsputn(c, 4); }
static void ssb_underflow(CPU *c, int es) {
    uint32_t sb = c->r[0];
    if (!(LD32(sb + 32) & OM_IN)) { c->r[0] = G_EOF; return; }
    ssb_take_writes(sb, es);
    ssb_point(sb, ssb_gofs(sb, es), ssb_pofs(sb, es), es);
    uint32_t g = LD32(sb + 8);
    c->r[0] = g < LD32(sb + 12) ? ch_at(g, 0, es) : G_EOF;
}
static void ssb_underflow_c(CPU *c) { ssb_underflow(c, 1); }
static void ssb_underflow_w(CPU *c) { ssb_underflow(c, 4); }
static void ssb_showmanyc(CPU *c, int es) {
    uint32_t sb = c->r[0];
    if (!(LD32(sb + 32) & OM_IN)) { c->r[0] = (uint32_t)-1; return; }
    ssb_take_writes(sb, es);
    ssb_point(sb, ssb_gofs(sb, es), ssb_pofs(sb, es), es);
    c->r[0] = (LD32(sb + 12) - LD32(sb + 8)) / (uint32_t)es;
}
static void ssb_showmanyc_c(CPU *c) { ssb_showmanyc(c, 1); }
static void ssb_showmanyc_w(CPU *c) { ssb_showmanyc(c, 4); }
static void ssb_pbackfail(CPU *c, int es) {   /* (ch): the get pointer goes back one */
    uint32_t sb = c->r[0], ch = c->r[1], g = LD32(sb + 8);
    if (g > LD32(sb + 4) && (ch == G_EOF || ch == ch_at(g - (uint32_t)es, 0, es))) {
        ST32(sb + 8, g - (uint32_t)es); c->r[0] = ch == G_EOF ? 0 : ch; return;
    }
    c->r[0] = G_EOF;
}
static void ssb_pbackfail_c(CPU *c) { ssb_pbackfail(c, 1); }
static void ssb_pbackfail_w(CPU *c) { ssb_pbackfail(c, 4); }
/* the stringbuf's text: what's been written (up to the put pointer) or else its string */
static uint32_t ssb_str(uint32_t sb, int es) {
    uint32_t b = LD32(sb + 16), pp = LD32(sb + 20), eg = LD32(sb + 12);
    if (pp) { uint32_t hi = pp > eg ? pp : eg; return make_es(M + b, (hi - b) / (uint32_t)es, 0, es); }
    return share_es(LD32(sb + 36), es);
}
static void ssb_init(uint32_t sb, uint32_t mode, int es) {   /* the stringbuf's own constructor */
    ST32(sb, vt_stringbuf[esi(es)]);
    for (int i = 4; i < 28; i += 4) ST32(sb + (uint32_t)i, 0);
    ST32(sb + 28, g_locale_imp); ST32(sb + 32, mode); ST32(sb + 36, empty_of(es));
    ssb_point(sb, 0, 0, es);
}

/* --- destructors: the string streams and stringbuf give back their string; deleting ones free the object.
   Thunks from the basic_ios part (virtual: the offset is in its vtable) and from ostream inside iostream (8). */
static void gdt_body(uint32_t self, uint32_t sb_off) { uint32_t s = self + sb_off + 36; rep_dispose(LD32(s)); ST32(s, g_empty + 12); }
#define GDT(kind, body) \
    static void gd1_##kind(CPU *c) { uint32_t self = c->r[0]; body; c->r[0] = self; } \
    static void gd0_##kind(CPU *c) { uint32_t self = c->r[0]; body; gfree(self); } \
    static void gvt1_##kind(CPU *c) { c->r[0] += LD32(LD32(c->r[0]) - 12); gd1_##kind(c); } \
    static void gvt0_##kind(CPU *c) { c->r[0] += LD32(LD32(c->r[0]) - 12); gd0_##kind(c); } \
    static void gnv1_##kind(CPU *c) { c->r[0] -= 8; gd1_##kind(c); } \
    static void gnv0_##kind(CPU *c) { c->r[0] -= 8; gd0_##kind(c); }
GDT(base, (void)self)
GDT(sbuf, gdt_body(self, 0))
GDT(oss, gdt_body(self, 4))
GDT(iss, gdt_body(self, 8))
GDT(ss, gdt_body(self, 12))
typedef struct { const char *cls; GuestFn d[6]; } GDtors;
static const GDtors g_dtors[] = {
    {"basic_stringbuf", {gd1_sbuf, gd0_sbuf, gvt1_sbuf, gvt0_sbuf, gnv1_sbuf, gnv0_sbuf}},
    {"basic_ostringstream", {gd1_oss, gd0_oss, gvt1_oss, gvt0_oss, gnv1_oss, gnv0_oss}},
    {"basic_istringstream", {gd1_iss, gd0_iss, gvt1_iss, gvt0_iss, gnv1_iss, gnv0_iss}},
    {"basic_stringstream", {gd1_ss, gd0_ss, gvt1_ss, gvt0_ss, gnv1_ss, gnv0_ss}},
    {"", {gd1_base, gd0_base, gvt1_base, gvt0_base, gnv1_base, gnv0_base}},
};
/* the native function for a vtable entry: its table, its place in it and the function's symbol */
static GuestFn gnu_virtual(const char *table, int slot, const char *fn) {
    int es = strstr(fn, "IwSt11char_traitsIwE") ? 4 : 1;
    size_t fl = strlen(fn);
    if (fl > 4 && (!strcmp(fn + fl - 4, "D1Ev") || !strcmp(fn + fl - 4, "D0Ev"))) {
        int d0 = fn[fl - 3] == '0', k = !strncmp(fn, "__ZTv0_n12_", 11) ? 2 : !strncmp(fn, "__ZThn8_", 8) ? 4 : 0;
        const char *cls = k == 2 ? fn + 11 : k == 4 ? fn + 8 : fn;
        for (size_t i = 0; i < sizeof g_dtors / sizeof *g_dtors; i++)
            if (!g_dtors[i].cls[0] || strstr(cls, g_dtors[i].cls)) return g_dtors[i].d[k + d0];
    }
    int string_buf = strstr(table, "basic_stringbuf") != NULL;
    switch (slot - 2) {   /* the streambuf virtual functions after D1 and D0 */
    case 2: return gsb_nop;                                        /* imbue */
    case 3: return gsb_setbuf;
    case 4: case 5: return gsb_seek_fail;                          /* seekoff, seekpos */
    case 6: return gsb_zero;                                       /* sync */
    case 7: return string_buf ? (es == 1 ? ssb_showmanyc_c : ssb_showmanyc_w) : gsb_zero;
    case 8: return es == 1 ? gsb_xsgetn_c : gsb_xsgetn_w;
    case 9: return string_buf ? (es == 1 ? ssb_underflow_c : ssb_underflow_w) : gsb_eof;
    case 10: return es == 1 ? gsb_uflow_c : gsb_uflow_w;
    case 11: return string_buf ? (es == 1 ? ssb_pbackfail_c : ssb_pbackfail_w) : gsb_eof;
    case 12: return string_buf ? (es == 1 ? ssb_xsputn_c : ssb_xsputn_w) : (es == 1 ? gsb_xsputn_c : gsb_xsputn_w);
    case 13: return string_buf ? (es == 1 ? ssb_overflow_c : ssb_overflow_w) : gsb_eof;
    }
    return NULL;
}

static const char *const gnu_tables[] = {
#include "gnu_vtables.inc"
};
#define NGT (sizeof gnu_tables / sizeof *gnu_tables)
static uint32_t gnu_table_addr[NGT];
static uint32_t gnu_table(const char *name, size_t len) {
    for (size_t i = 0; i < NGT; i++) {
        const char *n = gnu_tables[i] + 2;
        if (!strncmp(n, name, len) && n[len] == ' ') return gnu_table_addr[i];
    }
    return 0;
}
static void gnu_tables_setup(void) {
    for (size_t i = 0; i < NGT; i++) {   /* room for each, and its symbol */
        const char *t = gnu_tables[i], *sp = strchr(t + 2, ' ');
        uint32_t n = 0;
        for (const char *q = sp; q && *q; q = strchr(q + 1, ' ')) n++;
        gnu_table_addr[i] = gcalloc(n ? n : 1, 4);
        char name[160]; snprintf(name, sizeof name, "%.*s", (int)(sp - t - 2), t + 2);
        if (t[0] == 'T' || !strncmp(name, "__ZTV", 5)) rt_define_data(name, gnu_table_addr[i]);
    }
    for (size_t i = 0; i < NGT; i++) {   /* the entries */
        const char *t = gnu_tables[i], *sp = strchr(t + 2, ' ');
        char table[160]; snprintf(table, sizeof table, "%.*s", (int)(sp - t - 2), t + 2);
        int k = 0;
        for (const char *q = sp + 1; *q; k++) {
            const char *e = strchr(q, ' '); size_t l = e ? (size_t)(e - q) : strlen(q);
            char ent[200]; snprintf(ent, sizeof ent, "%.*s", (int)l, q);
            uint32_t v = 0;
            if (ent[0] == 'i') v = (uint32_t)atoi(ent + 1);
            else if (ent[0] == 'f') {
                GuestFn fn = gnu_virtual(table, k, ent + 1);
                if (fn) v = native_address(fn, "libstdc++ stream virtual");
            } else if (ent[0] == 'r') {
                const char *plus = strrchr(ent, '+');
                v = gnu_table(ent + 1, (size_t)(plus - ent - 1)) + 4 * (uint32_t)atoi(plus + 1);
            }
            ST32(gnu_table_addr[i] + 4 * (uint32_t)k, v);
            q += l; if (*q) q++;
        }
    }
    vt_stringbuf[0] = gnu_table("__ZTVSt15basic_stringbufIcSt11char_traitsIcESaIcEE", 50) + 8;
    vt_stringbuf[1] = gnu_table("__ZTVSt15basic_stringbufIwSt11char_traitsIwESaIwEE", 50) + 8;
    vt_basic_ios[0] = gnu_table("__ZTVSt9basic_iosIcSt11char_traitsIcEE", 38) + 8;
    vt_basic_ios[1] = gnu_table("__ZTVSt9basic_iosIwSt11char_traitsIwEE", 38) + 8;
    vt_ostringstream = gnu_table("__ZTVSt19basic_ostringstreamIcSt11char_traitsIcESaIcEE", 54);
}

/* --- ios_base, basic_ios and locale */
IMP(__ZNSt6localeC1Ev) { ST32(ARG(c, 0), g_locale_imp); RET(c, ARG(c, 0)); }
IMP(__ZNSt6localeD1Ev) { RET(c, ARG(c, 0)); }
static void ios_base_ctor(uint32_t ios) {
    ST32(ios + 24, 0); ST32(ios + 28, 0); ST32(ios + 32, 0);
    ST32(ios + 100, 8); ST32(ios + 104, ios + 36); ST32(ios + 108, g_locale_imp);
}
IMP(__ZNSt8ios_baseC2Ev) { ios_base_ctor(ARG(c, 0)); RET(c, ARG(c, 0)); }
IMP(__ZNSt8ios_baseD2Ev) { RET(c, ARG(c, 0)); }
static void basic_ios_init(uint32_t ios, uint32_t sb, int es) {   /* ios_base::_M_init, then basic_ios::init */
    ST32(ios + 4, 6); ST32(ios + 8, 0); ST32(ios + 12, FL_SKIPWS | FL_DEC); ST32(ios + 108, g_locale_imp);
    ST32(ios + 112, 0);
    if (es == 1) { M[ios + 116] = ' '; M[ios + 117] = 1; } else { ST32(ios + 116, ' '); M[ios + 120] = 1; }
    uint32_t o = ios_rdbuf_off(es);
    ST32(ios + o, sb); ST32(ios + o + 4, 0); ST32(ios + o + 8, 0); ST32(ios + o + 12, 0);
    ST32(ios + 16, 0); ST32(ios + 20, sb ? ST_GOOD : ST_BAD);
}
IMP(__ZNSt9basic_iosIcSt11char_traitsIcEE4initEPSt15basic_streambufIcS1_E) { basic_ios_init(ARG(c, 0), ARG(c, 1), 1); }
IMP(__ZNSt9basic_iosIwSt11char_traitsIwEE4initEPSt15basic_streambufIwS1_E) { basic_ios_init(ARG(c, 0), ARG(c, 1), 4); }
IMP(__ZNSt9basic_iosIwSt11char_traitsIwEE5clearESt12_Ios_Iostate) {
    uint32_t ios = ARG(c, 0); ST32(ios + 20, ARG(c, 1) | (LD32(ios + 124) ? 0 : ST_BAD));
}
IMP(__ZSt3hexRSt8ios_base) { uint32_t b = ARG(c, 0); ST32(b + 12, (LD32(b + 12) & ~(uint32_t)FL_BASEFIELD) | FL_HEX); RET(c, b); }
IMP(__ZSt3decRSt8ios_base) { uint32_t b = ARG(c, 0); ST32(b + 12, (LD32(b + 12) & ~(uint32_t)FL_BASEFIELD) | FL_DEC); RET(c, b); }

/* --- the string streams the library constructs */
IMP(__ZNSt19basic_ostringstreamIcSt11char_traitsIcESaIcEEC1ESt13_Ios_Openmode) {
    uint32_t o = ARG(c, 0), ios = o + 44, sb = o + 4;
    ios_base_ctor(ios);
    ssb_init(sb, ARG(c, 1) | OM_OUT, 1);
    basic_ios_init(ios, sb, 1);
    ST32(o, vt_ostringstream + 12); ST32(ios, vt_ostringstream + 32);
    RET(c, o);
}
IMP(__ZNSt19basic_ostringstreamIcSt11char_traitsIcESaIcEED1Ev) { uint32_t o = ARG(c, 0); gdt_body(o, 4); RET(c, o); }
IMP(__ZNKSt15basic_stringbufIcSt11char_traitsIcESaIcEE3strEv) { ST32(ARG(c, 0), ssb_str(ARG(c, 1), 1)); }
IMP(__ZNKSt15basic_stringbufIwSt11char_traitsIwESaIwEE3strEv) { ST32(ARG(c, 0), ssb_str(ARG(c, 1), 4)); }

/* --- output: numbers, padded to the width with the fill as the flags say */
static void os_put_text(CPU *c, uint32_t os, const char *t, int es) {
    uint32_t ios = ios_of(os);
    if (LD32(ios + 20)) return;
    uint32_t sb = LD32(ios + ios_rdbuf_off(es)), width = LD32(ios + 8), flags = LD32(ios + 12);
    uint32_t fill = es == 1 ? M[ios + 116] : LD32(ios + 116);
    ST32(ios + 8, 0);
    uint32_t n = (uint32_t)strlen(t), pad = width > n ? width - n : 0;
    uint32_t *buf = malloc(sizeof(uint32_t) * (n + pad + 1)), k = 0, i = 0;
    uint32_t pre = 0;   /* internal padding goes after a sign or 0x */
    if (flags & FL_INTERNAL) { if (t[0] == '-' || t[0] == '+') pre = 1; if (t[pre] == '0' && (t[pre + 1] == 'x' || t[pre + 1] == 'X')) pre += 2; }
    if (flags & FL_LEFT) { for (; i < n; i++) buf[k++] = (uint8_t)t[i]; while (pad--) buf[k++] = fill; }
    else if (flags & FL_INTERNAL) { for (; i < pre; i++) buf[k++] = (uint8_t)t[i]; while (pad--) buf[k++] = fill; for (; i < n; i++) buf[k++] = (uint8_t)t[i]; }
    else { while (pad--) buf[k++] = fill; for (; i < n; i++) buf[k++] = (uint8_t)t[i]; }
    if (!sb || gsb_sputn(c, sb, buf, k, es) != k) ios_add_state(ios, ST_BAD, es);
    free(buf);
}
static void os_put_int(CPU *c, uint32_t os, int64_t v, int is_signed, int es) {
    uint32_t flags = LD32(ios_of(os) + 12);
    char t[48];
    int up = (flags & FL_UPPERCASE) != 0;
    if ((flags & FL_BASEFIELD) == FL_HEX) snprintf(t, sizeof t, up ? "%s%llX" : "%s%llx", flags & FL_SHOWBASE ? (up ? "0X" : "0x") : "", (unsigned long long)(uint32_t)v);
    else if ((flags & FL_BASEFIELD) == FL_OCT) snprintf(t, sizeof t, "%s%llo", flags & FL_SHOWBASE && v ? "0" : "", (unsigned long long)(uint32_t)v);
    else if (is_signed) snprintf(t, sizeof t, flags & FL_SHOWPOS ? "%+lld" : "%lld", (long long)v);
    else snprintf(t, sizeof t, flags & FL_SHOWPOS ? "+%llu" : "%llu", (unsigned long long)v);
    os_put_text(c, os, t, es);
}
IMP(__ZNSolsEi) { os_put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1, 1); RET(c, ARG(c, 0)); }
IMP(__ZNSolsEl) { os_put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1, 1); RET(c, ARG(c, 0)); }
IMP(__ZNSolsEm) { os_put_int(c, ARG(c, 0), ARG(c, 1), 0, 1); RET(c, ARG(c, 0)); }
IMP(__ZNSo9_M_insertIlEERSoT_) { os_put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1, 1); RET(c, ARG(c, 0)); }
IMP(__ZNSo9_M_insertImEERSoT_) { os_put_int(c, ARG(c, 0), ARG(c, 1), 0, 1); RET(c, ARG(c, 0)); }
IMP(__ZNSt13basic_ostreamIwSt11char_traitsIwEElsEi) { os_put_int(c, ARG(c, 0), (int32_t)ARG(c, 1), 1, 4); RET(c, ARG(c, 0)); }

/* --- input: a word into a string */
static int g_isspace(uint32_t ch) { return ch == ' ' || (ch >= 9 && ch <= 13); }
static void is_read_word(CPU *c, uint32_t is, uint32_t str, int es) {
    uint32_t ios = ios_of(is), sb = LD32(ios + ios_rdbuf_off(es)), state = 0;
    ST32(is + 4, 0);   /* gcount */
    if (LD32(ios + 20) || !sb) { ios_add_state(ios, ST_FAIL, es); return; }
    uint32_t ch = gsb_sgetc(c, sb, es);
    if (LD32(ios + 12) & FL_SKIPWS) while (ch != G_EOF && g_isspace(ch)) { gsb_sbumpc(c, sb, es); ch = gsb_sgetc(c, sb, es); }
    int32_t width = (int32_t)LD32(ios + 8);
    uint32_t max = width > 0 ? (uint32_t)width : 0xFFFFFFFFu, n = 0, cap = 32;
    uint8_t *buf = malloc((size_t)cap * (size_t)es);
    while (n < max) {
        if (ch == G_EOF) { state |= ST_EOF; break; }
        if (g_isspace(ch)) break;
        if (n == cap) { cap *= 2; buf = realloc(buf, (size_t)cap * (size_t)es); }
        if (es == 1) buf[n] = (uint8_t)ch; else memcpy(buf + 4 * n, &ch, 4);
        n++;
        gsb_sbumpc(c, sb, es); ch = gsb_sgetc(c, sb, es);
    }
    ST32(ios + 8, 0);
    splice_es(str, 0, rep_len(LD32(str)), buf, n, es);
    free(buf);
    if (!n) state |= ST_FAIL;
    if (state) ios_add_state(ios, state, es);
}
IMP(__ZStrsIcSt11char_traitsIcESaIcEERSt13basic_istreamIT_T0_ES7_RSbIS4_S5_T1_E) { is_read_word(c, ARG(c, 0), ARG(c, 1), 1); RET(c, ARG(c, 0)); }
IMP(__ZStrsIwSt11char_traitsIwESaIwEERSt13basic_istreamIT_T0_ES7_RSbIS4_S5_T1_E) { is_read_word(c, ARG(c, 0), ARG(c, 1), 4); RET(c, ARG(c, 0)); }


void stdcxx_setup(void) {
    g_empty = gcalloc(1, 16);
    g_wempty = gcalloc(1, 16);
    rt_define_data("__ZNSbIwSt11char_traitsIwESaIwEE4_Rep20_S_empty_rep_storageE", g_wempty);
    rt_define_data("__ZNSs4_Rep20_S_empty_rep_storageE", g_empty);
    rt_define_data("__ZNSs4_Rep11_S_terminalE", gcalloc(1, 4));   /* the NUL char (Asphalt 4) */
    g_locale_imp = gcalloc(1, 64);
    gnu_tables_setup();
}
IMP(__ZNSs4_Rep10_M_destroyERKSaIcE) { if (ARG(c, 0) != g_empty) gfree(ARG(c, 0)); }   /* the _Rep itself (inline string code) */

/* libstdc++'s atomic counters (reference-counted strings and locales): Asphalt 4 */
IMP(__ZN9__gnu_cxx18__exchange_and_addEPVii) { RET(c, (uint32_t)__atomic_fetch_add((int32_t *)(M + ARG(c, 0)), (int32_t)ARG(c, 1), __ATOMIC_ACQ_REL)); }
IMP(__ZN9__gnu_cxx12__atomic_addEPVii) { __atomic_fetch_add((int32_t *)(M + ARG(c, 0)), (int32_t)ARG(c, 1), __ATOMIC_ACQ_REL); }
