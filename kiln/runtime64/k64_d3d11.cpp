// PocketKiln 64-bit runtime - Direct3D 11 and DXGI on OpenGL ES 3.
//
// Everything is drawn into framebuffer objects with row 0 at the top (see k64_dxbc.cpp), so viewports, scissor
// rectangles and texture rows mean the same as in Direct3D. The swap chain's back buffer is a texture, flipped onto
// the screen at Present. Shader bytecode is translated to GLSL ES when it's linked with the vertex layout in use.
// SPDX-License-Identifier: MIT
#include "k64_host.h"
#include "k64_dxbc.h"
#include "k64_pixfont.h"
#include "kiln/gm.h"
#include "platform.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <type_traits>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <unordered_map>
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "../../third_party/bcdec/bcdec.h"   // BC6H and BC7 decoding (MIT / Unlicense)
#include "perf_flags.h"
#include "gl_state_cache.h"   // last: its macros apply to every GL state call below
#include "gl_bc_decode.h"    // BC1-5 decoded by a shader where the driver takes none (after the cache: its calls go through it)

namespace k64 {

void user32_frame();
int screen_width();
int screen_height();

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t S_OK = 0, E_NOINTERFACE = 0x80004002u, E_INVALIDARG = 0x80070057u, E_FAIL = 0x80004005u;
static constexpr uint64_t DXGI_ERROR_NOT_FOUND = 0x887A0002u;

// ================================================================ diagnostics
// The first GL errors, with the call that raised them, and a frame summary for the first frames: enough to tell a
// driver that rejects something from one that draws fine but presents nothing.
static int g_gl_errors = 0, g_draws = 0, g_frame_no = 0;
static int g_trace_draws = 0;   // draws since the last traced event (KILN_D3D_TRACE)
// KILN_D3D_TRACE=<frame>[,<count>]: logs what those frames draw into (targets, clears, copies, draws, dispatches)
// (read again each frame, so a test harness can set it while the game runs; "next" means the next frame)
static bool d3d_tracing() {
    static int from = -1, count = 1, checked = -1;
    if (checked != g_frame_no) {
        checked = g_frame_no;
        if (const char* e = std::getenv("KILN_D3D_TRACE")) {
            int f = std::strncmp(e, "next", 4) == 0 ? g_frame_no + 1 : std::atoi(e);
            int n = std::strchr(e, ',') ? std::atoi(std::strchr(e, ',') + 1) : 1;
            if (std::strncmp(e, "next", 4) != 0 || from < 0 || g_frame_no >= from + count) { from = f; count = n; }
            if (std::strncmp(e, "next", 4) == 0) unsetenv("KILN_D3D_TRACE");
        }
    }
    return from >= 0 && g_frame_no >= from && g_frame_no < from + count;
}
static void gl_check(const char* what) {
    if (g_gl_errors >= 25) return;
    for (GLenum e; (e = glGetError()) != GL_NO_ERROR;) {
        if (g_gl_errors++ < 25) log("GL error %#x after %s (frame %d)", e, what, g_frame_no);
    }
}

// Where the time goes, for the "running:" line every 30 seconds (k64_core.cpp's watchdog): time spent in each kind of
// Direct3D work, across all threads. Scopes nest (a draw that links a shader counts in both).
enum PerfKind { PK_DRAW, PK_DISPATCH, PK_SHADER, PK_CREATE, PK_UPLOAD, PK_UPDATE, PK_MAP, PK_COPY, PK_READBACK, PK_PRESENT,
                PK_CB, PK_VB, PK_TEXBIND, PK_TARGETS, PK_N };
static const char* const kPerfName[PK_N] = {"draws", "compute", "shaders", "creating", "uploads", "UpdateSubresource",
                                            "Map/Unmap", "copies", "readbacks", "Present",
                                            "draw: constants", "draw: vertex/index data", "draw: textures", "draw: targets/state"};
static std::atomic<uint64_t> g_perf_ns[PK_N], g_perf_calls[PK_N];
struct PerfScope {
    PerfKind k;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit PerfScope(PerfKind kind) : k(kind) {}
    ~PerfScope() {
        g_perf_ns[k].fetch_add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(),
                               std::memory_order_relaxed);
        g_perf_calls[k].fetch_add(1, std::memory_order_relaxed);
    }
};
#define PERF(kind) PerfScope perf_scope_(kind)
std::string d3d_perf_take() {
    std::string out;
    char buf[96];
    for (int k = 0; k < PK_N; ++k) {
        uint64_t ns = g_perf_ns[k].exchange(0), n = g_perf_calls[k].exchange(0);
        if (ns < 50000000ull && n < 1000) continue;   // under 50 ms and few calls: not worth a mention
        std::snprintf(buf, sizeof buf, "%s%s %llu ms (%llu)", out.empty() ? "" : ", ", kPerfName[k],
                      (unsigned long long)(ns / 1000000), (unsigned long long)n);
        out += buf;
    }
    return out;
}

// Multi-thread GL context handoff: engines like UE4 create the D3D11 device and swap chain on the main thread, then
// render on a dedicated RenderThread while other threads may still create textures/buffers. After swap chain creation,
// the main context is detached so the rendering thread claims it permanently (zero per-draw overhead); any other
// thread that touches GL gets a shared context on first use.
static std::mutex g_gl_ctx_mu;
static bool g_main_ctx_bound = false;
static thread_local bool t_has_gl = false;
static thread_local bool t_is_main_gl = false;

static void release_gl_main() {
    std::lock_guard<std::mutex> lk(g_gl_ctx_mu);
    if (t_is_main_gl) {
        glFlush();
        kplat::gl_release();
        t_has_gl = false;
        t_is_main_gl = false;
        g_main_ctx_bound = false;
    }
}
static void ensure_gl(bool want_main = false) {
    if (t_has_gl && (!want_main || t_is_main_gl)) return;
    std::lock_guard<std::mutex> lk(g_gl_ctx_mu);
    if (want_main && !g_main_ctx_bound) {
        if (t_has_gl && !t_is_main_gl) glFlush();
        if (kplat::gl_acquire()) {
            g_main_ctx_bound = true;
            t_has_gl = true;
            t_is_main_gl = true;
            kgl_sc::forget();
            return;
        }
    }
    if (!t_has_gl) {
        if (kplat::gl_acquire_shared()) {
            t_has_gl = true;
            t_is_main_gl = false;
            return;
        }
        if (!g_main_ctx_bound && kplat::gl_acquire()) {
            g_main_ctx_bound = true;
            t_has_gl = true;
            t_is_main_gl = true;
            kgl_sc::forget();
        }
    }
}
// A loading thread may clear or copy a texture before the render thread's
// first draw. Return the window context if this command borrowed it.
struct OffscreenCommand {
    bool borrowed = false;
    EGLContext previous = EGL_NO_CONTEXT;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    OffscreenCommand() {
        if (t_is_main_gl) return;
        if (t_has_gl) {
            previous = eglGetCurrentContext();
            display = eglGetCurrentDisplay();
            surface = eglGetCurrentSurface(EGL_DRAW);
        }
        ensure_gl(true);
        borrowed = t_is_main_gl;
    }
    ~OffscreenCommand() {
        if (!borrowed) return;
        release_gl_main();
        if (previous != EGL_NO_CONTEXT)
            t_has_gl = eglMakeCurrent(display, surface, surface, previous) == EGL_TRUE;
    }
};

static void flush_if_shared() {
    if (t_has_gl && !t_is_main_gl) glFlush();
}


// ================================================================ objects
struct D3DObj {
    uint64_t com = 0;
    virtual ~D3DObj() = default;
    virtual uint64_t query(uint32_t iid1) { (void)iid1; return 0; }
};
template <typename T> static T* host(uint64_t obj) { return obj ? dynamic_cast<T*>(com_host<D3DObj>(obj)) : nullptr; }
static uint64_t wrap(D3DObj* o, uint64_t vtbl) { o->com = com_new(vtbl, o); return o->com; }

static constexpr uint32_t IID_IUnknown = 0x00000000, IID_ID3D11Device = 0xdb6f6ddb, IID_ID3D11Device1 = 0xa04bfb29,
    IID_IDXGIDevice = 0x54ec77fa, IID_IDXGIDevice1 = 0x77db970f, IID_IDXGIDevice2 = 0x05008617, IID_IDXGIFactory = 0x7b7166ec,
    IID_IDXGIFactory1 = 0x770aae78, IID_IDXGIFactory2 = 0x50c83a1c, IID_IDXGIAdapter = 0x2411e7e1, IID_IDXGIAdapter1 = 0x29038f61,
    IID_ID3D11Texture2D = 0x6f15aaf2, IID_ID3D11Resource = 0xdc8e63f3, IID_IDXGISwapChain = 0x310d36a0,
    IID_IDXGISwapChain1 = 0x790a45f7, IID_ID3D11DeviceContext = 0xc0bfa96c, IID_IDXGIObject = 0xaec22fb8,
    IID_IDXGISurface = 0xcafcb56c, IID_ID3D11Buffer = 0x48570b85;

FN(QueryInterface) {
    uint64_t self = A(0), iid = A(1), out = A(2);
    D3DObj* h = com_host<D3DObj>(self);
    uint32_t d1 = m32(iid);
    uint64_t r = h ? h->query(d1) : 0;
    if (!r) {
        static std::map<uint32_t, int> seen;
        if (seen[d1]++ < 2) log("QueryInterface for an interface that isn't supported: {%08x-...}", d1);
        if (out) w64(out, 0);
        ret(c, E_NOINTERFACE);
        return;
    }
    ++((ComObj*)(uintptr_t)r)->refs;
    w64(out, r);
    ret(c, S_OK);
}
FN(Release) {
    uint64_t self = A(0);
    uint32_t n = com_release(self);
    if (!n) {
        // free GPU storage now; the small COM header stays, in case the game keeps a stale pointer
        D3DObj* h = com_host<D3DObj>(self);
        ((ComObj*)(uintptr_t)self)->host = nullptr;
        ((ComObj*)(uintptr_t)self)->refs = 0;
        delete h;
    }
    ret(c, n);
}
FN(AddRef) { com_addref(c); }
FN(GetPrivateData) { if (A(2)) w32(A(2), 0); ret(c, 0x887A0002u); }
FN(SetPrivateData) { ret(c, S_OK); }
FN(ReturnSOK) { ret(c, S_OK); }
FN(ReturnZero) { ret(c, 0); }

// builds a vtable from method names in order; names in `impl` get those functions, the rest log when called
static uint64_t vtable(const char* iface, std::initializer_list<const char*> names, std::map<std::string, HostFn> impl) {
    impl.emplace("QueryInterface", QueryInterface);
    impl.emplace("AddRef", AddRef);
    impl.emplace("Release", Release);
    impl.emplace("GetPrivateData", GetPrivateData);
    impl.emplace("SetPrivateData", SetPrivateData);
    impl.emplace("SetPrivateDataInterface", ReturnSOK);
    std::vector<std::pair<const char*, HostFn>> v;
    for (const char* n : names) { auto it = impl.find(n); v.push_back({n, it == impl.end() ? nullptr : it->second}); }
    uint64_t vt = vmalloc(8 * v.size() + 8);
    // com_vtable takes an initializer list; build the table here the same way
    size_t k = 0;
    for (auto& [n, fn] : v) {
        uint64_t one = com_vtable(iface, {{n, fn}});
        w64(vt + 8 * k++, m64(one));
    }
    return vt;
}

// ---------------------------------------------------------------- formats
// bc: a block-compressed format (1 BC1, 2 BC2, 3 BC3, 4 BC4, 5 BC5, 6 BC6H, 7 BC7), decoded when uploaded (to RGBA8;
// BC6H to RGB16F)
struct Fmt { GLenum internal, format, type; int bpp; bool bgra, depth, stencil, alpha_only; int bc; bool gpu_bc; };
// block-compressed textures go to the GPU as they are when the driver takes them (S3TC: BC1-BC3, RGTC: BC4-BC5);
// otherwise they are decoded to RGBA8 on the CPU. Set once the GL context exists.
static bool g_has_s3tc = false, g_has_rgtc = false, g_has_bptc = false;
// Games that light in linear colour (Unity's "Linear" setting) read their pictures through sRGB views, which turn
// them to linear, and draw into sRGB views, which turn the result back. On for those (VR games, or KILN_SRGB=1) when the
// driver can switch both per view; other games keep the plain formats they've always had here, where neither happens.
static bool g_srgb = false, g_has_s3tc_srgb = false;
#define KGL_FRAMEBUFFER_SRGB 0x8DB9
#define KGL_TEXTURE_SRGB_DECODE 0x8A48
#define KGL_SKIP_DECODE 0x8A4A
static bool srgb_view(uint32_t f) { return f == 29 || f == 91 || f == 93 || f == 72 || f == 75 || f == 78 || f == 99; }
static bool srgb_typeless(uint32_t f) { return f == 27 || f == 90 || f == 92 || f == 70 || f == 73 || f == 76 || f == 97; }
static void check_bc_support() {
    GLint n = 0;
    bool write_control = false, decode = false;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i) {
        const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (!e) continue;
        if (!std::strcmp(e, "GL_EXT_texture_compression_s3tc")) g_has_s3tc = true;
        if (!std::strcmp(e, "GL_EXT_texture_compression_rgtc")) g_has_rgtc = true;
        if (!std::strcmp(e, "GL_EXT_texture_compression_bptc")) g_has_bptc = true;
        if (!std::strcmp(e, "GL_EXT_texture_compression_s3tc_srgb") || !std::strcmp(e, "GL_NV_sRGB_formats")) g_has_s3tc_srgb = true;
        if (!std::strcmp(e, "GL_EXT_sRGB_write_control")) write_control = true;
        if (!std::strcmp(e, "GL_EXT_texture_sRGB_decode")) decode = true;
    }
    const char* want = std::getenv("KILN_SRGB");
    if (want ? *want == '1' : g_vr) {
        g_srgb = write_control && decode;
        log("sRGB views: %s", g_srgb ? "yes" : "this driver can't switch them, colours stay plain");
    }
    log("block-compressed textures: BC1-3 %s, BC4-5 %s, BC6H-7 %s", g_has_s3tc ? "on the GPU" : "decoded on the CPU",
        g_has_rgtc ? "on the GPU" : "decoded on the CPU", g_has_bptc ? "on the GPU" : "decoded on the CPU");
}
// the GL compressed format for a D3D BC format, when the driver has it
static GLenum gpu_bc_format(uint32_t f) {
    if (g_has_s3tc) {
        if (f >= 70 && f <= 72) return 0x83F1;   // COMPRESSED_RGBA_S3TC_DXT1_EXT (D3D BC1 has 1-bit alpha)
        if (f >= 73 && f <= 75) return 0x83F2;   // DXT3
        if (f >= 76 && f <= 78) return 0x83F3;   // DXT5
    }
    if (g_has_rgtc) {
        if (f == 79 || f == 80) return 0x8DBB;   // COMPRESSED_RED_RGTC1_EXT
        if (f == 81) return 0x8DBC;              // COMPRESSED_SIGNED_RED_RGTC1_EXT
        if (f == 82 || f == 83) return 0x8DBD;   // COMPRESSED_RED_GREEN_RGTC2_EXT
        if (f == 84) return 0x8DBE;              // COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT
    }
    if (g_has_bptc) {
        if (f == 94 || f == 95) return 0x8E8F;   // COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT (BC6H_UF16)
        if (f == 96) return 0x8E8E;              // COMPRESSED_RGB_BPTC_SIGNED_FLOAT_EXT (BC6H_SF16)
        if (f == 97 || f == 98) return 0x8E8C;   // COMPRESSED_RGBA_BPTC_UNORM_EXT (BC7)
        if (f == 99) return 0x8E8D;              // COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT (BC7_UNORM_SRGB)
    }
    return 0;
}
static bool format_of(uint32_t f, Fmt& o) {
    o = {};
    switch (f) {
    case 27: case 28: case 29: case 30: case 31: case 32: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; return true;
    case 87: case 88: case 90: case 91: case 92: case 93: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, true}; return true;
    case 9: case 10: case 11: case 12: case 13: case 14: o = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8}; return true;
    case 1: case 2: case 3: case 4: o = {GL_RGBA32F, GL_RGBA, GL_FLOAT, 16}; return true;
    case 15: case 16: case 17: case 18: o = {GL_RG32F, GL_RG, GL_FLOAT, 8}; return true;
    case 33: case 34: case 35: case 36: case 37: case 38: o = {GL_RG16F, GL_RG, GL_HALF_FLOAT, 4}; return true;
    case 41: case 42: case 43: o = {GL_R32F, GL_RED, GL_FLOAT, 4}; return true;
    case 53: case 54: case 56: case 57: case 58: case 59: o = {GL_R16F, GL_RED, GL_HALF_FLOAT, 2}; return true;
    case 60: case 61: case 62: case 63: case 64: o = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1}; return true;
    case 65: o = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, false, false, false, true}; return true;
    case 48: case 49: case 50: case 51: case 52: o = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2}; return true;
    case 23: case 24: case 25: o = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4}; return true;
    case 26: o = {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, 4}; return true;
    case 44: case 45: case 46: case 47: o = {GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 4, false, true, true}; return true;
    case 39: case 40: case 41 + 1000: o = {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 4, false, true}; return true;
    case 55: o = {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, 2, false, true}; return true;
    // 32-bit float depth with 8-bit stencil (typeless, depth-stencil, and its depth read as a texture)
    case 19: case 20: case 21: case 22: o = {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 8, false, true, true}; return true;
    case 70: case 71: case 72: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 1; return true;
    case 73: case 74: case 75: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 2; return true;
    case 76: case 77: case 78: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 3; return true;
    case 79: case 80: case 81: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 4; return true;
    case 82: case 83: case 84: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 5; return true;
    // BC6H: decoded to RGB half floats (alpha reads 1, as D3D's does); BC7: decoded to RGBA8
    case 94: case 95: case 96: o = {GL_RGB16F, GL_RGB, GL_HALF_FLOAT, 6}; o.bc = 6; return true;
    case 97: case 98: case 99: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 7; return true;
    default: return false;
    }
}
static bool format_of_tex(uint32_t f, Fmt& o) {
    if (!format_of(f, o)) return false;
    if (o.bc) if (GLenum g = gpu_bc_format(f)) { o.internal = g; o.gpu_bc = true; }
    return true;
}

// ---------------------------------------------------------------- resources
struct Resource : D3DObj {
    bool is_buffer = false;
};
struct Buffer : Resource {
    uint32_t size = 0, usage = 0, bind = 0, cpu = 0, misc = 0, stride = 0;
    std::vector<uint8_t> data;   // current unless gpu_newer; GPU copy updated on demand
    GLuint gl = 0;
    uint64_t version = 1;
    size_t valid_lo = 0, valid_hi = 0;   // byte range already uploaded since the data last changed
    // Mapped with WRITE_DISCARD since the last upload: the GPU copy gets fresh storage (orphaned) before the next
    // write, so a draw still reading the old contents isn't waited for.
    bool orphan_next = false;
    // Last written through Map with DISCARD or NO_OVERWRITE: the game promises not to touch data a draw in flight
    // reads, so writes needn't wait for the GPU (unsynchronized). UpdateSubresource and plain writes clear it.
    bool unsync_ok = false;
    // The GPU wrote it last (compute, stream output): the GL buffer is the current copy. Read back only when something
    // here wants the bytes; mostly it's vertices the next draw takes as they are.
    bool gpu_newer = false;
    void pull() {
        if (!gpu_newer) return;
        gpu_newer = false;
        ensure_gl(false);
        glBindBuffer(GL_COPY_READ_BUFFER, gl);
        if (void* m = glMapBufferRange(GL_COPY_READ_BUFFER, 0, size, GL_MAP_READ_BIT)) {
            std::memcpy(data.data(), m, size);
            glUnmapBuffer(GL_COPY_READ_BUFFER);
        }
    }
    void on_gpu() {   // the GL buffer, holding what the buffer holds
        if (gl) { ensure(0, size); return; }
        glGenBuffers(1, &gl);
        glBindBuffer(GL_ARRAY_BUFFER, gl);
        glBufferData(GL_ARRAY_BUFFER, size, data.data(), GL_DYNAMIC_COPY);
        valid_lo = 0; valid_hi = size;
    }
    void gpu_wrote() { ++version; valid_lo = 0; valid_hi = size; gpu_newer = true; }
    ~Buffer() override { if (gl) { ensure_gl(false); glDeleteBuffers(1, &gl); } }
    uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == IID_ID3D11Buffer || d1 == IID_ID3D11Resource ? com : 0; }
    void ensure(size_t lo, size_t hi) {
        if (!gl || gpu_newer) return;
        hi = std::min<size_t>(hi, size);
        if (lo >= hi || (lo >= valid_lo && hi <= valid_hi)) return;
        glBindBuffer(GL_ARRAY_BUFFER, gl);
        // A write into a buffer that queued draws still read makes the driver wait for the GPU to finish them (each
        // draw of a UI waiting on the last: about 2 ms a draw in PvZ Replanted's menu). Discarded data gets new
        // storage instead; data the game promised not to overwrite is written without waiting.
        if (orphan_next) {
            glBufferData(GL_ARRAY_BUFFER, size, nullptr, usage == 2 ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
            orphan_next = false;
            valid_lo = valid_hi = 0;
        }
        bool written = false;
        if (unsync_ok) {
            if (void* m = glMapBufferRange(GL_ARRAY_BUFFER, (GLintptr)lo, (GLsizeiptr)(hi - lo),
                                           GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)) {
                std::memcpy(m, data.data() + lo, hi - lo);
                written = glUnmapBuffer(GL_ARRAY_BUFFER) == GL_TRUE;
            }
        }
        if (!written) glBufferSubData(GL_ARRAY_BUFFER, lo, hi - lo, data.data() + lo);
        if (hi >= valid_lo && lo <= valid_hi && valid_hi > valid_lo) { valid_lo = std::min(valid_lo, lo); valid_hi = std::max(valid_hi, hi); }
        else { valid_lo = lo; valid_hi = hi; }
    }
    void changed(bool all) { ++version; if (all) { valid_lo = valid_hi = 0; gpu_newer = false; } }
};
struct Texture : Resource {
    uint32_t w = 0, h = 0, mips = 1, array = 1, format = 0, usage = 0, bind = 0, cpu = 0, samples = 1, dim = 2;
    GLenum target = GL_TEXTURE_2D;
    uint32_t misc = 0;
    Fmt f{};
    GLuint gl = 0;
    bool srgb = false;                // stored as sRGB: its views say whether reading and drawing convert (g_srgb)
    bool swizzled_bgra = false;       // BGRA stored as RGBA with a sampler swizzle (textures never rendered to)
    std::vector<uint8_t> staging;     // CPU copy for staging/dynamic textures (mip 0)
    bool backbuffer = false;
    uint64_t serial = 0;              // never reused (an address can be, once a texture is freed)
    int page_size = -2;               // touch: index of its size among the game's texture page sizes (-1 none, -2 not yet looked up)
    Texture();
    ~Texture() override;
    uint64_t query(uint32_t d1) override {
        return d1 == IID_IUnknown || d1 == IID_ID3D11Texture2D || d1 == 0x037e866e || d1 == 0xf8fb5c27 ||
               d1 == IID_ID3D11Resource || d1 == IID_IDXGISurface ? com : 0;
    }
    uint32_t mw(uint32_t m) const { return std::max(1u, w >> m); }
    uint32_t mh(uint32_t m) const { return std::max(1u, h >> m); }
};
struct View : D3DObj {
    uint64_t res = 0;   // the resource's COM pointer (held)
    uint32_t mip = 0, layer = 0;
    uint32_t as = 0;    // the format it's seen in
    ~View() override { if (res && ((ComObj*)(uintptr_t)res)->host) com_release(res); }
    Texture* tex() const { return host<Texture>(res); }
};
static std::string trace_tex(Texture* t) {
    if (!t) return "none";
    char b[96];
    std::snprintf(b, sizeof b, "#%llu %ux%u fmt %u%s", (unsigned long long)t->serial, t->w, t->h, t->format, t->backbuffer ? " (back buffer)" : "");
    return b;
}
struct SRV : View {
    uint32_t format = 0, first = 0, count = 0;
    GLuint buffer_tex = 0;
    uint64_t uploaded = 0;
    ~SRV() override { if (buffer_tex) { ensure_gl(false); glDeleteTextures(1, &buffer_tex); } }
    uint64_t query(uint32_t d1) override { return d1 == 0 || d1 == 0xb0e06fe0 ? com : 0; } };
struct UAV : View {
    uint32_t format = 0, vdim = 0, first = 0, count = ~0u;   // buffers: first element, element count
    uint64_t query(uint32_t d1) override { return d1 == 0 || d1 == 0x28acf509 ? com : 0; }
};
struct RTV : View { uint64_t query(uint32_t d1) override { return d1 == 0 || d1 == 0xdfdba067 ? com : 0; } };
struct DSV : View { uint64_t query(uint32_t d1) override { return d1 == 0 || d1 == 0x9fdac92a ? com : 0; } };

struct BlendState : D3DObj { uint8_t d[8 + 8 * 32]; };
struct DepthState : D3DObj { uint8_t d[52]; };
struct RasterState : D3DObj { uint8_t d[40]; };
struct SamplerState : D3DObj {
    GLuint gl = 0, raw = 0;   // raw: the same, sRGB pictures read as they're stored
    ~SamplerState() override { ensure_gl(false); glDeleteSamplers(1, &gl); if (raw) glDeleteSamplers(1, &raw); }
};
struct Query : D3DObj { uint32_t type = 0; };

struct LayoutElem { std::string name; uint32_t index, format, slot, offset, instance, step; };
struct InputLayout : D3DObj { std::vector<LayoutElem> elems; };
struct Shader : D3DObj {
    bool vertex = false;
    std::vector<uint8_t> code;
    std::vector<DxbcSigElem> inputs;   // vertex shaders: the input signature
    DxbcShader ps;                     // pixel shaders: translated once
    DxbcShader cs;                     // compute shaders: translated once (UAV formats filled in per dispatch)
    std::map<uint32_t, DxbcShader> vs; // vertex shaders: translated per BGRA input mask
    uint64_t id;
};

