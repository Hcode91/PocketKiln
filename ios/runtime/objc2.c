/* More of the Objective-C runtime, for games built with ARC and newer SDKs (iOS 5-7): categories,
 * the ARC entry points, introspection and swizzling, associated objects, and @synchronized. */
#include "objc.h"

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }

#define RO_NAME 16
#define RO_METHODS 20
#define RO_IVARS 28
#define RO_PROPS 36

/* ------------------------------------------------------------------ method lists */
/* a class's method list is replaced by one with the new entries at the end (lookups search from the end) */
static void attach_methods(uint32_t cls, uint32_t ml) {
    if (!cls || !ml) return;
    uint32_t ro = class_ro(cls);
    uint32_t old = LD32(ro + RO_METHODS);
    uint32_t oes = old ? (LD32(old) & ~3u) : 12, on = old ? LD32(old + 4) : 0;
    uint32_t nes = LD32(ml) & ~3u, nn = LD32(ml + 4);
    if (oes < 12) oes = 12;
    if (nes < 12) nes = 12;
    uint32_t list = gcalloc(1, 8 + 12 * (on + nn));
    ST32(list, 12); ST32(list + 4, on + nn);
    for (uint32_t i = 0; i < on; i++) memcpy(M + list + 8 + 12 * i, M + old + 8 + oes * i, 12);
    for (uint32_t i = 0; i < nn; i++) {
        uint32_t src = ml + 8 + nes * i, dst = list + 8 + 12 * (on + i);
        ST32(dst, objc_sel(STR(LD32(src)))); ST32(dst + 4, LD32(src + 4)); ST32(dst + 8, LD32(src + 8));
    }
    ST32(ro + RO_METHODS, list);
}
/* the method_t for sel in this class only (latest wins), or 0 */
static uint32_t own_method(uint32_t cls, uint32_t sel) {
    uint32_t ml = LD32(class_ro(cls) + RO_METHODS);
    if (!ml) return 0;
    uint32_t es = LD32(ml) & ~3u, n = LD32(ml + 4);
    if (es < 12) es = 12;
    for (uint32_t i = n; i-- > 0;) { uint32_t m = ml + 8 + es * i; if (LD32(m) == sel) return m; }
    return 0;
}
static uint32_t find_method(uint32_t cls, uint32_t sel) {
    for (uint32_t k = cls; k; k = class_super(k)) { uint32_t m = own_method(k, sel); if (m) return m; }
    return 0;
}

/* ------------------------------------------------------------------ categories (__objc_catlist) */
void objc_load_categories(void) {
    const ImageSection *s = image_section("__DATA", "__objc_catlist");
    if (!s) return;
    int n = 0;
    for (uint32_t a = s->addr; a < s->addr + s->size; a += 4) {
        uint32_t cat = LD32(a), cls = LD32(cat + 4);
        if (!cls) { rt_log("[objc] category %s on a class that isn't here: skipped", STR(LD32(cat))); continue; }
        attach_methods(cls, LD32(cat + 8));
        attach_methods(LD32(cls), LD32(cat + 12));
        n++;
    }
    objc_flush_cache();
    rt_log("[objc] %d categories attached", n);
}

/* ------------------------------------------------------------------ ARC */
static uint32_t retain(CPU *c, uint32_t o) { return o ? objc_send(c, o, S("retain"), 0) : 0; }
static void release(CPU *c, uint32_t o) { if (o) objc_send(c, o, S("release"), 0); }
static uint32_t autorel(CPU *c, uint32_t o) { return o ? objc_send(c, o, S("autorelease"), 0) : 0; }
uint32_t block_copy(CPU *c, uint32_t b);   /* blocks.c */
IMP(_objc_retain) { RET(c, retain(c, ARG(c, 0))); }
IMP(_objc_release) { release(c, ARG(c, 0)); }
IMP(_objc_autorelease) { RET(c, autorel(c, ARG(c, 0))); }
IMP(_objc_retainAutorelease) { uint32_t o = ARG(c, 0); retain(c, o); RET(c, autorel(c, o)); }
IMP(_objc_autoreleaseReturnValue) { RET(c, autorel(c, ARG(c, 0))); }
IMP(_objc_retainAutoreleaseReturnValue) { uint32_t o = ARG(c, 0); retain(c, o); RET(c, autorel(c, o)); }
IMP(_objc_retainAutoreleasedReturnValue) { RET(c, retain(c, ARG(c, 0))); }
IMP(_objc_retainBlock) { RET(c, block_copy(c, ARG(c, 0))); }
IMP(_objc_storeStrong) {
    uint32_t loc = ARG(c, 0), o = ARG(c, 1), old = LD32(loc);
    if (o == old) return;
    retain(c, o); ST32(loc, o); release(c, old);
}
/* weak references don't zero themselves here: they hold the pointer, unretained */
IMP(_objc_initWeak) { ST32(ARG(c, 0), ARG(c, 1)); RET(c, ARG(c, 1)); }
IMP(_objc_storeWeak) { ST32(ARG(c, 0), ARG(c, 1)); RET(c, ARG(c, 1)); }
IMP(_objc_loadWeakRetained) { RET(c, retain(c, LD32(ARG(c, 0)))); }
IMP(_objc_destroyWeak) { ST32(ARG(c, 0), 0); }
IMP(_objc_copyWeak) { ST32(ARG(c, 0), LD32(ARG(c, 1))); }
extern void pool_push(void); extern void pool_pop(CPU *c);
static uint32_t pool_token;
IMP(_objc_autoreleasePoolPush) { pool_push(); RET(c, ++pool_token); }
IMP(_objc_autoreleasePoolPop) { pool_pop(c); }

