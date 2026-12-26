// PocketKiln PS3 runtime - the RSX on OpenGL ES 3: what rsx_soft.cpp draws in software, drawn by the phone's GPU.
// Vertex and fragment programs are translated to GLSL ES (same semantics as the software renderer's interpreters),
// render targets are GL textures standing in for their guest memory, textures are decoded from guest memory and
// kept while their bytes don't change, and the flipped buffer is drawn to the host's window.
//
// Coordinates: a surface's GL texture keeps guest memory's row order (row 0 is texture row 0 is GL window y 0), so
// the vertex shader does the RSX viewport transform itself and hands GL window coordinates over as clip space.
// Guest memory stays the CPU's: rendering doesn't write it back. A render target whose memory the CPU changes
// (its bytes no longer match what they were when the GL copy last took them) is reloaded from memory.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"
#include "rsx_internal.h"

#include <GLES3/gl3.h>
#include <dlfcn.h>

#include <algorithm>
#include <cstdarg>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <thread>
#include <unordered_map>

namespace ps3 {

const GlHost* g_gl_host = nullptr;

namespace {
using namespace rsx;

int g_state = 0;   // 0 not tried, 1 running, -1 unavailable (software)
// The usual draws (rsx_gl_draw_kept) send GL only what differs from what it has. Anything else that changes GL's
// bindings or state says so here, and the next such draw sends everything again.
bool g_now_ok = false;
bool g_stencil_ok = false;   // (give_stencil: GL has what it was last told)
// where the time of drawing goes, for the log: real time, so what a driver makes of a call shows
enum { SP_WRITE, SP_ONCE, SP_BATCH, SP_MESH, SP_TEX, SP_DEPTH, SP_DRAW, SP_COUNT };
uint64_t g_spent_ns[SP_COUNT], g_spent_n[SP_COUNT], g_write_other = 0;
struct Spent {
    int k; std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit Spent(int k) : k(k) {}
    ~Spent() { g_spent_ns[k] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); ++g_spent_n[k]; }
};
inline void gl_touched() { g_now_ok = false; g_stencil_ok = false; }
// the wrap and channel order each texture was last given (by GL name)
std::unordered_map<GLuint, uint64_t> g_tex_params;
uint64_t g_surf_gen = 1;   // goes up when a render target is made or replaced
std::thread::id g_gl_thread;
bool g_depth_clamp = false;
uint64_t g_frame = 1;   // counts presents: textures are checked against memory once a frame

#define GLCHECK(what) do { static int n_ = 0; GLenum e_ = glGetError(); if (e_ && n_++ < 10) log("RSX GL: error %04X at %s", e_, what); } while (0)

// ---------------------------------------------------------------- memory hashes
uint64_t mix64(uint64_t h, uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xFF51AFD7ED558CCDull; }
// a hash of [ea, ea+n): every byte of small ranges, an even sample of big ones
uint64_t mem_hash(uint32_t ea, uint32_t n) {
    const uint8_t* p = PPUMEM + ea;
    uint64_t h = n;
    if (n <= 64 * 1024) {
        uint32_t i = 0;
        if (n >= 64) {   // four at a time: each waits for its own last multiplication, not for the others'
            uint64_t a = h, b = h ^ 1, c = h ^ 2, d = h ^ 3;
            for (; i + 32 <= n; i += 32) {
                uint64_t v[4]; memcpy(v, p + i, 32);
                a = mix64(a, v[0]); b = mix64(b, v[1]); c = mix64(c, v[2]); d = mix64(d, v[3]);
            }
            h = mix64(mix64(a, b), mix64(c, d));
        }
        for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = mix64(h, v); }
        for (; i < n; ++i) h = mix64(h, p[i]);
        return h;
    }
    for (uint32_t i = 0; i < 2048; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = mix64(h, v); }
    for (uint32_t i = n - 2048; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = mix64(h, v); }
    uint64_t step = (n - 8) / 4096;
    for (uint64_t i = 0; i < 4096; ++i) { uint64_t v; memcpy(&v, p + i * step, 8); h = mix64(h, v); }
    return h;
}

// A few places all over it: what tells whether something that has long stayed the same still does, between full looks
// (LOOK_ALL_EVERY). What's put in its place instead differs nearly everywhere.
uint64_t mem_hash_quick(uint32_t ea, uint32_t n) {
    const uint8_t* p = PPUMEM + ea;
    if (n < 256) return mem_hash(ea, n);
    uint64_t h = n, step = (n - 8) / 31;
    for (uint64_t i = 0; i < 32; ++i) { uint64_t v; memcpy(&v, p + i * step, 8); h = mix64(h, v); }
    return h;
}
// Something that was the same at this many full looks one after the other is looked at in full only every so many frames
// (not all of them in the same one), and a few places of it in the others.
const uint32_t LOOKS_SAME = 8, LOOK_ALL_EVERY = 8;

uint16_t to_half(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int e = (int)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFF;
    if (((x >> 23) & 0xFF) == 0xFF) return (uint16_t)(sign | 0x7C00 | (m ? 0x200 : 0));
    if (e >= 31) return (uint16_t)(sign | 0x7BFF);
    if (e <= 0) { if (e < -10) return (uint16_t)sign; m |= 0x800000; return (uint16_t)(sign | (m >> (14 - e))); }
    return (uint16_t)(sign | e << 10 | m >> 13);
}

// ---------------------------------------------------------------- render targets
bool abgr_fmt(uint32_t fmt) { return fmt == 14 || fmt == 15 || fmt == 16; }

struct GlSurface {
    uint32_t ea = 0, pitch = 0, fmt = 0, w = 0, h = 0;
    GLuint tex = 0;
    uint64_t hash = 0;          // guest memory's bytes when the GL copy last took them
    uint64_t checked = 0;       // frame of the last look at memory
};
struct GlDepth {
    uint32_t ea = 0, pitch = 0, w = 0, h = 0;
    GLuint tex = 0;
    GLuint packed = 0;          // its words (depth << 8 | stencil) as an A8R8G8B8 picture (pack_depth), for programs that read it
    bool dirty = true;          // drawn into since packed was made
};
std::map<uint32_t, GlSurface> g_surfs;
std::map<uint32_t, GlDepth> g_depths;
std::map<std::vector<GLuint>, GLuint> g_fbos;

// guest rows (X8R8G8B8 or A8B8G8R8, big-endian) as RGBA bytes
void surface_pixels(uint32_t ea, uint32_t pitch, uint32_t fmt, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    out.resize((size_t)w * h * 4);
    bool abgr = abgr_fmt(fmt);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = PPUMEM + ea + y * pitch;
        uint8_t* d = &out[(size_t)y * w * 4];
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
            if (abgr) { d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0]; }
            else { d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0]; }
        }
    }
}

void load_surface(GlSurface& g) {   // memory into the GL copy
    gl_touched();
    std::vector<uint8_t> px;
    surface_pixels(g.ea, g.pitch, g.fmt, g.w, g.h, px);
    glBindTexture(GL_TEXTURE_2D, g.tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.w, g.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    g.hash = mem_hash(g.ea, g.pitch * g.h);
    g.checked = g_frame;
}

// the CPU wrote the target's memory since the GL copy took it: memory wins
void check_surface(GlSurface& g) {
    if (g.checked == g_frame) return;
    g.checked = g_frame;
    if (mem_hash(g.ea, g.pitch * g.h) != g.hash) load_surface(g);
}

GLuint new_tex(GLenum ifmt, GLenum fmt, GLenum type, uint32_t w, uint32_t h, const void* data) {
    GLuint t;
    gl_touched();
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

void drop_fbos_with(GLuint tex) {
    for (auto it = g_fbos.begin(); it != g_fbos.end();) {
        if (std::find(it->first.begin(), it->first.end(), tex) != it->first.end()) { glDeleteFramebuffers(1, &it->second); it = g_fbos.erase(it); }
        else ++it;
    }
}

GLuint blit_fbo[2];
GlSurface& get_surface(uint32_t ea, uint32_t pitch, uint32_t fmt, uint32_t w, uint32_t h) {
    auto it = g_surfs.find(ea);
    if (it != g_surfs.end()) {
        GlSurface& g = it->second;
        if (g.pitch == pitch && abgr_fmt(g.fmt) == abgr_fmt(fmt) && g.w >= w && g.h >= h) { check_surface(g); return g; }
        // bigger, or laid out differently: a new one, keeping what's drawn where the old one was
        GlSurface n;
        n.ea = ea; n.pitch = pitch; n.fmt = fmt; n.w = std::max(w, g.pitch == pitch ? g.w : 0); n.h = std::max(h, g.pitch == pitch ? g.h : 0);
        n.tex = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, n.w, n.h, nullptr);
        load_surface(n);
        if (g.pitch == pitch) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, blit_fbo[0]);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.tex, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, blit_fbo[1]);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, n.tex, 0);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(0, 0, g.w, g.h, 0, 0, g.w, g.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        drop_fbos_with(g.tex);
        g_tex_params.erase(g.tex);
        glDeleteTextures(1, &g.tex);
        g = n;
        ++g_surf_gen;
        return g;
    }
    ++g_surf_gen;
    GlSurface& g = g_surfs[ea];
    g.ea = ea; g.pitch = pitch; g.fmt = fmt; g.w = w; g.h = h;
    g.tex = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h, nullptr);
    load_surface(g);
    return g;
}

GlDepth& get_depth(uint32_t ea, uint32_t pitch, uint32_t w, uint32_t h) {
    auto it = g_depths.find(ea);
    if (it != g_depths.end() && it->second.w >= w && it->second.h >= h && it->second.pitch == pitch) return it->second;
    if (it != g_depths.end()) {
        drop_fbos_with(it->second.tex); g_tex_params.erase(it->second.tex); glDeleteTextures(1, &it->second.tex);
        if (it->second.packed) { g_tex_params.erase(it->second.packed); glDeleteTextures(1, &it->second.packed); it->second.packed = 0; }
        it->second.dirty = true;
    }
    ++g_surf_gen;
    GlDepth& d = g_depths[ea];
    d.ea = ea; d.pitch = pitch; d.w = std::max(w, d.w); d.h = std::max(h, d.h);
    // memory's words are (depth << 8 | stencil), big-endian: swapped, that's GL's UNSIGNED_INT_24_8
    std::vector<uint32_t> px((size_t)d.w * d.h);
    for (uint32_t y = 0; y < d.h; ++y)
        for (uint32_t x = 0; x < d.w; ++x) px[(size_t)y * d.w + x] = pitch ? r32(ea + y * pitch + x * 4) : 0xFFFFFF00u;
    d.tex = new_tex(GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, d.w, d.h, px.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return d;
}

// the draw or clear being done writes the depth buffer at ea
void depth_written(uint32_t ea) {
    static uint64_t gen = ~0ull; static uint32_t last = 0; static GlDepth* d = nullptr;
    if (gen != g_surf_gen || last != ea || !d) {
        auto it = g_depths.find(ea);
        d = it == g_depths.end() ? nullptr : &it->second;
        gen = g_surf_gen; last = ea;
    }
    if (d) d->dirty = true;
}
GLuint compile(GLenum type, const std::string& src);
// Games read the depth buffer as a picture: its words are A R G = the depth's 24 bits, B = the stencil (lighting works
// out where each pixel is from it, and the stencil holds what material it is). Two passes write that from the GL depth
// texture, which a draw couldn't read itself while it's also being tested against.
void pack_depth(GlDepth& d) {
    if (!d.dirty && d.packed) return;
    Spent spent(SP_DEPTH);
    d.dirty = false;
    gl_touched();
    static GLuint prog[2] = {0, 0}, fbo = 0, vao = 0;
    if (!fbo) {
        glGenFramebuffers(1, &fbo);
        glGenVertexArrays(1, &vao);
        const char* vs = "#version 300 es\nvoid main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1); gl_Position = vec4(p * 4.0 - 1.0, 0.0, 1.0); }\n";
        const char* fs[2] = {
            "#version 300 es\nprecision highp float; precision highp int;\nuniform highp sampler2D t;\nout vec4 o;\n"
            "void main() { uint z = uint(round(texelFetch(t, ivec2(gl_FragCoord.xy), 0).r * 16777215.0));\n"
            "o = vec4(float((z >> 8) & 255u), float(z & 255u), 0.0, float(z >> 16)) / 255.0; }\n",
            "#version 300 es\nprecision highp float; precision highp int;\nuniform highp usampler2D t;\nout vec4 o;\n"
            "void main() { o = vec4(float(texelFetch(t, ivec2(gl_FragCoord.xy), 0).r) / 255.0); }\n"};
        for (int k = 0; k < 2; ++k) {
            GLuint a = compile(GL_VERTEX_SHADER, vs), b = compile(GL_FRAGMENT_SHADER, fs[k]);
            prog[k] = glCreateProgram();
            glAttachShader(prog[k], a); glAttachShader(prog[k], b);
            glLinkProgram(prog[k]);
            glDeleteShader(a); glDeleteShader(b);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    if (!d.packed) {
        d.packed = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, d.w, d.h, nullptr);
        glBindTexture(GL_TEXTURE_2D, d.packed);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ++g_surf_gen;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d.packed, 0);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    glDisable(GL_RASTERIZER_DISCARD); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, d.w, d.h);
    glBindVertexArray(vao);
    glBindTexture(GL_TEXTURE_2D, d.tex);
    g_tex_params.erase(d.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    constexpr GLenum DS_MODE = 0x90EA, STENCIL_IX = 0x1901;   // (ES 3.1's names)
    glUseProgram(prog[0]);
    glColorMask(GL_TRUE, GL_TRUE, GL_FALSE, GL_TRUE);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    static const bool es31 = [] { GLint a = 0, b = 0; glGetIntegerv(GL_MAJOR_VERSION, &a); glGetIntegerv(GL_MINOR_VERSION, &b); return a > 3 || (a == 3 && b >= 1); }();
    if (es31) {
        glTexParameteri(GL_TEXTURE_2D, DS_MODE, STENCIL_IX);
        glUseProgram(prog[1]);
        glColorMask(GL_FALSE, GL_FALSE, GL_TRUE, GL_FALSE);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glTexParameteri(GL_TEXTURE_2D, DS_MODE, GL_DEPTH_COMPONENT);
    }
    GLCHECK("depth read back");
}

GLuint fbo_for(const std::vector<GLuint>& colors, GLuint depth) {
    std::vector<GLuint> key = colors;
    key.push_back(depth);
    auto it = g_fbos.find(key);
    if (it != g_fbos.end()) return it->second;
    GLuint f;
    gl_touched();
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    for (size_t k = 0; k < colors.size(); ++k) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, GL_TEXTURE_2D, colors[k], 0);
    if (depth) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { static int n = 0; if (n++ < 10) log("RSX GL: framebuffer incomplete (%04X)", st); }
    g_fbos[key] = f;
    return f;
}

// binds the draw's render targets; W, H: the area to draw in. false: nothing to draw into
struct Targets { GLuint fbo = 0; GLenum bufs[4] = {GL_NONE, GL_NONE, GL_NONE, GL_NONE}; int nbufs = 1, ncolor = 0; uint32_t W = 0, H = 0; };
bool find_targets(const Surface& s, bool want_depth, Targets& t) {
    uint32_t W = t.W = s.x + s.w, H = t.H = s.y + s.h;
    std::vector<GLuint> colors;
    bool color_on = (R(0x220) & 0xF) != 0;
    for (int k = 0; color_on && k < s.ntargets; ++k) {
        if (!s.target_pitch[k]) { colors.push_back(0); continue; }
        colors.push_back(get_surface(s.target_ea[k], s.target_pitch[k], s.fmt, W, H).tex);
    }
    while (!colors.empty() && !colors.back()) colors.pop_back();
    GLuint depth = 0;
    if (want_depth && s.zpitch) depth = get_depth(s.depth_ea, s.zpitch, W, H).tex;
    if (colors.empty() && !depth) return false;
    t.fbo = fbo_for(colors, depth);
    for (size_t k = 0; k < colors.size(); ++k) t.bufs[k] = colors[k] ? GL_COLOR_ATTACHMENT0 + (GLenum)k : GL_NONE;
    t.nbufs = colors.empty() ? 1 : (int)colors.size();
    t.ncolor = (int)colors.size();
    return true;
}
bool bind_targets(const Surface& s, bool want_depth, uint32_t& W, uint32_t& H, int& ncolor) {
    gl_touched();
    W = s.x + s.w; H = s.y + s.h;
    std::vector<GLuint> colors;
    bool color_on = (R(0x220) & 0xF) != 0;
    for (int k = 0; color_on && k < s.ntargets; ++k) {
        if (!s.target_pitch[k]) { colors.push_back(0); continue; }
        colors.push_back(get_surface(s.target_ea[k], s.target_pitch[k], s.fmt, W, H).tex);
    }
    while (!colors.empty() && !colors.back()) colors.pop_back();
    GLuint depth = 0;
    if (want_depth && s.zpitch) depth = get_depth(s.depth_ea, s.zpitch, W, H).tex;
    if (colors.empty() && !depth) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(colors, depth));
    GLenum bufs[4];
    for (size_t k = 0; k < colors.size(); ++k) bufs[k] = colors[k] ? GL_COLOR_ATTACHMENT0 + (GLenum)k : GL_NONE;
    glDrawBuffers((GLsizei)colors.size(), bufs);
    if (colors.empty()) { GLenum none = GL_NONE; glDrawBuffers(1, &none); }
    ncolor = (int)colors.size();
    glViewport(0, 0, W, H);
    return true;
}

// ---------------------------------------------------------------- textures from memory
struct GlTex { GLuint tex = 0; GLenum target = GL_TEXTURE_2D; uint64_t hash = 0, quick = 0, checked = 0; uint32_t same = 0; uint32_t w = 0, h = 0, levels = 1; uint32_t bytes = 0; };   // (bytes: what it takes in GL)
struct TexKey {
    uint32_t ea, w, h, fmt, pitch, remap, mips;
    bool operator==(const TexKey& o) const { return ea == o.ea && mips == o.mips && w == o.w && h == o.h && fmt == o.fmt && pitch == o.pitch && remap == o.remap; }
};
struct TexKeyHash {
    size_t operator()(const TexKey& k) const { return (size_t)mix64(mix64(mix64((uint64_t)k.ea << 32 | k.w, (uint64_t)k.h << 32 | k.fmt), k.pitch), k.remap); }
};
std::unordered_map<TexKey, GlTex, TexKeyHash> g_texs;
uint64_t g_tex_bytes = 0;   // all of g_texs

uint32_t level_bytes(const Tex& t) {
    uint32_t f = t.fmt & ~0x60u;
    if (f == 0x86 || f == 0x87 || f == 0x88) return ((t.w + 3) / 4) * ((t.h + 3) / 4) * (f == 0x86 ? 8 : 16);
    uint32_t bpp = 4;
    switch (f) {
    case 0x81: bpp = 1; break;
    case 0x82: case 0x83: case 0x84: case 0x8B: case 0x9D: case 0x94: case 0x97: bpp = 2; break;
    case 0x9A: bpp = 8; break;
    case 0x9B: bpp = 16; break;
    }
    if (t.linear) return t.pitch * (t.h - 1) + t.w * bpp;
    uint32_t w2 = 1, h2 = 1;
    while (w2 < t.w) w2 <<= 1;
    while (h2 < t.h) h2 <<= 1;
    return w2 * h2 * bpp;
}

