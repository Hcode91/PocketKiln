// PocketKiln 64-bit runtime - core: loading the game's image, the process and thread environment
// (PEB, TEB, TLS), host thunks and imports, and calls between game code and the host.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include "kiln/pe64.h"
#include "kiln/gm.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>

#ifdef __ANDROID__
#include <android/log.h>
#endif

// the recompiled game: address -> function, sorted (k64_funcs / k64_nfuncs in the game's library)
struct K64FuncEntry { uint64_t va; K64Func fn; };
static const K64FuncEntry* k64_funcs;
static uint64_t k64_nfuncs;
extern "C" void k64_set_function_table(const void* table, uint64_t count) {
    k64_funcs = (const K64FuncEntry*)table;
    k64_nfuncs = count;
}

namespace k64 {

Process g_proc;
int g_trace_imports = 0;

// ---------------------------------------------------------------- logging
static FILE* g_log_file;
static std::mutex g_log_mu;
void log_set_file(const char* path) { g_log_file = std::fopen(path, "w"); }
void log(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mu);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "%s", buf);
#else
    std::fprintf(stderr, "[kiln64] %s\n", buf);
#endif
    if (g_log_file) { std::fprintf(g_log_file, "%s\n", buf); std::fflush(g_log_file); }
}
void fatal(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    std::_Exit(3);
}

// ---------------------------------------------------------------- host thunks
// Addresses in a reserved, inaccessible region stand for host functions: game code can hold them in
// function pointers and the IAT, and k64_call recognises them.
static uint64_t g_thunk_base;
static constexpr uint64_t THUNK_MAX = 1 << 16;
static std::vector<HostFn> g_thunk_fn;
static std::vector<std::string> g_thunk_name;
static std::mutex g_thunk_mu;

static void thunks_init() {
    void* p = mmap(nullptr, THUNK_MAX * 16, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) fatal("can't reserve the thunk region");
    g_thunk_base = (uint64_t)p;
}
uint64_t make_thunk(const std::string& name, HostFn fn) {
    std::lock_guard<std::mutex> lk(g_thunk_mu);
    if (g_thunk_fn.size() >= THUNK_MAX) fatal("too many host thunks");
    g_thunk_fn.push_back(fn);
    g_thunk_name.push_back(name);
    return g_thunk_base + (g_thunk_fn.size() - 1) * 16;
}
bool is_thunk(uint64_t a) { return a >= g_thunk_base && a < g_thunk_base + THUNK_MAX * 16; }
static inline void run_thunk(K64* c, uint64_t a) {
    size_t i = (a - g_thunk_base) / 16;
    if (i >= g_thunk_fn.size()) fatal("call to an unused thunk %#llx", (unsigned long long)a);
    if (g_thunk_name[i].size() > 10 && g_thunk_name[i].compare(g_thunk_name[i].size() - 9, 9, "(missing)") == 0) {
        static std::unordered_map<size_t, int> seen;
        static std::mutex mu;
        std::lock_guard<std::mutex> lk(mu);
        if (seen[i]++ < 3) log("called %s, which isn't implemented: returning 0", g_thunk_name[i].c_str());
    }
    if (g_trace_imports) log("-> %s(%#llx, %#llx, %#llx, %#llx)", g_thunk_name[i].c_str(), (unsigned long long)c->r[1],
                             (unsigned long long)c->r[2], (unsigned long long)c->r[8], (unsigned long long)c->r[9]);
    g_thunk_fn[i](c);
    c->r[4] += 8;   // pop the return address the caller pushed
}

// ---------------------------------------------------------------- imports
static std::unordered_map<std::string, HostFn> g_imports;
static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
void reg_import(const char* dll, const char* name, HostFn fn) { g_imports[lower(dll) + "!" + name] = fn; }
HostFn find_import(const std::string& dll, const std::string& name) {
    auto it = g_imports.find(lower(dll) + "!" + name);
    return it == g_imports.end() ? nullptr : it->second;
}

