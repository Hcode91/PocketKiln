// PocketKiln runtime - Direct3D 10 and DXGI on OpenGL ES 3, for 32-bit games (Devil May Cry 4 Special Edition).
//
// Built like the 64-bit runtime's Direct3D 11 (runtime64/k64_d3d11.cpp), with Direct3D 10's interfaces: the device
// draws itself (there's no device context), resources map themselves, and a few structures differ (blend
// descriptions, viewports in integers). Shaders are shader model 4 bytecode, translated to GLSL by the same translator
// (runtime64/k64_dxbc.cpp).
//
// Guest memory: everything the game reads or writes through a pointer (mapped buffers, staging textures) lives in
// guest memory, so buffers keep their data there.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"
#include "platform.h"
#include "k64_dxbc.h"

#include <EGL/egl.h>
#include <sys/stat.h>
#include <atomic>
#include <cstdarg>
#include <GLES3/gl3.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "perf_flags.h"
#include "gl_state_cache.h"   // last: its macros apply to every GL state call below
#include "gl_bc_decode.h"    // BC1-5 decoded by a shader where the driver takes none (after the cache: its calls go through it)

namespace krt {

using k64::DxbcShader;
using k64::DxbcSigElem;
using k64::dxbc_translate;
using k64::dxbc_varying;

void com_addref_obj(uint32_t obj);   // rt_core.cpp

#define A(n) arg(c, n)

// Frame capture (the app's "Capture a frame", or KILN_D10LOG + KILN_D10DUMPDIR on the desktop): one frame traced
// draw by draw. On a capture, everything the trace logs goes to <dir>/trace.txt instead of the game log, with each
// draw's render target as a small picture and every shader's GLSL, so a GPU's own way of going wrong can be seen.
static std::atomic<int> g_cap_state{0};   // 1 asked for, 2 capturing g_cap_frame
static std::string g_cap_dir;
static std::mutex g_cap_mutex;
static int g_cap_frame = -1;
static FILE* g_cap_log = nullptr;
static void d10_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void d10_log(const char* fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    std::string buf(n > 0 ? (size_t)n : 0, '\0');
    if (n > 0) vsnprintf(&buf[0], (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    if (g_cap_log) { fputs(buf.c_str(), g_cap_log); fputc('\n', g_cap_log); return; }
    log("%s", buf.c_str());
}
#define log d10_log
// where a traced frame's pictures and shaders go: the capture's folder, or KILN_D10DUMPDIR on the desktop
static const char* dump_dir() {
    if (g_cap_log) return g_cap_dir.c_str();
    return kiln_switch("KILN_D10DUMPDIR");
}
static int g_dump_k = 0, g_float_k = 0;
// Draw timing for the perf report: CPU time on the drawing thread per shader pair (setting up, then the draw call
// itself), and how often costly things happen (a texture's level range changed, a buffer orphaned, a program switch)
struct DrawCost { double prep = 0, call = 0; uint32_t n = 0; };
static std::unordered_map<uint64_t, DrawCost> g_draw_cost;
static uint32_t g_n_levels = 0, g_n_orphans = 0, g_n_programs = 0;
static double g_t_orphan = 0, g_t_upload = 0;   // time making fresh buffer storage, and uploading buffer data
static uint64_t g_upload_bytes = 0;
// Streaming: the part of a dynamic buffer a draw uses goes into a small GL buffer of its own, filled with
// glBufferData (fresh storage) from a ring of names. Writing into the game's buffer itself, which earlier draws of
// the frame still use, made the phone's driver wait for the GPU: ~3 ms a frame for 1 KB of data.
static GLuint g_stream[2048];
static uint32_t g_stream_next = 0, g_n_streams = 0;
static double g_t_stream = 0;
static uint64_t g_stream_bytes = 0;
// The "Streamed vertex data in one buffer" switch: one persistently mapped buffer (GL_EXT_buffer_storage) in three
// parts, as the Direct3D 9 renderer has for its UP draws. Data is copied straight in; a part is used again only once
// a fence says the GPU has finished with it. Without the extension the switch does nothing.
static constexpr uint32_t k_ring_part = 16u << 20;
struct D10Ring { GLuint buf = 0; uint8_t* ptr = nullptr; uint32_t cur = 0, off = 0; GLsync fence[3] = {}; bool tried = false; };
static D10Ring g_ring;
static bool ring_ready() {
    if (g_ring.ptr) return true;
    if (g_ring.tried || !kplat::perf(kplat::PERF_STREAM_RING)) return false;
    g_ring.tried = true;
    typedef void (*PFN_BufferStorage)(GLenum, GLsizeiptr, const void*, GLbitfield);
    PFN_BufferStorage storage = nullptr;
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i)
        if (const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i))
            if (!std::strcmp(e, "GL_EXT_buffer_storage")) storage = (PFN_BufferStorage)eglGetProcAddress("glBufferStorageEXT");
    if (!storage) { log("streamed data: no GL_EXT_buffer_storage, so the one-buffer switch does nothing here"); return false; }
    const GLbitfield fl = GL_MAP_WRITE_BIT | 0x0040 | 0x0080;   // + GL_MAP_PERSISTENT_BIT_EXT, GL_MAP_COHERENT_BIT_EXT
    glGenBuffers(1, &g_ring.buf);
    glBindBuffer(GL_ARRAY_BUFFER, g_ring.buf);
    storage(GL_ARRAY_BUFFER, (GLsizeiptr)k_ring_part * 3, nullptr, fl);
    g_ring.ptr = (uint8_t*)glMapBufferRange(GL_ARRAY_BUFFER, 0, (GLsizeiptr)k_ring_part * 3, fl);
    log("streamed data: %s", g_ring.ptr ? "one mapped buffer (3 x 16 MB)" : "mapping failed, separate buffers as before");
    return g_ring.ptr != nullptr;
}
static void ring_next() {   // on to the next part, once the GPU is done with it
    if (!g_ring.ptr) return;
    if (g_ring.fence[g_ring.cur]) glDeleteSync(g_ring.fence[g_ring.cur]);
    g_ring.fence[g_ring.cur] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    g_ring.cur = (g_ring.cur + 1) % 3;
    g_ring.off = 0;
    if (GLsync f = g_ring.fence[g_ring.cur]) {
        glClientWaitSync(f, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(f);
        g_ring.fence[g_ring.cur] = nullptr;
    }
}
// Puts n bytes where a draw can use them and binds that buffer to target; *at is where they start in it
static GLuint stream_upload(GLenum target, const void* p, size_t n, size_t* at) {
    *at = 0;
    // (a part only changes at Present, so no draw's data is split across a fence; a frame that fills its part uses
    // separate buffers for the rest of the frame)
    uint32_t off = (g_ring.off + 255u) & ~255u;
    if (ring_ready() && off + n <= k_ring_part) {
        double t0 = now_seconds();
        std::memcpy(g_ring.ptr + (size_t)g_ring.cur * k_ring_part + off, p, n);
        g_ring.off = off + (uint32_t)n;
        *at = (size_t)g_ring.cur * k_ring_part + off;
        glBindBuffer(target, g_ring.buf);
        g_t_stream += now_seconds() - t0;
        g_stream_bytes += n;
        ++g_n_streams;
        return g_ring.buf;
    }
    double t0 = now_seconds();
    if (!g_stream[0]) glGenBuffers(2048, g_stream);
    GLuint b = g_stream[g_stream_next++ & 2047];
    glBindBuffer(target, b);
    glBufferData(target, (GLsizeiptr)n, p, GL_STREAM_DRAW);
    g_t_stream += now_seconds() - t0;
    g_stream_bytes += n;
    ++g_n_streams;
    return b;
}
// glDrawElementsBaseVertex (OpenGL ES 3.2), looked up so the app still starts on 3.1 drivers; without it indexed
// draws don't stream
typedef void (*PFN_DrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLint);
typedef void (*PFN_DrawElementsInstancedBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLsizei, GLint);
static PFN_DrawElementsBaseVertex p_draw_bv = nullptr;
static PFN_DrawElementsInstancedBaseVertex p_draw_ibv = nullptr;
static size_t g_vshift = 0;   // set by prepare: vertices the streamed draw's numbering starts at
static double g_stage[4];   // setup time: program/targets/state, constants, textures, vertex inputs
static GLuint g_cur_program = 0;   // the program in use (set wherever glUseProgram is called)
static std::vector<uint64_t> g_shown_shaders;

static constexpr uint32_t S_OK = 0, E_FAIL = 0x80004005u, E_INVALIDARG = 0x80070057u, E_NOINTERFACE = 0x80004002u,
                          E_NOTIMPL = 0x80004001u, DXGI_ERROR_NOT_FOUND = 0x887A0002u;

static int g_gl_errors = 0, g_draws = 0, g_frame_no = 0;
// KILN_D10LOG=<frame>: logs that frame's draws, clears, copies and render targets
static bool tracing() {
    static const char* v = kiln_switch("KILN_D10LOG");
    static const int at = v ? atoi(v) : -1;
    return g_frame_no == at || (g_cap_log && g_frame_no >= g_cap_frame && g_frame_no <= g_cap_frame + 1);
}
// glGetError makes a phone's driver (which works on its own thread) catch up with every call made so far, so after
// draws and clears it's only asked in a traced frame; Present asks once a frame
static void gl_check(const char* what, bool always = true) {
    if (!always && !tracing()) return;
    GLenum e;
    while ((e = glGetError()) != GL_NO_ERROR)
        if (g_gl_errors++ < 25) log("GL error %#x after %s (frame %d)", e, what, g_frame_no);
}

// ================================================================ objects
// Every interface is a guest COM object whose host object is one of these; a resource's interfaces (ID3D10Texture2D,
// IDXGISurface...) all answer with the same object.
struct D10Obj {
    uint32_t com = 0;
    virtual ~D10Obj() = default;
    virtual bool is(uint32_t d1) const { return d1 == 0; }   // by the IID's first 32 bits; 0 is IUnknown
};
template <typename T> static T* H(uint32_t obj) { return obj ? dynamic_cast<T*>((D10Obj*)com_host(obj)) : nullptr; }
static void addref(uint32_t o) { if (o) com_addref_obj(o); }
// A Direct3D 11 game's objects are the same host objects with Direct3D 11 interfaces (end of the file)
static bool g_d3d11 = false;
static ComClass& cls_for(ComClass& cls);
static uint32_t iid10(uint32_t d1);
static uint32_t wrap(D10Obj* o, ComClass& cls) { o->com = com_new(cls_for(cls), o); return o->com; }

// IUnknown: QueryInterface answers for the interfaces the object is; Release frees the host object at zero
static void D10_QueryInterface(KCpu* c) {
    D10Obj* o = (D10Obj*)com_host(A(0));
    uint32_t d1 = iid10(A(1) ? rd32(A(1)) : 0);
    if (o && o->is(d1)) { addref(A(0)); if (A(2)) wr32(A(2), A(0)); ret(c, 3, S_OK); return; }
    if (A(2)) wr32(A(2), 0);
    ret(c, 3, E_NOINTERFACE);
}
static void free_host(D10Obj* o);   // below: deletes now on the GL thread, at the next Present otherwise
static void D10_Release(KCpu* c) {
    uint32_t obj = A(0);
    com_release(c);   // pops the argument and leaves the count in eax
    if (c->eax == 0) {
        if (D10Obj* o = (D10Obj*)com_host(obj)) { com_set_host(obj, nullptr); free_host(o); }
    }
}
static void D10_GetPrivateData(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 4, DXGI_ERROR_NOT_FOUND); }
static void D10_SetPrivateData(KCpu* c) { ret(c, 4, S_OK); }
static void D10_SetPrivateDataInterface(KCpu* c) { ret(c, 3, S_OK); }

// ================================================================ formats (DXGI_FORMAT)
// norm16: 16-bit unsigned normalised channels (n of them), which OpenGL ES 3 only has with EXT_texture_norm16;
// without it they're half floats, converted when uploaded
struct Fmt { GLenum internal, format, type; int bpp; bool bgra, depth, stencil, alpha_only; int bc; bool gpu_bc; int norm16; };
static bool g_has_s3tc = false, g_has_rgtc = false, g_has_norm16 = false, g_float_linear = false;
static void check_bc_support() {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i) {
        const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (!e) continue;
        if (!std::strcmp(e, "GL_EXT_texture_compression_s3tc")) g_has_s3tc = true;
        if (!std::strcmp(e, "GL_EXT_texture_compression_rgtc")) g_has_rgtc = true;
        if (!std::strcmp(e, "GL_EXT_texture_norm16")) g_has_norm16 = true;
        if (!std::strcmp(e, "GL_OES_texture_float_linear")) g_float_linear = !kiln_switch("KILN_D10NOFLOATLINEAR");
    }
    log("block-compressed textures: BC1-3 %s, BC4-5 %s; 16-bit normalised textures %s; 32-bit float textures %s",
        g_has_s3tc ? "on the GPU" : "decoded on the CPU", g_has_rgtc ? "on the GPU" : "decoded on the CPU",
        g_has_norm16 ? "as they are" : "as half floats", g_float_linear ? "filtered" : "unfiltered");
}
static GLenum gpu_bc_format(uint32_t f) {
    if (g_has_s3tc) {
        if (f >= 70 && f <= 72) return 0x83F1;
        if (f >= 73 && f <= 75) return 0x83F2;
        if (f >= 76 && f <= 78) return 0x83F3;
    }
    if (g_has_rgtc) {
        if (f == 79 || f == 80) return 0x8DBB;
        if (f == 81) return 0x8DBC;
        if (f == 82 || f == 83) return 0x8DBD;
        if (f == 84) return 0x8DBE;
    }
    return 0;
}
static bool format_of(uint32_t f, Fmt& o) {
    o = {};
    switch (f) {
    case 27: case 28: case 29: case 30: case 31: case 32: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; return true;
    case 87: case 88: case 90: case 91: case 92: case 93: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, true}; return true;
    case 9: case 10: o = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8}; return true;
    case 1: case 2: o = {GL_RGBA32F, GL_RGBA, GL_FLOAT, 16}; return true;
    case 15: case 16: o = {GL_RG32F, GL_RG, GL_FLOAT, 8}; return true;
    case 33: case 34: o = {GL_RG16F, GL_RG, GL_HALF_FLOAT, 4}; return true;
    case 26: o = {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, 4}; return true;
    case 41: case 43: o = {GL_R32F, GL_RED, GL_FLOAT, 4}; return true;
    case 53: case 54: o = {GL_R16F, GL_RED, GL_HALF_FLOAT, 2}; return true;
    case 56: case 57: o = {0x822A, GL_RED, GL_UNSIGNED_SHORT, 2}; o.norm16 = 1; return true;          // R16_UNORM
    case 35: case 36: o = {0x822C, GL_RG, GL_UNSIGNED_SHORT, 4}; o.norm16 = 2; return true;           // R16G16_UNORM
    case 11: case 12: o = {0x805B, GL_RGBA, GL_UNSIGNED_SHORT, 8}; o.norm16 = 4; return true;         // R16G16B16A16_UNORM
    case 61: case 60: case 62: o = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1}; return true;
    case 65: o = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, false, false, false, true}; return true;
    case 48: case 49: o = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2}; return true;
    case 23: case 24: o = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4}; return true;
    case 44: case 45: case 46: case 47: o = {GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 4, false, true, true}; return true;
    case 39: case 40: o = {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 4, false, true}; return true;
    case 55: case 52: o = {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, 2, false, true}; return true;
    case 19: case 20: case 21: case 22: o = {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 8, false, true, true}; return true;
    case 70: case 71: case 72: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 1; return true;
    case 73: case 74: case 75: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 2; return true;
    case 76: case 77: case 78: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 3; return true;
    case 79: case 80: case 81: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 4; return true;
    case 82: case 83: case 84: o = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4}; o.bc = 5; return true;
    default: return false;
    }
}
// the typeless depth formats read as textures: their depth as a float (or unorm) red channel
static uint32_t depth_read_format(uint32_t f) {
    switch (f) { case 44: case 45: case 46: case 47: return 46; case 39: case 40: case 41: return 41; case 19: case 20: case 21: return 21; default: return f; }
}
static bool format_of_tex(uint32_t f, Fmt& o) {
    if (!format_of(f, o)) return false;
    if (o.norm16 && !g_has_norm16) {
        o.internal = o.norm16 == 1 ? GL_R16F : o.norm16 == 2 ? GL_RG16F : GL_RGBA16F;
        o.type = GL_HALF_FLOAT;
    }
    if (o.bc) if (GLenum g = gpu_bc_format(f)) { o.internal = g; o.gpu_bc = true; }
    return true;
}

// ================================================================ the GL thread
// OpenGL runs on one thread: the one Direct3D 10 was started on. Games make textures and buffers on their loading
// threads too (MT Framework does), so their GL objects are made, filled and deleted on the GL thread later: when a
// draw, copy or clear first needs them, or (deletions) at the next Present.
static EGLContext g_gl_ctx = EGL_NO_CONTEXT;
static bool on_gl_thread() { return g_gl_ctx != EGL_NO_CONTEXT && eglGetCurrentContext() == g_gl_ctx; }
static std::mutex g_defer_mu;   // guards the lists below and textures' pending uploads
static std::vector<GLuint> g_dead_textures, g_dead_buffers;
static std::vector<uint64_t> g_dead_serials;   // textures whose framebuffers go
struct Texture;
struct D10Obj;
// textures with uploads made off the GL thread: applied at the next Present even if nothing draws them yet, so the
// copies don't pile up in memory (a game loads far more textures than one frame draws)
static std::vector<Texture*> g_pending_tex;
// objects released to zero off the GL thread: deleted at the next Present (a texture may be on g_pending_tex)
static std::vector<D10Obj*> g_dead_objs;
static void drain_dead();
static void free_host(D10Obj* o) {
    if (on_gl_thread()) { delete o; return; }
    std::lock_guard<std::mutex> l(g_defer_mu);
    g_dead_objs.push_back(o);
}

// ================================================================ resources
struct Resource : D10Obj {};
struct Buffer : Resource {
    uint32_t size = 0, usage = 0, bind = 0, cpu = 0;
    uint32_t mem = 0;            // its data, in guest memory (always current; the GL copy follows on demand)
    GLuint gl = 0;
    bool wants_gl = false;       // vertex and index data: kept in a GL buffer too (made on the GL thread)
    uint64_t version = 1;
    size_t valid_lo = 0, valid_hi = 0;
    bool orphan = false;         // mapped with WRITE_DISCARD: the GL copy gets fresh storage before the next upload
    // the index range each (offset, count) of an index buffer spans, for this version of its data
    std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> ranges;
    uint64_t ranges_version = 0;
    ~Buffer() override {
        if (gl) { if (on_gl_thread()) glDeleteBuffers(1, &gl); else { std::lock_guard<std::mutex> l(g_defer_mu); g_dead_buffers.push_back(gl); } }
        if (mem) gfree(mem);
    }
    bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x9B7E4C02 || d1 == 0x9B7E4C01 || d1 == 0x9B7E4C00; }
    uint8_t* data() const { return hptr(mem); }
    void ensure(size_t lo, size_t hi) {   // on the GL thread
        if (!wants_gl) return;
        if (!gl) {
            glGenBuffers(1, &gl);
            glBindBuffer(GL_ARRAY_BUFFER, gl);
            glBufferData(GL_ARRAY_BUFFER, size, data(), usage == 2 ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
            valid_lo = 0; valid_hi = size;
            return;
        }
        if (orphan) {
            // Direct3D's discard: new storage, so the GPU can keep drawing from the old one
            double t0 = now_seconds();
            glBindBuffer(GL_ARRAY_BUFFER, gl);
            glBufferData(GL_ARRAY_BUFFER, size, nullptr, GL_DYNAMIC_DRAW);
            g_t_orphan += now_seconds() - t0;
            ++g_n_orphans;
            orphan = false;
            valid_lo = valid_hi = 0;
        }
        hi = std::min<size_t>(hi, size);
        if (lo >= hi || (lo >= valid_lo && hi <= valid_hi)) return;
        // (an unsynchronized glMapBufferRange per upload was tried: on the phone it made drawing slower)
        double t0 = now_seconds();
        glBindBuffer(GL_ARRAY_BUFFER, gl);
        glBufferSubData(GL_ARRAY_BUFFER, lo, hi - lo, data() + lo);
        g_t_upload += now_seconds() - t0;
        g_upload_bytes += hi - lo;
        if (hi >= valid_lo && lo <= valid_hi && valid_hi > valid_lo) { valid_lo = std::min(valid_lo, lo); valid_hi = std::max(valid_hi, hi); }
        else { valid_lo = lo; valid_hi = hi; }
    }
    void changed() { ++version; valid_lo = valid_hi = 0; }
};
static uint64_t g_next_serial = 1;
struct Texture : Resource {
    uint32_t w = 0, h = 0, depth = 1, mips = 1, array = 1, format = 0, usage = 0, bind = 0, cpu = 0, samples = 1, misc = 0;
    Fmt f{};
    GLuint gl = 0;
    bool needs_gl = false;           // a GPU texture (everything but staging ones); gl is made on the GL thread
    uint32_t base_level = 0, max_level = 0xFFFFFFFFu;   // the levels GL reads now (set from the views bound)
    struct Pending { uint32_t mip, layer; int x, y, w, h; uint32_t pitch; std::vector<uint8_t> data; };
    std::vector<Pending> pending;    // uploads made off the GL thread, waiting for it (under g_defer_mu)
    GLenum target = GL_TEXTURE_2D;   // GL_TEXTURE_2D_ARRAY for arrays, GL_TEXTURE_CUBE_MAP for cubes, GL_TEXTURE_3D
    bool swizzled_bgra = false;
    uint32_t staging = 0;            // guest copy for staging and dynamic textures: the levels one after another (moff)
    bool backbuffer = false;
    uint64_t serial = g_next_serial++;
    ~Texture() override;
    bool is(uint32_t d1) const override {
        return d1 == 0 || d1 == 0x9B7E4C04 || d1 == (depth > 1 ? 0x9B7E4C05u : 0x9B7E4C03u) || d1 == 0x9B7E4C01 || d1 == 0x9B7E4C00 || d1 == 0xCAFCB56C || d1 == 0x035F3AB4 || d1 == 0xAEC22FB8;
    }
    uint32_t mw(uint32_t m) const { return std::max(1u, w >> m); }
    uint32_t mh(uint32_t m) const { return std::max(1u, h >> m); }
    uint32_t md(uint32_t m) const { return std::max(1u, depth >> m); }
    uint32_t bsize() const { return f.bc == 1 || f.bc == 4 ? 8 : 16; }
    uint32_t pitch(uint32_t m = 0) const { return f.bc ? ((mw(m) + 3) / 4) * bsize() : mw(m) * f.bpp; }
    uint32_t rows(uint32_t m = 0) const { return f.bc ? (mh(m) + 3) / 4 : mh(m); }
    uint32_t moff(uint32_t m) const { uint32_t o = 0; for (uint32_t k = 0; k < m; ++k) o += (pitch(k) * rows(k) + 15) & ~15u; return o; }
    uint32_t staging_size() const { return moff(mips); }
    // the guest address of the pixel (or block) at x, y of level m
    uint32_t at(uint32_t m, int x, int y) const {
        return staging + moff(m) + (f.bc ? (uint32_t)(y / 4) * pitch(m) + (uint32_t)(x / 4) * bsize() : (uint32_t)y * pitch(m) + (uint32_t)x * f.bpp);
    }
};
struct View : D10Obj {
    uint32_t res = 0;   // the resource (held)
    uint32_t format = 0, dim = 0, mip = 0, mips = 1, slice = 0, desc_raw[6] = {};
    Texture* tex() const { return H<Texture>(res); }
};
struct SRV : View { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x9B7E4C07; } };
// the level (mip) and layer a render target view draws to (D3D10_RTV_DIMENSION: 4 2D, 5 2D array, 8 3D)
static uint32_t rtv_mip(const View* v) { return v && (v->dim == 4 || v->dim == 5 || v->dim == 8) ? v->desc_raw[0] : 0; }
static uint32_t rtv_layer(const View* v) { return v && (v->dim == 5 || v->dim == 8) ? v->desc_raw[1] : 0; }
// a depth view's level (D3D10_DSV_DIMENSION: 3 2D, 4 2D array)
static uint32_t dsv_mip(const View* v) { return v && (v->dim == 3 || v->dim == 4) ? v->desc_raw[0] : 0; }
struct RTV : View { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x9B7E4C08; } };
struct DSV : View { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x9B7E4C09; } };