/* synthesized accessors from newer compilers: (self, _cmd, value, offset) */
static void set_prop(CPU *c, int copy) {
    uint32_t self = ARG(c, 0), v = ARG(c, 2), off = ARG(c, 3);
    if (!self) return;
    uint32_t nv = v ? (copy ? objc_send(c, v, S("copy"), 0) : retain(c, v)) : 0;
    uint32_t old = LD32(self + off);
    ST32(self + off, nv); release(c, old);
}
IMP(_objc_setProperty_atomic) { set_prop(c, 0); }
IMP(_objc_setProperty_nonatomic) { set_prop(c, 0); }
IMP(_objc_setProperty_atomic_copy) { set_prop(c, 1); }
IMP(_objc_setProperty_nonatomic_copy) { set_prop(c, 1); }
IMP(_objc_copyStruct) { memmove(PTR(ARG(c, 0)), PTR(ARG(c, 1)), ARG(c, 2)); }
IMP(_objc_copyCppObjectAtomic) { call_guest4(c, ARG(c, 2), ARG(c, 0), ARG(c, 1), 0, 0); }

/* ------------------------------------------------------------------ classes and selectors */
IMP(_objc_getClass) { RET(c, ARG(c, 0) ? objc_class(STR(ARG(c, 0))) : 0); }
IMP(_objc_lookUpClass) { RET(c, ARG(c, 0) ? objc_class(STR(ARG(c, 0))) : 0); }
IMP(_objc_getRequiredClass) {
    uint32_t k = ARG(c, 0) ? objc_class(STR(ARG(c, 0))) : 0;
    if (!k) rt_fatal(c, "objc_getRequiredClass(%s): no such class", ARG(c, 0) ? STR(ARG(c, 0)) : "?");
    RET(c, k);
}
IMP(_objc_getMetaClass) { uint32_t k = ARG(c, 0) ? objc_class(STR(ARG(c, 0))) : 0; RET(c, k ? LD32(k) : 0); }
IMP(_objc_getClassList) { RET(c, objc_all_classes(ARG(c, 0) ? (uint32_t *)PTR(ARG(c, 0)) : NULL, ARG(c, 1))); }
IMP(_objc_copyClassNamesForImage) { if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, 0); }
IMP(_object_getClass) { RET(c, ARG(c, 0) ? object_class(ARG(c, 0)) : 0); }
IMP(_object_getIndexedIvars) { uint32_t o = ARG(c, 0); RET(c, o ? o + class_instance_size(object_class(o)) : 0); }
IMP(_class_getName) { uint32_t k = ARG(c, 0); RET(c, k ? LD32(class_ro(k) + RO_NAME) : gstrdup("nil")); }
IMP(_class_getSuperclass) { RET(c, ARG(c, 0) ? class_super(ARG(c, 0)) : 0); }
IMP(_class_isMetaClass) { RET(c, ARG(c, 0) ? (uint32_t)class_is_meta(ARG(c, 0)) : 0); }
IMP(_class_getInstanceSize) { RET(c, ARG(c, 0) ? class_instance_size(ARG(c, 0)) : 0); }
IMP(_class_respondsToSelector) { RET(c, ARG(c, 0) && lookup_imp(ARG(c, 0), ARG(c, 1)) ? 1 : 0); }
IMP(_class_getIvarLayout) { RET(c, 0); }
IMP(_sel_registerName) { RET(c, objc_sel(STR(ARG(c, 0)))); }
IMP(_sel_getUid) { RET(c, objc_sel(STR(ARG(c, 0)))); }
IMP(_sel_getName) { RET(c, ARG(c, 0)); }   /* a selector is its name */
IMP(_sel_isEqual) { RET(c, ARG(c, 0) == ARG(c, 1)); }