// level [n] of a texture as a texture of its own (each lies right after the one before; a linear one's keep its pitch)
Tex tex_level(const Tex& t, uint32_t n) {
    Tex l = t;
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t f = l.fmt & ~0x60u;
        bool blocks = f == 0x86 || f == 0x87 || f == 0x88;
        l.ea += t.linear && !blocks ? l.pitch * l.h : level_bytes(l);
        l.w = std::max(1u, l.w / 2); l.h = std::max(1u, l.h / 2);
    }
    return l;
}
// how many levels to take: what the game says there are, down to 1x1
uint32_t tex_levels(const Tex& t) {
    if (t.unnorm) return 1;
    uint32_t most = 1;
    while ((std::max(t.w, t.h) >> most) != 0) ++most;
    return std::min(t.mips, most);
}
uint32_t tex_bytes(const Tex& t) {   // all its levels
    Tex l = tex_level(t, tex_levels(t) - 1);
    return l.ea + level_bytes(l) - t.ea;
}
// a cube map's sides lie one after another, each with all its levels, each starting on 128 bytes
uint32_t side_bytes(const Tex& t) { return (tex_bytes(t) + 127) & ~127u; }
uint32_t all_bytes(const Tex& t) { return t.cube ? side_bytes(t) * 5 + tex_bytes(t) : tex_bytes(t); }

GLuint g_black = 0, g_black_cube = 0;   // what a unit with no texture gives: (0, 0, 0, 1)

// DXT1/3/5 blocks as RGBA (whole blocks at a time: a city's worth of textures goes through here)
void dxt_pixels(const Tex& t, uint32_t f, uint8_t* out) {
    uint32_t bw = (t.w + 3) / 4, bh = (t.h + 3) / 4;
    const uint8_t* s = PPUMEM + t.ea;
    for (uint32_t by = 0; by < bh; ++by)
        for (uint32_t bx = 0; bx < bw; ++bx) {
            uint8_t al[16];
            if (f == 0x86) memset(al, 255, 16);
            else if (f == 0x87) { for (int k = 0; k < 16; ++k) al[k] = (uint8_t)(((k & 1) ? s[k / 2] >> 4 : s[k / 2] & 15) * 17); s += 8; }
            else {
                int a0 = s[0], a1 = s[1], a[8] = {a0, a1};
                if (a0 > a1) for (int k = 1; k < 7; ++k) a[k + 1] = ((7 - k) * a0 + k * a1) / 7;
                else { for (int k = 1; k < 5; ++k) a[k + 1] = ((5 - k) * a0 + k * a1) / 5; a[6] = 0; a[7] = 255; }
                uint64_t bits = 0;
                for (int k = 0; k < 6; ++k) bits |= (uint64_t)s[2 + k] << (8 * k);
                for (int k = 0; k < 16; ++k) al[k] = (uint8_t)a[(bits >> (3 * k)) & 7];
                s += 8;
            }
            uint32_t c0 = s[0] | s[1] << 8, c1 = s[2] | s[3] << 8, bits = s[4] | s[5] << 8 | s[6] << 16 | (uint32_t)s[7] << 24;
            s += 8;
            int c[4][4];
            auto ex = [](uint32_t v, int* o) { o[0] = (int)(v >> 11) * 255 / 31; o[1] = (int)((v >> 5) & 63) * 255 / 63; o[2] = (int)(v & 31) * 255 / 31; o[3] = 255; };
            ex(c0, c[0]); ex(c1, c[1]);
            for (int k = 0; k < 3; ++k) {
                if (c0 > c1 || f != 0x86) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3; }
                else { c[2][k] = (c[0][k] + c[1][k]) / 2; c[3][k] = 0; }
            }
            c[2][3] = 255; c[3][3] = c0 > c1 || f != 0x86 ? 255 : 0;
            for (uint32_t y = 0; y < 4 && by * 4 + y < t.h; ++y)
                for (uint32_t x = 0; x < 4 && bx * 4 + x < t.w; ++x) {
                    uint32_t k = y * 4 + x;
                    const int* q = c[(bits >> (2 * k)) & 3];
                    uint8_t* d = out + ((size_t)(by * 4 + y) * t.w + bx * 4 + x) * 4;
                    d[0] = (uint8_t)q[0]; d[1] = (uint8_t)q[1]; d[2] = (uint8_t)q[2]; d[3] = f == 0x86 ? (uint8_t)q[3] : al[k];
                }
        }
}
// one level's pixels, as RGBA bytes
void level_pixels(const Tex& t, std::vector<uint8_t>& px) {
    uint32_t f = t.fmt & ~0x60u;
    bool identity = !(t.remap & 0xFFFF) || (t.remap & 0xFFFF) == 0xAAE4;
    px.resize((size_t)t.w * t.h * 4);
    if (identity && (f == 0x86 || f == 0x87 || f == 0x88)) dxt_pixels(t, f, px.data());
    else if (t.linear && identity && (f == 0x85 || f == 0x9E || f == 0x81)) {   // the common ones, quickly
        for (uint32_t y = 0; y < t.h; ++y) {
            const uint8_t* s = PPUMEM + t.ea + y * t.pitch;
            uint8_t* d = &px[(size_t)y * t.w * 4];
            if (f == 0x81) for (uint32_t x = 0; x < t.w; ++x, d += 4) { d[0] = d[1] = d[2] = s[x]; d[3] = 255; }
            else for (uint32_t x = 0; x < t.w; ++x, s += 4, d += 4) { d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = f == 0x9E ? 255 : s[0]; }
        }
    } else {
        for (uint32_t y = 0; y < t.h; ++y)
            for (uint32_t x = 0; x < t.w; ++x) {
                V4 c = texel(t, (int)x, (int)y);
                uint8_t* d = &px[((size_t)y * t.w + x) * 4];
                for (int k = 0; k < 4; ++k) d[k] = (uint8_t)(std::min(std::max(c[k], 0.f), 1.f) * 255.f + 0.5f);
            }
    }
}
void upload_tex(const Tex& t, GlTex& g) {
    Spent spent(SP_TEX);
    uint32_t f = t.fmt & ~0x60u;
    bool flt = f == 0x9A || f == 0x9B || f == 0x9C;
    uint32_t n = tex_levels(t);
    gl_touched();
    bool make = !g.tex || g.w != t.w || g.h != t.h || g.levels != n;
    const GLenum target = t.cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    if (make) {
        if (g.tex) { g_tex_params.erase(g.tex); glDeleteTextures(1, &g.tex); }
        glGenTextures(1, &g.tex);
        g.target = target; g.w = t.w; g.h = t.h; g.levels = n;
        g_tex_bytes -= g.bytes; g.bytes = 0;
        for (uint32_t k = 0; k < n; ++k) g.bytes += std::max(t.w >> k, 1u) * std::max(t.h >> k, 1u) * (flt ? 8 : 4) * (t.cube ? 6 : 1);
        g_tex_bytes += g.bytes;
    }
    glBindTexture(target, g.tex);
    if (make) {
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, n > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, (GLint)n - 1);
    }
    for (uint32_t side = 0; side < (t.cube ? 6u : 1u); ++side) {
        const GLenum image = t.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + side : GL_TEXTURE_2D;
        Tex whole = t;
        if (side) whole.ea += side * side_bytes(t);
        for (uint32_t k = 0; k < n; ++k) {
            Tex l = tex_level(whole, k);
            if (flt) {
                std::vector<uint16_t> px((size_t)l.w * l.h * 4);
                for (uint32_t y = 0; y < l.h; ++y)
                    for (uint32_t x = 0; x < l.w; ++x) {
                        V4 c = texel(l, (int)x, (int)y);
                        for (int i = 0; i < 4; ++i) px[((size_t)y * l.w + x) * 4 + i] = to_half(c[i]);
                    }
                if (make) glTexImage2D(image, (GLint)k, GL_RGBA16F, l.w, l.h, 0, GL_RGBA, GL_HALF_FLOAT, px.data());
                else glTexSubImage2D(image, (GLint)k, 0, 0, l.w, l.h, GL_RGBA, GL_HALF_FLOAT, px.data());
            } else {
                static std::vector<uint8_t> px;
                level_pixels(l, px);
                if (make) glTexImage2D(image, (GLint)k, GL_RGBA8, l.w, l.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                else glTexSubImage2D(image, (GLint)k, 0, 0, l.w, l.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            }
        }
    }
}

GLenum wrap_mode(uint32_t m) { return m == 1 ? GL_REPEAT : m == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }

// Now and then: the textures not drawn with for 600 frames go. A game streams its world's through the same memory, and each
// place, size and kind there was a texture of its own for good here: inFAMOUS's only ever grew in number.
void forget_old_textures() {
    if (g_frame % 64) return;
    bool any = false;
    for (auto it = g_texs.begin(); it != g_texs.end();) {
        GlTex& g = it->second;
        if (g.checked + 600 >= g_frame) { ++it; continue; }
        if (g.tex) { g_tex_params.erase(g.tex); glDeleteTextures(1, &g.tex); any = true; }
        g_tex_bytes -= g.bytes;
        it = g_texs.erase(it);
    }
    if (any) gl_touched();
}

// unit u's texture: its GL name, the wrap and channel order it needs (as g_tex_params keeps them) and what the
// a texture that is only a corner of its GL picture (games put small targets in a big one's memory): clamping has to stop
// at the corner's own edge, not the picture's, or blurs take in what lies beside it
void part_of(const Tex& t, uint32_t w, uint32_t h, float scale[4]) {
    if (t.w < w && wrap_mode(t.wrap_s) == GL_CLAMP_TO_EDGE) scale[2] = (t.w - 0.5f) / w;
    if (t.h < h && wrap_mode(t.wrap_t) == GL_CLAMP_TO_EDGE) scale[3] = (t.h - 0.5f) / h;
}
bool shadow_fmt(uint32_t f) { f &= ~0x60u; return f == 0x90 || f == 0x91; }   // DEPTH24_D8 and its float twin
// the units among [units] whose texture is a shadow map drawn here
uint32_t shadow_units(uint32_t units) {
    uint32_t m = 0;
    for (; units; units &= units - 1) {
        int u = __builtin_ctz(units);
        if (!shadow_fmt((R(0x1A00 + 0x20 * u + 4) >> 8) & 0xFF)) continue;
        Tex t = tex_state(u);
        if (t.linear && g_depths.count(t.ea)) m |= 1u << u;
    }
    return m;
}
// the units among [units] whose texture is a cube map (the program looks those up another way)
bool cube_unit(int u) { return (R(0x1A00 + 0x20 * u + 4) & 4) != 0; }
uint32_t cube_units(uint32_t units) {
    uint32_t m = 0;
    for (; units; units &= units - 1) { int u = __builtin_ctz(units); if (cube_unit(u)) m |= 1u << u; }
    return m;
}
void pack_depth_units(uint32_t units) {
    for (; units; units &= units - 1) {
        Tex t = tex_state(__builtin_ctz(units));
        if (!t.linear || (t.fmt & ~0x60u) != 0x85) continue;
        auto it = g_depths.find(t.ea);
        if (it != g_depths.end() && !g_surfs.count(t.ea)) pack_depth(it->second);
    }
}
// program multiplies coordinates by. The texture is brought up to date with memory (once a frame).
GLuint find_texture(int u, float scale[4], uint64_t& params) {
    Tex t = tex_state(u);
    scale[0] = scale[1] = 1; scale[2] = scale[3] = 1e9f;   // (what coordinates are multiplied by, then the most they may be)
    params = 0;
    if (!t.ea) return t.cube ? g_black_cube : g_black;
    GLint sw[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    GLuint tex;
    uint64_t lod = 0;
    auto sit = t.cube ? g_surfs.end() : g_surfs.find(t.ea);
    auto dit = t.linear && !t.cube ? g_depths.find(t.ea) : g_depths.end();
    if (dit != g_depths.end() && shadow_fmt(t.fmt)) {   // a shadow map: compared with the coordinate's third number
        GlDepth& d = dit->second;
        scale[0] = t.unnorm ? 1.f / d.w : (float)t.w / d.w;
        scale[1] = t.unnorm ? 1.f / d.h : (float)t.h / d.h;
        part_of(t, d.w, d.h, scale);
        // (the RSX asks "memory's value ? the coordinate", GL the other way round: less is greater, and so on)
        static const uint8_t turned[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        uint32_t zf = turned[(R(0x1A00 + 0x20 * u + 8) >> 28) & 7];
        params = 3 | 4 << 4 | 5 << 8 | 6 << 12 | (uint64_t)(t.wrap_s & 15) << 16 | (uint64_t)(t.wrap_t & 15) << 20 | 1ull << 24 | (uint64_t)(zf + 1) << 28;
        return d.tex;
    }
    if (sit == g_surfs.end() && dit != g_depths.end() && (t.fmt & ~0x60u) == 0x85) {   // a depth buffer read as a picture
        GlDepth& d = dit->second;
        tex = d.packed;         // (pack_depth_units made it, before the draw's own state was set)
        GLint src[4] = {GL_ALPHA, GL_RED, GL_GREEN, GL_BLUE};
        GLint o[4];
        uint32_t rm = (t.remap & 0xFFFF) ? t.remap & 0xFFFF : 0xAAE4;
        for (int k = 0; k < 4; ++k) {
            uint32_t sel = (rm >> (2 * k)) & 3, op = (rm >> (8 + 2 * k)) & 3;
            o[k] = op == 0 ? GL_ZERO : op == 1 ? GL_ONE : src[sel];
        }
        sw[0] = o[1]; sw[1] = o[2]; sw[2] = o[3]; sw[3] = o[0];
        scale[0] = t.unnorm ? 1.f / d.w : (float)t.w / d.w;
        scale[1] = t.unnorm ? 1.f / d.h : (float)t.h / d.h;
        part_of(t, d.w, d.h, scale);
    } else if (sit != g_surfs.end() && t.linear) {   // a render target: its GL copy
        GlSurface& g = sit->second;
        check_surface(g);
        tex = g.tex;
        // what each of A R G B in memory is in the GL copy (an A8B8G8R8 target read as A8R8G8B8 has red and blue swapped)
        GLint src[4] = {GL_ALPHA, GL_RED, GL_GREEN, GL_BLUE};
        if (abgr_fmt(g.fmt)) std::swap(src[1], src[3]);
        uint32_t f = t.fmt & ~0x60u;
        if (f == 0x9E) src[0] = GL_ONE;
        GLint o[4];
        uint32_t rm = (t.remap & 0xFFFF) ? t.remap & 0xFFFF : 0xAAE4;
        for (int k = 0; k < 4; ++k) {   // A R G B outputs
            uint32_t sel = (rm >> (2 * k)) & 3, op = (rm >> (8 + 2 * k)) & 3;
            o[k] = op == 0 ? GL_ZERO : op == 1 ? GL_ONE : src[sel];
        }
        sw[0] = o[1]; sw[1] = o[2]; sw[2] = o[3]; sw[3] = o[0];
        scale[0] = t.unnorm ? 1.f / g.w : (float)t.w / g.w;
        scale[1] = t.unnorm ? 1.f / g.h : (float)t.h / g.h;
        part_of(t, g.w, g.h, scale);
    } else {
        GlTex& g = g_texs[TexKey{t.ea, t.w, t.h, t.fmt | (uint32_t)t.cube << 8, t.pitch, t.remap, t.mips}];
        if (g.checked != g_frame) {
            uint32_t n = all_bytes(t);
            if (g.same < LOOKS_SAME || (g_frame + (t.ea >> 7)) % LOOK_ALL_EVERY == 0 || mem_hash_quick(t.ea, n) != g.quick) {
                uint64_t h = mem_hash(t.ea, n);
                if (!g.tex || h != g.hash) { upload_tex(t, g); g.hash = h; g.same = 0; }
                else ++g.same;
                g.quick = mem_hash_quick(t.ea, n);
            }
            g.checked = g_frame;
        }
        tex = g.tex;
        if (t.unnorm) { scale[0] = 1.f / t.w; scale[1] = 1.f / t.h; }
        if (g.levels > 1) {   // which levels the game lets it use (it streams the big ones in), and how slanted surfaces are read
            uint32_t c0 = R(0x1A00 + 0x20 * u + 0xC);
            lod = 1ull | (uint64_t)((c0 >> 27) & 15) << 1 | (uint64_t)std::min((c0 >> 15) & 15, 15u) << 5 | (uint64_t)((c0 >> 4) & 7) << 9;
        }
    }
    // (GL's names for these are 16-bit numbers; 0 and 1 are ZERO and ONE)
    auto code = [](GLint v) -> uint64_t { return v == GL_ZERO ? 1 : v == GL_ONE ? 2 : v == GL_RED ? 3 : v == GL_GREEN ? 4 : v == GL_BLUE ? 5 : 6; };
    params = code(sw[0]) | code(sw[1]) << 4 | code(sw[2]) << 8 | code(sw[3]) << 12 | (uint64_t)(t.wrap_s & 15) << 16 | (uint64_t)(t.wrap_t & 15) << 20 | 1ull << 24 | lod << 32;
    return tex;
}

// the bound texture given the wrap and channel order of [params], if it has others
void give_tex_params(GLenum target, GLuint tex, uint64_t params) {
    if (!params) return;
    uint64_t& have = g_tex_params[tex];
    if (have == params) return;
    have = params;
    static const GLint name[7] = {0, GL_ZERO, GL_ONE, GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, name[params & 15]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, name[(params >> 4) & 15]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, name[(params >> 8) & 15]);
    glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, name[(params >> 12) & 15]);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, wrap_mode((params >> 16) & 15));
    glTexParameteri(target, GL_TEXTURE_WRAP_T, wrap_mode((params >> 20) & 15));
    if (uint64_t lod = params >> 32) {
        glTexParameterf(target, GL_TEXTURE_MIN_LOD, (float)((lod >> 1) & 15));
        glTexParameterf(target, GL_TEXTURE_MAX_LOD, (float)((lod >> 5) & 15));
        static const float most = [] {
            const char* e = (const char*)glGetString(GL_EXTENSIONS);
            GLfloat v = 1;
            if (e && strstr(e, "GL_EXT_texture_filter_anisotropic")) glGetFloatv(0x84FF, &v);
            return std::min(v, 4.f);   // (more costs a phone more than it shows)
        }();
        static const float taps[8] = {1, 2, 4, 6, 8, 10, 12, 16};
        if (most > 1) glTexParameterf(target, 0x84FE, std::min(taps[(lod >> 9) & 7], most));
    }
    if ((params >> 28) & 15) {
        glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_NEVER + (GLint)((params >> 28) & 15) - 1);
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
}
// binds unit u's texture; scale: what the program multiplies coordinates by
void bind_texture(int u, float scale[4]) {
    uint64_t params;
    gl_touched();
    glActiveTexture(GL_TEXTURE0 + u);   // (first: a texture being made is bound where it's made, over what was there)
    GLuint tex = find_texture(u, scale, params);
    const GLenum target = cube_unit(u) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    glBindTexture(target, tex);
    give_tex_params(target, tex, params);
}

// ---------------------------------------------------------------- programs to GLSL
std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}
const char* XYZW = "xyzw";

// consts: the transform constants the program reads, when it reads few and none by a computed number: they are then
// plain uniforms (vcu), sent when they differ, in place of the whole block of 468 kept up to date in a buffer
struct VpInfo {
    std::string glsl; uint32_t inputs = 0; std::vector<uint16_t> consts;
    int moves = -1;   // the first of the four constants it takes the position through as a matrix, when that's all it does
};