struct BlendState : D10Obj { uint8_t d[68]; };
struct DepthState : D10Obj { uint8_t d[52]; };
struct RasterState : D10Obj { uint8_t d[40]; };
struct SamplerState : D10Obj {
    uint8_t d[52];
    GLuint gl = 0, nearest = 0;   // nearest: the same without filtering, for 32-bit float textures (see prepare)
    ~SamplerState() override { if (on_gl_thread()) { if (gl) glDeleteSamplers(1, &gl); if (nearest) glDeleteSamplers(1, &nearest); } }
};
struct Query : D10Obj { uint32_t type = 0, misc = 0; };

struct LayoutElem { std::string name; uint32_t index, format, slot, offset, instance, step; };
struct InputLayout : D10Obj { std::vector<LayoutElem> elems; };
struct Shader : D10Obj {
    bool vertex = false, geometry = false;
    std::vector<uint8_t> code;
    std::vector<DxbcSigElem> inputs;
    DxbcShader ps;
    std::map<uint32_t, DxbcShader> vs;
    uint64_t id = 0;
};

// ================================================================ device state
struct Program {
    GLuint gl = 0;
    bool ok = false;
    GLint cb_loc[2][16];
    uint32_t cb_size[2][16];
    uint64_t cb_version[2][16];
    uint32_t cb_buf[2][16];
    std::vector<std::pair<int, int>> tex[2];
    std::vector<int> dims[2];
};
static constexpr int ST_VS = 0, ST_PS = 1;
struct State {
    uint32_t vs = 0, ps = 0, layout = 0;
    uint32_t vb[16] = {};
    uint32_t vb_stride[16] = {}, vb_offset[16] = {};
    uint32_t ib = 0, ib_format = 0, ib_offset = 0;
    uint32_t topology = 4;
    uint32_t cb[2][16] = {};
    uint32_t srv[2][16] = {};
    uint32_t sampler[2][16] = {};
    uint32_t rtv[8] = {};
    uint32_t dsv = 0;
    uint32_t blend = 0, depth = 0, raster = 0;
    float blend_factor[4] = {1, 1, 1, 1};
    uint32_t sample_mask = 0xFFFFFFFFu, stencil_ref = 0;
    int32_t vp[4] = {0, 0, 1, 1};
    float vp_depth[2] = {0, 1};
    int32_t scissor[4] = {};
};
static State g_st;
static GLuint g_vao = 0, g_default_sampler = 0, g_blit_fbo = 0;
static std::map<std::pair<uint64_t, uint64_t>, GLuint> g_fbos;
static std::map<std::tuple<uint64_t, uint64_t, uint32_t>, std::unique_ptr<Program>> g_programs;
static uint64_t g_next_shader_id = 1;
static uint32_t g_device = 0, g_dxgi_device = 0, g_adapter = 0, g_factory = 0, g_output = 0, g_swapchain = 0;

static ComClass c_device{"ID3D10Device"}, c_dxgi_device{"IDXGIDevice"}, c_adapter{"IDXGIAdapter"}, c_factory{"IDXGIFactory"},
    c_output{"IDXGIOutput"}, c_swapchain{"IDXGISwapChain"}, c_texture{"ID3D10Texture2D"}, c_buffer{"ID3D10Buffer"},
    c_srv{"ID3D10ShaderResourceView"}, c_rtv{"ID3D10RenderTargetView"}, c_dsv{"ID3D10DepthStencilView"},
    c_blend{"ID3D10BlendState"}, c_depth{"ID3D10DepthStencilState"}, c_raster{"ID3D10RasterizerState"},
    c_sampler{"ID3D10SamplerState"}, c_layout{"ID3D10InputLayout"}, c_vs{"ID3D10VertexShader"}, c_ps{"ID3D10PixelShader"},
    c_gs{"ID3D10GeometryShader"}, c_query{"ID3D10Query"};

struct Device : D10Obj {
    bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x9B7E4C0F || d1 == 0x9B7E4C8F; }
};
struct DxgiDevice : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x54EC77FA || d1 == 0x77DB970F || d1 == 0xAEC22FB8; } };
struct Adapter : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x2411E7E1 || d1 == 0x29038F61 || d1 == 0xAEC22FB8; } };
struct Factory : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x7B7166EC || d1 == 0x770AAE78 || d1 == 0xAEC22FB8; } };
struct Output : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0xAE02EEDB || d1 == 0xAEC22FB8; } };
struct SwapChain : D10Obj {
    uint32_t buffer = 0, w = 0, h = 0, format = 28, window = 0;
    int frame = 0;
    bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0x310D36A0 || d1 == 0xAEC22FB8; }
};

// ================================================================ block-compressed textures to RGBA8 (CPU)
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
        for (int k = 0; k < 3; ++k) { pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3); pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3); }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int k = 0; k < 3; ++k) pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2);
        pal[2][3] = 255;
        pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
    }
    uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int p = 0; p < 16; ++p) std::memcpy(out[p], pal[(idx >> (2 * p)) & 3], 4);
}
static void bc_channel(const uint8_t* b, uint8_t out[16][4], int ch) {
    uint8_t a0 = b[0], a1 = b[1], pal[8];
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) for (int k = 1; k < 7; ++k) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
    else { for (int k = 1; k < 5; ++k) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5); pal[6] = 0; pal[7] = 255; }
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int p = 0; p < 16; ++p) out[p][ch] = pal[(bits >> (3 * p)) & 7];
}
static void bc_block(int bc, const uint8_t* b, uint8_t out[16][4]) {
    switch (bc) {
    case 1: bc_colors(b, out, true); break;
    case 2: bc_colors(b + 8, out, false); for (int p = 0; p < 16; ++p) out[p][3] = (uint8_t)(((b[p / 2] >> (4 * (p & 1))) & 15) * 17); break;
    case 3: bc_colors(b + 8, out, false); bc_channel(b, out, 3); break;
    case 4: bc_channel(b, out, 0); for (int p = 0; p < 16; ++p) { out[p][1] = out[p][2] = 0; out[p][3] = 255; } break;
    case 5: bc_channel(b, out, 0); bc_channel(b + 8, out, 1); for (int p = 0; p < 16; ++p) { out[p][2] = 0; out[p][3] = 255; } break;
    }
}
static std::vector<uint8_t> bc_decode(int bc, int w, int h, const uint8_t* src, uint32_t pitch) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4, bsize = bc == 1 || bc == 4 ? 8 : 16;
    std::vector<uint8_t> out((size_t)w * h * 4);
    uint8_t px[16][4];
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            bc_block(bc, src + (size_t)by * pitch + (size_t)bx * bsize, px);
            for (int p = 0; p < 16; ++p) {
                int x = bx * 4 + (p & 3), y = by * 4 + (p >> 2);
                if (x < w && y < h) std::memcpy(&out[((size_t)y * w + x) * 4], px[p], 4);
            }
        }
    return out;
}

// ================================================================ textures
static uint16_t to_half(float f) {   // values in [0, 1]
    uint32_t x; std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000, exp = (x >> 23) & 0xFF, man = x & 0x7FFFFF;
    if (exp < 103) return (uint16_t)sign;
    if (exp < 113) return (uint16_t)(sign | ((man | 0x800000) >> (126 - exp)));
    if (exp > 142) return (uint16_t)(sign | 0x7C00);
    return (uint16_t)(sign | ((exp - 112) << 10) | (man >> 13));
}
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
    t->base_level = 0;
    t->max_level = t->mips - 1;
}
// one mip (layer [layer] of an array or face of a cube) from rows [pitch] apart
static void upload(Texture* t, uint32_t mip, uint32_t layer, int x, int y, int w, int h, const uint8_t* src, uint32_t pitch) {
    if (!t->gl || !on_gl_thread()) {   // kept until the GL thread makes the texture (realize)
        uint32_t rows = t->f.bc ? (uint32_t)(h + 3) / 4 : (uint32_t)h;
        uint32_t row = t->f.bc ? (uint32_t)((w + 3) / 4) * (t->f.bc == 1 || t->f.bc == 4 ? 8 : 16) : (uint32_t)w * t->f.bpp;
        Texture::Pending p{mip, layer, x, y, w, h, row, std::vector<uint8_t>((size_t)row * rows)};
        for (uint32_t r = 0; r < rows; ++r) std::memcpy(&p.data[(size_t)r * row], src + (size_t)r * pitch, row);
        std::lock_guard<std::mutex> l(g_defer_mu);
        if (t->pending.empty()) g_pending_tex.push_back(t);
        t->pending.push_back(std::move(p));
        return;
    }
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
        if (pitch != row) {
            tmp.resize(row * bh);
            for (int r = 0; r < bh; ++r) std::memcpy(&tmp[r * row], src + (size_t)r * pitch, row);
            p = tmp.data();
        }
        GLsizei n = (GLsizei)(row * bh);
        if (t->target == GL_TEXTURE_2D_ARRAY || t->target == GL_TEXTURE_3D) glCompressedTexSubImage3D(t->target, mip, x, y, (GLint)layer, w, h, 1, t->f.internal, n, p);
        else if (t->target == GL_TEXTURE_CUBE_MAP) glCompressedTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, mip, x, y, w, h, t->f.internal, n, p);
        else glCompressedTexSubImage2D(GL_TEXTURE_2D, mip, x, y, w, h, t->f.internal, n, p);
        return;
    }
    if (t->f.bc) {
        GLenum tg = t->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : t->target;
        if (kgl_bc::decode(t->f.bc, tg, t->gl, (int)mip, (int)layer, x, y, w, h, src, pitch, d10_log)) return;
        std::vector<uint8_t> px = bc_decode(t->f.bc, w, h, src, pitch);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        sub(GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        return;
    }
    if (t->f.norm16 && t->f.type == GL_HALF_FLOAT) {   // 16-bit normalised data into half floats
        int n = t->f.norm16;
        std::vector<uint16_t> tmp((size_t)w * h * n);
        for (int r = 0; r < h; ++r)
            for (int k = 0; k < w * n; ++k) {
                uint16_t v;
                std::memcpy(&v, src + (size_t)r * pitch + 2 * k, 2);
                tmp[(size_t)r * w * n + k] = to_half(v / 65535.0f);
            }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        sub(t->f.format, GL_HALF_FLOAT, tmp.data());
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
    glPixelStorei(GL_UNPACK_ROW_LENGTH, t->f.bpp ? (GLint)(pitch / t->f.bpp) : 0);
    sub(t->f.format, t->f.type, src);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}
static GLuint fbo_for(Texture* color, Texture* depth, uint32_t cmip = 0, uint32_t clayer = 0, uint32_t dmip = 0);
// makes a texture's GL texture and applies uploads made before it existed; on the GL thread only (else nothing)
static void realize(Texture* t) {
    if (!t || !t->needs_gl || !on_gl_thread()) return;
    if (!t->gl) {
        glGenTextures(1, &t->gl);
        glBindTexture(t->target, t->gl);
        if (t->target == GL_TEXTURE_3D) glTexStorage3D(t->target, (GLsizei)t->mips, t->f.internal, (GLsizei)t->w, (GLsizei)t->h, (GLsizei)t->depth);
        else if (t->target == GL_TEXTURE_2D_ARRAY) glTexStorage3D(t->target, (GLsizei)t->mips, t->f.internal, (GLsizei)t->w, (GLsizei)t->h, (GLsizei)t->array);
        else glTexStorage2D(t->target, (GLsizei)t->mips, t->f.internal, (GLsizei)t->w, (GLsizei)t->h);
        tex_params(t);
        // a new render target starts cleared: a PC driver hands out zeroed memory, a phone's can have anything in
        // it (games read targets they haven't fully drawn yet, and showed it as yellow and flickering)
        if ((t->bind & 0x60) && t->target == GL_TEXTURE_2D && !t->f.gpu_bc) {
            GLint fb = 0, mask[4];
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
            glGetIntegerv(GL_COLOR_WRITEMASK, mask);
            GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
            GLint dm = 0, sm = 0;
            glGetIntegerv(GL_DEPTH_WRITEMASK, &dm);
            glGetIntegerv(GL_STENCIL_WRITEMASK, &sm);
            glDisable(GL_SCISSOR_TEST);
            if (t->f.depth) {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(nullptr, t));
                glDepthMask(GL_TRUE);
                glStencilMask(0xFF);
                if (t->f.stencil) glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
                else { float one = 1.0f; glClearBufferfv(GL_DEPTH, 0, &one); }
            } else {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(t, nullptr));
                glColorMask(1, 1, 1, 1);
                const float zero[4] = {0, 0, 0, 0};
                glClearBufferfv(GL_COLOR, 0, zero);
                // KILN_D10GARBAGE (desktop): fills every level of new render targets with yellow instead, to show
                // which draws read what was never drawn (as a phone's GPU memory can hold anything)
                if (kiln_switch("KILN_D10GARBAGE")) {
                    const float yellow[4] = {1, 1, 0, 1};
                    GLuint tmp;
                    glGenFramebuffers(1, &tmp);
                    glBindFramebuffer(GL_FRAMEBUFFER, tmp);
                    for (uint32_t m = 0; m < t->mips; ++m) {
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, (GLint)m);
                        glClearBufferfv(GL_COLOR, 0, yellow);
                    }
                    glDeleteFramebuffers(1, &tmp);
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fb);
            glColorMask(mask[0], mask[1], mask[2], mask[3]);
            glDepthMask((GLboolean)dm);
            glStencilMask((GLuint)sm);
            if (sc) glEnable(GL_SCISSOR_TEST);
        }
    }
    std::vector<Texture::Pending> q;
    {
        std::lock_guard<std::mutex> l(g_defer_mu);
        if (t->pending.empty()) return;
        q.swap(t->pending);
        g_pending_tex.erase(std::remove(g_pending_tex.begin(), g_pending_tex.end(), t), g_pending_tex.end());
    }
    for (auto& p : q) upload(t, p.mip, p.layer, p.x, p.y, p.w, p.h, p.data.data(), p.pitch);
}
static bool make_texture(Texture* t) {
    if (!format_of_tex(t->format, t->f)) { log("texture format %u isn't supported", t->format); return false; }
    if (!t->mips) { uint32_t m = 1, s = std::max({t->w, t->h, t->depth}); while (s > 1) { s >>= 1; ++m; } t->mips = m; }
    t->swizzled_bgra = t->f.bgra && !(t->bind & 0x20);
    if (t->usage == 3) { t->staging = galloc(t->staging_size(), true); return t->staging != 0; }   // staging: CPU only
    bool cube = (t->misc & 4) && t->array == 6;
    t->target = t->depth > 1 ? GL_TEXTURE_3D : cube ? GL_TEXTURE_CUBE_MAP : t->array > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    t->needs_gl = true;
    if (t->usage == 2) t->staging = galloc(t->staging_size(), true);   // dynamic: written through Map
    realize(t);
    return true;
}

// ================================================================ framebuffers
// A framebuffer for a colour and a depth target: a level (mip) and layer of each, as their views choose. The cache key
// holds the texture's serial above bit 16, the level and layer below.
static GLuint fbo_for(Texture* color, Texture* depth, uint32_t cmip, uint32_t clayer, uint32_t dmip) {
    realize(color);
    realize(depth);
    auto key = std::make_pair(color ? color->serial << 16 | (cmip & 0xFF) << 8 | (clayer & 0xFF) : 0,
                              depth ? depth->serial << 16 | (dmip & 0xFF) << 8 : 0);
    auto it = g_fbos.find(key);
    if (it != g_fbos.end()) return it->second;
    GLuint f;
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    if (color && color->target == GL_TEXTURE_2D) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color->gl, (GLint)cmip);
    else if (color && color->target == GL_TEXTURE_CUBE_MAP)
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + clayer, color->gl, (GLint)cmip);
    else if (color) glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, color->gl, (GLint)cmip, (GLint)clayer);
    else { GLenum none = GL_NONE; glDrawBuffers(1, &none); }
    if (depth) glFramebufferTexture2D(GL_FRAMEBUFFER, depth->f.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth->gl, (GLint)dmip);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) log("framebuffer incomplete (%#x)", st);
    g_fbos[key] = f;
    return f;
}
static void forget_fbos(uint64_t serial) {   // on the GL thread
    for (auto it = g_fbos.begin(); it != g_fbos.end();) {
        if (it->first.first >> 16 == serial || it->first.second >> 16 == serial) { glDeleteFramebuffers(1, &it->second); it = g_fbos.erase(it); }
        else ++it;
    }
}
Texture::~Texture() {
    {
        std::lock_guard<std::mutex> l(g_defer_mu);
        g_pending_tex.erase(std::remove(g_pending_tex.begin(), g_pending_tex.end(), this), g_pending_tex.end());
    }
    if (on_gl_thread()) {
        forget_fbos(serial);
        if (gl) glDeleteTextures(1, &gl);
    } else {
        std::lock_guard<std::mutex> l(g_defer_mu);
        g_dead_serials.push_back(serial);
        if (gl) g_dead_textures.push_back(gl);
    }
    if (staging) gfree(staging);
}
static void drain_dead() {   // on the GL thread, at Present
    std::vector<Texture*> up;
    std::vector<D10Obj*> objs;
    {
        std::lock_guard<std::mutex> l(g_defer_mu);
        up = g_pending_tex;    // realize takes them off (and textures only go away on this thread now)
        objs.swap(g_dead_objs);
    }
    for (Texture* x : up) realize(x);
    for (D10Obj* o : objs) delete o;
    std::vector<GLuint> t, b;
    std::vector<uint64_t> sr;
    {
        std::lock_guard<std::mutex> l(g_defer_mu);
        t.swap(g_dead_textures); b.swap(g_dead_buffers); sr.swap(g_dead_serials);
    }
    for (uint64_t x : sr) forget_fbos(x);
    if (!t.empty()) glDeleteTextures((GLsizei)t.size(), t.data());
    if (!b.empty()) glDeleteBuffers((GLsizei)b.size(), b.data());
}
static void bind_targets() {
    RTV* r = H<RTV>(g_st.rtv[0]);
    DSV* d = H<DSV>(g_st.dsv);
    sc_bind_framebuffer(fbo_for(r ? r->tex() : nullptr, d ? d->tex() : nullptr, rtv_mip(r), rtv_layer(r), dsv_mip(d)));
}