// A vertex shader's outputs written into buffers (Unity bends characters' skin this way): what goes where
struct StreamOutShader : D3DObj {
    struct Out { std::string name; uint32_t index = 0, start = 0, count = 0, slot = 0; };
    std::vector<Out> outs;
    uint32_t stride[4] = {};
    uint64_t id = 0;
};

// ================================================================ device state
struct Program {
    GLuint gl = 0;
    bool ok = false;
    GLint cb_loc[2][16];
    uint32_t cb_size[2][16];
    uint64_t cb_version[2][16];
    uint64_t cb_buf[2][16];
    uint32_t cb_offset[2][16] = {};
    GLuint ubo[2][16] = {};   // only for programs that exceeded ordinary uniform space
    GLint layer_loc = -1;     // k_layer: the pixel shader reads SV_RenderTargetArrayIndex
    GLint vid_loc = -1;       // k_vid_base: the vertex shader reads SV_VertexID (the streaming offset to add back)
    struct Binding { int slot, sampler, dim, unit; };
    std::vector<Binding> tex[2];   // (texture slot, sampler slot) per texture unit
};

static constexpr int ST_VS = 0, ST_PS = 1;
struct State {
    uint64_t vs = 0, ps = 0, layout = 0;
    uint64_t vb[16] = {};
    uint32_t vb_stride[16] = {}, vb_offset[16] = {};
    uint64_t ib = 0;
    uint32_t ib_format = 0, ib_offset = 0;
    uint32_t topology = 4;
    uint64_t cb[2][16] = {};
    uint32_t cb_first[2][16] = {}, cb_count[2][16] = {};
    uint64_t srv[2][128] = {};
    uint64_t sampler[2][16] = {};
    uint64_t rtv[8] = {};
    // compute
    uint64_t gs = 0, so[4] = {};   // a geometry shader; the stream output buffers
    uint32_t so_offset[4] = {};
    uint64_t cs = 0;
    uint64_t cs_cb[16] = {};
    uint32_t cs_cb_first[16] = {};
    uint64_t cs_srv[128] = {}, cs_sampler[16] = {};
    uint64_t uav[8] = {};
    uint64_t dsv = 0;
    uint64_t blend = 0, depth = 0, raster = 0;
    float blend_factor[4] = {1, 1, 1, 1};
    uint32_t stencil_ref = 0;
    float vp[6] = {0, 0, 1, 1, 0, 1};
    int32_t scissor[4] = {};
};

static State g_st;
// A geometry shader is bound. They aren't translated; the one kind that matters (Unreal's "write to slice", which
// sends each instance of a quad to its own slice of a volume texture, e.g. the colour grading table everything 3D is
// tonemapped through) is done by drawing the instances one at a time into one slice each.
static bool g_gs_on = false;
static uint32_t g_layer_add = 0;          // added to colour targets' slice while drawing slice by slice
static Program* g_cur_prog = nullptr;     // the program prepare() set up
static GLuint g_default_raw = 0;
static GLuint g_default_sampler = 0, g_nearest_sampler = 0;
// VAOs belong to the drawing context, even when buffers are shared.
struct VertexState { GLuint vao = 0; uint32_t enabled = 0; };
static thread_local std::map<EGLContext, VertexState> g_vertex_states;
// (colour texture serial, depth texture serial) -> framebuffer. Serials, not addresses: a texture created after one
// was freed can get its address, and would then be handed the old framebuffer, attached to a deleted texture.
// Framebuffers aren't shared between GL contexts, so each context has its own (Unreal moves its drawing to another
// thread, so a shared context, when the resolution changes; it got the window context's framebuffer names: 0x506).
using FboMap = std::map<std::array<uint64_t, 18>, GLuint>;
static std::map<EGLContext, FboMap> g_fbos_by_ctx;
static uint64_t g_next_serial = 1;
static std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> g_target_size;   // render target serial -> size
static std::map<std::tuple<uint64_t, uint64_t, uint32_t>, std::unique_ptr<Program>> g_programs;
static uint64_t g_next_shader_id = 1;

static uint64_t g_device = 0, g_context = 0, g_dxgi_device = 0, g_adapter = 0, g_factory = 0, g_output = 0;
static uint64_t vt_texture, vt_buffer, vt_srv, vt_uav, vt_rtv, vt_dsv, vt_blend, vt_depth, vt_raster, vt_sampler, vt_layout, vt_vs, vt_ps,
    vt_query, vt_swapchain;

struct Device : D3DObj {
    uint64_t query(uint32_t d1) override {
        if (d1 == IID_IUnknown || d1 == IID_ID3D11Device) return com;
        if (d1 == IID_IDXGIDevice || d1 == IID_IDXGIDevice1 || d1 == IID_IDXGIDevice2 || d1 == IID_IDXGIObject) return g_dxgi_device;
        return 0;
    }
};
struct Context : D3DObj { uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == IID_ID3D11DeviceContext ? com : 0; } };
struct DxgiDevice : D3DObj {
    uint64_t query(uint32_t d1) override {
        if (d1 == IID_IDXGIDevice || d1 == IID_IDXGIDevice1 || d1 == IID_IDXGIDevice2 || d1 == IID_IDXGIObject || d1 == IID_IUnknown) return com;
        if (d1 == IID_ID3D11Device) return g_device;
        return 0;
    }
};
struct Adapter : D3DObj { uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == IID_IDXGIAdapter || d1 == IID_IDXGIAdapter1 || d1 == IID_IDXGIObject ? com : 0; } };
struct Factory : D3DObj { uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == IID_IDXGIFactory || d1 == IID_IDXGIFactory1 || d1 == IID_IDXGIFactory2 || d1 == IID_IDXGIObject ? com : 0; } };
struct Output : D3DObj { uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == 0xae02eedb ? com : 0; } };
struct SwapChain : D3DObj {
    uint64_t buffer = 0;   // back buffer texture (COM)
    uint32_t w = 0, h = 0, format = 28;
    int frame = 0;
    uint64_t query(uint32_t d1) override { return d1 == IID_IUnknown || d1 == IID_IDXGISwapChain || d1 == IID_IDXGISwapChain1 || d1 == IID_IDXGIObject ? com : 0; }
};

static void addref(uint64_t o) { if (o) ++((ComObj*)(uintptr_t)o)->refs; }

// ================================================================ textures
static void tex_params(Texture* t) {
    glBindTexture(t->target, t->gl);
    if (t->swizzled_bgra) {
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_B, GL_RED);
    }
    if (t->f.alpha_only) {
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_R, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_G, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_B, GL_ZERO);
        glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_A, GL_RED);
    }
    glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, (GLint)t->mips - 1);
}
// ---------------------------------------------------------------- block-compressed textures (BC1-BC5) to RGBA8
static void bc_colors(const uint8_t* b, uint8_t out[16][4], bool bc1) {
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t pal[4][4];
    auto expand = [](uint16_t v, uint8_t* o) {
        o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
        o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
        o[2] = (uint8_t)((v & 31) * 255 / 31);
        o[3] = 255;
    };
    expand(c0, pal[0]);
    expand(c1, pal[1]);
    if (!bc1 || c0 > c1) {
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3);
            pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3);
        }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int k = 0; k < 3; ++k) pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2);
        pal[2][3] = 255;
        pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
    }
    uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int p = 0; p < 16; ++p) std::memcpy(out[p], pal[(idx >> (2 * p)) & 3], 4);
}
// a BC4-style channel: two endpoints and 3-bit indices
static void bc_channel(const uint8_t* b, uint8_t out[16][4], int ch) {
    uint8_t a0 = b[0], a1 = b[1], pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) for (int k = 1; k < 7; ++k) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
    else {
        for (int k = 1; k < 5; ++k) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int p = 0; p < 16; ++p) out[p][ch] = pal[(bits >> (3 * p)) & 7];
}
static void bc_block(int bc, const uint8_t* b, uint8_t out[16][4]) {
    switch (bc) {
    case 1: bc_colors(b, out, true); break;
    case 2:
        bc_colors(b + 8, out, false);
        for (int p = 0; p < 16; ++p) out[p][3] = (uint8_t)(((b[p / 2] >> (4 * (p & 1))) & 15) * 17);
        break;
    case 3: bc_colors(b + 8, out, false); bc_channel(b, out, 3); break;
    case 4:
        bc_channel(b, out, 0);
        for (int p = 0; p < 16; ++p) { out[p][1] = out[p][2] = 0; out[p][3] = 255; }
        break;
    case 5:
        bc_channel(b, out, 0);
        bc_channel(b + 8, out, 1);
        for (int p = 0; p < 16; ++p) { out[p][2] = 0; out[p][3] = 255; }
        break;
    }
}
// decodes block rows [by0, by1) of a w x h pixel area (pitch: bytes per row of blocks) into tightly packed RGBA8
// BC6H and BC7 (bcdec, MIT / Unlicense: third_party/bcdec)
static void bc_decode_rows_bptc(int bc, bool is_signed, int w, int h, const uint8_t* src, uint32_t pitch, uint8_t* out, int by0, int by1) {
    int bw = (w + 3) / 4;
    const int px_size = bc == 6 ? 6 : 4;
    uint8_t block[16 * 6];
    for (int by = by0; by < by1; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* b = src + (size_t)by * pitch + (size_t)bx * 16;
            if (bc == 6) bcdec_bc6h_half(b, block, 4 * 3, is_signed ? 1 : 0);   // pitch in halves
            else bcdec_bc7(b, block, 4 * 4);                                     // pitch in bytes
            for (int p = 0; p < 16; ++p) {
                int x = bx * 4 + (p & 3), y = by * 4 + (p >> 2);
                if (x < w && y < h) std::memcpy(&out[((size_t)y * w + x) * px_size], &block[p * px_size], px_size);
            }
        }
}
static void bc_decode_rows(int bc, int w, int h, const uint8_t* src, uint32_t pitch, uint8_t* out, int by0, int by1) {
    if (bc >= 6) { bc_decode_rows_bptc(bc & 7, (bc & 8) != 0, w, h, src, pitch, out, by0, by1); return; }
    int bw = (w + 3) / 4, bsize = bc == 1 || bc == 4 ? 8 : 16;
    uint8_t px[16][4];
    for (int by = by0; by < by1; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            bc_block(bc, src + (size_t)by * pitch + (size_t)bx * bsize, px);
            for (int p = 0; p < 16; ++p) {
                int x = bx * 4 + (p & 3), y = by * 4 + (p >> 2);
                if (x < w && y < h) std::memcpy(&out[((size_t)y * w + x) * 4], px[p], 4);
            }
        }
}
// big textures are decoded on several threads: scene loads upload hundreds of them
// [bc] 6 and 7 are BC6H and BC7; BC6H's signed form is 6 | 8. BC6H comes out as 6-byte pixels (RGB halves).
static std::vector<uint8_t> bc_decode(int bc, int w, int h, const uint8_t* src, uint32_t pitch) {
    int bh = (h + 3) / 4;
    std::vector<uint8_t> out((size_t)w * h * ((bc & 7) == 6 ? 6 : 4));
    unsigned n = (size_t)w * h >= 256 * 256 ? std::min(4u, std::max(1u, std::thread::hardware_concurrency())) : 1;
    if (n <= 1 || bh < (int)n) { bc_decode_rows(bc, w, h, src, pitch, out.data(), 0, bh); return out; }
    std::vector<std::thread> th;
    int per = (bh + (int)n - 1) / (int)n;
    for (unsigned k = 1; k < n; ++k) {
        int a = (int)k * per, b = std::min(bh, a + per);
        if (a < b) th.emplace_back(bc_decode_rows, bc, w, h, src, pitch, out.data(), a, b);
    }
    bc_decode_rows(bc, w, h, src, pitch, out.data(), 0, std::min(bh, per));
    for (auto& t : th) t.join();
    return out;
}

// converts BGRA rows to RGBA when the texture stores real RGBA (render targets)
// The size of one pixel as GL reads it for a (format, type) pair: what an upload's rows really take.
static uint32_t gl_pixel_size(GLenum format, GLenum type) {
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8: return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8;
    default: break;
    }
    uint32_t comp = 4;
    switch (format) {
    case GL_RED: case GL_RED_INTEGER: case GL_DEPTH_COMPONENT: case GL_ALPHA: case GL_LUMINANCE: comp = 1; break;
    case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: comp = 2; break;
    case GL_RGB: case GL_RGB_INTEGER: comp = 3; break;
    default: comp = 4; break;
    }
    uint32_t size = 1;
    switch (type) {
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: size = 2; break;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: size = 4; break;
    default: size = 1; break;
    }
    return comp * size;
}

// The last texture upload, for the crash report: the driver may read the data later on a thread of its own.
static char g_last_upload[256];
extern "C" const char* k64_last_upload() { return g_last_upload; }

static void upload(Texture* t, uint32_t mip, int x, int y, int w, int h, const uint8_t* src, uint32_t pitch, uint32_t layer = 0) {
    PERF(PK_UPLOAD);
    std::snprintf(g_last_upload, sizeof g_last_upload, "texture %ux%u (mip %u %dx%d at %d,%d, layer %u) DXGI %u, data %p pitch %u",
                  t->w, t->h, mip, w, h, x, y, layer, t->format, (const void*)src, pitch);
    glBindTexture(t->target, t->gl);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    auto sub = [&](GLenum fmt, GLenum type, const void* p) {
        if (t->target == GL_TEXTURE_2D_ARRAY || t->target == GL_TEXTURE_3D) glTexSubImage3D(t->target, mip, x, y, (GLint)layer, w, h, 1, fmt, type, p);
        else if (t->target == GL_TEXTURE_CUBE_MAP) glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, mip, x, y, w, h, fmt, type, p);
        else glTexSubImage2D(GL_TEXTURE_2D, mip, x, y, w, h, fmt, type, p);
    };
    if (t->f.gpu_bc) {
        int bw = (w + 3) / 4, bh = (h + 3) / 4, bsize = t->f.bc == 1 || t->f.bc == 4 ? 8 : 16;
        size_t row = (size_t)bw * bsize;
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        std::vector<uint8_t> tmp;
        const uint8_t* p = src;
        // always from a copy of our own (with room to spare): the driver may read it on its own thread, and past the
        // end of the game's memory would be a page it can't read
        tmp.assign(row * bh + 64, 0);
        for (int r = 0; r < bh; ++r) std::memcpy(&tmp[r * row], src + (size_t)r * pitch, std::min<size_t>(row, pitch));
        p = tmp.data();
        GLsizei n = (GLsizei)(row * bh);
        if (t->target == GL_TEXTURE_2D_ARRAY || t->target == GL_TEXTURE_3D) glCompressedTexSubImage3D(t->target, mip, x, y, (GLint)layer, w, h, 1, t->f.internal, n, p);
        else if (t->target == GL_TEXTURE_CUBE_MAP) glCompressedTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, mip, x, y, w, h, t->f.internal, n, p);
        else glCompressedTexSubImage2D(GL_TEXTURE_2D, mip, x, y, w, h, t->f.internal, n, p);
        return;
    }
    if (t->f.bc) {
        GLenum tg = t->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : t->target;
        if (t->f.bc <= 5 && !t->srgb && kgl_bc::decode(t->f.bc, tg, t->gl, (int)mip, (int)layer, x, y, w, h, src, pitch, log)) return;
        bool bc6 = t->f.bc == 6;
        std::vector<uint8_t> px = bc_decode(bc6 && t->format == 96 ? 6 | 8 : t->f.bc, w, h, src, pitch);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (bc6) sub(GL_RGB, GL_HALF_FLOAT, px.data());
        else sub(GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        return;
    }
    if (t->f.bgra && !t->swizzled_bgra) {
        std::vector<uint8_t> tmp((size_t)w * h * 4);
        for (int r = 0; r < h; ++r)
            for (int k = 0; k < w; ++k) {
                const uint8_t* s = src + (size_t)r * pitch + 4 * k;
                uint8_t* d = &tmp[((size_t)r * w + k) * 4];
                d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
            }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        sub(t->f.format, t->f.type, tmp.data());
        return;
    }
    // From a tightly packed copy of our own, sized by what GL will read (with room to spare), not straight from the
    // game's memory: the driver may read it later on a thread of its own, and a read past the end of the game's data
    // lands on a page it can't read (PvZ Replanted crashed the Adreno driver that way in CreateTexture2D).
    uint32_t px = gl_pixel_size(t->f.format, t->f.type);
    if (t->f.bpp && px != t->f.bpp) {
        static int warned = 0;
        if (warned++ < 5) log("texture DXGI %u: %u bytes a pixel in the game's data, %u in GL's", t->format, t->f.bpp, px);
    }
    size_t row = (size_t)w * px, have = std::min<size_t>(row, pitch);
    std::vector<uint8_t> tmp(row * h + 64, 0);
    for (int r = 0; r < h; ++r) std::memcpy(&tmp[(size_t)r * row], src + (size_t)r * pitch, have);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    sub(t->f.format, t->f.type, tmp.data());
}
static bool make_texture(Texture* t) {
    // R16_TYPELESS can back either an ordinary texture or a D16_UNORM depth view.
    uint32_t storage = t->format == 53 && (t->bind & 0x40) ? 55 : t->format;
    if (!format_of_tex(storage, t->f)) { log("texture format %u isn't supported", t->format); return false; }
    if (!t->mips) { uint32_t m = 1, s = std::max({t->w, t->h, t->dim == 3 ? t->array : 1u}); while (s > 1) { s >>= 1; ++m; } t->mips = m; }
    if (g_srgb && (srgb_view(storage) || srgb_typeless(storage)) && !(t->bind & 0x80)) {   // (not what compute writes)
        t->srgb = true;
        if (t->f.gpu_bc && t->f.bc <= 3) {
            if (g_has_s3tc_srgb) t->f.internal = t->f.bc == 1 ? 0x8C4D : t->f.bc == 2 ? 0x8C4E : 0x8C4F;
            else { t->f.gpu_bc = false; t->f.internal = GL_SRGB8_ALPHA8; }
        } else if (t->f.gpu_bc) t->f.internal = 0x8E8D;   // BC7
        else t->f.internal = GL_SRGB8_ALPHA8;
    }
    t->swizzled_bgra = t->f.bgra && !(t->bind & 0x20);
    if (t->usage == 3) { t->staging.assign((size_t)t->w * t->h * t->f.bpp, 0); return true; }   // staging: CPU only
    ensure_gl(false);
    glGenTextures(1, &t->gl);
    glBindTexture(t->target, t->gl);
    if (t->target == GL_TEXTURE_3D || t->target == GL_TEXTURE_2D_ARRAY)
        glTexStorage3D(t->target, t->mips, t->f.internal, t->w, t->h, t->array);
    else glTexStorage2D(t->target, (GLsizei)t->mips, t->f.internal, (GLsizei)t->w, (GLsizei)t->h);
    tex_params(t);
    if (t->usage == 2) t->staging.assign((size_t)t->w * t->h * t->f.bpp, 0);   // dynamic: written through Map
    return true;
}
static uint64_t new_texture(uint32_t w, uint32_t h, uint32_t format, uint32_t bind, uint32_t usage, uint32_t mips,
                            uint32_t layers = 1, uint32_t misc = 0, bool volume = false) {
    auto* t = new Texture;
    t->w = w; t->h = h; t->format = format; t->bind = bind; t->usage = usage; t->mips = mips;
    t->array = layers;
    t->misc = misc;
    t->dim = volume ? 3 : 2;
    t->target = volume ? GL_TEXTURE_3D : (misc & 4) && layers == 6 ? GL_TEXTURE_CUBE_MAP
              : layers > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    if (volume || layers > 1) {
        static std::atomic<int> reports{0};
        if (reports++ < 12) log("texture target %#x: %ux%ux%u DXGI %u bind %#x", t->target, w, h, layers, format, bind);
    }
    if (!make_texture(t)) { delete t; return 0; }
    if (bind & 0x20) g_target_size[t->serial] = {w, h};
    gl_check("CreateTexture2D");
    return wrap(t, vt_texture);
}

// ================================================================ framebuffers
static void attach_texture(GLenum point, Texture* t, View* view) {
    uint32_t layer = view ? view->layer : 0, mip = view ? view->mip : 0;
    if (t->target == GL_TEXTURE_3D || t->target == GL_TEXTURE_2D_ARRAY) {
        if (point != GL_DEPTH_ATTACHMENT && point != GL_DEPTH_STENCIL_ATTACHMENT) layer += g_layer_add;
        glFramebufferTextureLayer(GL_FRAMEBUFFER, point, t->gl, mip, layer);
    }
    else {
        GLenum face = t->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : t->target;
        glFramebufferTexture2D(GL_FRAMEBUFFER, point, face, t->gl, mip);
    }
}
static GLuint fbo_for_mrt(Texture* const colors[8], int ncolors, Texture* depth, View* const* views = nullptr) {
    ensure_gl(true);
    std::array<uint64_t, 18> key{};
    int max_c = 0;
    for (int i = 0; i < ncolors && i < 8; ++i) {
        if (colors[i]) { key[i] = colors[i]->serial; max_c = i + 1; }
    }
    key[8] = depth ? depth->serial : 0;
    if (views) for (int i = 0; i < 9; ++i)
        if (views[i]) key[9 + i] = uint64_t(views[i]->layer + (i < 8 ? g_layer_add : 0)) << 32 | views[i]->mip;
    if (g_layer_add && !views) key[9] = uint64_t(g_layer_add) << 32;
    FboMap& g_fbos = g_fbos_by_ctx[eglGetCurrentContext()];
    auto it = g_fbos.find(key);
    if (it != g_fbos.end()) return it->second;
    GLuint f;
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    if (max_c > 0) {
        GLenum bufs[8];
        for (int i = 0; i < max_c; ++i) {
            if (colors[i] && colors[i]->gl) {
                attach_texture(GL_COLOR_ATTACHMENT0 + i, colors[i], views ? views[i] : nullptr);
                bufs[i] = GL_COLOR_ATTACHMENT0 + i;
            } else {
                bufs[i] = GL_NONE;
            }
        }
        glDrawBuffers(max_c, bufs);
    } else {
        GLenum none = GL_NONE;
        glDrawBuffers(1, &none);
    }
    if (depth && depth->gl) attach_texture(depth->f.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, depth, views ? views[8] : nullptr);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        log("framebuffer incomplete (%#x)", st);
        for (int i = 0; i < max_c; ++i)
            if (auto* t = colors[i]) log("  color %d: %ux%u DXGI %u layers %u", i, t->w, t->h, t->format, t->array);
        if (depth) log("  depth: %ux%u DXGI %u layers %u", depth->w, depth->h, depth->format, depth->array);
    }
    g_fbos[key] = f;
    return f;
}
static GLuint fbo_for(Texture* color, Texture* depth) {
    Texture* colors[8] = {color};
    return fbo_for_mrt(colors, color ? 1 : 0, depth);
}
// forget framebuffers using a texture that's going away
static void drop_fbos(Texture* t) {
    EGLContext cur = eglGetCurrentContext();
    for (auto& [ctx, fbos] : g_fbos_by_ctx)
        for (auto it = fbos.begin(); it != fbos.end();) {
            bool hit = false;
            for (int i = 0; i < 9; ++i) if (it->first[i] == t->serial) { hit = true; break; }
            // another context's framebuffer can't be deleted from here: forgotten (its name stays taken)
            if (hit) { if (ctx == cur) glDeleteFramebuffers(1, &it->second); it = fbos.erase(it); }
            else ++it;
        }
}
Texture::Texture() : serial(g_next_serial++) {}
// its framebuffers go with it
Texture::~Texture() {
    ensure_gl(false);
    drop_fbos(this);
    if (gl) glDeleteTextures(1, &gl);
}

static void srgb_writes(bool on) { if (on) glEnable(KGL_FRAMEBUFFER_SRGB); else glDisable(KGL_FRAMEBUFFER_SRGB); }
static void bind_targets() {
    ensure_gl(true);
    Texture* colors[8] = {};
    View* views[9] = {};
    int ncolors = 0;
    for (int i = 0; i < 8; ++i) {
        RTV* r = host<RTV>(g_st.rtv[i]);
        views[i] = r;
        colors[i] = r ? r->tex() : nullptr;
        if (colors[i]) ncolors = i + 1;
    }
    DSV* d = host<DSV>(g_st.dsv);
    Texture* dt = d ? d->tex() : nullptr;
    views[8] = d;
    sc_bind_framebuffer(fbo_for_mrt(colors, ncolors, dt, views));
    if (g_srgb) srgb_writes(views[0] && srgb_view(views[0]->as));
}