VpInfo translate_vp(uint32_t start) {
    VpInfo info;
    std::string body;
    uint64_t tmps = 0;
    bool used[468] = {}, computed = false;
    auto src = [&](uint32_t s, uint32_t d1, uint32_t d3, bool absb) {
        uint32_t type = s & 3;
        std::string v;
        switch (type) {
        case 1: { uint32_t i = (s >> 2) & 63; tmps |= 1ull << i; v = fmt("r%u", i); break; }
        case 2: { uint32_t i = (d1 >> 8) & 15; info.inputs |= 1u << i; v = fmt("i%u", i); break; }
        case 3: {
            uint32_t ci = (d1 >> 12) & 1023;
            if (d3 & 2) { computed = true; v = fmt("cst(%u + a0)", ci); }
            else if (ci < 468) { used[ci] = true; v = fmt("c%u", ci); }
            else v = "vec4(0.0)";
            break;
        }
        default: v = "vec4(0.0)";
        }
        std::string sw;
        sw += XYZW[(s >> 14) & 3]; sw += XYZW[(s >> 12) & 3]; sw += XYZW[(s >> 10) & 3]; sw += XYZW[(s >> 8) & 3];
        if (sw != "xyzw") v = "(" + v + ")." + sw;
        if (absb) v = "abs(" + v + ")";
        if (s & (1 << 16)) v = "-(" + v + ")";
        return v;
    };
    uint32_t pc = start;
    for (int steps = 0; steps < 512 && pc < 512; ++steps, ++pc) {
        const uint32_t* d = &vp_ucode[pc * 4];
        uint32_t d0 = d[0], d1 = d[1], d2 = d[2], d3 = d[3];
        uint32_t src0 = ((d1 & 0xFF) << 9) | (d2 >> 23), src1 = (d2 >> 6) & 0x1FFFF, src2 = ((d2 & 0x3F) << 11) | (d3 >> 21);
        uint32_t vop = (d1 >> 22) & 31, sop = (d1 >> 27) & 31;
        bool sat = d0 & (1 << 26);
        body += "{vec4 A=" + src(src0, d1, d3, d0 & (1 << 21)) + ";vec4 B=" + src(src1, d1, d3, d0 & (1 << 22)) +
                ";vec4 C=" + src(src2, d1, d3, d0 & (1 << 23)) + ";vec4 res;\n";
        auto write = [&](bool vec, uint32_t mask) {
            if (sat) body += "res=clamp(res,0.0,1.0);";
            uint32_t tmpi = vec ? (d0 >> 15) & 63 : (d3 >> 7) & 63;
            uint32_t outi = (d3 >> 2) & 31;
            bool to_out = vec ? (d0 & (1u << 30)) != 0 : !(d0 & (1u << 30));
            std::string m;
            for (int i = 0; i < 4; ++i) if (mask & (8 >> i)) m += XYZW[i];
            if (m.empty()) return;
            if (tmpi != 63) { tmps |= 1ull << tmpi; body += fmt("r%u.%s=res.%s;", tmpi, m.c_str(), m.c_str()); }
            if (to_out && outi != 31 && outi < 16) body += fmt("o%u.%s=res.%s;", outi, m.c_str(), m.c_str());
        };
        if (vop) {
            const char* e = nullptr;
            bool arl = false;
            switch (vop) {
            case 1: e = "A"; break;
            case 2: e = "A*B"; break;
            case 3: e = "A+C"; break;
            case 4: e = "A*B+C"; break;
            case 5: e = "vec4(dot(A.xyz,B.xyz))"; break;
            case 6: e = "vec4(dot(A.xyz,B.xyz)+B.w)"; break;
            case 7: e = "vec4(dot(A,B))"; break;
            case 8: e = "vec4(1.0,A.y*B.y,A.z,B.w)"; break;
            case 9: e = "min(A,B)"; break;
            case 10: e = "max(A,B)"; break;
            case 11: e = "vec4(lessThan(A,B))"; break;
            case 12: e = "vec4(greaterThanEqual(A,B))"; break;
            case 13: arl = true; break;
            case 14: e = "A-floor(A)"; break;
            case 15: e = "floor(A)"; break;
            case 16: e = "vec4(equal(A,B))"; break;
            case 17: e = "vec4(0.0)"; break;
            case 18: e = "vec4(greaterThan(A,B))"; break;
            case 19: e = "vec4(lessThanEqual(A,B))"; break;
            case 20: e = "vec4(notEqual(A,B))"; break;
            case 21: e = "vec4(1.0)"; break;
            case 22: e = "sign(A)"; break;
            default: e = "A"; break;
            }
            if (arl) body += "a0=int(floor(A.x));";
            else { body += std::string("res=") + e + ";"; write(true, (d3 >> 13) & 15); }
        }
        if (sop) {
            const char* e = nullptr;
            switch (sop) {
            case 1: e = "vec4(C.x)"; break;
            case 2: e = "vec4(1.0/C.x)"; break;
            case 3: e = "vec4(clamp(1.0/C.x,5.42101e-20,1.884467e19))"; break;
            case 4: e = "vec4(inversesqrt(abs(C.x)))"; break;
            case 5: case 14: e = "vec4(exp2(C.x))"; break;
            case 6: case 13: e = "vec4(log2(abs(C.x)))"; break;
            case 7: e = "vec4(1.0,max(C.x,0.0),C.x>0.0?pow(max(C.y,0.0),clamp(C.w,-127.9961,127.9961)):0.0,1.0)"; break;
            case 15: e = "vec4(sin(C.x))"; break;
            case 16: e = "vec4(cos(C.x))"; break;
            default: break;   // branches: straight-line code only (as the software renderer)
            }
            if (e) { body += std::string("res=") + e + ";"; write(false, (d3 >> 17) & 15); }
        }
        body += "}\n";
        if (d3 & 1) break;
    }
    std::string s = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
    for (uint32_t i = 0; i < 468; ++i) if (used[i]) info.consts.push_back((uint16_t)i);
    if (computed || info.consts.size() > 96) info.consts.clear();
    if (info.consts.empty()) {
        s += "layout(std140) uniform VC { vec4 c[468]; };\n";
        for (uint32_t i = 0; i < 468; ++i) if (used[i]) s += fmt("#define c%u c[%u]\n", i, i);
    } else {
        s += fmt("uniform vec4 vcu[%zu];\n", info.consts.size());
        for (size_t k = 0; k < info.consts.size(); ++k) s += fmt("#define c%u vcu[%zu]\n", (unsigned)info.consts[k], k);
    }
    s += "uniform vec4 u_vs, u_vo, u_fb;\n";
    for (int i = 0; i < 16; ++i) if (info.inputs & (1u << i)) s += fmt("layout(location=%d) in vec4 i%d;\n", i, i);
    s += "out vec4 v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11;\n";
    if (computed) s += "vec4 cst(int i) { return i >= 0 && i < 468 ? c[i] : vec4(0.0); }\n";
    s += "void main() {\nint a0 = 0;\n";
    for (int i = 0; i < 48; ++i) if (tmps & (1ull << i)) s += fmt("vec4 r%d = vec4(0.0);\n", i);
    for (int i = 0; i < 16; ++i) s += fmt("vec4 o%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    s += body;
    // the RSX viewport transform, then GL window coordinates (rows as in memory) back into clip space
    s += "vec4 p = o0;\n"
         "vec2 sxy = p.xy * u_vs.xy + u_vo.xy * p.w;\n"
         "float z = p.z * u_vs.z + u_vo.z * p.w;\n"
         "if (u_fb.z > 0.5) z = clamp(z / p.w, 0.0, 1.0) * p.w;\n"
         "gl_Position = vec4(sxy / u_fb.xy * 2.0 - p.w, 2.0 * z - p.w, p.w);\n"
         "v1 = o1; v2 = o2; v3 = o5; v4 = o7; v5 = o8; v6 = o9; v7 = o10; v8 = o11; v9 = o12; v10 = o13; v11 = o14;\n}\n";
    info.glsl = s;
    if (info.inputs == 1 && info.consts.size() == 4 && info.consts[3] == info.consts[0] + 3) {
        unsigned b = info.consts[0];
        std::string only = fmt("{vec4 A=(i0).yyyy;vec4 B=c%u;vec4 C=i0;vec4 res;\nres=A*B;r0.xyzw=res.xyzw;}\n", b + 1)
            + fmt("{vec4 A=(i0).xxxx;vec4 B=c%u;vec4 C=r0;vec4 res;\nres=A*B+C;r0.xyzw=res.xyzw;}\n", b)
            + fmt("{vec4 A=(i0).zzzz;vec4 B=c%u;vec4 C=r0;vec4 res;\nres=A*B+C;r0.xyzw=res.xyzw;}\n", b + 2)
            + fmt("{vec4 A=c%u;vec4 B=i0;vec4 C=r0;vec4 res;\nres=A+C;o0.xyzw=res.xyzw;}\n", b + 3);
        if (body == only) info.moves = (int)b;
    }
    return info;
}

struct FpInfo { std::string glsl; uint32_t units = 0; int nconst = 0; };
// the words of a fragment program with its inline constants taken out (games rewrite those between draws: they're
// uniforms here), and the constants in order
void fp_split(const FpProgram& p, std::vector<uint32_t>* code, std::vector<float>* consts) {
    size_t i = 0;
    while (i + 4 <= p.w.size()) {
        uint32_t d0 = p.w[i], s0 = p.w[i + 1], s1 = p.w[i + 2], s2 = p.w[i + 3];
        bool has_c = ((s0 & 3) == 2) || ((s1 & 3) == 2) || ((s2 & 3) == 2);
        if (code) code->insert(code->end(), {d0, s0, s1, s2});
        if (has_c && i + 8 <= p.w.size() && consts)
            for (int k = 0; k < 4; ++k) consts->push_back(f32(p.w[i + 4 + k]));
        i += has_c ? 8 : 4;
        if (d0 & 1) break;
    }
}

uint32_t fp_units(const FpProgram& p) {
    uint32_t m = 0;
    for (size_t i = 0; i + 4 <= p.w.size();) {
        uint32_t op = (p.w[i] >> 24) & 63;
        if (op == 0x17 || op == 0x18 || op == 0x19 || op == 0x2F || op == 0x31) m |= 1u << ((p.w[i] >> 17) & 15);
        bool c = (p.w[i + 1] & 3) == 2 || (p.w[i + 2] & 3) == 2 || (p.w[i + 3] & 3) == 2;
        if (p.w[i] & 1) break;
        i += c ? 8 : 4;
    }
    return m;
}
// shadow: units whose texture is a shadow map; bounds: the depth bounds test, done against the depth picture in unit bunit
// what else of the state now a fragment program's translation depends on
struct FpWays {
    uint32_t shadow = 0, cube = 0;   // the units that are shadow maps drawn here, and cube maps
    uint32_t signs = 0;              // those whose 0..1 stands for -1..1 (directions kept in a picture)
    bool bounds = false;             // the depth bounds test
    bool r32out = false;             // its outputs are the full registers
    bool zout = false;               // it gives the depth too (R1's z)
    bool parted = false;             // its colour is added with its sign (see signed_blend)
    int alpha = 0;                   // the alpha test: GL's comparison, 0 off. (Built in only where it's on: a program
                                     // that can discard keeps a GPU from testing depth before it runs)
};
// The RSX can blend with a colour's bytes as signed numbers (equations F006: added, F005: taken away): 255 is -1, 254 is
// -2, and a program gives 1 more for what's below 0. GL can't, so such a draw is made twice: what's above 0 added, then
// what's below 0 taken away (u_at.z: which). inFAMOUS moves the picture about behind its heat haze that way, by a little
// to either side of a middle of 0.5: added as they are, the -1s were 255s, and the haze had hard-edged pieces of the
// picture floating in it.
bool signed_blend() {
    const uint32_t eq = R(0x320) & 0xFFFF, fmt = R(0x208) & 31;
    return (R(0x310) & 1) && (eq == 0xF005 || eq == 0xF006) && fmt != 0xB && fmt != 0xC && fmt != 0xD;   // (not the float formats)
}
bool bounds_on();
int alpha_now() { uint32_t f = R(0x308); return R(0x304) && f >= 0x200 && f < 0x207 ? (int)f : 0; }
FpWays ways_now(uint32_t units) {
    FpWays w;
    w.cube = cube_units(units);
    w.shadow = shadow_units(units) & ~w.cube;
    for (uint32_t u = units & ~w.shadow; u; u &= u - 1) if (((R(0x1A00 + 0x20 * __builtin_ctz(u) + 8) >> 12) & 15) == 1) w.signs |= u & -u;
    w.bounds = bounds_on();
    w.r32out = (R(0x1D60) & 0x40) != 0;
    w.zout = (R(0x1D60) & 0xE) != 0;
    w.alpha = alpha_now();
    w.parted = signed_blend();
    return w;
}
FpInfo translate_fp(const FpProgram& p, int nout, const FpWays& ways) {
    const uint32_t shadow = ways.shadow, cube = ways.cube;
    const bool r32out = ways.r32out, bounds = ways.bounds;
    FpInfo info;
    std::string body;
    uint64_t rused = 0, hused0 = 0, hused1 = 0;
    uint64_t rw = 0, hw0 = 0, hw1 = 0;   // written
    auto mark_h = [&](uint32_t i, uint64_t& a, uint64_t& b) { if (i < 64) a |= 1ull << i; else b |= 1ull << (i - 64); };
    size_t i = 0;
    while (i + 4 <= p.w.size()) {
        uint32_t d0 = p.w[i], s0 = p.w[i + 1], s1 = p.w[i + 2], s2 = p.w[i + 3];
        bool has_c = ((s0 & 3) == 2) || ((s1 & 3) == 2) || ((s2 & 3) == 2);
        std::string cst = "vec4(0.0)";
        if (has_c && i + 8 <= p.w.size()) cst = fmt("u_fc[%d]", info.nconst++);
        uint32_t op = (d0 >> 24) & 63;
        if (s1 >> 31) op |= 0x40;
        auto src = [&](uint32_t s, bool absb) {
            uint32_t type = s & 3, idx = (s >> 2) & 63;
            bool half = (s >> 8) & 1;
            std::string v;
            if (type == 0) {
                if (half) { mark_h(idx, hused0, hused1); v = fmt("h%u", idx); }
                else { rused |= 1ull << idx; v = fmt("r%u", idx); }
            } else if (type == 1) {
                uint32_t a = (d0 >> 13) & 15;
                v = a == 0 ? "vin0" : a == 14 ? "vin14" : (a >= 1 && a <= 11) ? fmt("v%u", a) : "vec4(0.0)";
            } else if (type == 2) v = cst;
            else v = "vec4(0.0)";
            uint32_t sw = (s >> 9) & 0xFF;
            std::string w;
            w += XYZW[sw & 3]; w += XYZW[(sw >> 2) & 3]; w += XYZW[(sw >> 4) & 3]; w += XYZW[(sw >> 6) & 3];
            if (w != "xyzw") v = "(" + v + ")." + w;
            if (absb) v = "abs(" + v + ")";
            if ((s >> 17) & 1) v = "-(" + v + ")";
            return v;
        };
        // execution condition
        bool c_lt = (s0 >> 18) & 1, c_eq = (s0 >> 19) & 1, c_gr = (s0 >> 20) & 1;
        bool always = c_lt && c_eq && c_gr;
        std::string pass[4];
        for (int k = 0; k < 4; ++k) {
            if (always) { pass[k] = "true"; continue; }
            std::string v = fmt("cc%u.%c", (s0 >> 31) & 1, XYZW[(s0 >> (21 + 2 * k)) & 3]);
            std::string e;
            auto add = [&](const std::string& t) { e += (e.empty() ? "" : "||") + t; };
            if (c_lt) add(v + "<0.0");
            if (c_eq) add(v + "==0.0");
            if (c_gr) add(v + ">0.0");
            pass[k] = e.empty() ? "false" : "(" + e + ")";
        }
        std::string e;
        bool write = true;
        std::string A = src(s0, (s0 >> 29) & 1), B = src(s1, (s1 >> 18) & 1), C = src(s2, (s2 >> 18) & 1);
        switch (op) {
        case 0x00: write = false; break;
        case 0x01: e = "A"; break;
        case 0x02: e = "A*B"; break;
        case 0x03: e = "A+B"; break;
        case 0x04: e = "A*B+C"; break;
        case 0x05: e = "vec4(dot(A.xyz,B.xyz))"; break;
        case 0x06: e = "vec4(dot(A,B))"; break;
        case 0x07: e = "vec4(1.0,A.y*B.y,A.z,B.w)"; break;
        case 0x08: e = "min(A,B)"; break;
        case 0x09: e = "max(A,B)"; break;
        case 0x0A: e = "vec4(lessThan(A,B))"; break;
        case 0x0B: e = "vec4(greaterThanEqual(A,B))"; break;
        case 0x0C: e = "vec4(lessThanEqual(A,B))"; break;
        case 0x0D: e = "vec4(greaterThan(A,B))"; break;
        case 0x0E: e = "vec4(notEqual(A,B))"; break;
        case 0x0F: e = "vec4(equal(A,B))"; break;
        case 0x10: e = "A-floor(A)"; break;
        case 0x11: e = "floor(A)"; break;
        case 0x12: write = false; break;
        case 0x15: e = "dFdx(A)"; break;
        case 0x16: e = "dFdy(A)"; break;
        case 0x17: case 0x18: case 0x19: case 0x2F: case 0x31: {
            uint32_t u = (d0 >> 17) & 15;
            info.units |= 1u << u;
            if (shadow & (1u << u)) { e = fmt("vec4(shad(t%u, A, u_ts[%u], %s))", u, u, op == 0x18 ? "true" : "false"); break; }
            if (cube & (1u << u)) e = fmt("texture(t%u, A.xyz)", u);
            else e = op == 0x18 ? fmt("texp(t%u, A, u_ts[%u])", u, u) : fmt("texture(t%u, min(A.xy * u_ts[%u].xy, u_ts[%u].zw))", u, u, u);
            if (ways.signs & (1u << u)) e = "(" + e + "*2.0-1.0)";
            break;
        }
        case 0x1A: e = "vec4(1.0/A.x)"; break;
        case 0x1B: e = "vec4(inversesqrt(abs(A.x)))"; break;
        case 0x1C: e = "vec4(exp2(A.x))"; break;
        case 0x1D: e = "vec4(log2(A.x))"; break;
        case 0x1F: e = "A*B+(1.0-A)*C"; break;
        case 0x22: e = "vec4(cos(A.x))"; break;
        case 0x23: e = "vec4(sin(A.x))"; break;
        case 0x26: e = "vec4(pow(A.x,B.x))"; break;
        case 0x2E: e = "vec4(A.x*B.x+A.y*B.y+C.z)"; break;
        case 0x38: e = "vec4(A.x*B.x+A.y*B.y)"; break;
        case 0x39: e = "vec4(A.xyz*inversesqrt(dot(A.xyz,A.xyz)),A.w)"; break;
        case 0x3A: e = "A/B.x"; break;
        case 0x3B: e = "A*inversesqrt(B.x)"; break;
        default: write = false; break;
        }
        body += "{vec4 A=" + A + ";vec4 B=" + B + ";vec4 C=" + C + ";\n";
        if (op == 0x12) body += "if(" + pass[0] + "||" + pass[1] + "||" + pass[2] + "||" + pass[3] + ")discard;";
        if (write) {
            body += "vec4 res=" + e + ";";
            static const char* sc[8] = {"", "*2.0", "*4.0", "*8.0", "", "*0.5", "*0.25", "*0.125"};
            uint32_t scale = (s1 >> 28) & 7;
            if (*sc[scale]) body += std::string("res=res") + sc[scale] + ";";
            if ((d0 >> 31) & 1) body += "res=clamp(res,0.0,1.0);";
            if ((d0 >> 8) & 1)
                for (int k = 0; k < 4; ++k)
                    if ((d0 >> (9 + k)) & 1) body += (always ? std::string("") : "if(" + pass[k] + ")") + fmt("cc%u.%c=res.%c;", (s0 >> 30) & 1, XYZW[k], XYZW[k]);
            if (!((d0 >> 30) & 1)) {
                uint32_t dst = (d0 >> 1) & 63;
                bool half = (d0 >> 7) & 1;
                std::string dn = half ? fmt("h%u", dst) : fmt("r%u", dst);
                if (half) { mark_h(dst, hused0, hused1); mark_h(dst, hw0, hw1); } else { rused |= 1ull << dst; rw |= 1ull << dst; }
                for (int k = 0; k < 4; ++k)
                    if ((d0 >> (9 + k)) & 1) body += (always ? std::string("") : "if(" + pass[k] + ")") + fmt("%s.%c=res.%c;", dn.c_str(), XYZW[k], XYZW[k]);
            }
        }
        body += "}\n";
        i += has_c ? 8 : 4;
        if (d0 & 1) break;
    }
    // the outputs: R0 R2 R3 R4 or H0 H4 H6 H8 (if the program only wrote the other kind, those)
    static const int rr[4] = {0, 2, 3, 4}, hh[4] = {0, 4, 6, 8};
    std::string outs;
    for (int k = 0; k < nout; ++k) {
        bool rok = rw & (1ull << rr[k]), hok = hw0 & (1ull << hh[k]);
        bool use_r = r32out ? (rok || !hok) : (rok && !hok);
        if (use_r) { rused |= 1ull << rr[k]; outs += fmt("f%d = r%d;\n", k, rr[k]); }
        else { hused0 |= 1ull << hh[k]; outs += fmt("f%d = h%d;\n", k, hh[k]); }
    }
    if (ways.zout) { rused |= 1ull << 1; outs += "gl_FragDepth = r1.z;\n"; }
    std::string s = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
    s += "in vec4 v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11;\nuniform vec4 u_ts[16];\nuniform vec4 u_at;\n";
    if (info.nconst) s += fmt("uniform vec4 u_fc[%d];\n", info.nconst);
    for (int u = 0; u < 16; ++u) if (info.units & (1u << u)) s += fmt(cube & (1u << u) ? "uniform samplerCube t%d;\n" : shadow & (1u << u) ? "uniform highp sampler2DShadow t%d;\n" : "uniform sampler2D t%d;\n", u);
    for (int k = 0; k < std::max(nout, 1); ++k) s += fmt("layout(location=%d) out vec4 f%d;\n", k, k);
    s += "vec4 texp(sampler2D t, vec4 a, vec4 sc) { vec2 uv = a.w != 0.0 ? a.xy / a.w : a.xy; return texture(t, min(uv * sc.xy, sc.zw)); }\n";
    if (shadow) s += "float shad(highp sampler2DShadow t, vec4 a, vec4 sc, bool pr) { vec3 c = pr && a.w != 0.0 ? a.xyz / a.w : a.xyz; return texture(t, vec3(min(c.xy * sc.xy, sc.zw), c.z)); }\n";
    if (bounds) s += "uniform highp sampler2D tb;\nuniform vec2 u_bd;\n";
    s += "void main() {\nvec4 vin0 = vec4(gl_FragCoord.xy, gl_FragCoord.z, gl_FragCoord.w);\n"
         "vec4 vin14 = gl_FrontFacing ? vec4(1.0) : vec4(-1.0);\nvec4 cc0 = vec4(0.0), cc1 = vec4(0.0);\n";
    if (bounds) s += "{ vec4 p = texelFetch(tb, ivec2(gl_FragCoord.xy), 0); float z = (p.a * 255.0 * 65536.0 + p.r * 255.0 * 256.0 + p.g * 255.0) / 16777215.0;\n"
                     "if (z < u_bd.x || z > u_bd.y) discard; }\n";
    for (int k = 0; k < 64; ++k) if (rused & (1ull << k)) s += fmt("vec4 r%d = vec4(0.0);\n", k);
    for (int k = 0; k < 64; ++k) if (hused0 & (1ull << k)) s += fmt("vec4 h%d = vec4(0.0);\n", k);
    for (int k = 0; k < 64; ++k) if (hused1 & (1ull << k)) s += fmt("vec4 h%d = vec4(0.0);\n", k + 64);
    s += body;
    s += outs;
    if (nout == 0) s += "f0 = vec4(0.0);\n";
    if (ways.parted) s += "f0.rgb = clamp(f0.rgb, 0.0, 1.0);\nf0.rgb = max((f0.rgb - step(0.501, f0.rgb)) * u_at.z, 0.0);\n";
    if (ways.alpha) {   // (u_at.y: the reference)
        static const char* pass_if[7] = {"false", "f0.a < u_at.y", "f0.a == u_at.y", "f0.a <= u_at.y", "f0.a > u_at.y", "f0.a != u_at.y", "f0.a >= u_at.y"};
        s += fmt("if (!(%s)) discard;\n", pass_if[ways.alpha - 0x200]);
    }
    s += "}\n";
    info.glsl = s;
    return info;
}

struct GlProgram {
    GLuint prog = 0;
    GLint u_vs = -1, u_vo = -1, u_fb = -1, u_ts = -1, u_at = -1, u_fc = -1;
    uint32_t inputs = 0, units = 0, cube = 0;   // cube: the units that are cube maps
    int moves = -1;                     // it only moves positions by a matrix (these constants) and makes no colour: see Batch
    int bunit = -1;                     // the depth bounds test: the unit the depth picture goes in
    GLint u_bd = -1;
    // the uniforms it was last given (rsx_gl_draw_kept sends the ones that differ); known: these are what it has
    mutable bool known = false;
    mutable float c_vs[4], c_vo[4], c_fb[4], c_at[4], c_ts[64], c_bd[2];
    mutable std::vector<float> c_fc;
    GLint u_vc = -1;                    // vcu (see VpInfo::consts)
    std::vector<uint16_t> vc_idx;
    mutable std::vector<float> c_vc;
};
std::unordered_map<std::string, GlProgram> g_progs;
GLuint g_vc_ubo = 0;
// the transform constants written since the last time, into the uniform buffer
void send_vp_consts() {
    static uint64_t seen = ~0ull;
    static bool first = true;
    if (seen == vp_const_serial) return;
    seen = vp_const_serial;
    glBindBuffer(GL_UNIFORM_BUFFER, g_vc_ubo);
    if (first || vp_const_lo > vp_const_hi) { first = false; glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof vp_const, vp_const); }
    else {
        uint32_t lo = vp_const_lo & ~3u, hi = vp_const_hi | 3u;
        glBufferSubData(GL_UNIFORM_BUFFER, lo * 4, (hi - lo + 1) * 4, &vp_const[lo]);
    }
    vp_const_lo = ~0u; vp_const_hi = 0;
}
// the bound program given the transform constants as they are now
void give_vp_consts(const GlProgram& gp) {
    if (gp.vc_idx.empty()) { send_vp_consts(); return; }
    static float v[96 * 4];
    size_t n = gp.vc_idx.size();
    for (size_t k = 0; k < n; ++k) memcpy(&v[k * 4], &vp_const[gp.vc_idx[k] * 4], 16);
    if (gp.known && gp.c_vc.size() == n * 4 && !memcmp(gp.c_vc.data(), v, n * 16)) return;
    glUniform4fv(gp.u_vc, (GLsizei)n, v);
    gp.c_vc.assign(v, v + n * 4);
}
void forget_old_meshes();

GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetShaderInfoLog(s, sizeof buf, nullptr, buf);
        static int n = 0;
        if (n++ < 5) log("RSX GL: %s shader didn't compile: %s\n%s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", buf, src.c_str());
        glDeleteShader(s);
        return 0;
    }
    return s;
}

const GlProgram* program_for(const FpProgram& fp, int nout, FpWays ways) {
    // key: both programs' words and what changes their translation
    std::string key;
    uint32_t start = R(0x1EA0);
    key.reserve(4096);
    key.append((const char*)&start, 4);
    for (uint32_t pc = start; pc < 512; ++pc) { key.append((const char*)&vp_ucode[pc * 4], 16); if (vp_ucode[pc * 4 + 3] & 1) break; }
    key += '|';
    std::vector<uint32_t> code;
    fp_split(fp, &code, nullptr);
    key.append((const char*)code.data(), code.size() * 4);
    key += (char)('0' + nout);
    const uint32_t w[6] = {ways.signs, ways.shadow, ways.cube, (uint32_t)ways.alpha, ways.bounds, (uint32_t)ways.r32out | (uint32_t)ways.zout << 1 | (uint32_t)ways.parted << 2};
    key.append((const char*)w, sizeof w);
    auto it = g_progs.find(key);
    if (it != g_progs.end()) return it->second.prog ? &it->second : nullptr;
    GlProgram& gp = g_progs[key];
    gl_touched();
    VpInfo vi = translate_vp(start);
    ways.bounds = ways.bounds && fp_units(fp) != 0xFFFF;
    FpInfo fi = translate_fp(fp, nout, ways);
    GLuint vs = compile(GL_VERTEX_SHADER, vi.glsl), fs = compile(GL_FRAGMENT_SHADER, fi.glsl);
    if (!vs || !fs) { if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); return nullptr; }
    GLuint pr = glCreateProgram();
    glAttachShader(pr, vs);
    glAttachShader(pr, fs);
    glLinkProgram(pr);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(pr, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[2048];
        glGetProgramInfoLog(pr, sizeof buf, nullptr, buf);
        static int n = 0;
        if (n++ < 5) log("RSX GL: program didn't link: %s", buf);
        glDeleteProgram(pr);
        return nullptr;
    }
    gp.prog = pr;
    gp.inputs = vi.inputs;
    gp.units = fi.units;
    if (nout == 0 && !ways.zout && fi.glsl.find("discard") == std::string::npos) gp.moves = vi.moves;
    gp.cube = ways.cube & fi.units;
    gp.u_vs = glGetUniformLocation(pr, "u_vs");
    gp.u_vo = glGetUniformLocation(pr, "u_vo");
    gp.u_fb = glGetUniformLocation(pr, "u_fb");
    gp.u_ts = glGetUniformLocation(pr, "u_ts");
    gp.u_at = glGetUniformLocation(pr, "u_at");
    gp.u_fc = glGetUniformLocation(pr, "u_fc");
    gp.u_vc = glGetUniformLocation(pr, "vcu");
    gp.vc_idx = vi.consts;
    GLuint blk = glGetUniformBlockIndex(pr, "VC");
    if (blk != GL_INVALID_INDEX) glUniformBlockBinding(pr, blk, 0);
    glUseProgram(pr);
    for (int u = 0; u < 16; ++u)
        if (gp.units & (1u << u)) glUniform1i(glGetUniformLocation(pr, fmt("t%d", u).c_str()), u);
    gp.u_bd = glGetUniformLocation(pr, "u_bd");
    if (gp.u_bd >= 0) {
        gp.bunit = __builtin_ctz(~gp.units);
        glUniform1i(glGetUniformLocation(pr, "tb"), gp.bunit);
    }
    return &gp;
}

// ---------------------------------------------------------------- vertices
// one attribute of many vertices: dst[k] = attribute a of vertex idx[k] (or first + k when idx is null)
void fetch_attrs(int a, const uint32_t* idx, uint32_t first, uint32_t n, V4* dst) {
    uint32_t base_off = R(0x1738), base_idx = R(0x173C);
    uint32_t fmtw = R(0x1740 + 4 * a), off = R(0x1680 + 4 * a);
    uint32_t type = fmtw & 15, size = std::min<uint32_t>((fmtw >> 4) & 15, 4), stride = (fmtw >> 8) & 0xFF, freq = fmtw >> 16;
    uint32_t op = (R(0x1FC0) >> a) & 1, loc = off >> 31;
    uint32_t start = (off & 0x7FFFFFFF) + base_off + (stride ? base_idx * stride : 0);
    uint32_t local_base = loc == 0 ? ea_of(start, 0) : 0;   // local memory is linear
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t i = idx ? idx[k] : first + k;
        if (stride == 0) i = 0;
        else if (freq > 1) i = op ? i % freq : i / freq;
        uint32_t ea = loc == 0 ? local_base + i * stride : ea_of(start + i * stride, 1);
        V4 v{0, 0, 0, 1};
        const uint8_t* p = PPUMEM + ea;
        switch (type) {
        case 2: for (uint32_t c = 0; c < size; ++c) { uint32_t w; memcpy(&w, p + 4 * c, 4); v[c] = f32(__builtin_bswap32(w)); } break;
        case 1: for (uint32_t c = 0; c < size; ++c) v[c] = (float)(int16_t)(p[2 * c] << 8 | p[2 * c + 1]) / 32767.f; break;
        case 3: for (uint32_t c = 0; c < size; ++c) v[c] = half_to_float((uint16_t)(p[2 * c] << 8 | p[2 * c + 1])); break;
        case 4: for (uint32_t c = 0; c < size; ++c) v[c] = p[c] / 255.f; break;
        case 5: for (uint32_t c = 0; c < size; ++c) v[c] = (float)(int16_t)(p[2 * c] << 8 | p[2 * c + 1]); break;
        case 7: for (uint32_t c = 0; c < size; ++c) v[c] = p[c]; break;
        case 6: {
            uint32_t w = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
            auto sx = [](uint32_t x, int bits) { int32_t s = (int32_t)(x << (32 - bits)) >> (32 - bits); return (float)s / (float)((1 << (bits - 1)) - 1); };
            v.x = sx(w & 0x7FF, 11); v.y = sx((w >> 11) & 0x7FF, 11); v.z = sx(w >> 22, 10);
            break;
        }
        default: break;
        }
        dst[k] = v;
    }
}

GLuint g_vao = 0, g_vbo = 0, g_ibo = 0;

// a primitive's vertices (local numbers, RSX_RESTART between runs) as a triangle list
void triangulate(const std::vector<uint32_t>& in, std::vector<uint32_t>& out) {
    size_t a = 0;
    while (a < in.size()) {
        size_t b = a;
        while (b < in.size() && in[b] != RSX_RESTART) ++b;
        const uint32_t* v = &in[a];
        size_t n = b - a;
        auto tri = [&](size_t x, size_t y, size_t z) { out.push_back(v[x]); out.push_back(v[y]); out.push_back(v[z]); };
        switch (prim) {
        case 5: for (size_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2); break;
        case 6: for (size_t i = 0; i + 2 < n; ++i) (i & 1) ? tri(i + 1, i, i + 2) : tri(i, i + 1, i + 2); break;
        case 7: case 10: for (size_t i = 1; i + 1 < n; ++i) tri(0, i, i + 1); break;
        case 8: for (size_t i = 0; i + 3 < n; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break;
        case 9: for (size_t i = 0; i + 3 < n; i += 2) { tri(i, i + 1, i + 3); tri(i, i + 3, i + 2); } break;
        default: break;   // points and lines: not drawn (as the software renderer)
        }
        a = b + 1;
    }
}

// ---------------------------------------------------------------- present
GLuint g_blit_prog = 0;
GLint g_blit_flip = -1;
void make_blit() {
    const char* vs = "#version 300 es\nout vec2 uv;\nvoid main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                     " uv = vec2(p.x, 1.0 - p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    const char* fs = "#version 300 es\nprecision mediump float;\nin vec2 uv;\nuniform sampler2D t;\nuniform vec4 u_sc;\nout vec4 o;\n"
                     "void main() { vec4 c = texture(t, uv * u_sc.xy); o = vec4(u_sc.z > 0.5 ? c.bgr : c.rgb, 1.0); }\n";
    GLuint a = compile(GL_VERTEX_SHADER, vs), b = compile(GL_FRAGMENT_SHADER, fs);
    g_blit_prog = glCreateProgram();
    glAttachShader(g_blit_prog, a);
    glAttachShader(g_blit_prog, b);
    glLinkProgram(g_blit_prog);
    glDeleteShader(a);
    glDeleteShader(b);
    g_blit_flip = glGetUniformLocation(g_blit_prog, "u_sc");
}

struct Pending { uint32_t ea, w, h, pitch; };
std::atomic<bool> g_pending{false};
Pending g_pending_v;
GlTex g_disp_tex;

// a picture, as big as fits the window
void show_texture(GLuint tex, uint32_t w, uint32_t h, float sx, float sy, bool swap_rb) {
    int ww = 0, wh = 0;
    if (!g_gl_host->begin_frame(&ww, &wh)) return;
    glDisable(GL_RASTERIZER_DISCARD);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    float scale = std::min((float)ww / w, (float)wh / h);
    int vw = (int)(w * scale), vh = (int)(h * scale);
    glViewport((ww - vw) / 2, (wh - vh) / 2, vw, vh);
    glUseProgram(g_blit_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    g_tex_params.erase(tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
    glUniform4f(g_blit_flip, sx, sy, swap_rb ? 1.f : 0.f, 0);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gl_host->end_frame();
}

// a movie the player shows itself (ppu_movie.cpp): its next picture, if one is due (rows top first, as the blit
// draws the RSX's render targets)
GLuint g_movie_tex = 0;
int g_movie_w = 0, g_movie_h = 0;
std::vector<uint8_t> g_movie_px;
void show_movie() {
    int w = 0, h = 0;
    if (!movie_take_frame(g_movie_px, w, h)) return;
    gl_touched();
    glActiveTexture(GL_TEXTURE0);
    if (!g_movie_tex || w != g_movie_w || h != g_movie_h) {
        if (g_movie_tex) glDeleteTextures(1, &g_movie_tex);
        glGenTextures(1, &g_movie_tex);
        glBindTexture(GL_TEXTURE_2D, g_movie_tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_movie_w = w; g_movie_h = h;
    }
    glBindTexture(GL_TEXTURE_2D, g_movie_tex);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_movie_px.data());
    show_texture(g_movie_tex, (uint32_t)w, (uint32_t)h, 1, 1, false);
    GLCHECK("movie");
}

void present_now(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch) {
    if (movie_showing()) { forget_old_meshes(); return; }   // (the player's movie is on the screen)
    GLuint tex = 0;
    float sx = 1, sy = 1;
    bool swap_rb = false;
    auto it = g_surfs.find(ea);
    if (it != g_surfs.end() && it->second.pitch == pitch) {
        check_surface(it->second);
        tex = it->second.tex;
        sx = (float)w / it->second.w; sy = (float)h / it->second.h;
        swap_rb = abgr_fmt(it->second.fmt);
    } else {   // drawn by the CPU: memory
        Tex t;
        t.ea = ea; t.w = w; t.h = h; t.pitch = pitch; t.fmt = 0x85 | 0x20; t.linear = true; t.remap = 0xAAE4;
        uint64_t hsh = mem_hash(ea, pitch * h);
        if (!g_disp_tex.tex || hsh != g_disp_tex.hash || g_disp_tex.w != w || g_disp_tex.h != h) { upload_tex(t, g_disp_tex); g_disp_tex.hash = hsh; }
        tex = g_disp_tex.tex;
    }
    gl_touched();
    GLCHECK("frame");   // (once a frame: asking after every draw makes some drivers wait for the GPU)
    forget_old_meshes();
    show_texture(tex, w, h, sx, sy, swap_rb);
    GLCHECK("present");
}

struct Mesh;
extern std::unordered_map<uint64_t, Mesh> g_meshes;
extern uint64_t g_st_mesh_new, g_st_mesh_sent, g_st_kept_draws, g_st_other_draws;
uint64_t g_st_batches = 0, g_st_batched = 0, g_st_unseen = 0;
size_t meshes_kept();
size_t mesh_buffers();
uint64_t mesh_bytes();
void stats() {
    static auto last = std::chrono::steady_clock::now();
    static uint64_t last_draws = 0;
    auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    double secs = std::chrono::duration<double>(now - last).count();
    log("RSX GL: %.0f draws a second (%llu from kept meshes, %llu the long way); %zu programs, %zu textures (%llu MB), %zu render targets; %zu meshes kept in %zu buffers (%llu MB), %llu made and "
        "%llu arrays sent since the last line",
        (draws - last_draws) / secs, (unsigned long long)g_st_kept_draws, (unsigned long long)g_st_other_draws, g_progs.size(), g_texs.size(), (unsigned long long)(g_tex_bytes >> 20), g_surfs.size(),
        meshes_kept(), mesh_buffers(), (unsigned long long)(mesh_bytes() >> 20), (unsigned long long)g_st_mesh_new, (unsigned long long)g_st_mesh_sent);
    log("RSX GL: %llu of the draws gathered into %llu (%llu of them fell where nothing shows)", (unsigned long long)g_st_batched, (unsigned long long)g_st_batches, (unsigned long long)g_st_unseen);
    {
        static uint64_t last_frame = 0;
        const double fr = (double)std::max<uint64_t>(g_frame - last_frame, 1);
        last_frame = g_frame;
        static const char* name[SP_COUNT] = {"writing buffers", "effects", "gathered draws", "new meshes", "textures", "depth pictures", "draw calls"};
        std::string t;
        for (int k = 0; k < SP_COUNT; ++k) { t += fmt("%s %s %.1f (%.0f)", k ? "," : "", name[k], g_spent_ns[k] / 1e6 / fr, g_spent_n[k] / fr); g_spent_ns[k] = g_spent_n[k] = 0; }
        log("RSX GL: ms of each frame (times):%s; %llu buffers written the slow way", t.c_str(), (unsigned long long)g_write_other);
        g_write_other = 0;
    }
    g_st_batched = g_st_batches = g_st_unseen = 0;
    g_st_kept_draws = g_st_other_draws = g_st_mesh_new = g_st_mesh_sent = 0;
    last = now;
    last_draws = draws;
}

// A buffer whose memory stays open for writing for as long as it lives (GL_EXT_buffer_storage). Opening and closing
// it for each write took an Adreno 840's driver 0.15 ms of real time each, and a picture of inFAMOUS's needs 300 to
// 1,700 of them: half of every frame and more. Here a write is a copy, and the driver isn't asked anything.
// (Nothing is ever written where the GPU may still be reading: pieces and chunks wait for their fences.)
typedef void (GL_APIENTRYP BufferStorageFn)(GLenum target, GLsizeiptr size, const void* data, GLbitfield flags);
BufferStorageFn g_buffer_storage = nullptr;
void find_buffer_storage(const char* ext) {
    if (!ext || !strstr(ext, "GL_EXT_buffer_storage")) return;
    typedef void* (*GetProc)(const char*);
    for (const char* lib : {"libEGL.so", "libEGL.so.1"}) {
        void* h = dlopen(lib, RTLD_NOW);
        GetProc get = h ? (GetProc)dlsym(h, "eglGetProcAddress") : nullptr;
        if (get && (g_buffer_storage = (BufferStorageFn)get("glBufferStorageEXT"))) return;
    }
}
struct Memory { GLuint buf = 0; uint8_t* open = nullptr; };   // open: null where it can't stay open
Memory memory_new(uint32_t size, GLenum usage) {
    Memory m;
    if (g_buffer_storage) {
        const GLbitfield flags = GL_MAP_WRITE_BIT | 0x40 | 0x80;   // MAP_PERSISTENT, MAP_COHERENT
        glGenBuffers(1, &m.buf);
        glBindBuffer(GL_COPY_WRITE_BUFFER, m.buf);
        g_buffer_storage(GL_COPY_WRITE_BUFFER, size, nullptr, flags);
        m.open = (uint8_t*)glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, size, flags);
        if (m.open) return m;
        log("RSX GL: a buffer of %u bytes can't stay open (error %X)", size, glGetError());
        glDeleteBuffers(1, &m.buf);
        g_buffer_storage = nullptr;
    }
    glGenBuffers(1, &m.buf);
    glBindBuffer(GL_COPY_WRITE_BUFFER, m.buf);
    glBufferData(GL_COPY_WRITE_BUFFER, size, nullptr, usage);
    return m;
}
void memory_write(const Memory& m, uint32_t off, const void* data, uint32_t bytes) {
    Spent spent(SP_WRITE);
    if (m.open) { memcpy(m.open + off, data, bytes); return; }
    // (the copy-write binding: the array and index bindings are the drawing's)
    glBindBuffer(GL_COPY_WRITE_BUFFER, m.buf);
    void* to = glMapBufferRange(GL_COPY_WRITE_BUFFER, off, bytes, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    bool ok = false;
    if (to) { memcpy(to, data, bytes); ok = glUnmapBuffer(GL_COPY_WRITE_BUFFER) == GL_TRUE; }
    if (!ok) { ++g_write_other; glBufferSubData(GL_COPY_WRITE_BUFFER, off, bytes, data); }
}
// what one draw needs once: chunks filled from end to end, each used again once the GPU is past the last draw from it
struct Chunk { Memory mem; uint32_t size = 0, at = 0; GLsync fence = nullptr; };
std::vector<Chunk> g_chunks;
int g_chunk = -1;
constexpr uint32_t CHUNK_BYTES = 4u << 20;
// room for all that one draw needs (in one piece: a chunk's fence has to come after every draw that reads it)
const Memory& once_room(uint32_t n, uint32_t& off) {
    if (g_chunk < 0 || g_chunks[g_chunk].at + n > g_chunks[g_chunk].size) {
        if (g_chunk >= 0) g_chunks[g_chunk].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        int found = -1;
        for (size_t k = 0; k < g_chunks.size() && found < 0; ++k) {
            Chunk& c = g_chunks[k];
            if ((int)k == g_chunk || c.size < n || !c.fence) continue;
            GLenum w = glClientWaitSync(c.fence, 0, 0);
            if (w != GL_ALREADY_SIGNALED && w != GL_CONDITION_SATISFIED) continue;
            glDeleteSync(c.fence);
            c.fence = nullptr; c.at = 0;
            found = (int)k;
        }
        if (found < 0) {
            Chunk c;
            c.size = std::max(CHUNK_BYTES, (n + 0xFFFFFu) & ~0xFFFFFu);
            c.mem = memory_new(c.size, GL_STREAM_DRAW);
            found = (int)g_chunks.size();
            g_chunks.push_back(c);
        }
        g_chunk = found;
    }
    Chunk& c = g_chunks[g_chunk];
    off = c.at;
    c.at = (c.at + n + 63) & ~63u;
    return c.mem;
}

bool init() {
    if (!g_gl_host || !g_gl_host->init || !g_gl_host->init()) return false;
    g_gl_thread = std::this_thread::get_id();
    const char* ext = (const char*)glGetString(GL_EXTENSIONS);
    g_depth_clamp = ext && strstr(ext, "GL_EXT_depth_clamp");
    find_buffer_storage(ext);
    log("RSX GL: %s / %s%s, buffers %s", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), g_depth_clamp ? " (depth clamp)" : "",
        g_buffer_storage ? "stay open" : "opened for each write");
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glGenBuffers(1, &g_ibo);
    glGenBuffers(1, &g_vc_ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, g_vc_ubo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof vp_const, nullptr, GL_DYNAMIC_DRAW);
    glGenFramebuffers(2, blit_fbo);
    const uint8_t black[4] = {0, 0, 0, 255};
    g_black = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, 1, black);
    glGenTextures(1, &g_black_cube);
    glBindTexture(GL_TEXTURE_CUBE_MAP, g_black_cube);
    for (int k = 0; k < 6; ++k) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + k, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    make_blit();
    GLCHECK("init");
    return true;
}


// ---------------------------------------------------------------- the usual draw, from what is kept
// A draw of arrays in memory used to be rebuilt from nothing every time: both programs' words gathered into a key,
// every attribute of every vertex converted to four floats, the index list renumbered, all of it sent to GL, and all
// of GL's state set again. inFAMOUS's city is about 10,000 draws a picture (7,000 of them for its shadow maps), and
// that took 0.2 ms each. Here the programs are found by hashes, the vertices and indices stay in GL buffers (one mesh
// per draw's index data and array layout, its bytes compared with memory's on every draw and sent again only when
// they changed), and GL is told only what differs from the draw before.

inline uint64_t hash_bytes(const uint8_t* p, size_t n, uint64_t h) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = mix64(h, v); }
    if (i < n) { uint64_t v = 0; memcpy(&v, p + i, n - i); h = mix64(h, v); }
    return h;
}

