/* Foundation and Core Foundation, as much as the game uses. */
#include "objc.h"
#include <pthread.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }

/* ------------------------------------------------------------------ autorelease pools */
static __thread uint32_t *pool_items; static __thread uint32_t pool_n, pool_cap;
static __thread uint32_t pool_marks[64]; static __thread int pool_depth;

uint32_t autorelease(uint32_t o) {
    if (!o) return 0;
    { extern uint32_t watch_addr(void); extern void watch_log(const char *, uint32_t); if (watch_addr() && o == watch_addr()) watch_log("autorelease", o); }
    if (pool_n == pool_cap) { pool_cap = pool_cap ? pool_cap * 2 : 256; pool_items = realloc(pool_items, pool_cap * 4); }
    pool_items[pool_n++] = o;
    return o;
}
static void release_obj(CPU *c, uint32_t o);
static void pool_drain_to(CPU *c, uint32_t mark) {
    while (pool_n > mark) release_obj(c, pool_items[--pool_n]);
}
void pool_push(void) { if (pool_depth < 64) pool_marks[pool_depth++] = pool_n; }
void pool_pop(CPU *c) { if (pool_depth) pool_drain_to(c, pool_marks[--pool_depth]); }

static void release_obj(CPU *c, uint32_t o) {
    if (!o) return;
    objc_send(c, o, S("release"), 0);
}

static uint32_t cls_bytes;
void autorelease_bytes(uint32_t p) { uint32_t o = objc_alloc(cls_bytes); ST32(o + 4, p); autorelease(o); }
NM(bytes_dealloc) { uint32_t self = SELF; gfree(LD32(self + 4)); gfree(self); }

/* ------------------------------------------------------------------ NSObject */
/* classes with C++ members: their constructors run, superclass first, as the runtime does at alloc */
static void cxx_construct(CPU *c, uint32_t cls, uint32_t o) {
    if (!cls) return;
    cxx_construct(c, class_super(cls), o);
    if ((LD32(class_ro(cls)) & 4) && lookup_imp(cls, S(".cxx_construct"))) {
        uint32_t imp = 0, ml = LD32(class_ro(cls) + 20);   /* this class's own, not an inherited one */
        if (ml) { uint32_t es = LD32(ml) & ~3u, n = LD32(ml + 4); if (es < 12) es = 12;
            for (uint32_t i = 0; i < n; i++) if (LD32(ml + 8 + es * i) == S(".cxx_construct")) imp = LD32(ml + 8 + es * i + 8); }
        if (imp) call_guest4(c, imp, o, S(".cxx_construct"), 0, 0);
    }
}
NM(o_alloc) { uint32_t cls = SELF, o = objc_alloc(cls); cxx_construct(c, cls, o); c->r[0] = o; }
NM(o_new) { uint32_t cls = SELF, o = objc_alloc(cls); cxx_construct(c, cls, o); c->r[0] = objc_send(c, o, S("init"), 0); }
NM(o_self) { (void)c; }
NM(o_class_m) { c->r[0] = object_class(SELF); }
NM(o_superclass) { c->r[0] = class_super(object_class(SELF)); }
NM(o_retain) { obj_retain(SELF); }
NM(o_release) {
    if (obj_release(SELF)) objc_send(c, SELF, S("dealloc"), 0);
}
NM(o_autorelease) { autorelease(SELF); }
NM(o_dealloc) { set_native_state(SELF, NULL); gfree(SELF); }
NM(o_retain_count) { c->r[0] = obj_retain_count(SELF); }
NM(o_responds) { c->r[0] = responds(SELF, c->r[2]); }
NM(o_instances_respond) { c->r[0] = lookup_imp(SELF, c->r[2]) != 0; }
NM(o_is_kind) { c->r[0] = is_kind_of(SELF, c->r[2]); }
NM(o_is_member) { c->r[0] = object_class(SELF) == c->r[2]; }
NM(o_is_equal) { c->r[0] = SELF == c->r[2]; }
NM(o_hash) { c->r[0] = SELF >> 4; }
NM(o_description) { char b[64]; snprintf(b, sizeof b, "<%s: 0x%08x>", class_name(object_class(SELF)), SELF); c->r[0] = ns_string(b); }
NM(o_perform) { uint32_t self = SELF, sel = c->r[2], a = c->r[3]; c->r[0] = objc_send(c, self, sel, 1, a); }
NM(o_perform2) { uint32_t self = SELF, sel = c->r[2], a = c->r[3], b = LD32(c->r[13]); c->r[0] = objc_send(c, self, sel, 2, a, b); }
NM(o_perform_main) {   /* performSelectorOnMainThread:withObject:waitUntilDone: -- we are single-threaded for UI */
    uint32_t self = SELF, sel = c->r[2], a = c->r[3]; objc_send(c, self, sel, 1, a);
}
NM(o_init) { (void)c; }
NM(o_class_class) { (void)c; }   /* +class returns self */
NM(o_copy) { obj_retain(SELF); }

/* ------------------------------------------------------------------ strings
 * NSString objects share CFConstantString's layout: isa, flags, UTF-8 pointer, length. */
static uint32_t cls_string, cls_mstring, cls_array, cls_marray, cls_dict, cls_number, cls_set,
    cls_charset, cls_date, cls_url, cls_timer;

static uint32_t make_string(uint32_t cls, const char *s, size_t n) {
    uint32_t o = objc_alloc(cls);
    uint32_t buf = gmalloc((uint32_t)n + 1);
    memcpy(M + buf, s, n); M[buf + n] = 0;
    ST32(o + 4, 0x7c8); ST32(o + 8, buf); ST32(o + 12, (uint32_t)n);
    return o;
}
uint32_t ns_string(const char *s) { return autorelease(make_string(cls_string, s, strlen(s))); }
uint32_t ns_string_new(const char *s) { return make_string(cls_string, s, strlen(s)); }
const char *ns_cstr(uint32_t str) {
    if (!str) return "";
    return STR(LD32(str + 8));
}
static uint32_t str_len(uint32_t s) { return s ? LD32(s + 12) : 0; }

/* a freed string's memory is kept for a while before it's reused, as the iPhone's allocator in
   practice does: some games keep an autoreleased string past its pool (Gangstar Vegas keeps its
   bundle identifier that way) and still read it later */
#define STRING_QUARANTINE 8192
static uint32_t quarantine[STRING_QUARANTINE];
static unsigned quarantine_at;
static pthread_mutex_t quarantine_lock = PTHREAD_MUTEX_INITIALIZER;
#define QUARANTINED 0x51a70001u   /* in the block header's free-list word, unused while a block is allocated; never
                                    a real link (those are 16-byte aligned) */
NM(s_dealloc) {
    uint32_t self = SELF;
    set_native_state(self, NULL);
    pthread_mutex_lock(&quarantine_lock);
    /* a string that's released again after its dealloc (a game that kept it past its pool and released it once
       more) would go into the quarantine twice and be freed twice, the second time freeing whatever had been
       made in its memory since (Gangstar Vegas: an NSArray, then crashes through freed objects) */
    if (LD32(self - 16 + 4) != 0x6d656d21u /* not a heap block: a constant string */ || LD32(self - 16 + 8) == QUARANTINED) {
        pthread_mutex_unlock(&quarantine_lock);
        static int told; if (LD32(self - 16 + 8) == QUARANTINED && !told++) rt_log("[string] a string released after its dealloc (%08x): ignored", self);
        return;
    }
    ST32(self - 16 + 8, QUARANTINED);
    uint32_t old = quarantine[quarantine_at];
    quarantine[quarantine_at] = self;
    quarantine_at = (quarantine_at + 1) % STRING_QUARANTINE;
    pthread_mutex_unlock(&quarantine_lock);
    if (old) {
        if (object_class(old) != objc_class("__NSCFConstantString")) gfree(LD32(old + 8));
        gfree(old);
    }
}
NM(s_with_cstring) { c->r[0] = autorelease(make_string(cls_string, STR(c->r[2]), strlen(STR(c->r[2])))); }
NM(s_with_fsrep) { c->r[0] = autorelease(make_string(cls_string, STR(c->r[2]), c->r[3])); }
NM(s_init_bytes) {   /* initWithBytesNoCopy:length:encoding:freeWhenDone: */
    uint32_t self = SELF, bytes = c->r[2], len = c->r[3];
    uint32_t buf = gmalloc(len + 1);
    memcpy(M + buf, M + bytes, len); M[buf + len] = 0;
    ST32(self + 4, 0x7c8); ST32(self + 8, buf); ST32(self + 12, len);
    if (LD32(c->r[13] + 4)) gfree(bytes);
}
NM(s_init_bytes_copy) {   /* initWithBytes:length:encoding: (UTF-16 isn't converted) */
    uint32_t self = SELF, bytes = c->r[2], len = c->r[3];
    uint32_t buf = gmalloc(len + 1);
    memcpy(M + buf, M + bytes, len); M[buf + len] = 0;
    ST32(self + 4, 0x7c8); ST32(self + 8, buf); ST32(self + 12, len);
}
NM(s_init_chars) {   /* initWithCharacters:length: — UTF-16 units to UTF-8 */
    uint32_t self = SELF, src = c->r[2], n = c->r[3];
    uint32_t buf = gmalloc(n * 3 + 1), o = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t u = M[src + 2 * i] | (M[src + 2 * i + 1] << 8);
        if (u < 0x80) M[buf + o++] = (uint8_t)u;
        else if (u < 0x800) { M[buf + o++] = (uint8_t)(0xc0 | u >> 6); M[buf + o++] = (uint8_t)(0x80 | (u & 63)); }
        else { M[buf + o++] = (uint8_t)(0xe0 | u >> 12); M[buf + o++] = (uint8_t)(0x80 | ((u >> 6) & 63)); M[buf + o++] = (uint8_t)(0x80 | (u & 63)); }
    }
    M[buf + o] = 0;
    ST32(self + 4, 0x7c8); ST32(self + 8, buf); ST32(self + 12, o);
}
NM(s_init_cstring) { uint32_t self = SELF; const char *s = STR(c->r[2]); size_t n = strlen(s);
    uint32_t buf = gmalloc((uint32_t)n + 1); memcpy(M + buf, s, n + 1);
    ST32(self + 4, 0x7c8); ST32(self + 8, buf); ST32(self + 12, (uint32_t)n); }
/* -sizeWithFont: (and its forms with a width or line breaks): the text's size, estimated from the font's point size
 * (UIFont {isa, point size}); a CGSize, so returned through the hidden pointer in r0, self in r1, the font in r3 */