// ================================================================ shaders and programs
static GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetShaderInfoLog(s, sizeof buf, nullptr, buf);
        log("shader didn't compile: %s\n%s", buf, src.c_str());
        glDeleteShader(s);
        return 0;
    }
    return s;
}
static bool vertex_format(uint32_t f, GLint& n, GLenum& type, GLboolean& norm, bool& bgra) {
    bgra = false;
    norm = GL_FALSE;
    switch (f) {
    case 2: n = 4; type = GL_FLOAT; return true;
    case 3: n = 4; type = GL_UNSIGNED_INT; return true;   // R32G32B32A32_UINT: Unity's bone indices
    case 4: n = 4; type = GL_INT; return true;
    case 6: n = 3; type = GL_FLOAT; return true;
    case 7: n = 3; type = GL_UNSIGNED_INT; return true;
    case 17: n = 2; type = GL_UNSIGNED_INT; return true;
    case 43: n = 1; type = GL_INT; return true;
    case 16: n = 2; type = GL_FLOAT; return true;
    case 18: n = 2; type = GL_INT; return true;
    case 41: n = 1; type = GL_FLOAT; return true;
    case 42: n = 1; type = GL_UNSIGNED_INT; return true;   // R32_UINT
    case 10: n = 4; type = GL_HALF_FLOAT; return true;
    case 34: n = 2; type = GL_HALF_FLOAT; return true;
    case 28: n = 4; type = GL_UNSIGNED_BYTE; norm = GL_TRUE; return true;
    case 87: n = 4; type = GL_UNSIGNED_BYTE; norm = GL_TRUE; bgra = true; return true;
    case 30: n = 4; type = GL_UNSIGNED_BYTE; return true;
    case 32: n = 4; type = GL_BYTE; return true;
    case 31: n = 4; type = GL_BYTE; norm = GL_TRUE; return true;
    case 35: n = 2; type = GL_UNSIGNED_SHORT; norm = GL_TRUE; return true;
    case 36: n = 2; type = GL_UNSIGNED_SHORT; return true;
    case 37: n = 2; type = GL_SHORT; norm = GL_TRUE; return true;
    case 38: n = 2; type = GL_SHORT; return true;
    case 11: n = 4; type = GL_UNSIGNED_SHORT; norm = GL_TRUE; return true;
    case 12: n = 4; type = GL_UNSIGNED_SHORT; return true;
    case 13: n = 4; type = GL_SHORT; norm = GL_TRUE; return true;
    case 14: n = 4; type = GL_SHORT; return true;
    default: return false;
    }
}
// input register of the vertex shader fed by a layout element (-1 if none)
static int input_reg(Shader* vs, const LayoutElem& e) {
    for (auto& s : vs->inputs)
        if (s.index == e.index && s.name == e.name) return (int)s.reg;
    return -1;
}
static uint32_t bgra_mask(Shader* vs, InputLayout* il) {
    uint32_t m = 0;
    if (!il) return 0;
    for (auto& e : il->elems) {
        GLint n; GLenum t; GLboolean nm; bool bgra;
        if (vertex_format(e.format, n, t, nm, bgra) && bgra) { int r = input_reg(vs, e); if (r >= 0) m |= 1u << r; }
    }
    return m;
}
// Retry large pixel shaders without consuming default uniform locations.
// std140 vec4 arrays have the same 16-byte stride as D3D constant registers.
static bool use_uniform_blocks(std::string& src, const DxbcShader& shader) {
    GLint limit = 0;
    glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &limit);
    bool changed = false;
    for (int k = 0; k < 16; ++k) {
        uint32_t count = shader.cb_size[k];
        if (!count || count > uint32_t(limit / 16)) continue;
        std::string name = "p_cb" + std::to_string(k);
        std::string field = "vec4 " + name + "[" + std::to_string(count) + "];";
        std::string decl = "uniform " + field;
        auto at = src.find(decl);
        if (at == std::string::npos) continue;
        src.replace(at, decl.size(), "layout(std140) uniform B_" + name + " { highp " + field + " };");
        changed = true;
    }
    return changed;
}

static Program* program_for(Shader* vs, Shader* ps, uint32_t bgra, const StreamOutShader* so = nullptr) {
    auto key = std::make_tuple(vs->id, so ? so->id : ps ? ps->id : 0, bgra);
    auto it = g_programs.find(key);
    if (it != g_programs.end()) return it->second.get();
    auto p = std::make_unique<Program>();
    Program* pr = p.get();
    g_programs[key] = std::move(p);
    std::memset(pr->cb_loc, -1, sizeof pr->cb_loc);
    std::memset(pr->cb_size, 0, sizeof pr->cb_size);
    std::memset(pr->cb_version, 0, sizeof pr->cb_version);
    std::memset(pr->cb_buf, 0, sizeof pr->cb_buf);
    auto vit = vs->vs.find(bgra);
    if (vit == vs->vs.end()) {
        DxbcShader d;
        if (!dxbc_translate(vs->code.data(), vs->code.size(), d, bgra)) log("vertex shader not translated: %s", d.error.c_str());
        vit = vs->vs.emplace(bgra, std::move(d)).first;
    }
    DxbcShader& v = vit->second;
    static DxbcShader empty_ps;
    if (empty_ps.glsl.empty()) empty_ps.glsl = "#version 300 es\nprecision highp float;\nvoid main() {}\n";
    DxbcShader& f = ps ? ps->ps : empty_ps;
    if (v.glsl.empty() || f.glsl.empty()) return pr;
    // a pixel shader input the vertex shader doesn't write still needs a declaration on the vertex side
    std::string vsrc = v.glsl;
    for (auto& e : f.inputs) {
        if (e.sysval) continue;
        std::string name = dxbc_varying(e);
        if (vsrc.find(" " + name + ";") == std::string::npos) {
            int cnt = __builtin_popcount(e.mask);
            std::string ty = cnt == 1 ? "float" : "vec" + std::to_string(cnt);
            vsrc.insert(vsrc.find("void k_out()"), "out " + ty + " " + name + ";\n");
        }
    }
    std::string fsrc = kplat::perf_fs(f.glsl);
    // KILN_DUMP_SHADERS=<folder>: each program's GLSL, as vs<id>_ps<id>.glsl (for debugging on the desktop runner)
    if (const char* dir = std::getenv("KILN_DUMP_SHADERS")) {
        char name[512];
        std::snprintf(name, sizeof name, "%s/vs%llu_ps%llu.glsl", dir, (unsigned long long)vs->id, ps ? (unsigned long long)ps->id : 0ull);
        if (FILE* fp = std::fopen(name, "w")) { std::fprintf(fp, "%s\n// ----- fragment -----\n%s", vsrc.c_str(), fsrc.c_str()); std::fclose(fp); }
    }
    {
        static int warned = 0;
        if ((!v.warning.empty() || !f.warning.empty()) && warned++ < 6) log("shader approximated: %s%s", v.warning.c_str(), f.warning.c_str());
    }
    bool blocks = false;
    for (;;) {
        GLuint a = compile(GL_VERTEX_SHADER, vsrc), b = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!a || !b) {
            if (a) glDeleteShader(a);
            if (b) glDeleteShader(b);
            return pr;
        }
        pr->gl = glCreateProgram();
        glAttachShader(pr->gl, a);
        glAttachShader(pr->gl, b);
        if (so) {
            std::vector<std::string> names;
            for (auto& o : so->outs)
                for (auto& e : v.outputs)
                    if (e.index == o.index && strcasecmp(e.name.c_str(), o.name.c_str()) == 0) names.push_back(dxbc_varying(e));
            std::vector<const char*> list;
            for (auto& n : names) list.push_back(n.c_str());
            glTransformFeedbackVaryings(pr->gl, (GLsizei)list.size(), list.data(), GL_INTERLEAVED_ATTRIBS);
        }
        { PERF(PK_SHADER); glLinkProgram(pr->gl); }
        glDeleteShader(a);
        glDeleteShader(b);
        GLint ok;
        glGetProgramiv(pr->gl, GL_LINK_STATUS, &ok);
        if (ok) { if (blocks) log("pixel shader linked with uniform blocks"); break; }
        char buf[2048] = {};
        glGetProgramInfoLog(pr->gl, sizeof buf, nullptr, buf);
        glDeleteProgram(pr->gl);
        pr->gl = 0;
        if (blocks || !use_uniform_blocks(fsrc, f)) {
            log("program didn't link (%zu vertex and %zu pixel samplers): %s", v.tex_samplers.size(), f.tex_samplers.size(), buf);
            return pr;
        }
        blocks = true;
        log("retrying pixel shader with uniform blocks: %s", buf);
    }
    glUseProgram(pr->gl);
    pr->layer_loc = glGetUniformLocation(pr->gl, "k_layer");
    pr->vid_loc = glGetUniformLocation(pr->gl, "k_vid_base");
    for (int s = 0; s < 2; ++s) {
        DxbcShader& d = s == 0 ? v : f;
        const char* pre = s == 0 ? "v" : "p";
        for (int k = 0; k < 16; ++k) {
            if (!d.cb_size[k]) continue;
            pr->cb_size[s][k] = d.cb_size[k];
            std::string name = std::string(pre) + "_cb" + std::to_string(k);
            if (blocks && s == ST_PS) {
                GLuint block = glGetUniformBlockIndex(pr->gl, ("B_" + name).c_str());
                if (block != GL_INVALID_INDEX) {
                    glUniformBlockBinding(pr->gl, block, block);
                    pr->cb_loc[s][k] = (GLint)block;
                    glGenBuffers(1, &pr->ubo[s][k]);
                    pr->cb_offset[s][k] = ~0u; // initialize even if unbound
                    continue;
                }
            }
            pr->cb_loc[s][k] = glGetUniformLocation(pr->gl, name.c_str());
        }
    }
    // texture units: the pixel shader's first, from 0, then the vertex shader's after them. Adreno refuses a
    // fragment sampler on a unit past its 16 (an Unreal material with a vertex texture or two pushed it over)
    int unit = 0;
    for (int s : {ST_PS, ST_VS}) {
        DxbcShader& d = s == ST_VS ? v : f;
        const char* pre = s == ST_VS ? "v" : "p";
        for (auto& [t, smp] : d.tex_samplers) {
            pr->tex[s].push_back({t, smp, d.tex_dims[pr->tex[s].size()], unit});
            GLint loc = glGetUniformLocation(pr->gl, (std::string(pre) + "_t" + std::to_string(t) + "_s" + std::to_string(smp)).c_str());
            glUniform1i(loc, unit);
            ++unit;
        }
    }
    pr->ok = true;
    return pr;
}

// ================================================================ fixed-function state
static GLenum blend_factor(uint32_t b) {
    switch (b) {
    case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA; case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR; case 11: return GL_SRC_ALPHA_SATURATE;
    case 14: return GL_CONSTANT_COLOR; case 15: return GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}
static GLenum blend_op(uint32_t o) {
    switch (o) { case 2: return GL_FUNC_SUBTRACT; case 3: return GL_FUNC_REVERSE_SUBTRACT; case 4: return GL_MIN; case 5: return GL_MAX; default: return GL_FUNC_ADD; }
}
static GLenum compare(uint32_t f) {
    switch (f) {
    case 1: return GL_NEVER; case 2: return GL_LESS; case 3: return GL_EQUAL; case 4: return GL_LEQUAL;
    case 5: return GL_GREATER; case 6: return GL_NOTEQUAL; case 7: return GL_GEQUAL; default: return GL_ALWAYS;
    }
}
static GLenum stencil_op(uint32_t o) {
    switch (o) {
    case 2: return GL_ZERO; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR;
    case 6: return GL_INVERT; case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; default: return GL_KEEP;
    }
}
static uint32_t u32at(const uint8_t* p, int o) { uint32_t v; std::memcpy(&v, p + o, 4); return v; }

static void apply_state() {
    // blend
    BlendState* b = host<BlendState>(g_st.blend);
    if (b && u32at(b->d, 8)) {
        const uint8_t* r = b->d + 8;
        sc_enable(GL_BLEND);
        sc_blend_func(blend_factor(u32at(r, 4)), blend_factor(u32at(r, 8)), blend_factor(u32at(r, 16)), blend_factor(u32at(r, 20)));
        sc_blend_eq(blend_op(u32at(r, 12)), blend_op(u32at(r, 24)));
    } else sc_disable(GL_BLEND);
    uint8_t wm = b ? b->d[8 + 28] : 0xF;
    sc_color_mask(wm & 1, (wm >> 1) & 1, (wm >> 2) & 1, (wm >> 3) & 1);
    sc_blend_color(g_st.blend_factor[0], g_st.blend_factor[1], g_st.blend_factor[2], g_st.blend_factor[3]);
    // depth and stencil (default state: depth test on, less, writes on)
    DepthState* d = host<DepthState>(g_st.depth);
    bool dsv = g_st.dsv != 0;
    if (dsv && (!d || u32at(d->d, 0))) {
        sc_enable(GL_DEPTH_TEST);
        sc_depth_func(d ? compare(u32at(d->d, 8)) : GL_LESS);
        sc_depth_mask(d ? u32at(d->d, 4) != 0 : GL_TRUE);
    } else { sc_disable(GL_DEPTH_TEST); sc_depth_mask(GL_FALSE); }
    if (dsv && d && u32at(d->d, 12)) {
        sc_enable(GL_STENCIL_TEST);
        uint8_t rm = d->d[16], wmk = d->d[17];
        sc_stencil_func(GL_FRONT, compare(u32at(d->d, 32)), (GLint)g_st.stencil_ref, rm);
        sc_stencil_func(GL_BACK, compare(u32at(d->d, 48)), (GLint)g_st.stencil_ref, rm);
        sc_stencil_op(GL_FRONT, stencil_op(u32at(d->d, 20)), stencil_op(u32at(d->d, 24)), stencil_op(u32at(d->d, 28)));
        sc_stencil_op(GL_BACK, stencil_op(u32at(d->d, 36)), stencil_op(u32at(d->d, 40)), stencil_op(u32at(d->d, 44)));
        sc_stencil_mask(wmk);
    } else sc_disable(GL_STENCIL_TEST);
    // rasterizer (default: solid, cull back, clockwise front, no scissor)
    RasterState* r = host<RasterState>(g_st.raster);
    uint32_t cull = r ? u32at(r->d, 4) : 3;
    if (cull == 1) sc_disable(GL_CULL_FACE);
    else { sc_enable(GL_CULL_FACE); sc_cull_face(cull == 2 ? GL_FRONT : GL_BACK); }
    sc_front_face(r && u32at(r->d, 8) ? GL_CW : GL_CCW);
    if (r && u32at(r->d, 28)) {
        sc_enable(GL_SCISSOR_TEST);
        sc_scissor(g_st.scissor[0], g_st.scissor[1], g_st.scissor[2] - g_st.scissor[0], g_st.scissor[3] - g_st.scissor[1]);
    } else sc_disable(GL_SCISSOR_TEST);
    if (r && (u32at(r->d, 12) || u32at(r->d, 20))) {
        float slope; std::memcpy(&slope, r->d + 20, 4);
        sc_enable(GL_POLYGON_OFFSET_FILL);
        sc_polygon_offset(slope, (float)(int32_t)u32at(r->d, 12));
    } else sc_disable(GL_POLYGON_OFFSET_FILL);
    sc_viewport((GLint)g_st.vp[0], (GLint)g_st.vp[1], (GLsizei)g_st.vp[2], (GLsizei)g_st.vp[3]);
    sc_depth_range(g_st.vp[4], g_st.vp[5]);
}

// ================================================================ drawing
// GLES 3.0 has no texture buffers. Pack the SRV range into rows, keeping
// structured data as raw words and typed data in its native texel format.
static GLuint buffer_texture(SRV* v, Buffer* b, bool structured) {
    if (!b || !v || structured != (v->format == 0)) return 0;
    if (v->uploaded == b->version) return v->buffer_tex;
    Fmt f{};
    if (structured) f = {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, 4};
    else if (!format_of(v->format, f) || f.depth || f.bc || !f.bpp) return 0;
    uint32_t stride = structured ? b->stride : f.bpp;
    if (!stride || v->first >= b->size / stride) return 0;
    uint32_t available = b->size / stride - v->first;
    uint32_t n = std::min(available, v->count) * stride / f.bpp;
    if (!n) return 0;
    GLint limit;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    uint32_t w = std::min(n, (uint32_t)limit), h = 1 + (n - 1) / w;
    if (h > (uint32_t)limit) return 0;
    bool create = !v->buffer_tex;
    if (create) {
        static unsigned reports = 0;
        if (reports++ < 8) log("buffer SRV: DXGI %u, stride %u, %u texels", v->format, stride, n);
        glGenTextures(1, &v->buffer_tex);
    }
    glBindTexture(GL_TEXTURE_2D, v->buffer_tex);
    if (create) glTexStorage2D(GL_TEXTURE_2D, 1, f.internal, w, h);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    b->pull();
    auto* src = b->data.data() + v->first * stride;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, n / w, f.format, f.type, src);
    if (n % w) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, h - 1, n % w, 1, f.format, f.type, src + (n - n % w) * f.bpp);
    v->uploaded = b->version;
    return v->buffer_tex;
}

// a shader resource view (texture, or buffer as a texture) and its sampler on a texture unit
static void bind_srv_unit(int unit, int t, int dim, uint64_t srv, uint64_t sampler, const char* who) {
    glActiveTexture(GL_TEXTURE0 + unit);
    SRV* v = host<SRV>(srv);
    Texture* tx = v ? v->tex() : nullptr;
    bool buffer = dim == 1 || dim == 12;
    GLuint id = buffer ? buffer_texture(v, v ? host<Buffer>(v->res) : nullptr, dim == 12) : tx ? tx->gl : 0;
    GLenum target = dim == 5 ? GL_TEXTURE_3D : dim == 6 ? GL_TEXTURE_CUBE_MAP :
                    dim == 8 || dim == 10 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    if (tx && tx->target != target) id = 0;
    if (!id && (v || buffer)) {
        static unsigned missing = 0;
        if (missing++ < 12) log("unbound %s t%d: shader dimension %d, resource target %#x", who, t, dim, tx ? tx->target : 0);
    }
    glBindTexture(target, id);
    SamplerState* sm = host<SamplerState>(sampler);
    glBindSampler(unit, buffer || (tx && tx->f.depth) ? g_nearest_sampler :
                        tx && tx->srgb && !srgb_view(v->as) ? (sm ? sm->raw : g_default_raw) : sm ? sm->gl : g_default_sampler);
}

// Streaming (as the Direct3D 10 renderer does): the part of a dynamic buffer a draw uses goes into a small GL buffer
// of its own, filled with glBufferData (fresh storage) from a ring of names, and the draw numbers its vertices from
// the first one it uses (base-vertex draws). Writing into the game's buffer itself, which earlier draws of the frame
// still use, made the driver wait for the GPU on every draw: about 2 ms a draw in PvZ Replanted's menu.
static GLuint g_stream[2048];
static uint32_t g_stream_next = 0;
typedef void (*PFN_DrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLint);
typedef void (*PFN_DrawElementsInstancedBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLsizei, GLint);
static PFN_DrawElementsBaseVertex p_draw_bv = nullptr;
static PFN_DrawElementsInstancedBaseVertex p_draw_ibv = nullptr;
static size_t g_vshift = 0;   // set by prepare: the vertex a streamed draw's numbering starts at
static void load_base_vertex() {
    static bool done = false;
    if (done) return;
    done = true;
    p_draw_bv = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertex");
    p_draw_ibv = (PFN_DrawElementsInstancedBaseVertex)eglGetProcAddress("glDrawElementsInstancedBaseVertex");
    if (!p_draw_bv) p_draw_bv = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertexEXT");
    if (!p_draw_ibv) p_draw_ibv = (PFN_DrawElementsInstancedBaseVertex)eglGetProcAddress("glDrawElementsInstancedBaseVertexEXT");
    log("base-vertex draws: %s", p_draw_bv && p_draw_ibv ? "yes (dynamic buffers streamed)" : "no");
}
// Puts n bytes in a buffer of their own and binds it to target
static GLuint stream_upload(GLenum target, const void* p, size_t n) {
    if (!g_stream[0]) glGenBuffers(2048, g_stream);
    GLuint b = g_stream[g_stream_next++ & 2047];
    glBindBuffer(target, b);
    glBufferData(target, (GLsizeiptr)n, p, GL_STREAM_DRAW);
    return b;
}

// A VR game played on a flat screen: when both eyes are drawn side by side in one texture, nothing shows the right one,
// so what's drawn there isn't (the texture's size; 0 when it isn't so)
static uint32_t g_vr_wide = 0, g_vr_high = 0;
static bool prepare(size_t first_vertex, size_t vertex_count, int32_t base_vertex, uint32_t instances, bool can_stream = false,
                    const StreamOutShader* so = nullptr) {
    if (!so && g_vr_wide && g_st.vp[0] * 2 == (float)g_vr_wide && g_st.vp[2] * 2 == (float)g_vr_wide && g_st.vp[3] == (float)g_vr_high) return false;
    Shader* vs = host<Shader>(g_st.vs);
    Shader* ps = so ? nullptr : host<Shader>(g_st.ps);
    InputLayout* il = host<InputLayout>(g_st.layout);
    if (!vs) return false;
    if (d3d_tracing()) {
        ++g_trace_draws;
        View* s0 = host<View>(g_st.srv[1][0]);
        BlendState* bs = host<BlendState>(g_st.blend);
        DepthState* ds = host<DepthState>(g_st.depth);
        log("trace %d:   draw %zu verts x%u: vp %.0f,%.0f %.0fx%.0f, vs %llu ps %llu, ps texture 0 %s, blend %s write mask %#x, depth test %s, scissor %d,%d-%d,%d",
            g_frame_no, vertex_count, instances, g_st.vp[0], g_st.vp[1], g_st.vp[2], g_st.vp[3], (unsigned long long)vs->id,
            ps ? (unsigned long long)ps->id : 0ull, trace_tex(s0 ? s0->tex() : nullptr).c_str(), bs ? (bs->d[8] ? "on" : "off") : "default",
            bs ? bs->d[8 + 28] : 0xf, ds ? (ds->d[0] ? "on" : "off") : "default", g_st.scissor[0], g_st.scissor[1], g_st.scissor[2], g_st.scissor[3]);
        RasterState* rs = host<RasterState>(g_st.raster);
        if (ds || rs) log("trace %d:     depth func %u write %u stencil %u, cull %u", g_frame_no, ds ? ds->d[8] : 0, ds ? ds->d[4] : 0,
                          ds ? ds->d[12] : 0, rs ? rs->d[4] : 0);
    }
    Program* pr = program_for(vs, ps, bgra_mask(vs, il), so);
    if (!pr->ok) {
        static int n = 0;
        if (n++ < 5) log("draw skipped: shader program not usable");
        return false;
    }
    // drawing moved to another context (another thread): the state cache describes the old one
    static EGLContext last_ctx = EGL_NO_CONTEXT;
    if (EGLContext cx = eglGetCurrentContext(); cx != last_ctx) { last_ctx = cx; kgl_sc::forget(); }
    glUseProgram(pr->gl);
    g_cur_prog = pr;
    if (!g_frame_no) gl_check("program setup or earlier commands");
    if (!so) { PERF(PK_TARGETS); bind_targets(); apply_state(); }
    if (!g_frame_no) gl_check("targets and fixed state");
    // constant buffers
    std::optional<PerfScope> part;
    part.emplace(PK_CB);
    for (int s = 0; s < 2; ++s)
        for (int k = 0; k < 16; ++k) {
            if (pr->cb_loc[s][k] < 0) continue;
            Buffer* b = host<Buffer>(g_st.cb[s][k]);
            GLuint ubo = pr->ubo[s][k];
            if (!b && !ubo) continue;
            uint32_t first = g_st.cb_first[s][k] * 16;
            uint64_t version = b ? b->version : 0;
            if (ubo) glBindBufferBase(GL_UNIFORM_BUFFER, pr->cb_loc[s][k], ubo);
            if (pr->cb_buf[s][k] == g_st.cb[s][k] && pr->cb_version[s][k] == version &&
                pr->cb_offset[s][k] == first) continue;
            uint32_t count = pr->cb_size[s][k];
            uint32_t n = b && first < b->size ? std::min(count, (b->size - first) / 16) : 0;
            const uint8_t* data = n ? b->data.data() + first : nullptr;
            if (ubo) {
                // glBindBufferBase also binds the generic target. Pad short or unbound buffers.
                if (n == count) glBufferData(GL_UNIFORM_BUFFER, count * 16, data, GL_DYNAMIC_DRAW);
                else {
                    std::vector<uint8_t> padded(count * 16);
                    if (n) std::memcpy(padded.data(), data, n * 16);
                    glBufferData(GL_UNIFORM_BUFFER, count * 16, padded.data(), GL_DYNAMIC_DRAW);
                }
            } else if (n) glUniform4fv(pr->cb_loc[s][k], (GLsizei)n, (const float*)data);
            pr->cb_buf[s][k] = g_st.cb[s][k];
            pr->cb_version[s][k] = version;
            pr->cb_offset[s][k] = first;
        }
    part.reset();
    // textures
    part.emplace(PK_TEXBIND);
    for (int s = 0; s < 2; ++s)
        for (auto& [t, smp, dim, unit] : pr->tex[s])
            bind_srv_unit(unit, t, dim, unsigned(t) < 128 ? g_st.srv[s][t] : 0, unsigned(smp) < 16 ? g_st.sampler[s][smp] : 0,
                          s == ST_VS ? "VS" : "PS");
    glActiveTexture(GL_TEXTURE0);
    part.reset();
    if (!g_frame_no) gl_check("constants and textures");
    // vertex attributes
    PERF(PK_VB);
    auto& state = g_vertex_states[eglGetCurrentContext()];
    if (!state.vao) {
        glGenVertexArrays(1, &state.vao);
        log("draw VAO %u, %s context", state.vao, t_is_main_gl ? "window" : "shared");
    }
    glBindVertexArray(state.vao);
    if (!g_frame_no) gl_check("binding draw VAO");
    uint32_t& enabled = state.enabled;
    uint32_t now = 0;
    // stream when a per-vertex input comes from a dynamic buffer; the draw then numbers vertices from first_vertex
    bool streaming = false;
    if (il && can_stream && vertex_count != ~(size_t)0)
        for (auto& e : il->elems) {
            Buffer* b = e.slot < 16 ? host<Buffer>(g_st.vb[e.slot]) : nullptr;
            if (b && b->usage == 2 && !e.instance && g_st.vb_stride[e.slot] && input_reg(vs, e) >= 0) streaming = true;
        }
    g_vshift = streaming ? first_vertex : 0;
    if (pr->vid_loc >= 0) glUniform1i(pr->vid_loc, (GLint)g_vshift);
    GLuint streamed[16] = {};   // a slot's streamed buffer, shared by its inputs
    if (il)
        for (auto& e : il->elems) {
            int r = input_reg(vs, e);
            if (r < 0 || e.slot >= 16) continue;
            Buffer* b = host<Buffer>(g_st.vb[e.slot]);
            if (!b) continue;
            GLint n; GLenum type; GLboolean norm; bool bgra;
            if (!vertex_format(e.format, n, type, norm, bgra)) { log("vertex format %u isn't supported", e.format); continue; }
            size_t stride = g_st.vb_stride[e.slot];
            size_t base = g_st.vb_offset[e.slot] + (e.instance ? 0 : (int64_t)base_vertex * (int64_t)stride);
            size_t ptr = base + e.offset;
            if (streaming && stride && !e.instance && b->usage == 2) {
                size_t lo = base + first_vertex * stride, hi = std::min<size_t>(base + (first_vertex + vertex_count) * stride, b->size);
                if (lo >= hi) continue;
                if (!streamed[e.slot]) streamed[e.slot] = stream_upload(GL_ARRAY_BUFFER, b->data.data() + lo, hi - lo);
                glBindBuffer(GL_ARRAY_BUFFER, streamed[e.slot]);
                ptr = e.offset;   // vertex first_vertex is at the start
            } else {
                if (!stride) b->ensure(base + e.offset, base + e.offset + 16);
                else if (e.instance) b->ensure(g_st.vb_offset[e.slot], g_st.vb_offset[e.slot] + stride * instances);
                else if (vertex_count == ~(size_t)0) b->ensure(0, b->size);
                else b->ensure(base + first_vertex * stride, base + (first_vertex + vertex_count) * stride);
                glBindBuffer(GL_ARRAY_BUFFER, b->gl);
                if (streaming && stride && !e.instance) ptr += first_vertex * stride;   // numbered from first_vertex too
            }
            // integer formats (UINT/SINT) reach the shader as integers, as in Direct3D; the rest as floats
            bool integer = !norm && type != GL_FLOAT && type != GL_HALF_FLOAT;
            if (integer) glVertexAttribIPointer((GLuint)r, n, type, (GLsizei)stride, (const void*)(uintptr_t)ptr);
            else glVertexAttribPointer((GLuint)r, n, type, norm, (GLsizei)stride, (const void*)(uintptr_t)ptr);
            // D3D stride zero repeats one element. GLES stride zero would advance through packed data.
            glVertexAttribDivisor((GLuint)r, !stride ? 0x7fffffffu : e.instance ? std::max(1u, e.step) : 0);
            now |= 1u << r;
        }
    for (int r = 0; r < 16; ++r) {
        if ((now >> r & 1) && !(enabled >> r & 1)) glEnableVertexAttribArray(r);
        if (!(now >> r & 1) && (enabled >> r & 1)) glDisableVertexAttribArray(r);
    }
    if (!g_frame_no) gl_check("vertex attributes");
    enabled = now;
    return true;
}
static GLenum topology() {
    switch (g_st.topology) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 5: return GL_TRIANGLE_STRIP; default: return GL_TRIANGLES; }
}
static void track_draw(uint32_t first, uint32_t count, const uint8_t* indices = nullptr, size_t isz = 0, int32_t ibase = 0,
                       std::vector<uint32_t>* skip = nullptr);
