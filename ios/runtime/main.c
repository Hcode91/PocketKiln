/* Starts the recompiled game: memory, the image, the runtime classes, static constructors, main(). */
#include "objc.h"
#include <unistd.h>
#include <ctype.h>

void load_image(const char *exe);
void foundation_setup(void);
void uikit_setup(void);
void gl_init(void);
void libc_setup_stdio(void);
uint32_t make_rune_locale(void);
extern uint32_t guest_stdin, guest_stdout, guest_stderr;
void platform_window_size(int *w, int *h);
void gl_set_surface(int w, int h);
void gl_set_logical(int w, int h);
extern int ui_width, ui_height;

static uint32_t ptr_to(uint32_t v) { uint32_t p = gmalloc(4); ST32(p, v); return p; }

/* A framework constant the runtime doesn't define: the well-known structs and numbers get their real
 * values; anything else (notification names, dictionary keys, error domains...) is taken to be an
 * NSString constant, which is what nearly all of them are, holding its own name. */
uint32_t data_constant(const char *name) {
    static const struct { const char *name; float f[6]; int n; } structs[] = {
        {"_CGRectZero", {0}, 4}, {"_CGPointZero", {0}, 2}, {"_CGSizeZero", {0}, 2}, {"_UIEdgeInsetsZero", {0}, 4},
        {"_CGAffineTransformIdentity", {1, 0, 0, 1, 0, 0}, 6}, {"_CATransform3DIdentity", {0}, 0},
    };
    for (unsigned i = 0; i < sizeof structs / sizeof *structs; i++) if (!strcmp(name, structs[i].name)) {
        uint32_t g = gcalloc(1, 128);
        for (int k = 0; k < structs[i].n; k++) { uint32_t u; memcpy(&u, &structs[i].f[k], 4); ST32(g + 4 * k, u); }
        if (!strcmp(name, "_CATransform3DIdentity")) { float one = 1; uint32_t u; memcpy(&u, &one, 4); for (int k = 0; k < 4; k++) ST32(g + 4 * (5 * k), u); }
        return g;
    }
    if (!strcmp(name, "_CGRectNull") || !strcmp(name, "_CGRectInfinite")) {
        uint32_t g = gcalloc(1, 16); float inf = 1.0f / 0.0f; uint32_t u; memcpy(&u, &inf, 4);
        if (!strcmp(name, "_CGRectNull")) { ST32(g, u); ST32(g + 4, u); }
        else { float m = -1e30f, b = 2e30f; memcpy(&u, &m, 4); ST32(g, u); ST32(g + 4, u); memcpy(&u, &b, 4); ST32(g + 8, u); ST32(g + 12, u); }
        return g;
    }
    /* Core Animation's names have short values: kCAGravityResizeAspect is "resizeAspect", kCAFilterLinear "linear" */
    {   static const char *pre[] = {"_kCAGravity", "_kCAFilter", "_kCATransaction", "_kCAMediaTimingFunction", "_kCAFillMode",
                                    "_kCATransition", "_kCAAnimation", "_kCAOnOrder"};
        for (unsigned i = 0; i < sizeof pre / sizeof *pre; i++) {
            size_t n = strlen(pre[i]);
            if (strncmp(name, pre[i], n) || !name[n]) continue;
            char v[64]; snprintf(v, sizeof v, "%s", name + n);
            v[0] = (char)tolower((unsigned char)v[0]);
            extern uint32_t ns_string_new(const char *s);
            uint32_t g = gmalloc(4); ST32(g, ns_string_new(v));
            return g;
        }
    }
    /* UIWindowLevel is a CGFloat, not a string */
    if (!strcmp(name, "_UIWindowLevelNormal") || !strcmp(name, "_UIWindowLevelAlert") || !strcmp(name, "_UIWindowLevelStatusBar")) {
        uint32_t g = gcalloc(1, 4); float v = name[14] == 'N' ? 0.0f : name[14] == 'A' ? 2000.0f : 1000.0f; memcpy(M + g, &v, 4); return g;
    }
    if (!strcmp(name, "_NSFoundationVersionNumber")) { uint32_t g = gcalloc(1, 8); double v = 1047.25; memcpy(M + g, &v, 8); return g; }   /* iOS 7 */
    if (!strncmp(name, "_kCMTime", 8) || !strcmp(name, "_NDR_record") || !strcmp(name, "_UIBackgroundTaskInvalid")
        || !strcmp(name, "_GKTurnTimeoutNone") || !strcmp(name, "_vm_page_size") || !strcmp(name, "_mach_task_self_")) {
        uint32_t g = gcalloc(1, 32);
        if (!strcmp(name, "_vm_page_size")) ST32(g, 4096);
        if (!strcmp(name, "_mach_task_self_")) ST32(g, 0x2001);
        if (!strcmp(name, "_kCMTimeInvalid")) { /* all zero */ }
        if (!strcmp(name, "_kCMTimePositiveInfinity")) { ST32(g + 8, 1); ST32(g + 12, 5); }
        if (!strcmp(name, "_kCMTimeIndefinite")) { ST32(g + 8, 1); ST32(g + 12, 17); }
        if (!strcmp(name, "_kCMTimeZero")) { ST32(g + 8, 1); ST32(g + 12, 1); }
        return g;
    }
    if (!strcmp(name, "_in6addr_any") || !strcmp(name, "_in6addr_loopback")) { uint32_t g = gcalloc(1, 16); if (name[3] == '6' && name[9] == 'l') M[g + 15] = 1; return g; }
    if (!strcmp(name, "___stack_chk_guard")) { uint32_t g = gcalloc(1, 4); ST32(g, 0x5ac0ffee); return g; }
    /* C library globals are lower-case; a constant from a framework starts with a capital or k */
    const char *n = name[0] == '_' ? name + 1 : name;
    if (!((n[0] >= 'A' && n[0] <= 'Z') || (n[0] == 'k' && n[1] >= 'A' && n[1] <= 'Z'))) return 0;
    extern uint32_t ns_string_new(const char *s);
    uint32_t g = gmalloc(4); ST32(g, ns_string_new(n));
    static int told; if (told++ < 400) rt_log("[data] %s: an NSString constant", n);
    return g;
}