NM(s_size_with_font) {
    uint32_t out = c->r[0], self = c->r[1], font = c->r[3];
    float pt = font ? u2f(LD32(font + 4)) : 17.0f;
    if (!(pt > 0 && pt < 500)) pt = 17.0f;
    uint32_t n = 0, len = LD32(self + 12), p = LD32(self + 8);
    for (uint32_t i = 0; i < len; i++) if ((M[p + i] & 0xc0) != 0x80) n++;
    ST32(out, f2u(n * pt * 0.55f));
    ST32(out + 4, f2u(pt * 1.2f));
}
NM(s_init) { uint32_t self = SELF; ST32(self + 8, gcalloc(1, 1)); ST32(self + 12, 0); }
NM(s_utf8) { c->r[0] = LD32(SELF + 8); }
NM(s_cstring_enc) {   /* cStringUsingEncoding: UTF-16 for NSUnicodeStringEncoding (10), else the bytes */
    uint32_t enc = c->r[2];
    if (enc != 10 && enc != 0x94000100u && enc != 0x90000100u) { c->r[0] = LD32(SELF + 8); return; }
    const uint8_t *s = (const uint8_t *)ns_cstr(SELF);
    uint32_t n = str_len(SELF), out = gmalloc(2 * n + 2), k = 0;
    for (uint32_t i = 0; i < n;) {        /* UTF-8 to UTF-16 (BMP) */
        uint32_t ch = s[i++];
        if (ch >= 0xe0 && i + 1 < n + 1) { ch = ((ch & 15) << 12) | ((s[i] & 63) << 6) | (s[i + 1] & 63); i += 2; }
        else if (ch >= 0xc0) { ch = ((ch & 31) << 6) | (s[i] & 63); i++; }
        ST16(out + 2 * k++, ch);
    }
    ST16(out + 2 * k, 0);
    autorelease_bytes(out);
    c->r[0] = out;
}
NM(s_length) { c->r[0] = str_len(SELF); }
NM(s_bytes_len) {   /* lengthOfBytesUsingEncoding: / maximumLengthOfBytesUsingEncoding: */
    uint32_t enc = c->r[2];
    c->r[0] = (enc == 10 || enc == 0x94000100u || enc == 0x90000100u) ? 2 * str_len(SELF) : (uint32_t)strlen(ns_cstr(SELF));
}
NM(s_data_enc) {   /* dataUsingEncoding: (and ...allowLossyConversion:): the bytes, UTF-16 for NSUnicodeStringEncoding */
    uint32_t enc = c->r[2], cs = 0, n, self = SELF;
    if (enc == 10 || enc == 0x94000100u || enc == 0x90000100u) {
        cs = objc_send(c, self, objc_sel("cStringUsingEncoding:"), 1, enc);
        n = 2 * str_len(self);
    } else { cs = LD32(self + 8); n = (uint32_t)strlen(ns_cstr(self)); }
    c->r[0] = objc_send(c, objc_class("NSData"), objc_sel("dataWithBytes:length:"), 2, cs, n);
}
NM(s_default_cenc) { c->r[0] = 30; }   /* NSMacOSRomanStringEncoding, as on the iPhone */
NM(s_char_at) { c->r[0] = M[LD32(SELF + 8) + c->r[2]]; }
NM(s_is_equal) {
    uint32_t o = c->r[2];
    c->r[0] = o && str_len(o) == str_len(SELF) && !memcmp(M + LD32(o + 8), M + LD32(SELF + 8), str_len(o));
}
NM(s_hash) { uint32_t h = 0; const char *s = ns_cstr(SELF); while (*s) h = h * 31 + (uint8_t)*s++; c->r[0] = h; }
NM(s_substring_to) {
    uint32_t n = c->r[2]; if (n > str_len(SELF)) n = str_len(SELF);
    c->r[0] = autorelease(make_string(cls_string, ns_cstr(SELF), n));
}
NM(s_substring_from) {
    uint32_t n = c->r[2], l = str_len(SELF); if (n > l) n = l;
    c->r[0] = autorelease(make_string(cls_string, ns_cstr(SELF) + n, l - n));
}
NM(s_copy) { c->r[0] = make_string(cls_string, ns_cstr(SELF), str_len(SELF)); }
NM(s_description) { (void)c; }
NM(s_get_cstring) {   /* getCString:maxLength:encoding: */
    uint32_t n = c->r[3], l = str_len(SELF);
    if (l + 1 > n) { c->r[0] = 0; return; }
    memcpy(M + c->r[2], ns_cstr(SELF), l + 1); c->r[0] = 1;
}
NM(s_is_absolute) { const char *s = ns_cstr(SELF); c->r[0] = s[0] == '/' || s[0] == '~'; }
NM(s_write_file) {   /* writeToFile:atomically:(encoding:error:) -- as UTF-8 */
    char p[1024]; FILE *f = c->r[2] ? fopen(host_path(ns_cstr(c->r[2]), p, sizeof p), "wb") : NULL;
    if (!f) { c->r[0] = 0; return; }
    const char *s = ns_cstr(SELF); size_t n = strlen(s);
    c->r[0] = fwrite(s, 1, n, f) == n;
    fclose(f);
}
static void get_cstring(CPU *c, uint32_t self, uint32_t buf, uint32_t max) {
    uint32_t l = str_len(self);
    if (max && l + 1 > max) l = max - 1;
    memcpy(M + buf, ns_cstr(self), l); M[buf + l] = 0;
    (void)c;
}
NM(s_get_cstring_plain) { get_cstring(c, SELF, c->r[2], 0); }   /* getCString: (deprecated: no length given) */
NM(s_get_cstring_max) { get_cstring(c, SELF, c->r[2], c->r[3]); }   /* getCString:maxLength: */
NM(s_append_path) {
    const char *a = ns_cstr(SELF), *b = ns_cstr(c->r[2]);
    size_t la = strlen(a); char *t = malloc(la + strlen(b) + 2);
    sprintf(t, "%s%s%s", a, (la && a[la - 1] == '/') ? "" : "/", b);
    c->r[0] = ns_string(t); free(t);
}
NM(s_append) {
    const char *a = ns_cstr(SELF), *b = ns_cstr(c->r[2]);
    char *t = malloc(strlen(a) + strlen(b) + 1); sprintf(t, "%s%s", a, b);
    c->r[0] = ns_string(t); free(t);
}
NM(s_int_value) { c->r[0] = (uint32_t)atoi(ns_cstr(SELF)); }

/* character sets: a 256-bit map in guest memory at +4 */
NM(cs_with_string) {
    uint32_t o = objc_alloc(cls_charset);
    const char *s = ns_cstr(c->r[2]);
    for (; *s; s++) M[o + 4 + (uint8_t)*s] = 1;
    c->r[0] = autorelease(o);
}
NM(cs_inverted) {
    uint32_t o = objc_alloc(cls_charset);
    for (int i = 0; i < 256; i++) M[o + 4 + i] = !M[SELF + 4 + i];
    c->r[0] = autorelease(o);
}
NM(cs_member) { c->r[0] = c->r[2] < 256 ? M[SELF + 4 + c->r[2]] : 0; }

/* ------------------------------------------------------------------ arrays and sets: isa, count, items */
uint32_t ns_array(const uint32_t *items, uint32_t n) {
    uint32_t o = objc_alloc(cls_array), p = gmalloc(4 * (n ? n : 1));
    for (uint32_t i = 0; i < n; i++) { ST32(p + 4 * i, items[i]); obj_retain(items[i]); }
    ST32(o + 4, n); ST32(o + 8, p); ST32(o + 12, n ? n : 1);
    return o;
}
uint32_t ns_set(const uint32_t *items, uint32_t n) {
    uint32_t o = ns_array(items, n); ST32(o, cls_set); return o;
}
void ns_array_add(uint32_t a, uint32_t item) {
    uint32_t n = LD32(a + 4), cap = LD32(a + 12), p = LD32(a + 8);
    if (n == cap) { uint32_t np = gmalloc(8 * cap); memcpy(M + np, M + p, 4 * n); gfree(p); p = np; ST32(a + 8, p); ST32(a + 12, cap * 2); }
    ST32(p + 4 * n, item); obj_retain(item); ST32(a + 4, n + 1);
}
NM(a_dealloc) {
    uint32_t n = LD32(SELF + 4), p = LD32(SELF + 8);
    uint32_t self = SELF;
    for (uint32_t i = 0; i < n; i++) release_obj(c, LD32(p + 4 * i));
    gfree(p); gfree(self);
}
NM(a_count) { c->r[0] = LD32(SELF + 4); }
NM(a_object_at) { uint32_t i = c->r[2]; c->r[0] = i < LD32(SELF + 4) ? LD32(LD32(SELF + 8) + 4 * i) : 0; }
NM(a_any) { c->r[0] = LD32(SELF + 4) ? LD32(LD32(SELF + 8)) : 0; }
NM(a_last) { uint32_t n = LD32(SELF + 4); c->r[0] = n ? LD32(LD32(SELF + 8) + 4 * (n - 1)) : 0; }
NM(a_all) { c->r[0] = autorelease(ns_array((uint32_t *)PTR(LD32(SELF + 8)), LD32(SELF + 4))); }
NM(a_enumerate) {   /* countByEnumeratingWithState:objects:count: */
    uint32_t st = c->r[2], n = LD32(SELF + 4);
    if (LD32(st) >= n) { c->r[0] = 0; return; }
    ST32(st + 4, LD32(SELF + 8) + 4 * LD32(st));
    ST32(st + 8, SELF + 4);                     /* mutations pointer: the count */
    uint32_t left = n - LD32(st);
    ST32(st, n);
    c->r[0] = left;
}
NM(a_joined) {
    uint32_t n = LD32(SELF + 4), p = LD32(SELF + 8);
    const char *sep = ns_cstr(c->r[2]);
    size_t total = 1;
    for (uint32_t i = 0; i < n; i++) total += strlen(ns_cstr(LD32(p + 4 * i))) + strlen(sep);
    char *t = calloc(1, total);
    for (uint32_t i = 0; i < n; i++) { if (i) strcat(t, sep); strcat(t, ns_cstr(LD32(p + 4 * i))); }
    c->r[0] = ns_string(t); free(t);
}
NM(s_components_by_set) {
    uint32_t set = c->r[2];
    const char *s = ns_cstr(SELF);
    uint32_t arr = autorelease(ns_array(NULL, 0));
    size_t start = 0, l = strlen(s);
    for (size_t i = 0; i <= l; i++) {
        if (i == l || M[set + 4 + (uint8_t)s[i]]) {
            uint32_t part = make_string(cls_string, s + start, i - start);
            ns_array_add(arr, part); release_obj(c, part);
            start = i + 1;
        }
    }
    c->r[0] = arr;
}
NM(a_array) { c->r[0] = autorelease(ns_array(NULL, 0)); }
NM(a_add) { ns_array_add(SELF, c->r[2]); }

/* ------------------------------------------------------------------ dictionaries: isa, count, keys, values */
static void remove_at_index(CPU *c, uint32_t a, uint32_t i);
NM(d_with_objects_and_keys) {
    /* varargs: obj, key, obj, key, ..., nil; r2, r3 then the stack */
    uint32_t vals[64], keys[64], n = 0;
    uint32_t sp = c->r[13];
    uint32_t args[130]; int na = 0;
    args[na++] = c->r[2]; args[na++] = c->r[3];
    while (na < 128) { args[na] = LD32(sp + 4 * (uint32_t)(na - 2)); na++; if (!args[na - 1] && (na % 2) == 1) break; }
    for (int i = 0; i + 1 < na && args[i] && n < 64; i += 2) { vals[n] = args[i]; keys[n] = args[i + 1]; n++; }
    uint32_t o = objc_alloc(cls_dict);
    ST32(o + 4, n); ST32(o + 8, ns_array(keys, n)); ST32(o + 12, ns_array(vals, n));
    c->r[0] = autorelease(o);
}
static uint32_t dict_get(CPU *c, uint32_t d, uint32_t key) {
    uint32_t n = LD32(d + 4), ka = LD32(LD32(d + 8) + 8), va = LD32(LD32(d + 12) + 8);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = LD32(ka + 4 * i);
        if (k == key || objc_send(c, k, S("isEqual:"), 1, key)) return LD32(va + 4 * i);
    }
    return 0;
}
NM(d_object_for_key) { uint32_t self = SELF, k = c->r[2]; c->r[0] = dict_get(c, self, k); }
NM(d_count) { c->r[0] = LD32(SELF + 4); }
/* mutable dictionaries: the key and value arrays grow together */
static void dict_ready(uint32_t d) {
    if (!LD32(d + 8)) { uint32_t k = ns_array(NULL, 0), v = ns_array(NULL, 0); ST32(d + 8, k); ST32(d + 12, v); ST32(d + 4, 0); }
}
static int dict_index(CPU *c, uint32_t d, uint32_t key) {
    uint32_t n = LD32(d + 4), ka = LD32(LD32(d + 8) + 8);
    for (uint32_t i = 0; i < n; i++) { uint32_t k = LD32(ka + 4 * i); if (k == key || objc_send(c, k, S("isEqual:"), 1, key)) return (int)i; }
    return -1;
}
NM(md_init) { dict_ready(SELF); }
NM(md_new) { uint32_t d = objc_alloc(SELF); dict_ready(d); c->r[0] = autorelease(d); }
NM(md_set) {   /* setObject:forKey: (copies the key, as Foundation does) */
    uint32_t d = SELF, v = c->r[2], k = c->r[3];
    dict_ready(d);
    if (!k) return;
    int i = dict_index(c, d, k);
    if (!v) { if (i >= 0) { remove_at_index(c, LD32(d + 8), (uint32_t)i); remove_at_index(c, LD32(d + 12), (uint32_t)i); ST32(d + 4, LD32(d + 4) - 1); } return; }
    if (i >= 0) {
        uint32_t va = LD32(LD32(d + 12) + 8), old = LD32(va + 4 * (uint32_t)i);
        obj_retain(v); ST32(va + 4 * (uint32_t)i, v); release_obj(c, old);
        return;
    }
    uint32_t kc = is_kind_of(k, cls_string) ? make_string(cls_string, ns_cstr(k), str_len(k)) : (obj_retain(k), k);
    ns_array_add(LD32(d + 8), kc); release_obj(c, kc);
    ns_array_add(LD32(d + 12), v);
    ST32(d + 4, LD32(d + 4) + 1);
}
NM(md_remove) { uint32_t d = SELF; dict_ready(d); int i = c->r[2] ? dict_index(c, d, c->r[2]) : -1;
    if (i >= 0) { remove_at_index(c, LD32(d + 8), (uint32_t)i); remove_at_index(c, LD32(d + 12), (uint32_t)i); ST32(d + 4, LD32(d + 4) - 1); } }
NM(md_remove_all) { uint32_t d = SELF; dict_ready(d); while (LD32(d + 4)) { uint32_t n = LD32(d + 4) - 1; remove_at_index(c, LD32(d + 8), n); remove_at_index(c, LD32(d + 12), n); ST32(d + 4, n); } }
NM(d_object_for_key_safe) { uint32_t d = SELF; c->r[0] = LD32(d + 8) && c->r[2] ? dict_get(c, d, c->r[2]) : 0; }
NM(d_all_keys) { uint32_t d = SELF; c->r[0] = LD32(d + 8) ? objc_send(c, LD32(d + 8), S("allObjects"), 0) : autorelease(ns_array(NULL, 0)); }
NM(d_all_values) { uint32_t d = SELF; c->r[0] = LD32(d + 12) ? objc_send(c, LD32(d + 12), S("allObjects"), 0) : autorelease(ns_array(NULL, 0)); }
NM(d_enumerate) {   /* fast enumeration goes over the keys */
    uint32_t d = SELF;
    if (!LD32(d + 8)) { c->r[0] = 0; return; }
    c->r[0] = objc_send(c, LD32(d + 8), S("countByEnumeratingWithState:objects:count:"), 3, c->r[2], c->r[3], LD32(c->r[13]));
}
NM(d_with_object_for_key) {
    uint32_t d = objc_alloc(objc_class("NSMutableDictionary")); dict_ready(d);
    objc_send(c, d, S("setObject:forKey:"), 2, c->r[2], c->r[3]);
    c->r[0] = autorelease(d);
}
NM(d_file_size) { uint32_t self = SELF, v = dict_get(c, self, ns_string("NSFileSize")); c->r[0] = v ? LD32(v + 4) : 0; c->r[1] = 0; }
NM(d_file_date) { uint32_t self = SELF; c->r[0] = dict_get(c, self, ns_string("NSFileModificationDate")); }
NM(d_dealloc) { uint32_t self = SELF; release_obj(c, LD32(self + 8)); release_obj(c, LD32(self + 12)); gfree(self); }