// Draws [first, first + count) except the quads starting at the positions in [skip] (ascending), as runs of what's left.
template <typename F> static void draw_runs(uint32_t first, uint32_t count, const std::vector<uint32_t>& skip, F draw) {
    if (skip.empty()) { draw(first, count); return; }
    uint32_t per = g_st.topology == 5 ? count : 6, cur = first;
    for (uint32_t q : skip) { if (q > cur) draw(cur, q - cur); cur = q + per; }
    if (cur < first + count) draw(cur, first + count - cur);
}
// With a geometry shader bound and a volume (or array) texture as the target: instance k goes to slice k, one draw
// each, the pixel shader told which slice it is. Returns false if this isn't such a draw.
template <typename F> static bool draw_slices(uint32_t instances, F draw_one) {
    if (!g_gs_on) return false;
    RTV* r = host<RTV>(g_st.rtv[0]);
    Texture* t = r ? r->tex() : nullptr;
    if (!t || (t->target != GL_TEXTURE_3D && t->target != GL_TEXTURE_2D_ARRAY)) return false;
    uint32_t n = std::min(instances, t->array > r->layer ? t->array - r->layer : 0u);
    static int reports = 0;
    if (reports++ < 4) log("geometry shader: drawing %u instances into %u slices of a %ux%ux%u target, one at a time",
                           instances, n, t->w, t->h, t->array);
    for (uint32_t k = 0; k < n; ++k) {
        g_layer_add = k;
        bind_targets();
        if (g_cur_prog && g_cur_prog->layer_loc >= 0) glUniform1i(g_cur_prog->layer_loc, (GLint)k);
        draw_one();
    }
    g_layer_add = 0;
    if (g_cur_prog && g_cur_prog->layer_loc >= 0) glUniform1i(g_cur_prog->layer_loc, 0);
    bind_targets();
    ++g_draws;
    gl_check("geometry shader slices");
    return true;
}

static void draw_indexed(uint32_t count, uint32_t start, int32_t base, uint32_t instances) {
    ensure_gl(true);
    Buffer* ib = host<Buffer>(g_st.ib);
    if (!ib) return;
    size_t isz = g_st.ib_format == 42 ? 4 : 2;
    size_t off = g_st.ib_offset + (size_t)start * isz;
    if (off + count * isz > ib->size) return;
    // the vertex range the indices touch, so only that part of the vertex buffers is uploaded
    uint32_t lo = ~0u, hi = 0;
    ib->pull();
    const uint8_t* ix = ib->data.data() + off;
    for (uint32_t k = 0; k < count; ++k) {
        uint32_t v = isz == 4 ? ((const uint32_t*)ix)[k] : ((const uint16_t*)ix)[k];
        lo = std::min(lo, v); hi = std::max(hi, v);
    }
    if (!count) return;
    load_base_vertex();
    if (!prepare(lo, hi - lo + 1, base, instances, p_draw_bv && p_draw_ibv)) return;
    static std::vector<uint32_t> skip;
    skip.clear();
    if (instances <= 1) track_draw(0, count, ix, isz, base, &skip);
    size_t ioff = off;
    {
        PERF(PK_VB);
        if (ib->usage == 2) { stream_upload(GL_ELEMENT_ARRAY_BUFFER, ix, count * isz); ioff = 0; }   // bound by the upload
        else { ib->ensure(off, off + count * isz); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib->gl); }
    }
    if (!g_frame_no) gl_check("vertex and index setup");
    GLenum t = isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    const GLint shift = -(GLint)g_vshift;   // streamed vertices start at vertex lo
    auto elements = [&](size_t at, uint32_t k, uint32_t inst) {
        if (shift) {
            if (inst > 1) p_draw_ibv(topology(), (GLsizei)k, t, (const void*)at, (GLsizei)inst, shift);
            else p_draw_bv(topology(), (GLsizei)k, t, (const void*)at, shift);
        } else if (inst > 1) glDrawElementsInstanced(topology(), (GLsizei)k, t, (const void*)at, (GLsizei)inst);
        else glDrawElements(topology(), (GLsizei)k, t, (const void*)at);
    };
    if (draw_slices(instances, [&] { elements(ioff, count, 1); })) return;
    if (instances > 1) elements(ioff, count, instances);
    else draw_runs(0, count, skip, [&](uint32_t a, uint32_t k) { elements(ioff + a * isz, k, 1); });
    ++g_draws;
    gl_check("DrawIndexed");
}

// ================================================================ ID3D11DeviceContext
// ================================================================ what's on screen (GameMaker touch)
// For every sprite drawn, which sprite it is (recognised by its rectangle on its texture page, from data.win) and where
// it landed; for a render target drawn into another (the game's screen scaled up onto the back buffer), where it went.
// At Present the frame's list becomes the one taps are tested against.
struct DrawnSprite { int sprite = -1; uint16_t frame = 0; bool flipped = false; float x0, y0, x1, y1; };
struct DrawnTarget { uint64_t src = 0; float x0, y0, x1, y1, u0, v0, u1, v1; };   // a render target drawn as a quad
struct DrawnText { float x0, y0, x1, y1; uint32_t color; int glyphs; uint32_t draw; };   // a line of text
struct DrawnItem { bool target = false, text = false; DrawnSprite s; DrawnTarget t; DrawnText x; };
struct FrameItems { std::map<uint64_t, std::vector<DrawnItem>> by_target; uint64_t backbuffer = 0; int bb_w = 0, bb_h = 0;
                    float dx = 0, dy = 0, dw = 1, dh = 1;
                    // touch mode: button prompts left out of this frame (target, where), and the target showing the
                    // controls screen (0 if none)
                    std::vector<std::pair<uint64_t, DrawnSprite>> prompts; uint64_t controls_target = 0; };
static FrameItems g_building, g_shown;
static std::mutex g_shown_mu;
static std::vector<std::string> g_sprite_names;
static std::unordered_map<uint64_t, std::pair<int, uint16_t>> g_frame_key;   // page size + rectangle -> (sprite, frame)
static std::vector<std::pair<uint32_t, uint32_t>> g_page_sizes;                   // the distinct page sizes (their index is in the key)
static bool g_track = false;
static uint32_t g_draw_serial = 0;
static std::vector<char> g_is_font;   // per sprite id: a font's glyphs

// ---------------------------------------------------------------- touch prompts and the controls screen
// While the player uses touch (the app says which: gm_touch_mode), a game's controller button prompts (sprites its
// config names) are left out of the frame with the letter drawn on them, and a finger is drawn in their place; on its
// controls screen (recognised by a sprite) a panel listing the touch controls covers the controller diagram.
static std::atomic<bool> g_touch_mode{false};
static std::mutex g_touch_ui_mu;
static std::vector<std::string> g_prompt_names;
static std::string g_controls_name;
static std::vector<std::pair<std::string, std::string>> g_panel_lines;
static std::vector<char> g_sprite_role;            // per sprite id: 1 a button prompt, 2 the controls screen
static std::atomic<bool> g_roles_dirty{true};
void gm_touch_ui(const std::vector<std::string>& prompts, const std::string& controls_sprite,
                 const std::vector<std::pair<std::string, std::string>>& lines) {
    std::lock_guard<std::mutex> lk(g_touch_ui_mu);
    g_prompt_names = prompts;
    g_controls_name = controls_sprite;
    g_panel_lines = lines;
    g_roles_dirty = true;
}
void gm_touch_mode(bool on) { g_touch_mode = on; }
static void update_roles() {
    if (!g_roles_dirty.exchange(false)) return;
    std::lock_guard<std::mutex> lk(g_touch_ui_mu);
    g_sprite_role.assign(g_sprite_names.size(), 0);
    for (size_t k = 0; k < g_sprite_names.size(); ++k) {
        for (auto& n : g_prompt_names) if (g_sprite_names[k] == n) g_sprite_role[k] = 1;
        if (!g_controls_name.empty() && g_sprite_names[k] == g_controls_name) g_sprite_role[k] = 2;
    }
}

// a frame's key: its rectangle (12 bits each, as pages are at most 4096 pixels) and its page size's index; ~0 if it can't
// be one (a size never seen, or out of range)
static uint64_t frame_key(uint32_t pw, uint32_t ph, int x, int y, int w, int h, bool add = false) {
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x > 4095 || y > 4095 || w > 4095 || h > 4095) return ~0ull;
    size_t k = 0;
    while (k < g_page_sizes.size() && g_page_sizes[k] != std::make_pair(pw, ph)) ++k;
    if (k == g_page_sizes.size()) {
        if (!add || k >= 1024) return ~0ull;
        g_page_sizes.push_back({pw, ph});
    }
    return (uint64_t)x | (uint64_t)y << 12 | (uint64_t)w << 24 | (uint64_t)h << 36 | (uint64_t)k << 48;
}
void gm_touch_load(const std::vector<kiln::gm::SpriteFrame>& frames) {
    std::unordered_map<std::string, int> ids;
    for (const auto& f : frames) {
        auto it = ids.find(f.sprite);
        int id = it != ids.end() ? it->second : (int)g_sprite_names.size();
        if (it == ids.end()) { ids[f.sprite] = id; g_sprite_names.push_back(f.sprite); g_is_font.push_back(f.sprite.rfind("font:", 0) == 0); }
        // letters are drawn with a one-pixel border around the glyph
        bool font = f.sprite.rfind("font:", 0) == 0;
        uint64_t k = font ? frame_key(f.page_w, f.page_h, f.x - 1, f.y - 1, f.w + 2, f.h + 2, true) : frame_key(f.page_w, f.page_h, f.x, f.y, f.w, f.h, true);
        if (k == ~0ull) continue;
        auto e = g_frame_key.find(k);
        if (e == g_frame_key.end()) g_frame_key[k] = {id, f.frame};
        else if (e->second.first != id) e->second.first = -2;   // shared by two sprites: not recognisable
    }
    g_track = !g_frame_key.empty();
    g_roles_dirty = true;
    log("touch: %zu sprites, %zu frames recognisable", g_sprite_names.size(), g_frame_key.size());
}

// called for list-of-triangles draws: finds GameMaker's sprite vertex layout and records each quad (with an index buffer,
// vertex k of the draw is indices[k] + base)
static void track_draw(uint32_t first, uint32_t count, const uint8_t* indices, size_t isz, int32_t ibase, std::vector<uint32_t>* skip) {
    // quads: six vertices each in a triangle list, or one four-vertex strip (how a screen gets scaled onto another)
    bool strip = g_st.topology == 5 && count == 4;
    if (!g_track || (!strip && (g_st.topology != 4 || count < 6))) return;
    const uint32_t per = strip ? 4 : 6;
    InputLayout* il = host<InputLayout>(g_st.layout);
    Buffer* vb = host<Buffer>(g_st.vb[0]);
    Buffer* cb = host<Buffer>(g_st.cb[ST_VS][0]);
    RTV* rtv = host<RTV>(g_st.rtv[0]);
    SRV* srv = host<SRV>(g_st.srv[ST_PS][0]);
    if (!il || !vb || !cb || cb->size < 192 || !rtv || !rtv->tex() || !srv || !srv->tex()) return;
    int pos = -1, uv = -1, col = -1;
    ++g_draw_serial;
    for (auto& e : il->elems) {
        if (e.slot != 0) continue;
        if (e.name == "COLOR" && e.index == 0 && e.format == 28) col = (int)e.offset;
        if (e.name == "POSITION" && e.index == 0 && (e.format == 6 || e.format == 16)) pos = (int)e.offset;
        if (e.name == "TEXCOORD" && e.index == 0 && e.format == 16) uv = (int)e.offset;
    }
    if (pos < 0 || uv < 0) return;
    uint32_t stride = g_st.vb_stride[0];
    size_t base = g_st.vb_offset[0];
    auto vertex = [&](uint32_t k) -> const uint8_t* {
        size_t v = indices ? (size_t)((isz == 4 ? ((const uint32_t*)indices)[k] : ((const uint16_t*)indices)[k]) + ibase) : k;
        size_t off = base + v * stride;
        return off + stride <= vb->size ? vb->data.data() + off : nullptr;
    };
    const float* m = (const float*)(cb->data.data() + 8 * 16);   // the world-view-projection matrix (rows)
    Texture* tex = srv->tex();
    Texture* rt = rtv->tex();
    auto& list = g_building.by_target[rt->serial];
    update_roles();
    const bool touch = g_touch_mode.load(std::memory_order_relaxed) && skip;
    for (uint32_t q = first; q + per <= first + count; q += per) {
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
        float ux_at_minx = 0, ux_at_maxx = 0;
        uint32_t color = 0xFFFFFFFF;
        for (uint32_t k = 0; k < per; ++k) {
            const uint8_t* v = vertex(q + k);
            if (!v) return;
            float p[2], t[2];
            std::memcpy(p, v + pos, 8);
            std::memcpy(t, v + uv, 8);
            if (col >= 0 && k == 0) std::memcpy(&color, v + col, 4);
            float cx = p[0] * m[0] + p[1] * m[4] + m[12], cy = p[0] * m[1] + p[1] * m[5] + m[13], cw = p[0] * m[3] + p[1] * m[7] + m[15];
            if (cw == 0) cw = 1;
            float sx = g_st.vp[0] + (cx / cw + 1) * 0.5f * g_st.vp[2], sy = g_st.vp[1] + (1 - cy / cw) * 0.5f * g_st.vp[3];
            if (sx < x0) { x0 = sx; ux_at_minx = t[0]; }
            if (sx > x1) { x1 = sx; ux_at_maxx = t[0]; }
            y0 = std::min(y0, sy); y1 = std::max(y1, sy);
            u0 = std::min(u0, t[0]); v0 = std::min(v0, t[1]); u1 = std::max(u1, t[0]); v1 = std::max(v1, t[1]);
        }
        DrawnItem it;
        if (tex->bind & 0x20) {   // a render target drawn into this one
            it.target = true;
            it.t = {tex->serial, x0, y0, x1, y1, u0, v0, u1, v1};
            list.push_back(it);
            continue;
        }
        int px = (int)std::lround(u0 * tex->w), py = (int)std::lround(v0 * tex->h);
        int pw = (int)std::lround((u1 - u0) * tex->w), ph = (int)std::lround((v1 - v0) * tex->h);
        if (tex->page_size == -2) {
            tex->page_size = -1;
            for (size_t k = 0; k < g_page_sizes.size(); ++k) if (g_page_sizes[k] == std::make_pair(tex->w, tex->h)) tex->page_size = (int)k;
        }
        if (tex->page_size < 0 || px < 0 || py < 0 || pw <= 0 || ph <= 0 || px > 4095 || py > 4095 || pw > 4095 || ph > 4095) continue;
        auto f = g_frame_key.find((uint64_t)px | (uint64_t)py << 12 | (uint64_t)pw << 24 | (uint64_t)ph << 36 | (uint64_t)tex->page_size << 48);
        if (f == g_frame_key.end() || f->second.first < 0) continue;
        if (g_is_font[f->second.first]) {
            // touch mode: a letter on a button prompt goes with it
            if (touch) {
                float gx = (x0 + x1) / 2, gy = (y0 + y1) / 2;
                bool on_prompt = false;
                for (auto& [t, b] : g_building.prompts)
                    if (t == rt->serial && gx >= b.x0 && gx <= b.x1 && gy >= b.y0 && gy <= b.y1) { on_prompt = true; break; }
                if (on_prompt) { skip->push_back(q); continue; }
            }
            // a letter: joins the line being drawn if it's next to it, in the same colour
            if (!list.empty() && list.back().text) {
                DrawnText& l = list.back().x;
                float h = l.y1 - l.y0;
                if (l.draw == g_draw_serial && l.color == color && std::fabs(y0 - l.y0) <= h * 0.6f && x0 >= l.x0 && x0 <= l.x1 + h) {
                    l.x1 = std::max(l.x1, x1); l.y0 = std::min(l.y0, y0); l.y1 = std::max(l.y1, y1); ++l.glyphs;
                    continue;
                }
            }
            it.text = true;
            it.x = {x0, y0, x1, y1, color, 1, g_draw_serial};
            list.push_back(it);
            continue;
        }
        it.s = {f->second.first, f->second.second, ux_at_minx > ux_at_maxx, x0, y0, x1, y1};
        list.push_back(it);   // (a hidden prompt is still recorded: tapping where it was confirms)
        int role = (size_t)f->second.first < g_sprite_role.size() ? g_sprite_role[f->second.first] : 0;
        if (role == 2) g_building.controls_target = rt->serial;
        if (role == 1 && touch) {
            g_building.prompts.push_back({rt->serial, it.s});
            skip->push_back(q);
        }
    }
}

// everything at a point of a render target (following render targets drawn into it), topmost first: the item, the
// target it's in and the point in that target's pixels
struct Hit { const DrawnItem* item; uint64_t target; float x, y; };
static void hits_in(const FrameItems& fr, uint64_t target, float x, float y, int depth, std::vector<Hit>& out) {
    auto it = fr.by_target.find(target);
    if (it == fr.by_target.end() || depth > 4) return;
    for (auto i = it->second.rbegin(); i != it->second.rend(); ++i) {
        if (i->target) {
            const DrawnTarget& t = i->t;
            if (x < t.x0 || x >= t.x1 || y < t.y0 || y >= t.y1) continue;
            if (fr.by_target.find(t.src) == fr.by_target.end()) continue;
            auto sz = g_target_size.find(t.src);
            if (sz == g_target_size.end()) continue;
            // the point in the source target: its texture coordinates times its size
            float fu = t.u0 + (x - t.x0) / (t.x1 - t.x0) * (t.u1 - t.u0), fv = t.v0 + (y - t.y0) / (t.y1 - t.y0) * (t.v1 - t.v0);
            hits_in(fr, t.src, fu * sz->second.first, fv * sz->second.second, depth + 1, out);
            // a target drawn more than once (a shaking screen draws it at small offsets): the first is enough
            return;
        }
        float x0 = i->text ? i->x.x0 : i->s.x0, y0 = i->text ? i->x.y0 : i->s.y0, x1 = i->text ? i->x.x1 : i->s.x1, y1 = i->text ? i->x.y1 : i->s.y1;
        // text is easier to hit with a little room around it
        float pad = i->text ? (y1 - y0) * 0.25f : 0;
        if (x >= x0 - pad && x < x1 + pad && y >= y0 - pad && y < y1 + pad) out.push_back({&*i, target, x, y});
    }
}
static std::vector<Hit> hits_at(const FrameItems& fr, float x, float y) {
    std::vector<Hit> out;
    if (!fr.backbuffer || fr.dw <= 0 || fr.dh <= 0) return out;
    // screen -> back buffer (Present letterboxes it)
    hits_in(fr, fr.backbuffer, (x - fr.dx) / fr.dw * fr.bb_w, (y - fr.dy) / fr.dh * fr.bb_h, 0, out);
    return out;
}

// What's under a touch at (x, y) in screen pixels: every recognised sprite there, topmost first (text lines as "text").
std::vector<GmTouchHit> gm_touch_hits(float x, float y) {
    std::lock_guard<std::mutex> lk(g_shown_mu);
    std::vector<GmTouchHit> out;
    for (auto& h : hits_at(g_shown, x, y))
        out.push_back(h.item->text ? GmTouchHit{"text", h.item->x.glyphs, false} : GmTouchHit{g_sprite_names[h.item->s.sprite], h.item->s.frame, h.item->s.flipped});
    return out;
}

// ---------------------------------------------------------------- what a tap does
// Decided from what's drawn, not from a list of the game's screens: an arrow presses its direction; the option between
// arrows, or a button prompt, confirms; a line of a text menu that has a pointer moves the pointer there and confirms;
// other text, or empty space on a screen with nothing to choose, confirms (dialogue goes on). Empty space where there are
// choices does nothing, so a stray tap can't pick something. Returns the presses: L R U D for directions, A to confirm.
static bool name_has(int sprite, const char* part) { return g_sprite_names[sprite].find(part) != std::string::npos; }
static bool is_arrow(const DrawnItem& i) { return !i.target && !i.text && name_has(i.s.sprite, "arrow"); }
static bool is_pointer(const DrawnItem& i) { return !i.target && !i.text && (name_has(i.s.sprite, "pointer") || name_has(i.s.sprite, "cursor")); }
static bool is_button(const DrawnItem& i) { return !i.target && !i.text && name_has(i.s.sprite, "button"); }
static float cx(const DrawnSprite& s) { return (s.x0 + s.x1) / 2; }
static float cy(const DrawnSprite& s) { return (s.y0 + s.y1) / 2; }
static bool same_row(float a0, float a1, float b0, float b1) { return std::min(a1, b1) - std::max(a0, b0) > 0; }

// the option an arrow belongs to: the nearest sprite beside it on its row that isn't an arrow, a pointer, a button or
// part of the background
static bool is_background(int sprite) {
    const std::string& n = g_sprite_names[sprite];
    return n.rfind("bck", 0) == 0 || n.find("background") != std::string::npos;
}
static const DrawnSprite* option_of(const std::vector<DrawnItem>& items, const DrawnSprite& arrow) {
    const DrawnSprite* best = nullptr;
    float bd = 1e9f;
    for (auto& i : items) {
        if (i.target || i.text || is_arrow(i) || is_pointer(i) || is_button(i) || is_background(i.s.sprite)) continue;
        const DrawnSprite& o = i.s;
        float w = o.x1 - o.x0, h = o.y1 - o.y0;
        if (w > 200 || h > 150 || !same_row(arrow.y0, arrow.y1, o.y0, o.y1)) continue;
        if (o.x0 < arrow.x1 && o.x1 > arrow.x0) continue;   // beside it, not under or around it
        float d = std::fabs(cx(o) - cx(arrow));
        if (d < bd && d < 120) { bd = d; best = &o; }
    }
    return best;
}

std::string gm_touch_tap(float x, float y) {
    std::lock_guard<std::mutex> lk(g_shown_mu);
    auto hits = hits_at(g_shown, x, y);
    // the screen the game draws its things on: the layer of the topmost hit, or the deepest one
    uint64_t layer = 0;
    for (auto& h : hits) { layer = h.target; break; }
    if (!layer) return "";
    const std::vector<DrawnItem>& items = g_shown.by_target.at(layer);
    bool choices = false;
    const DrawnSprite* pointer = nullptr;
    for (auto& i : items) {
        if (is_arrow(i)) choices = true;
        if (is_pointer(i)) { choices = true; pointer = &i.s; }
    }
    // a button prompt (with its letter drawn on top) always confirms
    for (auto& h : hits)
        if (h.target == layer && is_button(*h.item)) return "A";
    // between two lines of text: the nearer one
    const DrawnItem* nearest_text = nullptr;
    float nd = 1e9f;
    for (auto& h : hits) {
        if (h.target != layer || !h.item->text) continue;
        float d = std::fabs(h.y - (h.item->x.y0 + h.item->x.y1) / 2);
        if (d < nd) { nd = d; nearest_text = h.item; }
    }
    for (auto& h : hits) {
        if (h.target != layer) continue;
        if (h.item->text && h.item != nearest_text) continue;
        const DrawnItem& i = *h.item;
        if (is_arrow(i)) {
            const DrawnSprite* o = option_of(items, i.s);
            if (o) return cx(i.s) < cx(*o) ? "L" : "R";
            return i.s.frame % 2 ? "L" : "R";
        }
        if (is_button(i)) return "A";
        if (i.text) {
            if (!pointer) return "A";
            // a text menu: its lines are those in the pointer's column (centred or left-aligned like the pointed one)
            const DrawnText* sel = nullptr;
            for (auto& j : items)
                if (j.text && same_row(j.x.y0, j.x.y1, pointer->y0, pointer->y1) && j.x.x0 >= pointer->x0) { sel = &j.x; break; }
            if (!sel) return "A";
            std::vector<const DrawnText*> lines;
            float sc = (sel->x0 + sel->x1) / 2;
            for (auto& j : items) {
                if (!j.text) continue;
                float c = (j.x.x0 + j.x.x1) / 2;
                if (std::fabs(c - sc) < 12 || std::fabs(j.x.x0 - sel->x0) < 3) lines.push_back(&j.x);
            }
            // titles are drawn in a colour no other line has
            std::map<uint32_t, int> colours;
            for (auto* l : lines) colours[l->color]++;
            std::vector<const DrawnText*> menu;
            for (auto* l : lines) if (l == sel || l->color == sel->color || colours[l->color] > 1) menu.push_back(l);
            std::sort(menu.begin(), menu.end(), [](const DrawnText* a, const DrawnText* b) { return a->y0 < b->y0; });
            int from = -1, to = -1;
            for (size_t k = 0; k < menu.size(); ++k) {
                if (menu[k] == sel) from = (int)k;
                if (menu[k] == &i.x) to = (int)k;
            }
            if (from < 0 || to < 0) return "";
            std::string keys(std::abs(to - from), to > from ? 'D' : 'U');
            return keys + "A";
        }
        if (!choices) return "A";
        // the option between arrows (by sprite and place: games may draw the same option more than once)
        for (auto& a : items) {
            if (!is_arrow(a)) continue;
            const DrawnSprite* o = option_of(items, a.s);
            if (o && o->sprite == i.s.sprite && std::fabs(cx(*o) - cx(i.s)) < 2 && std::fabs(cy(*o) - cy(i.s)) < 2) return "A";
        }
    }
    return choices ? "" : "A";
}