/* forwarding: what class_getMethodImplementation hands back for a selector nobody implements */
static void no_method(CPU *c) {
    rt_log("[objc] -[%s %s] called through a looked-up IMP: not implemented; returning 0", class_name(object_class(c->r[0])), sel_name(c->r[1]));
    c->r[0] = 0; c->r[1] = 0;
}
IMP(_class_getMethodImplementation) {
    uint32_t imp = ARG(c, 0) ? lookup_imp(ARG(c, 0), ARG(c, 1)) : 0;
    static uint32_t fwd; if (!fwd) fwd = native_address(no_method, "_objc_msgForward");
    RET(c, imp ? imp : fwd);
}
IMP(_class_getInstanceMethod) { RET(c, ARG(c, 0) ? find_method(ARG(c, 0), ARG(c, 1)) : 0); }
IMP(_class_getClassMethod) { RET(c, ARG(c, 0) ? find_method(LD32(ARG(c, 0)), ARG(c, 1)) : 0); }
IMP(_method_getImplementation) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0) + 8) : 0); }
IMP(_method_getName) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0)) : 0); }
IMP(_method_getTypeEncoding) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0) + 4) : 0); }
IMP(_method_setImplementation) {
    uint32_t m = ARG(c, 0); if (!m) { RET(c, 0); return; }
    uint32_t old = LD32(m + 8); ST32(m + 8, ARG(c, 1)); objc_flush_cache(); RET(c, old);
}
IMP(_method_exchangeImplementations) {
    uint32_t a = ARG(c, 0), b = ARG(c, 1); if (!a || !b) return;
    uint32_t t = LD32(a + 8); ST32(a + 8, LD32(b + 8)); ST32(b + 8, t); objc_flush_cache();
}
static void add_one(uint32_t cls, uint32_t sel, uint32_t imp, uint32_t types) {
    uint32_t ml = gcalloc(1, 20);
    ST32(ml, 12); ST32(ml + 4, 1); ST32(ml + 8, sel); ST32(ml + 12, types); ST32(ml + 16, imp);
    attach_methods(cls, ml);   /* (the name is a selector already; objc_sel gives it back) */
    objc_flush_cache();
}
IMP(_class_addMethod) {
    uint32_t cls = ARG(c, 0), sel = ARG(c, 1);
    if (!cls || own_method(cls, sel)) { RET(c, 0); return; }
    add_one(cls, sel, ARG(c, 2), ARG(c, 3)); RET(c, 1);
}
IMP(_class_replaceMethod) {
    uint32_t cls = ARG(c, 0), sel = ARG(c, 1), m = cls ? own_method(cls, sel) : 0;
    if (m) { uint32_t old = LD32(m + 8); ST32(m + 8, ARG(c, 2)); objc_flush_cache(); RET(c, old); return; }
    if (cls) add_one(cls, sel, ARG(c, 2), ARG(c, 3));
    RET(c, 0);
}
IMP(_class_copyMethodList) {
    uint32_t cls = ARG(c, 0), ml = cls ? LD32(class_ro(cls) + RO_METHODS) : 0, n = ml ? LD32(ml + 4) : 0;
    uint32_t es = ml ? (LD32(ml) & ~3u) : 12; if (es < 12) es = 12;
    if (ARG(c, 1)) ST32(ARG(c, 1), n);
    if (!n) { RET(c, 0); return; }
    uint32_t out = gcalloc(n + 1, 4);
    for (uint32_t i = 0; i < n; i++) ST32(out + 4 * i, ml + 8 + es * i);
    RET(c, out);
}
/* ivars: {offset pointer, name, type, alignment, size} */
IMP(_class_getInstanceVariable) {
    const char *want = STR(ARG(c, 1));
    for (uint32_t k = ARG(c, 0); k; k = class_super(k)) {
        uint32_t il = LD32(class_ro(k) + RO_IVARS); if (!il) continue;
        uint32_t es = LD32(il), n = LD32(il + 4);
        for (uint32_t i = 0; i < n; i++) { uint32_t iv = il + 8 + es * i; if (LD32(iv + 4) && !strcmp(STR(LD32(iv + 4)), want)) { RET(c, iv); return; } }
    }
    RET(c, 0);
}
IMP(_ivar_getName) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0) + 4) : 0); }
IMP(_ivar_getOffset) { uint32_t iv = ARG(c, 0); RET(c, iv && LD32(iv) ? LD32(LD32(iv)) : 0); }
IMP(_object_getIvar) { uint32_t o = ARG(c, 0), iv = ARG(c, 1); RET(c, o && iv && LD32(iv) ? LD32(o + LD32(LD32(iv))) : 0); }
IMP(_object_setIvar) { uint32_t o = ARG(c, 0), iv = ARG(c, 1); if (o && iv && LD32(iv)) ST32(o + LD32(LD32(iv)), ARG(c, 2)); }
/* properties: {name, attributes} */
IMP(_class_copyPropertyList) {
    uint32_t cls = ARG(c, 0), pl = cls ? LD32(class_ro(cls) + RO_PROPS) : 0, n = pl ? LD32(pl + 4) : 0, es = pl ? LD32(pl) : 8;
    if (ARG(c, 1)) ST32(ARG(c, 1), n);
    if (!n) { RET(c, 0); return; }
    uint32_t out = gcalloc(n + 1, 4);
    for (uint32_t i = 0; i < n; i++) ST32(out + 4 * i, pl + 8 + es * i);
    RET(c, out);
}
IMP(_property_copyAttributeValue) {
    uint32_t p = ARG(c, 0); const char *want = STR(ARG(c, 1));
    if (!p) { RET(c, 0); return; }
    const char *a = STR(LD32(p + 4));
    size_t wl = strlen(want);
    while (*a) {
        const char *e = strchr(a, ','); size_t l = e ? (size_t)(e - a) : strlen(a);
        if (l >= wl && !strncmp(a, want, wl)) {
            uint32_t g = gcalloc(1, (uint32_t)(l - wl + 1)); memcpy(M + g, a + wl, l - wl); RET(c, g); return;
        }
        if (!e) break; a = e + 1;
    }
    RET(c, 0);
}
IMP(_property_copyAttributeList) { if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, 0); }
IMP(_class_addProtocol) { RET(c, 1); }
IMP(_class_addProperty) { RET(c, 1); }
IMP(_class_addIvar) { RET(c, 0); }   /* only before registration, and only for classes made at run time */

