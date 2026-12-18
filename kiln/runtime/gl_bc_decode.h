// PocketKiln runtime - BC1-BC5 (DXT1-DXT5, RGTC) textures decoded on the GPU, for GPUs whose OpenGL ES driver takes
// no S3TC / RGTC textures (Mali, PowerVR, Xclipse): the blocks go up as an integer texture and one draw decodes them
// into the RGBA8 texture's level, instead of the CPU decoding every texel. OpenGL ES 3.0, no compute.
//
// The result is the same bytes the CPU decoders in rt_d3d9.cpp / rt_d3d10.cpp give (the same integer rounding). The
// first use checks that against a CPU decode of test blocks, and a driver that gets it wrong leaves the CPU doing it
// (logged). KILN_BC_GPU=0 turns it off.
//
// Every GL state it changes is put back as it was, so the renderers' own state caches stay right. Include after the
// GL headers (and after gl_state_cache.h where a renderer uses it); call on the GL thread.
// SPDX-License-Identifier: MIT
#pragma once

#include <GLES3/gl3.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace kgl_bc {

typedef void (*LogFn)(const char* fmt, ...);

// ---- the CPU reference (rt_d3d10.cpp's decoder), for the self-test
static inline void ref_colors(const uint8_t* b, uint8_t out[16][4], bool bc1) {
    uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
    uint8_t pal[4][4];
    auto expand = [](uint16_t v, uint8_t* o) {
        o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
        o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255;
    };
    expand(c0, pal[0]); expand(c1, pal[1]);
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
static inline void ref_channel(const uint8_t* b, uint8_t out[16][4], int ch) {
    uint8_t a0 = b[0], a1 = b[1], pal[8];
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) for (int k = 1; k < 7; ++k) pal[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
    else { for (int k = 1; k < 5; ++k) pal[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5); pal[6] = 0; pal[7] = 255; }
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int p = 0; p < 16; ++p) out[p][ch] = pal[(bits >> (3 * p)) & 7];
}
static inline void ref_block(int bc, const uint8_t* b, uint8_t out[16][4]) {
    switch (bc) {
    case 1: ref_colors(b, out, true); break;
    case 2: ref_colors(b + 8, out, false); for (int p = 0; p < 16; ++p) out[p][3] = (uint8_t)(((b[p / 2] >> (4 * (p & 1))) & 15) * 17); break;
    case 3: ref_colors(b + 8, out, false); ref_channel(b, out, 3); break;
    case 4: ref_channel(b, out, 0); for (int p = 0; p < 16; ++p) { out[p][1] = out[p][2] = 0; out[p][3] = 255; } break;
    case 5: ref_channel(b, out, 0); ref_channel(b + 8, out, 1); for (int p = 0; p < 16; ++p) { out[p][2] = 0; out[p][3] = 255; } break;
    }
}

// ---- the shaders
static const char* kVs = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1)) - 1.0;
    gl_Position = vec4(p, 0.0, 1.0);
})";

// u_blk: one texel a block (RG32UI for 8-byte blocks, RGBA32UI for 16-byte ones), little-endian words.
static const char* kFs = R"(#version 300 es
precision highp float;
precision highp int;
precision highp usampler2D;
uniform usampler2D u_blk;
uniform int u_bc;
uniform ivec2 u_org;
out vec4 o_color;

uvec3 rgb565(uint v) { return uvec3(((v >> 11u) & 31u) * 255u / 31u, ((v >> 5u) & 63u) * 255u / 63u, (v & 31u) * 255u / 31u); }

// colour block: w0 = c0 | c1 << 16, w1 = the 2-bit indices
uvec4 colors(uint w0, uint w1, uint p, bool bc1) {
    uint c0 = w0 & 0xFFFFu, c1 = w0 >> 16u;
    uvec3 p0 = rgb565(c0), p1 = rgb565(c1);
    uint i = (w1 >> (2u * p)) & 3u;
    if (i == 0u) return uvec4(p0, 255u);
    if (i == 1u) return uvec4(p1, 255u);
    if (!bc1 || c0 > c1) {
        if (i == 2u) return uvec4((2u * p0 + p1) / 3u, 255u);
        return uvec4((p0 + 2u * p1) / 3u, 255u);
    }
    if (i == 2u) return uvec4((p0 + p1) / 2u, 255u);
    return uvec4(0u);
}