// KILN_TOUCH_DUMP=<frame>: logs what's recognised on screen at that frame (in back buffer pixels)
static void dump_shown(int frame) {
    std::lock_guard<std::mutex> lk(g_shown_mu);
    log("touch dump, frame %d: back buffer %llu %dx%d", frame, (unsigned long long)g_shown.backbuffer, g_shown.bb_w, g_shown.bb_h);
    for (auto& [t, items] : g_shown.by_target) {
        for (auto& i : items) {
            if (i.target) log("  target %llu: target %llu drawn at %.0f,%.0f-%.0f,%.0f", (unsigned long long)t, (unsigned long long)i.t.src, i.t.x0, i.t.y0, i.t.x1, i.t.y1);
            else if (i.text) log("  target %llu: text (%d letters, colour %08x) at %.0f,%.0f-%.0f,%.0f", (unsigned long long)t, i.x.glyphs, i.x.color, i.x.x0, i.x.y0, i.x.x1, i.x.y1);
            else log("  target %llu: %s[%u]%s at %.0f,%.0f-%.0f,%.0f", (unsigned long long)t, g_sprite_names[i.s.sprite].c_str(), i.s.frame,
                     i.s.flipped ? " mirrored" : "", i.s.x0, i.s.y0, i.s.x1, i.s.y1);
        }
    }
}

// Points drawn with stream output on: nothing on screen, the vertex shader's results go into a buffer. True if it was
// such a draw. (One buffer, each output whole and in order: what Unity's skinning and its like declare.)
static bool stream_out(uint32_t first, uint32_t count) {
    StreamOutShader* so = g_st.so[0] ? host<StreamOutShader>(g_st.gs) : nullptr;
    if (!so) return false;
    Buffer* out = host<Buffer>(g_st.so[0]);
    Shader* vs = host<Shader>(g_st.vs);
    if (!out || !vs || !count) return true;
    static int reports = 0;
    uint32_t sum = 0;
    bool plain = !so->outs.empty() && g_st.topology == 1;
    for (auto& o : so->outs) {
        const DxbcSigElem* e = nullptr;
        for (auto& [m, d] : vs->vs)
            for (auto& x : d.outputs)
                if (x.index == o.index && strcasecmp(x.name.c_str(), o.name.c_str()) == 0) e = &x;
        if (!e || e->sysval || o.slot || o.start || (int)o.count != __builtin_popcount(e->mask)) plain = false;
        sum += o.count * 4;
    }
    const uint32_t at = g_st.so_offset[0];
    if (!plain || sum != so->stride[0] || at >= out->size) {
        if (reports++ < 6) log("stream output not done: %zu outputs, %u of %u bytes, topology %u", so->outs.size(), sum, so->stride[0], g_st.topology);
        return true;
    }
    count = std::min(count, (out->size - at) / sum);
    out->on_gpu();
    if (!count || !prepare(first, count, 0, 1, true, so)) return true;
    if (reports++ < 2) log("stream output: %u points into %u bytes", count, out->size);
    glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, out->gl, at, (GLsizeiptr)count * sum);
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, (GLint)(first - g_vshift), (GLsizei)count);
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
    out->gpu_wrote();
    g_st.so_offset[0] = at + count * sum;   // the next draw carries on from there
    gl_check("stream output");
    return true;
}
FN(Ctx_SOSetTargets) {
    for (uint32_t k = 0; k < 4; ++k) {
        g_st.so[k] = k < A32(1) && A(2) ? m64(A(2) + 8 * k) : 0;
        const uint32_t at = k < A32(1) && A(3) ? m32(A(3) + 4 * k) : 0;
        if (at != ~0u) g_st.so_offset[k] = at;
    }
}
FN(Ctx_Draw) { PERF(PK_DRAW);
    ensure_gl(true);
    uint32_t n = (uint32_t)A(1), s = (uint32_t)A(2);
    if (g_st.gs && stream_out(s, n)) return;
    if (n && prepare(s, n, 0, 1, true)) {
        static std::vector<uint32_t> skip;
        skip.clear();
        track_draw(s, n, nullptr, 0, 0, &skip);
        // streamed vertices start at the first one drawn
        draw_runs(s, n, skip, [](uint32_t a, uint32_t k) { glDrawArrays(topology(), (GLint)(a - g_vshift), (GLsizei)k); });
        ++g_draws;
        gl_check("Draw");
    }
}
FN(Ctx_DrawIndexed) { PERF(PK_DRAW); draw_indexed((uint32_t)A(1), (uint32_t)A(2), (int32_t)A(3), 1); }
FN(Ctx_DrawInstanced) { PERF(PK_DRAW);
    ensure_gl(true);
    uint32_t n = (uint32_t)A(1), inst = (uint32_t)A(2), s = (uint32_t)A(3);
    if (n && inst && prepare(s, n, 0, inst, true)) {
        GLint first = (GLint)(s - g_vshift);   // streamed vertices start at the first one drawn
        if (draw_slices(inst, [&] { glDrawArrays(topology(), first, (GLsizei)n); })) return;
        glDrawArraysInstanced(topology(), first, (GLsizei)n, (GLsizei)inst);
    }
}
FN(Ctx_GSSetShader) {
    g_st.gs = A(1);
    g_gs_on = A(1) != 0 && !host<StreamOutShader>(A(1));
}
// ================================================================ compute shaders (GLES 3.1)
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_ALL_BARRIER_BITS 0xFFFFFFFF
#endif
#ifndef GL_READ_ONLY
#define GL_READ_ONLY 0x88B8
#define GL_WRITE_ONLY 0x88B9
#define GL_READ_WRITE 0x88BA
#endif
struct Gl31 {
    bool ok = false;
    void (*DispatchCompute)(GLuint, GLuint, GLuint) = nullptr;
    void (*BindImageTexture)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum) = nullptr;
    void (*MemoryBarrier)(GLbitfield) = nullptr;
};
static const Gl31& gl31() {
    static Gl31 f = [] {
        Gl31 g;
        g.DispatchCompute = (decltype(g.DispatchCompute))eglGetProcAddress("glDispatchCompute");
        g.BindImageTexture = (decltype(g.BindImageTexture))eglGetProcAddress("glBindImageTexture");
        g.MemoryBarrier = (decltype(g.MemoryBarrier))eglGetProcAddress("glMemoryBarrier");
        g.ok = g.DispatchCompute && g.BindImageTexture && g.MemoryBarrier;
        return g;
    }();
    return f;
}
struct ComputeProgram {
    GLuint gl = 0;
    bool ok = false;
    GLuint ubo[16] = {};
    std::vector<Program::Binding> tex;
};
static std::map<std::pair<uint64_t, std::string>, std::unique_ptr<ComputeProgram>> g_cprograms;

// a texture UAV's GLES image format (qualifier and GL enum), by the view's DXGI format and the shader's element type
static const char* image_format(uint32_t f, int ret, GLenum& gl) {
    struct E { uint32_t fl, ui, si, typeless; GLenum glf, glu, gli; const char *qf, *qu, *qi; };
    static const E table[] = {
        {2, 3, 4, 1, GL_RGBA32F, GL_RGBA32UI, GL_RGBA32I, "rgba32f", "rgba32ui", "rgba32i"},
        {10, 12, 14, 9, GL_RGBA16F, GL_RGBA16UI, GL_RGBA16I, "rgba16f", "rgba16ui", "rgba16i"},
        {28, 30, 32, 27, GL_RGBA8, GL_RGBA8UI, GL_RGBA8I, "rgba8", "rgba8ui", "rgba8i"},
        {41, 42, 43, 39, GL_R32F, GL_R32UI, GL_R32I, "r32f", "r32ui", "r32i"},
    };
    for (auto& e : table)
        if (f == e.fl || f == e.ui || f == e.si || f == e.typeless) {
            if (ret == 1) { gl = e.glu; return e.qu; }
            if (ret == 2) { gl = e.gli; return e.qi; }
            gl = e.glf;
            return e.qf;
        }
    if (f == 31 && ret == 0) { gl = GL_RGBA8_SNORM; return "rgba8_snorm"; }
    return nullptr;
}
// a typed buffer UAV's layout in words (the translator's K_BFMT codes); 0 if not supported
static int buffer_format(uint32_t f, uint32_t& words) {
    words = 1;
    switch (f) {
    case 39: case 41: case 42: case 43: return 1;
    case 1: case 2: case 3: case 4: words = 4; return 4;
    case 10: words = 2; return 2;
    case 28: return 5;
    case 34: return 6;
    case 57: return 7;
    default: return 0;
    }
}
static ComputeProgram* compute_program(Shader* sh, const std::string& defs) {
    auto key = std::make_pair(sh->id, defs);
    auto it = g_cprograms.find(key);
    if (it != g_cprograms.end()) return it->second.get();
    auto p = std::make_unique<ComputeProgram>();
    ComputeProgram* pr = p.get();
    g_cprograms[key] = std::move(p);
    std::string src = sh->cs.glsl;
    auto at = src.find("//K_DEFS\n");
    if (at != std::string::npos) src.replace(at, 9, defs);
    GLuint s = compile(GL_COMPUTE_SHADER, src);
    if (!s) return pr;
    pr->gl = glCreateProgram();
    glAttachShader(pr->gl, s);
    { PERF(PK_SHADER); glLinkProgram(pr->gl); }
    glDeleteShader(s);
    GLint ok;
    glGetProgramiv(pr->gl, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[2048] = {};
        glGetProgramInfoLog(pr->gl, sizeof buf, nullptr, buf);
        log("compute program didn't link: %s", buf);
        glDeleteProgram(pr->gl);
        pr->gl = 0;
        return pr;
    }
    glUseProgram(pr->gl);
    for (int k = 0; k < 16; ++k) if (sh->cs.cb_size[k]) glGenBuffers(1, &pr->ubo[k]);
    int unit = 0;
    for (size_t i = 0; i < sh->cs.tex_samplers.size(); ++i) {
        auto [t, smp] = sh->cs.tex_samplers[i];
        pr->tex.push_back({t, smp, sh->cs.tex_dims[i], unit});
        glUniform1i(glGetUniformLocation(pr->gl, ("c_t" + std::to_string(t) + "_s" + std::to_string(smp)).c_str()), unit);
        ++unit;
    }
    pr->ok = true;
    return pr;
}

FN(Ctx_Dispatch) { PERF(PK_DISPATCH);
    ensure_gl(true);
    uint32_t x = (uint32_t)A(1), y = (uint32_t)A(2), z = (uint32_t)A(3);
    if (d3d_tracing()) log("trace %d: dispatch %u x %u x %u", g_frame_no, x, y, z);
    Shader* sh = host<Shader>(g_st.cs);
    auto skip = [&](const std::string& why) {
        static int reports = 0;
        if (reports++ < 16) log("compute dispatch (%u x %u x %u) skipped: %s", x, y, z, why.c_str());
    };
    if (!sh || !sh->cs.compute) return skip("no compute shader");
    if (!sh->cs.error.empty()) return skip(sh->cs.error);
    if (!gl31().ok) return skip("no GLES 3.1 compute");
    if (!x || !y || !z) return;
    struct Bound { const DxbcUav* u; UAV* v; Buffer* b; Texture* t; GLenum fmt; };
    std::vector<Bound> bound;
    std::string defs;
    for (auto& u : sh->cs.uavs) {
        std::string U = std::to_string(u.slot);
        UAV* v = u.slot < 8 ? host<UAV>(g_st.uav[u.slot]) : nullptr;
        if (u.kind == 0 && u.dim != 1) {
            Texture* t = v ? v->tex() : nullptr;
            if (!t || !t->gl) return skip("texture UAV u" + U + " not bound");
            GLenum gf = 0;
            uint32_t f = v->format ? v->format : t->format;
            const char* q = image_format(f, u.ret, gf);
            if (!q) return skip("texture UAV u" + U + ": DXGI format " + std::to_string(f) + " can't be a GLES image");
            defs += "#define K_FMT_U" + U + " " + q + "\n";
            bound.push_back({&u, v, nullptr, t, gf});
            continue;
        }
        Buffer* b = v ? host<Buffer>(v->res) : nullptr;
        if (!b || !b->size) return skip("buffer UAV u" + U + " not bound");
        uint32_t off = 0;
        if (u.kind == 0) {
            uint32_t words;
            int code = buffer_format(v->format, words);
            if (!code) return skip("typed buffer UAV u" + U + ": DXGI format " + std::to_string(v->format));
            defs += "#define K_BFMT_U" + U + " " + std::to_string(code) + "\n";
            off = code == 7 ? v->first / 2 : v->first * words;
        } else off = u.kind == 1 ? v->first : v->first * (u.stride / 4);
        defs += "#define K_OFF_U" + U + " " + std::to_string(off) + "\n";
        bound.push_back({&u, v, b, nullptr, 0});
    }
    ComputeProgram* pr = compute_program(sh, defs);
    if (!pr->ok) return skip("program not usable");
    glUseProgram(pr->gl);
    // constant buffers: uniform blocks, binding = slot
    for (int k = 0; k < 16; ++k) {
        if (!pr->ubo[k]) continue;
        uint32_t size = sh->cs.cb_size[k] * 16, first = g_st.cs_cb_first[k] * 16;
        std::vector<uint8_t> tmp(size);
        if (Buffer* b = host<Buffer>(g_st.cs_cb[k]); b && first < b->size)
            std::memcpy(tmp.data(), b->data.data() + first, std::min<size_t>(size, b->size - first));
        glBindBuffer(GL_UNIFORM_BUFFER, pr->ubo[k]);
        glBufferData(GL_UNIFORM_BUFFER, size, tmp.data(), GL_DYNAMIC_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER, k, pr->ubo[k]);
    }
    for (auto& [t, smp, dim, unit] : pr->tex)
        bind_srv_unit(unit, t, dim, unsigned(t) < 128 ? g_st.cs_srv[t] : 0, unsigned(smp) < 16 ? g_st.cs_sampler[smp] : 0, "CS");
    glActiveTexture(GL_TEXTURE0);
    for (auto& bd : bound) {
        GLuint slot = (GLuint)bd.u->slot;
        if (bd.t) {
            GLenum access = bd.u->atomic || (bd.u->read && bd.u->written) ? GL_READ_WRITE : bd.u->written ? GL_WRITE_ONLY : GL_READ_ONLY;
            bool layered = bd.t->target != GL_TEXTURE_2D;
            gl31().BindImageTexture(slot, bd.t->gl, (GLint)bd.v->mip, layered, 0, access, bd.fmt);
            continue;
        }
        bd.b->on_gpu();
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, bd.b->gl);
    }
    {
        static int reports = 0;
        if (reports++ < 6) log("compute: dispatch %u x %u x %u of %u x %u x %u threads, %zu UAVs%s%s", x, y, z, sh->cs.group[0],
                               sh->cs.group[1], sh->cs.group[2], bound.size(), defs.empty() ? "" : ": ", defs.c_str());
    }
    gl31().DispatchCompute(x, y, z);
    gl31().MemoryBarrier(GL_ALL_BARRIER_BITS);
    for (auto& bd : bound)
        if (bd.b && bd.u->written) bd.b->gpu_wrote();
    gl_check("Dispatch");
}
// a UAV cleared to a value: buffers in their CPU copy, textures through a framebuffer (layer by layer)
template <bool Float> static void clear_uav(K64* c) {
    ensure_gl(true);
    UAV* v = host<UAV>(A(1));
    if (!v) return;
    uint32_t vals[4];
    std::memcpy(vals, (void*)(uintptr_t)A(2), 16);
    if (Buffer* b = host<Buffer>(v->res)) {
        uint32_t words = 1;
        if (v->format && !buffer_format(v->format, words)) words = 1;
        uint32_t w[4];
        for (int k = 0; k < 4; ++k) {   // the float clear gives float values, the uint one the raw bits
            if (Float) { float f; std::memcpy(&f, &vals[k], 4); w[k] = words == 1 && v->format == 42 ? (uint32_t)f : vals[k]; }
            else w[k] = vals[k];
        }
        size_t first = (size_t)v->first * 4 * (v->format ? words : 1), n = b->size / 4;
        b->pull();
        auto* d = (uint32_t*)b->data.data();
        for (size_t i = first / 4, k = 0; i < n; ++i, ++k) d[i] = w[k % words];
        b->changed(true);
        return;
    }
    Texture* t = v->tex();
    if (!t || !t->gl) return;
    uint32_t layers = t->target == GL_TEXTURE_2D ? 1 : t->array;
    bool integer = t->f.format == GL_RGBA_INTEGER || t->f.format == GL_RED_INTEGER || t->f.format == GL_RG_INTEGER;
    for (uint32_t k = 0; k < layers; ++k) {
        g_layer_add = k;
        Texture* colors[8] = {t};
        View* views[9] = {v};
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_for_mrt(colors, 1, nullptr, views));
        glDisable(GL_SCISSOR_TEST);
        glColorMask(1, 1, 1, 1);
        if (integer) glClearBufferuiv(GL_COLOR, 0, vals);
        else if (Float) glClearBufferfv(GL_COLOR, 0, (const float*)vals);
        else { float f[4]; for (int i = 0; i < 4; ++i) f[i] = (float)vals[i]; glClearBufferfv(GL_COLOR, 0, f); }
    }
    g_layer_add = 0;
    kgl_sc::forget();
    gl_check("ClearUnorderedAccessView");
}
FN(Ctx_ClearUnorderedAccessViewUint) { clear_uav<false>(c); }
FN(Ctx_ClearUnorderedAccessViewFloat) { clear_uav<true>(c); }
FN(Ctx_DrawIndexedInstanced) { PERF(PK_DRAW); draw_indexed((uint32_t)A(1), (uint32_t)A(3), (int32_t)A(4), (uint32_t)A(2)); }

static void set_shader(uint64_t& slot, uint64_t s) { if (s) addref(s); if (slot) com_release(slot); slot = s; }
FN(Ctx_VSSetShader) { set_shader(g_st.vs, A(1)); }
FN(Ctx_PSSetShader) { set_shader(g_st.ps, A(1)); }
static void set_cbs(int st, K64* c, bool one) {
    uint32_t start = (uint32_t)A(1), n = (uint32_t)A(2);
    uint64_t arr = A(3);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) {
        g_st.cb[st][start + k] = arr ? m64(arr + 8 * k) : 0;
        g_st.cb_first[st][start + k] = one ? 0 : (A(4) ? m32(A(4) + 4 * k) : 0);
    }
}
FN(Ctx_VSSetConstantBuffers) { set_cbs(ST_VS, c, true); }
FN(Ctx_PSSetConstantBuffers) { set_cbs(ST_PS, c, true); }
FN(Ctx_VSSetConstantBuffers1) { set_cbs(ST_VS, c, false); }
FN(Ctx_PSSetConstantBuffers1) { set_cbs(ST_PS, c, false); }
template<size_t N> static void set_list(uint64_t (&dst)[N], K64* c) {
    uint32_t start = (uint32_t)A(1), n = (uint32_t)A(2);
    uint64_t arr = A(3);
    for (uint32_t k = 0; k < n && start + k < N; ++k) dst[start + k] = arr ? m64(arr + 8 * k) : 0;
}
FN(Ctx_PSSetShaderResources) { set_list(g_st.srv[ST_PS], c); }
FN(Ctx_VSSetShaderResources) { set_list(g_st.srv[ST_VS], c); }
FN(Ctx_PSSetSamplers) { set_list(g_st.sampler[ST_PS], c); }
FN(Ctx_VSSetSamplers) { set_list(g_st.sampler[ST_VS], c); }
FN(Ctx_CSSetShader) { set_shader(g_st.cs, A(1)); }
FN(Ctx_CSSetConstantBuffers) {
    uint32_t start = (uint32_t)A(1), n = (uint32_t)A(2);
    uint64_t arr = A(3);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) { g_st.cs_cb[start + k] = arr ? m64(arr + 8 * k) : 0; g_st.cs_cb_first[start + k] = 0; }
}
FN(Ctx_CSSetConstantBuffers1) {
    uint32_t start = (uint32_t)A(1), n = (uint32_t)A(2);
    uint64_t arr = A(3);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) {
        g_st.cs_cb[start + k] = arr ? m64(arr + 8 * k) : 0;
        g_st.cs_cb_first[start + k] = A(4) ? m32(A(4) + 4 * k) : 0;
    }
}
FN(Ctx_CSSetShaderResources) { set_list(g_st.cs_srv, c); }
FN(Ctx_CSSetSamplers) { set_list(g_st.cs_sampler, c); }
FN(Ctx_CSSetUnorderedAccessViews) { set_list(g_st.uav, c); }
FN(Ctx_IASetInputLayout) { g_st.layout = A(1); }
FN(Ctx_IASetVertexBuffers) {
    uint32_t start = (uint32_t)A(1), n = (uint32_t)A(2);
    uint64_t bufs = A(3), strides = A(4), offs = A(5);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) {
        g_st.vb[start + k] = bufs ? m64(bufs + 8 * k) : 0;
        g_st.vb_stride[start + k] = strides ? m32(strides + 4 * k) : 0;
        g_st.vb_offset[start + k] = offs ? m32(offs + 4 * k) : 0;
    }
}
FN(Ctx_IASetIndexBuffer) { g_st.ib = A(1); g_st.ib_format = (uint32_t)A(2); g_st.ib_offset = (uint32_t)A(3); }
FN(Ctx_IASetPrimitiveTopology) { g_st.topology = (uint32_t)A(1); }
FN(Ctx_OMSetRenderTargets) {
    uint32_t n = (uint32_t)A(1);
    uint64_t arr = A(2);
    for (uint32_t k = 0; k < 8; ++k) g_st.rtv[k] = (arr && k < n) ? m64(arr + 8 * k) : 0;
    g_st.dsv = A(3);
    if (d3d_tracing()) {
        // what the target that was being drawn to holds now (five points)
        static Texture* prev = nullptr;
        if (prev && prev->gl && !prev->f.gpu_bc) {
            ensure_gl(true);
            GLint old = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(prev, nullptr));
            uint8_t px[5][4] = {};
            int xs[5] = {(int)prev->w / 2, (int)prev->w / 4, (int)prev->w * 3 / 4, (int)prev->w / 4, (int)prev->w * 3 / 4};
            int ys[5] = {(int)prev->h / 2, (int)prev->h / 4, (int)prev->h / 4, (int)prev->h * 3 / 4, (int)prev->h * 3 / 4};
            for (int k = 0; k < 5; ++k) glReadPixels(xs[k], ys[k], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[k]);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, old);
            log("trace %d:   %s holds %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x", g_frame_no, trace_tex(prev).c_str(),
                px[0][0], px[0][1], px[0][2], px[1][0], px[1][1], px[1][2], px[2][0], px[2][1], px[2][2], px[3][0], px[3][1], px[3][2],
                px[4][0], px[4][1], px[4][2]);
            while (glGetError() != GL_NO_ERROR) {}
        }
        View* v = host<View>(g_st.rtv[0]);
        View* d = host<View>(g_st.dsv);
        prev = v ? v->tex() : nullptr;
        log("trace %d: %d draws; targets now %s (+%u more), depth %s", g_frame_no, g_trace_draws, trace_tex(v ? v->tex() : nullptr).c_str(),
            n ? n - 1 : 0, trace_tex(d ? d->tex() : nullptr).c_str());
        g_trace_draws = 0;
    }
}
FN(Ctx_OMSetBlendState) {
    g_st.blend = A(1);
    if (A(2)) std::memcpy(g_st.blend_factor, (void*)(uintptr_t)A(2), 16);
    else for (float& f : g_st.blend_factor) f = 1;
}
FN(Ctx_OMGetDepthStencilState) {
    if (A(1)) { w64(A(1), g_st.depth); if (g_st.depth) ++((ComObj*)(uintptr_t)g_st.depth)->refs; }
    if (A(2)) w32(A(2), g_st.stencil_ref);
}
FN(Ctx_OMSetDepthStencilState) { g_st.depth = A(1); g_st.stencil_ref = (uint32_t)A(2); }
FN(Ctx_RSSetState) { g_st.raster = A(1); }
FN(Ctx_RSSetViewports) { if (A32(1) && A(2)) std::memcpy(g_st.vp, (void*)(uintptr_t)A(2), 24); }
FN(Ctx_RSSetScissorRects) { if (A32(1) && A(2)) std::memcpy(g_st.scissor, (void*)(uintptr_t)A(2), 16); }