/* objc classes and the data symbols the image binds to; runs before the image's pointers are bound */
void rt_define_data_symbols(void) {
    objc_runtime_init();
    foundation_setup();
    uikit_setup();
    extern void cg_setup(void); cg_setup();
    extern void text_setup(void); text_setup();
    extern void nib_setup(void); nib_setup();
    extern void cf_setup(void); cf_setup();
    extern void net_setup(void); net_setup();
    extern void foundation2_setup(void); foundation2_setup();
    extern void dispatch_setup(void); dispatch_setup();
    extern void cxx_setup(void); cxx_setup();
    rt_define_data("__objc_empty_cache", objc_empty_word());
    rt_define_data("__objc_empty_vtable", objc_empty_word());
    libc_setup_stdio();
    rt_define_data("___stdinp", ptr_to(guest_stdin));
    rt_define_data("___stdoutp", ptr_to(guest_stdout));
    rt_define_data("___stderrp", ptr_to(guest_stderr));
    rt_define_data("__DefaultRuneLocale", make_rune_locale());
    extern void streams_setup(void); streams_setup();
    rt_define_data("_kCFAllocatorDefault", ptr_to(0));
    rt_define_data("_kCFAllocatorSystemDefault", ptr_to(0));
    extern uint32_t ns_string_new(const char *s);
    rt_define_data("_kCFRunLoopCommonModes", ptr_to(ns_string_new("kCFRunLoopCommonModes")));
    rt_define_data("_NSDefaultRunLoopMode", ptr_to(ns_string_new("kCFRunLoopDefaultMode")));
    rt_define_data("_kEAGLColorFormatRGBA8", ptr_to(ns_string_new("EAGLColorFormatRGBA8")));
    /* string constants from AVFoundation, MediaPlayer, CFNetwork and CoreFoundation */
    static const char *const strs[] = {"_AVAudioSessionCategoryAmbient", "_AVAudioSessionCategorySoloAmbient",
        "_AVAudioSessionCategoryPlayback", "_MPMediaItemPropertyGenre", "_MPMediaItemPropertyTitle",
        "_MPMoviePlayerPlaybackDidFinishNotification", "_MPMusicPlayerControllerNowPlayingItemDidChangeNotification",
        "_MPMusicPlayerControllerPlaybackStateDidChangeNotification", "_NSHTTPCookieDomain", "_NSHTTPCookieName",
        "_NSHTTPCookiePath", "_NSHTTPCookieValue", "_NSLocalizedDescriptionKey", "_kCAGravityCenter",
        "_kCFBundleVersionKey", "_kCFLocaleLanguageCode", "_kCFBundleIdentifierKey"};
    for (unsigned k = 0; k < sizeof strs / sizeof *strs; k++) {
        const char *v = strs[k] + 1;
        if (!strncmp(v, "kCF", 3)) v += 1;          /* kCFBundleVersionKey's value is "CFBundleVersion" */
        char buf[96]; snprintf(buf, sizeof buf, "%s", v);
        size_t l = strlen(buf);
        if (!strncmp(strs[k], "_kCFBundle", 10) && l > 3 && !strcmp(buf + l - 3, "Key")) buf[l - 3] = 0;
        if (!strcmp(strs[k], "_kCFLocaleLanguageCode")) snprintf(buf, sizeof buf, "kCFLocaleLanguageCodeKey");
        rt_define_data(strs[k], ptr_to(ns_string_new(buf)));
    }
    rt_define_data("_kEAGLColorFormatRGB565", ptr_to(ns_string_new("EAGLColorFormatRGB565")));
    rt_define_data("_kEAGLDrawablePropertyColorFormat", ptr_to(ns_string_new("EAGLDrawablePropertyColorFormat")));
    rt_define_data("_kEAGLDrawablePropertyRetainedBacking", ptr_to(ns_string_new("EAGLDrawablePropertyRetainedBacking")));
    /* more string constants (the value is the name without its leading k) */
    static const char *const more[][2] = {
        {"_NSInternalInconsistencyException", "NSInternalInconsistencyException"},
        {"_NSLocaleCountryCode", "kCFLocaleCountryCodeKey"}, {"_NSMachErrorDomain", "NSMachErrorDomain"},
        {"_NSOSStatusErrorDomain", "NSOSStatusErrorDomain"}, {"_NSPOSIXErrorDomain", "NSPOSIXErrorDomain"},
        {"_NSUnderlyingErrorKey", "NSUnderlyingError"}, {"_kCFHTTPVersion1_1", "HTTP/1.1"},
        {"_kCFRunLoopDefaultMode", "kCFRunLoopDefaultMode"},
        {"_kCFStreamPropertySSLSettings", "kCFStreamPropertySSLSettings"},
        {"_kCFStreamPropertyShouldCloseNativeSocket", "kCFStreamPropertyShouldCloseNativeSocket"},
        {"_kCFStreamPropertySocketNativeHandle", "kCFStreamPropertySocketNativeHandle"}};
    for (unsigned k = 0; k < sizeof more / sizeof *more; k++) rt_define_data(more[k][0], ptr_to(ns_string_new(more[k][1])));
    /* CFStream error domains are numbers */
    static const char *const domains[] = {"_kCFStreamErrorDomainNetDB", "_kCFStreamErrorDomainSystemConfiguration",
        "_kCFStreamErrorDomainSSL", "_kCFStreamErrorDomainMach", "_kCFStreamErrorDomainNetServices", "_kCFStreamErrorDomainSOCKS"};
    static const uint32_t dvals[] = {12, 13, 3, 11, 10, 9};
    for (unsigned k = 0; k < 6; k++) { uint32_t w = gmalloc(4); ST32(w, dvals[k]); rt_define_data(domains[k], w); }
    /* networking and Mach words */
    rt_define_data("_in6addr_any", gcalloc(1, 16));
    uint32_t lo = gcalloc(1, 16); M[lo + 15] = 1; rt_define_data("_in6addr_loopback", lo);
    rt_define_data("_h_errno", gcalloc(1, 4));
    uint32_t task = gmalloc(4); ST32(task, 0x103); rt_define_data("_mach_task_self_", task);
    /* C++ type_info vtables: only their addresses are compared */
    rt_define_data("__ZTVN10__cxxabiv117__class_type_infoE", gcalloc(1, 64));
    rt_define_data("__ZTVN10__cxxabiv120__si_class_type_infoE", gcalloc(1, 64));
    rt_define_data("__ZTVN10__cxxabiv121__vmi_class_type_infoE", gcalloc(1, 64));
}