/* ------------------------------------------------------------------ numbers: isa, value */
uint32_t ns_number_int(int v) { uint32_t o = objc_alloc(cls_number); ST32(o + 4, (uint32_t)v); return autorelease(o); }
NM(n_with_bool) { c->r[0] = ns_number_int(c->r[2] != 0); }
NM(n_with_int) { c->r[0] = ns_number_int((int)c->r[2]); }
NM(n_value) { c->r[0] = LD32(SELF + 4); }
NM(n_is_equal) { uint32_t o = c->r[2]; c->r[0] = o && object_class(o) == cls_number && LD32(o + 4) == LD32(SELF + 4); }

/* ------------------------------------------------------------------ dates, timers, run loops */
double now_seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

NM(dt_distant_future) { uint32_t o = objc_alloc(cls_date); double d = 1e12; memcpy(M + o + 8, &d, 8); c->r[0] = autorelease(o); }
NM(dt_date) { uint32_t o = objc_alloc(cls_date); double d = now_seconds(); memcpy(M + o + 8, &d, 8); c->r[0] = autorelease(o); }

typedef struct Timer {
    uint32_t obj;            /* the NSTimer (0 for a CF timer) */
    uint32_t target, sel, userinfo;
    uint32_t cf_callout, cf_info;
    double interval, next;
    int repeats, valid;
    int done;   /* fired (once) or invalidated: the slot may be used again */
} Timer;
static Timer timers[64];
static int ntimers;

static Timer *add_timer(void) {
    for (int i = 0; i < ntimers; i++) if (timers[i].done) { memset(&timers[i], 0, sizeof timers[i]); return &timers[i]; }
    if (ntimers == 64) rt_fatal(NULL, "too many timers");
    return &timers[ntimers++];
}

NM(tm_scheduled) {   /* scheduledTimerWithTimeInterval:target:selector:userInfo:repeats: */
    double iv; memcpy(&iv, (uint32_t[]){c->r[2], c->r[3]}, 8);
    uint32_t sp = c->r[13];
    Timer *t = add_timer();
    t->obj = objc_alloc(cls_timer);
    t->interval = iv < 0.0001 ? 0.0001 : iv;
    t->target = LD32(sp); t->sel = LD32(sp + 4); t->userinfo = LD32(sp + 8); t->repeats = (int)LD32(sp + 12);
    t->next = now_seconds() + t->interval; t->valid = 1;
    obj_retain(t->target);
    set_native_state(t->obj, t);
    static int logged; if (logged++ < 3) rt_log("[timer] %.4fs -> %s on %s", t->interval, sel_name(t->sel), class_name(object_class(t->target)));
    c->r[0] = t->obj;  /* retained by the run loop */
}
/* a timer's slot is used again once it has fired or been invalidated, so an old NSTimer the game still holds
   must not reach the slot's new timer (Blades of Fury invalidates its fired one-shot frame timers) */
NM(tm_invalidate) { Timer *t = native_state(SELF); if (t && t->obj == SELF) { t->valid = 0; t->done = 1; } }
NM(tm_userinfo) { Timer *t = native_state(SELF); c->r[0] = t && t->obj == SELF ? t->userinfo : 0; }

IMP(_CFRunLoopGetMain) { RET(c, 1); }
IMP(_CFRunLoopTimerCreate) {   /* (alloc, fireDate, interval, flags, order, callout, context) */
    double fire = ARGD(c, 1), iv = ARGD(c, 3);
    Timer *t = add_timer();
    t->interval = iv;
    t->cf_callout = ARG(c, 7);
    uint32_t ctx = ARG(c, 8);
    t->cf_info = ctx ? LD32(ctx + 4) : 0;
    t->repeats = iv > 0;
    t->next = now_seconds() + (fire > 0 ? 0 : 0);
    t->obj = gcalloc(1, 16);
    set_native_state(t->obj, t);
    t->valid = 0;   /* until added */
    (void)fire;
    RET(c, t->obj);
}
IMP(_CFRunLoopAddTimer) { Timer *t = native_state(ARG(c, 1)); if (t) { t->valid = 1; t->next = now_seconds() + t->interval; } }
IMP(_CFAbsoluteTimeGetCurrent) { RETD(c, (double)time(NULL) - 978307200.0 + (now_seconds() - (long)now_seconds())); }

/* runs the timers that are due; returns the time until the next one */
double run_timers(CPU *c) {
    double t = now_seconds(), wait = 0.05;
    for (int i = 0; i < ntimers; i++) {
        Timer *tm = &timers[i];
        if (!tm->valid) continue;
        if (tm->next <= t) {
            tm->next = tm->repeats ? (tm->next + tm->interval > t ? tm->next + tm->interval : t + tm->interval) : 0;
            if (!tm->repeats) { tm->valid = 0; tm->done = 1; }
            pool_push();
            if (tm->cf_callout) call_guest4(c, tm->cf_callout, tm->obj, tm->cf_info, 0, 0);
            else objc_send(c, tm->target, tm->sel, 1, tm->obj);
            pool_pop(c);
        }
        if (tm->valid && tm->next - t < wait) wait = tm->next - t;
    }
    return wait < 0 ? 0 : wait;
}

void run_loop_once(CPU *c, double max_wait);   /* uikit.c */
NM(rl_current) { static uint32_t rl; if (!rl) rl = objc_alloc(objc_class("NSRunLoop")); c->r[0] = rl; }
NM(rl_run_mode) {   /* runMode:beforeDate: one pass of the loop */
    run_loop_once(c, 0.02); c->r[0] = 1;
}

/* ------------------------------------------------------------------ bundles, files, URLs */
uint32_t url_with(const char *path) {
    uint32_t o = objc_alloc(cls_url);
    ST32(o + 4, ns_string_new(path));
    return o;
}
NM(b_main) { static uint32_t b; if (!b) b = objc_alloc(objc_class("NSBundle")); c->r[0] = b; }
NM(b_resource_path) { c->r[0] = ns_string(rt_bundle_path); }
NM(b_path_for_resource) {   /* pathForResource:ofType: */
    char p[2048]; const char *t = c->r[3] ? ns_cstr(c->r[3]) : "";
    snprintf(p, sizeof p, "%s/%s%s%s", rt_bundle_path, ns_cstr(c->r[2]), *t ? "." : "", t);
    struct stat st; c->r[0] = stat(p, &st) ? 0 : ns_string(p);
}
NM(fm_default) { static uint32_t f; if (!f) f = objc_alloc(objc_class("NSFileManager")); c->r[0] = f; }
NM(fm_chdir) { c->r[0] = chdir(ns_cstr(c->r[2])) == 0; }
NM(fm_exists) { struct stat st; c->r[0] = stat(ns_cstr(c->r[2]), &st) == 0; }
NM(fm_remove) { c->r[0] = remove(ns_cstr(c->r[2])) == 0; }
NM(fm_copy) {
    FILE *in = fopen(ns_cstr(c->r[2]), "rb"), *out = in ? fopen(ns_cstr(c->r[3]), "wb") : NULL;
    if (in && out) { char b[65536]; size_t n; while ((n = fread(b, 1, sizeof b, in))) fwrite(b, 1, n, out); }
    if (in) fclose(in); if (out) fclose(out);
    c->r[0] = in && out;
}
NM(u_with_string) { c->r[0] = autorelease(url_with(ns_cstr(c->r[2]))); }
NM(u_dealloc) { uint32_t self = SELF; release_obj(c, LD32(self + 4)); gfree(self); }

IMP(_CFBundleGetMainBundle) { RET(c, 1); }
IMP(_CFBundleCopyBundleURL) { RET(c, url_with(rt_bundle_path)); }
IMP(_CFURLCopyFileSystemPath) { RET(c, ns_string_new(ns_cstr(LD32(ARG(c, 0) + 4)))); }
IMP(_CFURLCopyLastPathComponent) {
    const char *p = ns_cstr(LD32(ARG(c, 0) + 4)), *s = strrchr(p, '/');
    RET(c, ns_string_new(s ? s + 1 : p));
}
/* CFURLCreateStringByAddingPercentEscapes(alloc, string, leave, escape, encoding): a new string */
IMP(_CFURLCreateStringByAddingPercentEscapes) {
    const char *in = ARG(c, 1) ? ns_cstr(ARG(c, 1)) : "", *leave = ARG(c, 2) ? ns_cstr(ARG(c, 2)) : "", *esc = ARG(c, 3) ? ns_cstr(ARG(c, 3)) : "";
    size_t n = strlen(in); char *out = malloc(n * 3 + 1), *o = out;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        int keep = (isalnum(*p) || strchr("-._~:/?#[]@!$&'()*+,;=", *p)) && !strchr(esc, *p);
        if (strchr(leave, *p) && *p != '%') keep = 1;
        if (keep) *o++ = (char)*p; else o += sprintf(o, "%%%02X", *p);
    }
    *o = 0;
    RET(c, make_string(cls_string, out, (uint32_t)strlen(out))); free(out);
}
IMP(_CFURLCreateCopyAppendingPathComponent) {
    char p[2048]; snprintf(p, sizeof p, "%s/%s", ns_cstr(LD32(ARG(c, 1) + 4)), ns_cstr(ARG(c, 2)));
    RET(c, url_with(p));
}
IMP(_CFURLCreateCopyDeletingLastPathComponent) {
    char p[2048]; snprintf(p, sizeof p, "%s", ns_cstr(LD32(ARG(c, 1) + 4)));
    char *s = strrchr(p, '/'); if (s && s != p) *s = 0;
    RET(c, url_with(p));
}
IMP(_CFRelease) { if (ARG(c, 0) > 16) release_obj(c, ARG(c, 0)); }
IMP(_CFRetain) { obj_retain(ARG(c, 0)); }
IMP(_CFStringCreateMutableCopy) { RET(c, make_string(cls_string, ns_cstr(ARG(c, 2)), str_len(ARG(c, 2)))); }
IMP(_CFStringNormalize) { }
IMP(_CFStringGetCString) {
    uint32_t s = ARG(c, 0), buf = ARG(c, 1), n = ARG(c, 2), l = str_len(s);
    if (l + 1 > n) { RET(c, 0); return; }
    memcpy(M + buf, ns_cstr(s), l + 1); RET(c, 1);
}
IMP(_NSSearchPathForDirectoriesInDomains) {
    uint32_t s = ns_string_new(rt_documents_path);
    RET(c, autorelease(ns_array(&s, 1)));
    obj_release(s);
}

/* ------------------------------------------------------------------ CADisplayLink: a timer at the
 * screen's rate (60 Hz, divided by frameInterval) that passes the link to its target */
NM(dl_create) {   /* +displayLinkWithTarget:selector: */
    Timer *t = add_timer();
    t->obj = objc_alloc(objc_class("CADisplayLink"));
    t->target = c->r[2]; t->sel = c->r[3]; t->interval = 1.0 / 60; t->repeats = 1; t->valid = 0;
    obj_retain(t->target);
    set_native_state(t->obj, t);
    c->r[0] = autorelease(t->obj);
}
NM(dl_add) { Timer *t = native_state(SELF); if (t && t->obj == SELF && !t->done) { obj_retain(SELF); t->valid = 1; t->next = now_seconds() + t->interval; } }
NM(dl_invalidate) { Timer *t = native_state(SELF); if (t && t->obj == SELF) { t->valid = 0; t->done = 1; } }
NM(dl_set_interval) { Timer *t = native_state(SELF); int n = (int)c->r[2]; if (t) t->interval = (n < 1 ? 1 : n) / 60.0; }
NM(dl_interval) { Timer *t = native_state(SELF); c->r[0] = t ? (uint32_t)(t->interval * 60 + 0.5) : 1; }
NM(dl_set_paused) { Timer *t = native_state(SELF); if (t && t->obj == SELF && !t->done) { t->valid = !c->r[2]; t->next = now_seconds() + t->interval; } }
NM(dl_timestamp) { double d = now_seconds(); uint64_t u; memcpy(&u, &d, 8); c->r[0] = (uint32_t)u; c->r[1] = (uint32_t)(u >> 32); }
NM(dl_duration) { Timer *t = native_state(SELF); double d = t ? t->interval : 1.0 / 60; uint64_t u; memcpy(&u, &d, 8); c->r[0] = (uint32_t)u; c->r[1] = (uint32_t)(u >> 32); }

/* ------------------------------------------------------------------ string comparison:
 * compare: / compare:options: (NSCaseInsensitiveSearch 1, NSNumericSearch 64) */