// single-channel block (BC3 alpha, BC4, BC5): lo = a0 | a1 << 8 | index bits 0-15, hi = index bits 16-47
uint channel(uint lo, uint hi, uint p) {
    uint a0 = lo & 255u, a1 = (lo >> 8u) & 255u;
    uint at = 16u + 3u * p, i;
    if (at + 3u <= 32u) i = (lo >> at) & 7u;
    else if (at >= 32u) i = (hi >> (at - 32u)) & 7u;
    else i = ((lo >> at) | (hi << (32u - at))) & 7u;
    if (i == 0u) return a0;
    if (i == 1u) return a1;
    if (a0 > a1) return ((8u - i) * a0 + (i - 1u) * a1) / 7u;
    if (i == 6u) return 0u;
    if (i == 7u) return 255u;
    return ((6u - i) * a0 + (i - 1u) * a1) / 5u;
}

void main() {
    ivec2 xy = ivec2(gl_FragCoord.xy) - u_org;
    uvec4 b = texelFetch(u_blk, xy >> 2, 0);
    uint p = uint((xy.y & 3) * 4 + (xy.x & 3));
    uvec4 c;
    if (u_bc == 1) c = colors(b.x, b.y, p, true);
    else if (u_bc == 2) { c = colors(b.z, b.w, p, false); c.a = ((p < 8u ? b.x : b.y) >> (4u * (p & 7u)) & 15u) * 17u; }
    else if (u_bc == 3) { c = colors(b.z, b.w, p, false); c.a = channel(b.x, b.y, p); }
    else if (u_bc == 4) c = uvec4(channel(b.x, b.y, p), 0u, 0u, 255u);
    else c = uvec4(channel(b.x, b.y, p), channel(b.z, b.w, p), 0u, 255u);
    o_color = vec4(c) / 255.0;
})";

struct State {
    int ok = -1;   // -1 not set up, 0 off (CPU), 1 on
    GLuint prog = 0, vao = 0, fbo = 0, blk = 0;
    GLint u_bc = -1, u_org = -1, u_blk = -1;
};
static State g;

static GLuint compile(GLenum type, const char* src, LogFn log) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char msg[512] = {};
        glGetShaderInfoLog(s, sizeof msg - 1, nullptr, msg);
        if (log) log("BC textures on the GPU: the %s shader doesn't compile (%s)", type == GL_VERTEX_SHADER ? "vertex" : "pixel", msg);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

// GL state the draw changes, as it was
struct Saved {
    GLint fbo, read_fbo, prog, vao, active, tex2d, sampler, unpack_buf, row_len, align, skip_rows, skip_px, img_h, skip_img, vp[4];
    GLboolean caps[6], cm[4];
};
static const GLenum kCaps[6] = {GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_RASTERIZER_DISCARD};

static void save(Saved& s) {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s.fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s.read_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &s.prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s.vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s.active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &s.tex2d);
    glGetIntegerv(GL_SAMPLER_BINDING, &s.sampler);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &s.unpack_buf);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &s.row_len);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &s.align);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &s.skip_rows);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &s.skip_px);
    glGetIntegerv(GL_UNPACK_IMAGE_HEIGHT, &s.img_h);
    glGetIntegerv(GL_UNPACK_SKIP_IMAGES, &s.skip_img);
    glGetIntegerv(GL_VIEWPORT, s.vp);
    for (int i = 0; i < 6; ++i) s.caps[i] = glIsEnabled(kCaps[i]);
    glGetBooleanv(GL_COLOR_WRITEMASK, s.cm);
}
static void restore(const Saved& s) {
    for (int i = 0; i < 6; ++i) if (s.caps[i]) glEnable(kCaps[i]);
    glColorMask(s.cm[0], s.cm[1], s.cm[2], s.cm[3]);
    glViewport(s.vp[0], s.vp[1], s.vp[2], s.vp[3]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, s.row_len);
    glPixelStorei(GL_UNPACK_ALIGNMENT, s.align);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, s.skip_rows);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, s.skip_px);
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, s.img_h);
    glPixelStorei(GL_UNPACK_SKIP_IMAGES, s.skip_img);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)s.unpack_buf);
    glBindSampler(0, (GLuint)s.sampler);
    glBindTexture(GL_TEXTURE_2D, (GLuint)s.tex2d);
    glActiveTexture((GLenum)s.active);
    glBindVertexArray((GLuint)s.vao);
    glUseProgram((GLuint)s.prog);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)s.read_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s.fbo);
}