static void clear_target(View* view, bool depth) {
    ensure_gl(true);
    Texture* colors[8] = {depth ? nullptr : view->tex()};
    View* views[9] = {};
    views[depth ? 8 : 0] = view;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for_mrt(colors, 1, depth ? view->tex() : nullptr, views));
    glDisable(GL_SCISSOR_TEST);
}
FN(Ctx_ClearRenderTargetView) {
    OffscreenCommand command;
    RTV* v = host<RTV>(A(1));
    if (!v || !v->tex()) return;
    if (d3d_tracing()) log("trace %d: clear %s", g_frame_no, trace_tex(v->tex()).c_str());
    float col[4];
    std::memcpy(col, (void*)(uintptr_t)A(2), 16);
    // "Tile-based GPU (Mali) help": the view being drawn to is cleared in the draws' own framebuffer, so the GPU
    // doesn't end its pass for the clear, and the old contents are marked not needed
    bool tile = kplat::perf(kplat::PERF_TILE_DISCARD);
    if (tile && g_st.rtv[0] == A(1)) { bind_targets(); glDisable(GL_SCISSOR_TEST); }
    else clear_target(v, false);
    if (tile) { const GLenum att = GL_COLOR_ATTACHMENT0; glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att); }
    glColorMask(1, 1, 1, 1);
    if (g_srgb) srgb_writes(srgb_view(v->as));
    glClearBufferfv(GL_COLOR, 0, col);
    gl_check("ClearRenderTargetView");
}
FN(Ctx_ClearDepthStencilView) {
    OffscreenCommand command;
    DSV* v = host<DSV>(A(1));
    if (!v || !v->tex()) return;
    uint32_t flags = (uint32_t)A(2);
    float depth = c->x[3].f[0];   // the 4th argument travels in xmm3
    uint8_t stencil = (uint8_t)A(4);
    bool tile = kplat::perf(kplat::PERF_TILE_DISCARD);   // as for colour clears above
    if (tile && g_st.dsv == A(1)) { bind_targets(); glDisable(GL_SCISSOR_TEST); }
    else clear_target(v, true);
    if (tile) {
        bool all = (flags & 3) == 3 || !v->tex()->f.stencil;
        const GLenum att = all ? (v->tex()->f.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT)
                               : (flags & 1) ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);
    }
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    if ((flags & 3) == 3 && v->tex()->f.stencil) glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, stencil);
    else {
        if (flags & 1) glClearBufferfv(GL_DEPTH, 0, &depth);
        if ((flags & 2) && v->tex()->f.stencil) { GLint s = stencil; glClearBufferiv(GL_STENCIL, 0, &s); }
    }
}

// Map / Unmap
FN(Ctx_Map) { PERF(PK_MAP);
    uint64_t res = A(1);
    uint32_t sub = (uint32_t)A(2), type = (uint32_t)A(3);
    uint64_t out = A(5);
    if (Buffer* b = host<Buffer>(res)) {
        if (type != 4) b->pull();
        w64(out, (uint64_t)(uintptr_t)b->data.data());
        w32(out + 8, b->size); w32(out + 12, b->size);
        if (type == 4) { b->changed(true); b->orphan_next = true; }   // WRITE_DISCARD
        b->unsync_ok = type == 4 || type == 5;                               // WRITE_DISCARD, WRITE_NO_OVERWRITE
        ret(c, S_OK);
        return;
    }
    Texture* t = host<Texture>(res);
    if (!t || t->staging.empty() || sub) { ret(c, E_INVALIDARG); return; }
    w64(out, (uint64_t)(uintptr_t)t->staging.data());
    w32(out + 8, t->w * t->f.bpp); w32(out + 12, t->w * t->h * t->f.bpp);
    ret(c, S_OK);
}
FN(Ctx_Unmap) { PERF(PK_MAP);
    uint64_t res = A(1);
    if (Buffer* b = host<Buffer>(res)) { b->changed(false); return; }
    Texture* t = host<Texture>(res);
    if (t && t->gl && !t->staging.empty()) {
        ensure_gl(false);
        upload(t, 0, 0, 0, (int)t->w, (int)t->h, t->staging.data(), t->w * t->f.bpp);
        flush_if_shared();
    }
}
FN(Ctx_UpdateSubresource) { PERF(PK_UPDATE);
    uint64_t res = A(1), box = A(3), src = A(4);
    uint32_t sub = (uint32_t)A(2), pitch = (uint32_t)A(5);
    if (Buffer* b = host<Buffer>(res)) {
        uint32_t lo = box ? m32(box) : 0, hi = box ? m32(box + 12) : b->size;
        hi = std::min(hi, b->size);
        if (lo || hi < b->size) b->pull();
        if (lo < hi) std::memcpy(b->data.data() + lo, (void*)(uintptr_t)src, hi - lo);
        b->changed(true);
        b->unsync_ok = false;   // no promise about draws in flight
        return;
    }
    Texture* t = host<Texture>(res);
    if (!t) return;
    uint32_t mip = sub % t->mips;
    int x = 0, y = 0, w = (int)t->mw(mip), h = (int)t->mh(mip);
    if (box) { x = (int)m32(box); y = (int)m32(box + 4); w = (int)m32(box + 12) - x; h = (int)m32(box + 16) - y; }
    if (w <= 0 || h <= 0) return;
    if (t->gl) {
        ensure_gl(false);
        bool volume = t->dim == 3;
        uint32_t first = volume ? (box ? m32(box + 8) : 0) : sub / t->mips;
        uint32_t end = volume ? (box ? m32(box + 20) : std::max(1u, t->array >> mip)) : first + 1;
        for (uint32_t z = first; z < end && z < t->array; ++z)
            upload(t, mip, x, y, w, h, (const uint8_t*)(uintptr_t)src + size_t(z - first) * A32(6), pitch, z);
        flush_if_shared();
    }
    else if (!t->staging.empty() && !mip)
        for (int r = 0; r < h; ++r)
            std::memcpy(&t->staging[((size_t)(y + r) * t->w + x) * t->f.bpp], (const uint8_t*)(uintptr_t)src + (size_t)r * pitch, (size_t)w * t->f.bpp);
}
// reads a texture back into a CPU copy (row 0 at the top, like the texture)
static void read_back(Texture* src, int sx, int sy, int w, int h, uint8_t* dst, size_t pitch, bool to_bgra) { PERF(PK_READBACK);
    if (src->f.gpu_bc) return;   // a compressed texture can't be read back as pixels
    if (kplat::perf(kplat::PERF_SKIP_READBACK)) return;   // "Skip reading pixels back": the game keeps its last copy
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(src, nullptr));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    std::vector<uint8_t> tmp((size_t)w * h * 4);
    glReadPixels(sx, sy, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
    for (int r = 0; r < h; ++r) {
        uint8_t* d = dst + (size_t)r * pitch;
        const uint8_t* s = &tmp[(size_t)r * w * 4];
        for (int k = 0; k < w; ++k, d += 4, s += 4) {
            if (to_bgra) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; }
            else std::memcpy(d, s, 4);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}
static void copy_region(Texture* d, int dx, int dy, Texture* s, int sx, int sy, int w, int h,
                        uint32_t ds = 0, uint32_t ss = 0, int dz = 0, int sz = 0, int depth = 1) {
    OffscreenCommand command;
    if (!s || !d) return;
    if (s->f.gpu_bc || d->f.gpu_bc || s->target != GL_TEXTURE_2D || d->target != GL_TEXTURE_2D || ds || ss) {
        // compressed textures can't be framebuffers: copied block by block (OpenGL ES 3.2)
        typedef void (*CopyImage)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei);
        static CopyImage copy_image = (CopyImage)eglGetProcAddress("glCopyImageSubData");
        if (copy_image && s->gl && d->gl && s->f.internal == d->f.internal)
            copy_image(s->gl, s->target, ss % s->mips, sx, sy, sz + ss / s->mips,
                       d->gl, d->target, ds % d->mips, dx, dy, dz + ds / d->mips, w, h, depth);
        else {
            static bool told = false;
            if (!told) { told = true; log("compressed or layered texture copy unavailable"); }
        }
        return;
    }
    if (d->gl && s->gl) {
        if (g_srgb && s->srgb != d->srgb && s->f.internal != d->f.internal) {   // same bytes, stored under another name
            typedef void (*CopyImage)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei);
            static CopyImage copy_image = (CopyImage)eglGetProcAddress("glCopyImageSubData");
            if (copy_image) { copy_image(s->gl, s->target, 0, sx, sy, 0, d->gl, d->target, 0, dx, dy, 0, w, h, 1); return; }
        }
        if (s->f.depth || d->f.depth) {
            // A cache miss binds GL_FRAMEBUFFER, changing both read and draw.
            GLuint src = fbo_for(nullptr, s), dst = fbo_for(nullptr, d);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst);
            glBlitFramebuffer(sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h, GL_DEPTH_BUFFER_BIT | (s->f.stencil ? GL_STENCIL_BUFFER_BIT : 0), GL_NEAREST);
        } else {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(s, nullptr));
            glBindTexture(GL_TEXTURE_2D, d->gl);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, dx, dy, sx, sy, w, h);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    } else if (!d->gl && s->gl && d->f.bpp == 4) {
        read_back(s, sx, sy, w, h, &d->staging[((size_t)dy * d->w + dx) * 4], (size_t)d->w * 4, d->f.bgra);
    } else if (d->gl && !s->gl) {
        upload(d, 0, dx, dy, w, h, &s->staging[((size_t)sy * s->w + sx) * s->f.bpp], s->w * s->f.bpp);
    } else if (!d->gl && !s->gl) {
        for (int r = 0; r < h; ++r)
            std::memcpy(&d->staging[((size_t)(dy + r) * d->w + dx) * d->f.bpp], &s->staging[((size_t)(sy + r) * s->w + sx) * s->f.bpp], (size_t)w * s->f.bpp);
    }
}
FN(Ctx_CopyResource) { PERF(PK_COPY);
    Buffer* bd = host<Buffer>(A(1)); Buffer* bs = host<Buffer>(A(2));
    if (bd && bs) { bs->pull(); std::memcpy(bd->data.data(), bs->data.data(), std::min(bd->size, bs->size)); bd->changed(true); return; }
    Texture* d = host<Texture>(A(1)); Texture* s = host<Texture>(A(2));
    if (!d || !s) return;
    if (d3d_tracing()) log("trace %d: copy %s -> %s", g_frame_no, trace_tex(s).c_str(), trace_tex(d).c_str());
    for (uint32_t m = 0; m < std::min(d->mips, s->mips); ++m) {
        uint32_t layers = std::min(s->array, d->array);
        if (s->dim == 3) layers = std::max(1u, layers >> m);
        copy_region(d, 0, 0, s, 0, 0, std::min(d->mw(m), s->mw(m)), std::min(d->mh(m), s->mh(m)), m, m, 0, 0, layers);
    }
}
FN(Ctx_CopySubresourceRegion) { PERF(PK_COPY);
    Texture* d = host<Texture>(A(1));
    uint32_t dx = (uint32_t)A(3), dy = (uint32_t)A(4);
    Texture* s = host<Texture>(A(6));
    uint64_t box = A(8);
    if (d3d_tracing() && d && s) log("trace %d: copy region %s -> %s", g_frame_no, trace_tex(s).c_str(), trace_tex(d).c_str());
    if (!d || !s) {
        Buffer* bd = host<Buffer>(A(1)); Buffer* bs = host<Buffer>(A(6));
        if (bd && bs) {
            uint32_t lo = box ? m32(box) : 0, hi = box ? m32(box + 12) : bs->size;
            bs->pull();
            if (dx || hi - lo < bd->size) bd->pull();
            if (dx + hi - lo <= bd->size && hi <= bs->size && lo < hi) std::memcpy(bd->data.data() + dx, bs->data.data() + lo, hi - lo);
            bd->changed(true);
        }
        return;
    }
    uint32_t mip = A32(7) % s->mips;
    int sx = 0, sy = 0, w = s->mw(mip), h = s->mh(mip);
    int sz = box ? m32(box + 8) : 0;
    int depth = box ? m32(box + 20) - sz : s->dim == 3 ? std::max(1u, s->array >> mip) : 1;
    if (box) { sx = (int)m32(box); sy = (int)m32(box + 4); w = (int)m32(box + 12) - sx; h = (int)m32(box + 16) - sy; }
    copy_region(d, (int)dx, (int)dy, s, sx, sy, w, h, A32(2), A32(7), A32(5), sz, depth);
}
FN(Ctx_GenerateMips) { PERF(PK_COPY);
    SRV* v = host<SRV>(A(1));
    ensure_gl(false);
    if (v && v->tex() && v->tex()->gl) { glBindTexture(v->tex()->target, v->tex()->gl); glGenerateMipmap(v->tex()->target); }
}
FN(Ctx_ClearState) { g_st = State(); }
// a thread with no GL context has nothing of its own to send (and a GL call there only makes the driver complain)
FN(Ctx_Flush) { if (t_has_gl && !kplat::perf(kplat::PERF_SKIP_FLUSH)) glFlush(); }   // "Skip Flush calls": Present still sends the work
FN(Ctx_Begin) {}
FN(Ctx_End) {}
FN(Ctx_GetData) {
    // queries finish at once: events are done, occlusion counts every sample, timestamps run off the clock
    uint64_t data = A(2);
    uint32_t size = (uint32_t)A(3);
    if (data && size) std::memset((void*)(uintptr_t)data, 0, size);
    if (data && size >= 4) w32(data, 1);
    ret(c, S_OK);
}
FN(Ctx_GetType) { ret(c, 0); }
FN(Ctx_OMGetRenderTargets) {
    uint32_t n = (uint32_t)A(1);
    uint64_t arr = A(2), dsv = A(3);
    for (uint32_t k = 0; arr && k < n; ++k) { w64(arr + 8 * k, k < 8 ? g_st.rtv[k] : 0); addref(k < 8 ? g_st.rtv[k] : 0); }
    if (dsv) { w64(dsv, g_st.dsv); addref(g_st.dsv); }
}
FN(Ctx_GetDevice) { addref(g_device); w64(A(1), g_device); }