static int compare_strings(const char *a, const char *b, uint32_t opts) {
    while (*a && *b) {
        if ((opts & 64) && isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            unsigned long x = strtoul(a, (char **)&a, 10), y = strtoul(b, (char **)&b, 10);
            if (x != y) return x < y ? -1 : 1;
            continue;
        }
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (opts & 1) { x = tolower(x); y = tolower(y); }
        if (x != y) return x < y ? -1 : 1;
        a++; b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}
NM(s_compare) { c->r[0] = (uint32_t)compare_strings(ns_cstr(SELF), c->r[2] ? ns_cstr(c->r[2]) : "", 0); }
NM(s_compare_opts) { c->r[0] = (uint32_t)compare_strings(ns_cstr(SELF), c->r[2] ? ns_cstr(c->r[2]) : "", c->r[3]); }
NM(s_case_compare) { c->r[0] = (uint32_t)compare_strings(ns_cstr(SELF), c->r[2] ? ns_cstr(c->r[2]) : "", 1); }

/* the text %@ prints: a string as it is, anything else its -description */
const char *object_text(uint32_t o) {
    if (!o) return "(null)";
    if (is_kind_of(o, cls_string)) return ns_cstr(o);
    uint32_t d = objc_send(current_cpu, o, objc_sel("description"), 0);
    return d && is_kind_of(d, cls_string) ? ns_cstr(d) : "(object)";
}
/* +stringWithFormat: / -initWithFormat: (the format in r2, its arguments from r3 on) */
typedef struct { CPU *c; int reg; uint32_t mem; } ArgCursor;
char *guest_format(const char *fmt, ArgCursor *a);
static char *format_from(CPU *c, uint32_t fmt, int first) { ArgCursor a = {c, first, c->r[13]}; return guest_format(fmt ? ns_cstr(fmt) : "", &a); }
NM(s_with_format) { char *t = format_from(c, c->r[2], 3); c->r[0] = autorelease(make_string(cls_string, t, strlen(t))); free(t); }
NM(s_init_format) {
    uint32_t self = SELF; char *t = format_from(c, c->r[2], 3); size_t n = strlen(t);
    uint32_t buf = gmalloc((uint32_t)n + 1); memcpy(M + buf, t, n + 1); free(t);
    ST32(self + 4, 0x7c8); ST32(self + 8, buf); ST32(self + 12, (uint32_t)n);
}
NM(s_append_format) {   /* stringByAppendingFormat: */
    char *t = format_from(c, c->r[2], 3); const char *s0 = ns_cstr(SELF);
    size_t a = strlen(s0), n = strlen(t); char *u = malloc(a + n + 1); memcpy(u, s0, a); memcpy(u + a, t, n + 1);
    c->r[0] = autorelease(make_string(cls_string, u, a + n)); free(u); free(t);
}
NM(s_float_value) { c->r[0] = f2u((float)atof(ns_cstr(SELF))); }
NM(s_double_value) { double d = atof(ns_cstr(SELF)); uint64_t u; memcpy(&u, &d, 8); c->r[0] = (uint32_t)u; c->r[1] = (uint32_t)(u >> 32); }
NM(s_bool_value) { const char *t = ns_cstr(SELF); while (*t == ' ') t++; c->r[0] = *t == 'Y' || *t == 'y' || *t == 'T' || *t == 't' || (*t >= '1' && *t <= '9'); }

/* the app's Info.plist as a dictionary: string values only (what games ask for) */
int plist_string(const char *data, size_t len, const char *key, char *out, size_t n);
static char *info_plist; static size_t info_len;
static uint32_t info_value(const char *key) {
    if (!info_plist) {
        char p[1200]; snprintf(p, sizeof p, "%s/Info.plist", rt_bundle_path);
        FILE *f = fopen(p, "rb");
        if (!f) return 0;
        fseek(f, 0, SEEK_END); info_len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
        info_plist = malloc(info_len + 1);
        if (fread(info_plist, 1, info_len, f) != info_len) info_len = 0;
        info_plist[info_len] = 0; fclose(f);
    }
    char v[1024];
    return key && plist_string(info_plist, info_len, key, v, sizeof v) ? ns_string(v) : 0;
}
NM(b_info) { static uint32_t d; if (!d) d = objc_alloc(objc_class("__PPNInfoDictionary")); c->r[0] = d; }
NM(b_info_key) { c->r[0] = info_value(c->r[2] ? ns_cstr(c->r[2]) : NULL); }
NM(id_object) { c->r[0] = info_value(c->r[2] ? ns_cstr(c->r[2]) : NULL); }

/* file manager extras */
NM(fm_contents) {
    uint32_t path = c->r[2];
    c->r[0] = path ? objc_send(c, objc_class("NSData"), objc_sel("dataWithContentsOfFile:"), 1, path) : 0;
}
NM(fm_attributes) {   /* attributesOfItemAtPath:error: -- NSFileSize and NSFileType */
    struct stat st; char p[1024];
    if (!c->r[2] || stat(host_path(ns_cstr(c->r[2]), p, sizeof p), &st)) { if (c->r[3]) ST32(c->r[3], 0); c->r[0] = 0; return; }
    uint32_t date = objc_alloc(cls_date); double t = (double)st.st_mtime - 978307200.0; memcpy(M + date + 8, &t, 8); autorelease(date);
    uint32_t keys[3] = {ns_string("NSFileSize"), ns_string("NSFileType"), ns_string("NSFileModificationDate")};
    uint32_t vals[3] = {ns_number_int((int)st.st_size), ns_string(S_ISDIR(st.st_mode) ? "NSFileTypeDirectory" : "NSFileTypeRegular"), date};
    uint32_t o = objc_alloc(cls_dict);
    ST32(o + 4, 3); ST32(o + 8, ns_array(keys, 3)); ST32(o + 12, ns_array(vals, 3));
    c->r[0] = autorelease(o);
}
NM(fm_fs_attributes) {   /* attributesOfFileSystemForPath:error: -- sizes (in a 32-bit number: 2 GB free of 16) */
    uint32_t keys[4] = {ns_string("NSFileSystemSize"), ns_string("NSFileSystemFreeSize"),
                        ns_string("NSFileSystemNodes"), ns_string("NSFileSystemFreeNodes")};
    uint32_t vals[4] = {ns_number_int(0x7fffffff), ns_number_int(0x7fffffff), ns_number_int(1000000), ns_number_int(900000)};
    uint32_t o = objc_alloc(cls_dict);
    ST32(o + 4, 4); ST32(o + 8, ns_array(keys, 4)); ST32(o + 12, ns_array(vals, 4));
    if (c->r[3]) ST32(c->r[3], 0);
    c->r[0] = autorelease(o);
}
NM(fm_create_dir) {   /* createDirectoryAtPath:withIntermediateDirectories:attributes:error: */
    char p[1024]; if (!c->r[2]) { c->r[0] = 0; return; }
    host_path(ns_cstr(c->r[2]), p, sizeof p);
    for (char *q = p + 1; *q; q++) if (*q == '/' && c->r[3]) { *q = 0; mkdir(p, 0755); *q = '/'; }
    c->r[0] = mkdir(p, 0755) == 0 || errno == EEXIST;
}

/* numbers: more ways to read them */
NM(n_float) { c->r[0] = f2u((float)(int32_t)LD32(SELF + 4)); }
NM(n_double) { double d = (int32_t)LD32(SELF + 4); uint64_t u; memcpy(&u, &d, 8); c->r[0] = (uint32_t)u; c->r[1] = (uint32_t)(u >> 32); }
NM(n_long_long) { int64_t v = (int32_t)LD32(SELF + 4); c->r[0] = (uint32_t)v; c->r[1] = (uint32_t)((uint64_t)v >> 32); }
NM(n_description) { char b[32]; snprintf(b, sizeof b, "%d", (int32_t)LD32(SELF + 4)); c->r[0] = ns_string(b); }
NM(n_with_float) { c->r[0] = ns_number_int((int)u2f(c->r[2])); }

/* mutable arrays made with alloc/init start empty with room for one */
static void array_ready(uint32_t a) { if (!LD32(a + 12)) { ST32(a + 8, gmalloc(16)); ST32(a + 12, 4); ST32(a + 4, 0); } }
NM(a_init) { array_ready(SELF); }
NM(a_with_capacity) { uint32_t a = objc_alloc(SELF); array_ready(a); c->r[0] = autorelease(a); }
NM(a_init_capacity) { array_ready(SELF); }
static int index_of(CPU *c, uint32_t a, uint32_t o) {
    uint32_t n = LD32(a + 4), p = LD32(a + 8);
    for (uint32_t i = 0; i < n; i++) { uint32_t x = LD32(p + 4 * i); if (x == o || (x && o && objc_send(c, x, objc_sel("isEqual:"), 1, o))) return (int)i; }
    return -1;
}
NM(a_contains) { c->r[0] = index_of(c, SELF, c->r[2]) >= 0; }
NM(a_index_of) { int i = index_of(c, SELF, c->r[2]); c->r[0] = i < 0 ? 0x7fffffff : (uint32_t)i; }
static void remove_at(CPU *c, uint32_t a, uint32_t i) {
    uint32_t n = LD32(a + 4), p = LD32(a + 8);
    if (i >= n) return;
    uint32_t o = LD32(p + 4 * i);
    memmove(M + p + 4 * i, M + p + 4 * i + 4, 4 * (n - i - 1));
    ST32(a + 4, n - 1);
    release_obj(c, o);
}
NM(a_remove_at) { remove_at(c, SELF, c->r[2]); }
static void remove_at_index(CPU *c, uint32_t a, uint32_t i) { remove_at(c, a, i); }
NM(a_remove) { uint32_t self = SELF, o = c->r[2]; int i; while ((i = index_of(c, self, o)) >= 0) remove_at(c, self, (uint32_t)i); }
NM(a_remove_last) { uint32_t n = LD32(SELF + 4); if (n) remove_at(c, SELF, n - 1); }
NM(a_remove_all) { uint32_t self = SELF; while (LD32(self + 4)) remove_at(c, self, LD32(self + 4) - 1); }
NM(a_insert_at) {
    uint32_t a = SELF, o = c->r[2], i = c->r[3];
    array_ready(a); ns_array_add(a, o);                 /* grows it; then moved into place */
    uint32_t n = LD32(a + 4), p = LD32(a + 8);
    if (i < n - 1) { memmove(M + p + 4 * i + 4, M + p + 4 * i, 4 * (n - 1 - i)); ST32(p + 4 * i, o); }
}

/* NSValue holding a pointer (a CGPoint/CGRect value would need more) */
NM(v_with_pointer) { uint32_t o = objc_alloc(objc_class("NSValue")); ST32(o + 4, c->r[2]); c->r[0] = autorelease(o); }
NM(v_pointer) { c->r[0] = LD32(SELF + 4); }
NM(v_is_equal) { uint32_t o = c->r[2]; c->r[0] = o && object_class(o) == object_class(SELF) && LD32(o + 4) == LD32(SELF + 4); }

/* +arrayWithObjects: (nil-terminated: r2, r3, then the stack) */
NM(a_with_objects) {
    uint32_t items[256], n = 0, sp = c->r[13];
    for (int k = 0; n < 256; k++) {
        uint32_t o = k == 0 ? c->r[2] : k == 1 ? c->r[3] : LD32(sp + 4 * (uint32_t)(k - 2));
        if (!o) break;
        items[n++] = o;
    }
    c->r[0] = autorelease(ns_array(items, n));
}
NM(a_with_object) { uint32_t o = c->r[2]; c->r[0] = autorelease(ns_array(&o, o ? 1 : 0)); }

/* ------------------------------------------------------------------ user defaults
 * Strings and numbers are kept in "<documents>/.ppn_defaults" (one "key\ttype\tvalue" line each);
 * other objects are kept for the run only. */
typedef struct Pref { char key[128]; char type; char text[512]; double num; uint32_t obj; } Pref;
static Pref prefs[256];
static int nprefs, prefs_loaded;
static uint32_t cls_defaults, the_defaults;

static void prefs_path(char *p, size_t n) { snprintf(p, n, "%s/.ppn_defaults", rt_documents_path); }
static void prefs_load(void) {
    if (prefs_loaded) return;
    prefs_loaded = 1;
    char p[1100]; prefs_path(p, sizeof p);
    FILE *f = fopen(p, "r"); if (!f) return;
    char line[800];
    while (nprefs < 256 && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *t1 = strchr(line, '\t'); if (!t1) continue; *t1++ = 0;
        char *t2 = strchr(t1, '\t'); if (!t2) continue; *t2++ = 0;
        Pref *q = &prefs[nprefs++]; memset(q, 0, sizeof *q);
        snprintf(q->key, sizeof q->key, "%s", line); q->type = *t1;
        if (q->type == 's') snprintf(q->text, sizeof q->text, "%s", t2); else q->num = atof(t2);
    }
    fclose(f);
}
static void prefs_save(void) {
    char p[1100]; prefs_path(p, sizeof p);
    FILE *f = fopen(p, "w"); if (!f) return;
    for (int i = 0; i < nprefs; i++) {
        Pref *q = &prefs[i];
        if (q->type == 's') fprintf(f, "%s\ts\t%s\n", q->key, q->text);
        else if (q->type == 'n') fprintf(f, "%s\tn\t%.17g\n", q->key, q->num);
    }
    fclose(f);
}
static Pref *pref_find(uint32_t key, int create) {
    prefs_load();
    if (!key) return NULL;
    const char *k = ns_cstr(key);
    for (int i = 0; i < nprefs; i++) if (!strcmp(prefs[i].key, k)) return &prefs[i];
    if (!create || nprefs == 256) return NULL;
    Pref *q = &prefs[nprefs++]; memset(q, 0, sizeof *q);
    snprintf(q->key, sizeof q->key, "%s", k);
    return q;
}
static void pref_clear(CPU *c, Pref *q) { if (q->obj) release_obj(c, q->obj); q->obj = 0; q->type = 0; }
static double pref_number(Pref *q) { return !q ? 0 : q->type == 'n' ? q->num : q->type == 's' ? atof(q->text) : 0; }

NM(ud_standard) {
    if (!the_defaults) { the_defaults = objc_alloc(cls_defaults); prefs_load(); }
    c->r[0] = the_defaults;
}
NM(ud_object) {
    Pref *q = pref_find(c->r[2], 0);
    const char *k = c->r[2] ? ns_cstr(c->r[2]) : "";
    /* the system's own settings, read through the game's defaults (NSGlobalDomain) */
    if ((!q || !q->type) && !strcmp(k, "AppleLanguages")) { uint32_t en = ns_string("en"); c->r[0] = ns_array(&en, 1); return; }
    if ((!q || !q->type) && !strcmp(k, "AppleLocale")) { c->r[0] = ns_string("en_GB"); return; }
    if (!q || !q->type) c->r[0] = 0;
    else if (q->type == 's') c->r[0] = ns_string(q->text);
    else if (q->type == 'n') c->r[0] = ns_number_int((int)q->num);
    else c->r[0] = q->obj;
}
NM(ud_string) { Pref *q = pref_find(c->r[2], 0); c->r[0] = q && q->type == 's' ? ns_string(q->text) : 0; }
NM(ud_int) { c->r[0] = (uint32_t)(int)pref_number(pref_find(c->r[2], 0)); }
NM(ud_bool) { c->r[0] = pref_number(pref_find(c->r[2], 0)) != 0; }
NM(ud_float) { float v = (float)pref_number(pref_find(c->r[2], 0)); memcpy(&c->r[0], &v, 4); }
NM(ud_set_object) {   /* setObject:forKey: */
    uint32_t v = c->r[2];
    Pref *q = pref_find(c->r[3], 1); if (!q) return;
    pref_clear(c, q);
    if (!v) return;
    if (is_kind_of(v, cls_string)) { q->type = 's'; snprintf(q->text, sizeof q->text, "%s", ns_cstr(v)); }
    else if (is_kind_of(v, cls_number)) { q->type = 'n'; q->num = (int)LD32(v + 4); }
    else { q->type = 'o'; q->obj = v; obj_retain(v); }
}
static void ud_set_num(CPU *c, double v, uint32_t key) {
    Pref *q = pref_find(key, 1); if (!q) return;
    pref_clear(c, q); q->type = 'n'; q->num = v;
}
NM(ud_set_int) { ud_set_num(c, (int)c->r[2], c->r[3]); }
NM(ud_set_bool) { ud_set_num(c, c->r[2] != 0, c->r[3]); }
NM(ud_set_float) { float v; memcpy(&v, &c->r[2], 4); ud_set_num(c, v, c->r[3]); }
NM(ud_remove) { Pref *q = pref_find(c->r[2], 0); if (q) pref_clear(c, q); }
NM(ud_sync) { prefs_save(); c->r[0] = 1; }
NM(ud_register) {   /* registerDefaults: -- values only fill keys that aren't set */
    uint32_t d = c->r[2]; if (!d) return;
    uint32_t n = LD32(d + 4), ka = LD32(LD32(d + 8) + 8), va = LD32(LD32(d + 12) + 8);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = LD32(ka + 4 * i), v = LD32(va + 4 * i);
        Pref *q = pref_find(k, 0);
        if (q && q->type) continue;
        q = pref_find(k, 1); if (!q) break;
        if (is_kind_of(v, cls_string)) { q->type = 's'; snprintf(q->text, sizeof q->text, "%s", ns_cstr(v)); }
        else if (is_kind_of(v, cls_number)) { q->type = 'n'; q->num = (int)LD32(v + 4); }
    }
}