// ================================================================ shaders and programs
static GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    // KILN_DUMP_SHADERS=<folder>: every shader's GLSL as <n>.vert / <n>.frag, to check against the GLSL ES spec
    // (glslangValidator) for strict drivers such as Mali's (desktop runner)
    if (const char* dir = kiln_switch("KILN_DUMP_SHADERS")) {
        static std::atomic<int> n{0};
        std::string path = std::string(dir) + "/" + std::to_string(n++) + (type == GL_VERTEX_SHADER ? ".vert" : ".frag");
        if (FILE* f = fopen(path.c_str(), "w")) { fwrite(src.data(), 1, src.size(), f); fclose(f); }
    }
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetShaderInfoLog(s, sizeof buf, nullptr, buf);
        static int n = 0;
        if (n++ < 10) log("shader didn't compile: %s\n%s", buf, src.c_str());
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
    case 6: n = 3; type = GL_FLOAT; return true;
    case 16: n = 2; type = GL_FLOAT; return true;
    case 41: n = 1; type = GL_FLOAT; return true;
    case 10: n = 4; type = GL_HALF_FLOAT; return true;
    case 34: n = 2; type = GL_HALF_FLOAT; return true;
    case 28: n = 4; type = GL_UNSIGNED_BYTE; norm = GL_TRUE; return true;
    case 87: n = 4; type = GL_UNSIGNED_BYTE; norm = GL_TRUE; bgra = true; return true;
    case 30: n = 4; type = GL_UNSIGNED_BYTE; return true;
    case 32: n = 4; type = GL_BYTE; return true;
    case 31: n = 4; type = GL_BYTE; norm = GL_TRUE; return true;
    case 35: n = 2; type = GL_UNSIGNED_SHORT; norm = GL_TRUE; return true;
    case 37: n = 2; type = GL_SHORT; norm = GL_TRUE; return true;
    case 38: n = 2; type = GL_SHORT; return true;
    case 36: n = 2; type = GL_UNSIGNED_SHORT; return true;
    case 11: n = 4; type = GL_UNSIGNED_SHORT; norm = GL_TRUE; return true;
    case 13: n = 4; type = GL_SHORT; norm = GL_TRUE; return true;
    case 14: n = 4; type = GL_SHORT; return true;
    case 12: n = 4; type = GL_UNSIGNED_SHORT; return true;
    case 24: n = 4; type = GL_UNSIGNED_INT_2_10_10_10_REV; norm = GL_TRUE; return true;
    case 42: n = 1; type = GL_UNSIGNED_INT; return true;
    case 3: n = 4; type = GL_UNSIGNED_INT; return true;
    default: return false;
    }
}
static int input_reg(Shader* vs, const LayoutElem& e) {
    for (auto& s : vs->inputs) if (s.index == e.index && s.name == e.name) return (int)s.reg;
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
// Linked programs are kept on disk (save folder/shadercache) as the driver's own binaries, keyed by the driver and both
// GLSL sources, so each is compiled once per phone rather than the first time it's met in every session (a hitch
// when a new effect or area appears). A binary the driver refuses (after a driver update) is simply rebuilt.
static int g_cache_hits = 0, g_cache_built = 0;
static std::string program_cache_path(const std::string& vs, const std::string& fs) {
    static std::string dir;
    if (dir.empty()) {
        if (g_proc.save_dir.empty()) return "";
        dir = g_proc.save_dir + "/shadercache";
        mkdir(dir.c_str(), 0755);
    }
    static std::string driver = std::string((const char*)glGetString(GL_RENDERER)) + "|" + (const char*)glGetString(GL_VERSION);
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const std::string& t) { for (unsigned char ch : t) { h ^= ch; h *= 1099511628211ull; } };
    mix("d3d10|"); mix(driver); mix(vs); mix("\x01"); mix(fs);
    char name[40];
    snprintf(name, sizeof name, "/%016llx.bin", (unsigned long long)h);
    return dir + name;
}
static GLuint load_program_cache(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    std::vector<uint8_t> data;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    if (data.size() <= 4) return 0;
    GLenum fmt;
    std::memcpy(&fmt, data.data(), 4);
    GLuint p = glCreateProgram();
    glProgramBinary(p, fmt, data.data() + 4, (GLsizei)(data.size() - 4));
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { glDeleteProgram(p); return 0; }
    if (++g_cache_hits % 100 == 1) log("shader cache: %d loaded, %d built", g_cache_hits, g_cache_built);
    return p;
}
static void save_program_cache(const std::string& path, GLuint p) {
    ++g_cache_built;
    GLint len = 0;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) return;
    std::vector<uint8_t> data(4 + (size_t)len);
    GLenum fmt = 0;
    GLsizei got = 0;
    glGetProgramBinary(p, len, &got, &fmt, data.data() + 4);
    if (got <= 0) return;
    std::memcpy(data.data(), &fmt, 4);
    std::string tmp = path + ".tmp";
    if (FILE* o = fopen(tmp.c_str(), "wb")) {
        bool good = fwrite(data.data(), 1, 4 + (size_t)got, o) == 4 + (size_t)got;
        fclose(o);
        if (good) rename(tmp.c_str(), path.c_str()); else remove(tmp.c_str());
    }
}
static Program* program_for(Shader* vs, Shader* ps, uint32_t bgra) {
    auto key = std::make_tuple(vs->id, ps ? ps->id : 0, bgra);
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
    std::string vsrc = v.glsl;
    for (auto& e : f.inputs) {
        if (e.sysval) continue;
        std::string name = dxbc_varying(e);
        if (vsrc.find(" " + name + ";") == std::string::npos) {
            int cnt = __builtin_popcount(e.mask);
            std::string ty = cnt == 1 ? "float" : "vec" + std::to_string(cnt);
            size_t at = vsrc.find("void k_out()");
            if (at != std::string::npos) vsrc.insert(at, "out " + ty + " " + name + ";\n");
        }
    }
    const std::string fsrc = kplat::perf_fs(f.glsl);   // "Medium precision pixel shaders" when it's on
    std::string cache = program_cache_path(vsrc, fsrc);
    pr->gl = cache.empty() ? 0 : load_program_cache(cache);
    if (!pr->gl) {
        GLuint a = compile(GL_VERTEX_SHADER, vsrc), b = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!a || !b) return pr;
        pr->gl = glCreateProgram();
        glProgramParameteri(pr->gl, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glAttachShader(pr->gl, a);
        glAttachShader(pr->gl, b);
        glLinkProgram(pr->gl);
        glDeleteShader(a);
        glDeleteShader(b);
        GLint ok;
        glGetProgramiv(pr->gl, GL_LINK_STATUS, &ok);
        if (!ok) {
            char buf[2048];
            glGetProgramInfoLog(pr->gl, sizeof buf, nullptr, buf);
            log("program didn't link: %s", buf);
            return pr;
        }
        if (!cache.empty()) save_program_cache(cache, pr->gl);
    }
    glUseProgram(pr->gl);
    g_cur_program = pr->gl;
    for (int s = 0; s < 2; ++s) {
        DxbcShader& d = s == 0 ? v : f;
        const char* pre = s == 0 ? "v" : "p";
        for (int k = 0; k < 16; ++k) {
            if (!d.cb_size[k]) continue;
            pr->cb_size[s][k] = d.cb_size[k];
            pr->cb_loc[s][k] = glGetUniformLocation(pr->gl, (std::string(pre) + "_cb" + std::to_string(k)).c_str());
        }
        for (size_t i = 0; i < d.tex_samplers.size(); ++i) {
            auto [t, smp] = d.tex_samplers[i];
            int unit = (int)(pr->tex[0].size() + pr->tex[1].size());
            pr->tex[s].push_back({t, smp});
            pr->dims[s].push_back(i < d.tex_dims.size() ? d.tex_dims[i] : 3);
            GLint loc = glGetUniformLocation(pr->gl, (std::string(pre) + "_t" + std::to_string(t) + "_s" + std::to_string(smp)).c_str());
            glUniform1i(loc, unit);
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
    // blend (D3D10_BLEND_DESC: alpha to coverage, eight enables, one set of factors, eight write masks)
    BlendState* b = H<BlendState>(g_st.blend);
    if (b && u32at(b->d, 4)) {
        sc_enable(GL_BLEND);
        sc_blend_func(blend_factor(u32at(b->d, 36)), blend_factor(u32at(b->d, 40)), blend_factor(u32at(b->d, 48)), blend_factor(u32at(b->d, 52)));
        sc_blend_eq(blend_op(u32at(b->d, 44)), blend_op(u32at(b->d, 56)));
    } else sc_disable(GL_BLEND);
    uint8_t wm = b ? b->d[60] : 0xF;
    sc_color_mask(wm & 1, (wm >> 1) & 1, (wm >> 2) & 1, (wm >> 3) & 1);
    sc_blend_color(g_st.blend_factor[0], g_st.blend_factor[1], g_st.blend_factor[2], g_st.blend_factor[3]);
    // depth and stencil (default: depth test on, less, writes on)
    DepthState* d = H<DepthState>(g_st.depth);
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
    RasterState* r = H<RasterState>(g_st.raster);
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
    sc_viewport(g_st.vp[0], g_st.vp[1], g_st.vp[2], g_st.vp[3]);
    sc_depth_range(g_st.vp_depth[0], g_st.vp_depth[1]);
}

// ================================================================ drawing
static GLuint sampler_gl(SamplerState* s);
static GLuint sampler_nearest(SamplerState* s);
static bool prepare(size_t first_vertex, size_t vertex_count, int32_t base_vertex, uint32_t instances, bool can_stream) {
    Shader* vs = H<Shader>(g_st.vs);
    Shader* ps = H<Shader>(g_st.ps);
    InputLayout* il = H<InputLayout>(g_st.layout);
    if (!vs) return false;
    double ts = now_seconds();   // stage timing for the perf report
    Program* pr = program_for(vs, ps, bgra_mask(vs, il));
    if (!pr->ok) {
        static int n = 0;
        if (n++ < 5) log("draw skipped: shader program not usable");
        return false;
    }
    if (pr->gl != g_cur_program) { glUseProgram(pr->gl); g_cur_program = pr->gl; ++g_n_programs; }
    bind_targets();
    apply_state();
    if (const char* nd = kiln_switch("KILN_D10NODEPTH"))   // debugging: that pixel shader's draws without the depth test
        if (ps && ps->id == (uint64_t)atoll(nd)) glDisable(GL_DEPTH_TEST);
    if (tracing()) {
        RTV* r = H<RTV>(g_st.rtv[0]);
        Texture* rt = r ? r->tex() : nullptr;
        std::string tx;
        for (int t = 0; t < 4; ++t) { SRV* v = H<SRV>(g_st.srv[ST_PS][t]); Texture* x = v ? v->tex() : nullptr; char b[48]; snprintf(b, sizeof b, " t%d=%ux%u/%u", t, x ? x->w : 0, x ? x->h : 0, x ? x->format : 0); tx += b; }
        log("  draw: vs %llu ps %llu rt %ux%u fmt %u (%s) ds %s vp %d,%d %dx%d topo %u%s", (unsigned long long)vs->id, (unsigned long long)(ps ? ps->id : 0),
            rt ? rt->w : 0, rt ? rt->h : 0, rt ? rt->format : 0, rt && rt->backbuffer ? "back buffer" : "texture", g_st.dsv ? "yes" : "no",
            g_st.vp[0], g_st.vp[1], g_st.vp[2], g_st.vp[3], g_st.topology, tx.c_str());
        BlendState* bs = H<BlendState>(g_st.blend);
        DepthState* dss = H<DepthState>(g_st.depth);
        if (bs) log("    blend %u: %u %u op %u / %u %u op %u mask %x; factor %g %g %g %g", u32at(bs->d, 4), u32at(bs->d, 36), u32at(bs->d, 40), u32at(bs->d, 44),
                    u32at(bs->d, 48), u32at(bs->d, 52), u32at(bs->d, 56), bs->d[60], g_st.blend_factor[0], g_st.blend_factor[1], g_st.blend_factor[2], g_st.blend_factor[3]);
        if (dss) log("    depth %u write %u func %u stencil %u", u32at(dss->d, 0), u32at(dss->d, 4), u32at(dss->d, 8), u32at(dss->d, 12));
        for (int k = 1; k < 8; ++k) if (g_st.rtv[k]) log("    also rt%d", k);
        if (DSV* dv = H<DSV>(g_st.dsv)) if (Texture* dt = dv->tex()) log("    ds %ux%u fmt %u serial %llu; rt serial %llu", dt->w, dt->h, dt->format,
                                                                         (unsigned long long)dt->serial, (unsigned long long)(rt ? rt->serial : 0));
    }
    { double t = now_seconds(); g_stage[0] += t - ts; ts = t; }
    for (int s = 0; s < 2; ++s)
        for (int k = 0; k < 16; ++k) {
            if (pr->cb_loc[s][k] < 0) continue;
            Buffer* b = H<Buffer>(g_st.cb[s][k]);
            if (!b) continue;
            if (pr->cb_buf[s][k] == g_st.cb[s][k] && pr->cb_version[s][k] == b->version) continue;
            uint32_t n = std::min<uint32_t>(pr->cb_size[s][k], b->size / 16);
            if (n) glUniform4fv(pr->cb_loc[s][k], (GLsizei)n, (const float*)b->data());
            pr->cb_buf[s][k] = g_st.cb[s][k];
            pr->cb_version[s][k] = b->version;
        }
    { double t = now_seconds(); g_stage[1] += t - ts; ts = t; }
    int unit = 0;
    RTV* brv = H<RTV>(g_st.rtv[0]);
    DSV* bdv = H<DSV>(g_st.dsv);
    Texture* bound_rt = brv ? brv->tex() : nullptr;
    Texture* bound_ds = bdv ? bdv->tex() : nullptr;
    for (int s = 0; s < 2; ++s)
        for (size_t i = 0; i < pr->tex[s].size(); ++i) {
            auto [t, smp] = pr->tex[s][i];
            glActiveTexture(GL_TEXTURE0 + unit);
            SRV* v = H<SRV>(g_st.srv[s][t]);
            Texture* tx = v ? v->tex() : nullptr;
            // a texture that is also being drawn to isn't readable: Direct3D 10 unbinds it (the shader reads zeros),
            // while OpenGL would read it as it's being written (garbage, flickering in tiles on a phone's GPU)
            // the levels the view reads (D3D10_SRV_DIMENSION_TEXTURE2D 4 / 2D array 5: most detailed mip, mip count)
            if (tx) {
                uint32_t lo = 0, cnt = 0xFFFFFFFFu;
                if (v->dim == 4 || v->dim == 5) { lo = v->desc_raw[0]; cnt = v->desc_raw[1]; }
                uint32_t top = tx->mips - 1;
                uint32_t hi = cnt == 0xFFFFFFFFu || cnt == 0 ? top : std::min(top, lo + cnt - 1);
                lo = std::min(lo, top);
                // a level that is also being drawn to isn't readable: Direct3D 10 unbinds the view (the shader reads
                // zeros), while OpenGL would read it as it's being written (garbage, flickering in tiles on a phone)
                bool drawn = (tx == bound_rt && rtv_mip(brv) >= lo && rtv_mip(brv) <= hi) || tx == bound_ds;
                if (drawn) {
                    static int n = 0;
                    if (n++ < 3) log("texture %ux%u is also the render target: not read, as on Direct3D 10", tx->w, tx->h);
                    tx = nullptr;
                } else if (lo != tx->base_level || hi != tx->max_level) {   // OpenGL reads levels per texture, not per view
                    ++g_n_levels;
                    realize(tx);
                    if (tx->gl) {
                        glBindTexture(tx->target, tx->gl);
                        glTexParameteri(tx->target, GL_TEXTURE_BASE_LEVEL, (GLint)lo);
                        glTexParameteri(tx->target, GL_TEXTURE_MAX_LEVEL, (GLint)hi);
                        tx->base_level = lo;
                        tx->max_level = hi;
                    }
                }
            }
            realize(tx);
            int dim = pr->dims[s][i];
            GLenum want = dim == 5 ? GL_TEXTURE_3D : dim == 6 ? GL_TEXTURE_CUBE_MAP :
                          dim == 8 || dim == 10 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
            glBindTexture(want, tx && tx->target == want ? tx->gl : 0);
            SamplerState* sm = H<SamplerState>(g_st.sampler[s][smp]);
            // 32-bit float textures can't be filtered on GPUs without OES_texture_float_linear (phones): sampled
            // with a filtering sampler they read as zeros (DMC4's skinning matrices, so its characters vanished)
            bool f32 = tx && (tx->f.internal == GL_RGBA32F || tx->f.internal == GL_RG32F || tx->f.internal == GL_R32F);
            // so can't depth textures read as plain values (no comparison) in GLES 3 (DMC4's soft particles read
            // its depth copy and drew solid yellow)
            bool plain_depth = tx && tx->f.depth && !(sm && (u32at(sm->d, 0) & 0x80));
            if ((f32 && !g_float_linear) || plain_depth) glBindSampler(unit, sampler_nearest(sm));
            else glBindSampler(unit, sm ? sampler_gl(sm) : g_default_sampler);
            ++unit;
        }
    { double t = now_seconds(); g_stage[2] += t - ts; ts = t; }
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(g_vao);
    static uint32_t enabled = 0;
    uint32_t now = 0;
    // stream when a per-vertex input comes from a dynamic buffer; the draw then numbers vertices from first_vertex
    bool streaming = false;
    if (il && can_stream && vertex_count != ~(size_t)0)
        for (auto& e : il->elems) {
            Buffer* b = e.slot < 16 ? H<Buffer>(g_st.vb[e.slot]) : nullptr;
            if (b && b->usage == 2 && !e.instance && input_reg(vs, e) >= 0) streaming = true;
        }
    g_vshift = streaming ? first_vertex : 0;
    GLuint streamed[16] = {};   // a slot's streamed buffer, shared by its inputs
    size_t streamed_at[16] = {};   // and where its data starts in it
    if (il)
        for (auto& e : il->elems) {
            int r = input_reg(vs, e);
            if (r < 0 || e.slot >= 16) continue;
            Buffer* b = H<Buffer>(g_st.vb[e.slot]);
            if (!b) continue;
            GLint n; GLenum type; GLboolean norm; bool bgra;
            if (!vertex_format(e.format, n, type, norm, bgra)) { log("vertex format %u isn't supported", e.format); continue; }
            size_t stride = g_st.vb_stride[e.slot];
            size_t base = g_st.vb_offset[e.slot] + (e.instance ? 0 : (int64_t)base_vertex * (int64_t)stride);
            size_t ptr = base + e.offset;
            bool constant = stride == 0;   // stride 0: every vertex reads the same element (in GL, 0 means packed)
            if (constant) {
                size_t at = g_st.vb_offset[e.slot] + e.offset;
                b->ensure(at, std::min<size_t>(at + 16, b->size));
                glBindBuffer(GL_ARRAY_BUFFER, b->gl);
                ptr = at;
            } else if (streaming && !e.instance && b->usage == 2) {
                size_t lo = base + first_vertex * stride, hi = std::min<size_t>(base + (first_vertex + vertex_count) * stride, b->size);
                if (lo >= hi) continue;
                if (!streamed[e.slot]) streamed[e.slot] = stream_upload(GL_ARRAY_BUFFER, b->data() + lo, hi - lo, &streamed_at[e.slot]);
                glBindBuffer(GL_ARRAY_BUFFER, streamed[e.slot]);
                ptr = streamed_at[e.slot] + e.offset;   // vertex first_vertex is at the start
            } else {
                if (e.instance) b->ensure(g_st.vb_offset[e.slot], g_st.vb_offset[e.slot] + stride * instances);
                else if (vertex_count == ~(size_t)0) b->ensure(0, b->size);
                else b->ensure(base + first_vertex * stride, base + (first_vertex + vertex_count) * stride);
                glBindBuffer(GL_ARRAY_BUFFER, b->gl);
                if (streaming && !e.instance) ptr += first_vertex * stride;   // numbered from first_vertex too
            }
            // integer formats (UINT/SINT) reach the shader as integers, as in Direct3D; the rest as floats
            bool integer = !norm && type != GL_FLOAT && type != GL_HALF_FLOAT;
            if (integer) glVertexAttribIPointer((GLuint)r, n, type, (GLsizei)stride, (const void*)(uintptr_t)ptr);
            else glVertexAttribPointer((GLuint)r, n, type, norm, (GLsizei)stride, (const void*)(uintptr_t)ptr);
            // a constant element is an instanced one that never steps (a divisor beyond any instance count)
            glVertexAttribDivisor((GLuint)r, constant ? 0x7FFFFFFFu : e.instance ? std::max(1u, e.step) : 0);
            now |= 1u << r;
        }
    for (int r = 0; r < 16; ++r) {
        if ((now >> r & 1) && !(enabled >> r & 1)) glEnableVertexAttribArray(r);
        if (!(now >> r & 1) && (enabled >> r & 1)) glDisableVertexAttribArray(r);
    }
    enabled = now;
    g_stage[3] += now_seconds() - ts;
    return true;
}
// in a traced frame: the render target's centre pixel after a draw, and the shaders' GLSL once
static void trace_after_draw() {
    if (!tracing()) return;
    RTV* r = H<RTV>(g_st.rtv[0]);
    Texture* t = r ? r->tex() : nullptr;
    static Texture* last_float = nullptr;   // a float target is dumped once the frame moves on from it (red, 0..1)
    const char* ddir = dump_dir();
    if (ddir && last_float && last_float != t) {
        Texture* x = last_float;
        std::vector<float> img((size_t)x->w * x->h * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(x, nullptr));
        glReadPixels(0, 0, (GLint)x->w, (GLint)x->h, GL_RGBA, GL_FLOAT, img.data());
        bind_targets();
        char name[512];
        snprintf(name, sizeof name, "%s/float%02d_%ux%u.pgm", ddir, g_float_k++, x->w, x->h);
        uint32_t st = g_cap_log ? std::max(1u, (x->w + 511) / 512) : 1;   // captures keep pictures small
        if (FILE* f = fopen(name, "wb")) {
            fprintf(f, "P5 %u %u 255\n", x->w / st, x->h / st);
            for (uint32_t yy = 0; yy + st <= x->h; yy += st)
                for (uint32_t xx = 0; xx + st <= x->w; xx += st) {
                    float v = img[((size_t)yy * x->w + xx) * 4];
                    fputc((int)(std::min(1.f, std::max(0.f, v)) * 255.f), f);
                }
            fclose(f);
        }
    }
    last_float = t && t->f.type == GL_FLOAT ? t : nullptr;
    if (!t || t->f.type != GL_UNSIGNED_BYTE) return;
    uint8_t px[4] = {}, lp[4] = {}, rp[4] = {};
    glReadPixels((GLint)t->w / 2, (GLint)t->h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glReadPixels((GLint)t->w / 4, (GLint)t->h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, lp);
    glReadPixels((GLint)t->w * 3 / 4, (GLint)t->h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rp);
    log("    -> centre %u %u %u %u | left %u %u %u %u | right %u %u %u %u", px[0], px[1], px[2], px[3], lp[0], lp[1], lp[2], lp[3], rp[0], rp[1], rp[2], rp[3]);
    if (const char* dir = dump_dir()) {   // every draw's render target, as a PPM picture
        std::vector<uint8_t> img((size_t)t->w * t->h * 4);
        glReadPixels(0, 0, (GLint)t->w, (GLint)t->h, GL_RGBA, GL_UNSIGNED_BYTE, img.data());
        char name[512];
        snprintf(name, sizeof name, "%s/d%04d_%ux%u_s%llu_p%llu.ppm", dir, g_dump_k++, t->w, t->h, (unsigned long long)t->serial,
                 (unsigned long long)(H<Shader>(g_st.ps) ? H<Shader>(g_st.ps)->id : 0));
        uint32_t st = g_cap_log ? std::max(1u, (t->w + 239) / 240) : 1;   // captures: about 240 wide
        if (FILE* f = fopen(name, "wb")) {
            fprintf(f, "P6 %u %u 255\n", t->w / st, t->h / st);
            for (uint32_t yy = 0; yy + st <= t->h; yy += st)
                for (uint32_t xx = 0; xx + st <= t->w; xx += st) fwrite(&img[((size_t)yy * t->w + xx) * 4], 1, 3, f);
            fclose(f);
        }
    }
    SRV* sv = H<SRV>(g_st.srv[ST_PS][0]);
    Texture* src = sv ? sv->tex() : nullptr;
    if (src && src->target == GL_TEXTURE_2D && !src->f.gpu_bc && src->f.type == GL_UNSIGNED_BYTE) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(src, nullptr));
        glReadPixels((GLint)src->w / 2, (GLint)src->h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        log("    texture 0 centre %u %u %u %u", px[0], px[1], px[2], px[3]);
        bind_targets();
    }
    for (int t = 0; t < 4; ++t) {   // vertex-shader textures (DMC4's skinning matrices): size, format, first texels
        SRV* v = H<SRV>(g_st.srv[ST_VS][t]);
        Texture* x = v ? v->tex() : nullptr;
        if (!x) continue;
        float m[8] = {};
        if (x->target == GL_TEXTURE_2D && x->gl && x->f.type == GL_FLOAT && x->f.bpp == 16) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(x, nullptr));
            glReadPixels(0, 0, 2, 1, GL_RGBA, GL_FLOAT, m);
            bind_targets();
        }
        log("    vs t%d %ux%u fmt %u dim %u gl %u pending %d: %g %g %g %g %g %g %g %g", t, x->w, x->h, x->format, v->dim, x->gl, (int)x->pending.size(),
            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
    }
    for (int sl = 0; sl < 2; ++sl) {
        Buffer* b = H<Buffer>(g_st.vb[sl]);
        if (!b) continue;
        const float* f = (const float*)(b->data() + g_st.vb_offset[sl]);
        std::string v;
        for (uint32_t k = 0; k < std::min<uint32_t>(g_st.vb_stride[sl] / 4 * 2, 24); ++k) { char t[24]; snprintf(t, sizeof t, " %g", f[k]); v += t; }
        log("    vb%d stride %u:%s", sl, g_st.vb_stride[sl], v.c_str());
    }
    for (int k = 0; k < 2; ++k) {
        Buffer* b = H<Buffer>(g_st.cb[ST_PS][k]);
        if (!b) continue;
        const float* f = (const float*)b->data();
        log("    ps cb%d: %g %g %g %g | %g %g %g %g", k, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
    }
    std::vector<uint64_t>& shown = g_shown_shaders;
    for (Shader* sh : {H<Shader>(g_st.vs), H<Shader>(g_st.ps)}) {
        if (!sh || std::find(shown.begin(), shown.end(), sh->id) != shown.end()) continue;
        shown.push_back(sh->id);
        const std::string& g = sh->vertex ? sh->vs.begin()->second.glsl : sh->ps.glsl;
        log("    shader %llu:\n%s", (unsigned long long)sh->id, g.c_str());
        if (const char* dir = dump_dir()) {   // the log cuts long lines: the whole GLSL to a file
            char name[512];
            snprintf(name, sizeof name, "%s/shader_%llu.glsl", dir, (unsigned long long)sh->id);
            if (FILE* f = fopen(name, "w")) { fputs(g.c_str(), f); fclose(f); }
        }
    }
}
static GLenum topology() {
    switch (g_st.topology) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 5: return GL_TRIANGLE_STRIP; default: return GL_TRIANGLES; }
}
static void note_draw_cost(double t0, double t1) {
    Shader* vs = H<Shader>(g_st.vs);
    Shader* ps = H<Shader>(g_st.ps);
    DrawCost& d = g_draw_cost[(vs ? vs->id : 0) << 32 | (ps ? ps->id : 0)];
    d.prep += t1 - t0;
    d.call += now_seconds() - t1;
    ++d.n;
}
// every 300 frames, with the perf report: the shader pairs whose draws took the most time
static void log_draw_cost(uint32_t frames) {
    std::vector<std::pair<double, uint64_t>> v;
    double total = 0;
    for (auto& [k, d] : g_draw_cost) { v.push_back({d.prep + d.call, k}); total += d.prep + d.call; }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string out;
    char b[128];
    log("perf: drawing %.2f ms/frame; setup: state %.2f, constants %.2f, textures %.2f, vertices %.2f", total * 1000 / frames,
        g_stage[0] * 1000 / frames, g_stage[1] * 1000 / frames, g_stage[2] * 1000 / frames, g_stage[3] * 1000 / frames);
    log("perf: buffers: %.1f orphans %.2f ms, %.0f KB uploaded %.2f ms, %.1f streamed (%.0f KB) %.2f ms; %.1f level changes, %.1f program switches (per frame)",
        (double)g_n_orphans / frames, g_t_orphan * 1000 / frames, g_upload_bytes / 1024.0 / frames, g_t_upload * 1000 / frames,
        (double)g_n_streams / frames, g_stream_bytes / 1024.0 / frames, g_t_stream * 1000 / frames,
        (double)g_n_levels / frames, (double)g_n_programs / frames);
    g_n_streams = 0; g_stream_bytes = 0; g_t_stream = 0;
    out = "perf: costliest draws (vs/ps calls setup+draw ms):";
    for (double& x : g_stage) x = 0;
    g_t_orphan = g_t_upload = 0;
    g_upload_bytes = 0;
    for (size_t i = 0; i < v.size() && i < 8; ++i) {
        const DrawCost& d = g_draw_cost[v[i].second];
        snprintf(b, sizeof b, " %llu/%llu %.1f %.2f+%.2f", (unsigned long long)(v[i].second >> 32), (unsigned long long)(v[i].second & 0xFFFFFFFFu),
                 (double)d.n / frames, d.prep * 1000 / frames, d.call * 1000 / frames);
        out += b;
    }
    log("%s", out.c_str());
    g_draw_cost.clear();
    g_n_levels = g_n_orphans = g_n_programs = 0;
}
static void draw_indexed(uint32_t count, uint32_t start, int32_t base, uint32_t instances) {
    Buffer* ib = H<Buffer>(g_st.ib);
    if (!ib || !count || !kplat::draw_enabled()) return;
    size_t isz = g_st.ib_format == 42 ? 4 : 2;
    size_t off = g_st.ib_offset + (size_t)start * isz;
    if (off + count * isz > ib->size) return;
    bool strip = g_st.topology == 3 || g_st.topology == 5;
    // the vertices the indices use (which part of the vertex buffers must be uploaded), scanned once per version
    if (ib->ranges_version != ib->version) { ib->ranges.clear(); ib->ranges_version = ib->version; }
    uint64_t key = (uint64_t)off << 32 | count;
    auto it = ib->ranges.find(key);
    uint32_t lo = ~0u, hi = 0;
    if (it != ib->ranges.end()) { lo = it->second.first; hi = it->second.second; }
    else {
        // in a strip the all-ones index cuts it (Direct3D 10; OpenGL with primitive restart, below): no vertex.
        // Counted, it made every strip draw upload its whole vertex buffer (DMC4's UI: 2 MB a draw).
        const uint8_t* ix = ib->data() + off;
        const uint32_t cut = !strip ? 0u : isz == 4 ? 0xFFFFFFFFu : 0xFFFFu;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t v = isz == 4 ? ((const uint32_t*)ix)[k] : ((const uint16_t*)ix)[k];
            if (strip && v == cut) continue;
            lo = std::min(lo, v); hi = std::max(hi, v);
        }
        if (lo > hi) lo = hi = 0;
        if (ib->ranges.size() < 4096) ib->ranges[key] = {lo, hi};
    }
    if (tracing()) {
        const uint8_t* ix = ib->data() + off;
        char b[160]; int n = 0;
        for (uint32_t k = 0; k < count && k < 12; ++k) n += snprintf(b + n, sizeof b - n, " %u", isz == 4 ? ((const uint32_t*)ix)[k] : ((const uint16_t*)ix)[k]);
        log("  indexed: count %u start %u base %d vertices %u-%u, %u-bit indices:%s", count, start, base, lo, hi, (unsigned)isz * 8, b);
    }
    double t0 = now_seconds();
    if (!prepare(lo, hi - lo + 1, base, instances, p_draw_bv && p_draw_ibv)) return;
    size_t ioff = off;
    if (ib->usage == 2) stream_upload(GL_ELEMENT_ARRAY_BUFFER, ib->data() + off, count * isz, &ioff);   // bound by the upload
    else { ib->ensure(off, off + count * isz); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib->gl); }
    GLenum t = isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    static int restart = -1;   // Direct3D 10 cuts strips at the all-ones index; lists use every index as a vertex
    if (restart != (int)strip) { if (strip) glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX); else glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX); restart = strip; }
    double t1 = now_seconds();
    if (g_vshift) {   // streamed vertices start at vertex lo
        if (instances > 1) p_draw_ibv(topology(), (GLsizei)count, t, (const void*)ioff, (GLsizei)instances, -(GLint)g_vshift);
        else p_draw_bv(topology(), (GLsizei)count, t, (const void*)ioff, -(GLint)g_vshift);
    } else if (instances > 1) glDrawElementsInstanced(topology(), (GLsizei)count, t, (const void*)ioff, (GLsizei)instances);
    else glDrawElements(topology(), (GLsizei)count, t, (const void*)ioff);
    note_draw_cost(t0, t1);
    ++g_draws;
    gl_check("DrawIndexed", false);
    trace_after_draw();
}
static void draw(uint32_t count, uint32_t start, uint32_t instances) {
    if (!count || !kplat::draw_enabled()) return;
    if (tracing()) log("  draw call: count %u start %u", count, start);
    double t0 = now_seconds();
    if (!prepare(start, count, 0, instances, true)) return;
    double t1 = now_seconds();
    GLint first = (GLint)(start - g_vshift);   // streamed vertices start at the first one drawn
    if (instances > 1) glDrawArraysInstanced(topology(), first, (GLsizei)count, (GLsizei)instances);
    else glDrawArrays(topology(), first, (GLsizei)count);
    note_draw_cost(t0, t1);
    ++g_draws;
    gl_check("Draw", false);
    trace_after_draw();
}