// The decode itself, state saved by the caller. target: GL_TEXTURE_2D, a cube face, or GL_TEXTURE_2D_ARRAY /
// GL_TEXTURE_3D (with layer). The blocks are bw x bh, `pitch` bytes a row of blocks apart.
static bool draw(int bc, GLenum target, GLuint tex, int level, int layer, int x, int y, int w, int h, const uint8_t* src, uint32_t pitch) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4, bsize = bc == 1 || bc == 4 ? 8 : 16;
    glBindTexture(GL_TEXTURE_2D, g.blk);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
    glPixelStorei(GL_UNPACK_SKIP_IMAGES, 0);
    std::vector<uint8_t> tmp;
    const uint8_t* p = src;
    if (pitch % (uint32_t)bsize == 0 && pitch / bsize >= (uint32_t)bw && ((uintptr_t)src & 3) == 0) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(pitch / bsize));
    } else {
        tmp.resize((size_t)bw * bsize * bh);
        for (int r = 0; r < bh; ++r) std::memcpy(&tmp[(size_t)r * bw * bsize], src + (size_t)r * pitch, (size_t)bw * bsize);
        p = tmp.data();
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    if (bsize == 8) glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32UI, bw, bh, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, p);
    else glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, bw, bh, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, p);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g.fbo);
    if (target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D) glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, level, layer);
    else glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, tex, level);
    bool done = false;
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        for (int i = 0; i < 6; ++i) glDisable(kCaps[i]);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(x, y, w, h);
        glUseProgram(g.prog);
        glUniform1i(g.u_bc, bc);
        glUniform2i(g.u_org, x, y);
        glBindVertexArray(g.vao);
        glBindSampler(0, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        done = true;
    }
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    return done;
}

static bool self_test(LogFn log) {
    // 8x8 texels: 2x2 blocks each kind, with c0 > c1 and c0 <= c1, a0 > a1 and a0 <= a1
    uint32_t seed = 0x9E3779B9u;
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return (uint8_t)seed; };
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    bool good = true;
    for (int bc = 1; bc <= 5 && good; ++bc) {
        int bsize = bc == 1 || bc == 4 ? 8 : 16;
        uint8_t blocks[4 * 16];
        for (int i = 0; i < 4 * bsize; ++i) blocks[i] = rnd();
        for (int k = 0; k < 4; ++k) {   // half the blocks the other way round
            uint8_t* b = blocks + k * bsize;
            uint8_t* c = bc == 2 || bc == 3 ? b + 8 : b;
            bool swap_c = bc <= 3 && ((k & 1) != 0) == ((c[0] | c[1] << 8) > (c[2] | c[3] << 8));   // odd blocks c0 <= c1
            if (swap_c) { std::swap(c[0], c[2]); std::swap(c[1], c[3]); }
            if (bc >= 3 && (k & 2)) std::swap(b[0], b[1]);
        }
        if (!draw(bc, GL_TEXTURE_2D, tex, 0, 0, 0, 0, 8, 8, blocks, 2 * bsize)) { good = false; break; }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g.fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        uint8_t got[8 * 8 * 4] = {};
        GLint pack_buf = 0, pack_align = 4, pack_row = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buf);
        glGetIntegerv(GL_PACK_ALIGNMENT, &pack_align);
        glGetIntegerv(GL_PACK_ROW_LENGTH, &pack_row);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, got);
        glPixelStorei(GL_PACK_ALIGNMENT, pack_align);
        glPixelStorei(GL_PACK_ROW_LENGTH, pack_row);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buf);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        for (int k = 0; k < 4 && good; ++k) {
            uint8_t want[16][4] = {};
            ref_block(bc, blocks + k * bsize, want);
            for (int p = 0; p < 16 && good; ++p) {
                int px = (k & 1) * 4 + (p & 3), py = (k >> 1) * 4 + (p >> 2);
                if (std::memcmp(&got[(py * 8 + px) * 4], want[p], 4)) {
                    const uint8_t* g8 = &got[(py * 8 + px) * 4];
                    if (log) log("BC textures on the GPU: the driver's BC%d decode differs at texel %d,%d (%u,%u,%u,%u, not %u,%u,%u,%u): "
                                 "decoded on the CPU instead", bc, px, py, g8[0], g8[1], g8[2], g8[3], want[p][0], want[p][1], want[p][2], want[p][3]);
                    good = false;
                }
            }
        }
    }
    glDeleteTextures(1, &tex);
    if (glGetError() != GL_NO_ERROR && good) { if (log) log("BC textures on the GPU: a GL error in the check: decoded on the CPU instead"); good = false; }
    return good;
}