/* ------------------------------------------------------------------ setup */
NM(pool_init) { pool_push(); }
NM(pool_release) { pool_pop(c); gfree(SELF); }

static NClass *K;
#define DEF(sel, fn) native_method(K, sel, fn)

void foundation_setup(void) {
    K = native_class("NSObject", NULL, 4);
    DEF("+alloc", o_alloc); DEF("+allocWithZone:", o_alloc); DEF("+new", o_new); DEF("+class", o_class_class);
    DEF("+self", o_self); DEF("+instancesRespondToSelector:", o_instances_respond); DEF("+initialize", o_init);
    DEF("+retain", o_self); DEF("+release", o_init); DEF("+autorelease", o_self);
    DEF("init", o_self); DEF("self", o_self); DEF("class", o_class_m); DEF("superclass", o_superclass);
    DEF("retain", o_retain); DEF("release", o_release); DEF("autorelease", o_autorelease);
    DEF("dealloc", o_dealloc); DEF("retainCount", o_retain_count); DEF("respondsToSelector:", o_responds);
    DEF("isKindOfClass:", o_is_kind); DEF("isMemberOfClass:", o_is_member); DEF("isEqual:", o_is_equal);
    DEF("hash", o_hash); DEF("description", o_description); DEF("performSelector:withObject:", o_perform);
    DEF("performSelector:", o_perform); DEF("performSelector:withObject:withObject:", o_perform2);
    DEF("performSelectorOnMainThread:withObject:waitUntilDone:", o_perform_main);
    DEF("copy", o_copy);
    /* class objects answer instance methods of the root class too */
    K = native_class("__PPNBytes", "NSObject", 8); cls_bytes = native_class_addr(K);
    DEF("dealloc", bytes_dealloc);
    K = native_class("NSAutoreleasePool", "NSObject", 8);
    DEF("init", pool_init); DEF("release", pool_release); DEF("drain", pool_release);
    K = native_class("NSString", "NSObject", 16); cls_string = native_class_addr(K);
    DEF("+stringWithCString:encoding:", s_with_cstring); DEF("+stringWithUTF8String:", s_with_cstring);
    DEF("+stringWithCString:", s_with_cstring); DEF("+stringWithFormat:", s_with_format);
    DEF("initWithFormat:", s_init_format); DEF("stringByAppendingFormat:", s_append_format);
    DEF("floatValue", s_float_value); DEF("doubleValue", s_double_value); DEF("boolValue", s_bool_value);
    DEF("+stringWithFileSystemRepresentation:length:", s_with_fsrep);
    DEF("initWithBytesNoCopy:length:encoding:freeWhenDone:", s_init_bytes);
    DEF("initWithBytes:length:encoding:", s_init_bytes_copy); DEF("initWithCharacters:length:", s_init_chars);
    DEF("initWithUTF8String:", s_init_cstring); DEF("initWithCString:encoding:", s_init_cstring); DEF("initWithCString:", s_init_cstring);
    DEF("sizeWithFont:", s_size_with_font); DEF("sizeWithFont:forWidth:lineBreakMode:", s_size_with_font);
    DEF("sizeWithFont:constrainedToSize:", s_size_with_font); DEF("sizeWithFont:constrainedToSize:lineBreakMode:", s_size_with_font); DEF("init", s_init);
    DEF("UTF8String", s_utf8); DEF("lengthOfBytesUsingEncoding:", s_bytes_len); DEF("maximumLengthOfBytesUsingEncoding:", s_bytes_len);
    DEF("+defaultCStringEncoding", s_default_cenc); DEF("dataUsingEncoding:", s_data_enc); DEF("dataUsingEncoding:allowLossyConversion:", s_data_enc); DEF("cStringUsingEncoding:", s_cstring_enc); DEF("cString", s_utf8);
    DEF("fileSystemRepresentation", s_utf8);
    DEF("length", s_length); DEF("characterAtIndex:", s_char_at); DEF("isEqualToString:", s_is_equal);
    DEF("isEqual:", s_is_equal); DEF("hash", s_hash); DEF("compare:", s_compare); DEF("compare:options:", s_compare_opts);
    DEF("caseInsensitiveCompare:", s_case_compare); DEF("substringToIndex:", s_substring_to);
    DEF("substringFromIndex:", s_substring_from); DEF("copy", s_copy); DEF("description", s_description);
    DEF("getCString:maxLength:encoding:", s_get_cstring); DEF("getCString:", s_get_cstring_plain);
    DEF("isAbsolutePath", s_is_absolute); DEF("writeToFile:atomically:encoding:error:", s_write_file); DEF("writeToFile:atomically:", s_write_file); DEF("getCString:maxLength:", s_get_cstring_max); DEF("stringByAppendingPathComponent:", s_append_path);
    DEF("stringByAppendingString:", s_append); DEF("intValue", s_int_value);
    DEF("componentsSeparatedByCharactersInSet:", s_components_by_set); DEF("dealloc", s_dealloc);
    K = native_class("NSMutableString", "NSString", 16); cls_mstring = native_class_addr(K);
    K = native_class("__NSCFConstantString", "NSString", 16);
    DEF("retain", o_self); DEF("release", o_init); DEF("autorelease", o_self);
    rt_define_data("___CFConstantStringClassReference", native_class_addr(K));
    K = native_class("NSCharacterSet", "NSObject", 4 + 256); cls_charset = native_class_addr(K);
    DEF("+characterSetWithCharactersInString:", cs_with_string); DEF("invertedSet", cs_inverted);
    DEF("characterIsMember:", cs_member);
    K = native_class("NSArray", "NSObject", 16); cls_array = native_class_addr(K);
    DEF("+array", a_array); DEF("+arrayWithObjects:", a_with_objects); DEF("+arrayWithObject:", a_with_object); DEF("count", a_count); DEF("objectAtIndex:", a_object_at); DEF("lastObject", a_last);
    DEF("countByEnumeratingWithState:objects:count:", a_enumerate); DEF("componentsJoinedByString:", a_joined);
    DEF("containsObject:", a_contains); DEF("indexOfObject:", a_index_of);
    DEF("dealloc", a_dealloc);
    K = native_class("NSMutableArray", "NSArray", 16); cls_marray = native_class_addr(K);
    DEF("addObject:", a_add); DEF("init", a_init); DEF("+arrayWithCapacity:", a_with_capacity);
    DEF("initWithCapacity:", a_init_capacity); DEF("removeObject:", a_remove); DEF("removeObjectAtIndex:", a_remove_at);
    DEF("removeLastObject", a_remove_last); DEF("removeAllObjects", a_remove_all); DEF("insertObject:atIndex:", a_insert_at);
    K = native_class("NSValue", "NSObject", 8);
    DEF("+valueWithPointer:", v_with_pointer); DEF("pointerValue", v_pointer); DEF("isEqual:", v_is_equal);
    DEF("nonretainedObjectValue", v_pointer); DEF("+valueWithNonretainedObject:", v_with_pointer);
    K = native_class("NSSet", "NSObject", 16); cls_set = native_class_addr(K);
    DEF("count", a_count); DEF("anyObject", a_any); DEF("allObjects", a_all);
    DEF("countByEnumeratingWithState:objects:count:", a_enumerate); DEF("dealloc", a_dealloc);
    K = native_class("NSDictionary", "NSObject", 16); cls_dict = native_class_addr(K);
    DEF("+dictionaryWithObjectsAndKeys:", d_with_objects_and_keys); DEF("objectForKey:", d_object_for_key);
    DEF("count", d_count); DEF("dealloc", d_dealloc); DEF("valueForKey:", d_object_for_key_safe);
    DEF("allKeys", d_all_keys); DEF("allValues", d_all_values); DEF("countByEnumeratingWithState:objects:count:", d_enumerate);
    DEF("+dictionaryWithObject:forKey:", d_with_object_for_key); DEF("fileSize", d_file_size);
    DEF("fileModificationDate", d_file_date);
    K = native_class("NSMutableDictionary", "NSDictionary", 16);
    DEF("init", md_init); DEF("+dictionary", md_new); DEF("+dictionaryWithCapacity:", md_new);
    DEF("initWithCapacity:", md_init); DEF("setObject:forKey:", md_set); DEF("setValue:forKey:", md_set);
    DEF("removeObjectForKey:", md_remove); DEF("removeAllObjects", md_remove_all);
    DEF("objectForKey:", d_object_for_key_safe); DEF("valueForKey:", d_object_for_key_safe);
    K = native_class("NSNumber", "NSObject", 8); cls_number = native_class_addr(K);
    DEF("+numberWithBool:", n_with_bool); DEF("+numberWithInt:", n_with_int); DEF("boolValue", n_value);
    DEF("intValue", n_value); DEF("isEqual:", n_is_equal); DEF("integerValue", n_value); DEF("unsignedIntValue", n_value);
    DEF("unsignedIntegerValue", n_value); DEF("floatValue", n_float); DEF("doubleValue", n_double);
    DEF("+numberWithLong:", n_with_int); DEF("+numberWithUnsignedLong:", n_with_int); DEF("longLongValue", n_long_long); DEF("unsignedLongLongValue", n_long_long); DEF("description", n_description);
    DEF("stringValue", n_description); DEF("+numberWithInteger:", n_with_int); DEF("+numberWithUnsignedInt:", n_with_int);
    DEF("+numberWithFloat:", n_with_float);
    K = native_class("NSDate", "NSObject", 16); cls_date = native_class_addr(K);
    DEF("+distantFuture", dt_distant_future); DEF("+date", dt_date);
    K = native_class("NSTimer", "NSObject", 8); cls_timer = native_class_addr(K);
    DEF("+scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", tm_scheduled);
    DEF("invalidate", tm_invalidate); DEF("userInfo", tm_userinfo);
    K = native_class("NSRunLoop", "NSObject", 8);
    DEF("+currentRunLoop", rl_current); DEF("+mainRunLoop", rl_current); DEF("runMode:beforeDate:", rl_run_mode);
    K = native_class("NSBundle", "NSObject", 8);
    DEF("+mainBundle", b_main); DEF("resourcePath", b_resource_path); DEF("bundlePath", b_resource_path);
    DEF("pathForResource:ofType:", b_path_for_resource); DEF("infoDictionary", b_info);
    DEF("objectForInfoDictionaryKey:", b_info_key);
    K = native_class("__PPNInfoDictionary", "NSObject", 8);
    DEF("objectForKey:", id_object); DEF("valueForKey:", id_object);
    K = native_class("NSFileManager", "NSObject", 8);
    DEF("+defaultManager", fm_default); DEF("changeCurrentDirectoryPath:", fm_chdir);
    DEF("fileExistsAtPath:", fm_exists); DEF("removeFileAtPath:handler:", fm_remove);
    DEF("copyPath:toPath:handler:", fm_copy); DEF("contentsAtPath:", fm_contents);
    DEF("attributesOfItemAtPath:error:", fm_attributes); DEF("attributesOfFileSystemForPath:error:", fm_fs_attributes); DEF("fileAttributesAtPath:traverseLink:", fm_attributes);
    DEF("createDirectoryAtPath:withIntermediateDirectories:attributes:error:", fm_create_dir);
    K = native_class("NSURL", "NSObject", 8); cls_url = native_class_addr(K);
    DEF("+URLWithString:", u_with_string); DEF("dealloc", u_dealloc);
    K = native_class("CADisplayLink", "NSObject", 8);
    DEF("+displayLinkWithTarget:selector:", dl_create); DEF("addToRunLoop:forMode:", dl_add);
    DEF("removeFromRunLoop:forMode:", dl_invalidate); DEF("invalidate", dl_invalidate);
    DEF("setFrameInterval:", dl_set_interval); DEF("frameInterval", dl_interval); DEF("setPaused:", dl_set_paused);
    DEF("timestamp", dl_timestamp); DEF("duration", dl_duration);
    K = native_class("NSUserDefaults", "NSObject", 8); cls_defaults = native_class_addr(K);
    DEF("+standardUserDefaults", ud_standard); DEF("retain", o_self); DEF("release", o_init);
    DEF("objectForKey:", ud_object); DEF("valueForKey:", ud_object); DEF("stringForKey:", ud_string);
    DEF("integerForKey:", ud_int); DEF("boolForKey:", ud_bool); DEF("floatForKey:", ud_float);
    DEF("setObject:forKey:", ud_set_object); DEF("setValue:forKey:", ud_set_object);
    DEF("setInteger:forKey:", ud_set_int); DEF("setBool:forKey:", ud_set_bool); DEF("setFloat:forKey:", ud_set_float);
    DEF("removeObjectForKey:", ud_remove); DEF("synchronize", ud_sync); DEF("registerDefaults:", ud_register);
    (void)cls_mstring; (void)cls_marray;
    void foundation3_setup(void); foundation3_setup();
}