// ================================================================ ID3D10Device: drawing state
static void Dev_DrawIndexed(KCpu* c) { draw_indexed(A(1), A(2), (int32_t)A(3), 1); ret(c, 4, 0); }
static void Dev_Draw(KCpu* c) { draw(A(1), A(2), 1); ret(c, 3, 0); }
static void Dev_DrawIndexedInstanced(KCpu* c) { draw_indexed(A(1), A(3), (int32_t)A(4), A(2)); ret(c, 6, 0); }
static void Dev_DrawInstanced(KCpu* c) { draw(A(1), A(3), A(2)); ret(c, 5, 0); }
static void Dev_DrawAuto(KCpu* c) { ret(c, 1, 0); }
// what's bound is kept alive: a reference is taken when it's bound (and not given back, so nothing bound is freed)
static void hold(uint32_t& slot, uint32_t o) { if (o != slot) addref(o); slot = o; }
static void Dev_VSSetShader(KCpu* c) { hold(g_st.vs, A(1)); ret(c, 2, 0); }
static void Dev_PSSetShader(KCpu* c) { hold(g_st.ps, A(1)); ret(c, 2, 0); }
static void Dev_GSSetShader(KCpu* c) { if (A(1)) { static bool told = false; if (!told) { told = true; log("geometry shaders aren't drawn"); } } ret(c, 2, 0); }
static void set_list(uint32_t* dst, KCpu* c) {   // (this, start slot, count, array)
    uint32_t start = A(1), n = A(2), arr = A(3);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) dst[start + k] = arr ? rd32(arr + 4 * k) : 0;
    ret(c, 4, 0);
}
static void get_list(const uint32_t* src, KCpu* c) {
    uint32_t start = A(1), n = A(2), arr = A(3);
    for (uint32_t k = 0; k < n && arr; ++k) { uint32_t o = start + k < 16 ? src[start + k] : 0; addref(o); wr32(arr + 4 * k, o); }
    ret(c, 4, 0);
}
static void Dev_VSSetConstantBuffers(KCpu* c) { set_list(g_st.cb[ST_VS], c); }
static void Dev_PSSetConstantBuffers(KCpu* c) { set_list(g_st.cb[ST_PS], c); }
static void Dev_VSSetShaderResources(KCpu* c) { set_list(g_st.srv[ST_VS], c); }
static void Dev_PSSetShaderResources(KCpu* c) { set_list(g_st.srv[ST_PS], c); }
static void Dev_VSSetSamplers(KCpu* c) { set_list(g_st.sampler[ST_VS], c); }
static void Dev_PSSetSamplers(KCpu* c) { set_list(g_st.sampler[ST_PS], c); }
static void Dev_GSSetList(KCpu* c) { ret(c, 4, 0); }
static void Dev_VSGetConstantBuffers(KCpu* c) { get_list(g_st.cb[ST_VS], c); }
static void Dev_PSGetConstantBuffers(KCpu* c) { get_list(g_st.cb[ST_PS], c); }
static void Dev_VSGetShaderResources(KCpu* c) { get_list(g_st.srv[ST_VS], c); }
static void Dev_PSGetShaderResources(KCpu* c) { get_list(g_st.srv[ST_PS], c); }
static void Dev_VSGetSamplers(KCpu* c) { get_list(g_st.sampler[ST_VS], c); }
static void Dev_PSGetSamplers(KCpu* c) { get_list(g_st.sampler[ST_PS], c); }
static void Dev_GSGetList(KCpu* c) { uint32_t n = A(2), arr = A(3); for (uint32_t k = 0; k < n && arr; ++k) wr32(arr + 4 * k, 0); ret(c, 4, 0); }
static void out_obj(uint32_t p, uint32_t o) { if (p) { addref(o); wr32(p, o); } }
static void Dev_VSGetShader(KCpu* c) { out_obj(A(1), g_st.vs); ret(c, 2, 0); }
static void Dev_PSGetShader(KCpu* c) { out_obj(A(1), g_st.ps); ret(c, 2, 0); }
static void Dev_GSGetShader(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, 0); }
static void Dev_IASetInputLayout(KCpu* c) { g_st.layout = A(1); addref(A(1)); ret(c, 2, 0); }
static void Dev_IAGetInputLayout(KCpu* c) { out_obj(A(1), g_st.layout); ret(c, 2, 0); }
static void Dev_IASetVertexBuffers(KCpu* c) {   // (this, start, count, buffers, strides, offsets)
    uint32_t start = A(1), n = A(2), bufs = A(3), strides = A(4), offs = A(5);
    for (uint32_t k = 0; k < n && start + k < 16; ++k) {
        g_st.vb[start + k] = bufs ? rd32(bufs + 4 * k) : 0;
        g_st.vb_stride[start + k] = strides ? rd32(strides + 4 * k) : 0;
        g_st.vb_offset[start + k] = offs ? rd32(offs + 4 * k) : 0;
    }
    ret(c, 6, 0);
}
static void Dev_IAGetVertexBuffers(KCpu* c) {
    uint32_t start = A(1), n = A(2), bufs = A(3), strides = A(4), offs = A(5);
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t s = start + k < 16 ? start + k : 15;
        if (bufs) { addref(g_st.vb[s]); wr32(bufs + 4 * k, g_st.vb[s]); }
        if (strides) wr32(strides + 4 * k, g_st.vb_stride[s]);
        if (offs) wr32(offs + 4 * k, g_st.vb_offset[s]);
    }
    ret(c, 6, 0);
}
static void Dev_IASetIndexBuffer(KCpu* c) { g_st.ib = A(1); g_st.ib_format = A(2); g_st.ib_offset = A(3); ret(c, 4, 0); }
static void Dev_IAGetIndexBuffer(KCpu* c) {
    out_obj(A(1), g_st.ib);
    if (A(2)) wr32(A(2), g_st.ib_format);
    if (A(3)) wr32(A(3), g_st.ib_offset);
    ret(c, 4, 0);
}
static void Dev_IASetPrimitiveTopology(KCpu* c) { g_st.topology = A(1); ret(c, 2, 0); }
static void Dev_IAGetPrimitiveTopology(KCpu* c) { if (A(1)) wr32(A(1), g_st.topology); ret(c, 2, 0); }
static void Dev_OMSetRenderTargets(KCpu* c) {   // (this, count, views, depth view)
    uint32_t n = A(1), arr = A(2);
    for (uint32_t k = 0; k < 8; ++k) g_st.rtv[k] = k < n && arr ? rd32(arr + 4 * k) : 0;
    g_st.dsv = A(3);
    for (uint32_t k = 0; k < 8; ++k) addref(g_st.rtv[k]);
    addref(g_st.dsv);
    ret(c, 4, 0);
}
static void Dev_OMGetRenderTargets(KCpu* c) {
    uint32_t n = A(1), arr = A(2), dsv = A(3);
    for (uint32_t k = 0; arr && k < n; ++k) { uint32_t o = k < 8 ? g_st.rtv[k] : 0; addref(o); wr32(arr + 4 * k, o); }
    out_obj(dsv, g_st.dsv);
    ret(c, 4, 0);
}
static void Dev_OMSetBlendState(KCpu* c) {   // (this, state, float factor[4], sample mask)
    g_st.blend = A(1);
    addref(A(1));
    if (A(2)) std::memcpy(g_st.blend_factor, hptr(A(2)), 16);
    g_st.sample_mask = A(3);
    ret(c, 4, 0);
}
static void Dev_OMGetBlendState(KCpu* c) {
    out_obj(A(1), g_st.blend);
    if (A(2)) std::memcpy(hptr(A(2)), g_st.blend_factor, 16);
    if (A(3)) wr32(A(3), g_st.sample_mask);
    ret(c, 4, 0);
}
static void Dev_OMSetDepthStencilState(KCpu* c) { g_st.depth = A(1); addref(A(1)); g_st.stencil_ref = A(2); ret(c, 3, 0); }
static void Dev_OMGetDepthStencilState(KCpu* c) { out_obj(A(1), g_st.depth); if (A(2)) wr32(A(2), g_st.stencil_ref); ret(c, 3, 0); }
static void Dev_RSSetState(KCpu* c) { g_st.raster = A(1); addref(A(1)); ret(c, 2, 0); }
static void Dev_RSGetState(KCpu* c) { out_obj(A(1), g_st.raster); ret(c, 2, 0); }
static void Dev_RSSetViewports(KCpu* c) {   // D3D10_VIEWPORT: x, y, width, height as integers, then min and max depth
    uint32_t n = A(1), v = A(2);
    if (n && v) {
        for (int k = 0; k < 4; ++k) g_st.vp[k] = (int32_t)rd32(v + 4 * k);
        std::memcpy(g_st.vp_depth, hptr(v + 16), 8);
    }
    ret(c, 3, 0);
}
static void Dev_RSGetViewports(KCpu* c) {
    uint32_t np = A(1), v = A(2);
    if (v) { for (int k = 0; k < 4; ++k) wr32(v + 4 * k, (uint32_t)g_st.vp[k]); std::memcpy(hptr(v + 16), g_st.vp_depth, 8); }
    if (np) wr32(np, 1);
    ret(c, 3, 0);
}
static void Dev_RSSetScissorRects(KCpu* c) { if (A(1) && A(2)) std::memcpy(g_st.scissor, hptr(A(2)), 16); ret(c, 3, 0); }
static void Dev_RSGetScissorRects(KCpu* c) { if (A(2)) std::memcpy(hptr(A(2)), g_st.scissor, 16); if (A(1)) wr32(A(1), 1); ret(c, 3, 0); }
static void Dev_SetPredication(KCpu* c) { ret(c, 3, 0); }
static void Dev_GetPredication(KCpu* c) { if (A(1)) wr32(A(1), 0); if (A(2)) wr32(A(2), 0); ret(c, 3, 0); }
static void Dev_SOSetTargets(KCpu* c) { ret(c, 4, 0); }
static void Dev_SOGetTargets(KCpu* c) { uint32_t n = A(1), arr = A(2); for (uint32_t k = 0; arr && k < n; ++k) wr32(arr + 4 * k, 0); ret(c, 4, 0); }

// ================================================================ clears, copies, updates
static void Dev_ClearRenderTargetView(KCpu* c) {   // (this, view, float colour[4])
    RTV* v = H<RTV>(A(1));
    if (v && v->tex() && A(2)) {
        float col[4];
        std::memcpy(col, hptr(A(2)), 16);
        if (tracing()) log("  clear %ux%u fmt %u%s to %.2f %.2f %.2f %.2f", v->tex()->w, v->tex()->h, v->tex()->format, v->tex()->backbuffer ? " (back buffer)" : "", col[0], col[1], col[2], col[3]);
        // "Tile-based GPU (Mali) help": a view that's the one being drawn to is cleared in the same framebuffer as the
        // draws, so the GPU doesn't end its pass for the clear, and the old contents are marked not needed
        bool tile = kplat::perf(kplat::PERF_TILE_DISCARD);
        if (tile && g_st.rtv[0] == A(1)) bind_targets();
        else glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(v->tex(), nullptr, rtv_mip(v), rtv_layer(v)));
        if (tile) { const GLenum att = GL_COLOR_ATTACHMENT0; glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att); }
        glDisable(GL_SCISSOR_TEST);
        glColorMask(1, 1, 1, 1);
        glClearBufferfv(GL_COLOR, 0, col);
        gl_check("ClearRenderTargetView", false);
    }
    ret(c, 3, 0);
}
static void Dev_ClearDepthStencilView(KCpu* c) {   // (this, view, flags, float depth, UINT8 stencil)
    DSV* v = H<DSV>(A(1));
    if (v && v->tex()) {
        uint32_t flags = A(2);
        float depth = argf(c, 3);
        uint8_t stencil = (uint8_t)A(4);
        if (tracing()) log("  clear depth %ux%u fmt %u serial %llu flags %u to %g / %u", v->tex()->w, v->tex()->h, v->tex()->format,
                           (unsigned long long)v->tex()->serial, flags, depth, stencil);
        bool tile = kplat::perf(kplat::PERF_TILE_DISCARD);   // as for colour clears above
        if (tile && g_st.dsv == A(1)) bind_targets();
        else glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(nullptr, v->tex(), 0, 0, dsv_mip(v)));
        if (tile) {
            bool all = (flags & 3) == 3 || !v->tex()->f.stencil;
            const GLenum att = all ? (v->tex()->f.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT)
                                   : (flags & 1) ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);
        }
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        if ((flags & 3) == 3 && v->tex()->f.stencil) glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, stencil);
        else {
            if (flags & 1) glClearBufferfv(GL_DEPTH, 0, &depth);
            if ((flags & 2) && v->tex()->f.stencil) { GLint s = stencil; glClearBufferiv(GL_STENCIL, 0, &s); }
        }
        gl_check("ClearDepthStencilView", false);
    }
    ret(c, 5, 0);
}
static void Dev_UpdateSubresource(KCpu* c) {   // (this, resource, subresource, box, data, row pitch, depth pitch)
    uint32_t res = A(1), sub = A(2), box = A(3), src = A(4), pitch = A(5);
    if (Buffer* b = H<Buffer>(res)) {
        uint32_t lo = box ? rd32(box) : 0, hi = box ? rd32(box + 12) : b->size;
        hi = std::min(hi, b->size);
        if (lo < hi && src) std::memcpy(b->data() + lo, hptr(src), hi - lo);
        b->changed();
    } else if (Texture* t = H<Texture>(res)) {
        uint32_t mip = sub % t->mips, layer = sub / t->mips;
        int x = 0, y = 0, w = (int)t->mw(mip), h = (int)t->mh(mip);
        if (box) { x = (int)rd32(box); y = (int)rd32(box + 4); w = (int)rd32(box + 12) - x; h = (int)rd32(box + 16) - y; }
        if (w > 0 && h > 0 && src) {
            if (t->needs_gl) upload(t, mip, layer, x, y, w, h, hptr(src), pitch);
            else if (t->staging && !layer && !t->f.bc)
                for (int r = 0; r < h; ++r)
                    std::memcpy(hptr(t->at(mip, x, y + r)), hptr(src) + (size_t)r * pitch, (size_t)w * t->f.bpp);
        }
    }
    ret(c, 7, 0);
}
static void read_back(Texture* src, uint32_t mip, int sx, int sy, int w, int h, uint8_t* dst, size_t pitch, bool to_bgra) {
    if (src->f.gpu_bc || src->target != GL_TEXTURE_2D) return;
    if (kplat::perf(kplat::PERF_SKIP_READBACK)) return;   // "Skip reading pixels back": the game keeps its last copy
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(src, nullptr, mip));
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
// (dsub and ssub: which level, and layer of an array or face of a cube, as Direct3D numbers them)
static void copy_region(Texture* d, uint32_t dsub, int dx, int dy, Texture* s, uint32_t ssub, int sx, int sy, int w, int h) {
    if (!s || !d || w <= 0 || h <= 0) return;
    const uint32_t dm = dsub % d->mips, dl = dsub / d->mips, sm = ssub % s->mips, sl = ssub / s->mips;
    if (!on_gl_thread() && (s->needs_gl || d->needs_gl)) {
        static int n = 0;
        if (n++ < 5) log("copy between GPU textures off the GL thread: skipped");
        return;
    }
    realize(s);
    realize(d);
    if (tracing()) log("  copy %ux%u fmt %u usage %u%s -> %ux%u fmt %u usage %u%s: %dx%d", s->w, s->h, s->format, s->usage, s->backbuffer ? " (back buffer)" : "",
                       d->w, d->h, d->format, d->usage, d->backbuffer ? " (back buffer)" : "", w, h);
    if (d->needs_gl && s->needs_gl && (s->f.gpu_bc || d->f.gpu_bc || s->target != GL_TEXTURE_2D || d->target != GL_TEXTURE_2D)) {
        typedef void (*CopyImage)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei);
        static CopyImage copy_image = (CopyImage)eglGetProcAddress("glCopyImageSubData");
        if (copy_image && s->gl && d->gl && s->f.internal == d->f.internal && s->target == d->target)
            copy_image(s->gl, s->target, (GLint)sm, sx, sy, (GLint)sl, d->gl, d->target, (GLint)dm, dx, dy, (GLint)dl, w, h, 1);
        return;
    }
    if (d->needs_gl && s->needs_gl) {
        if (s->f.depth || d->f.depth) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(nullptr, s));
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_for(nullptr, d));
            glBlitFramebuffer(sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h, GL_DEPTH_BUFFER_BIT | (s->f.stencil ? GL_STENCIL_BUFFER_BIT : 0), GL_NEAREST);
        } else {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(s, nullptr, sm));
            glBindTexture(GL_TEXTURE_2D, d->gl);
            glCopyTexSubImage2D(GL_TEXTURE_2D, (GLint)dm, dx, dy, sx, sy, w, h);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    } else if (!d->needs_gl && s->needs_gl && d->f.bpp == 4 && d->staging) {
        read_back(s, sm, sx, sy, w, h, hptr(d->at(dm, dx, dy)), d->pitch(dm), d->f.bgra);
    } else if (d->needs_gl && !s->needs_gl && s->staging) {
        if (tracing()) {
            const float* f = (const float*)(hptr(s->staging) + ((size_t)sy * s->w + sx) * s->f.bpp);
            size_t n = (size_t)h * s->w * s->f.bpp / 4, nz = 0;
            for (size_t i = 0; i < n; ++i) nz += f[i] != 0;
            log("    staging %#x: %zu of %zu words set; first %g %g %g %g; box from %d,%d", s->staging, nz, n, f[0], f[1], f[2], f[3], sx, sy);
        }
        upload(d, dm, dl, dx, dy, w, h, hptr(s->at(sm, sx, sy)), s->pitch(sm));
    } else if (!d->needs_gl && !s->needs_gl && d->staging && s->staging && !d->f.bc) {
        for (int r = 0; r < h; ++r)
            std::memcpy(hptr(d->at(dm, dx, dy + r)), hptr(s->at(sm, sx, sy + r)), (size_t)w * s->f.bpp);
    }
}
static void Dev_CopyResource(KCpu* c) {   // (this, dst, src)
    Buffer* bd = H<Buffer>(A(1)); Buffer* bs = H<Buffer>(A(2));
    if (bd && bs) { std::memcpy(bd->data(), bs->data(), std::min(bd->size, bs->size)); bd->changed(); }
    else {
        Texture* d = H<Texture>(A(1)); Texture* s = H<Texture>(A(2));
        if (d && s) {   // every level (and layer): the two are alike
            const bool alike = d->mips == s->mips && d->array == s->array && d->depth == 1 && s->depth == 1 && !d->f.depth && !s->f.depth;
            for (uint32_t k = 0; k < (alike ? d->mips * d->array : 1); ++k) {
                const uint32_t m = k % d->mips;
                copy_region(d, k, 0, 0, s, k, 0, 0, (int)std::min(d->mw(m), s->mw(m)), (int)std::min(d->mh(m), s->mh(m)));
            }
        }
    }
    ret(c, 3, 0);
}
static void Dev_CopySubresourceRegion(KCpu* c) {   // (this, dst, dst sub, x, y, z, src, src sub, box)
    uint32_t dx = A(3), dy = A(4), box = A(8);
    Texture* d = H<Texture>(A(1));
    Texture* s = H<Texture>(A(6));
    if (!d || !s) {
        Buffer* bd = H<Buffer>(A(1)); Buffer* bs = H<Buffer>(A(6));
        if (bd && bs) {
            uint32_t lo = box ? rd32(box) : 0, hi = box ? rd32(box + 12) : bs->size;
            if (dx + hi - lo <= bd->size && hi <= bs->size && lo < hi) std::memcpy(bd->data() + dx, bs->data() + lo, hi - lo);
            bd->changed();
        }
    } else {
        const uint32_t dsub = A(2), ssub = A(7);
        int sx = 0, sy = 0, w = (int)s->mw(ssub % s->mips), h = (int)s->mh(ssub % s->mips);
        if (box) { sx = (int)rd32(box); sy = (int)rd32(box + 4); w = (int)rd32(box + 12) - sx; h = (int)rd32(box + 16) - sy; }
        copy_region(d, dsub, (int)dx, (int)dy, s, ssub, sx, sy, w, h);
    }
    ret(c, 9, 0);
}
static void Dev_GenerateMips(KCpu* c) {
    SRV* v = H<SRV>(A(1));
    if (v && v->tex()) realize(v->tex());
    if (v && v->tex() && v->tex()->gl && !v->tex()->f.gpu_bc) { glBindTexture(v->tex()->target, v->tex()->gl); glGenerateMipmap(v->tex()->target); }
    ret(c, 2, 0);
}
static void Dev_ResolveSubresource(KCpu* c) {   // multisampling isn't used here: a plain copy
    Texture* d = H<Texture>(A(1)); Texture* s = H<Texture>(A(3));
    if (d && s) copy_region(d, A(2), 0, 0, s, A(4), 0, 0, (int)std::min(d->mw(A(2) % d->mips), s->mw(A(4) % s->mips)), (int)std::min(d->mh(A(2) % d->mips), s->mh(A(4) % s->mips)));
    ret(c, 6, 0);
}
static void Dev_ClearState(KCpu* c) { g_st = State(); ret(c, 1, 0); }
static void Dev_Flush(KCpu* c) {   // "Skip Flush calls": the driver still sends the work at Present
    if (!kplat::perf(kplat::PERF_SKIP_FLUSH)) glFlush();
    ret(c, 1, 0);
}