static std::vector<uint64_t> g_import_thunks;   // per IAT index of the game

extern "C" void k64_import(K64* c, uint32_t index) {
    if (index >= g_import_thunks.size()) fatal("bad import index %u", index);
    run_thunk(c, g_import_thunks[index]);
}

// ---------------------------------------------------------------- function lookup and dispatch
static K64Func find_func(uint64_t va) {
    size_t lo = 0, hi = k64_nfuncs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (k64_funcs[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < k64_nfuncs && k64_funcs[lo].va == va ? k64_funcs[lo].fn : nullptr;
}

static constexpr uint64_t RET_MAGIC = 0xFEEDFACEDEADBEEFull;   // return address of host -> guest calls

static void dispatch(K64* c, uint64_t t, const char* how) {
    if (is_thunk(t)) { run_thunk(c, t); return; }
    if (K64Func f = find_func(t)) { f(c); return; }
    fatal("%s to %#llx, which isn't a known function (return address %#llx)", how, (unsigned long long)t,
          (unsigned long long)m64(c->r[4]));
}
extern "C" void k64_call(K64* c, uint64_t t) { dispatch(c, t, "call"); }
extern "C" void k64_jump(K64* c, uint64_t t) { dispatch(c, t, "jump"); }
extern "C" void k64_unimpl(K64* c, uint64_t va, const char* what) {
    (void)c;
    fatal("instruction %s at %#llx isn't supported", what, (unsigned long long)va);
}
extern "C" void k64_fault(K64* c, uint64_t va, const char* what) {
    fatal("%s at %#llx (rsp %#llx, return %#llx)", what, (unsigned long long)va, (unsigned long long)c->r[4],
          (unsigned long long)m64(c->r[4]));
}

// ---------------------------------------------------------------- threads, TEB, TLS
struct ThreadInfo {
    K64 cpu{};
    uint64_t teb = 0, stack = 0, stack_size = 0;
    uint32_t tid = 0;
};
static thread_local ThreadInfo* t_self;
static std::atomic<uint32_t> g_next_tid{0x1000};
K64* cur() { return t_self ? &t_self->cpu : nullptr; }
uint64_t teb_of_current() { return t_self ? t_self->teb : 0; }
uint32_t current_tid() { return t_self ? t_self->tid : 0; }
void set_last_error(uint32_t e) { if (t_self) w32(t_self->teb + 0x68, e); }
uint32_t last_error() { return t_self ? m32(t_self->teb + 0x68) : 0; }

uint64_t vmalloc(uint64_t size) {
    void* p = mmap(nullptr, (size + 4095) & ~4095ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? 0 : (uint64_t)p;
}
void vmfree(uint64_t p) { (void)p; /* sizes aren't tracked here; VirtualFree in kernel32 tracks them */ }

// implicit TLS from the image's TLS directory
static uint64_t g_tls_start, g_tls_end, g_tls_zero, g_tls_index_addr, g_tls_callbacks;

static void setup_tls(ThreadInfo* t) {
    if (!g_tls_start && !g_tls_zero) return;
    uint64_t data = g_tls_end - g_tls_start, total = data + g_tls_zero;
    uint64_t block = vmalloc(total + 16);
    if (data) std::memcpy((void*)(uintptr_t)block, (const void*)(uintptr_t)g_tls_start, data);
    uint64_t array = vmalloc(4096);
    w64(array, block);
    w64(t->teb + 0x58, array);                // ThreadLocalStoragePointer
}

static ThreadInfo* new_thread_info(uint64_t stack_size) {
    auto* t = new ThreadInfo;
    t->tid = g_next_tid.fetch_add(4);
    t->stack_size = stack_size;
    t->stack = vmalloc(stack_size);
    t->teb = vmalloc(0x2000);
    uint64_t teb = t->teb;
    w64(teb + 0x08, t->stack + stack_size);    // StackBase
    w64(teb + 0x10, t->stack);                 // StackLimit
    w64(teb + 0x30, teb);                      // Self
    w64(teb + 0x40, (uint64_t)getpid());       // ClientId.UniqueProcess
    w64(teb + 0x48, t->tid);                   // ClientId.UniqueThread
    w64(teb + 0x60, g_proc.peb);               // ProcessEnvironmentBlock
    t->cpu.gs_base = teb;
    t->cpu.mxcsr = 0x1F80;
    t->cpu.fcw = 0x27F;
    t->cpu.thread_id = t->tid;
    t->cpu.r[4] = t->stack + stack_size - 0x100;
    t->cpu.host = t;
    setup_tls(t);
    return t;
}

uint64_t call_guest(uint64_t fn, std::initializer_list<uint64_t> args) {
    K64* c = cur();
    if (!c) fatal("game code called from a thread that isn't a game thread");
    static const int regs[4] = {1, 2, 8, 9};
    uint64_t saved_rsp = c->r[4];
    size_t n = args.size();
    uint64_t sp = (c->r[4] - 0x80 - 8 * (n > 4 ? n : 4)) & ~15ull;
    size_t k = 0;
    for (uint64_t a : args) {
        if (k < 4) c->r[regs[k]] = a;
        w64(sp + 8 * k, a);             // home slots / stack arguments
        ++k;
    }
    c->r[4] = sp - 8;
    w64(c->r[4], RET_MAGIC);
    dispatch(c, fn, "callback");
    uint64_t r = c->r[0];
    c->r[4] = saved_rsp;
    return r;
}

static void run_tls_callbacks(uint64_t reason) {
    if (!g_tls_callbacks) return;
    for (uint64_t p = g_tls_callbacks; m64(p); p += 8) call_guest(m64(p), {g_proc.image_base, reason, 0});
}

struct ThreadStart { ThreadInfo* t; uint64_t fn, param; ThreadObj* obj; };
extern void thread_finished(ThreadObj* obj, uint32_t code);     // kernel32
extern void thread_wait_resume(ThreadObj* obj);                  // kernel32: blocks while created suspended

static void* thread_main(void* p) {
    auto* s = (ThreadStart*)p;
    t_self = s->t;
    thread_wait_resume(s->obj);
    run_tls_callbacks(2);    // DLL_THREAD_ATTACH
    uint64_t code = call_guest(s->fn, {s->param});
    thread_finished(s->obj, (uint32_t)code);
    delete s;
    return nullptr;
}

uint32_t start_thread(uint64_t fn, uint64_t param, bool suspended, ThreadObj* obj) {
    (void)suspended;
    ThreadInfo* t = new_thread_info(4 << 20);
    auto* s = new ThreadStart{t, fn, param, obj};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);    // host stack: recompiled code nests C calls as deep as the game does
    pthread_t th;
    if (pthread_create(&th, &at, thread_main, s) != 0) fatal("can't create a thread");
    pthread_detach(th);
    return t->tid;
}

struct HostStart { ThreadInfo* t; std::function<void()> body; };
static void* host_thread_main(void* p) {
    auto* s = (HostStart*)p;
    t_self = s->t;
    s->body();
    delete s;
    return nullptr;
}
void start_host_thread(std::function<void()> body) {
    ThreadInfo* t = new_thread_info(1 << 20);
    auto* s = new HostStart{t, std::move(body)};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_t th;
    if (pthread_create(&th, &at, host_thread_main, s) != 0) fatal("can't create a thread");
    pthread_detach(th);
}

// ---------------------------------------------------------------- strings
std::string gstr(uint64_t a, size_t max) {
    if (!a) return {};
    const char* p = (const char*)(uintptr_t)a;
    return std::string(p, strnlen(p, max));
}
std::u16string gwstr(uint64_t a, size_t max) {
    std::u16string s;
    if (!a) return s;
    for (size_t i = 0; i < max; ++i) {
        uint16_t ch = m16(a + 2 * i);
        if (!ch) break;
        s.push_back((char16_t)ch);
    }
    return s;
}
std::string utf16_to_utf8(const std::u16string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[++i] - 0xDC00);
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
        else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 63)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
    }
    return o;
}
std::u16string utf8_to_utf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = (uint8_t)s[i];
        int n = cp < 0x80 ? 1 : cp < 0xE0 ? 2 : cp < 0xF0 ? 3 : 4;
        if (n == 2) cp &= 0x1F; else if (n == 3) cp &= 0x0F; else if (n == 4) cp &= 0x07;
        for (int k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | ((uint8_t)s[i + k] & 63);
        i += n;
        if (cp >= 0x10000) { cp -= 0x10000; o += (char16_t)(0xD800 + (cp >> 10)); o += (char16_t)(0xDC00 + (cp & 0x3FF)); }
        else o += (char16_t)cp;
    }
    return o;
}
uint64_t put_str(uint64_t buf, uint64_t cap, const std::string& s) {
    if (!buf || cap <= s.size()) return s.size() + 1;
    std::memcpy((void*)(uintptr_t)buf, s.c_str(), s.size() + 1);
    return s.size();
}
uint64_t put_wstr(uint64_t buf, uint64_t cap, const std::u16string& s) {
    if (!buf || cap <= s.size()) return s.size() + 1;
    std::memcpy((void*)(uintptr_t)buf, s.c_str(), (s.size() + 1) * 2);
    return s.size();
}