/* ------------------------------------------------------------------ more Foundation (newer games and their SDKs) */
static int is_kind_of_class(uint32_t k, uint32_t want);
/* nil-terminated object arguments from r2 on */
static uint32_t va_objects(CPU *c, uint32_t *out, uint32_t max) {
    uint32_t n = 0, sp = c->r[13];
    for (int k = 0; n < max; k++) {
        uint32_t o = k == 0 ? c->r[2] : k == 1 ? c->r[3] : LD32(sp + 4 * (uint32_t)(k - 2));
        if (!o) break;
        out[n++] = o;
    }
    return n;
}
static uint32_t arr_n(uint32_t a) { return a ? LD32(a + 4) : 0; }
static uint32_t arr_at(uint32_t a, uint32_t i) { return LD32(LD32(a + 8) + 4 * i); }
static void call_block3(CPU *c, uint32_t b, uint32_t a1, uint32_t a2, uint32_t a3) { if (b) call_guest4(c, LD32(b + 12), b, a1, a2, a3); }
static uint32_t new_mutable_array(void) { uint32_t a = ns_array(NULL, 0); ST32(a, cls_marray); return a; }

/* NSThread: everything the game asks about runs on the main thread or a thread it made itself */
extern int rt_is_main_thread(void);
NM(th_is_main) { c->r[0] = (uint32_t)rt_is_main_thread(); }
NM(th_current) { static uint32_t t; if (!t) t = objc_alloc(objc_class("NSThread")); c->r[0] = t; }
NM(th_sleep) { double d = ARGD(c, 2); if (d > 0) usleep((useconds_t)(d * 1e6)); }
void spawn_objc_thread(uint32_t target, uint32_t sel, uint32_t arg, uint32_t stack);
NM(th_detach) { spawn_objc_thread(c->r[3], c->r[2], LD32(c->r[13]), 0); }   /* detachNewThreadSelector:toTarget:withObject: */
/* an NSThread object: {isa, target, sel, arg, stack size} */
NM(th_init_target) { uint32_t self = SELF; ST32(self + 4, c->r[2]); ST32(self + 8, c->r[3]); ST32(self + 12, LD32(c->r[13])); obj_retain(c->r[2]); c->r[0] = self; }
NM(th_start) { uint32_t self = SELF; if (LD32(self + 4)) spawn_objc_thread(LD32(self + 4), LD32(self + 8), LD32(self + 12), LD32(self + 16)); }
NM(th_set_stack) { ST32(SELF + 16, c->r[2]); }
NM(th_nop) { (void)c; }

/* NSArray */
NM(a_with_objects_count) { uint32_t n = c->r[3]; c->r[0] = autorelease(ns_array((uint32_t *)PTR(c->r[2]), n)); if (SELF == cls_marray || is_kind_of_class(SELF, cls_marray)) ST32(c->r[0], cls_marray); }
NM(a_init_objects_count) {
    uint32_t self = SELF, n = c->r[3], src = c->r[2], cls = object_class(self);
    gfree(self);
    uint32_t a = ns_array((uint32_t *)PTR(src), n); ST32(a, cls); c->r[0] = a;
}
NM(a_init_array) {
    uint32_t self = SELF, src = c->r[2], cls = object_class(self);
    gfree(self);
    uint32_t a = ns_array(src ? (uint32_t *)PTR(LD32(src + 8)) : NULL, arr_n(src)); ST32(a, cls); c->r[0] = a;
}
NM(a_with_array) { uint32_t src = c->r[2]; uint32_t a = ns_array(src ? (uint32_t *)PTR(LD32(src + 8)) : NULL, arr_n(src)); ST32(a, SELF); c->r[0] = autorelease(a); }
NM(a_first) { uint32_t n = LD32(SELF + 4); c->r[0] = n ? arr_at(SELF, 0) : 0; }
NM(a_copy_mutable) { uint32_t s = SELF; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4)); ST32(a, cls_marray); c->r[0] = a; }
NM(a_copy_imm) { uint32_t s = SELF; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4)); c->r[0] = a; }
NM(a_enum_block) {   /* enumerateObjectsUsingBlock: ^(obj, idx, *stop) */
    uint32_t self = SELF, b = c->r[2], stop = gcalloc(1, 4), n = LD32(self + 4);
    for (uint32_t i = 0; i < n && i < LD32(self + 4) && !M[stop]; i++) call_block3(c, b, arr_at(self, i), i, stop);
    gfree(stop);
}
NM(a_by_adding) { uint32_t s = SELF; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4)); ns_array_add(a, c->r[2]); c->r[0] = autorelease(a); }
NM(a_by_adding_array) {
    uint32_t s = SELF, o = c->r[2]; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4));
    for (uint32_t i = 0; i < arr_n(o); i++) ns_array_add(a, arr_at(o, i));
    c->r[0] = autorelease(a);
}
NM(a_subarray) {   /* subarrayWithRange: (location r2, length r3) */
    uint32_t s = SELF, loc = c->r[2], len = c->r[3], n = LD32(s + 4);
    if (loc > n) loc = n; if (len > n - loc) len = n - loc;
    c->r[0] = autorelease(ns_array((uint32_t *)PTR(LD32(s + 8) + 4 * loc), len));
}
NM(a_add_from) { uint32_t self = SELF, o = c->r[2]; for (uint32_t i = 0; i < arr_n(o); i++) ns_array_add(self, arr_at(o, i)); }
NM(a_replace_at) {
    uint32_t self = SELF, i = c->r[2], o = c->r[3];
    if (i >= LD32(self + 4)) return;
    uint32_t p = LD32(self + 8) + 4 * i, old = LD32(p);
    obj_retain(o); ST32(p, o); release_obj(c, old);
}
NM(a_set_at_subscript) {   /* setObject:atIndexedSubscript: */
    uint32_t self = SELF, o = c->r[2], i = c->r[3];
    if (i == LD32(self + 4)) ns_array_add(self, o);
    else { uint32_t t = c->r[2]; c->r[2] = i; c->r[3] = t; a_replace_at(c); }
}
NM(a_make_perform) { uint32_t self = SELF, sel = c->r[2]; for (uint32_t i = 0; i < LD32(self + 4); i++) objc_send(c, arr_at(self, i), sel, 0); }
NM(a_is_equal_array) {
    uint32_t a = SELF, b = c->r[2], n = arr_n(a);
    if (!b || arr_n(b) != n) { c->r[0] = 0; return; }
    for (uint32_t i = 0; i < n; i++) if (arr_at(a, i) != arr_at(b, i) && !objc_send(c, arr_at(a, i), S("isEqual:"), 1, arr_at(b, i))) { c->r[0] = 0; return; }
    c->r[0] = 1;
}
static uint32_t sort_sel; static CPU *sort_cpu;
static int sort_cmp(const void *x, const void *y) { return (int)objc_send(sort_cpu, *(const uint32_t *)x, sort_sel, 1, *(const uint32_t *)y); }
NM(a_sorted_sel) {
    uint32_t s = SELF; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4));
    uint32_t n = LD32(a + 4); uint32_t *tmp = malloc(4 * (n ? n : 1)); memcpy(tmp, M + LD32(a + 8), 4 * n);
    sort_sel = c->r[2]; sort_cpu = c; qsort(tmp, n, 4, sort_cmp); memcpy(M + LD32(a + 8), tmp, 4 * n); free(tmp);
    c->r[0] = autorelease(a);
}
NM(a_reverse_enum) { uint32_t s = SELF, n = LD32(s + 4); uint32_t *t = malloc(4 * (n ? n : 1)); for (uint32_t i = 0; i < n; i++) t[i] = arr_at(s, n - 1 - i);
    uint32_t a = ns_array(t, n); free(t); extern uint32_t enumerator_over(uint32_t); c->r[0] = enumerator_over(a); release_obj(c, a); }
NM(a_object_enum) { extern uint32_t enumerator_over(uint32_t); c->r[0] = enumerator_over(SELF); }

/* NSEnumerator over an array: {isa, array, index} */
static uint32_t cls_enum;
uint32_t enumerator_over(uint32_t arr) { uint32_t e = objc_alloc(cls_enum); obj_retain(arr); ST32(e + 4, arr); ST32(e + 8, 0); return autorelease(e); }
NM(en_next) { uint32_t e = SELF, a = LD32(e + 4), i = LD32(e + 8); if (i < arr_n(a)) { ST32(e + 8, i + 1); c->r[0] = arr_at(a, i); } else c->r[0] = 0; }
NM(en_all) { uint32_t e = SELF, a = LD32(e + 4), i = LD32(e + 8), n = arr_n(a); c->r[0] = autorelease(ns_array(i < n ? (uint32_t *)PTR(LD32(a + 8) + 4 * i) : NULL, i < n ? n - i : 0)); ST32(e + 8, n); }
/* SELF is r0, which a message send overwrites: it's read before (an enumerator freed its array's memory in its own
   place, a released NSArray, and Gangstar Vegas went on to crash through freed objects) */
NM(en_dealloc) { uint32_t self = SELF; release_obj(c, LD32(self + 4)); gfree(self); }