static bool setup(LogFn log) {
    if (g.ok >= 0) return g.ok == 1;
    g.ok = 0;
    if (const char* e = std::getenv("KILN_BC_GPU")) if (e[0] == '0') { if (log) log("BC textures on the GPU: off (KILN_BC_GPU=0)"); return false; }
    while (glGetError() != GL_NO_ERROR) {}
    GLuint vs = compile(GL_VERTEX_SHADER, kVs, log), fs = vs ? compile(GL_FRAGMENT_SHADER, kFs, log) : 0;
    if (!vs || !fs) { if (vs) glDeleteShader(vs); return false; }
    g.prog = glCreateProgram();
    glAttachShader(g.prog, vs);
    glAttachShader(g.prog, fs);
    glLinkProgram(g.prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(g.prog, GL_LINK_STATUS, &linked);
    if (!linked) { if (log) log("BC textures on the GPU: the shaders don't link"); glDeleteProgram(g.prog); g.prog = 0; return false; }
    g.u_bc = glGetUniformLocation(g.prog, "u_bc");
    g.u_org = glGetUniformLocation(g.prog, "u_org");
    g.u_blk = glGetUniformLocation(g.prog, "u_blk");
    Saved s;
    save(s);
    glUseProgram(g.prog);
    glUniform1i(g.u_blk, 0);
    glGenVertexArrays(1, &g.vao);
    glGenFramebuffers(1, &g.fbo);
    glGenTextures(1, &g.blk);
    glBindTexture(GL_TEXTURE_2D, g.blk);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    bool good = self_test(log);
    restore(s);
    if (good) { g.ok = 1; if (log) log("BC textures on the GPU: on (decoded by a shader, checked against the CPU decoder)"); }
    return good;
}

// Decodes w x h texels of BC`bc` blocks (1-5: BC1/DXT1, BC2/DXT3, BC3/DXT5, BC4, BC5) at src, `pitch` bytes a row of
// blocks apart, into level `level` of the RGBA8 texture `tex` at x, y (multiples of 4). target: GL_TEXTURE_2D, a cube
// face (GL_TEXTURE_CUBE_MAP_POSITIVE_X + n), or GL_TEXTURE_2D_ARRAY / GL_TEXTURE_3D with `layer`. False: not done,
// decode it on the CPU (small uploads, which the CPU does quicker, are left to it).
static bool decode(int bc, GLenum target, GLuint tex, int level, int layer, int x, int y, int w, int h, const uint8_t* src, uint32_t pitch, LogFn log) {
    if (bc < 1 || bc > 5 || w <= 0 || h <= 0 || (long)w * h < 64 * 64 || (x & 3) || (y & 3)) return false;
    if (!setup(log)) return false;
    Saved s;
    save(s);
    bool done = draw(bc, target, tex, level, layer, x, y, w, h, src, pitch);
    restore(s);
    return done;
}

}  // namespace kgl_bc