// ---------------------------------------------------------------- handles
static std::mutex g_handle_mu;
static std::unordered_map<uint64_t, KObject*> g_handles;
static uint64_t g_next_handle = 0x1000;
uint64_t handle_new(KObject* o) {
    std::lock_guard<std::mutex> lk(g_handle_mu);
    uint64_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = o;
    return h;
}
KObject* handle_get(uint64_t h) {
    std::lock_guard<std::mutex> lk(g_handle_mu);
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second;
}
void handle_close(uint64_t h) {
    KObject* o = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_handle_mu);
        auto it = g_handles.find(h);
        if (it == g_handles.end()) return;
        o = it->second;
        g_handles.erase(it);
    }
    if (--o->refs == 0) delete o;
}

// ---------------------------------------------------------------- COM
static std::mutex g_com_mu;
uint64_t com_vtable(const std::string& iface, std::initializer_list<std::pair<const char*, HostFn>> methods) {
    uint64_t vt = vmalloc(8 * methods.size() + 8);
    size_t k = 0;
    for (auto& [name, fn] : methods)
        w64(vt + 8 * k++, fn ? make_thunk(iface + "::" + name, fn)
                             : make_thunk(iface + "::" + name + " (missing)", [](K64* c) { ret(c, 0x80004001u); }));   // E_NOTIMPL
    return vt;
}
uint64_t com_new(uint64_t vtbl, void* host) {
    auto* o = new ComObj;
    o->vtbl = vtbl;
    o->host = host;
    o->refs = 1;
    return (uint64_t)o;
}
void com_addref(K64* c) { auto* o = (ComObj*)(uintptr_t)arg(c, 0); ret(c, ++o->refs); }
void com_release_noop(K64* c) { auto* o = (ComObj*)(uintptr_t)arg(c, 0); ret(c, o->refs > 1 ? --o->refs : 1u); }
uint32_t com_release(uint64_t obj) { auto* o = (ComObj*)(uintptr_t)obj; return o->refs > 1 ? --o->refs : 0; }