// ================================================================ resource creation
static void Dev_CreateBuffer(KCpu* c) {   // (this, D3D10_BUFFER_DESC*, D3D10_SUBRESOURCE_DATA*, out)
    uint32_t desc = A(1), init = A(2), out = A(3);
    auto* b = new Buffer;
    b->size = rd32(desc); b->usage = rd32(desc + 4); b->bind = rd32(desc + 8); b->cpu = rd32(desc + 12);
    b->mem = galloc(std::max(16u, (b->size + 15) & ~15u), true);
    if (!b->mem) { delete b; ret(c, 4, 0x8007000Eu); return; }
    if (init && rd32(init)) std::memcpy(b->data(), hptr(rd32(init)), b->size);
    b->wants_gl = (b->bind & 3) != 0;   // vertex or index data goes to the GPU (when first drawn); constant buffers stay in memory
    if (out) wr32(out, wrap(b, c_buffer));
    ret(c, 4, S_OK);
}
static uint32_t new_texture(uint32_t w, uint32_t h, uint32_t mips, uint32_t array, uint32_t format, uint32_t usage, uint32_t bind, uint32_t cpu, uint32_t misc) {
    auto* t = new Texture;
    t->w = w; t->h = h; t->mips = mips; t->array = array ? array : 1; t->format = format; t->usage = usage; t->bind = bind; t->cpu = cpu; t->misc = misc;
    if (!make_texture(t)) { delete t; return 0; }
    gl_check("CreateTexture2D");
    return wrap(t, c_texture);
}
static void Dev_CreateTexture2D(KCpu* c) {   // (this, D3D10_TEXTURE2D_DESC*, D3D10_SUBRESOURCE_DATA*, out)
    uint32_t desc = A(1), init = A(2), out = A(3);
    uint32_t o = new_texture(rd32(desc), rd32(desc + 4), rd32(desc + 8), rd32(desc + 12), rd32(desc + 16), rd32(desc + 28),
                             rd32(desc + 32), rd32(desc + 36), rd32(desc + 40));
    if (!o) {
        log("CreateTexture2D %ux%u format %u bind %X usage %u failed", rd32(desc), rd32(desc + 4), rd32(desc + 16), rd32(desc + 32), rd32(desc + 28));
        if (out) wr32(out, 0);
        ret(c, 4, E_INVALIDARG);
        return;
    }
    Texture* t = H<Texture>(o);
    t->samples = rd32(desc + 20);
    { static int n = 0; if (kiln_switch("KILN_D10THREADS") && n++ < 400) log("CreateTexture2D %ux%u on thread %u, gl %u, context %p", t->w, t->h, c->thread_id, t->gl, (void*)eglGetCurrentContext()); }
    if (init) {
        for (uint32_t l = 0; l < t->array; ++l)
            for (uint32_t m = 0; m < t->mips; ++m) {
                uint32_t sd = init + 12 * (l * t->mips + m);
                if (!rd32(sd)) continue;
                if (t->needs_gl) upload(t, m, l, 0, 0, (int)t->mw(m), (int)t->mh(m), hptr(rd32(sd)), rd32(sd + 4));
                else if (!l && t->staging)
                    for (uint32_t r = 0; r < t->rows(m); ++r) std::memcpy(hptr(t->at(m, 0, 0)) + (size_t)r * t->pitch(m), hptr(rd32(sd)) + (size_t)r * rd32(sd + 4), t->pitch(m));
            }
    }
    if (out) wr32(out, o);
    ret(c, 4, S_OK);
}
static void init_mips(Texture* t, uint32_t init) {   // D3D10_SUBRESOURCE_DATA per mip: data, row pitch, slice pitch
    for (uint32_t m = 0; m < t->mips; ++m) {
        uint32_t sd = init + 12 * m;
        if (!rd32(sd) || !t->needs_gl) continue;
        uint32_t rows = t->f.bc ? (t->mh(m) + 3) / 4 : t->mh(m);
        uint32_t slice = rd32(sd + 8) ? rd32(sd + 8) : rd32(sd + 4) * rows;
        for (uint32_t z = 0; z < t->md(m); ++z)
            upload(t, m, z, 0, 0, (int)t->mw(m), (int)t->mh(m), hptr(rd32(sd) + z * slice), rd32(sd + 4));
    }
}
static void Dev_CreateTexture1D(KCpu* c) {   // (this, D3D10_TEXTURE1D_DESC*, data, out): a texture one row high
    uint32_t d = A(1), init = A(2), out = A(3);
    if (rd32(d + 8) > 1) { if (out) wr32(out, 0); log("1D texture arrays aren't supported"); ret(c, 4, E_NOTIMPL); return; }
    uint32_t o = new_texture(rd32(d), 1, rd32(d + 4), 1, rd32(d + 12), rd32(d + 16), rd32(d + 20), rd32(d + 24), rd32(d + 28));
    if (!o) { if (out) wr32(out, 0); ret(c, 4, E_INVALIDARG); return; }
    if (init) init_mips(H<Texture>(o), init);
    if (out) wr32(out, o);
    ret(c, 4, S_OK);
}
static void Dev_CreateTexture3D(KCpu* c) {   // (this, D3D10_TEXTURE3D_DESC*, data, out)
    uint32_t d = A(1), init = A(2), out = A(3);
    auto* t = new Texture;
    t->w = rd32(d); t->h = rd32(d + 4); t->depth = std::max(1u, rd32(d + 8)); t->mips = rd32(d + 12); t->format = rd32(d + 16);
    t->usage = rd32(d + 20); t->bind = rd32(d + 24); t->cpu = rd32(d + 28); t->misc = rd32(d + 32);
    if (t->usage == 3 || t->usage == 2 || !make_texture(t)) {
        if (t->usage == 3 || t->usage == 2) log("staging and dynamic 3D textures aren't supported");
        delete t; if (out) wr32(out, 0); ret(c, 4, E_INVALIDARG); return;
    }
    gl_check("CreateTexture3D");
    if (init) init_mips(t, init);
    if (out) wr32(out, wrap(t, c_texture));
    ret(c, 4, S_OK);
}
template <typename V> static void make_view(KCpu* c, ComClass& cls) {   // (this, resource, desc, out)
    uint32_t res = A(1), desc = A(2), out = A(3);
    if (!H<Texture>(res)) { if (out) wr32(out, 0); ret(c, 4, E_INVALIDARG); return; }
    auto* v = new V;
    v->res = res;
    addref(res);
    if (desc) { v->format = rd32(desc); v->dim = rd32(desc + 4); for (int k = 0; k < 6; ++k) v->desc_raw[k] = rd32(desc + 8 + 4 * k); }
    else v->format = H<Texture>(res)->format;
    if (out) wr32(out, wrap(v, cls));
    ret(c, 4, S_OK);
}
static void Dev_CreateShaderResourceView(KCpu* c) { make_view<SRV>(c, c_srv); }
static void Dev_CreateRenderTargetView(KCpu* c) { make_view<RTV>(c, c_rtv); }
static void Dev_CreateDepthStencilView(KCpu* c) { make_view<DSV>(c, c_dsv); }
static void Dev_CreateInputLayout(KCpu* c) {   // (this, D3D10_INPUT_ELEMENT_DESC*, count, bytecode, length, out)
    uint32_t descs = A(1), n = A(2), out = A(5);
    auto* il = new InputLayout;
    uint32_t next[16] = {};
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t d = descs + 28 * k;
        LayoutElem e;
        e.name = gstr(rd32(d));
        for (char& ch : e.name) ch = (char)toupper((unsigned char)ch);
        e.index = rd32(d + 4); e.format = rd32(d + 8); e.slot = rd32(d + 12); e.offset = rd32(d + 16);
        e.instance = rd32(d + 20); e.step = rd32(d + 24);
        if (e.slot >= 16) continue;
        if (e.offset == 0xFFFFFFFFu) e.offset = next[e.slot];
        GLint cnt; GLenum ty; GLboolean nm; bool bg;
        uint32_t size = 16;
        if (vertex_format(e.format, cnt, ty, nm, bg)) size = ty == GL_UNSIGNED_INT_2_10_10_10_REV ? 4 : (uint32_t)cnt * (ty == GL_FLOAT || ty == GL_UNSIGNED_INT ? 4 : ty == GL_HALF_FLOAT || ty == GL_SHORT || ty == GL_UNSIGNED_SHORT ? 2 : 1);
        next[e.slot] = e.offset + size;
        il->elems.push_back(e);
    }
    if (out) wr32(out, wrap(il, c_layout));
    ret(c, 6, S_OK);
}
// ---------------------------------------------------------------- D3D10ReflectShader: what a shader binds (its
// constant buffers, textures and samplers), read from the bytecode's RDEF chunk. Kept in guest memory, so the names
// it hands out stay readable while the reflection object lives.
struct Reflection : D10Obj {
    uint32_t code = 0, size = 0;   // a guest copy of the bytecode
    uint32_t rdef = 0;             // guest address of the RDEF chunk's data (0: none)
    uint32_t ncb = 0, nbind = 0, bind_off = 0;
    bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0xD40E20B6; }
    ~Reflection() override { if (code) gfree(code); }
};
static ComClass c_reflect{"ID3D10ShaderReflection"};
static void Refl_GetDesc(KCpu* c) {   // (this, D3D10_SHADER_DESC*)
    Reflection* r = H<Reflection>(A(0));
    uint32_t d = A(1);
    if (!r || !d) { ret(c, 2, E_INVALIDARG); return; }
    std::memset(hptr(d), 0, 112);
    wr32(d, rd32(r->code + 0) ? 0x40 : 0);   // version: shader model 4 (the exact type isn't needed here)
    wr32(d + 12, r->ncb);
    wr32(d + 16, r->nbind);
    ret(c, 2, S_OK);
}
static void Refl_GetResourceBindingDesc(KCpu* c) {   // (this, index, D3D10_SHADER_INPUT_BIND_DESC*)
    Reflection* r = H<Reflection>(A(0));
    uint32_t i = A(1), d = A(2);
    if (!r || !d || i >= r->nbind) { ret(c, 3, E_INVALIDARG); return; }
    uint32_t b = r->rdef + r->bind_off + 32 * i;   // name, type, return type, dimension, samples, bind point, count, flags
    wr32(d, r->rdef + rd32(b));
    wr32(d + 4, rd32(b + 4));
    wr32(d + 8, rd32(b + 20));
    wr32(d + 12, rd32(b + 24));
    wr32(d + 16, rd32(b + 28));
    wr32(d + 20, rd32(b + 8));
    wr32(d + 24, rd32(b + 12));
    wr32(d + 28, rd32(b + 16));
    ret(c, 3, S_OK);
}
static void Refl_Fail2(KCpu* c) { ret(c, 2, 0); }    // constant buffer by index / name: not given out
static void Refl_Param(KCpu* c) { ret(c, 3, E_INVALIDARG); }
static void D3D10ReflectShader(KCpu* c) {   // (bytecode, length, ID3D10ShaderReflection** out)
    uint32_t src = A(0), len = A(1), out = A(2);
    if (out) wr32(out, 0);
    if (!src || len < 32) { ret(c, 3, E_INVALIDARG); return; }
    auto* r = new Reflection;
    r->size = len;
    r->code = galloc(len, false);
    std::memcpy(hptr(r->code), hptr(src), len);
    uint32_t nchunks = rd32(r->code + 28);
    for (uint32_t k = 0; k < nchunks && 32 + 4 * k < len; ++k) {
        uint32_t off = rd32(r->code + 32 + 4 * k);
        if (off + 8 > len) continue;
        if (rd32(r->code + off) == 0x46454452u) {   // "RDEF"
            r->rdef = r->code + off + 8;
            r->ncb = rd32(r->rdef);
            r->nbind = rd32(r->rdef + 8);
            r->bind_off = rd32(r->rdef + 12);
        }
    }
    static bool built = false;
    if (!built) {
        built = true;
        c_reflect.methods = {{"QueryInterface", 3, D10_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, D10_Release},
                             {"GetDesc", 2, Refl_GetDesc}, {"GetConstantBufferByIndex", 2, Refl_Fail2},
                             {"GetConstantBufferByName", 2, Refl_Fail2}, {"GetResourceBindingDesc", 3, Refl_GetResourceBindingDesc},
                             {"GetInputParameterDesc", 3, Refl_Param}, {"GetOutputParameterDesc", 3, Refl_Param}};
    }
    uint32_t o = wrap(r, c_reflect);
    if (out) wr32(out, o);
    ret(c, 3, S_OK);
}
static void make_shader(KCpu* c, bool vertex, int nargs) {   // (this, bytecode, length, [...], out last)
    uint32_t code = A(1), len = A(2), out = A(nargs - 1);
    auto* s = new Shader;
    s->vertex = vertex;
    s->id = g_next_shader_id++;
    s->code.assign(hptr(code), hptr(code) + len);
    if (kiln_switch("KILN_D10REFLTEST")) {   // checks D3D10ReflectShader's reading of this shader's bindings
        static int n = 0;
        if (n++ < 6) {
            uint32_t args = galloc(16, true);
            KCpu* cc = c;
            uint32_t saved = cc->esp;
            // (bytecode, length, out) as a guest stdcall would pass them, then GetResourceBindingDesc for each binding
            cc->esp -= 16; wr32(cc->esp, 0); wr32(cc->esp + 4, code); wr32(cc->esp + 8, len); wr32(cc->esp + 12, args);
            D3D10ReflectShader(cc);
            cc->esp = saved;
            Reflection* r = H<Reflection>(rd32(args));
            for (uint32_t k = 0; r && k < r->nbind; ++k) {
                uint32_t b = r->rdef + r->bind_off + 32 * k;
                log("reflect test: shader %u binding %u: %s type %u slot %u", n, k, gstr(r->rdef + rd32(b)).c_str(), rd32(b + 4), rd32(b + 20));
            }
        }
    }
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
    if (out) wr32(out, wrap(s, vertex ? c_vs : c_ps));
    ret(c, nargs, S_OK);
}
static void Dev_CreateVertexShader(KCpu* c) { make_shader(c, true, 4); }
static void Dev_CreatePixelShader(KCpu* c) { make_shader(c, false, 4); }
static void geometry_shader(KCpu* c, int nargs) {
    auto* s = new Shader;
    s->geometry = true;
    s->id = g_next_shader_id++;
    uint32_t out = A(nargs - 1);
    if (out) wr32(out, wrap(s, c_gs));
    ret(c, nargs, S_OK);
}
static void Dev_CreateGeometryShader(KCpu* c) { geometry_shader(c, 4); }
static void Dev_CreateGeometryShaderWithStreamOutput(KCpu* c) { geometry_shader(c, 7); }
template <typename T, size_t N> static void make_state(KCpu* c, ComClass& cls) {   // (this, desc, out)
    auto* s = new T;
    std::memcpy(s->d, hptr(A(1)), N);
    if (A(2)) wr32(A(2), wrap(s, cls));
    ret(c, 3, S_OK);
}
static void Dev_CreateBlendState(KCpu* c) { make_state<BlendState, 68>(c, c_blend); }
static void Dev_CreateDepthStencilState(KCpu* c) { make_state<DepthState, 52>(c, c_depth); }
static void Dev_CreateRasterizerState(KCpu* c) { make_state<RasterState, 40>(c, c_raster); }
static GLenum wrap_mode(uint32_t a) {
    switch (a) { case 2: case 5: return GL_MIRRORED_REPEAT; case 3: case 4: return GL_CLAMP_TO_EDGE; default: return GL_REPEAT; }
}
// a sampler's GL sampler, made on first use (on the GL thread)
static GLuint sampler_gl(SamplerState* s) {
    if (s->gl) return s->gl;
    const uint8_t* d = s->d;
    glGenSamplers(1, &s->gl);
    uint32_t filter = u32at(d, 0);
    bool aniso = (filter & 0x55) == 0x55;
    bool min_lin = aniso || (filter & 0x10), mag_lin = aniso || (filter & 0x04), mip_lin = aniso || (filter & 0x01);
    glSamplerParameteri(s->gl, GL_TEXTURE_MIN_FILTER, min_lin ? (mip_lin ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (mip_lin ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST));
    glSamplerParameteri(s->gl, GL_TEXTURE_MAG_FILTER, mag_lin ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(s->gl, GL_TEXTURE_WRAP_S, wrap_mode(u32at(d, 4)));
    glSamplerParameteri(s->gl, GL_TEXTURE_WRAP_T, wrap_mode(u32at(d, 8)));
    glSamplerParameteri(s->gl, GL_TEXTURE_WRAP_R, wrap_mode(u32at(d, 12)));
    float minlod, maxlod;
    std::memcpy(&minlod, d + 44, 4);
    std::memcpy(&maxlod, d + 48, 4);
    glSamplerParameterf(s->gl, GL_TEXTURE_MIN_LOD, minlod);
    glSamplerParameterf(s->gl, GL_TEXTURE_MAX_LOD, std::min(maxlod, 1000.0f));
    if (filter & 0x80) {   // comparison filters: shadow maps
        glSamplerParameteri(s->gl, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glSamplerParameteri(s->gl, GL_TEXTURE_COMPARE_FUNC, compare(u32at(d, 24)));
    }
    return s->gl;
}
// the sampler without filtering (nearest texel, nearest level); the default one for no sampler at all
static GLuint sampler_nearest(SamplerState* s) {
    static GLuint plain = 0;
    GLuint* slot = s ? &s->nearest : &plain;
    if (*slot) return *slot;
    glGenSamplers(1, slot);
    glSamplerParameteri(*slot, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glSamplerParameteri(*slot, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    if (s) {
        glSamplerParameteri(*slot, GL_TEXTURE_WRAP_S, wrap_mode(u32at(s->d, 4)));
        glSamplerParameteri(*slot, GL_TEXTURE_WRAP_T, wrap_mode(u32at(s->d, 8)));
        glSamplerParameteri(*slot, GL_TEXTURE_WRAP_R, wrap_mode(u32at(s->d, 12)));
        if (u32at(s->d, 0) & 0x80) {
            glSamplerParameteri(*slot, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glSamplerParameteri(*slot, GL_TEXTURE_COMPARE_FUNC, compare(u32at(s->d, 24)));
        }
    }
    return *slot;
}
static void Dev_CreateSamplerState(KCpu* c) {
    auto* s = new SamplerState;
    std::memcpy(s->d, hptr(A(1)), 52);
    if (A(2)) wr32(A(2), wrap(s, c_sampler));
    ret(c, 3, S_OK);
}
static void Dev_CreateQuery(KCpu* c) {   // (this, D3D10_QUERY_DESC*, out); also predicates and counters
    auto* q = new Query;
    q->type = A(1) ? rd32(A(1)) : 0;
    if (A(2)) wr32(A(2), wrap(q, c_query));
    ret(c, 3, S_OK);
}
static void Dev_CreateCounter(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_INVALIDARG); }
static void Dev_CheckFormatSupport(KCpu* c) {
    Fmt f;
    bool ok = format_of(A(1), f);
    if (A(2)) wr32(A(2), ok ? (f.depth ? 0x10000 | 0x20 | 0x1 | 0x2 : 0x1 | 0x2 | 0x20 | 0x80 | 0x100 | 0x4000 | 0x8000 | 0x40000) : 0);
    ret(c, 3, ok ? S_OK : E_FAIL);
}
static void Dev_CheckMultisampleQualityLevels(KCpu* c) { if (A(3)) wr32(A(3), A(2) == 1 ? 1 : 0); ret(c, 4, S_OK); }
static void Dev_CheckCounterInfo(KCpu* c) { if (A(1)) std::memset(hptr(A(1)), 0, 12); ret(c, 2, 0); }
static void Dev_CheckCounter(KCpu* c) { ret(c, 10, E_INVALIDARG); }
static void Dev_GetCreationFlags(KCpu* c) { ret(c, 1, 0); }
static void Dev_OpenSharedResource(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 4, E_NOTIMPL); }
static void Dev_SetTextFilterSize(KCpu* c) { ret(c, 3, 0); }
static void Dev_GetTextFilterSize(KCpu* c) { if (A(1)) wr32(A(1), 0); if (A(2)) wr32(A(2), 0); ret(c, 3, 0); }
static void Dev_GetDeviceRemovedReason(KCpu* c) { ret(c, 1, S_OK); }
static void Dev_SetExceptionMode(KCpu* c) { ret(c, 2, S_OK); }
static void Dev_GetExceptionMode(KCpu* c) { ret(c, 1, 0); }

// ================================================================ resources' and views' own methods
static uint32_t g_dev11 = 0, g_ctx11 = 0;
static void Child_GetDevice(KCpu* c) { out_obj(A(1), g_d3d11 ? g_dev11 : g_device); ret(c, 2, 0); }
static void Res_GetType(KCpu* c) { if (A(1)) wr32(A(1), H<Buffer>(A(0)) ? 1 : 3); ret(c, 2, 0); }
static void Res_SetEvictionPriority(KCpu* c) { ret(c, 2, 0); }
static void Res_GetEvictionPriority(KCpu* c) { ret(c, 1, 0); }
static void Buf_Map(KCpu* c) {   // (this, map type, flags, void** data)
    Buffer* b = H<Buffer>(A(0));
    if (!b) { ret(c, 4, E_INVALIDARG); return; }
    // WRITE_DISCARD. Small buffers get fresh GL storage (no waiting for draws still using the old); for big ones
    // (DMC4 discards a 10 MB one) that costs more than it saves: 0.7 ms each, for a few KB of new data
    if (A(1) == 4) { b->changed(); b->orphan = b->gl != 0 && b->size <= 256 * 1024; }
    if (A(3)) wr32(A(3), b->mem);
    ret(c, 4, S_OK);
}
static void Buf_Unmap(KCpu* c) { if (Buffer* b = H<Buffer>(A(0))) b->changed(); ret(c, 1, 0); }
static void Buf_GetDesc(KCpu* c) {
    Buffer* b = H<Buffer>(A(0));
    uint32_t d = A(1);
    if (b && d) { wr32(d, b->size); wr32(d + 4, b->usage); wr32(d + 8, b->bind); wr32(d + 12, b->cpu); wr32(d + 16, 0); }
    ret(c, 2, 0);
}
static void Tex_Map(KCpu* c) {   // (this, subresource, map type, flags, D3D10_MAPPED_TEXTURE2D*)
    Texture* t = H<Texture>(A(0));
    uint32_t out = A(4);
    const uint32_t m = A(1);
    if (!t || !t->staging || m >= t->mips) { if (out) wr32(out, 0); ret(c, 5, E_INVALIDARG); return; }
    if (out) { wr32(out, t->at(m, 0, 0)); wr32(out + 4, t->pitch(m)); }
    if (tracing()) log("  map %ux%u fmt %u type %u from %#x", t->w, t->h, t->format, A(2), rd32(c->esp));
    ret(c, 5, S_OK);
}
static void Tex_Unmap(KCpu* c) {
    Texture* t = H<Texture>(A(0));
    const uint32_t m = A(1);
    if (t && t->needs_gl && t->staging && m < t->mips) upload(t, m, 0, 0, 0, (int)t->mw(m), (int)t->mh(m), hptr(t->at(m, 0, 0)), t->pitch(m));
    ret(c, 2, 0);
}
static void Tex_GetDesc(KCpu* c) {
    Texture* t = H<Texture>(A(0));
    uint32_t d = A(1);
    if (t && d) {
        wr32(d, t->w); wr32(d + 4, t->h); wr32(d + 8, t->mips); wr32(d + 12, t->array); wr32(d + 16, t->format);
        wr32(d + 20, t->samples ? t->samples : 1); wr32(d + 24, 0); wr32(d + 28, t->usage); wr32(d + 32, t->bind); wr32(d + 36, t->cpu);
        wr32(d + 40, t->misc);
    }
    ret(c, 2, 0);
}
static void View_GetResource(KCpu* c) { View* v = H<View>(A(0)); out_obj(A(1), v ? v->res : 0); ret(c, 2, 0); }
static void View_GetDesc(KCpu* c) {
    View* v = H<View>(A(0));
    uint32_t d = A(1);
    if (v && d) { wr32(d, v->format); wr32(d + 4, v->dim ? v->dim : 4); for (int k = 0; k < 4; ++k) wr32(d + 8 + 4 * k, v->desc_raw[k]); }
    ret(c, 2, 0);
}
static void Blend_GetDesc(KCpu* c) { if (BlendState* s = H<BlendState>(A(0))) if (A(1)) std::memcpy(hptr(A(1)), s->d, 68); ret(c, 2, 0); }
static void Depth_GetDesc(KCpu* c) { if (DepthState* s = H<DepthState>(A(0))) if (A(1)) std::memcpy(hptr(A(1)), s->d, 52); ret(c, 2, 0); }
static void Raster_GetDesc(KCpu* c) { if (RasterState* s = H<RasterState>(A(0))) if (A(1)) std::memcpy(hptr(A(1)), s->d, 40); ret(c, 2, 0); }
static void Sampler_GetDesc(KCpu* c) { if (SamplerState* s = H<SamplerState>(A(0))) if (A(1)) std::memcpy(hptr(A(1)), s->d, 52); ret(c, 2, 0); }
// queries finish at once: events are done, occlusion counts a sample, timestamps run off the clock
static void Query_Begin(KCpu* c) { ret(c, 1, 0); }
static void Query_End(KCpu* c) { ret(c, 1, 0); }
static void Query_GetData(KCpu* c) {   // (this, data, size, flags)
    uint32_t data = A(1), size = A(2);
    if (data && size) {
        std::memset(hptr(data), 0, size);
        if (size >= 4) wr32(data, 1);
    }
    ret(c, 4, S_OK);
}
static void Query_GetDataSize(KCpu* c) { Query* q = H<Query>(A(0)); ret(c, 1, q && (q->type == 1 || q->type == 2) ? 8 : 4); }
static void Query_GetDesc(KCpu* c) { Query* q = H<Query>(A(0)); if (A(1)) { wr32(A(1), q ? q->type : 0); wr32(A(1) + 4, 0); } ret(c, 2, 0); }

// ================================================================ DXGI
static void Obj_GetParent(KCpu* c) {   // (this, riid, out): device -> adapter -> factory; swap chain -> factory
    uint32_t self = A(0), out = A(2);
    uint32_t d1 = A(1) ? rd32(A(1)) : 0;
    uint32_t r = 0;
    if (H<DxgiDevice>(self)) r = g_adapter;
    else if (H<Adapter>(self) || H<SwapChain>(self) || H<Output>(self)) r = d1 == 0x2411E7E1 || d1 == 0x29038F61 ? g_adapter : g_factory;
    if (!r) { if (out) wr32(out, 0); ret(c, 3, E_NOINTERFACE); return; }
    out_obj(out, r);
    ret(c, 3, S_OK);
}
static void Obj_GetPrivateData(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 4, DXGI_ERROR_NOT_FOUND); }
static void Obj_SetPrivateData(KCpu* c) { ret(c, 4, S_OK); }
static void Obj_SetPrivateDataInterface(KCpu* c) { ret(c, 3, S_OK); }
static void DxDev_GetAdapter(KCpu* c) { out_obj(A(1), g_adapter); ret(c, 2, S_OK); }
static void DxDev_CreateSurface(KCpu* c) { if (A(5)) wr32(A(5), 0); ret(c, 6, E_NOTIMPL); }
static void DxDev_QueryResourceResidency(KCpu* c) { uint32_t st = A(2), n = A(3); for (uint32_t k = 0; st && k < n; ++k) wr32(st + 4 * k, 1); ret(c, 4, S_OK); }
static void DxDev_SetGPUThreadPriority(KCpu* c) { ret(c, 2, S_OK); }
static void DxDev_GetGPUThreadPriority(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, S_OK); }
static void Adp_EnumOutputs(KCpu* c) {
    if (A(1) != 0) { if (A(2)) wr32(A(2), 0); ret(c, 3, DXGI_ERROR_NOT_FOUND); return; }
    out_obj(A(2), g_output);
    ret(c, 3, S_OK);
}
static void Adp_GetDesc(KCpu* c) {   // DXGI_ADAPTER_DESC (32-bit): description, ids, memory sizes, LUID
    uint32_t d = A(1);
    std::memset(hptr(d), 0, 292);
    gputws(d, u"PocketKiln OpenGL ES");
    wr32(d + 256, 0x1414); wr32(d + 260, 0x8c);
    wr32(d + 272, 1024u << 20);   // dedicated video memory
    wr32(d + 280, 1024u << 20);   // shared system memory
    wr32(d + 284, 1);
    ret(c, 2, S_OK);
}
static void Adp_CheckInterfaceSupport(KCpu* c) { if (A(2)) { wr32(A(2), 0); wr32(A(2) + 4, 0x000A0000); } ret(c, 3, S_OK); }
static int screen_w() { int w = 0, h = 0; if (!kplat::display_size(&w, &h)) w = 1280; return w; }
static int screen_h() { int w = 0, h = 0; if (!kplat::display_size(&w, &h)) h = 720; return h; }
static void Out_GetDesc(KCpu* c) {   // DXGI_OUTPUT_DESC (32-bit)
    uint32_t d = A(1);
    std::memset(hptr(d), 0, 92);
    gputws(d, u"\\\\.\\DISPLAY1");
    wr32(d + 72, (uint32_t)screen_w()); wr32(d + 76, (uint32_t)screen_h());
    wr32(d + 80, 1); wr32(d + 84, 1); wr32(d + 88, 0x50001);
    ret(c, 2, S_OK);
}
static void mode_desc(uint32_t d, uint32_t fmt, uint32_t w = 0, uint32_t h = 0) {
    wr32(d, w ? w : (uint32_t)screen_w()); wr32(d + 4, h ? h : (uint32_t)screen_h());
    wr32(d + 8, 60); wr32(d + 12, 1); wr32(d + 16, fmt); wr32(d + 20, 0); wr32(d + 24, 0);
}
// The modes the "monitor" offers: the usual ones up to 1920x1080
static std::vector<std::pair<uint32_t, uint32_t>> display_modes() {
    std::vector<std::pair<uint32_t, uint32_t>> m = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 960}};
    m.push_back({1920, 1080});
    // with "fill_screen", also the phone-shaped one the game is set to. (Offering only the phone's own size made DMC4's
    // PC Settings crash: it skips modes wider than 2:1, and with none left it reads a missing name.)
    if (g_fill_w && std::find(m.begin(), m.end(), std::make_pair(g_fill_w, g_fill_h)) == m.end()) m.push_back({g_fill_w, g_fill_h});
    return m;
}
static void Out_GetDisplayModeList(KCpu* c) {   // (this, format, flags, count*, DXGI_MODE_DESC*)
    uint32_t num = A(3), desc = A(4);
    auto modes = display_modes();
    if (!desc) { if (num) wr32(num, (uint32_t)modes.size()); ret(c, 5, S_OK); return; }
    uint32_t n = num ? std::min<uint32_t>(rd32(num), (uint32_t)modes.size()) : 0;
    for (uint32_t i = 0; i < n; ++i) mode_desc(desc + i * 28, A(1), modes[i].first, modes[i].second);
    if (num) wr32(num, n);
    ret(c, 5, n < modes.size() ? 0x887A0003u /* DXGI_ERROR_MORE_DATA */ : S_OK);
}
static void Out_FindClosestMatchingMode(KCpu* c) {   // (this, wanted, closest, device): the wanted size if offered
    uint32_t want = A(1), fmt = want && rd32(want + 16) ? rd32(want + 16) : 28, w = 0, h = 0;
    if (want)
        for (auto& m : display_modes()) if (m.first == rd32(want) && m.second == rd32(want + 4)) { w = m.first; h = m.second; }
    mode_desc(A(2), fmt, w, h);
    ret(c, 4, S_OK);
}
static void Out_WaitForVBlank(KCpu* c) { ret(c, 1, S_OK); }
static void Fac_EnumAdapters(KCpu* c) {
    if (A(1) != 0) { if (A(2)) wr32(A(2), 0); ret(c, 3, DXGI_ERROR_NOT_FOUND); return; }
    out_obj(A(2), g_adapter);
    ret(c, 3, S_OK);
}
static void Fac_MakeWindowAssociation(KCpu* c) { ret(c, 3, S_OK); }
static void Fac_GetWindowAssociation(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, S_OK); }
static uint32_t make_swapchain(uint32_t desc);
static void Fac_CreateSwapChain(KCpu* c) { if (A(3)) wr32(A(3), make_swapchain(A(2))); ret(c, 4, S_OK); }
static void Fac_CreateSoftwareAdapter(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_NOTIMPL); }