// ================================================================ ID3D11Device
FN(Dev_CreateBuffer) { PERF(PK_CREATE);
    uint64_t desc = A(1), init = A(2), out = A(3);
    auto* b = new Buffer;
    b->is_buffer = true;
    b->size = m32(desc); b->usage = m32(desc + 4); b->bind = m32(desc + 8); b->cpu = m32(desc + 12);
    b->misc = m32(desc + 16); b->stride = m32(desc + 20);
    b->data.assign(b->size, 0);
    if (init && m64(init)) std::memcpy(b->data.data(), (void*)(uintptr_t)m64(init), b->size);
    if (b->bind & 3) {   // vertex or index data goes to the GPU; constant buffers stay on the CPU side
        ensure_gl(false);
        glGenBuffers(1, &b->gl);
        glBindBuffer(GL_ARRAY_BUFFER, b->gl);
        glBufferData(GL_ARRAY_BUFFER, b->size, b->data.data(), b->usage == 2 ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
        b->valid_lo = 0; b->valid_hi = b->size;
        flush_if_shared();
    }
    if (out) w64(out, wrap(b, vt_buffer));
    ret(c, S_OK);
}
FN(Dev_CreateTexture2D) { PERF(PK_CREATE);
    uint64_t desc = A(1), init = A(2), out = A(3);
    uint64_t t = new_texture(m32(desc), m32(desc + 4), m32(desc + 16), m32(desc + 32), m32(desc + 28), m32(desc + 8), m32(desc + 12), m32(desc + 40));
    if (!t) { ret(c, E_INVALIDARG); return; }
    Texture* tx = host<Texture>(t);
    tx->cpu = m32(desc + 36);
    tx->samples = m32(desc + 20);
    if (init) {
        for (uint32_t sub = 0; sub < tx->mips * tx->array; ++sub) {
            uint32_t m = sub % tx->mips;
            uint64_t sd = init + 16 * sub;
            if (!m64(sd)) continue;
            if (tx->gl) upload(tx, m, 0, 0, tx->mw(m), tx->mh(m), (const uint8_t*)(uintptr_t)m64(sd), m32(sd + 8), sub / tx->mips);
            else if (!sub) for (uint32_t r = 0; r < tx->h; ++r)
                std::memcpy(&tx->staging[(size_t)r * tx->w * tx->f.bpp], (const uint8_t*)(uintptr_t)m64(sd) + (size_t)r * m32(sd + 8), (size_t)tx->w * tx->f.bpp);
        }
    }
    flush_if_shared();
    if (out) w64(out, t); else com_release(t);
    ret(c, S_OK);
}
FN(Dev_CreateTexture1D) { PERF(PK_CREATE);
    uint64_t desc = A(1), init = A(2), out = A(3);
    // D3D11_TEXTURE1D_DESC: Width(+0), MipLevels(+4), ArraySize(+8), Format(+12), Usage(+16), BindFlags(+20), CPU(+24)
    uint64_t t = new_texture(m32(desc), 1, m32(desc + 12), m32(desc + 20), m32(desc + 16), m32(desc + 4));
    if (!t) { ret(c, E_INVALIDARG); return; }
    Texture* tx = host<Texture>(t);
    tx->dim = 1;
    tx->array = m32(desc + 8);
    tx->cpu = m32(desc + 24);
    if (init && m64(init) && tx->gl) upload(tx, 0, 0, 0, tx->w, 1, (const uint8_t*)(uintptr_t)m64(init), m32(init + 8));
    flush_if_shared();
    if (out) w64(out, t); else com_release(t);
    ret(c, S_OK);
}
FN(Dev_CreateTexture3D) { PERF(PK_CREATE);
    uint64_t desc = A(1), init = A(2), out = A(3);
    // D3D11_TEXTURE3D_DESC: Width(+0), Height(+4), Depth(+8), MipLevels(+12), Format(+16), Usage(+20), BindFlags(+24), CPU(+28)
    uint64_t t = new_texture(m32(desc), m32(desc + 4), m32(desc + 16), m32(desc + 24), m32(desc + 20), m32(desc + 12), m32(desc + 8), m32(desc + 32), true);
    if (!t) { ret(c, E_INVALIDARG); return; }
    Texture* tx = host<Texture>(t);
    tx->cpu = m32(desc + 28);
    if (init && tx->gl) for (uint32_t m = 0; m < tx->mips; ++m) {
        uint64_t sd = init + 16 * m;
        if (!m64(sd)) continue;
        for (uint32_t z = 0; z < std::max(1u, tx->array >> m); ++z)
            upload(tx, m, 0, 0, tx->mw(m), tx->mh(m), (const uint8_t*)(uintptr_t)m64(sd) + size_t(z) * m32(sd + 12), m32(sd + 8), z);
    }
    flush_if_shared();
    if (out) w64(out, t); else com_release(t);
    ret(c, S_OK);
}
template <typename V> static void make_view(K64* c, uint64_t vt) {
    uint64_t res = A(1), desc = A(2), out = A(3);
    if (!host<Resource>(res)) { ret(c, E_INVALIDARG); return; }
    auto* v = new V;
    v->res = res;
    addref(res);
    v->as = desc && m32(desc) ? m32(desc) : v->tex() ? v->tex()->format : 0;
    if constexpr (std::is_same_v<V, SRV>) {
        v->format = desc ? m32(desc) : 0;
        v->first = desc ? m32(desc + 8) : 0;
        v->count = desc ? m32(desc + 12) : ~0u;
    } else if (desc && v->tex()) {
        uint32_t dim = m32(desc + 4);
        bool depth = std::is_same_v<V, DSV>;
        v->mip = m32(desc + (depth ? 12 : 8));
        if (depth ? dim == 4 : dim == 5 || dim == 8)
            v->layer = m32(desc + (depth ? 16 : 12));
    }
    if constexpr (std::is_same_v<V, UAV>) {
        if (desc) {
            v->format = m32(desc);
            v->vdim = m32(desc + 4);
            if (v->vdim == 1) { v->first = m32(desc + 8); v->count = m32(desc + 12); v->mip = 0; }
        }
    }
    if (out) w64(out, wrap(v, vt));
    ret(c, S_OK);
}
FN(Dev_CreateShaderResourceView) { make_view<SRV>(c, vt_srv); }
FN(Dev_CreateUnorderedAccessView) { make_view<UAV>(c, vt_uav); }
FN(Dev_CreateRenderTargetView) { make_view<RTV>(c, vt_rtv); }
FN(Dev_CreateDepthStencilView) { make_view<DSV>(c, vt_dsv); }
FN(Dev_CreateInputLayout) {
    uint64_t descs = A(1), out = A(5);
    uint32_t n = (uint32_t)A(2);
    auto* il = new InputLayout;
    uint32_t next[16] = {};
    for (uint32_t k = 0; k < n; ++k) {
        uint64_t d = descs + 32 * k;
        LayoutElem e;
        e.name = gstr(m64(d));
        for (char& ch : e.name) ch = (char)std::toupper((unsigned char)ch);
        e.index = m32(d + 8); e.format = m32(d + 12); e.slot = m32(d + 16); e.offset = m32(d + 20);
        e.instance = m32(d + 24); e.step = m32(d + 28);
        if (e.slot >= 16) continue;
        if (e.offset == 0xFFFFFFFFu) e.offset = next[e.slot];
        GLint cnt; GLenum ty; GLboolean nm; bool bg;
        uint32_t size = 16;
        if (vertex_format(e.format, cnt, ty, nm, bg)) {
            uint32_t bytes = ty == GL_FLOAT || ty == GL_UNSIGNED_INT ? 4 :
                             ty == GL_HALF_FLOAT || ty == GL_SHORT || ty == GL_UNSIGNED_SHORT ? 2 : 1;
            size = (uint32_t)cnt * bytes;
        }
        next[e.slot] = e.offset + size;
        il->elems.push_back(e);
    }
    if (out) w64(out, wrap(il, vt_layout));
    ret(c, S_OK);
}
static void make_shader(K64* c, bool vertex) { PERF(PK_SHADER);
    uint64_t code = A(1), len = A(2), out = A(4);
    auto* s = new Shader;
    s->vertex = vertex;
    s->id = g_next_shader_id++;
    s->code.assign((const uint8_t*)(uintptr_t)code, (const uint8_t*)(uintptr_t)code + len);
    if (vertex) {
        DxbcShader d;
        dxbc_translate(s->code.data(), s->code.size(), d, 0);
        if (!d.error.empty()) log("vertex shader: %s", d.error.c_str());
        s->inputs = d.inputs;
        s->vs.emplace(0, std::move(d));
    } else {
        dxbc_translate(s->code.data(), s->code.size(), s->ps);
        if (!s->ps.error.empty()) log("pixel shader: %s", s->ps.error.c_str());
    }
    if (out) w64(out, wrap(s, vertex ? vt_vs : vt_ps));
    ret(c, S_OK);
}
FN(Dev_CreateVertexShader) { make_shader(c, true); }
FN(Dev_CreatePixelShader) { make_shader(c, false); }
FN(Dev_CreateDummyShader) { if (A(4)) w64(A(4), wrap(new D3DObj, vt_ps)); ret(c, S_OK); }
FN(Dev_CreateComputeShader) { PERF(PK_SHADER);
    uint64_t code = A(1), len = A(2), out = A(4);
    auto* s = new Shader;
    s->id = g_next_shader_id++;
    s->code.assign((const uint8_t*)(uintptr_t)code, (const uint8_t*)(uintptr_t)code + len);
    dxbc_translate(s->code.data(), s->code.size(), s->cs);
    if (!s->cs.error.empty()) {
        static int reports = 0;
        if (reports++ < 12) log("compute shader not translated: %s", s->cs.error.c_str());
    }
    if (out) w64(out, wrap(s, vt_ps));
    ret(c, S_OK);
}
FN(Dev_CreateGeometryShaderWithSO) {
    auto* g = new StreamOutShader;
    g->id = g_next_shader_id++;
    std::map<uint32_t, uint32_t> size;   // bytes per output slot, as the declaration adds up
    for (uint32_t i = 0; i < A32(4) && i < 64; ++i) {
        uint64_t d = A(3) + 24 * (uint64_t)i;   // D3D11_SO_DECLARATION_ENTRY
        StreamOutShader::Out o;
        if (m64(d + 8)) o.name = (const char*)(uintptr_t)m64(d + 8);
        o.index = m32(d + 16);
        const auto* n = (const uint8_t*)(uintptr_t)(d + 20);
        o.start = n[0]; o.count = n[1]; o.slot = n[2];
        size[o.slot] += o.count * 4;
        g->outs.push_back(o);
    }
    for (uint32_t k = 0; k < 4; ++k) g->stride[k] = k < A32(6) && A(5) ? m32(A(5) + 4 * k) : size[k];
    if (A(9)) w64(A(9), wrap(g, vt_ps));
    ret(c, S_OK);
}
template <typename T, size_t N> static void make_state(K64* c, uint64_t vt) {
    auto* s = new T;
    std::memcpy(s->d, (void*)(uintptr_t)A(1), N);
    if (A(2)) w64(A(2), wrap(s, vt));
    ret(c, S_OK);
}
FN(Dev_CreateBlendState) { make_state<BlendState, sizeof(BlendState::d)>(c, vt_blend); }
FN(Dev_CreateDepthStencilState) { make_state<DepthState, 52>(c, vt_depth); }
FN(Dev_CreateRasterizerState) { make_state<RasterState, 40>(c, vt_raster); }
static GLenum wrap_mode(uint32_t a) {
    switch (a) { case 2: case 5: return GL_MIRRORED_REPEAT; case 3: case 4: return GL_CLAMP_TO_EDGE; default: return GL_REPEAT; }
}
FN(Dev_CreateSamplerState) {
    uint64_t d = A(1);
    auto* s = new SamplerState;
    ensure_gl(false);
    auto make = [&](GLuint& gl) {
    glGenSamplers(1, &gl);
    uint32_t filter = m32(d);
    bool aniso = (filter & 0x55) == 0x55;
    bool min_lin = aniso || (filter & 0x10), mag_lin = aniso || (filter & 0x04), mip_lin = aniso || (filter & 0x01);
    glSamplerParameteri(gl, GL_TEXTURE_MIN_FILTER, min_lin ? (mip_lin ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (mip_lin ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST));
    glSamplerParameteri(gl, GL_TEXTURE_MAG_FILTER, mag_lin ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(gl, GL_TEXTURE_WRAP_S, wrap_mode(m32(d + 4)));
    glSamplerParameteri(gl, GL_TEXTURE_WRAP_T, wrap_mode(m32(d + 8)));
    glSamplerParameteri(gl, GL_TEXTURE_WRAP_R, wrap_mode(m32(d + 12)));
    float minlod, maxlod;
    std::memcpy(&minlod, (void*)(uintptr_t)(d + 44), 4);
    std::memcpy(&maxlod, (void*)(uintptr_t)(d + 48), 4);
    glSamplerParameterf(gl, GL_TEXTURE_MIN_LOD, minlod);
    glSamplerParameterf(gl, GL_TEXTURE_MAX_LOD, std::min(maxlod, 1000.0f));
    };
    make(s->gl);
    if (g_srgb) {
        make(s->raw);
        glSamplerParameteri(s->raw, KGL_TEXTURE_SRGB_DECODE, KGL_SKIP_DECODE);
    }
    flush_if_shared();
    if (A(2)) w64(A(2), wrap(s, vt_sampler));
    ret(c, S_OK);
}
FN(Dev_CreateQuery) {
    auto* q = new Query;
    q->type = m32(A(1));
    if (A(2)) w64(A(2), wrap(q, vt_query));
    ret(c, S_OK);
}
FN(Dev_CheckFormatSupport) {
    Fmt f;
    bool ok = format_of((uint32_t)A(1), f);
    if (A(2)) w32(A(2), ok ? (f.depth ? 0x10000 | 0x20 | 0x1 : 0x1 | 0x20 | 0x80 | 0x100 | 0x4000 | 0x8000 | 0x40000) : 0);
    ret(c, ok ? S_OK : E_FAIL);
}
FN(Dev_CheckMultisampleQualityLevels) { if (A(3)) w32(A(3), A32(2) == 1 ? 1 : 0); ret(c, S_OK); }
FN(Dev_CheckFeatureSupport) { if (A(2) && A(3)) std::memset((void*)(uintptr_t)A(2), 0, (size_t)A32(3)); ret(c, S_OK); }
FN(Dev_GetFeatureLevel) { ret(c, 0xb000); }
FN(Dev_GetCreationFlags) { ret(c, 0); }
FN(Dev_GetDeviceRemovedReason) { ret(c, S_OK); }
FN(Dev_GetImmediateContext) { addref(g_context); w64(A(1), g_context); }

// ================================================================ DXGI
FN(Obj_GetParent) {
    // device -> adapter -> factory; swap chain -> factory
    uint64_t self = A(0), out = A(2);
    uint32_t d1 = m32(A(1));
    uint64_t r = 0;
    if (host<DxgiDevice>(self)) r = g_adapter;
    else if (host<Adapter>(self) || host<SwapChain>(self) || host<Output>(self)) r = d1 == IID_IDXGIAdapter || d1 == IID_IDXGIAdapter1 ? g_adapter : g_factory;
    if (!r) { w64(out, 0); ret(c, E_NOINTERFACE); return; }
    uint64_t q = com_host<D3DObj>(r)->query(d1);
    if (!q) q = r;
    addref(q);
    w64(out, q);
    ret(c, S_OK);
}
FN(DxDev_GetAdapter) { addref(g_adapter); w64(A(1), g_adapter); ret(c, S_OK); }
FN(DxDev_SetMaximumFrameLatency) { ret(c, S_OK); }
FN(DxDev_GetMaximumFrameLatency) { if (A(1)) w32(A(1), 1); ret(c, S_OK); }
static void adapter_desc(uint64_t d, bool one) {
    std::memset((void*)(uintptr_t)d, 0, one ? 312 : 304);
    put_wstr(d, 128, u"PocketKiln OpenGL ES");
    w32(d + 256, 0x1234);              // neutral vendor id (not 0x1414/0x8c WARP, which UE4 skips; no NVAPI/AGS paths)
    w32(d + 260, 0x1111);
    w64(d + 272, 2048ull << 20);       // dedicated video memory
    w64(d + 288, 2048ull << 20);
    w32(d + 296, 1);
}
FN(Adp_GetDesc) { adapter_desc(A(1), false); ret(c, S_OK); }
FN(Adp_GetDesc1) { adapter_desc(A(1), true); ret(c, S_OK); }
FN(Adp_EnumOutputs) {
    if (A32(1) != 0) { w64(A(2), 0); ret(c, DXGI_ERROR_NOT_FOUND); return; }
    addref(g_output);
    w64(A(2), g_output);
    ret(c, S_OK);
}
FN(Adp_CheckInterfaceSupport) { if (A(2)) w64(A(2), 0x000B000000000000ull); ret(c, S_OK); }
FN(Out_GetDesc) {
    uint64_t d = A(1);
    std::memset((void*)(uintptr_t)d, 0, 96);
    put_wstr(d, 32, u"\\\\.\\DISPLAY1");
    w32(d + 72, (uint32_t)screen_width()); w32(d + 76, (uint32_t)screen_height());
    w32(d + 80, 1); w32(d + 84, 1);
    w64(d + 88, 0x50001);
    ret(c, S_OK);
}
static void mode_desc(uint64_t d, uint32_t fmt) {
    w32(d, (uint32_t)screen_width()); w32(d + 4, (uint32_t)screen_height());
    w32(d + 8, 60); w32(d + 12, 1); w32(d + 16, fmt); w32(d + 20, 0); w32(d + 24, 0);
}
FN(Out_GetDisplayModeList) {
    uint64_t num = A(3), desc = A(4);
    if (!desc) { w32(num, 1); ret(c, S_OK); return; }
    if (m32(num) >= 1) mode_desc(desc, (uint32_t)A(1));
    w32(num, 1);
    ret(c, S_OK);
}
FN(Out_FindClosestMatchingMode) { mode_desc(A(2), m32(A(1) + 16) ? m32(A(1) + 16) : 28); ret(c, S_OK); }
FN(Out_WaitForVBlank) { ret(c, S_OK); }

static uint64_t make_swapchain(uint32_t w, uint32_t h, uint32_t fmt) {
    auto* sc = new SwapChain;
    sc->w = w ? w : (uint32_t)screen_width();
    sc->h = h ? h : (uint32_t)screen_height();
    sc->format = fmt ? fmt : 28;
    // Back RGB10_A2 swap chains with RGBA8 on GLES so glBlitFramebuffer to the RGBA8 screen always succeeds
    uint32_t tex_fmt = sc->format == 24 ? 28 : sc->format;
    sc->buffer = new_texture(sc->w, sc->h, tex_fmt, 0x28, 0, 1);   // render target + shader resource
    if (sc->buffer) host<Texture>(sc->buffer)->backbuffer = true;
    log("swap chain %ux%u format %u", sc->w, sc->h, sc->format);
    release_gl_main();
    return wrap(sc, vt_swapchain);
}
FN(Fac_CreateSwapChain) {
    uint64_t d = A(2);
    w64(A(3), make_swapchain(m32(d), m32(d + 4), m32(d + 16)));
    ret(c, S_OK);
}
FN(Fac_CreateSwapChainForHwnd) {
    uint64_t d = A(3);
    w64(A(6), make_swapchain(m32(d), m32(d + 4), m32(d + 8)));
    ret(c, S_OK);
}
FN(Fac_EnumAdapters) {
    if (A32(1) != 0) { w64(A(2), 0); ret(c, DXGI_ERROR_NOT_FOUND); return; }
    addref(g_adapter);
    w64(A(2), g_adapter);
    ret(c, S_OK);
}
FN(Fac_IsCurrent) { ret(c, 1); }


// ---------------------------------------------------------------- touch overlay (drawn at Present)
// Where a rectangle of render target [t] landed on the back buffer, following the targets drawn into each other (the
// first time each is drawn: a shaking screen draws it again at small offsets).
static bool to_backbuffer(const FrameItems& fr, uint64_t t, float& x0, float& y0, float& x1, float& y1) {
    for (int depth = 0; depth < 5; ++depth) {
        if (t == fr.backbuffer) return true;
        auto sz = g_target_size.find(t);
        if (sz == g_target_size.end()) return false;
        const DrawnTarget* d = nullptr;
        uint64_t parent = 0;
        for (auto& [p, items] : fr.by_target) {
            for (auto& i : items) if (i.target && i.t.src == t) { d = &i.t; break; }
            if (d) { parent = p; break; }
        }
        if (!d || d->u1 == d->u0 || d->v1 == d->v0) return false;
        auto map = [&](float v, float size, float u0, float u1, float a0, float a1) { return a0 + (v / size - u0) / (u1 - u0) * (a1 - a0); };
        x0 = map(x0, (float)sz->second.first, d->u0, d->u1, d->x0, d->x1);
        x1 = map(x1, (float)sz->second.first, d->u0, d->u1, d->x0, d->x1);
        y0 = map(y0, (float)sz->second.second, d->v0, d->v1, d->y0, d->y1);
        y1 = map(y1, (float)sz->second.second, d->v0, d->v1, d->y0, d->y1);
        t = parent;
    }
    return false;
}

// an RGBA picture drawn into
struct Pixels {
    int w, h;
    std::vector<uint8_t> px;
    Pixels(int w_, int h_) : w(w_), h(h_), px((size_t)w_ * h_ * 4, 0) {}
    void put(int x, int y, uint32_t rgb, uint8_t a = 255) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        uint8_t* p = &px[((size_t)y * w + x) * 4];
        p[0] = rgb >> 16; p[1] = rgb >> 8; p[2] = (uint8_t)rgb; p[3] = a;
    }
    void fill(int x0, int y0, int x1, int y1, uint32_t rgb, uint8_t a) {
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) put(x, y, rgb, a);
    }
    // the finger at (x, y), [scale] pixels per pixel
    void finger(int x, int y, int scale) {
        for (int r = 0; r < 11; ++r)
            for (int c = 0; c < 11; ++c) {
                char k = kFingerIcon[r][c];
                if (k == '.') continue;
                fill(x + c * scale, y + r * scale, x + (c + 1) * scale, y + (r + 1) * scale, k == 'W' ? 0xFFFFFF : 0x0C0A0A, 255);
            }
    }
    // text in the pixel font with a dark shadow down and right, as the game draws its own
    void text(int x, int y, const std::string& s, uint32_t rgb) {
        for (int pass = 0; pass < 2; ++pass) {
            int cx = x;
            for (unsigned char ch : s) {
                const uint8_t* gl = kPixFont[(ch >= 32 && ch < 127 ? ch : '?') - 32];
                for (int r = 0; r < 9; ++r)
                    for (int c = 0; c < 5; ++c)
                        if (gl[r] >> (4 - c) & 1) put(cx + c + (pass ? 0 : 1), y + r + (pass ? 0 : 1), pass ? rgb : 0x0C0A0A);
                cx += kCharW;
            }
        }
    }
    static constexpr int kCharW = 6;
};
static constexpr int kCharW = Pixels::kCharW;

// The panel over the controls screen: [w] x [h] target pixels, the finger, a title and each control
static Pixels controls_panel(int w, int h, const std::vector<std::pair<std::string, std::string>>& lines) {
    Pixels p(w, h);
    p.fill(0, 0, w, h, 0x0B0A0C, 255);
    size_t widest = 0;
    for (auto& [d, e] : lines) widest = std::max(widest, d.size() + 2 + e.size());
    int line_h = 12, n = (int)lines.size();
    // the finger and the title above the list when there's room
    bool icon = h >= 10 + 33 + 6 + 12 + 6 + n * line_h;
    int y = icon ? 10 : 8;
    if (icon) { p.finger((w - 33) / 2, y, 3); y += 33 + 6; }
    const std::string title = "Touch controls";
    p.text((w - (int)title.size() * kCharW) / 2, y, title, 0xF84612);
    y += 12 + 6;
    if (y + n * line_h > h) line_h = std::max(9, (h - y) / std::max(1, n));
    int x = std::max(4, (w - (int)widest * kCharW) / 2);
    for (auto& [d, e] : lines) {
        p.text(x, y, d, 0xFF00FF);
        p.text(x + (int)d.size() * kCharW, y, ": " + e, 0xFFFFFF);
        y += line_h;
    }
    return p;
}

static GLuint g_ov_prog = 0, g_ov_vao = 0, g_ov_vbo = 0, g_ov_icon = 0, g_ov_panel = 0;
static uint64_t g_ov_panel_key = 0;
static GLuint ov_upload(GLuint tex, const Pixels& p) {
    if (!tex) glGenTextures(1, &tex);
    GLint row = 0, align = 4, pbo = 0;
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, p.w, p.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, p.px.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row);
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)pbo);
    return tex;
}

// Draws the touch overlay onto the back buffer [bb] for the frame in g_building (before it goes to the screen).
static void draw_touch_overlay(Texture* bb) {
    if (!g_touch_mode || (g_building.prompts.empty() && !g_building.controls_target)) return;
    if (!g_ov_prog) {
        GLuint vs = compile(GL_VERTEX_SHADER, "#version 300 es\nin vec2 p;\nin vec2 t;\nout vec2 v;\nvoid main() { v = t; gl_Position = vec4(p, 0.0, 1.0); }\n");
        GLuint fs = compile(GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float;\nuniform sampler2D s;\nin vec2 v;\nout vec4 o;\nvoid main() { o = texture(s, v); }\n");
        g_ov_prog = glCreateProgram();
        glAttachShader(g_ov_prog, vs); glAttachShader(g_ov_prog, fs);
        glBindAttribLocation(g_ov_prog, 0, "p"); glBindAttribLocation(g_ov_prog, 1, "t");
        glLinkProgram(g_ov_prog);
        GLint ok = 0;
        glGetProgramiv(g_ov_prog, GL_LINK_STATUS, &ok);
        if (!ok) { log("touch overlay: shader didn't link"); g_touch_mode = false; return; }
        glUseProgram(g_ov_prog);
        glUniform1i(glGetUniformLocation(g_ov_prog, "s"), 0);
        glGenVertexArrays(1, &g_ov_vao);
        glGenBuffers(1, &g_ov_vbo);
        glBindVertexArray(g_ov_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_ov_vbo);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void*)0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void*)8);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        Pixels icon(11, 11);
        icon.finger(0, 0, 1);
        g_ov_icon = ov_upload(0, icon);
    }
    // quads in back buffer pixels (y down), each with its texture
    std::vector<std::pair<GLuint, std::array<float, 4>>> quads;
    if (uint64_t ct = g_building.controls_target) {
        auto sz = g_target_size.find(ct);
        if (sz != g_target_size.end()) {
            int w = (int)sz->second.first, h = (int)sz->second.second;
            // down to just above the screen's lowest prompts, which stay (with the finger)
            float cut = (float)h;
            for (auto& [t, b] : g_building.prompts) if (t == ct && b.y0 > h / 2) cut = std::min(cut, b.y0 - 3);
            int ph = std::max(1, (int)cut);
            uint64_t key = (uint64_t)w << 32 | (uint64_t)ph;
            if (key != g_ov_panel_key) {
                std::vector<std::pair<std::string, std::string>> lines;
                { std::lock_guard<std::mutex> lk(g_touch_ui_mu); lines = g_panel_lines; }
                g_ov_panel = ov_upload(g_ov_panel, controls_panel(w, ph, lines));
                g_ov_panel_key = key;
            }
            float x0 = 0, y0 = 0, x1 = (float)w, y1 = (float)ph;
            if (to_backbuffer(g_building, ct, x0, y0, x1, y1)) quads.push_back({g_ov_panel, {x0, y0, x1, y1}});
        }
    }
    for (auto& [t, b] : g_building.prompts) {
        float x0 = b.x0, y0 = b.y0, x1 = b.x1, y1 = b.y1;
        if (to_backbuffer(g_building, t, x0, y0, x1, y1)) quads.push_back({g_ov_icon, {x0, y0, x1, y1}});
    }
    if (quads.empty()) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(bb, nullptr));
    glViewport(0, 0, (GLsizei)bb->w, (GLsizei)bb->h);
    glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(1, 1, 1, 1);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBlendEquation(GL_FUNC_ADD);
    glUseProgram(g_ov_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    glBindVertexArray(g_ov_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_ov_vbo);
    // back buffer rows run top-down (row 0 is the top of the picture), as do the pictures
    float bw = (float)bb->w, bh = (float)bb->h;
    for (auto& [tex, r] : quads) {
        float X0 = r[0] / bw * 2 - 1, X1 = r[2] / bw * 2 - 1, Y0 = r[1] / bh * 2 - 1, Y1 = r[3] / bh * 2 - 1;
        float v[24] = {X0, Y0, 0, 0, X1, Y0, 1, 0, X1, Y1, 1, 1, X0, Y0, 0, 0, X1, Y1, 1, 1, X0, Y1, 0, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STREAM_DRAW);
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLES, 0, 6);
    }
    glBindVertexArray(0);
    gl_check("touch overlay");
}