/* classes made at run time */
IMP(_objc_allocateClassPair) {
    uint32_t sup = ARG(c, 0); const char *name = STR(ARG(c, 1));
    if (objc_class(name)) { RET(c, 0); return; }
    NClass *n = native_class(name, sup ? class_name(sup) : NULL, sup ? class_instance_size(sup) : 4);
    RET(c, native_class_addr(n));
}
IMP(_objc_registerClassPair) { objc_register_class(ARG(c, 0)); }
IMP(_objc_readClassPair) { RET(c, ARG(c, 0)); }
IMP(_objc_initializeClassPair) { RET(c, ARG(c, 0)); }
IMP(_objc_constructInstance) { if (ARG(c, 1)) { memset(PTR(ARG(c, 1)), 0, class_instance_size(ARG(c, 0))); ST32(ARG(c, 1), ARG(c, 0)); } RET(c, ARG(c, 1)); }
IMP(_imp_implementationWithBlock) { rt_log("[objc] imp_implementationWithBlock isn't supported yet (from %08x)", c->r[14]); RET(c, 0); }

/* protocols: {isa, name, protocols, instance methods, class methods, optional ...} */
IMP(_objc_getProtocol) { RET(c, 0); }
IMP(_protocol_getName) { RET(c, ARG(c, 0) ? LD32(ARG(c, 0) + 4) : 0); }
static int proto_conforms(uint32_t p, const char *name, int depth) {
    if (!p || depth > 16) return 0;
    if (!strcmp(STR(LD32(p + 4)), name)) return 1;
    uint32_t pl = LD32(p + 8); if (!pl) return 0;
    uint32_t n = LD32(pl);
    for (uint32_t i = 0; i < n; i++) if (proto_conforms(LD32(pl + 4 + 4 * i), name, depth + 1)) return 1;
    return 0;
}
IMP(_protocol_conformsToProtocol) { RET(c, ARG(c, 0) && ARG(c, 1) ? (uint32_t)proto_conforms(ARG(c, 0), STR(LD32(ARG(c, 1) + 4)), 0) : 0); }
IMP(_protocol_copyMethodDescriptionList) { if (ARG(c, 3)) ST32(ARG(c, 3), 0); RET(c, 0); }
IMP(_protocol_getMethodDescription) { ST32(ARG(c, 0), 0); ST32(ARG(c, 0) + 4, 0); }   /* struct through r0 */
IMP(_protocol_copyProtocolList) { if (ARG(c, 1)) ST32(ARG(c, 1), 0); RET(c, 0); }