// the fragment program in memory: a hash of its instructions, and its inline constants (as load_fp and fp_split)
// the depth bounds test: only where the depth buffer's value lies between two numbers is anything drawn
bool bounds_on() {
    if (!(R(0x380) & 1)) return false;
    if (f32(R(0x384)) <= 0.f && f32(R(0x388)) >= 1.f) return false;
    Surface s = surface();
    return s.zpitch && g_depths.count(s.depth_ea);
}
struct FpNow { uint64_t hash = 0; uint32_t units = 0; int nconst = 0; float consts[512 * 4]; };
void scan_fp(FpNow& f) {
    uint32_t sp = R(0x8E4);
    uint32_t ea = ea_of(sp & ~3u, (sp & 3) == 2 ? 1 : 0);
    auto word = [](uint32_t a) { uint32_t v; memcpy(&v, PPUMEM + a, 4); v = __builtin_bswap32(v); return (v << 16) | (v >> 16); };
    uint64_t h = 0x46503A;
    f.nconst = 0;
    f.units = 0;
    for (int i = 0; i < 4096; ++i) {
        uint32_t d0 = word(ea), d1 = word(ea + 4), d2 = word(ea + 8), d3 = word(ea + 12);
        h = mix64(mix64(h, (uint64_t)d0 << 32 | d1), (uint64_t)d2 << 32 | d3);
        { uint32_t op = (d0 >> 24) & 63; if (op == 0x17 || op == 0x18 || op == 0x19 || op == 0x2F || op == 0x31) f.units |= 1u << ((d0 >> 17) & 15); }
        ea += 16;
        if (((d1 & 3) == 2) || ((d2 & 3) == 2) || ((d3 & 3) == 2)) {
            if (f.nconst < 512) { for (int k = 0; k < 4; ++k) f.consts[f.nconst * 4 + k] = f32(word(ea + 4 * k)); ++f.nconst; }
            ea += 16;
        }
        if (d0 & 1) break;
    }
    f.hash = h;
}
// the vertex program's words from its start to its end, hashed when they or the start change
uint64_t vp_hash() {
    static uint64_t serial = ~0ull, hash = 0;
    static uint32_t start = ~0u;
    if (serial != vp_ucode_serial || start != R(0x1EA0)) {
        serial = vp_ucode_serial; start = R(0x1EA0);
        uint64_t h = start;
        for (uint32_t pc = start; pc < 512; ++pc) { h = hash_bytes((const uint8_t*)&vp_ucode[pc * 4], 16, h); if (vp_ucode[pc * 4 + 3] & 1) break; }
        hash = h;
    }
    return hash;
}
std::unordered_map<uint64_t, const GlProgram*> g_prog_by_hash;   // (null: one that couldn't be made)
const GlProgram* program_now(const FpNow& f, int nout) {
    const FpWays w = ways_now(f.units);
    uint64_t key = mix64(mix64(vp_hash(), f.hash), (uint64_t)w.signs << 48 | (uint64_t)w.cube << 32 | (uint64_t)w.shadow << 16 | (uint64_t)(w.alpha & 0xF) << 11 | (uint64_t)(w.alpha != 0) << 15
                         | (uint64_t)w.zout << 10 | (uint64_t)w.bounds << 9 | (uint64_t)w.r32out << 8 | (uint64_t)w.parted << 7 | (uint64_t)nout);
    auto it = g_prog_by_hash.find(key);
    if (it != g_prog_by_hash.end()) return it->second;
    const GlProgram* gp = program_for(load_fp(), nout, w);
    g_prog_by_hash[key] = gp;
    return gp;
}

// Kept meshes' bytes lie together in a few big buffers. A buffer to each array is one or two memory mappings each on
// Android, and a process may only have 65530: inFAMOUS's city reached that (the driver's mmap fails, then the app's).
// A piece given back can still be read by draws the GPU hasn't done, so it's used again only once a fence set after
// it was given back has passed; and so what's written is always memory the GPU isn't reading, and needs no waiting.
struct Piece { int slab = -1; uint32_t off = 0, size = 0; };
struct Slab { Memory mem; uint32_t size = 0; std::map<uint32_t, uint32_t> free; };   // free: offset -> bytes
constexpr uint32_t SLAB_BYTES = 8u << 20;
std::vector<Slab> g_slabs;
struct Retired { GLsync fence = nullptr; std::vector<Piece> pieces; };
std::vector<Piece> g_retiring;      // given back since the last fence
std::vector<Retired> g_retired;     // oldest first
Piece piece_new(const void* data, uint32_t bytes) {
    Piece p;
    p.size = (std::max(bytes, 1u) + 63) & ~63u;
    for (size_t k = 0; k < g_slabs.size() && p.slab < 0; ++k) {
        Slab& sl = g_slabs[k];
        for (auto it = sl.free.begin(); it != sl.free.end(); ++it) {
            if (it->second < p.size) continue;
            uint32_t off = it->first, left = it->second - p.size;
            sl.free.erase(it);
            if (left) sl.free[off + p.size] = left;
            p.slab = (int)k; p.off = off;
            break;
        }
    }
    if (p.slab < 0) {
        Slab sl;
        sl.size = std::max(SLAB_BYTES, p.size);
        sl.mem = memory_new(sl.size, GL_STATIC_DRAW);
        if (sl.size > p.size) sl.free[p.size] = sl.size - p.size;
        p.slab = (int)g_slabs.size(); p.off = 0;
        g_slabs.push_back(std::move(sl));
    }
    if (bytes) memory_write(g_slabs[p.slab].mem, p.off, data, bytes);
    return p;
}
void piece_give_back(Piece& p) { if (p.slab >= 0) g_retiring.push_back(p); p = Piece{}; }
void piece_free(const Piece& p) {
    auto& fr = g_slabs[p.slab].free;
    auto it = fr.emplace(p.off, p.size).first;
    auto next = std::next(it);
    if (next != fr.end() && it->first + it->second == next->first) { it->second += next->second; fr.erase(next); }
    if (it != fr.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second == it->first) { prev->second += it->second; fr.erase(it); }
    }
}
// once a frame: what the GPU has finished with can be used again
void pieces_frame() {
    size_t done = 0;
    for (; done < g_retired.size(); ++done) {
        GLenum r = glClientWaitSync(g_retired[done].fence, 0, 0);
        if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) break;
        glDeleteSync(g_retired[done].fence);
        for (const Piece& p : g_retired[done].pieces) piece_free(p);
    }
    g_retired.erase(g_retired.begin(), g_retired.begin() + (ptrdiff_t)done);
    if (g_retiring.empty()) return;
    Retired r;
    r.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!r.fence) return;   // (kept for the next frame)
    r.pieces.swap(g_retiring);
    g_retired.push_back(std::move(r));
}
// Now and then: big buffers that have had nothing in them since the last look go (the last of them; the pieces name them by number)
void slabs_frame() {
    if (g_frame % 256) return;
    auto empty = [](const Slab& sl) { return sl.free.size() == 1 && sl.free.begin()->second == sl.size; };
    while (g_slabs.size() > 1 && empty(g_slabs.back()) && empty(g_slabs[g_slabs.size() - 2])) {
        glDeleteBuffers(1, &g_slabs.back().mem.buf);   // (that closes it too)
        g_slabs.pop_back();
        gl_touched();
    }
}
size_t mesh_buffers() { return g_slabs.size(); }
uint64_t mesh_bytes() { uint64_t n = 0; for (const Slab& sl : g_slabs) n += sl.size; return n; }

struct MeshAttr {
    int a = 0;
    uint32_t src = 0, stride = 0, type = 0, size = 0, elem = 0;   // the first vertex's bytes in memory; elem: bytes of each read
    Piece at;                // its vertices, in a slab
    uint64_t hash = 0, quick = 0;   // of all its bytes; of a few vertices' (hash_attr_quick)
};
struct Mesh {
    bool other = false;      // one the usual way doesn't draw (rsx_gl_draw does)
    GLuint vao = 0;
    Piece idx;               // its indices, in a slab
    uint32_t count = 0;      // indices (0: nothing to draw)
    uint32_t nverts = 0;
    GLenum itype = GL_UNSIGNED_SHORT;
    std::vector<MeshAttr> attrs;
    uint64_t used = 0;       // the frame it was last drawn in
    uint32_t seen = 0;       // how many frames it was drawn in
    uint64_t compared = 0;   // the frame its arrays were last compared with memory
    uint32_t same = 0;       // full comparisons in a row that found nothing changed
    // for a Batch: the triangles' corners and the positions, three numbers each, and the box round them
    std::vector<uint32_t> bidx;
    std::vector<float> bpos;
    float lo[3], hi[3];
};
std::unordered_map<uint64_t, Mesh> g_meshes;
uint64_t g_st_mesh_new = 0, g_st_mesh_sent = 0, g_st_kept_draws = 0, g_st_other_draws = 0;
size_t meshes_kept() { return g_meshes.size(); }

uint32_t attr_elem(uint32_t type, uint32_t size) {   // the bytes fetch_attrs reads of one vertex
    switch (type) {
    case 2: return 4 * size;
    case 1: case 3: case 5: return 2 * size;
    case 4: case 7: return size;
    case 6: return 4;
    }
    return 0;
}
uint64_t hash_attr(const MeshAttr& m, uint32_t n) {
    const uint8_t* p = PPUMEM + m.src;
    if (m.stride == m.elem) return hash_bytes(p, (size_t)n * m.elem, m.elem);
    uint64_t h = m.elem;
    if (m.elem == 12) for (uint32_t i = 0; i < n; ++i, p += m.stride) { uint64_t a; uint32_t b; memcpy(&a, p, 8); memcpy(&b, p + 8, 4); h = mix64(mix64(h, a), b); }
    else if (m.elem == 8) for (uint32_t i = 0; i < n; ++i, p += m.stride) { uint64_t a; memcpy(&a, p, 8); h = mix64(h, a); }
    else if (m.elem == 4) for (uint32_t i = 0; i < n; ++i, p += m.stride) { uint32_t a; memcpy(&a, p, 4); h = mix64(h, a); }
    else for (uint32_t i = 0; i < n; ++i, p += m.stride) h = hash_bytes(p, m.elem, h);
    return h;
}
// a few of the vertices: what later draws of a frame compare, after its first compared them all
uint64_t hash_attr_quick(const MeshAttr& m, uint32_t n) {
    const uint8_t* p = PPUMEM + m.src;
    uint64_t h = m.elem;
    if (n <= 8) { for (uint32_t i = 0; i < n; ++i) h = hash_bytes(p + (size_t)i * m.stride, m.elem, h); return h; }
    for (uint32_t k = 0; k < 8; ++k) h = hash_bytes(p + (size_t)((uint64_t)k * (n - 1) / 7) * m.stride, m.elem, h);
    return h;
}
// an attribute's vertices as GL takes them: the same values fetch_attrs gives, in the type they have in memory
// (byte order turned), and what glVertexAttribPointer is told
struct AttrForm { GLenum type; GLboolean norm; GLint size; uint32_t bytes; };
AttrForm attr_form(const MeshAttr& m) {
    switch (m.type) {
    case 2: return {GL_FLOAT, GL_FALSE, (GLint)m.size, 4 * m.size};
    case 1: return {GL_SHORT, GL_TRUE, (GLint)m.size, 2 * m.size};
    case 3: return {GL_HALF_FLOAT, GL_FALSE, (GLint)m.size, 2 * m.size};
    case 4: return {GL_UNSIGNED_BYTE, GL_TRUE, (GLint)m.size, m.size};
    case 5: return {GL_SHORT, GL_FALSE, (GLint)m.size, 2 * m.size};
    case 7: return {GL_UNSIGNED_BYTE, GL_FALSE, (GLint)m.size, m.size};
    default: return {GL_FLOAT, GL_FALSE, 3, 12};   // 6: three packed numbers, as floats
    }
}
// (the mesh's vertex array is the one bound)
void send_attr(MeshAttr& m, uint32_t n) {
    static std::vector<uint8_t> out;
    AttrForm f = attr_form(m);
    // (GL wants each vertex at a multiple of its type's size: the bytes go 4 to a vertex at least)
    uint32_t step = (f.bytes + 3) & ~3u;
    out.assign((size_t)n * step, 0);
    const uint8_t* p = PPUMEM + m.src;
    for (uint32_t i = 0; i < n; ++i, p += m.stride) {
        uint8_t* d = &out[(size_t)i * step];
        switch (m.type) {
        case 2: for (uint32_t c = 0; c < m.size; ++c) { uint32_t w; memcpy(&w, p + 4 * c, 4); w = __builtin_bswap32(w); memcpy(d + 4 * c, &w, 4); } break;
        case 1: case 3: case 5: for (uint32_t c = 0; c < m.size; ++c) { d[2 * c] = p[2 * c + 1]; d[2 * c + 1] = p[2 * c]; } break;
        case 4: case 7: memcpy(d, p, m.size); break;
        default: {
            uint32_t w = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
            auto sx = [](uint32_t x, int bits) { int32_t s = (int32_t)(x << (32 - bits)) >> (32 - bits); return (float)s / (float)((1 << (bits - 1)) - 1); };
            float v[3] = {sx(w & 0x7FF, 11), sx((w >> 11) & 0x7FF, 11), sx(w >> 22, 10)};
            memcpy(d, v, 12);
        }
        }
    }
    piece_give_back(m.at);
    m.at = piece_new(out.data(), (uint32_t)out.size());
    glBindBuffer(GL_ARRAY_BUFFER, g_slabs[m.at.slab].mem.buf);
    glVertexAttribPointer((GLuint)m.a, f.size, f.type, f.norm, (GLsizei)step, (const void*)(uintptr_t)m.at.off);
    ++g_st_mesh_sent;
}