// A VR game played without a headset: the picture it last gave for the left eye, shown in place of its window
static std::mutex g_vr_mu;
static uint64_t g_vr_picture = 0;
static float g_vr_part[4] = {0, 0, 1, 1};
void d3d_vr_picture(uint64_t texture, float u0, float v0, float u1, float v1) {
    Texture* t = host<Texture>(texture);
    std::lock_guard<std::mutex> lk(g_vr_mu);
    g_vr_part[0] = u0; g_vr_part[1] = v0; g_vr_part[2] = u1; g_vr_part[3] = v1;
    if (texture == g_vr_picture || !t || t->samples > 1) return;
    log("the eye's picture: %ux%u, DXGI %u, %.2f-%.2f x %.2f-%.2f of it", t->w, t->h, t->format, u0, u1, v0, v1);
    g_vr_wide = u1 - u0 < 0.75f ? t->w : 0;
    g_vr_high = t->h;
    addref(texture);
    if (g_vr_picture) com_release(g_vr_picture);
    g_vr_picture = texture;
}
// An sRGB picture on the screen, its bytes as they are (whether a blit converts them differs between drivers)
static void show_as_stored(Texture* t, float u0, float v0, float u1, float v1, int x, int y, int w, int h) {
    static GLuint prog = 0;
    static GLint part = -1;
    static std::map<EGLContext, GLuint> vaos;
    if (!prog) {
        GLuint a = compile(GL_VERTEX_SHADER, "#version 300 es\nuniform vec4 part;\nout vec2 uv;\nvoid main() {\n"
            "    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
            "    uv = mix(part.xy, part.zw, vec2(c.x, 1.0 - c.y));\n    gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);\n}\n");
        GLuint b = compile(GL_FRAGMENT_SHADER, "#version 300 es\nprecision highp float;\nuniform sampler2D pic;\nin vec2 uv;\nout vec4 o;\n"
            "void main() { o = vec4(texture(pic, uv).rgb, 1.0); }\n");
        prog = glCreateProgram();
        glAttachShader(prog, a); glAttachShader(prog, b);
        glLinkProgram(prog);
        glDeleteShader(a); glDeleteShader(b);
        part = glGetUniformLocation(prog, "part");
    }
    GLuint& vao = vaos[eglGetCurrentContext()];
    if (!vao) glGenVertexArrays(1, &vao);
    srgb_writes(false);
    glUseProgram(prog);
    glUniform4f(part, u0, v0, u1, v1);
    glBindVertexArray(vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->gl);
    glBindSampler(0, g_default_raw);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST);
    glViewport(x, y, w, h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    kgl_sc::forget();   // everything above went round the state cache
}
FN(Sc_Present) { PERF(PK_PRESENT);
    ensure_gl(true);
    SwapChain* sc = host<SwapChain>(A(0));
    Texture* bb = sc ? host<Texture>(sc->buffer) : nullptr;
    int px0 = 0, py0 = 0, pw = bb ? (int)bb->w : 0, ph = bb ? (int)bb->h : 0;   // the part of it that's shown
    if (bb && g_vr) {
        std::lock_guard<std::mutex> lk(g_vr_mu);
        if (Texture* eye = g_vr_picture ? host<Texture>(g_vr_picture) : nullptr) {
            bb = eye;
            const float* p = g_vr_part;
            px0 = (int)lroundf(std::min(p[0], p[2]) * (float)eye->w); pw = (int)lroundf(std::fabs(p[2] - p[0]) * (float)eye->w);
            py0 = (int)lroundf(std::min(p[1], p[3]) * (float)eye->h); ph = (int)lroundf(std::fabs(p[3] - p[1]) * (float)eye->h);
        }
    }
    if (d3d_tracing()) { log("trace %d: %d draws; Present %s", g_frame_no, g_trace_draws, trace_tex(bb).c_str()); g_trace_draws = 0; }
    if (bb) {
        if (!g_frame_no) log("Present: %s context, EGL draw surface %s", t_is_main_gl ? "window" : "shared",
                             eglGetCurrentSurface(EGL_DRAW) == EGL_NO_SURFACE ? "missing" : "bound");
        draw_touch_overlay(bb);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(bb, nullptr));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        int sw = kplat::surface_width(), sh = kplat::surface_height();
        // keep the game's aspect ratio, bars on the sides or top and bottom
        float s = std::min((float)sw / pw, (float)sh / ph);
        int dw = (int)(pw * s), dh = (int)(ph * s), dx = (sw - dw) / 2, dy = (sh - dh) / 2;
        glClearColor(0, 0, 0, 1);
        glColorMask(1, 1, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        // what the game drew, for the first frames: a few pixels of the back buffer and the draw count
        if (g_frame_no == 0 || g_frame_no == 30 || g_frame_no == 120 || g_frame_no == 300 || g_frame_no == 900) {
            uint8_t px[5][4] = {};
            int xs[5] = {(int)bb->w / 2, (int)bb->w / 4, (int)bb->w * 3 / 4, (int)bb->w / 2, (int)bb->w / 2};
            int ys[5] = {(int)bb->h / 2, (int)bb->h / 2, (int)bb->h / 2, (int)bb->h / 4, (int)bb->h * 3 / 4};
            for (int k = 0; k < 5; ++k) glReadPixels(xs[k], ys[k], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[k]);
            log("frame %d: %d draws, back buffer %ux%u, surface %dx%d, pixels %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x, read fb %#x",
                g_frame_no, g_draws, bb->w, bb->h, sw, sh, px[0][0], px[0][1], px[0][2], px[1][0], px[1][1], px[1][2], px[2][0], px[2][1],
                px[2][2], px[3][0], px[3][1], px[3][2], px[4][0], px[4][1], px[4][2], glCheckFramebufferStatus(GL_READ_FRAMEBUFFER));
            gl_check("reading the back buffer");
        }
        if (bb->srgb) show_as_stored(bb, (float)px0 / bb->w, (float)py0 / bb->h, (float)(px0 + pw) / bb->w, (float)(py0 + ph) / bb->h, dx, dy, dw, dh);
        else glBlitFramebuffer(px0, py0, px0 + pw, py0 + ph, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        gl_check("Present (blit to the screen)");
        if (g_track) {
            g_building.backbuffer = bb->serial; g_building.bb_w = (int)bb->w; g_building.bb_h = (int)bb->h;
            // (the screen's y runs down here, as the blit flips it)
            g_building.dx = (float)dx; g_building.dy = (float)(sh - dy - dh); g_building.dw = (float)dw; g_building.dh = (float)dh;
            { std::lock_guard<std::mutex> lk(g_shown_mu); std::swap(g_shown, g_building); }
            g_building.by_target.clear();
            g_building.prompts.clear();
            g_building.controls_target = 0;
            // KILN_TOUCH_DUMP="frame,frame,...": what's on screen at those frames
            static std::vector<int> dump_at = [] {
                std::vector<int> v;
                for (const char* p = std::getenv("KILN_TOUCH_DUMP"); p && *p;) { v.push_back((int)std::strtol(p, (char**)&p, 10)); if (*p == ',') ++p; else break; }
                return v;
            }();
            if (std::find(dump_at.begin(), dump_at.end(), g_frame_no) != dump_at.end()) {
                dump_shown(g_frame_no);
                // KILN_TOUCH_TEST="x,y;x,y": what's under those screen points
                if (const char* t = std::getenv("KILN_TOUCH_TEST")) {
                    for (const char* p = t; *p;) {
                        float tx = std::strtof(p, (char**)&p); if (*p == ',') ++p;
                        float ty = std::strtof(p, (char**)&p); if (*p == ';') ++p;
                        std::string hits;
                        for (auto& h : gm_touch_hits(tx, ty)) hits += " " + h.sprite + "[" + std::to_string(h.frame) + "]" + (h.flipped ? "m" : "");
                        log("touch test %.0f,%.0f:%s -> \"%s\"", tx, ty, hits.c_str(), gm_touch_tap(tx, ty).c_str());
                    }
                }
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        kplat::gl_swap();
        kgl_sc::forget();   // (the overlay and other parts of the app may have set GL state)
        kplat::on_frame(sc->frame++);
        ++g_frame_no;
        frame_shown();
        g_draws = 0;
    }
    user32_frame();
    ret(c, S_OK);
}
FN(Sc_GetBuffer) {
    SwapChain* sc = host<SwapChain>(A(0));
    if (!sc || !sc->buffer) { ret(c, E_FAIL); return; }
    addref(sc->buffer);
    w64(A(3), sc->buffer);
    ret(c, S_OK);
}
FN(Sc_ResizeBuffers) {
    SwapChain* sc = host<SwapChain>(A(0));
    uint32_t w = (uint32_t)A(2), h = (uint32_t)A(3), fmt = (uint32_t)A(4);
    if (!w) w = (uint32_t)screen_width();
    if (!h) h = (uint32_t)screen_height();
    if (fmt) sc->format = fmt;
    if (w == sc->w && h == sc->h && sc->buffer && host<Texture>(sc->buffer)) { ret(c, S_OK); return; }
    if (sc->buffer && host<Texture>(sc->buffer)) { drop_fbos(host<Texture>(sc->buffer)); com_release(sc->buffer); }
    sc->w = w; sc->h = h;
    sc->buffer = new_texture(w, h, sc->format, 0x28, 0, 1);
    log("swap chain resized to %ux%u", w, h);
    ret(c, S_OK);
}
FN(Sc_GetDesc) {
    SwapChain* sc = host<SwapChain>(A(0));
    uint64_t d = A(1);
    std::memset((void*)(uintptr_t)d, 0, 72);
    w32(d, sc->w); w32(d + 4, sc->h); w32(d + 8, 60); w32(d + 12, 1); w32(d + 16, sc->format);
    w32(d + 28, 1); w32(d + 36, 0x20); w32(d + 40, 2); w32(d + 56, 1);
    ret(c, S_OK);
}
FN(Sc_GetDesc1) {
    SwapChain* sc = host<SwapChain>(A(0));
    uint64_t d = A(1);
    std::memset((void*)(uintptr_t)d, 0, 48);
    w32(d, sc->w); w32(d + 4, sc->h); w32(d + 8, sc->format); w32(d + 16, 1); w32(d + 24, 0x20); w32(d + 28, 2);
    ret(c, S_OK);
}
FN(Sc_GetFullscreenState) { if (A(1)) w32(A(1), 1); if (A(2)) w64(A(2), 0); ret(c, S_OK); }
FN(Sc_GetContainingOutput) { addref(g_output); w64(A(1), g_output); ret(c, S_OK); }

// ================================================================ D3D11CreateDevice
// views' descriptions: the texture's format, as a 2D view of all its mips (the only kind made here)
static void view_desc(K64* c, uint32_t size, uint32_t dim) {
    auto* v = host<View>(A(0));
    uint64_t d = A(1);
    if (!d) return;
    std::memset((void*)(uintptr_t)d, 0, size);
    Texture* t = v ? v->tex() : nullptr;
    w32(d, t ? t->format : 0);
    w32(d + 4, dim);
    if (dim == 4) { w32(d + 8, 0); w32(d + 12, t ? t->mips : 1); }   // SRV: MostDetailedMip, MipLevels
}
FN(srv_desc) { view_desc(c, 40, 4); }   // D3D11_SRV_DIMENSION_TEXTURE2D
FN(rtv_desc) { view_desc(c, 20, 4); }   // D3D11_RTV_DIMENSION_TEXTURE2D
FN(dsv_desc) { view_desc(c, 24, 3); }   // D3D11_DSV_DIMENSION_TEXTURE2D

static void setup() {
    if (g_device) return;
    glGenSamplers(1, &g_nearest_sampler);
    glSamplerParameteri(g_nearest_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(g_nearest_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glSamplerParameteri(g_nearest_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(g_nearest_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenSamplers(1, &g_default_sampler);
    glSamplerParameteri(g_default_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(g_default_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(g_default_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    const auto IU = {"QueryInterface", "AddRef", "Release"};
    (void)IU;
#define CHILD "QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface"
    std::map<std::string, HostFn> child = {{"GetDevice", Ctx_GetDevice}};
    vt_buffer = vtable("ID3D11Buffer", {CHILD, "GetType", "SetEvictionPriority", "GetEvictionPriority", "GetDesc"},
        {{"GetDevice", Ctx_GetDevice}, {"GetType", [](K64* c) { w32(A(1), 1); }}, {"GetDesc", [](K64* c) {
            Buffer* b = host<Buffer>(A(0));
            uint64_t d = A(1);
            if (!b || !d) return;
            w32(d, b->size); w32(d + 4, b->usage); w32(d + 8, b->bind);
            w32(d + 12, b->cpu); w32(d + 16, b->misc); w32(d + 20, b->stride);
        }}});
    vt_texture = vtable("ID3D11Texture2D", {CHILD, "GetType", "SetEvictionPriority", "GetEvictionPriority", "GetDesc"},
        {{"GetDevice", Ctx_GetDevice}, {"GetType", [](K64* c) { Texture* t = host<Texture>(A(0)); w32(A(1), t ? t->dim + 1 : 3); }}, {"GetDesc", [](K64* c) {
            Texture* t = host<Texture>(A(0));
            uint64_t d = A(1);
            if (!t || !d) return;
            if (t->dim == 1) {
                std::memset((void*)(uintptr_t)d, 0, 28);
                w32(d, t->w); w32(d + 4, t->mips); w32(d + 8, t->array); w32(d + 12, t->format);
                w32(d + 16, t->usage); w32(d + 20, t->bind); w32(d + 24, t->cpu);
            } else if (t->dim == 3) {
                std::memset((void*)(uintptr_t)d, 0, 36);
                w32(d, t->w); w32(d + 4, t->h); w32(d + 8, t->array); w32(d + 12, t->mips);
                w32(d + 16, t->format); w32(d + 20, t->usage); w32(d + 24, t->bind); w32(d + 28, t->cpu);
            } else {
                std::memset((void*)(uintptr_t)d, 0, 44);
                w32(d, t->w); w32(d + 4, t->h); w32(d + 8, t->mips); w32(d + 12, t->array); w32(d + 16, t->format);
                w32(d + 20, 1); w32(d + 28, t->usage); w32(d + 32, t->bind); w32(d + 36, t->cpu); w32(d + 40, t->misc);
            }
        }}});
    auto view_get = [](K64* c) { View* v = host<View>(A(0)); addref(v->res); w64(A(1), v->res); };
    vt_srv = vtable("ID3D11ShaderResourceView", {CHILD, "GetResource", "GetDesc"}, {{"GetDevice", Ctx_GetDevice}, {"GetResource", view_get}, {"GetDesc", srv_desc}});
    vt_uav = vtable("ID3D11UnorderedAccessView", {CHILD, "GetResource", "GetDesc"}, {{"GetDevice", Ctx_GetDevice}, {"GetResource", view_get}});
    vt_rtv = vtable("ID3D11RenderTargetView", {CHILD, "GetResource", "GetDesc"}, {{"GetDevice", Ctx_GetDevice}, {"GetResource", view_get}, {"GetDesc", rtv_desc}});
    vt_dsv = vtable("ID3D11DepthStencilView", {CHILD, "GetResource", "GetDesc"}, {{"GetDevice", Ctx_GetDevice}, {"GetResource", view_get}, {"GetDesc", dsv_desc}});
    vt_blend = vtable("ID3D11BlendState", {CHILD, "GetDesc"}, child);
    vt_depth = vtable("ID3D11DepthStencilState", {CHILD, "GetDesc"}, child);
    vt_raster = vtable("ID3D11RasterizerState", {CHILD, "GetDesc"}, child);
    vt_sampler = vtable("ID3D11SamplerState", {CHILD, "GetDesc"}, child);
    vt_layout = vtable("ID3D11InputLayout", {CHILD}, child);
    vt_vs = vtable("ID3D11VertexShader", {CHILD}, child);
    vt_ps = vtable("ID3D11PixelShader", {CHILD}, child);
    vt_query = vtable("ID3D11Query", {CHILD, "GetDataSize", "GetDesc"}, {{"GetDevice", Ctx_GetDevice}, {"GetDataSize", [](K64* c) { ret(c, 8); }}});

    uint64_t vt_ctx = vtable("ID3D11DeviceContext", {CHILD,
        "VSSetConstantBuffers", "PSSetShaderResources", "PSSetShader", "PSSetSamplers", "VSSetShader", "DrawIndexed", "Draw", "Map",
        "Unmap", "PSSetConstantBuffers", "IASetInputLayout", "IASetVertexBuffers", "IASetIndexBuffer", "DrawIndexedInstanced",
        "DrawInstanced", "GSSetConstantBuffers", "GSSetShader", "IASetPrimitiveTopology", "VSSetShaderResources", "VSSetSamplers",
        "Begin", "End", "GetData", "SetPredication", "GSSetShaderResources", "GSSetSamplers", "OMSetRenderTargets",
        "OMSetRenderTargetsAndUnorderedAccessViews", "OMSetBlendState", "OMSetDepthStencilState", "SOSetTargets", "DrawAuto",
        "DrawIndexedInstancedIndirect", "DrawInstancedIndirect", "Dispatch", "DispatchIndirect", "RSSetState", "RSSetViewports",
        "RSSetScissorRects", "CopySubresourceRegion", "CopyResource", "UpdateSubresource", "CopyStructureCount",
        "ClearRenderTargetView", "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat", "ClearDepthStencilView",
        "GenerateMips", "SetResourceMinLOD", "GetResourceMinLOD", "ResolveSubresource", "ExecuteCommandList", "HSSetShaderResources",
        "HSSetShader", "HSSetSamplers", "HSSetConstantBuffers", "DSSetShaderResources", "DSSetShader", "DSSetSamplers",
        "DSSetConstantBuffers", "CSSetShaderResources", "CSSetUnorderedAccessViews", "CSSetShader", "CSSetSamplers",
        "CSSetConstantBuffers", "VSGetConstantBuffers", "PSGetShaderResources", "PSGetShader", "PSGetSamplers", "VSGetShader",
        "PSGetConstantBuffers", "IAGetInputLayout", "IAGetVertexBuffers", "IAGetIndexBuffer", "GSGetConstantBuffers", "GSGetShader",
        "IAGetPrimitiveTopology", "VSGetShaderResources", "VSGetSamplers", "GetPredication", "GSGetShaderResources", "GSGetSamplers",
        "OMGetRenderTargets", "OMGetRenderTargetsAndUnorderedAccessViews", "OMGetBlendState", "OMGetDepthStencilState",
        "SOGetTargets", "RSGetState", "RSGetViewports", "RSGetScissorRects", "HSGetShaderResources", "HSGetShader", "HSGetSamplers",
        "HSGetConstantBuffers", "DSGetShaderResources", "DSGetShader", "DSGetSamplers", "DSGetConstantBuffers",
        "CSGetShaderResources", "CSGetUnorderedAccessViews", "CSGetShader", "CSGetSamplers", "CSGetConstantBuffers", "ClearState",
        "Flush", "GetType", "GetContextFlags", "FinishCommandList",
        // ID3D11DeviceContext1
        "CopySubresourceRegion1", "UpdateSubresource1", "DiscardResource", "DiscardView", "VSSetConstantBuffers1",
        "HSSetConstantBuffers1", "DSSetConstantBuffers1", "GSSetConstantBuffers1", "PSSetConstantBuffers1", "CSSetConstantBuffers1"},
        {{"GetDevice", Ctx_GetDevice}, {"VSSetConstantBuffers", Ctx_VSSetConstantBuffers}, {"PSSetShaderResources", Ctx_PSSetShaderResources},
         {"PSSetShader", Ctx_PSSetShader}, {"PSSetSamplers", Ctx_PSSetSamplers}, {"VSSetShader", Ctx_VSSetShader},
         {"DrawIndexed", Ctx_DrawIndexed}, {"Draw", Ctx_Draw}, {"Map", Ctx_Map}, {"Unmap", Ctx_Unmap},
         {"PSSetConstantBuffers", Ctx_PSSetConstantBuffers}, {"IASetInputLayout", Ctx_IASetInputLayout},
         {"IASetVertexBuffers", Ctx_IASetVertexBuffers}, {"IASetIndexBuffer", Ctx_IASetIndexBuffer},
         {"DrawIndexedInstanced", Ctx_DrawIndexedInstanced}, {"DrawInstanced", Ctx_DrawInstanced},
         {"GSSetConstantBuffers", ReturnZero}, {"GSSetShader", Ctx_GSSetShader}, {"GSSetShaderResources", ReturnZero}, {"GSSetSamplers", ReturnZero},
         {"IASetPrimitiveTopology", Ctx_IASetPrimitiveTopology}, {"VSSetShaderResources", Ctx_VSSetShaderResources},
         {"VSSetSamplers", Ctx_VSSetSamplers}, {"Begin", Ctx_Begin}, {"End", Ctx_End}, {"GetData", Ctx_GetData},
         {"OMSetRenderTargets", Ctx_OMSetRenderTargets}, {"OMSetRenderTargetsAndUnorderedAccessViews", Ctx_OMSetRenderTargets},
         {"OMSetBlendState", Ctx_OMSetBlendState},
         {"OMSetDepthStencilState", Ctx_OMSetDepthStencilState}, {"OMGetDepthStencilState", Ctx_OMGetDepthStencilState}, {"RSSetState", Ctx_RSSetState}, {"RSSetViewports", Ctx_RSSetViewports},
         {"RSSetScissorRects", Ctx_RSSetScissorRects}, {"CopySubresourceRegion", Ctx_CopySubresourceRegion},
         {"CopyResource", Ctx_CopyResource}, {"UpdateSubresource", Ctx_UpdateSubresource},
         {"CopyStructureCount", ReturnZero}, {"ResolveSubresource", ReturnZero},
         {"DrawIndexedInstancedIndirect", ReturnZero}, {"DrawInstancedIndirect", ReturnZero},
         {"Dispatch", Ctx_Dispatch}, {"DispatchIndirect", ReturnZero},
         {"ClearRenderTargetView", Ctx_ClearRenderTargetView}, {"ClearDepthStencilView", Ctx_ClearDepthStencilView},
         {"ClearUnorderedAccessViewUint", Ctx_ClearUnorderedAccessViewUint}, {"ClearUnorderedAccessViewFloat", Ctx_ClearUnorderedAccessViewFloat},
         {"GenerateMips", Ctx_GenerateMips}, {"HSSetShader", ReturnZero}, {"DSSetShader", ReturnZero}, {"CSSetShader", Ctx_CSSetShader},
         {"HSSetShaderResources", ReturnZero}, {"DSSetShaderResources", ReturnZero}, {"CSSetShaderResources", Ctx_CSSetShaderResources},
         {"HSSetSamplers", ReturnZero}, {"DSSetSamplers", ReturnZero}, {"CSSetSamplers", Ctx_CSSetSamplers},
         {"HSSetConstantBuffers", ReturnZero}, {"DSSetConstantBuffers", ReturnZero}, {"CSSetConstantBuffers", Ctx_CSSetConstantBuffers},
         {"CSSetUnorderedAccessViews", Ctx_CSSetUnorderedAccessViews}, {"SOSetTargets", Ctx_SOSetTargets}, {"SetPredication", ReturnZero},
         {"OMGetRenderTargets", Ctx_OMGetRenderTargets}, {"ClearState", Ctx_ClearState}, {"Flush", Ctx_Flush},
         {"GetType", Ctx_GetType}, {"GetContextFlags", ReturnZero}, {"VSSetConstantBuffers1", Ctx_VSSetConstantBuffers1},
         {"PSSetConstantBuffers1", Ctx_PSSetConstantBuffers1}, {"CSSetConstantBuffers1", Ctx_CSSetConstantBuffers1}, {"DiscardResource", ReturnZero}, {"DiscardView", ReturnZero}});
    uint64_t vt_dev = vtable("ID3D11Device", {"QueryInterface", "AddRef", "Release",
        "CreateBuffer", "CreateTexture1D", "CreateTexture2D", "CreateTexture3D", "CreateShaderResourceView",
        "CreateUnorderedAccessView", "CreateRenderTargetView", "CreateDepthStencilView", "CreateInputLayout", "CreateVertexShader",
        "CreateGeometryShader", "CreateGeometryShaderWithStreamOutput", "CreatePixelShader", "CreateHullShader", "CreateDomainShader",
        "CreateComputeShader", "CreateClassLinkage", "CreateBlendState", "CreateDepthStencilState", "CreateRasterizerState",
        "CreateSamplerState", "CreateQuery", "CreatePredicate", "CreateCounter", "CreateDeferredContext", "OpenSharedResource",
        "CheckFormatSupport", "CheckMultisampleQualityLevels", "CheckCounterInfo", "CheckCounter", "CheckFeatureSupport",
        "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "GetFeatureLevel", "GetCreationFlags",
        "GetDeviceRemovedReason", "GetImmediateContext", "SetExceptionMode", "GetExceptionMode"},
        {{"CreateBuffer", Dev_CreateBuffer}, {"CreateTexture1D", Dev_CreateTexture1D},
         {"CreateTexture2D", Dev_CreateTexture2D}, {"CreateTexture3D", Dev_CreateTexture3D},
         {"CreateShaderResourceView", Dev_CreateShaderResourceView}, {"CreateUnorderedAccessView", Dev_CreateUnorderedAccessView},
         {"CreateRenderTargetView", Dev_CreateRenderTargetView},
         {"CreateDepthStencilView", Dev_CreateDepthStencilView}, {"CreateInputLayout", Dev_CreateInputLayout},
         {"CreateVertexShader", Dev_CreateVertexShader}, {"CreatePixelShader", Dev_CreatePixelShader},
         {"CreateGeometryShader", Dev_CreateDummyShader}, {"CreateGeometryShaderWithStreamOutput", Dev_CreateGeometryShaderWithSO},
         {"CreateHullShader", Dev_CreateDummyShader}, {"CreateDomainShader", Dev_CreateDummyShader},
         {"CreateComputeShader", Dev_CreateComputeShader},
         {"CreateBlendState", Dev_CreateBlendState}, {"CreateDepthStencilState", Dev_CreateDepthStencilState},
         {"CreateRasterizerState", Dev_CreateRasterizerState}, {"CreateSamplerState", Dev_CreateSamplerState},
         {"CreateQuery", Dev_CreateQuery}, {"CheckFormatSupport", Dev_CheckFormatSupport},
         {"CheckMultisampleQualityLevels", Dev_CheckMultisampleQualityLevels}, {"CheckFeatureSupport", Dev_CheckFeatureSupport},
         {"GetFeatureLevel", Dev_GetFeatureLevel}, {"GetCreationFlags", Dev_GetCreationFlags},
         {"GetDeviceRemovedReason", Dev_GetDeviceRemovedReason}, {"GetImmediateContext", Dev_GetImmediateContext},
         {"SetExceptionMode", ReturnSOK}, {"GetExceptionMode", ReturnZero}});
#define DXOBJ "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData", "GetParent"
    uint64_t vt_dxdev = vtable("IDXGIDevice", {DXOBJ, "GetAdapter", "CreateSurface", "QueryResourceResidency", "SetGPUThreadPriority",
        "GetGPUThreadPriority", "SetMaximumFrameLatency", "GetMaximumFrameLatency"},
        {{"GetParent", Obj_GetParent}, {"GetAdapter", DxDev_GetAdapter}, {"SetGPUThreadPriority", ReturnSOK},
         {"GetGPUThreadPriority", [](K64* c) { if (A(1)) w32(A(1), 0); ret(c, S_OK); }},
         {"SetMaximumFrameLatency", DxDev_SetMaximumFrameLatency}, {"GetMaximumFrameLatency", DxDev_GetMaximumFrameLatency}});
    uint64_t vt_adp = vtable("IDXGIAdapter", {DXOBJ, "EnumOutputs", "GetDesc", "CheckInterfaceSupport", "GetDesc1"},
        {{"GetParent", Obj_GetParent}, {"EnumOutputs", Adp_EnumOutputs}, {"GetDesc", Adp_GetDesc},
         {"CheckInterfaceSupport", Adp_CheckInterfaceSupport}, {"GetDesc1", Adp_GetDesc1}});
    uint64_t vt_out = vtable("IDXGIOutput", {DXOBJ, "GetDesc", "GetDisplayModeList", "FindClosestMatchingMode", "WaitForVBlank",
        "TakeOwnership", "ReleaseOwnership", "GetGammaControlCapabilities", "SetGammaControl", "GetGammaControl",
        "SetDisplaySurface", "GetDisplaySurfaceData", "GetFrameStatistics"},
        {{"GetParent", Obj_GetParent}, {"GetDesc", Out_GetDesc}, {"GetDisplayModeList", Out_GetDisplayModeList},
         {"FindClosestMatchingMode", Out_FindClosestMatchingMode}, {"WaitForVBlank", Out_WaitForVBlank},
         {"TakeOwnership", ReturnSOK}, {"ReleaseOwnership", ReturnZero}});
    uint64_t vt_fac = vtable("IDXGIFactory", {DXOBJ, "EnumAdapters", "MakeWindowAssociation", "GetWindowAssociation",
        "CreateSwapChain", "CreateSoftwareAdapter", "EnumAdapters1", "IsCurrent", "IsWindowedStereoEnabled",
        "CreateSwapChainForHwnd", "CreateSwapChainForCoreWindow", "GetSharedResourceAdapterLuid", "RegisterStereoStatusWindow",
        "RegisterStereoStatusEvent", "UnregisterStereoStatus", "RegisterOcclusionStatusWindow", "RegisterOcclusionStatusEvent",
        "UnregisterOcclusionStatus", "CreateSwapChainForComposition"},
        {{"GetParent", Obj_GetParent}, {"EnumAdapters", Fac_EnumAdapters}, {"MakeWindowAssociation", ReturnSOK},
         {"CreateSwapChain", Fac_CreateSwapChain}, {"EnumAdapters1", Fac_EnumAdapters}, {"IsCurrent", Fac_IsCurrent},
         {"IsWindowedStereoEnabled", ReturnZero}, {"CreateSwapChainForHwnd", Fac_CreateSwapChainForHwnd}});
    vt_swapchain = vtable("IDXGISwapChain", {DXOBJ, "GetDevice", "Present", "GetBuffer", "SetFullscreenState", "GetFullscreenState",
        "GetDesc", "ResizeBuffers", "ResizeTarget", "GetContainingOutput", "GetFrameStatistics", "GetLastPresentCount",
        "GetDesc1", "GetFullscreenDesc", "GetHwnd", "GetCoreWindow", "Present1", "IsTemporaryMonoSupported",
        "GetRestrictToOutput", "SetBackgroundColor", "GetBackgroundColor", "SetRotation", "GetRotation"},
        {{"GetParent", Obj_GetParent}, {"GetDevice", [](K64* c) { addref(g_device); w64(A(2), g_device); ret(c, S_OK); }},
         {"Present", Sc_Present}, {"GetBuffer", Sc_GetBuffer}, {"SetFullscreenState", ReturnSOK},
         {"GetFullscreenState", Sc_GetFullscreenState}, {"GetDesc", Sc_GetDesc}, {"ResizeBuffers", Sc_ResizeBuffers},
         {"ResizeTarget", ReturnSOK}, {"GetContainingOutput", Sc_GetContainingOutput}, {"GetDesc1", Sc_GetDesc1},
         {"Present1", Sc_Present}, {"GetLastPresentCount", [](K64* c) { if (A(1)) w32(A(1), 0); ret(c, S_OK); }}});
#undef CHILD
#undef DXOBJ
    g_device = wrap(new Device, vt_dev);
    g_context = wrap(new Context, vt_ctx);
    g_dxgi_device = wrap(new DxgiDevice, vt_dxdev);
    g_adapter = wrap(new Adapter, vt_adp);
    g_factory = wrap(new Factory, vt_fac);
    g_output = wrap(new Output, vt_out);
}

// The DXVK renderer (k64_dxvk.cpp): the game's device, factory and everything made from them come from DXVK instead
static bool to_dxvk(K64* c, const char* name) {
    if (!dxvk_enabled()) return false;
    void* fn = dxvk_symbol(name);
    if (!fn) { log("DXVK has no %s", name); ret(c, E_FAIL); return true; }
    dxvk_call(c, (uint64_t)(uintptr_t)fn);
    log("%s (DXVK): %#x", name, (uint32_t)c->r[0]);
    return true;
}
FN(D3D11CreateDevice) {
    if (to_dxvk(c, "D3D11CreateDevice")) return;
    screen_width();   // the GL context exists once the window does; make sure of it
    {
        std::lock_guard<std::mutex> lk(g_gl_ctx_mu);
        if (!t_has_gl && !g_main_ctx_bound) {
            g_main_ctx_bound = true;
            t_has_gl = true;
            t_is_main_gl = true;
        }
    }
    setup();
    uint64_t pdev = A(7), plevel = A(8), pctx = A(9);
    if (pdev) { addref(g_device); w64(pdev, g_device); }
    if (plevel) w32(plevel, 0xb000);
    if (pctx) { addref(g_context); w64(pctx, g_context); }
    log("D3D11 device created (OpenGL ES %s)", (const char*)glGetString(GL_VERSION));
    static bool checked = false;
    if (!checked) {
        checked = true;
        check_bc_support();
        if (g_srgb) {
            glGenSamplers(1, &g_default_raw);
            glSamplerParameteri(g_default_raw, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glSamplerParameteri(g_default_raw, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(g_default_raw, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(g_default_raw, KGL_TEXTURE_SRGB_DECODE, KGL_SKIP_DECODE);
        }
    }
    ret(c, S_OK);
}
FN(D3D11CreateDeviceAndSwapChain) {
    if (to_dxvk(c, "D3D11CreateDeviceAndSwapChain")) return;
    log("D3D11CreateDeviceAndSwapChain is only supported with the DXVK renderer");
    ret(c, E_FAIL);
}
FN(CreateDXGIFactory) {
    if (to_dxvk(c, "CreateDXGIFactory1")) return;
    screen_width();
    setup();
    uint64_t q = com_host<D3DObj>(g_factory)->query(m32(A(0)));
    if (!q) { log("CreateDXGIFactory: unsupported GUID {%08x-...}", m32(A(0))); w64(A(1), 0); ret(c, E_NOINTERFACE); return; }
    addref(q);
    w64(A(1), q);
    ret(c, S_OK);
}
FN(CreateDXGIFactory2) {
    // (flags, riid, out)
    if (to_dxvk(c, "CreateDXGIFactory2")) return;
    screen_width();
    setup();
    addref(g_factory);
    w64(A(2), g_factory);
    ret(c, S_OK);
}

void register_d3d11() {
    reg_import("d3d11.dll", "D3D11CreateDevice", D3D11CreateDevice);
    reg_import("d3d11.dll", "D3D11CreateDeviceAndSwapChain", D3D11CreateDeviceAndSwapChain);
    reg_import("dxgi.dll", "CreateDXGIFactory", CreateDXGIFactory);
    reg_import("dxgi.dll", "CreateDXGIFactory1", CreateDXGIFactory);
    reg_import("dxgi.dll", "CreateDXGIFactory2", CreateDXGIFactory2);
}

} // namespace k64