// ================================================================ swap chain and Present
static GLuint g_blit_prog = 0, g_blit_vbo = 0;
// At a frame's end (before the swap): start a capture asked for, or finish the one just traced
static void capture_step(Texture* bb) {
    if (g_cap_log && g_frame_no >= g_cap_frame) {   // a traced frame is done: its final picture; after two, the "done" mark
        if (bb && bb->gl) {
            std::vector<uint8_t> img((size_t)bb->w * bb->h * 4);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(bb, nullptr));
            glReadPixels(0, 0, (GLint)bb->w, (GLint)bb->h, GL_RGBA, GL_UNSIGNED_BYTE, img.data());
            if (FILE* f = fopen((g_cap_dir + "/final_" + std::to_string(g_frame_no) + ".ppm").c_str(), "wb")) {
                fprintf(f, "P6 %u %u 255\n", bb->w, bb->h);
                for (size_t i = 0; i < (size_t)bb->w * bb->h; ++i) fwrite(&img[i * 4], 1, 3, f);
                fclose(f);
            }
        }
        fprintf(g_cap_log, "end of frame %d: %d draws, %d GL errors so far\n\n", g_frame_no, g_draws, g_gl_errors);
        if (g_frame_no < g_cap_frame + 1) return;   // two frames, in case one is a light one
        fclose(g_cap_log);
        g_cap_log = nullptr;
        if (FILE* f = fopen((g_cap_dir + "/done.txt").c_str(), "w")) { fputs("done\n", f); fclose(f); }
        g_cap_state = 0;
        log("frame capture done: frame %d into %s", g_cap_frame, g_cap_dir.c_str());
        return;
    }
    if (g_cap_state != 1 || g_cap_log) return;
    std::string dir;
    { std::lock_guard<std::mutex> lk(g_cap_mutex); dir = g_cap_dir; }
    mkdir(dir.c_str(), 0755);
    g_cap_log = fopen((dir + "/trace.txt").c_str(), "w");
    if (!g_cap_log) { log("frame capture: can't write to %s", dir.c_str()); g_cap_state = 0; return; }
    g_cap_state = 2;
    g_cap_frame = g_frame_no + 1;
    g_dump_k = g_float_k = 0;
    g_shown_shaders.clear();
    fprintf(g_cap_log, "PocketKiln frame capture, frame %d\nGPU: %s / %s / %s\nGLSL: %s\nextensions:\n", g_cap_frame,
            (const char*)glGetString(GL_VENDOR), (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION),
            (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));
    GLint ne = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &ne);
    for (GLint i = 0; i < ne; ++i) fprintf(g_cap_log, "  %s\n", (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i));
    GLint lim[4] = {};
    glGetIntegerv(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, &lim[0]);
    glGetIntegerv(GL_MIN_PROGRAM_TEXEL_OFFSET, &lim[1]);
    glGetIntegerv(GL_MAX_PROGRAM_TEXEL_OFFSET, &lim[2]);
    glGetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &lim[3]);
    fprintf(g_cap_log, "vertex textures %d, texel offsets %d..%d, vertex uniform vectors %d\n\n", lim[0], lim[1], lim[2], lim[3]);
    FILE* keep = g_cap_log;   // this note to the game log
    g_cap_log = nullptr;
    log("frame capture: frame %d into %s", g_cap_frame, dir.c_str());
    g_cap_log = keep;
}
extern std::atomic<int> g_bb_w, g_bb_h;    // rt_d3d9.cpp: the picture's size, which taps and the cursor map onto
extern std::atomic<uint32_t> g_presents;   // and frames shown (the pointer's clicks are paced by them)
static void present(SwapChain* sc) {
    drain_dead();
    ring_next();
    g_bb_w = (int)sc->w; g_bb_h = (int)sc->h;
    g_presents++;
    if (const char* w = kiln_switch("KILN_DTIDUMP")) {   // "<table>,<frame>": MT Framework's registered class names
        static uint32_t tab = 0; static int at = 0;
        if (!tab) sscanf(w, "%x,%d", &tab, &at);
        if (g_frame_no == at)
            for (int b = 0; b < 256; ++b)
                for (uint32_t e = rd32(tab + 4 * b); e; e = rd32(e + 0x14)) log("dti %08X %s", rd32(e + 0x1c), gstr(rd32(e + 4)).c_str());
    }
    if (const char* w = kiln_switch("KILN_D10DIFF")) {   // "<pointer>,<length>,<frame a>,<frame b>": dwords that differ
        static uint32_t pa = 0, len = 0; static int fa = 0, fb = 0; static std::vector<uint32_t> snap;
        if (!pa) sscanf(w, "%x,%x,%d,%d", &pa, &len, &fa, &fb);
        uint32_t base = rd32(pa);
        if (g_frame_no == fa && base) { snap.assign(len / 4, 0); for (uint32_t k = 0; k < len / 4; ++k) snap[k] = rd32(base + 4 * k); }
        if (g_frame_no == fb && base && kiln_switch("KILN_D10DUMP")) {
            std::string line;
            for (uint32_t k = 0x2e0; k < 0x320 && k < len / 4; ++k) { char t[16]; snprintf(t, sizeof t, "%08X ", rd32(base + 4 * k)); line += t; if ((k & 7) == 7) { log("dump +%X: %s", 4 * (k - 7), line.c_str()); line.clear(); } }
        }
        if (g_frame_no == fb && base && !snap.empty())
            for (uint32_t k = 0; k < len / 4; ++k) if (rd32(base + 4 * k) != snap[k]) log("diff +%X: %08X -> %08X", 4 * k, snap[k], rd32(base + 4 * k));
    }
    if (const char* w = kiln_switch("KILN_D10WATCH")) {   // "<pointer address>,<offset>": that byte, when it changes
        static uint32_t pa = 0, off = 0; static int last = -1;
        if (!pa) sscanf(w, "%x,%x", &pa, &off);
        uint32_t base = rd32(pa);
        int64_t v = base ? (int64_t)rd32(base + off) : -2;   // 32 bits
        static int64_t lastv = -3;
        (void)last;
        if (v != lastv) { log("watch: frame %d: [%08X]+%X = %08llX", g_frame_no, pa, off, (long long)v); lastv = v; }
    }
    Texture* bb = H<Texture>(sc->buffer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    int sw = kplat::surface_width(), sh = kplat::surface_height();
    glViewport(0, 0, sw, sh);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (bb && bb->gl) {
        // keep the game's shape, bars at the sides or top and bottom; row 0 of the back buffer is the top
        float s = std::min((float)sw / bb->w, (float)sh / bb->h);
        int dw = (int)(bb->w * s), dh = (int)(bb->h * s), dx = (sw - dw) / 2, dy = (sh - dh) / 2;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(bb, nullptr));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, (GLint)bb->w, (GLint)bb->h, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        gl_check("Present");
        if (g_frame_no == 30 || g_frame_no == 120 || g_frame_no == 300 || g_frame_no == 900)
            log("frame %d: %d draws, back buffer %ux%u, surface %dx%d", g_frame_no, g_draws, bb->w, bb->h, sw, sh);
    }
    if (g_frame_no && g_frame_no % 300 == 0) { perf_log_top(300, 60); log_draw_cost(300); }   // what the game called most, per frame
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (const char* cv = kiln_switch("KILN_D10CAPTURE"))   // desktop test of the app's capture: frame,folder
        if (g_frame_no == atoi(cv) && std::strchr(cv, ',')) d3d10_capture(std::strchr(cv, ',') + 1);
    capture_step(bb);
    kplat::gl_swap();
    kgl_sc::forget();   // (the overlay and other parts of the app may have set GL state)
    kplat::on_frame(sc->frame++);
    ++g_frame_no;
    g_draws = 0;
}
static void Swap_Present(KCpu* c) {   // (this, sync interval, flags); DXGI_PRESENT_TEST (1) only asks whether it could
    if (!(A(2) & 1)) if (SwapChain* sc = H<SwapChain>(A(0))) present(sc);
    ret(c, 3, S_OK);
}
static void Swap_GetBuffer(KCpu* c) {   // (this, index, riid, out)
    SwapChain* sc = H<SwapChain>(A(0));
    out_obj(A(3), sc ? sc->buffer : 0);
    ret(c, 4, sc ? S_OK : E_FAIL);
}
static void Swap_SetFullscreenState(KCpu* c) { ret(c, 3, S_OK); }
static void Swap_GetFullscreenState(KCpu* c) { if (A(1)) wr32(A(1), 1); if (A(2)) wr32(A(2), 0); ret(c, 3, S_OK); }
static void Swap_GetDesc(KCpu* c) {   // DXGI_SWAP_CHAIN_DESC (32-bit)
    SwapChain* sc = H<SwapChain>(A(0));
    uint32_t d = A(1);
    if (sc && d) {
        std::memset(hptr(d), 0, 60);
        wr32(d, sc->w); wr32(d + 4, sc->h); wr32(d + 8, 60); wr32(d + 12, 1); wr32(d + 16, sc->format);
        wr32(d + 28, 1); wr32(d + 36, 0x20); wr32(d + 40, 1); wr32(d + 44, sc->window); wr32(d + 48, 1);
    }
    ret(c, 2, S_OK);
}
static void Swap_ResizeBuffers(KCpu* c) {   // (this, count, width, height, format, flags)
    SwapChain* sc = H<SwapChain>(A(0));
    if (sc) {
        uint32_t w = A(2) ? A(2) : sc->w, h = A(3) ? A(3) : sc->h, f = A(4) ? A(4) : sc->format;
        if (w != sc->w || h != sc->h || f != sc->format) {
            uint32_t nb = new_texture(w, h, 1, 1, f, 0, 0x28, 0, 0);
            if (nb) {
                H<Texture>(nb)->backbuffer = true;
                sc->buffer = nb;
                sc->w = w; sc->h = h; sc->format = f;
                log("swap chain resized to %ux%u format %u", w, h, f);
            }
        }
    }
    ret(c, 6, S_OK);
}
static void Swap_ResizeTarget(KCpu* c) { ret(c, 2, S_OK); }
static void Swap_GetContainingOutput(KCpu* c) { out_obj(A(1), g_output); ret(c, 2, S_OK); }
static void Swap_GetFrameStatistics(KCpu* c) { if (A(1)) std::memset(hptr(A(1)), 0, 28); ret(c, 2, 0x887A000Bu); }
static void Swap_GetLastPresentCount(KCpu* c) { SwapChain* sc = H<SwapChain>(A(0)); if (A(1)) wr32(A(1), sc ? (uint32_t)sc->frame : 0); ret(c, 2, S_OK); }
static void Swap_GetDevice(KCpu* c) { out_obj(A(2), g_d3d11 ? g_dev11 : g_device); ret(c, 3, S_OK); }

static uint32_t make_swapchain(uint32_t d) {
    auto* sc = new SwapChain;
    sc->w = d && rd32(d) ? rd32(d) : (uint32_t)screen_w();
    sc->h = d && rd32(d + 4) ? rd32(d + 4) : (uint32_t)screen_h();
    sc->format = d && rd32(d + 16) ? rd32(d + 16) : 28;
    sc->window = d ? rd32(d + 44) : 0;
    sc->buffer = new_texture(sc->w, sc->h, 1, 1, sc->format, 0, 0x28, 0, 0);   // render target + shader resource
    if (sc->buffer) H<Texture>(sc->buffer)->backbuffer = true;
    log("swap chain %ux%u format %u", sc->w, sc->h, sc->format);
    g_swapchain = wrap(sc, c_swapchain);
    return g_swapchain;
}