// what the draw being collected is made of, hashed: the index data (its bytes) and where each array comes from
uint64_t mesh_key(const GlProgram& gp) {
    uint64_t h = mix64(prim, gp.inputs);
    for (size_t k = 0; k < draw_first.size(); ++k) h = mix64(h, (uint64_t)draw_first[k] << 32 | draw_count[k]);
    if (!idx_first.empty()) {
        uint32_t ia = R(0x181C), id = R(0x1820);
        uint32_t ea = ea_of(ia, id & 1 ? 1 : 0);
        bool u16 = ((id >> 4) & 15) == 1;
        h = mix64(h, (uint64_t)u16 << 40 | (uint64_t)(R(0x1DAC) & 1) << 32 | R(0x1DB0));
        for (size_t k = 0; k < idx_first.size(); ++k) {
            h = mix64(h, 0x1DC0000000000000ull | idx_count[k]);
            h = hash_bytes(PPUMEM + ea + (u16 ? 2 : 4) * idx_first[k], (size_t)(u16 ? 2 : 4) * idx_count[k], h);
        }
    }
    uint32_t base_off = R(0x1738), base_idx = R(0x173C), freq_op = R(0x1FC0);
    h = mix64(h, (uint64_t)base_off << 32 | base_idx);
    for (int a = 0; a < 16; ++a)
        if (gp.inputs & (1u << a)) h = mix64(h, (uint64_t)R(0x1740 + 4 * a) << 32 | R(0x1680 + 4 * a) | (uint64_t)((freq_op >> a) & 1) << 63);
    return h;
}

void triangulate(const std::vector<uint32_t>& in, std::vector<uint32_t>& out);
// the index list of the draw being collected, as flush_draw makes it (pieces that follow on from each other joined)
void draw_indices(std::vector<uint32_t>& idx) {
    idx.clear();
    for (size_t k = 0; k < draw_first.size(); ++k) {
        if (k && draw_first[k] != draw_first[k - 1] + draw_count[k - 1]) idx.push_back(RSX_RESTART);
        for (uint32_t i = 0; i < draw_count[k]; ++i) idx.push_back(draw_first[k] + i);
    }
    if (!idx_first.empty()) {
        uint32_t ia = R(0x181C), id = R(0x1820);
        uint32_t ea = ea_of(ia, id & 1 ? 1 : 0);
        bool u16 = ((id >> 4) & 15) == 1;
        bool restart = R(0x1DAC) & 1;
        uint32_t rindex = R(0x1DB0);
        for (size_t k = 0; k < idx_first.size(); ++k) {
            if (!idx.empty() && !(k && idx_first[k] == idx_first[k - 1] + idx_count[k - 1])) idx.push_back(RSX_RESTART);
            for (uint32_t i = 0; i < idx_count[k]; ++i) {
                uint32_t j = idx_first[k] + i, v;
                if (u16) { uint16_t w; memcpy(&w, PPUMEM + ea + 2 * j, 2); v = __builtin_bswap16(w); }
                else { memcpy(&v, PPUMEM + ea + 4 * j, 4); v = __builtin_bswap32(v); }
                idx.push_back(restart && v == rindex ? RSX_RESTART : v);
            }
        }
    }
}
void make_mesh(Mesh& m, const GlProgram& gp) {
    Spent spent(SP_MESH);
    ++g_st_mesh_new;
    gl_touched();
    std::vector<uint32_t> idx;
    draw_indices(idx);
    uint32_t lo = UINT32_MAX, hi = 0, count = 0;
    for (uint32_t v : idx) if (v != RSX_RESTART) { lo = std::min(lo, v); hi = std::max(hi, v); ++count; }
    if (!count) return;                                                        // (nothing: count stays 0)
    if (!((uint64_t)hi - lo < (uint64_t)count * 4 + 1024)) { m.other = true; return; }   // (scattered vertices)
    m.nverts = hi - lo + 1;
    for (uint32_t& v : idx) if (v != RSX_RESTART) v -= lo;
    std::vector<uint32_t> tri;
    triangulate(idx, tri);
    if (tri.empty()) return;
    // the arrays
    uint32_t base_off = R(0x1738), base_idx = R(0x173C);
    for (int a = 0; a < 16; ++a) {
        if (!(gp.inputs & (1u << a))) continue;
        uint32_t fmtw = R(0x1740 + 4 * a), off = R(0x1680 + 4 * a);
        uint32_t type = fmtw & 15, size = (fmtw >> 4) & 15, stride = (fmtw >> 8) & 0xFF, freq = fmtw >> 16;
        if (!size) continue;   // not an array: the attribute's constant
        if (size > 4 || stride == 0 || freq > 1 || type < 1 || type > 7) { m.other = true; return; }
        uint32_t loc = off >> 31;
        uint32_t start = (off & 0x7FFFFFFF) + base_off + base_idx * stride;
        MeshAttr at;
        at.a = a; at.stride = stride; at.type = type; at.size = size; at.elem = attr_elem(type, size);
        if (loc == 0) at.src = ea_of(start, 0) + lo * stride;
        else {
            at.src = ea_of(start + lo * stride, 1);
            // (main memory is mapped in pieces: the vertices have to lie in a row)
            if (ea_of(start + hi * stride, 1) - at.src != (hi - lo) * stride) { m.other = true; return; }
        }
        m.attrs.push_back(at);
    }
    glGenVertexArrays(1, &m.vao);
    glBindVertexArray(m.vao);
    if (m.nverts <= 65536) {
        std::vector<uint16_t> t16(tri.begin(), tri.end());
        m.idx = piece_new(t16.data(), (uint32_t)(t16.size() * 2));
        m.itype = GL_UNSIGNED_SHORT;
    } else {
        m.idx = piece_new(tri.data(), (uint32_t)(tri.size() * 4));
        m.itype = GL_UNSIGNED_INT;
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_slabs[m.idx.slab].mem.buf);
    for (MeshAttr& at : m.attrs) {
        at.hash = hash_attr(at, m.nverts);
        at.quick = hash_attr_quick(at, m.nverts);
        send_attr(at, m.nverts);
        glEnableVertexAttribArray((GLuint)at.a);
    }
    m.count = (uint32_t)tri.size();
    if (gp.moves >= 0) m.bidx.swap(tri);
}
void drop_mesh(Mesh& m) {
    if (m.vao) glDeleteVertexArrays(1, &m.vao);
    piece_give_back(m.idx);
    for (MeshAttr& at : m.attrs) piece_give_back(at.at);
}
// Now and then the kept meshes are looked through: those not drawn for 300 frames go, and after a few frames already those
// that were only ever drawn in one or two. inFAMOUS makes up to 400 meshes a picture that never come back (their indices
// are new every time); kept as long as the rest they came to 95,000 vertex arrays and over a gigabyte, the phone's driver
// ran out of memory (its error 0505) in the scene where huge stretched shapes were seen.
void forget_old_meshes() {
    pieces_frame();
    slabs_frame();
    forget_old_textures();
    if (g_frame % 16) return;
    bool any = false;
    for (auto it = g_meshes.begin(); it != g_meshes.end();) {
        if (it->second.used + (it->second.seen <= 2 ? 8 : 300) < g_frame) { drop_mesh(it->second); it = g_meshes.erase(it); any = true; }
        else ++it;
    }
    if (any) gl_touched();
}

// what GL was last told (valid while g_now_ok)
struct GlNow {
    GLuint prog = 0, vao = 0, fbo = 0, tex[16] = {};
    GLenum bufs[4] = {};
    int nbufs = 0, active = -1;
    uint32_t W = 0, H = 0;
    int sc[4] = {};
    int depth = -1;          // 0 off, else on with:
    uint32_t dfunc = 0, dmask = 2;
    int blend = -1;
    uint32_t bsf = 0, bdf = 0, beq = 0, bkc = 0;
    uint32_t cmask = ~0u, front = 0;
    int cull = -1;
    uint32_t cface = 0;
    V4 cattr[16];
    bool cattr_ok[16] = {};
} g_now;

// the render targets found for the surface registers as they are (once a frame, and when a target was made since)
struct TargetsNow { uint32_t regs[18] = {}; uint64_t frame = 0, gen = 0; bool ok = false; Targets t; } g_tn;
// a unit's texture, found for its registers as they are
struct UnitNow { uint32_t regs[7] = {}; uint64_t frame = 0, gen = 0; GLuint tex = 0; bool depth = false; float scale[4] = {}; } g_un[16];

}  // namespace

namespace { void give_stencil(bool has_stencil); }
std::atomic<int> g_rsx_dump{0};   // desktop: 1, the next frame is to be written out (each draw, each pass)
static bool g_dumping = false;
static std::string dump_dir() { const char* d = getenv("KILN_RSX_DUMP_DIR"); return d ? d : "."; }

// ---- draws whose arrays go forward once every few vertices (particles: a corner's numbers in one array, the
// particle's own in others that move on every fourth vertex). GL has no such thing for one draw, and they're new every
// picture, so nothing of them is kept: their vertices are written out for the one draw.
namespace {
GLuint g_ring_vao = 0;
bool steps_slowly(const GlProgram& gp) {
    for (uint32_t in = gp.inputs; in; in &= in - 1) { uint32_t f = R(0x1740 + 4 * __builtin_ctz(in)); if ((f >> 4 & 15) && f >> 16 > 1) return true; }
    return false;
}
// the draw as a mesh for once (its vertex array is g_ring_vao); false: one for rsx_gl_draw
bool ring_mesh(Mesh& m, const GlProgram& gp) {
    Spent spent(SP_ONCE);
    static std::vector<uint32_t> idx, tri;
    static std::vector<V4> v;
    draw_indices(idx);
    uint32_t lo = UINT32_MAX, hi = 0, count = 0;
    for (uint32_t i : idx) if (i != RSX_RESTART) { lo = std::min(lo, i); hi = std::max(hi, i); ++count; }
    m.count = 0;
    if (!count) return true;
    if (!((uint64_t)hi - lo < (uint64_t)count * 4 + 1024)) return false;
    const uint32_t n = hi - lo + 1;
    for (uint32_t& i : idx) if (i != RSX_RESTART) i -= lo;
    tri.clear();
    triangulate(idx, tri);
    if (tri.empty()) return true;
    v.clear();
    int arr[16], na = 0;
    for (int a = 0; a < 16; ++a) {
        if (!(gp.inputs & (1u << a)) || !((R(0x1740 + 4 * a) >> 4) & 15)) continue;
        arr[na++] = a;
        v.resize((size_t)n * na);
        fetch_attrs(a, nullptr, lo, n, &v[(size_t)n * (na - 1)]);
    }
    if (!g_ring_vao) glGenVertexArrays(1, &g_ring_vao);
    glBindVertexArray(g_ring_vao);
    g_now.vao = g_ring_vao;
    // its vertices, then its indices
    const uint32_t vbytes = (uint32_t)(v.size() * sizeof(V4)), ibytes = (uint32_t)(tri.size() * 4);
    uint32_t off;
    const Memory& mem = once_room(vbytes + ibytes, off);
    memory_write(mem, off, v.data(), vbytes);
    memory_write(mem, off + vbytes, tri.data(), ibytes);
    const GLuint buf = mem.buf;
    const uint32_t ioff = off + vbytes;
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    static GLuint ibuf = 0;
    if (ibuf != buf) { ibuf = buf; glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf); }
    static uint32_t on = 0;
    uint32_t want = 0;
    for (int k = 0; k < na; ++k) { want |= 1u << arr[k]; glVertexAttribPointer((GLuint)arr[k], 4, GL_FLOAT, GL_FALSE, 16, (const void*)(uintptr_t)(off + (size_t)k * n * 16)); }
    for (uint32_t d = on ^ want; d; d &= d - 1) { int a = __builtin_ctz(d); if (want >> a & 1) glEnableVertexAttribArray((GLuint)a); else glDisableVertexAttribArray((GLuint)a); }
    on = want;
    m.vao = g_ring_vao;
    m.idx.off = ioff;
    m.itype = GL_UNSIGNED_INT;
    m.nverts = n;
    m.count = (uint32_t)tri.size();
    return true;
}
}  // namespace

// ---- draws that only move positions by a matrix and make no colour (shadow maps, depth laid down first), gathered
// inFAMOUS draws its city into its shadow maps with 6,000 to 11,000 draws a picture, each a few triangles with a
// matrix of its own, and hardly anything else changes for thousands of them in a row. To GL each of them costs as much
// as a big one, on the processor and on the GPU. Here the positions are put through the matrix as the program would
// have done it, and the whole run is one draw. It ends where any other register changes, or anything else is drawn.
namespace {
struct Batch {
    bool open = false;
    uint64_t serial = 0;             // state_serial at its first draw: GL has been told that state
    GlProgram prog;
    GLuint vao = 0;
    std::vector<float> pos;          // four numbers each, as the vertex program gives them
    std::vector<uint32_t> idx;
    float sc[4];                     // what the scissor lets through: x0 y0 x1 y1
} g_batch;

const GlProgram* batch_prog() {
    GlProgram& p = g_batch.prog;
    if (p.prog) return &p;
    GLuint vs = compile(GL_VERTEX_SHADER, "#version 300 es\nprecision highp float;\nuniform vec4 u_vs, u_vo, u_fb;\nlayout(location=0) in vec4 p;\n"
        "void main() {\nvec2 sxy = p.xy * u_vs.xy + u_vo.xy * p.w;\nfloat z = p.z * u_vs.z + u_vo.z * p.w;\n"
        "if (u_fb.z > 0.5) z = clamp(z / p.w, 0.0, 1.0) * p.w;\ngl_Position = vec4(sxy / u_fb.xy * 2.0 - p.w, 2.0 * z - p.w, p.w);\n}\n");
    GLuint fs = compile(GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float;\nvoid main() {}\n");
    if (!vs || !fs) return nullptr;
    p.prog = glCreateProgram();
    glAttachShader(p.prog, vs); glAttachShader(p.prog, fs);
    glLinkProgram(p.prog);
    glDeleteShader(vs); glDeleteShader(fs);
    p.u_vs = glGetUniformLocation(p.prog, "u_vs"); p.u_vo = glGetUniformLocation(p.prog, "u_vo"); p.u_fb = glGetUniformLocation(p.prog, "u_fb");
    glGenVertexArrays(1, &g_batch.vao);
    glBindVertexArray(g_batch.vao);
    glEnableVertexAttribArray(0);
    gl_touched();
    return &p;
}
// what's gathered, drawn (the run goes on: GL's state stays as it is)
void batch_draw() {
    Batch& b = g_batch;
    if (b.idx.empty()) return;
    Spent spent(SP_BATCH);
    glUseProgram(b.prog.prog);
    glBindVertexArray(b.vao);
    const uint32_t vbytes = (uint32_t)(b.pos.size() * 4), ibytes = (uint32_t)(b.idx.size() * 4);
    uint32_t voff;
    const Memory& mem = once_room(vbytes + ibytes, voff);
    const uint32_t ioff = voff + vbytes;
    memory_write(mem, voff, b.pos.data(), vbytes);
    memory_write(mem, ioff, b.idx.data(), ibytes);
    glBindBuffer(GL_ARRAY_BUFFER, mem.buf);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (const void*)(uintptr_t)voff);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mem.buf);
    glDrawElements(GL_TRIANGLES, (GLsizei)b.idx.size(), GL_UNSIGNED_INT, (const void*)(uintptr_t)ioff);
    g_now.prog = b.prog.prog; g_now.vao = b.vao;
    b.pos.clear(); b.idx.clear();
    ++g_st_batches;
}
void batch_end() {
    if (!g_batch.open) return;
    batch_draw();
    g_batch.open = false;
}
void batch_positions(Mesh& m) {
    const MeshAttr& at = m.attrs[0];
    m.bpos.resize((size_t)m.nverts * 3);
    const uint8_t* p = PPUMEM + at.src;
    float* d = m.bpos.data();
    for (int k = 0; k < 3; ++k) { m.lo[k] = INFINITY; m.hi[k] = -INFINITY; }
    for (uint32_t i = 0; i < m.nverts; ++i, p += at.stride, d += 3) {
        d[0] = d[1] = d[2] = 0;
        uint32_t n = std::min(at.size, 3u);
        if (at.type == 2) for (uint32_t c = 0; c < n; ++c) { uint32_t w; memcpy(&w, p + 4 * c, 4); d[c] = f32(__builtin_bswap32(w)); }
        else for (uint32_t c = 0; c < n; ++c) {
            uint16_t w = (uint16_t)(p[2 * c] << 8 | p[2 * c + 1]);
            d[c] = at.type == 3 ? half_to_float(w) : at.type == 5 ? (float)(int16_t)w : std::max((float)(int16_t)w / 32767.f, -1.f);
        }
        for (int k = 0; k < 3; ++k) { m.lo[k] = std::min(m.lo[k], d[k]); m.hi[k] = std::max(m.hi[k], d[k]); }
    }
}
bool batch_takes(const GlProgram& gp, const Mesh& m) {
    if (gp.moves < 0 || m.bidx.empty() || m.attrs.size() != 1) return false;
    const MeshAttr& at = m.attrs[0];
    return (at.type == 2 || at.type == 3 || at.type == 5 || at.type == 1) && at.size <= 3;   // (w: 1)
}
void batch_add(const GlProgram& gp, Mesh& m) {
    Batch& b = g_batch;
    ++g_st_batched;
    if (m.bpos.empty()) batch_positions(m);
    const float* c = vp_const + gp.moves * 4;
    // where its box falls (a matrix with no perspective): off the scissor, or between the points pixels are tested at,
    // none of it can be seen
    if (c[3] == 0 && c[7] == 0 && c[11] == 0 && c[15] == 1) {
        const float s[2] = {f32(R(0xA30)), f32(R(0xA34))}, o[2] = {f32(R(0xA20)), f32(R(0xA24))};
        for (int k = 0; k < 2; ++k) {
            float mid = c[12 + k], half = 0;
            for (int j = 0; j < 3; ++j) { mid += c[4 * j + k] * (m.lo[j] + m.hi[j]) * 0.5f; half += std::fabs(c[4 * j + k]) * (m.hi[j] - m.lo[j]) * 0.5f; }
            float at = mid * s[k] + o[k], r = half * std::fabs(s[k]) + 0.0625f;
            if (at + r < b.sc[k] || at - r > b.sc[k + 2] || std::ceil(at - r - 0.5f) > std::floor(at + r - 0.5f)) { ++g_st_unseen; return; }
        }
    }
    const uint32_t base = (uint32_t)(b.pos.size() / 4), n = m.nverts;
    b.pos.resize(b.pos.size() + (size_t)n * 4);
    {
        typedef float F4 __attribute__((vector_size(16), aligned(4)));
        F4 c0, c1, c2, c3;
        memcpy(&c0, c, 16); memcpy(&c1, c + 4, 16); memcpy(&c2, c + 8, 16); memcpy(&c3, c + 12, 16);
        const float* __restrict p = m.bpos.data();
        float* __restrict d = &b.pos[(size_t)base * 4];
        for (uint32_t i = 0; i < n; ++i, p += 3, d += 4) { F4 v = p[1] * c1 + p[0] * c0 + p[2] * c2 + c3; memcpy(d, &v, 16); }
    }
    const size_t at = b.idx.size(), ni = m.bidx.size();
    b.idx.resize(at + ni);
    const uint32_t* __restrict q = m.bidx.data();
    uint32_t* __restrict e = &b.idx[at];
    for (size_t i = 0; i < ni; ++i) e[i] = q[i] + base;
    if (b.pos.size() > (2u << 20)) batch_draw();   // (8 MB)
}
}  // namespace