// ---------------------------------------------------------------- loading and running the game
int run_game(const std::string& exe, const std::string& game_dir, const std::string& save_dir) {
    g_trace_imports = std::getenv("KILN_TRACE") ? 1 : 0;
    g_proc.exe_path = exe;
    g_proc.game_dir = game_dir;
    g_proc.save_dir = save_dir;
    g_proc.exe_name = exe.substr(exe.find_last_of('/') + 1);
    kiln::Pe64Image pe;
    if (!pe.load(exe)) fatal("can't load %s: %s", exe.c_str(), pe.error().c_str());
    if (pe.has_relocs()) log("note: the image has relocations; it's loaded at its preferred address anyway");
    g_proc.image_base = pe.image_base();
    g_proc.image_size = pe.size_of_image();
    g_proc.entry = pe.entry_va();

    // the image at its own address (code is never run from it, so it only needs to be readable and writable)
    void* want = (void*)(uintptr_t)g_proc.image_base;
    size_t size = (g_proc.image_size + 0xFFFF) & ~0xFFFFull;
    void* got = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (got != want) fatal("can't map the game at %#llx (got %p)", (unsigned long long)g_proc.image_base, got);
    std::memcpy(got, pe.mapped(), pe.size_of_image());

    thunks_init();
    register_kernel32();
    register_user32();
    register_misc();
    register_d3d11();
    register_steam(save_dir);
    // a GameMaker game: its sprites, so taps can be matched to what's drawn under them
    {
        std::vector<kiln::gm::SpriteFrame> frames;
        std::string why;
        std::string dw = game_dir + "/data.win";
        if (access(dw.c_str(), R_OK) == 0 && !std::getenv("KILN_NO_TOUCH")) {   // (KILN_NO_TOUCH: for comparing)
            if (kiln::gm::sprite_frames(dw, frames, why)) gm_touch_load(frames);
            else log("touch: couldn't read the sprites (%s)", why.c_str());
        }
    }

    // imports: each IAT slot gets a thunk address; k64_import uses the same thunks by index
    std::unordered_map<std::string, int> missing;
    for (const auto& im : pe.imports()) {
        std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
        HostFn fn = find_import(im.dll, name);
        uint64_t th;
        if (fn) th = make_thunk(im.dll + "!" + name, fn);
        else {
            missing[im.dll + "!" + name]++;
            th = make_thunk(im.dll + "!" + name + " (missing)", [](K64* c) { ret(c, 0); });
        }
        g_import_thunks.push_back(th);
        w64(im.iat_va, th);
    }
    if (!missing.empty()) {
        std::string names;
        for (const auto& m : missing) names += (names.empty() ? "" : ", ") + m.first;
        log("%zu imports not implemented yet: %s", missing.size(), names.c_str());
    }

    // PEB
    g_proc.peb = vmalloc(0x1000);
    w64(g_proc.peb + 0x10, g_proc.image_base);   // ImageBaseAddress
    w64(g_proc.peb + 0x30, 0x0000000000500000);  // ProcessHeap (a token; HeapAlloc ignores the handle)
    w32(g_proc.peb + 0x118, 10);                 // OSMajorVersion
    w32(g_proc.peb + 0x120, 19045);              // OSBuildNumber

    // TLS directory
    if (pe.tls_rva()) {
        uint64_t d = g_proc.image_base + pe.tls_rva();
        g_tls_start = m64(d);
        g_tls_end = m64(d + 8);
        g_tls_index_addr = m64(d + 16);
        g_tls_callbacks = m64(d + 24);
        g_tls_zero = m32(d + 32);
        if (g_tls_index_addr) w32(g_tls_index_addr, 0);
    }

    // the main thread runs on this host thread
    ThreadInfo* t = new_thread_info(16 << 20);
    t_self = t;
    log("%s: image %#llx-%#llx, entry %#llx, %llu functions", g_proc.exe_name.c_str(), (unsigned long long)g_proc.image_base,
        (unsigned long long)(g_proc.image_base + g_proc.image_size), (unsigned long long)g_proc.entry, (unsigned long long)k64_nfuncs);
    run_tls_callbacks(1);    // DLL_PROCESS_ATTACH
    uint64_t code = call_guest(g_proc.entry, {});
    log("the game's entry point returned %llu", (unsigned long long)code);
    return (int)code;
}

} // namespace k64