/* NSSet / NSMutableSet (an array without duplicates) */
static uint32_t cls_mset;
static void set_add(CPU *c, uint32_t s, uint32_t o) { if (o && index_of(c, s, o) < 0) ns_array_add(s, o); }
NM(set_init_objects) {
    uint32_t items[256], n = va_objects(c, items, 256), self = SELF, cls = object_class(self);
    gfree(self); uint32_t s = ns_array(NULL, 0); ST32(s, cls);
    for (uint32_t i = 0; i < n; i++) set_add(c, s, items[i]);
    c->r[0] = s;
}
NM(set_with_objects) { uint32_t items[256], n = va_objects(c, items, 256), s = ns_array(NULL, 0); ST32(s, SELF); for (uint32_t i = 0; i < n; i++) set_add(c, s, items[i]); c->r[0] = autorelease(s); }
NM(set_with_array) { uint32_t src = c->r[2], s = ns_array(NULL, 0); ST32(s, SELF); for (uint32_t i = 0; i < arr_n(src); i++) set_add(c, s, arr_at(src, i)); c->r[0] = autorelease(s); }
NM(set_init_array) { uint32_t src = c->r[2], self = SELF, cls = object_class(self); gfree(self); uint32_t s = ns_array(NULL, 0); ST32(s, cls); for (uint32_t i = 0; i < arr_n(src); i++) set_add(c, s, arr_at(src, i)); c->r[0] = s; }
NM(set_new) { uint32_t s = ns_array(NULL, 0); ST32(s, SELF); c->r[0] = autorelease(s); }
NM(set_init) { uint32_t self = SELF; if (!LD32(self + 12)) { ST32(self + 8, gmalloc(16)); ST32(self + 12, 4); ST32(self + 4, 0); } c->r[0] = self; }
NM(set_contains) { c->r[0] = c->r[2] && index_of(c, SELF, c->r[2]) >= 0; }
NM(set_member) { int i = c->r[2] ? index_of(c, SELF, c->r[2]) : -1; c->r[0] = i >= 0 ? arr_at(SELF, (uint32_t)i) : 0; }
NM(set_add_m) { uint32_t self = SELF; if (!LD32(self + 12)) { ST32(self + 8, gmalloc(16)); ST32(self + 12, 4); } set_add(c, self, c->r[2]); }
NM(set_add_from_array) { uint32_t self = SELF, src = c->r[2]; if (!LD32(self + 12)) { ST32(self + 8, gmalloc(16)); ST32(self + 12, 4); } for (uint32_t i = 0; i < arr_n(src); i++) set_add(c, self, arr_at(src, i)); }
NM(set_remove) { uint32_t self = SELF; int i = c->r[2] && LD32(self + 12) ? index_of(c, self, c->r[2]) : -1; if (i >= 0) remove_at(c, self, (uint32_t)i); }
NM(set_copy_mutable) { uint32_t s = SELF; uint32_t a = ns_array((uint32_t *)PTR(LD32(s + 8)), LD32(s + 4)); ST32(a, cls_mset); c->r[0] = a; }
static void set_ready(uint32_t s) { if (!LD32(s + 12)) { ST32(s + 8, gmalloc(16)); ST32(s + 12, 4); ST32(s + 4, 0); } }
/* the other set (or array) given: its items, copied first (it may be this set) */
static uint32_t set_items(uint32_t o, uint32_t *out, uint32_t max) { uint32_t n = o ? arr_n(o) : 0; if (n > max) n = max; for (uint32_t i = 0; i < n; i++) out[i] = arr_at(o, i); return n; }
NM(set_union) { uint32_t self = SELF, it[1024], n = set_items(c->r[2], it, 1024); set_ready(self); for (uint32_t i = 0; i < n; i++) set_add(c, self, it[i]); }
NM(set_minus) {
    uint32_t self = SELF, it[1024], n = set_items(c->r[2], it, 1024); set_ready(self);
    for (uint32_t i = 0; i < n; i++) { int j = index_of(c, self, it[i]); if (j >= 0) remove_at(c, self, (uint32_t)j); }
}
NM(set_intersect) {
    uint32_t self = SELF, other = c->r[2]; set_ready(self);
    for (uint32_t i = arr_n(self); i-- > 0; ) if (!other || index_of(c, other, arr_at(self, i)) < 0) remove_at(c, self, i);
}
NM(set_set) { uint32_t self = SELF, it[1024], n = set_items(c->r[2], it, 1024); set_ready(self); while (arr_n(self)) remove_at(c, self, arr_n(self) - 1); for (uint32_t i = 0; i < n; i++) set_add(c, self, it[i]); }
NM(set_intersects) { uint32_t self = SELF, other = c->r[2]; int r = 0; for (uint32_t i = 0; other && i < arr_n(self) && !r; i++) r = index_of(c, other, arr_at(self, i)) >= 0; c->r[0] = r; }
NM(set_subset) { uint32_t self = SELF, other = c->r[2]; int r = 1; for (uint32_t i = 0; i < arr_n(self) && r; i++) r = other && index_of(c, other, arr_at(self, i)) >= 0; c->r[0] = r; }
NM(set_enum_block) { uint32_t self = SELF, b = c->r[2], stop = gcalloc(1, 4); for (uint32_t i = 0; i < LD32(self + 4) && !M[stop]; i++) call_block3(c, b, arr_at(self, i), stop, 0); gfree(stop); }

/* NSDictionary */
NM(d_with_objects_keys_count) {   /* (objects, keys, count) */
    uint32_t objs = c->r[2], keys = c->r[3], n = LD32(c->r[13]);
    uint32_t d = objc_alloc(SELF); dict_ready(d);
    for (uint32_t i = 0; i < n; i++) { CPU t = *c; t.r[0] = d; t.r[2] = LD32(objs + 4 * i); t.r[3] = LD32(keys + 4 * i); md_set(&t); }
    c->r[0] = autorelease(d);
}
NM(d_init_objects_keys_count) {
    uint32_t self = SELF, objs = c->r[2], keys = c->r[3], n = LD32(c->r[13]);
    dict_ready(self);
    for (uint32_t i = 0; i < n; i++) { CPU t = *c; t.r[0] = self; t.r[2] = LD32(objs + 4 * i); t.r[3] = LD32(keys + 4 * i); md_set(&t); }
    c->r[0] = self;
}
static void dict_copy_into(CPU *c, uint32_t d, uint32_t src) {
    dict_ready(d);
    if (!src || !LD32(src + 8)) return;
    for (uint32_t i = 0; i < LD32(src + 4); i++) { CPU t = *c; t.r[0] = d; t.r[2] = arr_at(LD32(src + 12), i); t.r[3] = arr_at(LD32(src + 8), i); md_set(&t); }
}
NM(d_with_dict) { uint32_t d = objc_alloc(SELF); dict_copy_into(c, d, c->r[2]); c->r[0] = autorelease(d); }
NM(d_init_dict) { uint32_t self = SELF; dict_copy_into(c, self, c->r[2]); c->r[0] = self; }
NM(d_add_entries) { uint32_t self = SELF; dict_copy_into(c, self, c->r[2]); }
NM(d_copy_mutable) { uint32_t d = objc_alloc(objc_class("NSMutableDictionary")); dict_copy_into(c, d, SELF); c->r[0] = d; }
NM(d_copy_imm) { uint32_t d = objc_alloc(cls_dict); dict_copy_into(c, d, SELF); c->r[0] = d; }
NM(d_key_enum) { uint32_t d = SELF; c->r[0] = enumerator_over(LD32(d + 8) ? LD32(d + 8) : autorelease(ns_array(NULL, 0))); }
NM(d_obj_enum) { uint32_t d = SELF; c->r[0] = enumerator_over(LD32(d + 12) ? LD32(d + 12) : autorelease(ns_array(NULL, 0))); }
NM(d_enum_block) {   /* enumerateKeysAndObjectsUsingBlock: ^(key, obj, *stop) */
    uint32_t d = SELF, b = c->r[2], stop = gcalloc(1, 4);
    if (LD32(d + 8)) {
        uint32_t keys = LD32(d + 8), vals = LD32(d + 12), n = LD32(d + 4);
        obj_retain(keys); obj_retain(vals);
        for (uint32_t i = 0; i < n && i < arr_n(keys) && !M[stop]; i++) call_block3(c, b, arr_at(keys, i), arr_at(vals, i), stop);
        release_obj(c, keys); release_obj(c, vals);
    }
    gfree(stop);
}
NM(d_set_subscript) { uint32_t t = c->r[2]; md_set(c); (void)t; }   /* setObject:forKeyedSubscript: has the same arguments */
NM(d_objects_for_keys) {   /* objectsForKeys:notFoundMarker: */
    uint32_t d = SELF, keys = c->r[2], marker = c->r[3], a = autorelease(ns_array(NULL, 0));
    for (uint32_t i = 0; i < arr_n(keys); i++) { uint32_t v = LD32(d + 8) ? dict_get(c, d, arr_at(keys, i)) : 0; ns_array_add(a, v ? v : marker); }
    c->r[0] = a;
}

/* NSString */
static uint32_t str_new(const char *s, size_t n) { return autorelease(make_string(cls_string, s, n)); }
static uint32_t str_new0(const char *s) { return str_new(s, strlen(s)); }
NM(s_components_by_string) {
    const char *s = ns_cstr(SELF), *sep = ns_cstr(c->r[2]);
    size_t sl = strlen(sep);
    uint32_t arr = autorelease(ns_array(NULL, 0));
    if (!sl) { uint32_t p = make_string(cls_string, s, strlen(s)); ns_array_add(arr, p); release_obj(c, p); c->r[0] = arr; return; }
    const char *p = s;
    for (;;) {
        const char *q = strstr(p, sep);
        size_t n = q ? (size_t)(q - p) : strlen(p);
        uint32_t part = make_string(cls_string, p, n); ns_array_add(arr, part); release_obj(c, part);
        if (!q) break;
        p = q + sl;
    }
    c->r[0] = arr;
}
NM(s_has_prefix) { const char *a = ns_cstr(SELF), *b = ns_cstr(c->r[2]); c->r[0] = c->r[2] && *b && !strncmp(a, b, strlen(b)); }
NM(s_has_suffix) { const char *a = ns_cstr(SELF), *b = ns_cstr(c->r[2]); size_t la = strlen(a), lb = strlen(b); c->r[0] = c->r[2] && lb && lb <= la && !strcmp(a + la - lb, b); }
NM(s_contains) { c->r[0] = c->r[2] && strstr(ns_cstr(SELF), ns_cstr(c->r[2])) != NULL; }
NM(s_lower) { char *t = strdup(ns_cstr(SELF)); for (char *p = t; *p; p++) *p = (char)tolower((unsigned char)*p); c->r[0] = str_new0(t); free(t); }
NM(s_upper) { char *t = strdup(ns_cstr(SELF)); for (char *p = t; *p; p++) *p = (char)toupper((unsigned char)*p); c->r[0] = str_new0(t); free(t); }
NM(s_replace) {   /* stringByReplacingOccurrencesOfString:withString: */
    const char *s = ns_cstr(SELF), *a = ns_cstr(c->r[2]), *b = ns_cstr(c->r[3]);
    size_t la = strlen(a), lb = strlen(b);
    if (!la) { c->r[0] = str_new0(s); return; }
    size_t cap = strlen(s) * (lb > la ? lb / la + 1 : 1) + 1, k = 0; char *o = malloc(cap + 1);
    for (const char *p = s; *p;) {
        if (!strncmp(p, a, la)) { if (k + lb >= cap) { cap = cap * 2 + lb; o = realloc(o, cap + 1); } memcpy(o + k, b, lb); k += lb; p += la; }
        else { if (k + 1 >= cap) { cap *= 2; o = realloc(o, cap + 1); } o[k++] = *p++; }
    }
    o[k] = 0; c->r[0] = str_new(o, k); free(o);
}
NM(s_trim) {   /* stringByTrimmingCharactersInSet: */
    const char *s = ns_cstr(SELF); uint32_t set = c->r[2]; size_t n = strlen(s), a = 0;
    while (a < n && set && M[set + 4 + (uint8_t)s[a]]) a++;
    while (n > a && set && M[set + 4 + (uint8_t)s[n - 1]]) n--;
    c->r[0] = str_new(s + a, n - a);
}
NM(cs_whitespace) { uint32_t o = objc_alloc(cls_charset); M[o + 4 + ' '] = M[o + 4 + '\t'] = 1; c->r[0] = autorelease(o); }
NM(cs_whitespace_nl) { uint32_t o = objc_alloc(cls_charset); M[o + 4 + ' '] = M[o + 4 + '\t'] = M[o + 4 + '\n'] = M[o + 4 + '\r'] = 1; c->r[0] = autorelease(o); }
NM(s_integer) { c->r[0] = (uint32_t)atol(ns_cstr(SELF)); }
NM(s_longlong) { long long v = atoll(ns_cstr(SELF)); c->r[0] = (uint32_t)v; c->r[1] = (uint32_t)((unsigned long long)v >> 32); }
NM(s_path_ext) { const char *s = ns_cstr(SELF), *sl = strrchr(s, '/'), *d = strrchr(s, '.'); c->r[0] = str_new0(d && (!sl || d > sl) ? d + 1 : ""); }
NM(s_last_component) { const char *s = ns_cstr(SELF); size_t n = strlen(s); while (n > 1 && s[n - 1] == '/') n--; size_t b = n; while (b && s[b - 1] != '/') b--; c->r[0] = str_new(s + b, n - b); }
NM(s_delete_last_component) { const char *s = ns_cstr(SELF); const char *sl = strrchr(s, '/'); c->r[0] = sl ? str_new(s, sl == s ? 1 : (size_t)(sl - s)) : str_new0(""); }
NM(s_delete_ext) { const char *s = ns_cstr(SELF), *sl = strrchr(s, '/'), *d = strrchr(s, '.'); c->r[0] = str_new(s, d && (!sl || d > sl) ? (size_t)(d - s) : strlen(s)); }
NM(s_append_ext) { const char *s = ns_cstr(SELF), *e = ns_cstr(c->r[2]); char *t = malloc(strlen(s) + strlen(e) + 2); sprintf(t, "%s.%s", s, e); c->r[0] = str_new0(t); free(t); }
NM(s_with_string) { c->r[0] = autorelease(make_string(SELF == cls_mstring ? cls_mstring : cls_string, ns_cstr(c->r[2]), str_len(c->r[2]))); }
NM(s_init_string) { uint32_t self = SELF, cls = object_class(self); gfree(self); c->r[0] = make_string(cls, ns_cstr(c->r[2]), str_len(c->r[2])); }
NM(s_mutable_copy) { c->r[0] = make_string(cls_mstring, ns_cstr(SELF), str_len(SELF)); }
NM(s_substring_range) {   /* substringWithRange: (location r2, length r3) */
    uint32_t n = str_len(SELF), loc = c->r[2], len = c->r[3];
    if (loc > n) loc = n; if (len > n - loc) len = n - loc;
    c->r[0] = str_new(ns_cstr(SELF) + loc, len);
}
NM(s_range_of) {   /* rangeOfString: returns NSRange through r0 (objc_msgSend_stret): (ret, self, _cmd, str) */
    uint32_t ret = c->r[0], self = c->r[1], str = c->r[3];
    const char *s = ns_cstr(self), *f = str ? ns_cstr(str) : "";
    const char *p = *f ? strstr(s, f) : NULL;
    ST32(ret, p ? (uint32_t)(p - s) : 0x7fffffffu); ST32(ret + 4, p ? (uint32_t)strlen(f) : 0);
}
/* NSMutableString: edits in place, with a fresh buffer */
static void mstr_set(uint32_t self, const char *s, size_t n) {
    uint32_t buf = gmalloc((uint32_t)n + 1); memcpy(M + buf, s, n); M[buf + n] = 0;
    uint32_t old = LD32(self + 8); ST32(self + 8, buf); ST32(self + 12, (uint32_t)n); if (old) gfree(old);
}
NM(ms_append) { uint32_t self = SELF; const char *a = ns_cstr(self), *b = c->r[2] ? ns_cstr(c->r[2]) : ""; size_t la = str_len(self), lb = strlen(b); char *t = malloc(la + lb + 1); memcpy(t, a, la); memcpy(t + la, b, lb); mstr_set(self, t, la + lb); free(t); }
NM(ms_append_format) { uint32_t self = SELF; char *f = format_from(c, c->r[2], 3); size_t la = str_len(self), lb = strlen(f); char *t = malloc(la + lb + 1); memcpy(t, ns_cstr(self), la); memcpy(t + la, f, lb); mstr_set(self, t, la + lb); free(t); free(f); }
NM(ms_set) { uint32_t self = SELF; mstr_set(self, c->r[2] ? ns_cstr(c->r[2]) : "", c->r[2] ? str_len(c->r[2]) : 0); }
NM(ms_new) { c->r[0] = autorelease(make_string(cls_mstring, "", 0)); }
NM(s_percent_escape) {   /* stringByAddingPercentEscapesUsingEncoding: */
    const char *s = ns_cstr(SELF); size_t n = strlen(s); char *o = malloc(n * 3 + 1), *q = o;
    for (size_t i = 0; i < n; i++) { unsigned char ch = (unsigned char)s[i];
        if (isalnum(ch) || strchr("-_.!~*'()/:?=&#+;,@$", ch)) *q++ = (char)ch; else { sprintf(q, "%%%02X", ch); q += 3; } }
    *q = 0; c->r[0] = str_new0(o); free(o);
}
NM(s_percent_unescape) {
    const char *s = ns_cstr(SELF); size_t n = strlen(s); char *o = malloc(n + 1), *q = o;
    for (size_t i = 0; i < n; i++) { if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) { char h[3] = {s[i + 1], s[i + 2], 0}; *q++ = (char)strtol(h, NULL, 16); i += 2; } else *q++ = s[i]; }
    *q = 0; c->r[0] = str_new0(o); free(o);
}
IMP(_NSStringFromSelector) { RET(c, ARG(c, 0) ? str_new0(STR(ARG(c, 0))) : 0); }
IMP(_NSSelectorFromString) { RET(c, ARG(c, 0) ? objc_sel(ns_cstr(ARG(c, 0))) : 0); }
IMP(_NSHomeDirectory) { RET(c, str_new0(rt_documents_path)); }   /* (Documents is where the game may write) */