// GL told for the second part of a signed_blend draw (its alpha was dealt with in the first)
static void below_zero(const GlProgram& gp, uint32_t cm) {
    glUniform4f(gp.u_at, 0, (R(0x30C) & 0xFF) / 255.f, -1, 0);
    glBlendEquation((R(0x320) & 0xFFFF) == 0xF005 ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
    glColorMask((cm & 0x00010000) != 0, (cm & 0x00000100) != 0, (cm & 0x00000001) != 0, GL_FALSE);
}

bool rsx_gl_draw_kept() {
    static const bool off = getenv("KILN_RSX_GL_LOG") != nullptr || getenv("KILN_RSX_PLAIN") != nullptr;   // (desktop: the draw log, or comparing)
    if (off || g_dumping) { batch_end(); return false; }
    if (g_batch.open && g_batch.serial != state_serial) batch_end();
    Surface s = surface();
    if (!s.w || !s.h || s.swizzled) return true;
    bool depth_test = R(0xA74) != 0, depth_write = R(0xA70) != 0;
    bool want_depth = depth_test || depth_write || (R(0x328) & 1);
    // the targets
    {
        static const uint32_t rg[17] = {0x200, 0x204, 0x208, 0x20C, 0x210, 0x214, 0x218, 0x21C, 0x220, 0x22C, 0x280, 0x284, 0x288, 0x28C, 0x18C, 0x194, 0x198};
        uint32_t now[18];
        for (int k = 0; k < 17; ++k) now[k] = R(rg[k]);
        now[17] = (R(0x1B4) & 15) | (R(0x1B8) & 15) << 4 | (uint32_t)want_depth << 8;
        if (g_tn.frame != g_frame || g_tn.gen != g_surf_gen || memcmp(now, g_tn.regs, sizeof now)) {
            memcpy(g_tn.regs, now, sizeof now);
            g_tn.ok = find_targets(s, want_depth, g_tn.t);
            g_tn.frame = g_frame; g_tn.gen = g_surf_gen;   // (after: finding them can make one)
        }
        if (!g_tn.ok) return true;
    }
    const Targets& tg = g_tn.t;
    bool has_depth = s.zpitch != 0;
    static FpNow fp;
    scan_fp(fp);
    const GlProgram* gp = program_now(fp, tg.ncolor || alpha_now() ? std::max(tg.ncolor, 1) : 0);   // (only depth: no colour made)
    if (!gp) return true;
    // the mesh
    Mesh* mp;
    const bool once = steps_slowly(*gp);
    if (once) {
        static Mesh ring;
        batch_end();
        mp = &ring;
        if (!ring_mesh(ring, *gp)) { ++g_st_other_draws; return false; }
    } else {
        uint64_t key = mesh_key(*gp);
        auto it = g_meshes.find(key);
        if (it == g_meshes.end()) { it = g_meshes.emplace(key, Mesh{}).first; make_mesh(it->second, *gp); }
        mp = &it->second;
    }
    Mesh& m = *mp;
    if (m.used != g_frame) { m.used = g_frame; ++m.seen; }
    if (m.other) { ++g_st_other_draws; batch_end(); return false; }
    if (!m.count) return true;
    // its arrays against memory: all of their bytes at the first draw of a frame; at later ones a few vertices, and
    // all again if those differ (a game can't safely change vertices the RSX may still be drawing from, but the check
    // costs little)
    // Arrays that have long stayed the same (the city's: nearly all of them) are compared in full only now and then
    bool some = m.compared == g_frame || (m.same >= LOOKS_SAME && (g_frame + m.vao) % LOOK_ALL_EVERY != 0), differs = false;
    for (MeshAttr& at : m.attrs) {
        if (some && hash_attr_quick(at, m.nverts) == at.quick) continue;
        uint64_t h = hash_attr(at, m.nverts);
        differs |= h != at.hash;
        if (h != at.hash) {
            at.hash = h;
            glBindVertexArray(m.vao); g_now.vao = m.vao;
            send_attr(at, m.nverts);
        }
        at.quick = hash_attr_quick(at, m.nverts);
    }
    m.compared = g_frame;
    if (differs) { m.same = 0; m.bpos.clear(); } else if (!some) ++m.same;
    // one that only moves positions: into the run it belongs to; the first of a run sets GL's state up as any draw does
    bool opens = false;
    if (batch_takes(*gp, m)) {
        if (g_batch.open) {
            batch_add(*gp, m);
            tris += m.count / 3;
            ++g_st_kept_draws;
            stats();
            return true;
        }
        opens = batch_prog() != nullptr;
    } else batch_end();
    const GlProgram* const own = gp;
    if (opens) gp = batch_prog();
    const GLuint vao = opens ? g_batch.vao : m.vao;
    // the textures
    float ts[64] = {};
    GLuint tex[16] = {};
    for (int u = 0; u < 16; ++u) {
        if (!(gp->units & (1u << u))) continue;
        uint32_t b = 0x1A00 + 0x20 * u;
        uint32_t now[7] = {R(b), R(b + 4), R(b + 8), R(b + 0xC), R(b + 0x10), R(b + 0x18), R(0x1840 + 4 * u)};
        UnitNow& un = g_un[u];
        bool look = un.frame != g_frame || un.gen != g_surf_gen || memcmp(now, un.regs, sizeof now);
        if (look) { Tex t = tex_state(u); un.depth = t.linear && !t.cube && g_depths.count(t.ea); }
        if (un.depth) { pack_depth_units(1u << u); look = look || un.gen != g_surf_gen; }
        if (look) {
            memcpy(un.regs, now, sizeof now);
            uint64_t params;
            un.tex = find_texture(u, un.scale, params);
            un.frame = g_frame; un.gen = g_surf_gen;
            if (params) {
                auto pit = g_tex_params.find(un.tex);
                if (pit == g_tex_params.end() || pit->second != params) {
                    gl_touched();
                    glActiveTexture(GL_TEXTURE0 + u);
                    const GLenum target = cube_unit(u) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
                    glBindTexture(target, un.tex);
                    give_tex_params(target, un.tex, params);
                }
            }
        }
        tex[u] = un.tex;
        memcpy(&ts[u * 4], un.scale, 16);
    }
    uint32_t units = gp->units;
    if (gp->bunit >= 0) {
        GlDepth& d = g_depths[s.depth_ea];
        pack_depth(d);
        tex[gp->bunit] = d.packed;
        units |= 1u << gp->bunit;
    }
    // the scissor (an empty one: nothing drawn)
    uint32_t sch = R(0x8C0), scv = R(0x8C4);
    int cx0 = std::max<int>(s.x, sch & 0xFFFF), cx1 = std::min<int>(s.x + s.w, (sch & 0xFFFF) + (sch >> 16));
    int cy0 = std::max<int>(s.y, scv & 0xFFFF), cy1 = std::min<int>(s.y + s.h, (scv & 0xFFFF) + (scv >> 16));
    if (!(sch >> 16)) { cx0 = s.x; cx1 = s.x + s.w; }
    if (!(scv >> 16)) { cy0 = s.y; cy1 = s.y + s.h; }
    if (cx1 <= cx0 || cy1 <= cy0) return true;

    // ---- GL told what differs
    GlNow& n = g_now;
    bool all = !g_now_ok;
    if (all) {
        n = GlNow{};
        glEnable(GL_SCISSOR_TEST);
        if (g_depth_clamp) glEnable(0x864F);   // DEPTH_CLAMP_EXT: depth clamped, not clipped (skies just past far)
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vc_ubo);
        // desktop: KILN_RSX_NO_PIXELS draws no pixels, so a software GL's rasterising doesn't hide what the rest costs
        static const bool no_pixels = getenv("KILN_RSX_NO_PIXELS") != nullptr;
        if (no_pixels) glEnable(GL_RASTERIZER_DISCARD);
        g_now_ok = true;
    }
    if (all || n.fbo != tg.fbo || n.nbufs != tg.nbufs || memcmp(n.bufs, tg.bufs, sizeof n.bufs)) {
        glBindFramebuffer(GL_FRAMEBUFFER, tg.fbo);
        glDrawBuffers(tg.nbufs, tg.bufs);
        n.fbo = tg.fbo; n.nbufs = tg.nbufs; memcpy(n.bufs, tg.bufs, sizeof n.bufs);
    }
    if (all || n.W != tg.W || n.H != tg.H) { glViewport(0, 0, tg.W, tg.H); n.W = tg.W; n.H = tg.H; }
    if (all || n.prog != gp->prog) { glUseProgram(gp->prog); n.prog = gp->prog; }
    if (all || n.vao != vao) { glBindVertexArray(vao); n.vao = vao; }
    for (int u = 0; u < 16; ++u) {
        if (!(units & (1u << u)) || (!all && n.tex[u] == tex[u])) continue;
        if (n.active != u) { glActiveTexture(GL_TEXTURE0 + u); n.active = u; }
        glBindTexture(gp->cube & (1u << u) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, tex[u]);
        n.tex[u] = tex[u];
    }
    // attributes that aren't arrays: their constants
    for (int a = 0; a < 16; ++a) {
        if (!(gp->inputs & (1u << a)) || ((R(0x1740 + 4 * a) >> 4) & 15)) continue;
        const V4& v = attr_const[a];
        if (n.cattr_ok[a] && !memcmp(&n.cattr[a], &v, sizeof v)) continue;
        glVertexAttrib4f((GLuint)a, v.x, v.y, v.z, v.w);
        n.cattr[a] = v; n.cattr_ok[a] = true;
    }
    // uniforms
    if (!opens) give_vp_consts(*gp);
    {
        bool k = gp->known;
        float vs[4] = {f32(R(0xA30)), f32(R(0xA34)), f32(R(0xA38)), f32(R(0xA3C))}, vo[4] = {f32(R(0xA20)), f32(R(0xA24)), f32(R(0xA28)), f32(R(0xA2C))};
        float fb[4] = {(float)tg.W, (float)tg.H, (!g_depth_clamp && has_depth) ? 1.f : 0.f, 0};
        float at[4] = {0, (R(0x30C) & 0xFF) / 255.f, 1, 0};
        if (!k || memcmp(vs, gp->c_vs, 16)) { glUniform4fv(gp->u_vs, 1, vs); memcpy(gp->c_vs, vs, 16); }
        if (!k || memcmp(vo, gp->c_vo, 16)) { glUniform4fv(gp->u_vo, 1, vo); memcpy(gp->c_vo, vo, 16); }
        if (!k || memcmp(fb, gp->c_fb, 16)) { glUniform4fv(gp->u_fb, 1, fb); memcpy(gp->c_fb, fb, 16); }
        if (!k || memcmp(at, gp->c_at, 16)) { glUniform4fv(gp->u_at, 1, at); memcpy(gp->c_at, at, 16); }
        if (gp->bunit >= 0) {
            float bd[2] = {f32(R(0x384)), f32(R(0x388))};
            if (!k || memcmp(bd, gp->c_bd, 8)) { glUniform2fv(gp->u_bd, 1, bd); memcpy(gp->c_bd, bd, 8); }
        }
        if (gp->u_ts >= 0 && (!k || memcmp(ts, gp->c_ts, sizeof ts))) { glUniform4fv(gp->u_ts, 16, ts); memcpy(gp->c_ts, ts, sizeof ts); }
        if (gp->u_fc >= 0 && fp.nconst) {
            size_t nf = (size_t)fp.nconst * 4;
            if (!k || gp->c_fc.size() != nf || memcmp(gp->c_fc.data(), fp.consts, nf * 4)) {
                glUniform4fv(gp->u_fc, fp.nconst, fp.consts);
                gp->c_fc.assign(fp.consts, fp.consts + nf);
            }
        }
        gp->known = true;
    }
    // fixed-function state
    int sc[4] = {cx0, cy0, cx1 - cx0, cy1 - cy0};
    if (all || memcmp(sc, n.sc, sizeof sc)) { glScissor(sc[0], sc[1], sc[2], sc[3]); memcpy(n.sc, sc, sizeof sc); }
    if (has_depth && (depth_test || depth_write)) {
        uint32_t f = R(0xA6C);
        uint32_t func = depth_test ? (f >= 0x200 && f <= 0x207 ? f : GL_ALWAYS) : GL_ALWAYS;
        if (n.depth != 1) { glEnable(GL_DEPTH_TEST); n.depth = 1; }
        if (n.dfunc != func) { glDepthFunc(func); n.dfunc = func; }
        if (n.dmask != (uint32_t)depth_write) { glDepthMask(depth_write ? GL_TRUE : GL_FALSE); n.dmask = depth_write; }
    } else if (n.depth != 0) { glDisable(GL_DEPTH_TEST); n.depth = 0; }
    give_stencil(has_depth);
    auto factor = [](uint32_t f) -> GLenum {
        switch (f) {
        case 0: case 1: case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: case 0x305: case 0x306: case 0x307: case 0x308:
        case 0x8001: case 0x8002: case 0x8003: case 0x8004: return f;
        }
        return GL_ONE;
    };
    auto equation = [](uint32_t e) -> GLenum { return e == 0xF005 ? 0x800B : e == 0x800A || e == 0x800B || e == 0x8007 || e == 0x8008 ? e : GL_FUNC_ADD; };
    if (R(0x310) & 1) {
        uint32_t sf = R(0x314), df = R(0x318), eq = R(0x320), kc = R(0x31C);
        if (n.blend != 1) { glEnable(GL_BLEND); n.blend = 1; }
        if (all || n.bsf != sf || n.bdf != df) { glBlendFuncSeparate(factor(sf & 0xFFFF), factor(df & 0xFFFF), factor(sf >> 16), factor(df >> 16)); n.bsf = sf; n.bdf = df; }
        if (all || n.beq != eq) { glBlendEquationSeparate(equation(eq & 0xFFFF), equation(eq >> 16)); n.beq = eq; }
        if (all || n.bkc != kc) { glBlendColor(((kc >> 16) & 0xFF) / 255.f, ((kc >> 8) & 0xFF) / 255.f, (kc & 0xFF) / 255.f, (kc >> 24) / 255.f); n.bkc = kc; }
    } else if (n.blend != 0) { glDisable(GL_BLEND); n.blend = 0; }
    uint32_t cm = R(0x324) & 0x01010101;
    if (all || n.cmask != cm) { glColorMask((cm & 0x00010000) != 0, (cm & 0x00000100) != 0, (cm & 0x00000001) != 0, (cm & 0x01000000) != 0); n.cmask = cm; }
    // facing: see the comment at raster_clipped (rsx_soft.cpp); window y is memory's row here, so the RSX's
    // clockwise front is GL's counter-clockwise
    uint32_t front = R(0x1834) == 0x900 ? GL_CCW : GL_CW;
    if (all || n.front != front) { glFrontFace(front); n.front = front; }
    if (R(0x183C)) {
        uint32_t face = R(0x1830);
        uint32_t gf = face == 0x404 ? GL_FRONT : face == 0x408 ? GL_FRONT_AND_BACK : GL_BACK;
        if (n.cull != 1) { glEnable(GL_CULL_FACE); n.cull = 1; }
        if (all || n.cface != gf) { glCullFace(gf); n.cface = gf; }
    } else if (n.cull != 0) { glDisable(GL_CULL_FACE); n.cull = 0; }
    if (has_depth && (depth_write || ((R(0x328) & 1) && ((R(0x32C) | R(0x34C)) & 0xFF)))) depth_written(s.depth_ea);
    if (opens) {
        g_batch.open = true; g_batch.serial = state_serial;
        g_batch.sc[0] = (float)cx0; g_batch.sc[1] = (float)cy0; g_batch.sc[2] = (float)cx1; g_batch.sc[3] = (float)cy1;
        batch_add(*own, m);
    } else {
        Spent spent(SP_DRAW);
        glDrawElements(GL_TRIANGLES, (GLsizei)m.count, m.itype, (const void*)(uintptr_t)m.idx.off);
        if (signed_blend()) {   // what's below 0
            below_zero(*gp, cm);
            glDrawElements(GL_TRIANGLES, (GLsizei)m.count, m.itype, (const void*)(uintptr_t)m.idx.off);
            gp->c_at[2] = -1;   // (what it was told last; and GL's equation and mask are set again by the next draw)
            n.beq = ~0u; n.cmask = ~0u;
        }
    }
    tris += m.count / 3;
    ++g_st_kept_draws;
    stats();
    return true;
}

namespace {
// the stencil test as the registers say (front faces' at 0x328, back faces' at 0x348 when it's two-sided); the RSX's
// numbers for comparisons and operations are GL's
void give_stencil(bool has_stencil) {
    static const uint32_t rg[16] = {0x328, 0x32C, 0x330, 0x334, 0x338, 0x33C, 0x340, 0x344, 0x348, 0x34C, 0x350, 0x354, 0x358, 0x35C, 0x360, 0x364};
    static uint32_t have[17];
    uint32_t now[17];
    now[16] = has_stencil && (R(0x328) & 1);
    if (!now[16]) for (int k = 0; k < 16; ++k) now[k] = 0;   // (off: what the rest say doesn't matter)
    else for (int k = 0; k < 16; ++k) now[k] = R(rg[k]);
    if (g_stencil_ok && !memcmp(now, have, sizeof now)) return;
    memcpy(have, now, sizeof now);
    g_stencil_ok = true;
    if (!now[16]) { glDisable(GL_STENCIL_TEST); return; }
    auto func = [](uint32_t f) -> GLenum { return f >= 0x200 && f <= 0x207 ? f : GL_ALWAYS; };
    auto op = [](uint32_t o) -> GLenum {
        switch (o) { case 0: case 1: case 0x1E00: case 0x1E01: case 0x1E02: case 0x1E03: case 0x150A: case 0x8507: case 0x8508: return o == 1 ? GL_KEEP : o; }
        return GL_KEEP;
    };
    glEnable(GL_STENCIL_TEST);
    for (int b = 0; b < 2; ++b) {
        const uint32_t* q = now + (b && (now[8] & 1) ? 8 : 0);
        GLenum face = b ? GL_BACK : GL_FRONT;
        glStencilMaskSeparate(face, q[1] & 0xFF);
        glStencilFuncSeparate(face, func(q[2]), (GLint)(q[3] & 0xFF), q[4] & 0xFF);
        glStencilOpSeparate(face, op(q[5]), op(q[6]), op(q[7]));
    }
}
}  // namespace

bool rsx_gl_active() {
    if (g_state == 0) {
        static const bool soft = getenv("KILN_RSX_SOFT") != nullptr;   // desktop: the software renderer
        if (soft) { g_state = -1; return false; }
        // only the RSX thread starts it (the context is that thread's)
        static std::atomic<bool> tried{false};
        if (tried.exchange(true)) return false;
        g_state = init() ? 1 : -1;
        if (g_state < 0) log("RSX: no OpenGL ES; drawing in software");
    }
    return g_state > 0;
}

