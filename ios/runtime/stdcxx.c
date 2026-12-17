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
 * std::ostringstream: the game reserves the whole object; here its string buffer's string (offset 40) holds the text.
 * Constructors and destructors return `this` (the ARM C++ ABI). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void rt_define_data(const char *name, uint32_t addr);
uint32_t import_address(const char *name);

#define IMP(n) void IMP_##n(CPU *c)

static uint32_t g_empty;   /* _S_empty_rep_storage: [0][0][0] and a NUL */
static uint32_t empty_chars(void) { return g_empty + 12; }

/* ------------------------------------------------------------------ reps */
static uint32_t rep_len(uint32_t p) { return LD32(p - 12); }
static uint32_t rep_cap(uint32_t p) { return LD32(p - 8); }
static int32_t rep_refs(uint32_t p) { return (int32_t)LD32(p - 4); }
static int is_empty_rep(uint32_t p) { return p == empty_chars(); }

static uint32_t rep_new(uint32_t cap) {
    uint32_t r = gmalloc(12 + cap + 1);
    ST32(r, 0); ST32(r + 4, cap); ST32(r + 8, 0);
    M[r + 12] = 0;
    return r + 12;
}
static void rep_set_len(uint32_t p, uint32_t n) { if (!is_empty_rep(p)) { ST32(p - 12, n); M[p + n] = 0; } }
static void rep_dispose(uint32_t p) {
    if (!p || is_empty_rep(p)) return;
    int32_t r = rep_refs(p);
    if (r <= 0) gfree(p - 12);
    else ST32(p - 4, (uint32_t)(r - 1));
}
/* a string of these bytes (host copy: may come from the string being changed) */
static uint32_t make(const uint8_t *src, uint32_t n, uint32_t cap) {
    if (!n && !cap) return empty_chars();
    uint32_t p = rep_new(cap > n ? cap : n);
    if (n) memcpy(M + p, src, n);
    rep_set_len(p, n);
    return p;
}
/* the string's characters for sharing with a new copy */
static uint32_t share(uint32_t p) {
    if (is_empty_rep(p)) return p;
    if (rep_refs(p) < 0) return make(M + p, rep_len(p), 0);   /* leaked: never shared */
    ST32(p - 4, (uint32_t)(rep_refs(p) + 1));
    return p;
}
static uint32_t grow_to(uint32_t old_cap, uint32_t want) { uint32_t c2 = old_cap * 2; return want > c2 ? want : c2; }

/* replaces characters [pos, pos + del) of the string at s with `n` bytes from src (a host copy is taken) */
static void splice(uint32_t s, uint32_t pos, uint32_t del, const uint8_t *src, uint32_t n) {
    uint32_t p = LD32(s), len = rep_len(p);
    if (pos > len) pos = len;
    if (del > len - pos) del = len - pos;
    uint32_t nl = len - del + n;
    uint8_t *tmp = n ? malloc(n) : NULL;
    if (n) memcpy(tmp, src, n);
    if (!is_empty_rep(p) && rep_refs(p) <= 0 && nl <= rep_cap(p)) {
        memmove(M + p + pos + n, M + p + pos + del, len - pos - del);
        if (n) memcpy(M + p + pos, tmp, n);
        ST32(p - 4, 0);   /* changed: shareable again (a leaked string stops being leaked, as in libstdc++) */
        rep_set_len(p, nl);
    } else {
        uint32_t q = nl ? rep_new(grow_to(is_empty_rep(p) ? 0 : rep_cap(p), nl)) : empty_chars();
        if (nl) {
            memcpy(M + q, M + p, pos);
            if (n) memcpy(M + q + pos, tmp, n);
            memcpy(M + q + pos + n, M + p + pos + del, len - pos - del);
            rep_set_len(q, nl);
        }
        rep_dispose(p);
        ST32(s, q);
    }
    free(tmp);
}
/* the string gets a rep of its own that nobody else shares, marked leaked (a character reference is handed out) */
static void leak(uint32_t s) {
    uint32_t p = LD32(s);
    if (is_empty_rep(p) || rep_refs(p) < 0) return;
    if (rep_refs(p) > 0) { uint32_t q = make(M + p, rep_len(p), rep_cap(p)); rep_dispose(p); ST32(s, q); p = q; }
    ST32(p - 4, 0xFFFFFFFFu);
}
static int cmp_bytes(const uint8_t *a, uint32_t na, const uint8_t *b, uint32_t nb) {
    uint32_t n = na < nb ? na : nb;
    int r = n ? memcmp(a, b, n) : 0;
    return r ? r : (int)(na - nb);
}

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

/* ------------------------------------------------------------------ std::ostringstream */
#define OSS_STR 40   /* basic_stringbuf (at 4) + its _M_string (at 36) */
IMP(__ZNSt19basic_ostringstreamIcSt11char_traitsIcESaIcEEC1ESt13_Ios_Openmode) {
    uint32_t o = ARG(c, 0);
    ST32(o + OSS_STR, empty_chars());
    RET(c, o);
}
IMP(__ZNSt19basic_ostringstreamIcSt11char_traitsIcESaIcEED1Ev) {
    uint32_t o = ARG(c, 0);
    rep_dispose(LD32(o + OSS_STR));
    ST32(o + OSS_STR, empty_chars());
    RET(c, o);
}
static void oss_put(uint32_t o, const char *t) { splice(o + OSS_STR, rep_len(LD32(o + OSS_STR)), 0, (const uint8_t *)t, (uint32_t)strlen(t)); }
IMP(__ZNSolsEi) { char b[16]; snprintf(b, sizeof b, "%d", (int32_t)ARG(c, 1)); oss_put(ARG(c, 0), b); RET(c, ARG(c, 0)); }
IMP(__ZNSo9_M_insertIlEERSoT_) { char b[16]; snprintf(b, sizeof b, "%ld", (long)(int32_t)ARG(c, 1)); oss_put(ARG(c, 0), b); RET(c, ARG(c, 0)); }
IMP(__ZNKSt15basic_stringbufIcSt11char_traitsIcESaIcEE3strEv) {   /* result (hidden), the stringbuf (the stream + 4) */
    uint32_t out = ARG(c, 0), sb = ARG(c, 1);
    ST32(out, share(LD32(sb + OSS_STR - 4)));
}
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

void stdcxx_setup(void) {
    g_empty = gcalloc(1, 16);
    rt_define_data("__ZNSs4_Rep20_S_empty_rep_storageE", g_empty);
    rt_define_data("__ZNSs4_Rep11_S_terminalE", gcalloc(1, 4));   /* the NUL char (Asphalt 4) */
}
IMP(__ZNSs4_Rep10_M_destroyERKSaIcE) { if (ARG(c, 0) != g_empty) gfree(ARG(c, 0)); }   /* the _Rep itself (inline string code) */

/* libstdc++'s atomic counters (reference-counted strings and locales): Asphalt 4 */
IMP(__ZN9__gnu_cxx18__exchange_and_addEPVii) { RET(c, (uint32_t)__atomic_fetch_add((int32_t *)(M + ARG(c, 0)), (int32_t)ARG(c, 1), __ATOMIC_ACQ_REL)); }
IMP(__ZN9__gnu_cxx12__atomic_addEPVii) { __atomic_fetch_add((int32_t *)(M + ARG(c, 0)), (int32_t)ARG(c, 1), __ATOMIC_ACQ_REL); }
