// The Wii U's graphics library (GX2) on OpenGL ES 3.2.
//
// Game threads record: every call becomes a few words in the list the thread is filling (a display list, or the frame).
// One thread owns the GL context and plays the lists back against a copy of the console's register state. Images the GPU
// drew live on as GL textures under their console address; images the CPU made are read out of console memory when used.
#include "esp_rt.h"
#include "gx2_gl.h"
#include "gx2_tile.h"
#include "kiln/latte.h"
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <EGL/egl.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
extern "C" uint8_t* ESPMEM;
namespace {
uint32_t W(uint32_t a) { return esp_ld32(ESPMEM, a); }
void P(uint32_t a, uint32_t v) { esp_st32(ESPMEM, a, v); }
uint32_t fb(double d) { float f = (float)d; uint32_t v; memcpy(&v, &f, 4); return v; }
float bf(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
void (*g_log)(const char*) = nullptr;
template <class... A> void note(const char* f, A... a) { if (!g_log) return; char b[16000]; if constexpr (sizeof...(a) == 0) snprintf(b, sizeof b, "%s", f); else snprintf(b, sizeof b, f, a...); g_log(b); }

// ---- recording
enum Op : uint32_t { End, Call, Context, Viewport, Scissor, ColorBuf, DepthBuf, VS, PS, FS, Attrib, VReg, PReg, PTex, PSamp, VTex, VSamp, Blend, ColorCtl, DepthCtl, AlphaTest,
    Polygon, PolyOffset, Masks, BlendColor, ClearC, ClearD, Draw, DrawI, Copy, DepthCopy, Scan, Swap, LineW };
typedef std::vector<uint32_t> List;
std::mutex g_m;
std::condition_variable g_cv;
List g_now;                                     // the frame being recorded
std::deque<List> g_queue;
std::unordered_map<uint32_t, std::shared_ptr<List>> g_lists;
uint64_t g_sent = 0, g_done = 0;
struct Rec { List l; uint32_t at = 0; bool on = false; };
thread_local Rec t_rec;
void put(uint32_t op, const uint32_t* w, size_t n) {
    auto add = [&](List& l) { l.push_back(op | (uint32_t)n << 8); l.insert(l.end(), w, w + n); };
    if (t_rec.on) { add(t_rec.l); return; }
    std::lock_guard<std::mutex> g(g_m);
    add(g_now);
}
template <class... A> void put_all(uint32_t op, A... a) { uint32_t w[] = {(uint32_t)a..., 0}; put(op, w, sizeof...(a)); }
void put_mem(uint32_t op, uint32_t first, uint32_t at, size_t n) {      // first, then n words of console memory
    uint32_t w[256];
    n = std::min(n, (size_t)255);
    w[0] = first;
    for (size_t k = 0; k < n; ++k) w[k + 1] = W(at + 4 * (uint32_t)k);
    put(op, w, n + 1);
}
void submit(bool wait) {
    std::unique_lock<std::mutex> g(g_m);
    if (!g_now.empty()) { g_queue.push_back(std::move(g_now)); g_now = List(); ++g_sent; g_cv.notify_all(); }
    uint64_t n = g_sent;
    if (wait) g_cv.wait(g, [&] { return g_done >= n; });
}

// ---- state, as the console's registers hold it
struct Surf { uint32_t w[14 + 2]; uint32_t dim() const { return w[0]; } uint32_t width() const { return w[1]; } uint32_t height() const { return w[2]; } uint32_t depth() const { return w[3]; } uint32_t mips() const { return w[4]; } uint32_t format() const { return w[5]; } uint32_t aa() const { return w[6]; } uint32_t image() const { return w[9]; } uint32_t mip() const { return w[11]; } uint32_t tile() const { return w[12]; } uint32_t swizzle() const { return w[13]; } uint32_t pitch() const { return w[15]; } };
enum { TexWords = 0x9C / 4 };
struct Tex { uint32_t w[TexWords]; bool set = false; const Surf& s() const { return *(const Surf*)w; } };
struct State {
    float view[6] = {0, 0, 1280, 720, 0, 1};
    uint32_t sci[4] = {0, 0, 1280, 720};
    Tex color[8], depth;
    uint32_t vs = 0, ps = 0, fs = 0;
    uint32_t attr[16][3] = {};
    uint32_t vreg[1024] = {}, preg[1024] = {};
    Tex ptex[18], vtex[18];
    uint32_t psamp[18][3] = {}, vsamp[18][3] = {};
    uint32_t blend[8][7] = {};
    uint32_t cc[4] = {0xCC, 0, 0, 1}, dc[3] = {1, 1, 1}, at[3] = {};
    uint32_t poly[9] = {}, po[5] = {}, mask[8] = {15, 15, 15, 15, 15, 15, 15, 15}, bc[4] = {};
    uint32_t line = 0x3f800000;
};
std::map<uint32_t, State> g_ctx;
State g_plain;
State* S = &g_plain;

// ---- images
struct Fmt { GLenum in, ext, type; int bits; bool bc; };
Fmt fmt_of(uint32_t f) {
    switch (f & 0x3f) {
    case 0x01: return {(f & 0x200) ? (GLenum)GL_R8_SNORM : (GLenum)GL_R8, GL_RED, (f & 0x200) ? (GLenum)GL_BYTE : (GLenum)GL_UNSIGNED_BYTE, 8, false};
    case 0x07: return {(f & 0x200) ? (GLenum)GL_RG8_SNORM : (GLenum)GL_RG8, GL_RG, (f & 0x200) ? (GLenum)GL_BYTE : (GLenum)GL_UNSIGNED_BYTE, 16, false};
    case 0x05: return {GL_R16F, GL_RED, GL_UNSIGNED_SHORT, 16, false};
    case 0x06: return {GL_R16F, GL_RED, GL_HALF_FLOAT, 16, false};
    case 0x08: return {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 16, false};
    case 0x0a: return {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 16, false};
    case 0x0b: return {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 16, false};
    case 0x0e: return {GL_R32F, GL_RED, GL_FLOAT, 32, false};
    case 0x0f: case 0x10: return {GL_RG16F, GL_RG, GL_HALF_FLOAT, 32, false};
    case 0x11: return {GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 32, false};
    case 0x16: return {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, 32, false};
    case 0x19: return {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 32, false};
    case 0x1c: return {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 64, false};
    case 0x1d: case 0x1e: return {GL_RG32F, GL_RG, GL_FLOAT, 64, false};
    case 0x1f: case 0x20: return {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 64, false};
    case 0x22: case 0x23: return {GL_RGBA32F, GL_RGBA, GL_FLOAT, 128, false};
    case 0x31: return {(f & 0x400) ? (GLenum)GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT : (GLenum)GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 0, 0, 64, true};
    case 0x32: return {(f & 0x400) ? (GLenum)GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT : (GLenum)GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 0, 0, 128, true};
    case 0x33: return {(f & 0x400) ? (GLenum)GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT : (GLenum)GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 0, 0, 128, true};
    case 0x34: return {(f & 0x200) ? (GLenum)GL_COMPRESSED_SIGNED_RED_RGTC1_EXT : (GLenum)GL_COMPRESSED_RED_RGTC1_EXT, 0, 0, 64, true};
    case 0x35: return {(f & 0x200) ? (GLenum)GL_COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT : (GLenum)GL_COMPRESSED_RED_GREEN_RGTC2_EXT, 0, 0, 128, true};
    default: return {(f & 0x400) ? (GLenum)GL_SRGB8_ALPHA8 : (GLenum)GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 32, false};
    }
}
bool is_depth(GLenum f) { return f == GL_DEPTH24_STENCIL8 || f == GL_DEPTH32F_STENCIL8 || f == GL_DEPTH_COMPONENT32F || f == GL_DEPTH_COMPONENT16; }
struct Image { GLuint tex = 0; GLenum target = GL_TEXTURE_2D, in = 0; uint32_t w = 0, h = 0, d = 1, mips = 1, format = 0; bool gpu = false; uint64_t hash = 0, frame = ~0ull, stamp = 0; };
std::unordered_map<uint32_t, std::vector<Image>> g_img;
uint64_t g_frame = 0, g_stamp = 0;
Image* find(uint32_t at, uint32_t w, uint32_t h, uint32_t f, bool gpu) {
    auto i = g_img.find(at);
    Image* b = nullptr;
    if (i != g_img.end()) for (auto& m : i->second) if (m.gpu == gpu && m.w == w && m.h == h && (gpu || m.format == f) && (!b || m.stamp > b->stamp)) b = &m;
    return b;
}
// a surface something draws into
Image* target(const Surf& s, bool depth) {
    uint32_t f = s.format();
    Fmt k = fmt_of(f);
    if (depth) k.in = (f & 0x3f) == 0x05 ? GL_DEPTH_COMPONENT16 : (f & 0x3f) == 0x0e ? GL_DEPTH_COMPONENT32F : (f & 0x3f) == 0x1c ? GL_DEPTH32F_STENCIL8 : GL_DEPTH24_STENCIL8;
    if (k.bc || !s.image() || !s.width() || !s.height()) return nullptr;
    uint32_t n = std::max(1u, s.mips()), d = s.dim() == 3 || s.dim() == 5 || s.dim() == 2 ? std::max(1u, s.depth()) : 1;
    for (auto& m : g_img[s.image()]) if (m.gpu && m.w == s.width() && m.h == s.height() && m.in == k.in) { m.stamp = ++g_stamp; return &m; }
    Image m;
    m.gpu = true; m.w = s.width(); m.h = s.height(); m.d = s.dim() == 3 ? 6 : d; m.in = k.in; m.format = f; m.mips = n; m.stamp = ++g_stamp;
    m.target = s.dim() == 3 ? GL_TEXTURE_CUBE_MAP : d > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    glGenTextures(1, &m.tex);
    glBindTexture(m.target, m.tex);
    if (m.target == GL_TEXTURE_2D_ARRAY) glTexStorage3D(m.target, (int)n, k.in, (int)m.w, (int)m.h, (int)d);
    else glTexStorage2D(m.target, (int)n, k.in, (int)m.w, (int)m.h);
    if (GLenum e = glGetError()) note("target %08X %ux%u format %X mips %u: GL error %X", s.image(), m.w, m.h, f, n, e);
    else note("drawing surface %08X: %ux%u format %X", s.image(), m.w, m.h, f);
    auto& v = g_img[s.image()];
    v.push_back(m);
    return &v.back();
}
uint32_t up2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }
void untile(const Surf& s, int bits, bool bc, uint32_t level, uint32_t slice, std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) {
    uint32_t base = s.image(), mode = s.tile(), pitch = s.pitch(), W0 = s.width(), H0 = s.height();
    w = std::max(1u, W0 >> level); h = std::max(1u, H0 >> level);
    uint32_t ew = bc ? (w + 3) / 4 : w, eh = bc ? (h + 3) / 4 : h, ah;
    if (level) {
        base = s.mip() + (level > 1 ? s.w[16 + level - 1] : 0);
        uint32_t pw = std::max(1u, up2(W0) >> level), ph = std::max(1u, up2(H0) >> level);
        if (bc) { pw = (pw + 3) / 4; ph = (ph + 3) / 4; }
        if (mode >= 4 && mode != 16 && (pw < 32 || ph < 16)) mode = 2;
        uint32_t pa = mode == 2 || mode == 3 ? 8 : mode >= 4 && mode != 16 ? 32 : 64;
        if (mode == 2) pa = std::max(8u, 256u * 8 / (uint32_t)bits / 8);
        pitch = (pw + pa - 1) / pa * pa;
        eh = std::min(eh, ph);
    }
    uint32_t ha = mode == 2 || mode == 3 ? 8 : mode >= 4 && mode != 16 ? 16 : 1;
    ah = (eh + ha - 1) / ha * ha;
    int by = bits / 8;
    out.resize((size_t)ew * eh * by);
    for (uint32_t y = 0; y < eh; ++y)
        for (uint32_t x = 0; x < ew; ++x)
            memcpy(&out[((size_t)y * ew + x) * by], ESPMEM + (uint32_t)(base + gx2_tile_offset(x, y, slice, bits, pitch, ah, mode, s.swizzle(), false)), by);
}
uint64_t sample_hash(const Surf& s) {
    uint32_t n = std::max(64u, s.w[8]), step = std::max(8u, n / 4096 & ~7u);
    uint64_t h = n;
    if (s.image() + (uint64_t)n > 0x100000000ull) return 0;
    for (uint32_t k = 0; k + 8 <= n; k += step) { uint64_t v; memcpy(&v, ESPMEM + s.image() + k, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    return h;
}
Image* cpu_image(const Surf& s) {
    Image* m = find(s.image(), s.width(), s.height(), s.format(), false);
    if (m && m->frame == g_frame) return m;
    uint64_t h = sample_hash(s);
    if (m && m->hash == h) { m->frame = g_frame; return m; }
    Fmt k = fmt_of(s.format());
    if (is_depth(k.in)) k = {GL_R32F, GL_RED, GL_FLOAT, 32, false};
    if (!m) {
        Image n;
        n.w = s.width(); n.h = s.height(); n.format = s.format(); n.in = k.in;
        n.mips = std::max(1u, std::min(s.mips(), 13u));
        while (n.mips > 1 && !(std::max(n.w, n.h) >> (n.mips - 1))) --n.mips;
        if (!s.mip()) n.mips = 1;
        n.target = s.dim() == 3 ? GL_TEXTURE_CUBE_MAP : s.dim() == 2 ? GL_TEXTURE_3D : s.dim() == 5 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
        n.d = n.target == GL_TEXTURE_2D ? 1 : std::max(1u, s.depth());
        glGenTextures(1, &n.tex);
        glBindTexture(n.target, n.tex);
        if (n.target == GL_TEXTURE_3D || n.target == GL_TEXTURE_2D_ARRAY) glTexStorage3D(n.target, (int)n.mips, k.in, (int)n.w, (int)n.h, (int)n.d);
        else glTexStorage2D(n.target, (int)n.mips, k.in, (int)n.w, (int)n.h);
        g_img[s.image()].push_back(n);
        m = &g_img[s.image()].back();
    }
    m->hash = h; m->frame = g_frame; m->stamp = ++g_stamp;
    glBindTexture(m->target, m->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    std::vector<uint8_t> px;
    for (uint32_t l = 0; l < m->mips; ++l) {
        uint32_t layers = m->target == GL_TEXTURE_CUBE_MAP ? 6 : m->target == GL_TEXTURE_3D ? std::max(1u, m->d >> l) : m->d;
        for (uint32_t z = 0; z < layers; ++z) {
            uint32_t w, hh;
            untile(s, k.bits, k.bc, l, z, px, w, hh);
            bool flat = m->target == GL_TEXTURE_2D || m->target == GL_TEXTURE_CUBE_MAP;
            GLenum t = m->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + z : m->target;
            if (k.bc) { if (flat) glCompressedTexSubImage2D(t, (int)l, 0, 0, (int)w, (int)hh, k.in, (int)px.size(), px.data()); else glCompressedTexSubImage3D(t, (int)l, 0, 0, (int)z, (int)w, (int)hh, 1, k.in, (int)px.size(), px.data()); }
            else if (flat) glTexSubImage2D(t, (int)l, 0, 0, (int)w, (int)hh, k.ext, k.type, px.data());
            else glTexSubImage3D(t, (int)l, 0, 0, (int)z, (int)w, (int)hh, 1, k.ext, k.type, px.data());
        }
    }
    if (GLenum e = glGetError()) note("image %08X %ux%u format %X dim %u mips %u: GL error %X", s.image(), m->w, m->h, m->format, s.dim(), m->mips, e);
    return m;
}
Image* any_image(const Surf& s) {
    if (Image* m = find(s.image(), s.width(), s.height(), s.format(), true)) return m;
    return cpu_image(s);
}

// ---- programs
struct Shader { kiln::LatteShader l; GLuint id = 0; uint32_t ints = 0; };
struct Prog { GLuint id = 0; const Shader *v = nullptr, *p = nullptr; };
std::map<std::pair<uint32_t, uint32_t>, Shader> g_vs;           // console address, whole number attributes
std::map<std::pair<uint32_t, uint32_t>, Shader> g_ps;           // console address, vertex shader's address
std::map<std::pair<const Shader*, const Shader*>, Prog> g_prog;
struct Attr { uint32_t loc, buf, off, fmt, type, div, sel, swap; };
GLuint compile(GLenum t, const std::string& src, uint32_t at) {
    GLuint s = glCreateShader(t);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char b[400] = ""; glGetShaderInfoLog(s, sizeof b, nullptr, b); note("shader %08X: %s", at, b); }
    return s;
}
std::vector<kiln::LatteTexture> samplers(uint32_t at, uint32_t n, uint32_t list) {
    std::vector<kiln::LatteTexture> v;
    (void)at;
    for (uint32_t k = 0; k < n && k < 32; ++k) { kiln::LatteTexture t; t.kind = kiln::latte_kind(W(list + 12 * k + 4)); t.unit = (int)W(list + 12 * k + 8); v.push_back(t); }
    return v;
}
const Prog* program(const std::vector<Attr>& at) {
    if (!S->vs || !S->ps) return nullptr;
    uint32_t ints = 0;
    for (auto& a : at) if (a.loc < 32 && (a.fmt & 0x100)) ints |= 1u << a.loc;
    uint32_t vc = W(S->vs + 0xD4), pc = W(S->ps + 0xA8);
    Shader& v = g_vs[{vc, ints}];
    if (!v.id) {
        kiln::LatteOptions o;
        o.int_attributes = v.ints = ints;
        v.l = kiln::latte_vertex(ESPMEM + S->vs, ESPMEM + vc, W(S->vs + 0xD0), o, samplers(S->vs, W(S->vs + 0xFC), W(S->vs + 0x100)));
        if (v.l.glsl.empty()) note("vertex shader %08X: %s", vc, v.l.error.c_str());
        v.id = compile(GL_VERTEX_SHADER, v.l.glsl, vc);
    }
    Shader& p = g_ps[{pc, vc}];
    if (!p.id) {
        kiln::LatteOptions o;
        o.varyings = &v.l.outputs;
        p.l = kiln::latte_pixel(ESPMEM + S->ps, ESPMEM + pc, W(S->ps + 0xA4), o, samplers(S->ps, W(S->ps + 0xD0), W(S->ps + 0xD4)));
        if (p.l.glsl.empty()) note("pixel shader %08X: %s", pc, p.l.error.c_str());
        p.id = compile(GL_FRAGMENT_SHADER, p.l.glsl, pc);
    }
    Prog& g = g_prog[{&v, &p}];
    if (!g.id) {
        g.v = &v; g.p = &p;
        g.id = glCreateProgram();
        glAttachShader(g.id, v.id);
        glAttachShader(g.id, p.id);
        glLinkProgram(g.id);
        GLint ok = 0;
        glGetProgramiv(g.id, GL_LINK_STATUS, &ok);
        if (!ok) { char b[400] = ""; glGetProgramInfoLog(g.id, sizeof b, nullptr, b); note("program %08X + %08X: %s", vc, pc, b); }
    }
    return &g;
}

// ---- drawing
GLuint g_fbo, g_fbo2, g_ub[2], g_vb, g_ib, g_vao, g_samp[36];
PFNGLCLIPCONTROLEXTPROC g_clip = nullptr;
void attach(GLenum fbo, GLenum at, Image* m, uint32_t mip = 0, uint32_t layer = 0) {
    if (m) { mip = std::min(mip, m->mips - 1); layer = std::min(layer, std::max(1u, m->d) - 1); }
    if (!m) glFramebufferTexture2D(fbo, at, GL_TEXTURE_2D, 0, 0);
    else if (m->target == GL_TEXTURE_2D) glFramebufferTexture2D(fbo, at, GL_TEXTURE_2D, m->tex, (int)mip);
    else if (m->target == GL_TEXTURE_CUBE_MAP) glFramebufferTexture2D(fbo, at, GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, m->tex, (int)mip);
    else glFramebufferTextureLayer(fbo, at, m->tex, (int)mip, (int)layer);
}
bool has_stencil(GLenum f) { return f == GL_DEPTH24_STENCIL8 || f == GL_DEPTH32F_STENCIL8; }
void attach_depth(GLenum fbo, Image* m) {
    attach(fbo, GL_DEPTH_ATTACHMENT, m);
    attach(fbo, GL_STENCIL_ATTACHMENT, m && has_stencil(m->in) ? m : nullptr);
}
float half_f(uint16_t h) {
    int e = h >> 10 & 31, m = h & 1023;
    float v = e == 0 ? (float)m / 16777216.0f : e == 31 ? 65504.0f : std::ldexp(1.0f + (float)m / 1024.0f, e - 15);
    return h & 0x8000 ? -v : v;
}
// one attribute of one vertex as four floats (or four whole numbers), whatever the game packed it as
void decode(const Attr& a, const uint8_t* s, uint32_t* out) {
    static const uint8_t bits[20][4] = {{8}, {4, 4}, {16}, {16}, {8, 8}, {32}, {32}, {16, 16}, {16, 16}, {11, 11, 10}, {8, 8, 8, 8}, {10, 10, 10, 2}, {32, 32}, {32, 32}, {16, 16, 16, 16}, {16, 16, 16, 16}, {32, 32, 32}, {32, 32, 32}, {32, 32, 32, 32}, {32, 32, 32, 32}};
    uint32_t t = std::min(a.fmt & 0xff, 19u);
    bool isf = t == 3 || t == 6 || t == 8 || t == 9 || t == 13 || t == 15 || t == 17 || t == 19, in = a.fmt & 0x100, sg = a.fmt & 0x200, sc = a.fmt & 0x800;
    uint32_t v[4] = {0, 0, 0, in ? 1u : 0x3f800000u};
    int w = bits[t][0];
    uint32_t packed = 0;
    bool pk = w != 8 && w != 16 && w != 32;
    if (pk) packed = t == 1 ? s[0] : (a.swap == 2 || a.swap == 3) ? (uint32_t)s[0] << 24 | s[1] << 16 | s[2] << 8 | s[3] : (uint32_t)s[3] << 24 | s[2] << 16 | s[1] << 8 | s[0];
    for (int k = 0, sh = 0; k < 4 && bits[t][k]; ++k) {
        int b = bits[t][k];
        uint32_t r;
        if (pk) { r = packed >> sh & ((1u << b) - 1); sh += b; }
        else if (b == 8) r = s[k];
        else if (b == 16) r = a.swap ? (uint32_t)s[2 * k] << 8 | s[2 * k + 1] : (uint32_t)s[2 * k + 1] << 8 | s[2 * k];
        else r = a.swap ? (uint32_t)s[4 * k] << 24 | s[4 * k + 1] << 16 | s[4 * k + 2] << 8 | s[4 * k + 3] : (uint32_t)s[4 * k + 3] << 24 | s[4 * k + 2] << 16 | s[4 * k + 1] << 8 | s[4 * k];
        int32_t i = sg && b < 32 ? (int32_t)(r << (32 - b)) >> (32 - b) : (int32_t)r;
        if (isf) v[k] = b == 16 ? fb(half_f((uint16_t)r)) : r;
        else if (in) v[k] = (uint32_t)i;
        else if (sc) v[k] = fb(sg ? (double)i : (double)r);
        else v[k] = sg ? fb(std::max(-1.0, (double)i / ((1u << (b - 1)) - 1))) : fb((double)r / (b == 32 ? 4294967295.0 : (double)((1u << b) - 1)));
    }
    for (int k = 0; k < 4; ++k) { uint32_t q = a.sel >> (24 - 8 * k) & 255; out[k] = q < 4 ? v[q] : q == 5 ? (in ? 1u : 0x3f800000u) : 0; }
}
GLenum cmp_of(uint32_t f) { static const GLenum t[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS}; return t[f & 7]; }
GLenum factor(uint32_t f) {
    static const GLenum t[] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE, GL_ONE, GL_ONE, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR, GL_ONE, GL_ONE, GL_ONE, GL_ONE, GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA};
    return f < 21 ? t[f] : GL_ONE;
}
GLenum equation(uint32_t e) { static const GLenum t[] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_MIN, GL_MAX, GL_FUNC_REVERSE_SUBTRACT}; return e < 5 ? t[e] : GL_FUNC_ADD; }
void bind_textures(const kiln::LatteShader& l, Tex* tx, uint32_t (*sm)[3], int first) {
    for (auto& t : l.textures) {
        int u = first + t.unit;
        if (t.unit >= 16) continue;
        glActiveTexture(GL_TEXTURE0 + (GLenum)u);
        Tex& x = tx[t.unit];
        if (!x.set || !x.s().image() || !x.s().width()) { glBindTexture(GL_TEXTURE_2D, 0); continue; }
        Image* m = any_image(x.s());
        glBindTexture(m->target, m->tex);
        uint32_t c = x.w[0x84 / 4];
        static const GLint sw[] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA, GL_ZERO, GL_ONE, GL_ZERO, GL_ZERO};
        for (int k = 0; k < 4; ++k) glTexParameteri(m->target, GL_TEXTURE_SWIZZLE_R + (GLenum)k, sw[c >> (24 - 8 * k) & 7]);
        if (is_depth(m->in)) glTexParameteri(m->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
        const uint32_t* s = sm[std::min(t.sampler, 17)];
        GLuint o = g_samp[u];
        static const GLint wr[] = {GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_BORDER, GL_CLAMP_TO_BORDER};
        glSamplerParameteri(o, GL_TEXTURE_WRAP_S, wr[s[0] & 7]);
        glSamplerParameteri(o, GL_TEXTURE_WRAP_T, wr[s[0] >> 3 & 7]);
        glSamplerParameteri(o, GL_TEXTURE_WRAP_R, wr[s[0] >> 6 & 7]);
        bool mg = s[0] >> 9 & 1, mn = s[0] >> 12 & 1;
        uint32_t mp = m->mips > 1 ? s[0] >> 17 & 3 : 0;
        glSamplerParameteri(o, GL_TEXTURE_MAG_FILTER, mg ? GL_LINEAR : GL_NEAREST);
        glSamplerParameteri(o, GL_TEXTURE_MIN_FILTER, mp == 0 ? (mn ? GL_LINEAR : GL_NEAREST) : mp == 1 ? (mn ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : (mn ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR));
        glSamplerParameteri(o, GL_TEXTURE_COMPARE_MODE, t.compare ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
        if (t.compare) glSamplerParameteri(o, GL_TEXTURE_COMPARE_FUNC, (GLint)cmp_of(s[0] >> 26));
        glSamplerParameterf(o, GL_TEXTURE_MIN_LOD, (float)(s[1] & 1023) / 64.0f);
        glSamplerParameterf(o, GL_TEXTURE_MAX_LOD, (float)(s[1] >> 10 & 1023) / 64.0f);
        glBindSampler((GLuint)u, o);
    }
}
uint64_t g_draws = 0, g_skipped = 0;
// for looking into one frame: every step into a picture, and nothing drawn at all before a given frame
uint64_t g_trace = ~0ull, g_first = 0;
int g_step = 0;
uint32_t g_last_at = 0;
void step(Image* m, uint32_t at, const char* what) {
    if (!m || g_frame != g_trace) return;
    note("step %03d %s %08X %ux%u gl %X", g_step, what, at, m->w, m->h, m->in);
    if (gx2_on_step) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo2);
        attach(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, m);
        attach_depth(GL_READ_FRAMEBUFFER, nullptr);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        gx2_on_step(g_step, what, m->w, m->h, m->in == GL_RGBA16F || m->in == GL_R32F || m->in == GL_R11F_G11F_B10F || m->in == GL_RG16F || m->in == GL_RGBA32F || m->in == GL_R16F);
    }
    ++g_step;
}
Image* g_pend = nullptr;
uint32_t g_pend_at = 0, g_pend_n = 0;
void flush_step() { if (g_pend) { char b[40]; snprintf(b, sizeof b, "%u draws", g_pend_n); Image c = *g_pend; g_pend = nullptr; step(&c, g_pend_at, b); } }
void draw(uint32_t prim, uint32_t count, bool indexed, uint32_t itype, uint32_t iat, uint32_t base, uint32_t inst) {
    static std::vector<uint32_t> ix, vb;
    static std::vector<Attr> at;
    if (!count || g_frame < g_first) return;
    ++g_draws;
    at.clear();
    if (S->fs) {
        uint32_t p = W(S->fs + 12), n = std::min(W(S->fs + 16), 16u);
        for (uint32_t k = 0; k < n; ++k) { Attr a; for (int j = 0; j < 8; ++j) ((uint32_t*)&a)[j] = W(p + 32 * k + 4 * (uint32_t)j); at.push_back(a); }
    }
    const Prog* g = program(at);
    if (!g || g->v->l.glsl.empty() || g->p->l.glsl.empty()) { ++g_skipped; return; }
    // which vertices
    ix.resize(count);
    uint32_t lo = ~0u, hi = 0;
    for (uint32_t k = 0; k < count; ++k) {
        uint32_t v = k;
        if (indexed) {
            const uint8_t* p = ESPMEM + iat;
            v = itype == 4 ? (uint32_t)p[2 * k] << 8 | p[2 * k + 1] : itype == 0 ? (uint32_t)p[2 * k + 1] << 8 | p[2 * k] : itype == 9 ? W(iat + 4 * k) : (uint32_t)p[4 * k + 3] << 24 | p[4 * k + 2] << 16 | p[4 * k + 1] << 8 | p[4 * k];
            if ((itype == 4 || itype == 0) && v == 0xFFFF) { ix[k] = ~0u; continue; }
        }
        ix[k] = v;
        lo = std::min(lo, v); hi = std::max(hi, v);
    }
    if (lo > hi || hi - lo > 0x100000) { ++g_skipped; return; }
    if (prim == 0x13) {     // four corners at a time: two triangles
        std::vector<uint32_t> t;
        for (uint32_t k = 0; k + 3 < count; k += 4) for (int j : {0, 1, 2, 0, 2, 3}) t.push_back(ix[k + (uint32_t)j]);
        ix.swap(t);
        prim = 4;
    } else if (prim == 0x11) {
        std::vector<uint32_t> t;
        note("rectangles aren't drawn yet");
        return;
    }
    static const GLenum pr[] = {GL_TRIANGLES, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP};
    GLenum mode = prim < 7 ? pr[prim] : prim == 12 ? GL_LINE_LOOP : GL_TRIANGLES;
    for (auto& v : ix) if (v != ~0u) v -= lo;
    // where to
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    GLenum bufs[8];
    int nb = 0;
    uint32_t tw = 0, th = 0;
    for (int k = 0; k < 8; ++k) {
        bool on = S->color[k].set && (S->cc[3] || true) && std::count(g->p->l.outputs.begin(), g->p->l.outputs.end(), (uint8_t)k) && k < 4;
        Image* m = on ? target(S->color[k].s(), false) : nullptr;
        attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + (GLenum)k, m, S->color[k].w[29], S->color[k].w[30]);     // its mip level and side
        bufs[k] = m ? GL_COLOR_ATTACHMENT0 + (GLenum)k : GL_NONE;
        if (m) { nb = k + 1; tw = m->w; th = m->h; }
    }
    Image* dm = S->depth.set ? target(S->depth.s(), true) : nullptr;
    if (dm && tw && (dm->w < tw || dm->h < th)) dm = nullptr;       // the last pass's: not meant for this one
    attach_depth(GL_FRAMEBUFFER, dm);
    if (nb) glDrawBuffers(nb, bufs); else glDrawBuffers(1, bufs);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { if (++g_skipped < 20) note("can't draw to %08X %X + %08X %X", S->color[0].s().image(), S->color[0].s().format(), S->depth.s().image(), S->depth.s().format()); return; }
    // state
    glUseProgram(g->id);
    glViewport((int)S->view[0], (int)S->view[1], (int)S->view[2], (int)S->view[3]);
    glDepthRangef(S->view[4], S->view[5]);
    glEnable(GL_SCISSOR_TEST);
    glScissor((int)S->sci[0], (int)S->sci[1], (int)S->sci[2], (int)S->sci[3]);
    if (S->dc[0] & 1 && dm) { glEnable(GL_DEPTH_TEST); glDepthFunc(cmp_of(S->dc[2])); glDepthMask(S->dc[1] & 1); } else glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    bool cf = S->poly[1], cb = S->poly[2];
    if (cf || cb) { glEnable(GL_CULL_FACE); glCullFace(cf && cb ? GL_FRONT_AND_BACK : cf ? GL_FRONT : GL_BACK); } else glDisable(GL_CULL_FACE);
    glFrontFace(S->poly[0] ? GL_CW : GL_CCW);
    if (S->poly[6] || S->poly[7]) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(bf(S->po[1]) / 16.0f, bf(S->po[0])); } else glDisable(GL_POLYGON_OFFSET_FILL);
    glBlendColor(bf(S->bc[0]), bf(S->bc[1]), bf(S->bc[2]), bf(S->bc[3]));
    for (int k = 0; k < std::max(nb, 1); ++k) {
        uint32_t* b = S->blend[k];
        GLuint i = (GLuint)k;
        if (S->cc[1] >> k & 1) {
            glEnablei(GL_BLEND, i);
            bool sep = b[3];
            glBlendFuncSeparatei(i, factor(b[0]), factor(b[1]), factor(sep ? b[4] : b[0]), factor(sep ? b[5] : b[1]));
            glBlendEquationSeparatei(i, equation(b[2]), equation(sep ? b[6] : b[2]));
        } else glDisablei(GL_BLEND, i);
        uint32_t m = S->cc[3] ? S->mask[k] : 0;
        glColorMaski(i, m & 1, m >> 1 & 1, m >> 2 & 1, m >> 3 & 1);
    }
    bind_textures(g->p->l, S->ptex, S->psamp, 0);
    bind_textures(g->v->l, S->vtex, S->vsamp, 16);
    for (int k = 0; k < 2; ++k) {
        int n = k ? g->p->l.uniforms : g->v->l.uniforms;
        if (!n) continue;
        glBindBuffer(GL_UNIFORM_BUFFER, g_ub[k]);
        glBufferData(GL_UNIFORM_BUFFER, n * 16, k ? S->preg : S->vreg, GL_STREAM_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)k, g_ub[k]);
    }
    // vertices
    uint32_t nv = hi - lo + 1;
    vb.clear();
    glBindVertexArray(g_vao);
    for (GLuint k = 0; k < 16; ++k) glDisableVertexAttribArray(k);
    glBindBuffer(GL_ARRAY_BUFFER, g_vb);
    size_t used = 0;
    for (auto& a : at) used += std::count(g->v->l.inputs.begin(), g->v->l.inputs.end(), (uint8_t)a.loc) ? (a.type == 1 ? inst : nv) : 0;
    vb.resize(used * 4);
    size_t o = 0;
    for (auto& a : at) {
        if (!std::count(g->v->l.inputs.begin(), g->v->l.inputs.end(), (uint8_t)a.loc) || a.loc >= 16 || a.buf >= 16) continue;
        const uint32_t* b = S->attr[a.buf];
        uint32_t n = a.type == 1 ? inst : nv, first = a.type == 1 ? 0 : lo + base;
        glEnableVertexAttribArray(a.loc);
        if (a.fmt & 0x100) glVertexAttribIPointer(a.loc, 4, GL_INT, 16, (void*)(o * 4)); else glVertexAttribPointer(a.loc, 4, GL_FLOAT, GL_FALSE, 16, (void*)(o * 4));
        glVertexAttribDivisor(a.loc, a.type == 1 ? 1 : 0);
        for (uint32_t k = 0; k < n; ++k, o += 4) {
            uint32_t q = (first + k) * b[1] + a.off;
            if (b[2] && q < b[0]) decode(a, ESPMEM + b[2] + q, &vb[o]); else memset(&vb[o], 0, 16);
        }
    }
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(vb.size() * 4), vb.data(), GL_STREAM_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ib);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ix.size() * 4), ix.data(), GL_STREAM_DRAW);
    glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    glDrawElementsInstanced(mode, (int)ix.size(), GL_UNSIGNED_INT, nullptr, (int)std::max(1u, inst));
    if (GLenum e = glGetError()) { static int n = 0; if (++n < 20) note("draw: GL error %X", e); }
    if (g_frame == g_trace) {
        Image* m = nb ? find(S->color[0].s().image(), S->color[0].s().width(), S->color[0].s().height(), 0, true) : nullptr;
        if (g_pend && (!m || g_pend_at != S->color[0].s().image())) { flush_step(); }
        if (m) { if (!g_pend) g_pend_n = 0; g_pend = m; g_pend_at = S->color[0].s().image(); ++g_pend_n; }
        std::string t;
        char b[120];
        for (auto& x : g->p->l.textures) if (x.unit < 16) { const Surf& q = S->ptex[x.unit].s(); snprintf(b, sizeof b, " t%d=%08X %ux%u f%X", x.unit, q.image(), q.width(), q.height(), q.format()); t += b; }
        snprintf(b, sizeof b, "draw -> %08X p%u n%u ps %08X blend %X/%u,%u,%u mask %X z%u%u view %g %g %g %g sci %u %u %u %u", S->color[0].s().image(), prim, count, W(S->ps + 0xA8), S->cc[1], S->blend[0][0], S->blend[0][1], S->blend[0][2], S->mask[0], S->dc[0], S->dc[1], S->view[0], S->view[1], S->view[2], S->view[3], S->sci[0], S->sci[1], S->sci[2], S->sci[3]);
        if (gx2_probe[0] >= 0 && m && m->w == 1280) {      // what this draw did to one pixel
            static uint8_t was[4];
            uint8_t now[4] = {};
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(gx2_probe[0], gx2_probe[1], 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, now);
            if (memcmp(was, now, 4)) {
                memcpy(was, now, 4);
                note("probe %d,%d now %u %u %u %u: %s%s", gx2_probe[0], gx2_probe[1], now[0], now[1], now[2], now[3], b, t.c_str());
                note("probe shader %08X\n%s", W(S->ps + 0xA8), g->p->l.glsl.c_str());
                for (auto& x : g->p->l.textures) if (x.unit < 16 && S->ptex[x.unit].set) if (Image* q = any_image(S->ptex[x.unit].s())) for (uint32_t z = 0; z < (q->target == GL_TEXTURE_CUBE_MAP ? 6u : 1u); ++z) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo2);
                    attach(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, q, 0, z);
                    uint8_t c[16] = {};
                    glReadPixels((int)q->w / 4, (int)q->h / 4, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, c);
                    const Surf& e = S->ptex[x.unit].s();
                    note("probe texture %d side %u: %u %u %u %u, %u %u %u (gpu %d mode %u pitch %u size %X swizzle %X mips %u sel %X) mem %08X", x.unit, z, c[0], c[1], c[2], c[3], c[12], c[13], c[14], q->gpu, e.tile(), e.pitch(), e.w[8], e.swizzle(), e.mips(), S->ptex[x.unit].w[0x84 / 4], W(e.image() + e.w[8] / 6 * z + 64));
                }
                glGetError();
                std::string u;
                for (int k = 0; k < g->p->l.uniforms; ++k) { char q[90]; snprintf(q, sizeof q, " c%d=%g,%g,%g,%g", k, bf(S->preg[4 * k]), bf(S->preg[4 * k + 1]), bf(S->preg[4 * k + 2]), bf(S->preg[4 * k + 3])); u += q; if (k % 6 == 5) { note("probe%s", u.c_str()); u.clear(); } }
                note("probe%s", u.c_str());
            }
        } else note("%s%s", b, t.c_str());
    }
}
void copy_image(Image* a, Image* b) {       // same picture, possibly another size or format
    if (!a || !b) return;
    bool d = is_depth(a->in);
    if (d != is_depth(b->in)) { note("copy between colour and depth"); return; }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo2);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_fbo);
    for (GLenum k = 0; k < 4; ++k) attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, nullptr);
    attach(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, d ? nullptr : a);
    attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, d ? nullptr : b);
    attach_depth(GL_READ_FRAMEBUFFER, d ? a : nullptr);
    attach_depth(GL_DRAW_FRAMEBUFFER, d ? b : nullptr);
    GLenum c0 = GL_COLOR_ATTACHMENT0, none = GL_NONE;
    glDrawBuffers(1, d ? &none : &c0);
    glReadBuffer(d ? GL_NONE : GL_COLOR_ATTACHMENT0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glDepthMask(1);
    glBlitFramebuffer(0, 0, (int)a->w, (int)a->h, 0, 0, (int)b->w, (int)b->h, d ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT, d || (a->w == b->w && a->h == b->h) ? GL_NEAREST : GL_LINEAR);
    if (GLenum e = glGetError()) { static int n = 0; if (++n < 10) note("copy %X %ux%u to %X %ux%u: GL error %X", a->in, a->w, a->h, b->in, b->w, b->h, e); }
}
uint32_t g_scan_tv = 0;
Tex g_tv;
void load_tex(Tex& t, const uint32_t* w, uint32_t n) { memset(t.w, 0, sizeof t.w); memcpy(t.w, w, std::min<size_t>(n, TexWords) * 4); t.set = true;
    // six square images in a stack are a cube, whichever way the game describes them: shaders sample them as one
    if (t.w[0] != 3 && t.w[0] != 2 && t.w[3] == 6 && t.w[1] == t.w[2]) { static int k = 0; if (++k < 4) note("cube %08X described as dim %u", t.w[9], t.w[0]); t.w[0] = 3; }
}
void play(const List& l) {
    for (size_t i = 0; i < l.size();) {
        uint32_t op = l[i] & 255, n = l[i] >> 8;
        const uint32_t* w = &l[i + 1];
        i += 1 + n;
        switch (op) {
        case Call: { std::shared_ptr<List> d; { std::lock_guard<std::mutex> g(g_m); auto f = g_lists.find(w[0]); if (f != g_lists.end()) d = f->second; } if (d) play(*d); else note("no display list at %08X", w[0]); break; }
        case Context: if (w[1]) g_ctx[w[0]] = State(); S = w[0] ? &g_ctx[w[0]] : &g_plain; break;
        case Viewport: for (int k = 0; k < 6; ++k) S->view[k] = bf(w[k]); break;
        case Scissor: memcpy(S->sci, w, 16); break;
        case ColorBuf: if (w[0] < 8) load_tex(S->color[w[0]], w + 1, n - 1); break;
        case DepthBuf: load_tex(S->depth, w + 1, n - 1); break;
        case VS: S->vs = w[0]; break;
        case PS: S->ps = w[0]; break;
        case FS: S->fs = w[0]; break;
        case Attrib: if (w[0] < 16) memcpy(S->attr[w[0]], w + 1, 12); break;
        case VReg: for (uint32_t k = 1; k < n; ++k) if (w[0] + k - 1 < 1024) S->vreg[w[0] + k - 1] = w[k]; break;
        case PReg: for (uint32_t k = 1; k < n; ++k) if (w[0] + k - 1 < 1024) S->preg[w[0] + k - 1] = w[k]; break;
        case PTex: if (w[0] < 18) load_tex(S->ptex[w[0]], w + 1, n - 1); break;
        case VTex: if (w[0] < 18) load_tex(S->vtex[w[0]], w + 1, n - 1); break;
        case PSamp: if (w[0] < 18) memcpy(S->psamp[w[0]], w + 1, 12); break;
        case VSamp: if (w[0] < 18) memcpy(S->vsamp[w[0]], w + 1, 12); break;
        case Blend: if (w[0] < 8) memcpy(S->blend[w[0]], w + 1, 28); break;
        case ColorCtl: memcpy(S->cc, w, 16); break;
        case DepthCtl: memcpy(S->dc, w, 12); break;
        case AlphaTest: memcpy(S->at, w, 12); break;
        case Polygon: memcpy(S->poly, w, 36); break;
        case PolyOffset: memcpy(S->po, w, 20); break;
        case Masks: memcpy(S->mask, w, 32); break;
        case BlendColor: memcpy(S->bc, w, 16); break;
        case LineW: S->line = w[0]; break;
        case ClearC: { if (g_frame < g_first) break; if (g_frame == g_trace) { flush_step(); note("clear %08X %g %g %g %g", w[4 + 9], bf(w[0]), bf(w[1]), bf(w[2]), bf(w[3])); }
            Tex t; load_tex(t, w + 4, n - 4);
            Image* m = target(t.s(), false);
            if (!m) break;
            glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
            for (GLenum k = 0; k < 4; ++k) attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, k ? nullptr : m, t.w[29], t.w[30]);
            attach_depth(GL_FRAMEBUFFER, nullptr);
            GLenum c0 = GL_COLOR_ATTACHMENT0;
            glDrawBuffers(1, &c0);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(1, 1, 1, 1);
            float c[4] = {bf(w[0]), bf(w[1]), bf(w[2]), bf(w[3])};
            glClearBufferfv(GL_COLOR, 0, c);
            break;
        }
        case ClearD: {
            Tex t; load_tex(t, w + 3, n - 3);
            Image* m = target(t.s(), true);
            if (!m) break;
            glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
            for (GLenum k = 0; k < 4; ++k) attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, nullptr);
            attach_depth(GL_FRAMEBUFFER, m);
            glDisable(GL_SCISSOR_TEST);
            glDepthMask(1); glStencilMask(255);
            glClearDepthf(bf(w[0])); glClearStencil((int)w[1]);
            glClear((w[2] & 1 ? GL_DEPTH_BUFFER_BIT : 0u) | (w[2] & 2 ? GL_STENCIL_BUFFER_BIT : 0u));
            break;
        }
        case Draw: draw(w[0], w[1], false, 0, 0, w[2], w[3]); break;
        case DrawI: draw(w[0], w[1], true, w[2], w[3], w[4], w[5]); break;
        case Copy: { if (g_frame < g_first) break; if (g_frame == g_trace) { flush_step(); note("copy %08X %ux%u f%X -> %08X %ux%u f%X", w[9], w[1], w[2], w[5], w[38], w[30], w[31], w[34]); } Tex a, b; load_tex(a, w, 29); load_tex(b, w + 29, 29); Image* s = any_image(a.s()); if (s && !is_depth(s->in)) { Image* d = target(b.s(), false); s = any_image(a.s()); copy_image(s, d); } else if (s) { Image* d = target(b.s(), true); s = any_image(a.s()); copy_image(s, d); } break; }
        case DepthCopy: { if (g_frame < g_first) break; if (g_frame == g_trace) note("depth copy %08X %ux%u f%X -> %08X %ux%u f%X", w[9], w[1], w[2], w[5], w[38], w[30], w[31], w[34]); Tex a, b; load_tex(a, w, 29); load_tex(b, w + 29, 29); target(b.s(), true); Image* s = target(a.s(), true); s = target(a.s(), true); Image* d = target(b.s(), true); s = target(a.s(), true); d = find(b.s().image(), b.s().width(), b.s().height(), 0, true); s = find(a.s().image(), a.s().width(), a.s().height(), 0, true); copy_image(s, d); break; }
        case Scan: if (w[0] == 1) load_tex(g_tv, w + 1, n - 1); break;
        case Swap: flush_step(); ++g_frame; if (gx2_on_frame) { Image* m = g_tv.set ? find(g_tv.s().image(), g_tv.s().width(), g_tv.s().height(), 0, true) : nullptr; if (m) { glBindFramebuffer(GL_FRAMEBUFFER, g_fbo2); attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, m); attach_depth(GL_FRAMEBUFFER, nullptr); glReadBuffer(GL_COLOR_ATTACHMENT0); gx2_on_frame(g_frame, m->w, m->h, g_draws, g_skipped); } } break;
        }
    }
}
}
void (*gx2_on_frame)(uint64_t, uint32_t, uint32_t, uint64_t, uint64_t) = nullptr;
void (*gx2_on_step)(int, const char*, uint32_t, uint32_t, bool) = nullptr;
int gx2_probe[2] = {-1, -1};
void gx2_look(uint64_t first, uint64_t frame) { g_first = first; g_trace = frame; }
void gx2_set_log(void (*f)(const char*)) { g_log = f; }
void gx2_render_thread() {      // the GL context is current here
    note("graphics: %s, %s", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION));
    g_clip = (PFNGLCLIPCONTROLEXTPROC)eglGetProcAddress("glClipControlEXT");
    if (g_clip && strstr((const char*)glGetString(GL_EXTENSIONS), "GL_EXT_clip_control")) g_clip(GL_UPPER_LEFT_EXT, GL_ZERO_TO_ONE_EXT);
    else note("graphics: no GL_EXT_clip_control");
    glGenFramebuffers(1, &g_fbo); glGenFramebuffers(1, &g_fbo2);
    glGenBuffers(2, g_ub); glGenBuffers(1, &g_vb); glGenBuffers(1, &g_ib);
    glGenVertexArrays(1, &g_vao);
    glGenSamplers(36, g_samp);
    glGetError();
    for (;;) {
        List l;
        { std::unique_lock<std::mutex> g(g_m); g_cv.wait(g, [] { return !g_queue.empty(); }); l = std::move(g_queue.front()); g_queue.pop_front(); }
        play(l);
        { std::lock_guard<std::mutex> g(g_m); ++g_done; }
        g_cv.notify_all();
    }
}
#define G(n) extern "C" void wii_gx2__GX2##n(ESP* c)
#define A(i) c->r[3 + (i)]
#define FL(i) fb(c->f[1 + (i)])
G(SetViewport) { put_all(Viewport, FL(0), FL(1), FL(2), FL(3), FL(4), FL(5)); }
G(SetScissor) { put_all(Scissor, A(0), A(1), A(2), A(3)); }
G(SetColorBuffer) { put_mem(ColorBuf, A(1), A(0), TexWords); }
G(SetDepthBuffer) { put_mem(DepthBuf, 0, A(0), TexWords); }
G(SetVertexShader) { put_all(VS, A(0)); }
G(SetPixelShader) { put_all(PS, A(0)); }
G(SetFetchShader) { put_all(FS, A(0)); }
G(SetAttribBuffer) { put_all(Attrib, A(0), A(1), A(2), A(3)); }
static void regs(uint32_t op, uint32_t at, uint32_t n, uint32_t from) { while (n) { uint32_t k = n < 240 ? n : 240; put_mem(op, at, from, k); at += k; from += 4 * k; n -= k; } }
G(SetVertexUniformReg) { regs(VReg, A(0), A(1), A(2)); }
G(SetPixelUniformReg) { regs(PReg, A(0), A(1), A(2)); }
G(SetPixelTexture) { put_mem(PTex, A(1), A(0), TexWords); }
G(SetVertexTexture) { put_mem(VTex, A(1), A(0), TexWords); }
G(SetPixelSampler) { put_mem(PSamp, A(1), A(0), 3); }
G(SetVertexSampler) { put_mem(VSamp, A(1), A(0), 3); }
G(SetBlendControl) { put_all(Blend, A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7)); }
G(SetColorControl) { put_all(ColorCtl, A(0), A(1), A(2), A(3)); }
G(SetDepthOnlyControl) { put_all(DepthCtl, A(0), A(1), A(2)); }
G(SetAlphaTest) { put_all(AlphaTest, A(0), A(1), FL(0)); }
G(SetPolygonControl) { put_all(Polygon, A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), W(c->r[1] + 8)); }
G(SetPolygonOffset) { put_all(PolyOffset, FL(0), FL(1), FL(2), FL(3), FL(4)); }
G(SetTargetChannelMasks) { put_all(Masks, A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7)); }
G(SetBlendConstantColor) { put_all(BlendColor, FL(0), FL(1), FL(2), FL(3)); }
G(SetLineWidth) { put_all(LineW, FL(0)); }
static void clear(uint32_t op, uint32_t* w, size_t k, uint32_t at) { uint32_t v[8 + TexWords]; memcpy(v, w, k * 4); for (uint32_t j = 0; j < TexWords; ++j) v[k + j] = W(at + 4 * j); put(op, v, k + TexWords); }
G(ClearColor) { uint32_t w[] = {FL(0), FL(1), FL(2), FL(3)}; clear(ClearC, w, 4, A(0)); }
G(ClearDepthStencilEx) { uint32_t w[] = {FL(0), A(1) & 255, A(2)}; clear(ClearD, w, 3, A(0)); }
G(SetContextState) { put_all(Context, A(0), 0); }
G(SetupContextStateEx) { put_all(Context, A(0), 1); }
G(DrawEx) { put_all(Draw, A(0), A(1), A(2), A(3)); }
G(DrawIndexedEx) { put_all(DrawI, A(0), A(1), A(2), A(3), A(4), A(5)); }
static void two(uint32_t op, uint32_t a, uint32_t b) { uint32_t w[58]; for (uint32_t k = 0; k < 29; ++k) { w[k] = W(a + 4 * k); w[29 + k] = W(b + 4 * k); } put(op, w, 58); }
G(CopySurface) { two(Copy, A(0), A(3)); }
G(ConvertDepthBufferToTextureSurface) { two(DepthCopy, A(0), A(1)); }
G(CopyColorBufferToScanBuffer) { put_mem(Scan, A(1), A(0), TexWords); }
G(SwapScanBuffers) { put_all(Swap); submit(true); gx2_swaps++; }
G(Flush) { submit(false); }
G(DrawDone) { submit(true); c->r[3] = 1; }
G(BeginDisplayListEx) { t_rec.on = true; t_rec.l.clear(); t_rec.at = A(0); }
G(EndDisplayList) {
    uint32_t n = (uint32_t)(t_rec.l.size() * 4 + 31) & ~31u;
    { std::lock_guard<std::mutex> g(g_m); g_lists[A(0)] = std::make_shared<List>(std::move(t_rec.l)); }
    t_rec.l = List(); t_rec.on = false;
    c->r[3] = n ? (n < 0x100000 ? n : 0x100000) : 32;
}
G(GetDisplayListWriteStatus) { c->r[3] = t_rec.on; }
G(CallDisplayList) { put_all(Call, A(0)); }
G(DirectCallDisplayList) { put_all(Call, A(0)); }
G(GetLastSubmittedTimeStamp) { std::lock_guard<std::mutex> g(g_m); c->r[3] = (uint32_t)(g_sent >> 32); c->r[4] = (uint32_t)g_sent; }
G(GetRetiredTimeStamp) { std::lock_guard<std::mutex> g(g_m); c->r[3] = (uint32_t)(g_done >> 32); c->r[4] = (uint32_t)g_done; }
G(WaitTimeStamp) { uint64_t n = (uint64_t)A(0) << 32 | A(1); std::unique_lock<std::mutex> g(g_m); if (n > g_sent) n = g_sent; g_cv.wait(g, [&] { return g_done >= n; }); c->r[3] = 1; }
// a fetch shader is only read by us: keep the vertex layout itself where the program would go
G(CalcFetchShaderSizeEx) { c->r[3] = 32 * (A(0) ? A(0) : 1); }
G(InitFetchShaderEx) { uint32_t f = A(0), b = A(1), n = A(2), a = A(3); for (uint32_t k = 0; k < 32; k += 4) P(f + k, 0); P(f + 8, 32 * n); P(f + 12, b); P(f + 16, n); for (uint32_t k = 0; k < 8 * n; ++k) P(b + 4 * k, W(a + 4 * k)); }
static void field(uint32_t at, int sh, int n, uint32_t v) { uint32_t m = ((1u << n) - 1) << sh; P(at, (W(at) & ~m) | (v << sh & m)); }
G(InitSampler) { uint32_t s = A(0), w = A(1) & 7, f = A(2) & 1; P(s, w | w << 3 | w << 6 | f << 9 | f << 12); P(s + 4, 0x3FFu << 10); P(s + 8, 0x80000000u); }
G(InitSamplerClamping) { field(A(0), 0, 3, A(1)); field(A(0), 3, 3, A(2)); field(A(0), 6, 3, A(3)); }
G(InitSamplerXYFilter) { field(A(0), 9, 3, A(1)); field(A(0), 12, 3, A(2)); field(A(0), 19, 3, A(3)); }
G(InitSamplerZMFilter) { field(A(0), 15, 2, A(1)); field(A(0), 17, 2, A(2)); }
G(InitSamplerLOD) { auto fx = [](double v) { return (uint32_t)(v < 0 ? 0 : v > 15.98 ? 1023 : v * 64); }; field(A(0) + 4, 0, 10, fx(c->f[1])); field(A(0) + 4, 10, 10, fx(c->f[2])); field(A(0) + 4, 20, 12, (uint32_t)(int)(c->f[3] * 64)); }
G(InitSamplerDepthCompare) { field(A(0), 26, 3, A(1)); }
std::atomic<uint32_t> gx2_swaps{0};