// a frame written out: each draw's state in draws.txt, each program once, and the colour target after every pass
static uint32_t dump_ea = 0;
static int dump_n = 0;
static void dump_target(const char* why) {
    if (!dump_ea) return;
    auto it = g_surfs.find(dump_ea);
    if (it == g_surfs.end()) return;
    GlSurface& g = it->second;
    std::vector<uint8_t> px((size_t)g.w * g.h * 4);
    GLuint f; glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.tex, 0);
    glReadPixels(0, 0, g.w, g.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glDeleteFramebuffers(1, &f);
    if (FILE* o = fopen(fmt("%s/p%03d_%08X_%ux%u_%s.rgba", dump_dir().c_str(), dump_n++, dump_ea, g.w, g.h, why).c_str(), "wb")) { fwrite(px.data(), 1, px.size(), o); fclose(o); }
}
static void dump_draw(const GlProgram& gp, const FpProgram& fp, const Surface& s, int ncolor, uint32_t ntri) {
    static FILE* o = nullptr; static std::string od; static uint64_t of = 0;
    if (!o || od != dump_dir() || of != g_frame) { if (o) fclose(o); od = dump_dir(); of = g_frame; o = fopen((od + "/draws.txt").c_str(), "w"); }
    static uint32_t ea = 0, k = 0;
    if (ea != s.color_ea) { dump_target("pass"); ea = s.color_ea; }
    dump_ea = s.color_ea;
    std::string t = fmt("%u prog %u tris %u -> %08X %ux%u+%u+%u pitch %u fmt %u n%d z %08X | ztest %u f %X write %u bounds %u %g %g | blend %u %08X %08X %08X cmask %08X | alpha %u %X %X | stencil %u m%X f%X r%X fm%X %X/%X/%X two %u | cull %u %X front %X | sc %08X %08X | vs %g %g %g %g vo %g %g %g %g |",
        k++, gp.prog, ntri, s.color_ea, s.w, s.h, s.x, s.y, s.pitch, s.fmt, ncolor, s.depth_ea, R(0xA74), R(0xA6C), R(0xA70), R(0x380), f32(R(0x384)), f32(R(0x388)),
        R(0x310), R(0x314), R(0x318), R(0x320), R(0x324), R(0x304), R(0x308), R(0x30C), R(0x328), R(0x32C), R(0x330), R(0x334), R(0x338), R(0x33C), R(0x340), R(0x344), R(0x348),
        R(0x183C), R(0x1830), R(0x1834), R(0x8C0), R(0x8C4), f32(R(0xA30)), f32(R(0xA34)), f32(R(0xA38)), f32(R(0xA3C)), f32(R(0xA20)), f32(R(0xA24)), f32(R(0xA28)), f32(R(0xA2C)));
    for (int u = 0; u < 16; ++u)
        if (gp.units & (1u << u)) {
            Tex x = tex_state(u);
            t += fmt(" t%d:%08X %ux%u f%02X rm%X m%u c0 %08X flt %08X%s%s", u, x.ea, x.w, x.h, x.fmt, x.remap, x.mips, R(0x1A00 + 0x20 * u + 0xC), R(0x1A00 + 0x20 * u + 0x14), g_surfs.count(x.ea) ? " TARGET" : "", g_depths.count(x.ea) ? " DEPTH" : "");
        }
    if (gp.u_fc >= 0) { std::vector<float> fc; fp_split(fp, nullptr, &fc); t += " fc"; for (float v : fc) t += fmt(" %g", v); }
    if (o) { fprintf(o, "%s\n", t.c_str()); fflush(o); }
    std::string pf = fmt("%s/prog%u.txt", dump_dir().c_str(), gp.prog);
    if (FILE* q = fopen(pf.c_str(), "r")) fclose(q);
    else if (FILE* w = fopen(pf.c_str(), "w")) {
        GLuint sh[2]; GLsizei c = 0; glGetAttachedShaders(gp.prog, 2, &c, sh);
        for (int i = 0; i < c; ++i) { std::vector<char> b(200000); GLsizei n = 0; glGetShaderSource(sh[i], (GLsizei)b.size(), &n, b.data()); fwrite(b.data(), 1, n, w); fputs("\n========\n", w); }
        for (uint32_t x : fp.w) fprintf(w, "%08X ", x);
        fclose(w);
    }
}
// (small draws, the interface's mostly: their vertices, and the texture in unit 0 once)
static void dump_vertices(const std::vector<int>& arr, const std::vector<V4>& vb, uint32_t n) {
    if (FILE* o = fopen((dump_dir() + "/verts.txt").c_str(), "a")) {
        Tex x = tex_state(0);
        fprintf(o, "draw into %08X, texture %08X\n", R(0x210), x.ea);
        for (size_t k = 0; k < arr.size(); ++k) {
            fprintf(o, "  a%d:", arr[k]);
            for (uint32_t i = 0; i < n && i < 24; ++i) { const V4& v = vb[k * n + i]; fprintf(o, " (%g %g %g %g)", v.x, v.y, v.z, v.w); }
            fputc('\n', o);
        }
        for (int c = 256; c < 268; ++c) fprintf(o, "  c%d %g %g %g %g\n", c, vp_const[c * 4], vp_const[c * 4 + 1], vp_const[c * 4 + 2], vp_const[c * 4 + 3]);
        fclose(o);
    }
}
// (the characters, which are marked in the stencil: all of each mesh)
static void dump_mesh(const std::vector<int>& arr, const std::vector<V4>& vb, uint32_t n, const std::vector<uint32_t>& tri) {
    static int count = 0;
    if (FILE* o = fopen(fmt("%s/mesh%03d_%08X.bin", dump_dir().c_str(), count++, tex_state(0).ea).c_str(), "wb")) {
        uint32_t h[3] = {n, (uint32_t)arr.size(), (uint32_t)tri.size()};
        fwrite(h, 4, 3, o); fwrite(arr.data(), 4, arr.size(), o);
        for (int a : arr) { uint32_t f[2] = {R(0x1680 + 4 * a), R(0x1740 + 4 * a)}; fwrite(f, 4, 2, o); }
        fwrite(vb.data(), sizeof(V4), vb.size(), o); fwrite(tri.data(), 4, tri.size(), o);
        fwrite(vp_const, 4, 268 * 4, o);
        fclose(o);
    }
}
static void dump_frame_end() {
    if (g_dumping) { dump_target("end"); g_dumping = false; log("RSX GL: frame written out"); }
    if (g_rsx_dump.exchange(0)) { g_dumping = true; dump_n = 0; dump_ea = 0; }
}

void rsx_gl_draw(const std::vector<uint32_t>& indices, const std::vector<ImmVtx>* imm) {
    batch_end();
    Surface s = surface();
    if (!s.w || !s.h || s.swizzled) return;
    bool depth_test = R(0xA74) != 0, depth_write = R(0xA70) != 0;
    uint32_t W, H;
    int ncolor = 0;
    FpProgram fp = load_fp();
    pack_depth_units(fp_units(fp));
    bool bounds = bounds_on();
    if (bounds) pack_depth(g_depths[s.depth_ea]);
    if (!bind_targets(s, depth_test || depth_write || (R(0x328) & 1), W, H, ncolor)) return;
    bool has_depth = s.zpitch != 0;
    const GlProgram* gp = program_for(fp, ncolor || alpha_now() ? std::max(ncolor, 1) : 0, ways_now(fp_units(fp)));
    if (!gp) return;
    gl_touched();
    gp->known = false;
    glUseProgram(gp->prog);

    // vertices: the attributes the vertex program reads, as vec4s
    std::vector<uint32_t> local;
    uint32_t nverts = 0, first = 0;
    bool ranged = false;
    if (imm) {
        nverts = (uint32_t)imm->size();
        for (uint32_t k = 0; k < nverts; ++k) local.push_back(k);
    } else {
        uint32_t lo = UINT32_MAX, hi = 0, count = 0;
        for (uint32_t v : indices) if (v != RSX_RESTART) { lo = std::min(lo, v); hi = std::max(hi, v); ++count; }
        if (!count) return;
        ranged = (uint64_t)hi - lo < (uint64_t)count * 4 + 1024;
        if (ranged) {
            first = lo;
            nverts = hi - lo + 1;
            for (uint32_t v : indices) local.push_back(v == RSX_RESTART ? v : v - lo);
        } else {
            nverts = 0;
            for (uint32_t v : indices) local.push_back(v == RSX_RESTART ? v : nverts++);
        }
    }
    std::vector<uint32_t> tri;
    triangulate(local, tri);
    if (tri.empty()) return;
    std::vector<int> arr;   // attributes from arrays
    for (int a = 0; a < 16; ++a) {
        if (!(gp->inputs & (1u << a))) continue;
        uint32_t size = (R(0x1740 + 4 * a) >> 4) & 15;
        if (imm || size) arr.push_back(a);
        else { glDisableVertexAttribArray(a); glVertexAttrib4f(a, attr_const[a].x, attr_const[a].y, attr_const[a].z, attr_const[a].w); }
    }
    std::vector<V4> vb((size_t)nverts * arr.size());
    for (size_t k = 0; k < arr.size(); ++k) {
        int a = arr[k];
        V4* dst = &vb[(size_t)k * nverts];
        if (imm) for (uint32_t i = 0; i < nverts; ++i) dst[i] = (*imm)[i].a[a];
        else if (ranged) fetch_attrs(a, nullptr, first, nverts, dst);
        else {
            std::vector<uint32_t> ids;
            for (uint32_t v : indices) if (v != RSX_RESTART) ids.push_back(v);
            fetch_attrs(a, ids.data(), 0, (uint32_t)ids.size(), dst);
        }
    }
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, vb.size() * sizeof(V4), vb.data(), GL_STREAM_DRAW);
    for (int a = 0; a < 16; ++a) if (!(gp->inputs & (1u << a))) glDisableVertexAttribArray(a);
    for (size_t k = 0; k < arr.size(); ++k) {
        glEnableVertexAttribArray(arr[k]);
        glVertexAttribPointer(arr[k], 4, GL_FLOAT, GL_FALSE, 16, (const void*)(k * nverts * sizeof(V4)));
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, tri.size() * 4, tri.data(), GL_STREAM_DRAW);

    // uniforms
    give_vp_consts(*gp);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vc_ubo);
    glUniform4f(gp->u_vs, f32(R(0xA30)), f32(R(0xA34)), f32(R(0xA38)), f32(R(0xA3C)));
    glUniform4f(gp->u_vo, f32(R(0xA20)), f32(R(0xA24)), f32(R(0xA28)), f32(R(0xA2C)));
    glUniform4f(gp->u_fb, (float)W, (float)H, (!g_depth_clamp && has_depth) ? 1.f : 0.f, 0);
    float ts[16 * 4] = {};
    for (int u = 0; u < 16; ++u) if (gp->units & (1u << u)) bind_texture(u, &ts[u * 4]);
    if (gp->u_ts >= 0) glUniform4fv(gp->u_ts, 16, ts);
    if (gp->bunit >= 0) {
        glActiveTexture(GL_TEXTURE0 + gp->bunit);
        glBindTexture(GL_TEXTURE_2D, g_depths[s.depth_ea].packed);
        glUniform2f(gp->u_bd, f32(R(0x384)), f32(R(0x388)));
    }
    glUniform4f(gp->u_at, 0, (R(0x30C) & 0xFF) / 255.f, 1, 0);
    if (gp->u_fc >= 0) {
        std::vector<float> fc;
        fp_split(fp, nullptr, &fc);
        glUniform4fv(gp->u_fc, (GLsizei)(fc.size() / 4), fc.data());
    }

    // fixed-function state
    uint32_t sch = R(0x8C0), scv = R(0x8C4);
    int cx0 = std::max<int>(s.x, sch & 0xFFFF), cx1 = std::min<int>(s.x + s.w, (sch & 0xFFFF) + (sch >> 16));
    int cy0 = std::max<int>(s.y, scv & 0xFFFF), cy1 = std::min<int>(s.y + s.h, (scv & 0xFFFF) + (scv >> 16));
    if (!(sch >> 16)) { cx0 = s.x; cx1 = s.x + s.w; }
    if (!(scv >> 16)) { cy0 = s.y; cy1 = s.y + s.h; }
    if (cx1 <= cx0 || cy1 <= cy0) return;
    glEnable(GL_SCISSOR_TEST);
    glScissor(cx0, cy0, cx1 - cx0, cy1 - cy0);
    if (has_depth && (depth_test || depth_write)) {
        glEnable(GL_DEPTH_TEST);
        uint32_t f = R(0xA6C);
        glDepthFunc(depth_test ? (f >= 0x200 && f <= 0x207 ? f : GL_ALWAYS) : GL_ALWAYS);
        glDepthMask(depth_write ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (g_depth_clamp) glEnable(0x864F);   // DEPTH_CLAMP_EXT: depth clamped, not clipped (skies just past far)
    give_stencil(has_depth);
    auto factor = [](uint32_t f) -> GLenum {
        switch (f) {
        case 0: case 1: case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: case 0x305: case 0x306: case 0x307: case 0x308:
        case 0x8001: case 0x8002: case 0x8003: case 0x8004: return f;
        }
        return GL_ONE;
    };
    auto equation = [](uint32_t e) -> GLenum { return e == 0xF005 ? 0x800B : e == 0x800A || e == 0x800B || e == 0x8007 || e == 0x8008 ? e : GL_FUNC_ADD; };
    if (R(0x310) & 1) {
        glEnable(GL_BLEND);
        uint32_t sf = R(0x314), df = R(0x318), eq = R(0x320), kc = R(0x31C);
        glBlendFuncSeparate(factor(sf & 0xFFFF), factor(df & 0xFFFF), factor(sf >> 16), factor(df >> 16));
        glBlendEquationSeparate(equation(eq & 0xFFFF), equation(eq >> 16));
        glBlendColor(((kc >> 16) & 0xFF) / 255.f, ((kc >> 8) & 0xFF) / 255.f, (kc & 0xFF) / 255.f, (kc >> 24) / 255.f);
    } else {
        glDisable(GL_BLEND);
    }
    uint32_t cm = R(0x324);
    glColorMask((cm & 0x00010000) != 0, (cm & 0x00000100) != 0, (cm & 0x00000001) != 0, (cm & 0x01000000) != 0);
    // facing: see the comment at raster_clipped (rsx_soft.cpp); window y is memory's row here, so the RSX's
    // clockwise front is GL's counter-clockwise
    glFrontFace(R(0x1834) == 0x900 ? GL_CCW : GL_CW);
    if (R(0x183C)) {
        uint32_t face = R(0x1830);
        glEnable(GL_CULL_FACE);
        glCullFace(face == 0x404 ? GL_FRONT : face == 0x408 ? GL_FRONT_AND_BACK : GL_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
    if (g_dumping) dump_draw(*gp, fp, s, ncolor, (uint32_t)tri.size() / 3);
    if (g_dumping && tri.size() <= 60) dump_vertices(arr, vb, nverts);
    if (g_dumping && (R(0x334) & 0xFF) != 0 && (R(0x334) & 0xFF) != 4) dump_mesh(arr, vb, nverts, tri);
    static const char* glog = getenv("KILN_RSX_GL_LOG");   // desktop: from=frame[,count]: each draw of those frames
    if (glog) {
        static uint64_t from = strtoull(glog, nullptr, 10), until = from + (strchr(glog, ',') ? strtoull(strchr(glog, ',') + 1, nullptr, 10) : 1);
        if (g_frame >= from && g_frame < until) {
            std::string tx;
            for (int u = 0; u < 16; ++u)
                if (gp->units & (1u << u)) {
                    Tex t = tex_state(u);
                    tx += fmt(" t%d %08X %ux%u fmt %02X%s", u, t.ea, t.w, t.h, t.fmt, g_surfs.count(t.ea) ? " (target)" : "");
                }
            log("RSX GL frame %llu draw %llu: %zu tris into %08X %ux%u+%u+%u fmt %u (%d colour) z %08X %s%s; blend %u cmask %08X; prim %u%s",
                (unsigned long long)g_frame, (unsigned long long)draws, tri.size() / 3, s.color_ea, s.w, s.h, s.x, s.y, s.fmt, ncolor, s.depth_ea,
                depth_test ? "test" : "", depth_write ? "write" : "", R(0x310) & 1, R(0x324), prim, tx.c_str());
        }
    }
    if (has_depth && (depth_write || ((R(0x328) & 1) && ((R(0x32C) | R(0x34C)) & 0xFF)))) depth_written(s.depth_ea);
    glDrawElements(GL_TRIANGLES, (GLsizei)tri.size(), GL_UNSIGNED_INT, nullptr);
    if (signed_blend()) { below_zero(*gp, cm); glDrawElements(GL_TRIANGLES, (GLsizei)tri.size(), GL_UNSIGNED_INT, nullptr); }
    tris += tri.size() / 3;
    stats();
}

void rsx_gl_clear(uint32_t mask) {
    batch_end();
    gl_touched();
    glDisable(GL_RASTERIZER_DISCARD);
    Surface s = surface();
    if (!s.w || !s.h) return;
    bool color = (mask & 0xF0) && s.pitch && !s.swizzled;
    bool depth = (mask & 3) && s.zpitch;
    if (!color && !depth) return;
    uint32_t W, H;
    int ncolor = 0;
    Surface cs = s;
    if (!color) cs.ntargets = 0;
    if (color && cs.ntargets == 0) {   // no colour target listed: the first surface
        cs.ntargets = 1; cs.target_ea[0] = s.color_ea; cs.target_pitch[0] = s.pitch;
    }
    uint32_t saved = reg[0x220 >> 2];
    if (color) reg[0x220 >> 2] |= 1;
    bool ok = bind_targets(cs, depth, W, H, ncolor);
    reg[0x220 >> 2] = saved;
    if (!ok) return;
    uint32_t chz = R(0x1D98), cvt = R(0x1D9C);
    uint32_t x0 = chz & 0xFFFF, w = chz >> 16, y0 = cvt & 0xFFFF, h = cvt >> 16;
    if (!w) { x0 = s.x; w = s.w; }
    if (!h) { y0 = s.y; h = s.h; }
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, w, h);
    if (color) {
        uint32_t c = R(0x1D90);
        GLfloat v[4] = {((c >> 16) & 0xFF) / 255.f, ((c >> 8) & 0xFF) / 255.f, (c & 0xFF) / 255.f, (c >> 24) / 255.f};
        glColorMask((mask & 0x10) != 0, (mask & 0x20) != 0, (mask & 0x40) != 0, (mask & 0x80) != 0);
        for (int k = 0; k < ncolor; ++k) glClearBufferfv(GL_COLOR, k, v);
    }
    if (depth) {
        uint32_t zv = R(0x1D8C);
        depth_written(s.depth_ea);
        glDepthMask((mask & 1) ? GL_TRUE : GL_FALSE);
        glStencilMask((mask & 2) ? 0xFF : 0);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, (zv >> 8) / 16777215.f, (GLint)(zv & 0xFF));
        glStencilMask(0xFF);
    }
    GLCHECK("clear");
}

bool rsx_gl_present(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch) {
    batch_end();
    if (g_state <= 0) return false;
    if (std::this_thread::get_id() != g_gl_thread) {   // a flip from a PPU thread: the RSX thread shows it next
        g_pending_v = Pending{ea, w, h, pitch};
        g_pending = true;
        return true;
    }
    present_now(ea, w, h, pitch);
    ++g_frame;
    dump_frame_end();
    return true;
}

void rsx_gl_poll() {
    if (movie_showing()) {
        if (g_state == 0) rsx_gl_active();   // (a movie before the game has drawn anything)
        if (g_state > 0) show_movie();
    }
    if (g_state > 0 && g_pending.exchange(false)) {
        Pending p = g_pending_v;
        present_now(p.ea, p.w, p.h, p.pitch);
        ++g_frame;
        dump_frame_end();
    }
}

bool rsx_gl_read(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out) {
    batch_end();
    if (g_state <= 0 || std::this_thread::get_id() != g_gl_thread) return false;
    auto it = g_surfs.find(ea);
    if (it == g_surfs.end() || it->second.pitch != pitch) return false;
    GlSurface& g = it->second;
    gl_touched();
    check_surface(g);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, blit_fbo[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.tex, 0);
    std::vector<uint8_t> px((size_t)g.w * g.h * 4);
    glReadPixels(0, 0, g.w, g.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    out.assign((size_t)pitch * h, 0);
    bool abgr = abgr_fmt(g.fmt);
    for (uint32_t y = 0; y < h && y < g.h; ++y)
        for (uint32_t x = 0; x < w && x < g.w; ++x) {
            const uint8_t* s = &px[((size_t)y * g.w + x) * 4];
            uint8_t* d = &out[(size_t)y * pitch + x * 4];
            if (abgr) { d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0]; }
            else { d[0] = s[3]; d[1] = s[0]; d[2] = s[1]; d[3] = s[2]; }
        }
    return true;
}

}  // namespace ps3