/* NSURL: {isa, string} */
NM(u_absolute) { c->r[0] = LD32(SELF + 4); }
NM(u_query) { const char *s = ns_cstr(LD32(SELF + 4)), *q = strchr(s, '?'); c->r[0] = q ? str_new0(q + 1) : 0; }
NM(u_scheme) { const char *s = ns_cstr(LD32(SELF + 4)), *q = strstr(s, "://"); c->r[0] = q ? str_new(s, (size_t)(q - s)) : 0; }
NM(u_host) { const char *s = ns_cstr(LD32(SELF + 4)), *q = strstr(s, "://"); if (!q) { c->r[0] = 0; return; } q += 3; size_t n = strcspn(q, "/:?#"); c->r[0] = str_new(q, n); }
NM(u_path) { const char *s = ns_cstr(LD32(SELF + 4)), *q = strstr(s, "://"); if (q) { q += 3; q += strcspn(q, "/"); } else q = s; size_t n = strcspn(q, "?#"); c->r[0] = str_new(q, n); }
NM(u_file_with_path) { char *t = malloc(strlen(ns_cstr(c->r[2])) + 8); sprintf(t, "file://%s", ns_cstr(c->r[2])); c->r[0] = autorelease(url_with(t)); free(t); }
NM(u_init_file_path) {   /* initFileURLWithPath: (and initFileURLWithPath:isDirectory:) */
    const char *p = ns_cstr(c->r[2]); char *t = malloc(strlen(p) + 8); sprintf(t, "file://%s", p);
    ST32(SELF + 4, ns_string_new(t)); free(t); c->r[0] = SELF;
}
NM(u_is_file) { c->r[0] = !strncmp(ns_cstr(LD32(SELF + 4)), "file://", 7); }
NM(u_append_component) { const char *s = ns_cstr(LD32(SELF + 4)), *p = ns_cstr(c->r[2]); char *t = malloc(strlen(s) + strlen(p) + 2); sprintf(t, "%s%s%s", s, s[0] && s[strlen(s) - 1] == '/' ? "" : "/", p); c->r[0] = autorelease(url_with(t)); free(t); }

static int is_kind_of_class(uint32_t k, uint32_t want) { for (; k; k = class_super(k)) if (k == want) return 1; return 0; }

void foundation3_setup(void) {
    K = native_class("NSThread", "NSObject", 24);
    DEF("+detachNewThreadSelector:toTarget:withObject:", th_detach); DEF("initWithTarget:selector:object:", th_init_target);
    DEF("start", th_start); DEF("setStackSize:", th_set_stack); DEF("setName:", th_nop); DEF("setThreadPriority:", th_nop);
    DEF("setQualityOfService:", th_nop);
    DEF("+isMainThread", th_is_main); DEF("isMainThread", th_is_main); DEF("+currentThread", th_current); DEF("+mainThread", th_current);
    DEF("+sleepForTimeInterval:", th_sleep);
    K = native_class("NSEnumerator", "NSObject", 12); cls_enum = native_class_addr(K);
    DEF("nextObject", en_next); DEF("allObjects", en_all); DEF("dealloc", en_dealloc);
    K = native_class("NSArray", "NSObject", 16);
    DEF("+arrayWithObjects:count:", a_with_objects_count); DEF("initWithObjects:count:", a_init_objects_count);
    DEF("initWithArray:", a_init_array); DEF("+arrayWithArray:", a_with_array); DEF("objectAtIndexedSubscript:", a_object_at);
    DEF("firstObject", a_first); DEF("mutableCopy", a_copy_mutable); DEF("copy", a_copy_imm); DEF("enumerateObjectsUsingBlock:", a_enum_block);
    DEF("arrayByAddingObject:", a_by_adding); DEF("arrayByAddingObjectsFromArray:", a_by_adding_array); DEF("subarrayWithRange:", a_subarray);
    DEF("makeObjectsPerformSelector:", a_make_perform); DEF("isEqualToArray:", a_is_equal_array); DEF("sortedArrayUsingSelector:", a_sorted_sel);
    DEF("objectEnumerator", a_object_enum); DEF("reverseObjectEnumerator", a_reverse_enum); DEF("initWithObjects:", set_init_objects);
    K = native_class("NSMutableArray", "NSArray", 16);
    DEF("addObjectsFromArray:", a_add_from); DEF("replaceObjectAtIndex:withObject:", a_replace_at); DEF("setObject:atIndexedSubscript:", a_set_at_subscript);
    DEF("+array", a_with_capacity);
    K = native_class("NSSet", "NSObject", 16);
    DEF("initWithObjects:", set_init_objects); DEF("+setWithObjects:", set_with_objects); DEF("+setWithArray:", set_with_array);
    DEF("initWithArray:", set_init_array); DEF("+set", set_new); DEF("init", set_init); DEF("containsObject:", set_contains);
    DEF("member:", set_member); DEF("mutableCopy", set_copy_mutable); DEF("enumerateObjectsUsingBlock:", set_enum_block);
    DEF("+setWithObject:", set_with_objects); DEF("objectEnumerator", a_object_enum);
    DEF("intersectsSet:", set_intersects); DEF("isSubsetOfSet:", set_subset);
    K = native_class("NSMutableSet", "NSSet", 16); cls_mset = native_class_addr(K);
    DEF("addObject:", set_add_m); DEF("removeObject:", set_remove); DEF("addObjectsFromArray:", set_add_from_array);
    DEF("+setWithCapacity:", set_new); DEF("initWithCapacity:", set_init); DEF("removeAllObjects", a_remove_all);
    DEF("unionSet:", set_union); DEF("minusSet:", set_minus); DEF("intersectSet:", set_intersect); DEF("setSet:", set_set);
    K = native_class("NSDictionary", "NSObject", 16);
    DEF("+dictionaryWithObjects:forKeys:count:", d_with_objects_keys_count); DEF("initWithObjects:forKeys:count:", d_init_objects_keys_count);
    DEF("+dictionaryWithDictionary:", d_with_dict); DEF("initWithDictionary:", d_init_dict); DEF("mutableCopy", d_copy_mutable);
    DEF("copy", d_copy_imm); DEF("keyEnumerator", d_key_enum); DEF("objectEnumerator", d_obj_enum); DEF("enumerateKeysAndObjectsUsingBlock:", d_enum_block);
    DEF("objectForKeyedSubscript:", d_object_for_key_safe); DEF("objectsForKeys:notFoundMarker:", d_objects_for_keys);
    DEF("+dictionary", md_new); DEF("init", md_init);
    K = native_class("NSMutableDictionary", "NSDictionary", 16);
    DEF("addEntriesFromDictionary:", d_add_entries); DEF("setObject:forKeyedSubscript:", d_set_subscript);
    DEF("objectForKeyedSubscript:", d_object_for_key_safe);
    K = native_class("NSString", "NSObject", 16);
    DEF("componentsSeparatedByString:", s_components_by_string); DEF("hasPrefix:", s_has_prefix); DEF("hasSuffix:", s_has_suffix);
    DEF("containsString:", s_contains); DEF("lowercaseString", s_lower); DEF("uppercaseString", s_upper);
    DEF("stringByReplacingOccurrencesOfString:withString:", s_replace); DEF("stringByTrimmingCharactersInSet:", s_trim);
    DEF("integerValue", s_integer); DEF("longLongValue", s_longlong); DEF("pathExtension", s_path_ext); DEF("lastPathComponent", s_last_component);
    DEF("stringByDeletingLastPathComponent", s_delete_last_component); DEF("stringByDeletingPathExtension", s_delete_ext);
    DEF("stringByAppendingPathExtension:", s_append_ext); DEF("+stringWithString:", s_with_string); DEF("initWithString:", s_init_string);
    DEF("mutableCopy", s_mutable_copy); DEF("substringWithRange:", s_substring_range); DEF("rangeOfString:", s_range_of);
    DEF("stringByAddingPercentEscapesUsingEncoding:", s_percent_escape); DEF("stringByReplacingPercentEscapesUsingEncoding:", s_percent_unescape);
    DEF("stringByRemovingPercentEncoding", s_percent_unescape); DEF("+string", ms_new);
    K = native_class("NSMutableString", "NSString", 16);
    DEF("appendString:", ms_append); DEF("appendFormat:", ms_append_format); DEF("setString:", ms_set); DEF("+string", ms_new);
    DEF("+stringWithCapacity:", ms_new); DEF("initWithCapacity:", s_init);
    K = native_class("NSCharacterSet", "NSObject", 4 + 256);
    DEF("+whitespaceCharacterSet", cs_whitespace); DEF("+whitespaceAndNewlineCharacterSet", cs_whitespace_nl);
    K = native_class("NSURL", "NSObject", 8);
    DEF("absoluteString", u_absolute); DEF("query", u_query); DEF("scheme", u_scheme); DEF("host", u_host); DEF("path", u_path);
    DEF("+fileURLWithPath:", u_file_with_path); DEF("initFileURLWithPath:", u_init_file_path); DEF("initFileURLWithPath:isDirectory:", u_init_file_path); DEF("isFileURL", u_is_file); DEF("URLByAppendingPathComponent:", u_append_component);
    DEF("description", u_absolute);
}