// ================================================================ D3D10CreateDeviceAndSwapChain
static void build_classes();
static bool g_gl_ready = false;
static bool device_init(uint32_t w, uint32_t h) {
    if (!g_gl_ready) {
        if (!kplat::gl_init((int)w, (int)h)) return false;
        g_gl_ready = true;
        g_gl_ctx = eglGetCurrentContext();
        log("Direct3D 10 on OpenGL ES: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
        check_bc_support();
        glGenVertexArrays(1, &g_vao);
        p_draw_bv = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertex");
        p_draw_ibv = (PFN_DrawElementsInstancedBaseVertex)eglGetProcAddress("glDrawElementsInstancedBaseVertex");
        if (!p_draw_bv) p_draw_bv = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertexEXT");
        if (!p_draw_ibv) p_draw_ibv = (PFN_DrawElementsInstancedBaseVertex)eglGetProcAddress("glDrawElementsInstancedBaseVertexEXT");
        log("base-vertex draws: %s", p_draw_bv && p_draw_ibv ? "yes (dynamic buffers streamed)" : "no");
        glGenSamplers(1, &g_default_sampler);
        glSamplerParameteri(g_default_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glSamplerParameteri(g_default_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
    build_classes();
    if (!g_device) {
        g_device = wrap(new Device, c_device);
        g_dxgi_device = wrap(new DxgiDevice, c_dxgi_device);
        g_adapter = wrap(new Adapter, c_adapter);
        g_factory = wrap(new Factory, c_factory);
        g_output = wrap(new Output, c_output);
    }
    return true;
}
// the device answers for IDXGIDevice with the DXGI device object, which answers for the device in turn
static void Dev_QueryInterface(KCpu* c) {
    uint32_t d1 = A(1) ? rd32(A(1)) : 0;
    uint32_t r = 0;
    if (d1 == 0 || d1 == 0x9B7E4C0F || d1 == 0x9B7E4C8F) r = g_device;
    else if (d1 == 0x54EC77FA || d1 == 0x77DB970F || d1 == 0xAEC22FB8) r = g_dxgi_device;
    else if (d1 == 0x9B7E4E00) r = g_device;   // ID3D10Multithread: the calls are already serialised here
    if (!r) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_NOINTERFACE); return; }
    out_obj(A(2), r);
    ret(c, 3, S_OK);
}
static void DxDev_QueryInterface(KCpu* c) {
    uint32_t d1 = A(1) ? rd32(A(1)) : 0;
    if (g_d3d11 && d1 == 0xDB6F6DDB) { out_obj(A(2), g_dev11); ret(c, 3, S_OK); return; }   // ID3D11Device
    uint32_t r = d1 == 0x9B7E4C0F || d1 == 0x9B7E4C8F ? g_device : d1 == 0 || d1 == 0x54EC77FA || d1 == 0x77DB970F || d1 == 0xAEC22FB8 ? g_dxgi_device : 0;
    if (!r) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_NOINTERFACE); return; }
    out_obj(A(2), r);
    ret(c, 3, S_OK);
}
static void D3D10CreateDeviceAndSwapChain(KCpu* c) {   // (adapter, driver type, software, flags, SDK version, desc, swap chain**, device**)
    uint32_t desc = A(5), psc = A(6), pdev = A(7);
    uint32_t w = desc && rd32(desc) ? rd32(desc) : 1280, h = desc && rd32(desc + 4) ? rd32(desc + 4) : 720;
    log("D3D10CreateDeviceAndSwapChain %ux%u format %u windowed %u flags %X", w, h, desc ? rd32(desc + 16) : 0, desc ? rd32(desc + 48) : 0, A(3));
    if (!device_init(w, h)) { if (psc) wr32(psc, 0); if (pdev) wr32(pdev, 0); ret(c, 8, E_FAIL); return; }
    if (psc) wr32(psc, make_swapchain(desc));
    if (pdev) { addref(g_device); wr32(pdev, g_device); }
    ret(c, 8, S_OK);
}
static void D3D10CreateDevice(KCpu* c) {   // (adapter, driver type, software, flags, SDK version, device**)
    if (!device_init(1280, 720)) { if (A(5)) wr32(A(5), 0); ret(c, 6, E_FAIL); return; }
    if (A(5)) { addref(g_device); wr32(A(5), g_device); }
    ret(c, 6, S_OK);
}
static void CreateDXGIFactory(KCpu* c) {   // (riid, out)
    build_classes();
    if (!g_factory) g_factory = wrap(new Factory, c_factory);
    if (!g_adapter) g_adapter = wrap(new Adapter, c_adapter);
    if (!g_output) g_output = wrap(new Output, c_output);
    out_obj(A(1), g_factory);
    ret(c, 2, S_OK);
}
static void D3D10_NotImplemented5(KCpu* c) { if (A(4)) wr32(A(4), 0); ret(c, 5, E_NOTIMPL); }

#undef A

// ================================================================ method tables
static std::vector<ComMethod> unknown(HostFn qi = D10_QueryInterface) {
    return {{"QueryInterface", 3, qi}, {"AddRef", 1, com_addref}, {"Release", 1, D10_Release}};
}
static void add(std::vector<ComMethod>& v, std::initializer_list<ComMethod> m) { v.insert(v.end(), m.begin(), m.end()); }
static std::vector<ComMethod> device_child() {   // ID3D10DeviceChild
    auto v = unknown();
    add(v, {{"GetDevice", 2, Child_GetDevice}, {"GetPrivateData", 4, D10_GetPrivateData}, {"SetPrivateData", 4, D10_SetPrivateData},
            {"SetPrivateDataInterface", 3, D10_SetPrivateDataInterface}});
    return v;
}
static std::vector<ComMethod> dxgi_object(HostFn qi = D10_QueryInterface) {   // IDXGIObject
    auto v = unknown(qi);
    add(v, {{"SetPrivateData", 4, Obj_SetPrivateData}, {"SetPrivateDataInterface", 3, Obj_SetPrivateDataInterface},
            {"GetPrivateData", 4, Obj_GetPrivateData}, {"GetParent", 3, Obj_GetParent}});
    return v;
}
static void build_classes() {
    static bool built = false;
    if (built) return;
    built = true;
    // ID3D10Device: in d3d10.h's order
    auto d = unknown(Dev_QueryInterface);
    add(d, {{"VSSetConstantBuffers", 4, Dev_VSSetConstantBuffers}, {"PSSetShaderResources", 4, Dev_PSSetShaderResources},
            {"PSSetShader", 2, Dev_PSSetShader}, {"PSSetSamplers", 4, Dev_PSSetSamplers}, {"VSSetShader", 2, Dev_VSSetShader},
            {"DrawIndexed", 4, Dev_DrawIndexed}, {"Draw", 3, Dev_Draw}, {"PSSetConstantBuffers", 4, Dev_PSSetConstantBuffers},
            {"IASetInputLayout", 2, Dev_IASetInputLayout}, {"IASetVertexBuffers", 6, Dev_IASetVertexBuffers},
            {"IASetIndexBuffer", 4, Dev_IASetIndexBuffer}, {"DrawIndexedInstanced", 6, Dev_DrawIndexedInstanced},
            {"DrawInstanced", 5, Dev_DrawInstanced}, {"GSSetConstantBuffers", 4, Dev_GSSetList}, {"GSSetShader", 2, Dev_GSSetShader},
            {"IASetPrimitiveTopology", 2, Dev_IASetPrimitiveTopology}, {"VSSetShaderResources", 4, Dev_VSSetShaderResources},
            {"VSSetSamplers", 4, Dev_VSSetSamplers}, {"SetPredication", 3, Dev_SetPredication},
            {"GSSetShaderResources", 4, Dev_GSSetList}, {"GSSetSamplers", 4, Dev_GSSetList},
            {"OMSetRenderTargets", 4, Dev_OMSetRenderTargets}, {"OMSetBlendState", 4, Dev_OMSetBlendState},
            {"OMSetDepthStencilState", 3, Dev_OMSetDepthStencilState}, {"SOSetTargets", 4, Dev_SOSetTargets},
            {"DrawAuto", 1, Dev_DrawAuto}, {"RSSetState", 2, Dev_RSSetState}, {"RSSetViewports", 3, Dev_RSSetViewports},
            {"RSSetScissorRects", 3, Dev_RSSetScissorRects}, {"CopySubresourceRegion", 9, Dev_CopySubresourceRegion},
            {"CopyResource", 3, Dev_CopyResource}, {"UpdateSubresource", 7, Dev_UpdateSubresource},
            {"ClearRenderTargetView", 3, Dev_ClearRenderTargetView}, {"ClearDepthStencilView", 5, Dev_ClearDepthStencilView},
            {"GenerateMips", 2, Dev_GenerateMips}, {"ResolveSubresource", 6, Dev_ResolveSubresource},
            {"VSGetConstantBuffers", 4, Dev_VSGetConstantBuffers}, {"PSGetShaderResources", 4, Dev_PSGetShaderResources},
            {"PSGetShader", 2, Dev_PSGetShader}, {"PSGetSamplers", 4, Dev_PSGetSamplers}, {"VSGetShader", 2, Dev_VSGetShader},
            {"PSGetConstantBuffers", 4, Dev_PSGetConstantBuffers}, {"IAGetInputLayout", 2, Dev_IAGetInputLayout},
            {"IAGetVertexBuffers", 6, Dev_IAGetVertexBuffers}, {"IAGetIndexBuffer", 4, Dev_IAGetIndexBuffer},
            {"GSGetConstantBuffers", 4, Dev_GSGetList}, {"GSGetShader", 2, Dev_GSGetShader},
            {"IAGetPrimitiveTopology", 2, Dev_IAGetPrimitiveTopology}, {"VSGetShaderResources", 4, Dev_VSGetShaderResources},
            {"VSGetSamplers", 4, Dev_VSGetSamplers}, {"GetPredication", 3, Dev_GetPredication},
            {"GSGetShaderResources", 4, Dev_GSGetList}, {"GSGetSamplers", 4, Dev_GSGetList},
            {"OMGetRenderTargets", 4, Dev_OMGetRenderTargets}, {"OMGetBlendState", 4, Dev_OMGetBlendState},
            {"OMGetDepthStencilState", 3, Dev_OMGetDepthStencilState}, {"SOGetTargets", 4, Dev_SOGetTargets},
            {"RSGetState", 2, Dev_RSGetState}, {"RSGetViewports", 3, Dev_RSGetViewports}, {"RSGetScissorRects", 3, Dev_RSGetScissorRects},
            {"GetDeviceRemovedReason", 1, Dev_GetDeviceRemovedReason}, {"SetExceptionMode", 2, Dev_SetExceptionMode},
            {"GetExceptionMode", 1, Dev_GetExceptionMode}, {"GetPrivateData", 4, D10_GetPrivateData},
            {"SetPrivateData", 4, D10_SetPrivateData}, {"SetPrivateDataInterface", 3, D10_SetPrivateDataInterface},
            {"ClearState", 1, Dev_ClearState}, {"Flush", 1, Dev_Flush}, {"CreateBuffer", 4, Dev_CreateBuffer},
            {"CreateTexture1D", 4, Dev_CreateTexture1D}, {"CreateTexture2D", 4, Dev_CreateTexture2D},
            {"CreateTexture3D", 4, Dev_CreateTexture3D}, {"CreateShaderResourceView", 4, Dev_CreateShaderResourceView},
            {"CreateRenderTargetView", 4, Dev_CreateRenderTargetView}, {"CreateDepthStencilView", 4, Dev_CreateDepthStencilView},
            {"CreateInputLayout", 6, Dev_CreateInputLayout}, {"CreateVertexShader", 4, Dev_CreateVertexShader},
            {"CreateGeometryShader", 4, Dev_CreateGeometryShader},
            {"CreateGeometryShaderWithStreamOutput", 7, Dev_CreateGeometryShaderWithStreamOutput},
            {"CreatePixelShader", 4, Dev_CreatePixelShader}, {"CreateBlendState", 3, Dev_CreateBlendState},
            {"CreateDepthStencilState", 3, Dev_CreateDepthStencilState}, {"CreateRasterizerState", 3, Dev_CreateRasterizerState},
            {"CreateSamplerState", 3, Dev_CreateSamplerState}, {"CreateQuery", 3, Dev_CreateQuery}, {"CreatePredicate", 3, Dev_CreateQuery},
            {"CreateCounter", 3, Dev_CreateCounter}, {"CheckFormatSupport", 3, Dev_CheckFormatSupport},
            {"CheckMultisampleQualityLevels", 4, Dev_CheckMultisampleQualityLevels}, {"CheckCounterInfo", 2, Dev_CheckCounterInfo},
            {"CheckCounter", 10, Dev_CheckCounter}, {"GetCreationFlags", 1, Dev_GetCreationFlags},
            {"OpenSharedResource", 4, Dev_OpenSharedResource}, {"SetTextFilterSize", 3, Dev_SetTextFilterSize},
            {"GetTextFilterSize", 3, Dev_GetTextFilterSize}});
    c_device.methods = d;

    auto res = device_child();
    add(res, {{"GetType", 2, Res_GetType}, {"SetEvictionPriority", 2, Res_SetEvictionPriority}, {"GetEvictionPriority", 1, Res_GetEvictionPriority}});
    c_buffer.methods = res;
    add(c_buffer.methods, {{"Map", 4, Buf_Map}, {"Unmap", 1, Buf_Unmap}, {"GetDesc", 2, Buf_GetDesc}});
    c_texture.methods = res;
    add(c_texture.methods, {{"Map", 5, Tex_Map}, {"Unmap", 2, Tex_Unmap}, {"GetDesc", 2, Tex_GetDesc}});
    for (ComClass* v : {&c_srv, &c_rtv, &c_dsv}) {
        v->methods = device_child();
        add(v->methods, {{"GetResource", 2, View_GetResource}, {"GetDesc", 2, View_GetDesc}});
    }
    c_blend.methods = device_child(); add(c_blend.methods, {{"GetDesc", 2, Blend_GetDesc}});
    c_depth.methods = device_child(); add(c_depth.methods, {{"GetDesc", 2, Depth_GetDesc}});
    c_raster.methods = device_child(); add(c_raster.methods, {{"GetDesc", 2, Raster_GetDesc}});
    c_sampler.methods = device_child(); add(c_sampler.methods, {{"GetDesc", 2, Sampler_GetDesc}});
    c_layout.methods = device_child();
    c_vs.methods = device_child();
    c_ps.methods = device_child();
    c_gs.methods = device_child();
    c_query.methods = device_child();
    add(c_query.methods, {{"Begin", 1, Query_Begin}, {"End", 1, Query_End}, {"GetData", 4, Query_GetData},
                          {"GetDataSize", 1, Query_GetDataSize}, {"GetDesc", 2, Query_GetDesc}});

    c_dxgi_device.methods = dxgi_object(DxDev_QueryInterface);
    add(c_dxgi_device.methods, {{"GetAdapter", 2, DxDev_GetAdapter}, {"CreateSurface", 6, DxDev_CreateSurface},
                                {"QueryResourceResidency", 4, DxDev_QueryResourceResidency},
                                {"SetGPUThreadPriority", 2, DxDev_SetGPUThreadPriority}, {"GetGPUThreadPriority", 2, DxDev_GetGPUThreadPriority},
                                {"SetMaximumFrameLatency", 2, DxDev_SetGPUThreadPriority}, {"GetMaximumFrameLatency", 2, DxDev_GetGPUThreadPriority}});
    c_adapter.methods = dxgi_object();
    add(c_adapter.methods, {{"EnumOutputs", 3, Adp_EnumOutputs}, {"GetDesc", 2, Adp_GetDesc}, {"CheckInterfaceSupport", 3, Adp_CheckInterfaceSupport}});
    c_factory.methods = dxgi_object();
    add(c_factory.methods, {{"EnumAdapters", 3, Fac_EnumAdapters}, {"MakeWindowAssociation", 3, Fac_MakeWindowAssociation},
                            {"GetWindowAssociation", 2, Fac_GetWindowAssociation}, {"CreateSwapChain", 4, Fac_CreateSwapChain},
                            {"CreateSoftwareAdapter", 3, Fac_CreateSoftwareAdapter}});
    c_output.methods = dxgi_object();
    add(c_output.methods, {{"GetDesc", 2, Out_GetDesc}, {"GetDisplayModeList", 5, Out_GetDisplayModeList},
                           {"FindClosestMatchingMode", 4, Out_FindClosestMatchingMode}, {"WaitForVBlank", 1, Out_WaitForVBlank},
                           {"TakeOwnership", 3, nullptr}, {"ReleaseOwnership", 1, nullptr}, {"GetGammaControlCapabilities", 2, nullptr},
                           {"SetGammaControl", 2, nullptr}, {"GetGammaControl", 2, nullptr}, {"SetDisplaySurface", 2, nullptr},
                           {"GetDisplaySurfaceData", 2, nullptr}, {"GetFrameStatistics", 2, nullptr}});
    c_swapchain.methods = dxgi_object();
    add(c_swapchain.methods, {{"GetDevice", 3, Swap_GetDevice}, {"Present", 3, Swap_Present}, {"GetBuffer", 4, Swap_GetBuffer},
                              {"SetFullscreenState", 3, Swap_SetFullscreenState}, {"GetFullscreenState", 3, Swap_GetFullscreenState},
                              {"GetDesc", 2, Swap_GetDesc}, {"ResizeBuffers", 6, Swap_ResizeBuffers}, {"ResizeTarget", 2, Swap_ResizeTarget},
                              {"GetContainingOutput", 2, Swap_GetContainingOutput}, {"GetFrameStatistics", 2, Swap_GetFrameStatistics},
                              {"GetLastPresentCount", 2, Swap_GetLastPresentCount}});
}

// ================================================================ Direct3D 11 (32-bit games)
// ID3D11Device and ID3D11DeviceContext on top of the Direct3D 10 device above: Direct3D 11's immediate context is
// Direct3D 10's device split in two, with the same drawing model. The calls go to the Direct3D 10 functions, through
// a converted copy where a structure differs (blend states, viewports, depth views, mapping); compute, tessellation,
// unordered access views and deferred contexts aren't there. Resources, views and states are the same host objects,
// made with Direct3D 11's interfaces (their vtables differ: no Map on a Direct3D 11 buffer or texture).
#define A(n) arg(c, n)

static uint32_t g_feature_level = 0xA000;
struct Device11 : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0xDB6F6DDB; } };
struct Context11 : D10Obj {
    bool deferred = false;
    bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0xC0BFA96C || d1 == 0x1841E5C8; }
};
struct CommandList11 : D10Obj { bool is(uint32_t d1) const override { return d1 == 0 || d1 == 0xA24BC4D1 || d1 == 0x1841E5C8; } };

static ComClass c11_device{"ID3D11Device"}, c11_context{"ID3D11DeviceContext"}, c11_buffer{"ID3D11Buffer"},
    c11_texture{"ID3D11Texture2D"}, c11_srv{"ID3D11ShaderResourceView"}, c11_rtv{"ID3D11RenderTargetView"},
    c11_dsv{"ID3D11DepthStencilView"}, c11_blend{"ID3D11BlendState"}, c11_depth{"ID3D11DepthStencilState"},
    c11_raster{"ID3D11RasterizerState"}, c11_sampler{"ID3D11SamplerState"}, c11_layout{"ID3D11InputLayout"},
    c11_vs{"ID3D11VertexShader"}, c11_ps{"ID3D11PixelShader"}, c11_gs{"ID3D11GeometryShader"}, c11_query{"ID3D11Query"},
    c11_cmdlist{"ID3D11CommandList"};

static ComClass& cls_for(ComClass& cls) {
    if (!g_d3d11) return cls;
    static const std::pair<ComClass*, ComClass*> map[] = {
        {&c_buffer, &c11_buffer}, {&c_texture, &c11_texture}, {&c_srv, &c11_srv}, {&c_rtv, &c11_rtv}, {&c_dsv, &c11_dsv},
        {&c_blend, &c11_blend}, {&c_depth, &c11_depth}, {&c_raster, &c11_raster}, {&c_sampler, &c11_sampler},
        {&c_layout, &c11_layout}, {&c_vs, &c11_vs}, {&c_ps, &c11_ps}, {&c_gs, &c11_gs}, {&c_query, &c11_query}};
    for (auto& [a, b] : map) if (a == &cls) return *b;
    return cls;
}
// a Direct3D 11 interface's IID (first 32 bits) as its Direct3D 10 counterpart's, for the objects' QueryInterface
static uint32_t iid10(uint32_t d1) {
    switch (d1) {
    case 0x1841E5C8: return 0x9B7E4C00;   // ID3D11DeviceChild
    case 0xDC8E63F3: return 0x9B7E4C01;   // ID3D11Resource
    case 0x48570B85: return 0x9B7E4C02;   // ID3D11Buffer
    case 0xF8FB5C27: return 0x9B7E4C03;   // ID3D11Texture1D
    case 0x6F15AAF2: return 0x9B7E4C04;   // ID3D11Texture2D
    case 0x037E866E: return 0x9B7E4C05;   // ID3D11Texture3D
    case 0xB0E06FE0: return 0x9B7E4C07;   // ID3D11ShaderResourceView
    case 0xDFDBA067: return 0x9B7E4C08;   // ID3D11RenderTargetView
    case 0x9FDAC92A: return 0x9B7E4C09;   // ID3D11DepthStencilView
    default: return d1;
    }
}

// calls a Direct3D 10 function with this call's this and then args, then returns from this call of nargs arguments
static void forward(KCpu* c, HostFn fn, int nargs, std::initializer_list<uint32_t> args) {
    uint32_t sp = c->esp;
    uint32_t self = rd32(sp + 4);
    uint32_t n = (uint32_t)args.size() + 1;   // this, then args
    c->esp = sp - 4 * (n + 1);
    wr32(c->esp, rd32(sp));
    wr32(c->esp + 4, self);
    uint32_t k = 1;
    for (uint32_t v : args) wr32(c->esp + 4 + 4 * k++, v);
    fn(c);   // pops its own frame: esp is back at sp
    c->esp = sp + 4 + 4 * (uint32_t)nargs;
}
// the same with an object of its own as this: a resource's or query's method called for the context (args start with it)
static void forward_obj(KCpu* c, HostFn fn, int nargs, std::initializer_list<uint32_t> args) {
    uint32_t sp = c->esp;
    uint32_t n = (uint32_t)args.size();
    c->esp = sp - 4 * (n + 1);
    wr32(c->esp, rd32(sp));
    uint32_t k = 0;
    for (uint32_t v : args) wr32(c->esp + 4 + 4 * k++, v);
    fn(c);
    c->esp = sp + 4 + 4 * (uint32_t)nargs;
}
static uint32_t scratch(uint32_t size) {   // guest memory for a converted structure (reused; calls are serialised)
    static uint32_t buf = 0;
    if (!buf) buf = galloc(512, true);
    std::memset(hptr(buf), 0, size);
    return buf;
}
static void Ret0_1(KCpu* c) { ret(c, 1, 0); }
static void Ret0_2(KCpu* c) { ret(c, 2, 0); }
static void Ret0_3(KCpu* c) { ret(c, 3, 0); }
static void Ret0_4(KCpu* c) { ret(c, 4, 0); }
static void Ret0_5(KCpu* c) { ret(c, 5, 0); }
static void Ret0_8(KCpu* c) { ret(c, 8, 0); }
template <int N> static void NotImpl(KCpu* c) { if (A(N - 1)) wr32(A(N - 1), 0); ret(c, N, E_NOTIMPL); }   // out last
// a getter of a list nobody sets here: (this, start, count, out[])
static void GetNone4(KCpu* c) { for (uint32_t k = 0; A(3) && k < A(2); ++k) wr32(A(3) + 4 * k, 0); ret(c, 4, 0); }
static void GetShaderNone(KCpu* c) { if (A(1)) wr32(A(1), 0); if (A(3)) wr32(A(3), 0); ret(c, 4, 0); }   // (this, shader*, instances*, count*)