GuestFn import_function(const char *name) { (void)name; return NULL; }

#include <dlfcn.h>
/* whether a compiled game draws with OpenGL ES 2 (it imports glCreateShader): decides the GL context */
/* an ARMv6-only game runs as on an iPhone 3G (see hw.machine), which has no OpenGL ES 2: a game with both renderers
 * that asks for an ES 2 context there is told no and draws with ES 1, as it did on that phone */
static int exe_is_armv6_only(const char *exe) {
    FILE *f = exe ? fopen(exe, "rb") : NULL;
    uint32_t h[3] = {0};
    if (!f) return 0;
    size_t n = fread(h, 4, 3, f);
    fclose(f);
    return n == 3 && h[0] == 0xfeedfaceu && h[1] == 12 && h[2] < 9;   /* thin 32-bit ARM, cpusubtype below ARMv7 */
}
int game_uses_es2_exe(const char *game_so, const char *exe) {
    extern int game_uses_es2(const char *);
    return !exe_is_armv6_only(exe) && game_uses_es2(game_so);
}
int game_uses_es2(const char *game_so) {
    void *lib = dlopen(game_so, RTLD_NOW);
    const GameTables *g = lib ? dlsym(lib, "ppn_game") : NULL;
    if (!g) return 0;
    for (unsigned i = 0; i < g->import_count; i++) if (g->imports[i].name && !strcmp(g->imports[i].name, "_glCreateShader")) return 1;
    for (unsigned i = 0; i < g->imp_count; i++) if (!strcmp(g->imp_names[i], "_glCreateShader")) return 1;
    return 0;
}

