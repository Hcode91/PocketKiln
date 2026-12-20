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
struct GlDepth { uint32_t ea = 0, pitch = 0, w = 0, h = 0; GLuint tex = 0; };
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
        glDeleteTextures(1, &g.tex);
        g = n;
        return g;
    }
    GlSurface& g = g_surfs[ea];
    g.ea = ea; g.pitch = pitch; g.fmt = fmt; g.w = w; g.h = h;
    g.tex = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h, nullptr);
    load_surface(g);
    return g;
}

GlDepth& get_depth(uint32_t ea, uint32_t pitch, uint32_t w, uint32_t h) {
    auto it = g_depths.find(ea);
    if (it != g_depths.end() && it->second.w >= w && it->second.h >= h && it->second.pitch == pitch) return it->second;
    if (it != g_depths.end()) { drop_fbos_with(it->second.tex); glDeleteTextures(1, &it->second.tex); }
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

GLuint fbo_for(const std::vector<GLuint>& colors, GLuint depth) {
    std::vector<GLuint> key = colors;
    key.push_back(depth);
    auto it = g_fbos.find(key);
    if (it != g_fbos.end()) return it->second;
    GLuint f;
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
bool bind_targets(const Surface& s, bool want_depth, uint32_t& W, uint32_t& H, int& ncolor) {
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
struct GlTex { GLuint tex = 0; uint64_t hash = 0, checked = 0; uint32_t w = 0, h = 0; };
std::unordered_map<std::string, GlTex> g_texs;

uint32_t tex_bytes(const Tex& t) {
    uint32_t f = t.fmt & ~0x60u;
    if (f == 0x86 || f == 0x87 || f == 0x88) return ((t.w + 3) / 4) * ((t.h + 3) / 4) * (f == 0x86 ? 8 : 16);
    uint32_t bpp = 4;
    switch (f) {
    case 0x81: bpp = 1; break;
    case 0x82: case 0x83: case 0x84: case 0x8B: case 0x9D: bpp = 2; break;
    case 0x9A: bpp = 8; break;
    case 0x9B: bpp = 16; break;
    }
    if (t.linear) return t.pitch * (t.h - 1) + t.w * bpp;
    uint32_t w2 = 1, h2 = 1;
    while (w2 < t.w) w2 <<= 1;
    while (h2 < t.h) h2 <<= 1;
    return w2 * h2 * bpp;
}

void upload_tex(const Tex& t, GlTex& g) {
    uint32_t f = t.fmt & ~0x60u;
    bool flt = f == 0x9A || f == 0x9B || f == 0x9C;
    bool identity = !t.remap || t.remap == 0xAAE4;
    if (!g.tex || g.w != t.w || g.h != t.h) {
        if (g.tex) glDeleteTextures(1, &g.tex);
        g.tex = flt ? new_tex(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, t.w, t.h, nullptr) : new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, t.w, t.h, nullptr);
        g.w = t.w; g.h = t.h;
    }
    glBindTexture(GL_TEXTURE_2D, g.tex);
    if (flt) {
        std::vector<uint16_t> px((size_t)t.w * t.h * 4);
        for (uint32_t y = 0; y < t.h; ++y)
            for (uint32_t x = 0; x < t.w; ++x) {
                V4 c = texel(t, (int)x, (int)y);
                for (int k = 0; k < 4; ++k) px[((size_t)y * t.w + x) * 4 + k] = to_half(c[k]);
            }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t.w, t.h, GL_RGBA, GL_HALF_FLOAT, px.data());
        return;
    }
    std::vector<uint8_t> px((size_t)t.w * t.h * 4);
    if (t.linear && identity && (f == 0x85 || f == 0x9E || f == 0x81)) {   // the common ones, quickly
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
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t.w, t.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
}

GLuint g_black = 0;   // what a unit with no texture gives: (0, 0, 0, 1)

GLenum wrap_mode(uint32_t m) { return m == 1 ? GL_REPEAT : m == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }

// binds unit u's texture; scale: what the program multiplies coordinates by
void bind_texture(int u, float scale[4]) {
    Tex t = tex_state(u);
    glActiveTexture(GL_TEXTURE0 + u);
    scale[0] = scale[1] = 1; scale[2] = scale[3] = 0;
    if (!t.ea) { glBindTexture(GL_TEXTURE_2D, g_black); return; }
    GLint sw[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    auto sit = g_surfs.find(t.ea);
    if (sit != g_surfs.end() && t.linear) {   // a render target: its GL copy
        GlSurface& g = sit->second;
        check_surface(g);
        glBindTexture(GL_TEXTURE_2D, g.tex);
        // what each of A R G B in memory is in the GL copy (an A8B8G8R8 target read as A8R8G8B8 has red and blue swapped)
        GLint src[4] = {GL_ALPHA, GL_RED, GL_GREEN, GL_BLUE};
        if (abgr_fmt(g.fmt)) std::swap(src[1], src[3]);
        uint32_t f = t.fmt & ~0x60u;
        if (f == 0x9E) src[0] = GL_ONE;
        GLint o[4];
        uint32_t rm = (!t.remap || t.remap == 0xAAE4) ? 0xAAE4 : t.remap;
        for (int k = 0; k < 4; ++k) {   // A R G B outputs
            uint32_t sel = (rm >> (2 * k)) & 3, op = (rm >> (8 + 2 * k)) & 3;
            o[k] = op == 0 ? GL_ZERO : op == 1 ? GL_ONE : src[sel];
        }
        sw[0] = o[1]; sw[1] = o[2]; sw[2] = o[3]; sw[3] = o[0];
        scale[0] = t.unnorm ? 1.f / g.w : (float)t.w / g.w;
        scale[1] = t.unnorm ? 1.f / g.h : (float)t.h / g.h;
    } else {
        char key[96];
        snprintf(key, sizeof key, "%08X/%u/%u/%02X/%u/%08X", t.ea, t.w, t.h, t.fmt, t.pitch, t.remap);
        GlTex& g = g_texs[key];
        if (g.checked != g_frame) {
            uint64_t h = mem_hash(t.ea, tex_bytes(t));
            if (!g.tex || h != g.hash) { upload_tex(t, g); g.hash = h; }
            g.checked = g_frame;
        }
        glBindTexture(GL_TEXTURE_2D, g.tex);
        if (t.unnorm) { scale[0] = 1.f / t.w; scale[1] = 1.f / t.h; }
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, sw[0]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, sw[1]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, sw[2]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, sw[3]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(t.wrap_s));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode(t.wrap_t));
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

struct VpInfo { std::string glsl; uint32_t inputs = 0; };

VpInfo translate_vp(uint32_t start) {
    VpInfo info;
    std::string body;
    uint64_t tmps = 0;
    auto src = [&](uint32_t s, uint32_t d1, uint32_t d3, bool absb) {
        uint32_t type = s & 3;
        std::string v;
        switch (type) {
        case 1: { uint32_t i = (s >> 2) & 63; tmps |= 1ull << i; v = fmt("r%u", i); break; }
        case 2: { uint32_t i = (d1 >> 8) & 15; info.inputs |= 1u << i; v = fmt("i%u", i); break; }
        case 3: { uint32_t ci = (d1 >> 12) & 1023; v = (d3 & 2) ? fmt("cst(%u + a0)", ci) : (ci < 468 ? fmt("c[%u]", ci) : "vec4(0.0)"); break; }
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
    s += "layout(std140) uniform VC { vec4 c[468]; };\nuniform vec4 u_vs, u_vo, u_fb;\n";
    for (int i = 0; i < 16; ++i) if (info.inputs & (1u << i)) s += fmt("layout(location=%d) in vec4 i%d;\n", i, i);
    s += "out vec4 v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11;\n";
    s += "vec4 cst(int i) { return i >= 0 && i < 468 ? c[i] : vec4(0.0); }\nvoid main() {\nint a0 = 0;\n";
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

FpInfo translate_fp(const FpProgram& p, bool r32out, int nout) {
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
            e = op == 0x18 ? fmt("texp(t%u, A, u_ts[%u])", u, u) : fmt("texture(t%u, A.xy * u_ts[%u].xy)", u, u);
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
    std::string s = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
    s += "in vec4 v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11;\nuniform vec4 u_ts[16];\nuniform vec4 u_at;\n";
    if (info.nconst) s += fmt("uniform vec4 u_fc[%d];\n", info.nconst);
    for (int u = 0; u < 16; ++u) if (info.units & (1u << u)) s += fmt("uniform sampler2D t%d;\n", u);
    for (int k = 0; k < std::max(nout, 1); ++k) s += fmt("layout(location=%d) out vec4 f%d;\n", k, k);
    s += "vec4 texp(sampler2D t, vec4 a, vec4 sc) { vec2 uv = a.w != 0.0 ? a.xy / a.w : a.xy; return texture(t, uv * sc.xy); }\n";
    s += "void main() {\nvec4 vin0 = vec4(gl_FragCoord.xy, gl_FragCoord.z, gl_FragCoord.w);\n"
         "vec4 vin14 = gl_FrontFacing ? vec4(1.0) : vec4(-1.0);\nvec4 cc0 = vec4(0.0), cc1 = vec4(0.0);\n";
    for (int k = 0; k < 64; ++k) if (rused & (1ull << k)) s += fmt("vec4 r%d = vec4(0.0);\n", k);
    for (int k = 0; k < 64; ++k) if (hused0 & (1ull << k)) s += fmt("vec4 h%d = vec4(0.0);\n", k);
    for (int k = 0; k < 64; ++k) if (hused1 & (1ull << k)) s += fmt("vec4 h%d = vec4(0.0);\n", k + 64);
    s += body;
    s += outs;
    if (nout == 0) s += "f0 = vec4(0.0);\n";
    // alpha test (u_at.x: the GL comparison, 0 off; u_at.y: the reference)
    s += "if (u_at.x > 0.5) { float a = f0.a, r = u_at.y; int f = int(u_at.x) - 0x200; bool ok = true;\n"
         "  if (f == 0) ok = false; else if (f == 1) ok = a < r; else if (f == 2) ok = a == r; else if (f == 3) ok = a <= r;\n"
         "  else if (f == 4) ok = a > r; else if (f == 5) ok = a != r; else if (f == 6) ok = a >= r;\n"
         "  if (!ok) discard; }\n}\n";
    info.glsl = s;
    return info;
}

struct GlProgram {
    GLuint prog = 0;
    GLint u_vs = -1, u_vo = -1, u_fb = -1, u_ts = -1, u_at = -1, u_fc = -1;
    uint32_t inputs = 0, units = 0;
};
std::unordered_map<std::string, GlProgram> g_progs;
GLuint g_vc_ubo = 0;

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

const GlProgram* program_for(const FpProgram& fp, bool r32out, int nout) {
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
    key += r32out ? 'R' : 'H';
    key += (char)('0' + nout);
    auto it = g_progs.find(key);
    if (it != g_progs.end()) return it->second.prog ? &it->second : nullptr;
    GlProgram& gp = g_progs[key];
    VpInfo vi = translate_vp(start);
    FpInfo fi = translate_fp(fp, r32out, nout);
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
    gp.u_vs = glGetUniformLocation(pr, "u_vs");
    gp.u_vo = glGetUniformLocation(pr, "u_vo");
    gp.u_fb = glGetUniformLocation(pr, "u_fb");
    gp.u_ts = glGetUniformLocation(pr, "u_ts");
    gp.u_at = glGetUniformLocation(pr, "u_at");
    gp.u_fc = glGetUniformLocation(pr, "u_fc");
    GLuint blk = glGetUniformBlockIndex(pr, "VC");
    if (blk != GL_INVALID_INDEX) glUniformBlockBinding(pr, blk, 0);
    glUseProgram(pr);
    for (int u = 0; u < 16; ++u)
        if (gp.units & (1u << u)) glUniform1i(glGetUniformLocation(pr, fmt("t%d", u).c_str()), u);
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

void present_now(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch) {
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
    int ww = 0, wh = 0;
    if (!g_gl_host->begin_frame(&ww, &wh)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    // the picture's shape, as big as fits
    float scale = std::min((float)ww / w, (float)wh / h);
    int vw = (int)(w * scale), vh = (int)(h * scale);
    glViewport((ww - vw) / 2, (wh - vh) / 2, vw, vh);
    glUseProgram(g_blit_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
    glUniform4f(g_blit_flip, sx, sy, swap_rb ? 1.f : 0.f, 0);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_gl_host->end_frame();
    GLCHECK("present");
}

void stats() {
    static auto last = std::chrono::steady_clock::now();
    static uint64_t last_draws = 0;
    auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    double secs = std::chrono::duration<double>(now - last).count();
    log("RSX GL: %.0f draws a second; %zu programs, %zu textures, %zu render targets", (draws - last_draws) / secs, g_progs.size(), g_texs.size(),
        g_surfs.size());
    last = now;
    last_draws = draws;
}

bool init() {
    if (!g_gl_host || !g_gl_host->init || !g_gl_host->init()) return false;
    g_gl_thread = std::this_thread::get_id();
    const char* ext = (const char*)glGetString(GL_EXTENSIONS);
    g_depth_clamp = ext && strstr(ext, "GL_EXT_depth_clamp");
    log("RSX GL: %s / %s%s", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), g_depth_clamp ? " (depth clamp)" : "");
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glGenBuffers(1, &g_ibo);
    glGenBuffers(1, &g_vc_ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, g_vc_ubo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof vp_const, nullptr, GL_DYNAMIC_DRAW);
    glGenFramebuffers(2, blit_fbo);
    const uint8_t black[4] = {0, 0, 0, 255};
    g_black = new_tex(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 1, 1, black);
    make_blit();
    GLCHECK("init");
    return true;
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

void rsx_gl_draw(const std::vector<uint32_t>& indices, const std::vector<ImmVtx>* imm) {
    Surface s = surface();
    if (!s.w || !s.h || s.swizzled) return;
    bool depth_test = R(0xA74) != 0, depth_write = R(0xA70) != 0;
    uint32_t W, H;
    int ncolor = 0;
    if (!bind_targets(s, depth_test || depth_write, W, H, ncolor)) return;
    bool has_depth = s.zpitch != 0;
    FpProgram fp = load_fp();
    bool r32out = (R(0x1D60) & 0x40) != 0;
    const GlProgram* gp = program_for(fp, r32out, std::max(ncolor, 1));
    if (!gp) return;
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
    static uint64_t vc_seen = ~0ull;
    if (vc_seen != vp_const_serial) {   // the transform constants changed since the last upload
        vc_seen = vp_const_serial;
        glBindBuffer(GL_UNIFORM_BUFFER, g_vc_ubo);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof vp_const, vp_const);
    }
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_vc_ubo);
    glUniform4f(gp->u_vs, f32(R(0xA30)), f32(R(0xA34)), f32(R(0xA38)), f32(R(0xA3C)));
    glUniform4f(gp->u_vo, f32(R(0xA20)), f32(R(0xA24)), f32(R(0xA28)), f32(R(0xA2C)));
    glUniform4f(gp->u_fb, (float)W, (float)H, (!g_depth_clamp && has_depth) ? 1.f : 0.f, 0);
    float ts[16 * 4] = {};
    for (int u = 0; u < 16; ++u) if (gp->units & (1u << u)) bind_texture(u, &ts[u * 4]);
    if (gp->u_ts >= 0) glUniform4fv(gp->u_ts, 16, ts);
    bool alpha_test = R(0x304) != 0;
    uint32_t af = R(0x308);
    if (af == 0x207 || af < 0x200 || af > 0x207) alpha_test = false;
    glUniform4f(gp->u_at, alpha_test ? (float)af : 0.f, (R(0x30C) & 0xFF) / 255.f, 0, 0);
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
    glDisable(GL_STENCIL_TEST);
    auto factor = [](uint32_t f) -> GLenum {
        switch (f) {
        case 0: case 1: case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: case 0x305: case 0x306: case 0x307: case 0x308:
        case 0x8001: case 0x8002: case 0x8003: case 0x8004: return f;
        }
        return GL_ONE;
    };
    auto equation = [](uint32_t e) -> GLenum { return e == 0x800A || e == 0x800B || e == 0x8007 || e == 0x8008 ? e : GL_FUNC_ADD; };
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
    glDrawElements(GL_TRIANGLES, (GLsizei)tri.size(), GL_UNSIGNED_INT, nullptr);
    tris += tri.size() / 3;
    GLCHECK("draw");
    stats();
}

void rsx_gl_clear(uint32_t mask) {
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
        glDepthMask((mask & 1) ? GL_TRUE : GL_FALSE);
        glStencilMask((mask & 2) ? 0xFF : 0);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, (zv >> 8) / 16777215.f, (GLint)(zv & 0xFF));
        glStencilMask(0xFF);
    }
    GLCHECK("clear");
}

bool rsx_gl_present(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch) {
    if (g_state <= 0) return false;
    if (std::this_thread::get_id() != g_gl_thread) {   // a flip from a PPU thread: the RSX thread shows it next
        g_pending_v = Pending{ea, w, h, pitch};
        g_pending = true;
        return true;
    }
    present_now(ea, w, h, pitch);
    ++g_frame;
    return true;
}

void rsx_gl_poll() {
    if (g_state > 0 && g_pending.exchange(false)) {
        Pending p = g_pending_v;
        present_now(p.ea, p.w, p.h, p.pitch);
        ++g_frame;
    }
}

bool rsx_gl_read(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out) {
    if (g_state <= 0 || std::this_thread::get_id() != g_gl_thread) return false;
    auto it = g_surfs.find(ea);
    if (it == g_surfs.end() || it->second.pitch != pitch) return false;
    GlSurface& g = it->second;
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