// ---------------------------------------------------------------- ID3D11Device
static void D11_QueryInterface(KCpu* c) {
    uint32_t d1 = A(1) ? rd32(A(1)) : 0;
    uint32_t r = d1 == 0 || d1 == 0xDB6F6DDB ? g_dev11 : d1 == 0x54EC77FA || d1 == 0x77DB970F || d1 == 0xAEC22FB8 ? g_dxgi_device : 0;
    if (!r) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_NOINTERFACE); return; }
    out_obj(A(2), r);
    ret(c, 3, S_OK);
}
static void D11_CreateDepthStencilView(KCpu* c) {   // D3D11_DEPTH_STENCIL_VIEW_DESC has Flags after the dimension
    uint32_t d = A(2), t = 0;
    if (d) {
        t = scratch(32);
        wr32(t, rd32(d)); wr32(t + 4, rd32(d + 4));
        for (int k = 0; k < 4; ++k) wr32(t + 8 + 4 * k, rd32(d + 12 + 4 * k));
    }
    uint32_t res = A(1), d0 = d ? rd32(d) : 0, d1 = d ? rd32(d + 4) : 0;
    forward(c, Dev_CreateDepthStencilView, 4, {A(1), t, A(3)});
    if (c->eax) log("CreateDepthStencilView failed (%08X): resource %08X (%s), format %u dim %u", c->eax, res, H<Texture>(res) ? "texture" : "not a texture", d0, d1);
}
static void D11_CreateVertexShader(KCpu* c) { make_shader(c, true, 5); }   // (this, code, length, class linkage, out)
static void D11_CreatePixelShader(KCpu* c) { make_shader(c, false, 5); }
static void D11_CreateGeometryShader(KCpu* c) { geometry_shader(c, 5); }
static void D11_CreateGeometryShaderSO(KCpu* c) { geometry_shader(c, 10); }
static void D11_CreateBlendState(KCpu* c) {   // D3D11_BLEND_DESC: per render target blocks -> D3D10_BLEND_DESC
    uint32_t d = A(1), t = scratch(68);
    if (d) {
        wr32(t, rd32(d));
        bool independent = rd32(d + 4) != 0;
        for (int k = 0; k < 8; ++k) {
            uint32_t rt = d + 8 + 32 * (independent ? k : 0);
            wr32(t + 4 + 4 * k, rd32(rt));
            hptr(t + 60)[k] = (uint8_t)rd32(rt + 28);
        }
        for (int k = 0; k < 6; ++k) wr32(t + 36 + 4 * k, rd32(d + 8 + 4 + 4 * k));   // render target 0's factors and ops
    }
    forward(c, Dev_CreateBlendState, 3, {t, A(2)});
}
static void D11_GetFeatureLevel(KCpu* c) { ret(c, 1, g_feature_level); }
static void D11_GetImmediateContext(KCpu* c) { out_obj(A(1), g_ctx11); ret(c, 2, 0); }
static void D11_CheckFeatureSupport(KCpu* c) {   // (this, feature, data, size): nothing optional
    if (A(2) && A(3)) std::memset(hptr(A(2)), 0, A(3));
    ret(c, 4, S_OK);
}
static void Blend11_GetDesc(KCpu* c) {   // the Direct3D 10 copy back in Direct3D 11's layout
    BlendState* s = H<BlendState>(A(0));
    uint32_t d = A(1);
    if (s && d) {
        std::memset(hptr(d), 0, 264);
        uint32_t w[17];
        std::memcpy(w, s->d, 68);
        wr32(d, w[0]); wr32(d + 4, 1);
        for (int k = 0; k < 8; ++k) {
            uint32_t rt = d + 8 + 32 * k;
            wr32(rt, w[1 + k]);
            for (int j = 0; j < 6; ++j) wr32(rt + 4 + 4 * j, w[9 + j]);
            wr32(rt + 28, ((const uint8_t*)s->d)[60 + k]);
        }
    }
    ret(c, 2, 0);
}
static void View11_GetDesc(KCpu* c) {   // DSVs put Flags after the dimension; other views read as Direct3D 10's
    View* v = H<View>(A(0));
    uint32_t d = A(1);
    if (v && d) {
        bool dsv = H<DSV>(A(0)) != nullptr;
        wr32(d, v->format); wr32(d + 4, v->dim ? v->dim : 4);
        if (dsv) wr32(d + 8, 0);
        for (int k = 0; k < 4; ++k) wr32(d + (dsv ? 12 : 8) + 4 * k, v->desc_raw[k]);
    }
    ret(c, 2, 0);
}

// ---------------------------------------------------------------- ID3D11DeviceContext
static void Ctx_GetDevice(KCpu* c) { out_obj(A(1), g_dev11); ret(c, 2, 0); }
static void Ctx_SetShader(KCpu* c, HostFn fn) { forward(c, fn, 4, {A(1)}); }   // (this, shader, class instances, count)
static void Ctx_PSSetShader(KCpu* c) { Ctx_SetShader(c, Dev_PSSetShader); }
static void Ctx_VSSetShader(KCpu* c) { Ctx_SetShader(c, Dev_VSSetShader); }
static void Ctx_GSSetShader(KCpu* c) { Ctx_SetShader(c, Dev_GSSetShader); }
static void Ctx_PSGetShader(KCpu* c) { if (A(3)) wr32(A(3), 0); forward(c, Dev_PSGetShader, 4, {A(1)}); }
static void Ctx_VSGetShader(KCpu* c) { if (A(3)) wr32(A(3), 0); forward(c, Dev_VSGetShader, 4, {A(1)}); }
static void Ctx_Map(KCpu* c) {   // (this, resource, subresource, map type, flags, D3D11_MAPPED_SUBRESOURCE*)
    uint32_t res = A(1), sub = A(2), type = A(3), flags = A(4), out = A(5);
    if (out) std::memset(hptr(out), 0, 12);
    if (Buffer* b = H<Buffer>(res)) {
        forward_obj(c, Buf_Map, 6, {res, type, flags, out});
        if (out) { wr32(out + 4, b->size); wr32(out + 8, b->size); }
        return;
    }
    Texture* t = H<Texture>(res);
    forward_obj(c, Tex_Map, 6, {res, sub, type, flags, out});
    if (out && t && c->eax == S_OK) wr32(out + 8, rd32(out + 4) * t->h);
}
static void Ctx_Unmap(KCpu* c) {   // (this, resource, subresource)
    if (H<Buffer>(A(1))) forward_obj(c, Buf_Unmap, 3, {A(1)});
    else forward_obj(c, Tex_Unmap, 3, {A(1), A(2)});
}
static void Ctx_Begin(KCpu* c) { ret(c, 2, 0); }
static void Ctx_End(KCpu* c) { ret(c, 2, 0); }
static void Ctx_GetData(KCpu* c) { forward_obj(c, Query_GetData, 5, {A(1), A(2), A(3), A(4)}); }   // (this, async, data, size, flags)
static void Ctx_RSSetViewports(KCpu* c) {   // D3D11_VIEWPORT is all floats; Direct3D 10's starts with integers
    uint32_t n = A(1), v = A(2), t = 0;
    if (n && v) {
        t = scratch(24);
        for (int k = 0; k < 4; ++k) {
            float f;
            std::memcpy(&f, hptr(v + 4 * k), 4);
            wr32(t + 4 * k, (uint32_t)(int32_t)std::lround(f));
        }
        std::memcpy(hptr(t + 16), hptr(v + 16), 8);
    }
    forward(c, Dev_RSSetViewports, 3, {n ? 1u : 0u, t});
}
static void Ctx_RSGetViewports(KCpu* c) {
    uint32_t np = A(1), v = A(2);
    if (v) {
        uint32_t t = scratch(24);
        forward(c, Dev_RSGetViewports, 3, {np, t});
        for (int k = 0; k < 4; ++k) {
            float f = (float)(int32_t)rd32(t + 4 * k);
            std::memcpy(hptr(v + 4 * k), &f, 4);
        }
        std::memcpy(hptr(v + 16), hptr(t + 16), 8);
    } else forward(c, Dev_RSGetViewports, 3, {np, 0});
}
static void Ctx_OMSetRTsAndUAVs(KCpu* c) {   // (this, rt count, rts, dsv, uav start, uav count, uavs, initial counts)
    if (A(1) != 0xFFFFFFFFu) forward(c, Dev_OMSetRenderTargets, 8, {A(1), A(2), A(3)});
    else ret(c, 8, 0);
}
static void Ctx_OMGetRTsAndUAVs(KCpu* c) {   // (this, rt count, rts, dsv*, uav start, uav count, uavs)
    for (uint32_t k = 0; A(6) && k < A(5); ++k) wr32(A(6) + 4 * k, 0);
    forward(c, Dev_OMGetRenderTargets, 7, {A(1), A(2), A(3)});
}
static void Ctx_SOGetTargets(KCpu* c) { for (uint32_t k = 0; A(2) && k < A(1); ++k) wr32(A(2) + 4 * k, 0); ret(c, 3, 0); }
static void Ctx_GetResourceMinLOD(KCpu* c) { ret(c, 2, 0); }
// Deferred contexts draw straight away, on the one device state: the GL calls are serialised anyway, and a list
// "recorded" on one is then already drawn (FinishCommandList hands back an empty list; executing it does nothing).
// That is right for a game that fills a deferred context and executes it at once, as Shantae does.
static void D11_CreateDeferredContext(KCpu* c) {   // (this, flags, out)
    auto* x = new Context11;
    x->deferred = true;
    if (A(2)) wr32(A(2), wrap(x, c11_context));
    ret(c, 3, S_OK);
}
static void Ctx_GetType(KCpu* c) { Context11* x = H<Context11>(A(0)); ret(c, 1, x && x->deferred ? 1 : 0); }
static void Ctx_FinishCommandList(KCpu* c) {   // (this, restore state, out)
    if (A(2)) wr32(A(2), wrap(new CommandList11, c11_cmdlist));
    ret(c, 3, S_OK);
}

static void build_classes11() {
    static bool built = false;
    if (built) return;
    built = true;
    auto d = unknown(D11_QueryInterface);
    add(d, {{"CreateBuffer", 4, Dev_CreateBuffer}, {"CreateTexture1D", 4, Dev_CreateTexture1D}, {"CreateTexture2D", 4, Dev_CreateTexture2D},
            {"CreateTexture3D", 4, Dev_CreateTexture3D}, {"CreateShaderResourceView", 4, Dev_CreateShaderResourceView},
            {"CreateUnorderedAccessView", 4, NotImpl<4>}, {"CreateRenderTargetView", 4, Dev_CreateRenderTargetView},
            {"CreateDepthStencilView", 4, D11_CreateDepthStencilView}, {"CreateInputLayout", 6, Dev_CreateInputLayout},
            {"CreateVertexShader", 5, D11_CreateVertexShader}, {"CreateGeometryShader", 5, D11_CreateGeometryShader},
            {"CreateGeometryShaderWithStreamOutput", 10, D11_CreateGeometryShaderSO}, {"CreatePixelShader", 5, D11_CreatePixelShader},
            {"CreateHullShader", 5, NotImpl<5>}, {"CreateDomainShader", 5, NotImpl<5>}, {"CreateComputeShader", 5, NotImpl<5>},
            {"CreateClassLinkage", 2, NotImpl<2>}, {"CreateBlendState", 3, D11_CreateBlendState},
            {"CreateDepthStencilState", 3, Dev_CreateDepthStencilState}, {"CreateRasterizerState", 3, Dev_CreateRasterizerState},
            {"CreateSamplerState", 3, Dev_CreateSamplerState}, {"CreateQuery", 3, Dev_CreateQuery}, {"CreatePredicate", 3, Dev_CreateQuery},
            {"CreateCounter", 3, Dev_CreateCounter}, {"CreateDeferredContext", 3, D11_CreateDeferredContext}, {"OpenSharedResource", 4, NotImpl<4>},
            {"CheckFormatSupport", 3, Dev_CheckFormatSupport}, {"CheckMultisampleQualityLevels", 4, Dev_CheckMultisampleQualityLevels},
            {"CheckCounterInfo", 2, Dev_CheckCounterInfo}, {"CheckCounter", 10, Dev_CheckCounter},
            {"CheckFeatureSupport", 4, D11_CheckFeatureSupport}, {"GetPrivateData", 4, D10_GetPrivateData},
            {"SetPrivateData", 4, D10_SetPrivateData}, {"SetPrivateDataInterface", 3, D10_SetPrivateDataInterface},
            {"GetFeatureLevel", 1, D11_GetFeatureLevel}, {"GetCreationFlags", 1, Dev_GetCreationFlags},
            {"GetDeviceRemovedReason", 1, Dev_GetDeviceRemovedReason}, {"GetImmediateContext", 2, D11_GetImmediateContext},
            {"SetExceptionMode", 2, Dev_SetExceptionMode}, {"GetExceptionMode", 1, Dev_GetExceptionMode}});
    c11_device.methods = d;

    auto x = device_child();
    x[3] = {"GetDevice", 2, Ctx_GetDevice};
    add(x, {{"VSSetConstantBuffers", 4, Dev_VSSetConstantBuffers}, {"PSSetShaderResources", 4, Dev_PSSetShaderResources},
            {"PSSetShader", 4, Ctx_PSSetShader}, {"PSSetSamplers", 4, Dev_PSSetSamplers}, {"VSSetShader", 4, Ctx_VSSetShader},
            {"DrawIndexed", 4, Dev_DrawIndexed}, {"Draw", 3, Dev_Draw}, {"Map", 6, Ctx_Map}, {"Unmap", 3, Ctx_Unmap},
            {"PSSetConstantBuffers", 4, Dev_PSSetConstantBuffers}, {"IASetInputLayout", 2, Dev_IASetInputLayout},
            {"IASetVertexBuffers", 6, Dev_IASetVertexBuffers}, {"IASetIndexBuffer", 4, Dev_IASetIndexBuffer},
            {"DrawIndexedInstanced", 6, Dev_DrawIndexedInstanced}, {"DrawInstanced", 5, Dev_DrawInstanced},
            {"GSSetConstantBuffers", 4, Dev_GSSetList}, {"GSSetShader", 4, Ctx_GSSetShader},
            {"IASetPrimitiveTopology", 2, Dev_IASetPrimitiveTopology}, {"VSSetShaderResources", 4, Dev_VSSetShaderResources},
            {"VSSetSamplers", 4, Dev_VSSetSamplers}, {"Begin", 2, Ctx_Begin}, {"End", 2, Ctx_End}, {"GetData", 5, Ctx_GetData},
            {"SetPredication", 3, Dev_SetPredication}, {"GSSetShaderResources", 4, Dev_GSSetList}, {"GSSetSamplers", 4, Dev_GSSetList},
            {"OMSetRenderTargets", 4, Dev_OMSetRenderTargets}, {"OMSetRenderTargetsAndUnorderedAccessViews", 8, Ctx_OMSetRTsAndUAVs},
            {"OMSetBlendState", 4, Dev_OMSetBlendState}, {"OMSetDepthStencilState", 3, Dev_OMSetDepthStencilState},
            {"SOSetTargets", 4, Ret0_4}, {"DrawAuto", 1, Dev_DrawAuto}, {"DrawIndexedInstancedIndirect", 3, Ret0_3},
            {"DrawInstancedIndirect", 3, Ret0_3}, {"Dispatch", 4, Ret0_4}, {"DispatchIndirect", 3, Ret0_3},
            {"RSSetState", 2, Dev_RSSetState}, {"RSSetViewports", 3, Ctx_RSSetViewports}, {"RSSetScissorRects", 3, Dev_RSSetScissorRects},
            {"CopySubresourceRegion", 9, Dev_CopySubresourceRegion}, {"CopyResource", 3, Dev_CopyResource},
            {"UpdateSubresource", 7, Dev_UpdateSubresource}, {"CopyStructureCount", 4, Ret0_4},
            {"ClearRenderTargetView", 3, Dev_ClearRenderTargetView}, {"ClearUnorderedAccessViewUint", 3, Ret0_3},
            {"ClearUnorderedAccessViewFloat", 3, Ret0_3}, {"ClearDepthStencilView", 5, Dev_ClearDepthStencilView},
            {"GenerateMips", 2, Dev_GenerateMips}, {"SetResourceMinLOD", 3, Ret0_3}, {"GetResourceMinLOD", 2, Ctx_GetResourceMinLOD},
            {"ResolveSubresource", 6, Dev_ResolveSubresource}, {"ExecuteCommandList", 3, Ret0_3},
            {"HSSetShaderResources", 4, Ret0_4}, {"HSSetShader", 4, Ret0_4}, {"HSSetSamplers", 4, Ret0_4}, {"HSSetConstantBuffers", 4, Ret0_4},
            {"DSSetShaderResources", 4, Ret0_4}, {"DSSetShader", 4, Ret0_4}, {"DSSetSamplers", 4, Ret0_4}, {"DSSetConstantBuffers", 4, Ret0_4},
            {"CSSetShaderResources", 4, Ret0_4}, {"CSSetUnorderedAccessViews", 5, Ret0_5}, {"CSSetShader", 4, Ret0_4},
            {"CSSetSamplers", 4, Ret0_4}, {"CSSetConstantBuffers", 4, Ret0_4},
            {"VSGetConstantBuffers", 4, Dev_VSGetConstantBuffers}, {"PSGetShaderResources", 4, Dev_PSGetShaderResources},
            {"PSGetShader", 4, Ctx_PSGetShader}, {"PSGetSamplers", 4, Dev_PSGetSamplers}, {"VSGetShader", 4, Ctx_VSGetShader},
            {"PSGetConstantBuffers", 4, Dev_PSGetConstantBuffers}, {"IAGetInputLayout", 2, Dev_IAGetInputLayout},
            {"IAGetVertexBuffers", 6, Dev_IAGetVertexBuffers}, {"IAGetIndexBuffer", 4, Dev_IAGetIndexBuffer},
            {"GSGetConstantBuffers", 4, GetNone4}, {"GSGetShader", 4, GetShaderNone},
            {"IAGetPrimitiveTopology", 2, Dev_IAGetPrimitiveTopology}, {"VSGetShaderResources", 4, Dev_VSGetShaderResources},
            {"VSGetSamplers", 4, Dev_VSGetSamplers}, {"GetPredication", 3, Dev_GetPredication},
            {"GSGetShaderResources", 4, GetNone4}, {"GSGetSamplers", 4, GetNone4},
            {"OMGetRenderTargets", 4, Dev_OMGetRenderTargets}, {"OMGetRenderTargetsAndUnorderedAccessViews", 7, Ctx_OMGetRTsAndUAVs},
            {"OMGetBlendState", 4, Dev_OMGetBlendState}, {"OMGetDepthStencilState", 3, Dev_OMGetDepthStencilState},
            {"SOGetTargets", 3, Ctx_SOGetTargets}, {"RSGetState", 2, Dev_RSGetState}, {"RSGetViewports", 3, Ctx_RSGetViewports},
            {"RSGetScissorRects", 3, Dev_RSGetScissorRects},
            {"HSGetShaderResources", 4, GetNone4}, {"HSGetShader", 4, GetShaderNone}, {"HSGetSamplers", 4, GetNone4},
            {"HSGetConstantBuffers", 4, GetNone4}, {"DSGetShaderResources", 4, GetNone4}, {"DSGetShader", 4, GetShaderNone},
            {"DSGetSamplers", 4, GetNone4}, {"DSGetConstantBuffers", 4, GetNone4}, {"CSGetShaderResources", 4, GetNone4},
            {"CSGetUnorderedAccessViews", 4, GetNone4}, {"CSGetShader", 4, GetShaderNone}, {"CSGetSamplers", 4, GetNone4},
            {"CSGetConstantBuffers", 4, GetNone4}, {"ClearState", 1, Dev_ClearState}, {"Flush", 1, Dev_Flush},
            {"GetType", 1, Ctx_GetType}, {"GetContextFlags", 1, Ret0_1}, {"FinishCommandList", 3, Ctx_FinishCommandList}});
    c11_context.methods = x;

    // resources: ID3D11DeviceChild, then ID3D11Resource, then GetDesc (no Map/Unmap)
    auto res = device_child();
    add(res, {{"GetType", 2, Res_GetType}, {"SetEvictionPriority", 2, Res_SetEvictionPriority}, {"GetEvictionPriority", 1, Res_GetEvictionPriority}});
    c11_buffer.methods = res; add(c11_buffer.methods, {{"GetDesc", 2, Buf_GetDesc}});
    c11_texture.methods = res; add(c11_texture.methods, {{"GetDesc", 2, Tex_GetDesc}});
    for (ComClass* v : {&c11_srv, &c11_rtv, &c11_dsv}) {
        v->methods = device_child();
        add(v->methods, {{"GetResource", 2, View_GetResource}, {"GetDesc", 2, View11_GetDesc}});
    }
    c11_blend.methods = device_child(); add(c11_blend.methods, {{"GetDesc", 2, Blend11_GetDesc}});
    c11_depth.methods = device_child(); add(c11_depth.methods, {{"GetDesc", 2, Depth_GetDesc}});
    c11_raster.methods = device_child(); add(c11_raster.methods, {{"GetDesc", 2, Raster_GetDesc}});
    c11_sampler.methods = device_child(); add(c11_sampler.methods, {{"GetDesc", 2, Sampler_GetDesc}});
    for (ComClass* v : {&c11_layout, &c11_vs, &c11_ps, &c11_gs}) v->methods = device_child();
    c11_cmdlist.methods = device_child(); add(c11_cmdlist.methods, {{"GetContextFlags", 1, Ret0_1}});
    c11_query.methods = device_child();
    add(c11_query.methods, {{"GetDataSize", 1, Query_GetDataSize}, {"GetDesc", 2, Query_GetDesc}});
}

static bool device11_init(uint32_t w, uint32_t h, uint32_t levels, uint32_t nlevels) {
    g_d3d11 = true;
    if (!device_init(w, h)) return false;
    build_classes11();
    // the highest level asked for up to 11_0 (the shader translator reads shader model 5); 10_0 when none is given
    g_feature_level = 0xA000;
    for (uint32_t k = 0; levels && k < nlevels; ++k) {
        uint32_t l = rd32(levels + 4 * k);
        if (l <= 0xB000) { g_feature_level = l; break; }
    }
    if (!levels) g_feature_level = 0xB000;
    if (!g_dev11) { g_dev11 = wrap(new Device11, c11_device); g_ctx11 = wrap(new Context11, c11_context); }
    return true;
}
static void D3D11CreateDevice(KCpu* c) {   // (adapter, driver type, software, flags, levels, count, SDK version, device**, level*, context**)
    log("D3D11CreateDevice flags %X, %u feature levels", A(3), A(5));
    if (!device11_init(1280, 720, A(4), A(5))) {
        if (A(7)) wr32(A(7), 0); if (A(9)) wr32(A(9), 0);
        ret(c, 10, E_FAIL); return;
    }
    out_obj(A(7), g_dev11);
    out_obj(A(9), g_ctx11);
    if (A(8)) wr32(A(8), g_feature_level);
    ret(c, 10, S_OK);
}
// (adapter, driver type, software, flags, levels, count, SDK version, swap chain desc, swap chain**, device**, level*, context**)
static void D3D11CreateDeviceAndSwapChain(KCpu* c) {
    uint32_t desc = A(7);
    uint32_t w = desc && rd32(desc) ? rd32(desc) : 1280, h = desc && rd32(desc + 4) ? rd32(desc + 4) : 720;
    log("D3D11CreateDeviceAndSwapChain %ux%u flags %X", w, h, A(3));
    if (!device11_init(w, h, A(4), A(5))) {
        for (int k : {8, 9, 11}) if (A(k)) wr32(A(k), 0);
        ret(c, 12, E_FAIL); return;
    }
    if (A(8)) wr32(A(8), desc ? make_swapchain(desc) : 0);
    out_obj(A(9), g_dev11);
    out_obj(A(11), g_ctx11);
    if (A(10)) wr32(A(10), g_feature_level);
    ret(c, 12, S_OK);
}
#undef A

// the app's "Capture a frame": the next two whole frames are traced into dir (trace.txt, pictures, shaders; done.txt at the end)
void d3d10_capture(const char* dir) {
    if (g_cap_state != 0) return;
    { std::lock_guard<std::mutex> lk(g_cap_mutex); g_cap_dir = dir; }
    g_cap_state = 1;
}

void register_d3d10() {
    reg_import("d3d10.dll", "D3D10CreateDeviceAndSwapChain", D3D10CreateDeviceAndSwapChain);
    reg_import("d3d10.dll", "D3D10CreateDevice", D3D10CreateDevice);
    reg_import("d3d10.dll", "D3D10ReflectShader", D3D10ReflectShader);
    reg_import("d3d10.dll", "D3D10DisassembleShader", D3D10_NotImplemented5);
    reg_import("dxgi.dll", "CreateDXGIFactory", CreateDXGIFactory);
    reg_import("dxgi.dll", "CreateDXGIFactory1", CreateDXGIFactory);
    reg_import("d3d11.dll", "D3D11CreateDevice", D3D11CreateDevice);
    reg_import("d3d11.dll", "D3D11CreateDeviceAndSwapChain", D3D11CreateDeviceAndSwapChain);
}

} // namespace krt