static pthread_t main_tid;
int rt_is_main_thread(void) { return pthread_equal(pthread_self(), main_tid); }

/* loads a compiled game (its .so) and starts it */
int game_start(const char *game_so, const char *exe, const char *bundle, const char *documents) {
    main_tid = pthread_self();
    void *lib = dlopen(game_so, RTLD_NOW);
    if (!lib) rt_fatal(NULL, "cannot load %s: %s", game_so, dlerror());
    G = dlsym(lib, "ppn_game");
    if (!G) rt_fatal(NULL, "%s is not a compiled game", game_so);
    if (G->abi != PPN_ABI) rt_fatal(NULL, "%s was compiled for another version of the runtime", game_so);
    snprintf(rt_bundle_path, sizeof rt_bundle_path, "%s", bundle);
    snprintf(rt_documents_path, sizeof rt_documents_path, "%s", documents);
    load_image(exe);
    objc_load_image();
    CPU *c = cpu_new();
    current_cpu = c;
    extern CPU *main_cpu_for_trace; main_cpu_for_trace = c;
    /* an iPad-only game (UIDeviceFamily 2 alone) gets an iPad's 768x1024 screen */
    extern int app_device_family(void); extern int ui_width, ui_height;
    int family = app_device_family();
    if ((family & 4) && !(family & 2)) { ui_width = 768; ui_height = 1024; rt_log("[ui] an iPad game: 768x1024 screen"); }
    /* an ARMv7 iPhone game is told it runs on an iPhone 5 (libc.c): its 4-inch, 320x568 screen too, which
       fits today's long phones better */
    else { extern int game_is_armv7(void);
        /* only a game made for the 4-inch screen (it has its launch picture) gets it: on an iPhone 5 any other runs
           on the 3.5-inch, 320x480 screen it was made for, with bars at the sides */
        char tall[1200]; snprintf(tall, sizeof tall, "%s/Default-568h@2x.png", bundle);
        if (game_is_armv7() && access(tall, R_OK) == 0) { ui_height = 568; rt_log("[ui] an iPhone 5 screen: 320x568"); } }
    int w, h; platform_window_size(&w, &h);
    gl_init();
    extern int app_start_landscape(void); extern void gl_set_orientation(int);
    int land = app_start_landscape();
    if (land) rt_log("[ui] starts in landscape (home button on the %s)", land > 0 ? "right" : "left");
    gl_set_orientation(land);
    gl_set_logical(ui_width, ui_height);
    gl_set_surface(w, h);
    if (chdir(bundle)) rt_log("cannot chdir to %s", bundle);
    /* static constructors */
    const ImageSection *s = image_section("__DATA", "__mod_init_func");
    if (s) {
        rt_log("running %u static constructors", s->size / 4);
        for (uint32_t a = s->addr; a < s->addr + s->size; a += 4) call_guest4(c, LD32(a), 0, 0, 0, 0);
    }
    /* main(argc, argv, envp, apple) */
    uint32_t argv = gmalloc(16), path = gstrdup(exe);
    ST32(argv, path); ST32(argv + 4, 0);
    uint32_t envp = gcalloc(1, 8);
    rt_log("calling main");
    call_guest4(c, G->main, 1, argv, envp, envp);
    rt_log("main returned %d", (int)c->r[0]);
    return (int)c->r[0];
}