IMP(_objc_msgSendSuper2_stret) {   /* (struct return, super, sel, ...) */
    uint32_t sup = c->r[1];
    uint32_t self = LD32(sup), cls = LD32(sup + 4), sel = c->r[2];
    c->r[1] = self;
    uint32_t imp = lookup_imp(class_super(cls), sel);
    if (!imp) { rt_log("[objc] super stret %s not implemented", sel_name(sel)); return; }
    dispatch(c, imp);
}

/* ------------------------------------------------------------------ associated objects */
typedef struct { uint32_t obj, key, value, policy; } Assoc;
static Assoc *assoc; static uint32_t nassoc, capassoc;
static pthread_mutex_t assoc_lock = PTHREAD_MUTEX_INITIALIZER;
IMP(_objc_setAssociatedObject) {
    uint32_t o = ARG(c, 0), k = ARG(c, 1), v = ARG(c, 2), pol = ARG(c, 3), old = 0, oldpol = 0;
    int keep = pol != 0;   /* OBJC_ASSOCIATION_ASSIGN is 0 */
    if (v && keep) v = (pol == 3 || pol == 0x303) ? objc_send(c, v, S("copy"), 0) : retain(c, v);
    pthread_mutex_lock(&assoc_lock);
    uint32_t i;
    for (i = 0; i < nassoc; i++) if (assoc[i].obj == o && assoc[i].key == k) break;
    if (i < nassoc) { old = assoc[i].value; oldpol = assoc[i].policy; assoc[i].value = v; assoc[i].policy = pol; }
    else if (v) {
        if (nassoc == capassoc) { capassoc = capassoc ? capassoc * 2 : 64; assoc = realloc(assoc, capassoc * sizeof *assoc); }
        assoc[nassoc++] = (Assoc){o, k, v, pol};
    }
    pthread_mutex_unlock(&assoc_lock);
    if (old && oldpol) release(c, old);
}
IMP(_objc_getAssociatedObject) {
    uint32_t o = ARG(c, 0), k = ARG(c, 1), v = 0;
    pthread_mutex_lock(&assoc_lock);
    for (uint32_t i = 0; i < nassoc; i++) if (assoc[i].obj == o && assoc[i].key == k) { v = assoc[i].value; break; }
    pthread_mutex_unlock(&assoc_lock);
    RET(c, v);
}

/* ------------------------------------------------------------------ @synchronized: one recursive lock */
static pthread_mutex_t sync_lock;
static pthread_once_t sync_once = PTHREAD_ONCE_INIT;
static void sync_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&sync_lock, &a); }
IMP(_objc_sync_enter) { pthread_once(&sync_once, sync_init); pthread_mutex_lock(&sync_lock); RET(c, 0); }
IMP(_objc_sync_exit) { pthread_once(&sync_once, sync_init); pthread_mutex_unlock(&sync_lock); RET(c, 0); }

/* ------------------------------------------------------------------ exceptions: reported, not unwound */
IMP(_objc_exception_throw) {
    uint32_t e = ARG(c, 0);
    uint32_t r = e && responds(e, S("reason")) ? objc_send(c, e, S("reason"), 0) : 0;
    uint32_t n = e && responds(e, S("name")) ? objc_send(c, e, S("name"), 0) : 0;
    rt_fatal(c, "the game threw an Objective-C exception: %s: %s (from %08x)", n ? ns_cstr(n) : class_name(object_class(e)), r ? ns_cstr(r) : "", c->r[14]);
}
IMP(_objc_exception_rethrow) { rt_fatal(c, "the game rethrew an Objective-C exception (from %08x)", c->r[14]); }
IMP(_objc_begin_catch) { RET(c, ARG(c, 0)); }
IMP(_objc_end_catch) { }
IMP(_objc_terminate) { rt_fatal(c, "objc_terminate (from %08x)", c->r[14]); }
