// PocketKiln runtime - Direct3D 9 implemented on OpenGL ES 3.0.
// SPDX-License-Identifier: MIT
//
// Rendering convention: everything is drawn upside down (clip-space y negated) so GL
// framebuffer row 0 holds the top of the image, exactly like D3D surfaces. Present()
// flips once when copying the back buffer to the screen.
#include "kiln/debug_switches.h"
#include "rt_host.h"
#include "rt_d3d9.h"
#include "rt_d3d9_shader.h"
#include "platform.h"
#include "perf_flags.h"

#include <dirent.h>
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include "gl_bc_decode.h"   // DXT decoded by a shader where the driver takes no S3TC
#include "gl_thread.h"      // the drawing thread (per game): gl* calls below go through its wrappers

#include <algorithm>
#include <atomic>
#include <sys/stat.h>
#include <cmath>
#include <fenv.h>
#include <cstring>
#include <set>
#include <map>
#include <thread>
#include <tuple>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

static constexpr uint32_t D3D_OK = 0, D3DERR_INVALIDCALL = 0x8876086Cu, D3DERR_NOTAVAILABLE = 0x8876086Au;

// ------------------------------------------------------------------ formats
enum : uint32_t {
    F_R8G8B8 = 20, F_A8R8G8B8 = 21, F_X8R8G8B8 = 22, F_R5G6B5 = 23, F_X1R5G5B5 = 24, F_A1R5G5B5 = 25, F_A4R4G4B4 = 26,
    F_A8 = 28, F_X4R4G4B4 = 30, F_A8B8G8R8 = 32, F_X8B8G8R8 = 33, F_P8 = 41, F_L8 = 50, F_A8L8 = 51, F_A4L4 = 52,
    F_D16 = 80, F_D24S8 = 75, F_D24X8 = 77, F_D32 = 71, F_D16_LOCKABLE = 70, F_INDEX16 = 101, F_INDEX32 = 102,
    F_DXT1 = 0x31545844, F_DXT2 = 0x32545844, F_DXT3 = 0x33545844, F_DXT4 = 0x34545844, F_DXT5 = 0x35545844,
    F_A2B10G10R10 = 31, F_A2R10G10B10 = 35, F_G16R16 = 34, F_R16F = 111, F_G16R16F = 112,
    F_A16B16G16R16F = 113, F_R32F = 114, F_G32R32F = 115, F_A32B32G32R32F = 116, F_INTZ = 0x5A544E49,
};

static bool is_dxt(uint32_t f) { return f == F_DXT1 || f == F_DXT2 || f == F_DXT3 || f == F_DXT4 || f == F_DXT5; }
static bool is_depth(uint32_t f) { return f == F_D16 || f == F_D24S8 || f == F_D24X8 || f == F_D32 || f == F_D16_LOCKABLE || f == F_INTZ; }
static uint32_t bpp(uint32_t f) {
    switch (f) {
    case F_R8G8B8: return 3;
    case F_R5G6B5: case F_X1R5G5B5: case F_A1R5G5B5: case F_A4R4G4B4: case F_X4R4G4B4: case F_A8L8: case F_D16: case F_D16_LOCKABLE: return 2;
    case F_A8: case F_P8: case F_L8: case F_A4L4: return 1;
    case F_A16B16G16R16F: case F_G32R32F: return 8;
    case F_A32B32G32R32F: return 16;
    case F_R16F: return 2;
    default: return 4;
    }
}
static uint32_t pitch_of(uint32_t f, uint32_t w) {
    if (is_dxt(f)) return std::max(1u, (w + 3) / 4) * (f == F_DXT1 ? 8u : 16u);
    return w * bpp(f);
}
static uint32_t level_bytes(uint32_t f, uint32_t w, uint32_t h) {
    if (is_dxt(f)) return pitch_of(f, w) * std::max(1u, (h + 3) / 4);
    return pitch_of(f, w) * h;
}

// --- DXT decode
static void rgb565(uint16_t v, uint8_t* o) {
    o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
    o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
    o[2] = (uint8_t)((v & 31) * 255 / 31);
}
static void decode_dxt_block(uint32_t f, const uint8_t* b, uint8_t out[16][4]) {
    const uint8_t* cb = f == F_DXT1 ? b : b + 8;
    uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
    uint8_t pal[4][4];
    rgb565(c0, pal[0]); rgb565(c1, pal[1]);
    pal[0][3] = pal[1][3] = 255;
    if (f != F_DXT1 || c0 > c1) {
        for (int k = 0; k < 3; ++k) { pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3); pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3); }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int k = 0; k < 3; ++k) { pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2); pal[3][k] = 0; }
        pal[2][3] = 255; pal[3][3] = 0;
    }
    uint32_t idx = (uint32_t)(cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24);
    for (int i = 0; i < 16; ++i) memcpy(out[i], pal[(idx >> (2 * i)) & 3], 4);
    if (f == F_DXT2 || f == F_DXT3) {
        for (int i = 0; i < 16; ++i) out[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
    } else if (f == F_DXT4 || f == F_DXT5) {
        uint8_t a0 = b[0], a1 = b[1], ap[8];
        ap[0] = a0; ap[1] = a1;
        if (a0 > a1) for (int k = 1; k < 7; ++k) ap[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
        else { for (int k = 1; k < 5; ++k) ap[k + 1] = (uint8_t)(((5 - k) * a0 + k * a1) / 5); ap[6] = 0; ap[7] = 255; }
        uint64_t bits = 0;
        for (int k = 0; k < 6; ++k) bits |= (uint64_t)b[2 + k] << (8 * k);
        for (int i = 0; i < 16; ++i) out[i][3] = ap[(bits >> (3 * i)) & 7];
    }
}

// Convert one mip level from D3D format (guest memory) to tightly packed RGBA8.
static void to_rgba(uint32_t f, const uint8_t* src, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out) {
    out.resize((size_t)w * h * 4);
    uint8_t* o = out.data();
    if (is_dxt(f)) {
        uint32_t bs = f == F_DXT1 ? 8 : 16;
        for (uint32_t by = 0; by < (h + 3) / 4; ++by)
            for (uint32_t bx = 0; bx < (w + 3) / 4; ++bx) {
                uint8_t px[16][4];
                decode_dxt_block(f, src + by * pitch + bx * bs, px);
                for (int i = 0; i < 16; ++i) {
                    uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h) memcpy(o + ((size_t)y * w + x) * 4, px[i], 4);
                }
            }
        return;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src + (size_t)y * pitch;
        uint8_t* d = o + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; ++x, d += 4) {
            switch (f) {
            case F_A8R8G8B8: d[0] = s[4 * x + 2]; d[1] = s[4 * x + 1]; d[2] = s[4 * x]; d[3] = s[4 * x + 3]; break;
            case F_X8R8G8B8: d[0] = s[4 * x + 2]; d[1] = s[4 * x + 1]; d[2] = s[4 * x]; d[3] = 255; break;
            case F_A8B8G8R8: memcpy(d, s + 4 * x, 4); break;
            case F_X8B8G8R8: memcpy(d, s + 4 * x, 3); d[3] = 255; break;
            case F_R8G8B8: d[0] = s[3 * x + 2]; d[1] = s[3 * x + 1]; d[2] = s[3 * x]; d[3] = 255; break;
            case F_R5G6B5: { uint16_t v = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8); rgb565(v, d); d[3] = 255; break; }
            case F_X1R5G5B5: case F_A1R5G5B5: {
                uint16_t v = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                d[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); d[2] = (uint8_t)((v & 31) * 255 / 31);
                d[3] = f == F_A1R5G5B5 ? ((v & 0x8000) ? 255 : 0) : 255;
                break;
            }
            case F_A4R4G4B4: case F_X4R4G4B4: {
                uint16_t v = (uint16_t)(s[2 * x] | s[2 * x + 1] << 8);
                d[0] = (uint8_t)(((v >> 8) & 15) * 17); d[1] = (uint8_t)(((v >> 4) & 15) * 17); d[2] = (uint8_t)((v & 15) * 17);
                d[3] = f == F_A4R4G4B4 ? (uint8_t)(((v >> 12) & 15) * 17) : 255;
                break;
            }
            case F_A8: d[0] = d[1] = d[2] = 255; d[3] = s[x]; break;
            case F_L8: case F_P8: d[0] = d[1] = d[2] = s[x]; d[3] = 255; break;
            case F_A8L8: d[0] = d[1] = d[2] = s[2 * x]; d[3] = s[2 * x + 1]; break;
            case F_A4L4: d[0] = d[1] = d[2] = (uint8_t)((s[x] & 15) * 17); d[3] = (uint8_t)((s[x] >> 4) * 17); break;
            default: d[0] = d[1] = d[2] = d[3] = 255; break;
            }
        }
    }
}

// --- encode (D3DX's surface loading and texture filling)
static uint16_t to565(const uint8_t* p) { return (uint16_t)((p[0] * 31 + 127) / 255 << 11 | (p[1] * 63 + 127) / 255 << 5 | (p[2] * 31 + 127) / 255); }
// A DXT block from 16 RGBA pixels: end points from the colour bounding box, each pixel to the nearest of the four
static void encode_dxt_block(uint32_t f, const uint8_t px[16][4], uint8_t* b) {
    uint8_t lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0}, amin = 255, amax = 0;
    for (int i = 0; i < 16; ++i) {
        for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], px[i][k]); hi[k] = std::max(hi[k], px[i][k]); }
        amin = std::min(amin, px[i][3]); amax = std::max(amax, px[i][3]);
    }
    uint8_t* cb = f == F_DXT1 ? b : b + 8;
    uint16_t c0 = to565(hi), c1 = to565(lo);
    bool punch = f == F_DXT1 && amin < 128;   // DXT1 with see-through pixels: three colours and transparent
    if (punch ? c0 > c1 : c0 < c1) std::swap(c0, c1);
    if (!punch && c0 == c1) { if (c1) --c1; else ++c0; }
    uint8_t pal[4][4];
    rgb565(c0, pal[0]); rgb565(c1, pal[1]);
    for (int k = 0; k < 3; ++k) {
        if (punch) { pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2); pal[3][k] = 0; }
        else { pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3); pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3); }
    }
    uint32_t idx = 0;
    for (int i = 0; i < 16; ++i) {
        int best = 0, bd = 1 << 30;
        if (punch && px[i][3] < 128) best = 3;
        else
            for (int k = 0; k < (punch ? 3 : 4); ++k) {
                int d = 0;
                for (int ch = 0; ch < 3; ++ch) { int e = px[i][ch] - pal[k][ch]; d += e * e; }
                if (d < bd) { bd = d; best = k; }
            }
        idx |= (uint32_t)best << (2 * i);
    }
    cb[0] = (uint8_t)c0; cb[1] = (uint8_t)(c0 >> 8); cb[2] = (uint8_t)c1; cb[3] = (uint8_t)(c1 >> 8);
    cb[4] = (uint8_t)idx; cb[5] = (uint8_t)(idx >> 8); cb[6] = (uint8_t)(idx >> 16); cb[7] = (uint8_t)(idx >> 24);
    if (f == F_DXT2 || f == F_DXT3) {
        for (int i = 0; i < 8; ++i) b[i] = (uint8_t)((px[2 * i][3] * 15 + 127) / 255 | ((px[2 * i + 1][3] * 15 + 127) / 255) << 4);
    } else if (f == F_DXT4 || f == F_DXT5) {
        uint8_t a0 = amax, a1 = amin;
        if (a0 == a1) { if (a1) --a1; else ++a0; }
        uint8_t ap[8] = {a0, a1};
        for (int k = 1; k < 7; ++k) ap[k + 1] = (uint8_t)(((7 - k) * a0 + k * a1) / 7);
        uint64_t bits = 0;
        for (int i = 0; i < 16; ++i) {
            int best = 0, bd = 1 << 30;
            for (int k = 0; k < 8; ++k) { int d = std::abs(px[i][3] - ap[k]); if (d < bd) { bd = d; best = k; } }
            bits |= (uint64_t)best << (3 * i);
        }
        b[0] = a0; b[1] = a1;
        for (int k = 0; k < 6; ++k) b[2 + k] = (uint8_t)(bits >> (8 * k));
    }
}
// Tightly packed RGBA8 (w x h) to format f at dst (rows `pitch` bytes apart). False if f isn't one this writes.
static bool from_rgba(uint32_t f, const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pitch) {
    if (is_dxt(f)) {
        uint32_t bs = f == F_DXT1 ? 8 : 16;
        for (uint32_t by = 0; by < (h + 3) / 4; ++by)
            for (uint32_t bx = 0; bx < (w + 3) / 4; ++bx) {
                uint8_t px[16][4];
                for (int i = 0; i < 16; ++i) {
                    uint32_t x = std::min(w - 1, bx * 4 + (i & 3)), y = std::min(h - 1, by * 4 + (i >> 2));
                    memcpy(px[i], rgba + ((size_t)y * w + x) * 4, 4);
                }
                encode_dxt_block(f, px, dst + by * pitch + bx * bs);
            }
        return true;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = rgba + (size_t)y * w * 4;
        uint8_t* d = dst + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; ++x, s += 4) {
            switch (f) {
            case F_A8R8G8B8: case F_X8R8G8B8: d[4 * x] = s[2]; d[4 * x + 1] = s[1]; d[4 * x + 2] = s[0]; d[4 * x + 3] = f == F_A8R8G8B8 ? s[3] : 255; break;
            case F_A8B8G8R8: case F_X8B8G8R8: memcpy(d + 4 * x, s, 4); if (f == F_X8B8G8R8) d[4 * x + 3] = 255; break;
            case F_R8G8B8: d[3 * x] = s[2]; d[3 * x + 1] = s[1]; d[3 * x + 2] = s[0]; break;
            case F_R5G6B5: { uint16_t v = to565(s); d[2 * x] = (uint8_t)v; d[2 * x + 1] = (uint8_t)(v >> 8); break; }
            case F_X1R5G5B5: case F_A1R5G5B5: {
                uint16_t v = (uint16_t)((s[0] * 31 + 127) / 255 << 10 | (s[1] * 31 + 127) / 255 << 5 | (s[2] * 31 + 127) / 255 |
                                        (f == F_X1R5G5B5 || s[3] >= 128 ? 0x8000 : 0));
                d[2 * x] = (uint8_t)v; d[2 * x + 1] = (uint8_t)(v >> 8);
                break;
            }
            case F_A4R4G4B4: case F_X4R4G4B4: {
                uint16_t v = (uint16_t)((f == F_X4R4G4B4 ? 15 : (s[3] * 15 + 127) / 255) << 12 | (s[0] * 15 + 127) / 255 << 8 |
                                        (s[1] * 15 + 127) / 255 << 4 | (s[2] * 15 + 127) / 255);
                d[2 * x] = (uint8_t)v; d[2 * x + 1] = (uint8_t)(v >> 8);
                break;
            }
            case F_A8: d[x] = s[3]; break;
            case F_L8: d[x] = (uint8_t)((s[0] * 77 + s[1] * 150 + s[2] * 29) >> 8); break;
            case F_A8L8: d[2 * x] = (uint8_t)((s[0] * 77 + s[1] * 150 + s[2] * 29) >> 8); d[2 * x + 1] = s[3]; break;
            case F_A4L4: d[x] = (uint8_t)(((s[0] * 77 + s[1] * 150 + s[2] * 29) >> 8) * 15 / 255 | (s[3] * 15 / 255) << 4); break;
            default: return false;
            }
        }
    }
    return true;
}

// ------------------------------------------------------------------ host objects
struct Device;
struct Tex;

struct Surf {
    uint32_t obj = 0;
    Tex* tex = nullptr;     // parent texture (nullptr for standalone)
    int face = 0, level = 0;
    uint32_t w = 0, h = 0, fmt = 0, usage = 0, pool = 0;
    GLuint gl_tex = 0;       // standalone colour render target
    GLuint gl_rb = 0;        // depth/stencil renderbuffer
    uint32_t lockmem = 0;    // guest memory used for LockRect
    bool is_backbuffer = false;
    GLenum rt_internal = GL_RGBA8;
};

struct Tex {
    uint32_t obj = 0;
    int kind = 0;           // 0 = 2D, 1 = cube, 2 = volume
    uint32_t w = 0, h = 0, d = 1, levels = 1, fmt = 0, usage = 0, pool = 0;
    GLuint gl = 0;
    GLenum target = GL_TEXTURE_2D;
    std::vector<uint32_t> mem;     // guest staging memory per (face * levels + level)
    std::vector<uint32_t> surfs;   // guest surface objects per (face * levels + level)
    bool is_rt = false;
    GLenum rt_internal = GL_RGBA8;   // what a render target texture was made as (float targets stay float)
    bool allocated = false;
    uint32_t skip = 0;      // "Half-size big textures": the GPU copy leaves out this many of the largest levels
    GLenum cfmt = 0;        // "DXT textures to the GPU compressed": the GL format they're kept in (0: decoded to RGBA)
    uint32_t lw(int l) const { return std::max(1u, w >> l); }
    uint32_t lh(int l) const { return std::max(1u, h >> l); }
};

struct Buf {
    uint32_t obj = 0;
    uint32_t mem = 0, size = 0, usage = 0, fmt = 0, fvf = 0, pool = 0;
    GLuint gl = 0;
    uint32_t dirty_lo = 0xFFFFFFFFu, dirty_hi = 0;
    bool index = false;
};

struct VElem { uint16_t stream, offset; uint8_t type, method, usage, index; };
struct VDecl { uint32_t obj = 0; std::vector<VElem> elems; uint32_t fvf = 0; };

struct Shader {
    uint32_t obj = 0;
    TranslatedShader tr;
    GLuint gl = 0;
};

struct StateSnap;
struct SnapMask;
struct StateBlockH { uint32_t obj = 0; uint32_t type = 1; StateSnap* snap = nullptr; SnapMask* mask = nullptr; };

struct Program {
    GLuint prog = 0;
    GLint loc_c = -1, loc_ci = -1, loc_cb = -1, loc_pc = -1, loc_pci = -1, loc_pcb = -1;
    GLint loc_posfix = -1, loc_bgra = -1, loc_atfunc = -1, loc_atref = -1, loc_srgbw = -1, loc_srgbt = -1;
    int last_srgbw = -1, last_srgbt = -1;
    GLint loc_samp[16];
    GLint ff_loc[32];
    bool ok = false;
    // Uniform shadow copies: GL keeps uniform values per program, so only what changed since this
    // program last drew needs sending.
    std::vector<GLint> c_elem, pc_elem;   // location of each c[i] / pc[i] (-1 past the active size)
    uint32_t vs_seen = 0, ps_seen = 0;    // constant serial at the last upload
    int32_t last_ci[16][4], last_pci[16][4];
    uint32_t last_cb[16], last_pcb[16];
    bool ints_valid = false;
    float last_posfix[2] = {0, 0};
    int last_atf = -999, last_bgra = -1;
    float last_atr = -1;
    const void* bgra_decl = nullptr;
    int bgra_val = 0;
    struct FFU {
        float wvp[16], wv[16], vp[4], posfix[4], amb[4], ldir[16], ldif[16], md[4], ma[4], fogp[4], tf[4], fc[4];
        int colvtx, atf;
        float atr;
        float me[4];      // material emissive
        int msrc[4];      // material sources (diffuse, ambient, emissive): 0 material, 1 colour 1, 2 colour 2
    } ffu;
    bool ffu_valid = false;
    std::string src_vs, src_fs;   // fixed-function programs: their sources, for pairing with one shader
};

struct Stream { Buf* buf = nullptr; uint32_t offset = 0, stride = 0; };

struct Device {
    uint32_t obj = 0;
    uint32_t d3d9 = 0;
    uint32_t focus_wnd = 0;   // CreateDevice's focus window
    uint32_t pp[14] = {};
    Surf* backbuffer = nullptr;
    Surf* autodepth = nullptr;
    Surf* rt[4] = {};
    Surf* ds = nullptr;
    uint32_t rs[256] = {};
    uint32_t tss[8][33] = {};
    uint32_t ss[20][14] = {};
    Tex* tex[20] = {};
    float transforms[512][16] = {};
    uint32_t viewport[6] = {};
    int32_t scissor[4] = {};
    float vsc[256][4] = {}, psc[224][4] = {};
    int32_t vsi[16][4] = {}, psi[16][4] = {};
    uint32_t vsb[16] = {}, psb[16] = {};
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    VDecl* decl = nullptr;
    uint32_t fvf = 0;
    Stream streams[16];
    // SetStreamSourceFreq: D3DSTREAMSOURCE_INDEXEDDATA (0x40000000) | instances on the geometry stream,
    // D3DSTREAMSOURCE_INSTANCEDATA (0x80000000) | step on the per-instance ones; 1 = plain vertex data
    uint32_t freq[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    Buf* ib = nullptr;
    std::map<std::pair<Shader*, Shader*>, Program> programs;
    std::map<std::string, Program> ff_programs;
    // a vertex shader with the fixed-function pixel stages, or the fixed-function vertex stage with a pixel shader
    std::map<std::tuple<Program*, Shader*, Shader*>, Program> mixed_programs;
    std::map<std::pair<GLuint, GLuint>, GLuint> fbos;
    std::map<std::vector<uint64_t>, GLuint> mrt_fbos;   // with more than one colour target (SetRenderTarget 1-3)
    GLuint vao = 0, up_vbo = 0, up_ibo = 0;
    GLuint blit_prog = 0, blit_vbo = 0;
    uint16_t gamma[3][256];       // D3DGAMMARAMP, applied when the frame goes to the screen
    bool gamma_identity = true, gamma_dirty = false;
    GLuint gamma_tex = 0;
    GLuint fb_copy_tex = 0;
    GLenum fb_copy_internal = GL_RGBA8;
    uint32_t fb_copy_w = 0, fb_copy_h = 0;
    GLuint samplers[16] = {};
    std::unordered_map<uint32_t, VDecl*> fvf_decls;
    int frame = 0;
    bool in_scene = false;
    float material[17] = {};
    float lights[8][26] = {};
    bool light_on[8] = {};
    // constant change serials (see Program::vs_seen)
    uint32_t cser = 1;
    uint32_t vsc_ser[256], psc_ser[224];
    uint32_t vs_last = 1, ps_last = 1;  // newest serial in each bank
};

// Everything outside setup_draw that touches GL binding/enable state bumps this, which makes the
// draw-path caches below re-send their state on the next draw.
static uint32_t g_gl_epoch = 1;
static inline void gl_touched() { ++g_gl_epoch; }
// Runs f where GL is: now, or (with the drawing thread) recorded to run there. f must take its inputs by value.
template <class F> static void on_gl(F f) { if (kgt::direct()) f(); else kgt::defer(std::move(f)); }
// "render_thread" in the game's config (rt_start.cpp): CreateDevice moves GL to a drawing thread
static bool g_want_render_thread = false;
void d3d9_use_render_thread(bool on) { g_want_render_thread = on; }
static uint64_t g_up_bytes, g_vb_bytes;  // streamed vertex data since the last perf line: *UP draws, locked buffers

// Streaming ring for DrawPrimitiveUP data. Split into 3 segments; a frame (or an overflowing run of
// draws) fills one segment, then a fence marks it and the next is reused only once the GPU is done
// with it. Where GL_EXT_buffer_storage exists the buffer stays mapped (writes are a plain memcpy);
// otherwise glBufferSubData is used. Per-draw glMapBufferRange stalls badly on Adreno.
struct StreamRing {
    GLenum target = 0;
    GLuint buf = 0;
    uint8_t* ptr = nullptr;
    uint32_t seg = 0, cur = 0, off = 0;
    GLsync fence[3] = {};
};
static StreamRing g_vring, g_iring;
typedef void (*PFN_BufferStorageEXT)(GLenum, GLsizeiptr, const void*, GLbitfield);
static constexpr GLbitfield k_map_persistent = 0x0040, k_map_coherent = 0x0080;  // GL_MAP_PERSISTENT/COHERENT_BIT_EXT

static void ring_init(StreamRing& r, GLenum target, uint32_t seg_bytes) {
    if (!kgt::direct()) { kgt::sync([&] { ring_init(r, target, seg_bytes); }); return; }
    r.target = target;
    r.seg = seg_bytes;
    glGenBuffers(1, &r.buf);
    glBindBuffer(target, r.buf);
    static PFN_BufferStorageEXT storage = [] {
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        PFN_BufferStorageEXT f = nullptr;
        if (ext && strstr(ext, "GL_EXT_buffer_storage")) f = (PFN_BufferStorageEXT)eglGetProcAddress("glBufferStorageEXT");
        krt::log("UP stream buffers: %s", f ? "persistent mapping" : "glBufferSubData");
        return f;
    }();
    if (storage) {
        storage(target, (GLsizeiptr)seg_bytes * 3, nullptr, GL_MAP_WRITE_BIT | k_map_persistent | k_map_coherent);
        r.ptr = (uint8_t*)glMapBufferRange(target, 0, (GLsizeiptr)seg_bytes * 3, GL_MAP_WRITE_BIT | k_map_persistent | k_map_coherent);
    }
    if (!r.ptr) glBufferData(target, (GLsizeiptr)seg_bytes * 3, nullptr, GL_STREAM_DRAW);
}

// Marks segment `done` with a fence and waits until the GPU has finished with segment `next`.
static void ring_fences(StreamRing& r, uint32_t done, uint32_t next) {
    if (r.fence[done]) glDeleteSync(r.fence[done]);
    r.fence[done] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (r.fence[next]) {
        glClientWaitSync(r.fence[next], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(r.fence[next]);
        r.fence[next] = nullptr;
    }
}
// Moves on to the next segment, waiting until the GPU has finished reading it.
static void ring_next(StreamRing& r) {
    if (!r.buf) return;
    if (!kgt::direct()) {   // the fences live on the drawing thread (it writes the segments, in order)
        uint32_t done = r.cur, next = (r.cur + 1) % 3;
        StreamRing* rp = &r;
        kgt::defer([rp, done, next] { ring_fences(*rp, done, next); });
        r.cur = next;
        r.off = 0;
        return;
    }
    if (r.fence[r.cur]) glDeleteSync(r.fence[r.cur]);
    r.fence[r.cur] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    r.cur = (r.cur + 1) % 3;
    r.off = 0;
    if (r.fence[r.cur]) {
        glClientWaitSync(r.fence[r.cur], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(r.fence[r.cur]);
        r.fence[r.cur] = nullptr;
    }
}

static std::mutex g_mu;
static ComClass c_d3d9{"IDirect3D9", {}}, c_dev{"IDirect3DDevice9", {}}, c_tex{"IDirect3DTexture9", {}},
    c_cube{"IDirect3DCubeTexture9", {}}, c_vol{"IDirect3DVolumeTexture9", {}}, c_volume{"IDirect3DVolume9", {}}, c_surf{"IDirect3DSurface9", {}},
    c_vb{"IDirect3DVertexBuffer9", {}}, c_ib{"IDirect3DIndexBuffer9", {}}, c_decl{"IDirect3DVertexDeclaration9", {}},
    c_vs{"IDirect3DVertexShader9", {}}, c_ps{"IDirect3DPixelShader9", {}}, c_sb{"IDirect3DStateBlock9", {}},
    c_query{"IDirect3DQuery9", {}}, c_swap{"IDirect3DSwapChain9", {}};

static Device* g_dev = nullptr;
template <typename T> static T* H(uint32_t obj) { return obj ? (T*)com_host(obj) : nullptr; }
// Direct3D called from another thread than the one that made the device: Gamebryo games (The Guild 2) draw their
// loading screens from a loading thread while the main thread loads. That thread gets a GL context of its own that
// shares the device's textures, buffers and shaders, so what it makes and fills is there for the main thread (each
// call is flushed); its drawing goes nowhere (the window's surface stays with the main thread). The draw caches are
// reset after each such call, since its binds don't change the main thread's GL state. (KILN_D3DTHREAD logs them)
static std::thread::id g_gl_thread;
bool d3d_thread_check(const char* name) {
    if (g_gl_thread == std::thread::id() || std::this_thread::get_id() == g_gl_thread) return false;
    thread_local int state = 0;   // 0 not yet, 1 has a shared context, 2 couldn't get one
    if (!state) {
        state = kplat::gl_acquire_shared() ? 1 : 2;
        if (state == 1) kgt::t_direct = true;   // (its own context: GL directly, not through the drawing thread)
        log("Direct3D from a second thread: %s", state == 1 ? "on a shared GL context" : "no GL context could be made for it");
    }
    static std::atomic<int> logged{0};
    if (kiln_switch("KILN_D3DTHREAD") && logged.fetch_add(1) < 200) log("D3D from another thread: %s", name);
    return true;
}
void d3d_thread_done() {
    glFlush();
    ++g_gl_epoch;
}

Device* d3d9_device_from(uint32_t obj) { return H<Device>(obj); }

// ------------------------------------------------------------------ GL helpers
static GLuint compile(GLenum type, const std::string& src, std::string& log_) {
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
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[4096];
        glGetShaderInfoLog(s, sizeof buf, nullptr, buf);
        log_ = buf;
        glDeleteShader(s);
        return 0;
    }
    return s;
}
static GLuint link(GLuint vs, GLuint fs, std::string& log_) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[4096];
        glGetProgramInfoLog(p, sizeof buf, nullptr, buf);
        log_ = buf;
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

// Linked programs are kept on disk (save folder/shadercache) as the driver's own binaries, so a shader
// is compiled once per phone instead of the first time it's seen in every session. Keyed by the driver
// and both sources; a binary the driver refuses (e.g. after a driver update) is simply rebuilt.
static uint64_t fnv64(uint64_t h, const std::string& s) {
    for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
    return h;
}
static std::string shader_cache_dir() {
    static std::string dir;
    if (dir.empty() && !g_proc.save_dir.empty()) {
        dir = g_proc.save_dir + "/shadercache";
        mkdir(dir.c_str(), 0755);
    }
    return dir;
}
// Programs read from the cache while the device is created (a loading screen), so the first draw that needs one
// doesn't stall on reading and loading it. Each is handed out once, then later requests read the file as before.
static std::unordered_map<uint64_t, GLuint> g_prog_pool;
static GLuint load_program_binary(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    std::vector<uint8_t> data;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    if (data.size() <= 4) return 0;
    GLenum fmt;
    memcpy(&fmt, data.data(), 4);
    GLuint p = glCreateProgram();
    glProgramBinary(p, fmt, data.data() + 4, (GLsizei)(data.size() - 4));
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (ok) return p;
    glDeleteProgram(p);
    return 0;
}
static void preload_shader_cache() {
    if (!kgt::direct()) { kgt::sync([] { preload_shader_cache(); }); return; }
    std::string dir = shader_cache_dir();
    if (dir.empty()) return;
    double t0 = now_seconds();
    int n = 0;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string name = e->d_name;
            if (name.size() != 20 || name.compare(16, 4, ".bin") != 0) continue;
            uint64_t h = strtoull(name.substr(0, 16).c_str(), nullptr, 16);
            if (g_prog_pool.count(h)) continue;
            if (GLuint p = load_program_binary(dir + "/" + name)) { g_prog_pool[h] = p; ++n; }
        }
        closedir(d);
    }
    if (n) log("shader cache: %d programs read ahead in %.0f ms", n, (now_seconds() - t0) * 1000.0);
}
static GLuint build_program(const std::string& vs, const std::string& fs_in, std::string& err) {
    if (!kgt::direct()) return kgt::sync([&] { return build_program(vs, fs_in, err); });   // (whole, on the drawing thread)
    std::string fs = kplat::perf_fs(fs_in);   // the "medium precision pixel shaders" switch
    if (const char* hk = getenv("KILN_PSHACK")) {   // desktop testing: "find<TAB>replace" lines applied to matching shaders
        if (FILE* f = fopen(hk, "r")) {
            char ln[2048];
            std::string marker;
            bool first = true, hit = false;
            while (fgets(ln, sizeof ln, f)) {
                std::string l = ln;
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                if (first) { marker = l; first = false; hit = fs.find(marker) != std::string::npos; continue; }   // (every shader with it)
                if (!hit) break;
                size_t tab = l.find('\t');
                if (tab == std::string::npos) continue;
                std::string a = l.substr(0, tab), b = l.substr(tab + 1);
                size_t at = fs.find(a);
                if (at != std::string::npos) fs.replace(at, a.size(), b);
                else log("PSHACK: not found: %s", a.c_str());
            }
            if (hit) log("PSHACK applied");
            fclose(f);
        }
    }
    static std::string driver = std::string((const char*)glGetString(GL_RENDERER)) + "|" + (const char*)glGetString(GL_VERSION);
    uint64_t h = fnv64(fnv64(fnv64(1469598103934665603ull, driver), vs), "\x01" + fs);
    char name[32];
    snprintf(name, sizeof name, "/%016llx.bin", (unsigned long long)h);
    std::string dir = shader_cache_dir();
    std::string path = dir.empty() ? std::string() : dir + name;
    static int hits = 0, misses = 0;
    auto pooled = g_prog_pool.find(h);
    if (pooled != g_prog_pool.end()) {
        GLuint p = pooled->second;
        g_prog_pool.erase(pooled);
        if (++hits % 50 == 1) log("shader cache: %d loaded, %d built", hits, misses);
        return p;
    }
    if (!path.empty()) {
        if (FILE* f = fopen(path.c_str(), "rb")) {
            std::vector<uint8_t> data;
            uint8_t buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
            fclose(f);
            if (data.size() > 4) {
                GLenum fmt;
                memcpy(&fmt, data.data(), 4);
                GLuint p = glCreateProgram();
                glProgramBinary(p, fmt, data.data() + 4, (GLsizei)(data.size() - 4));
                GLint ok = 0;
                glGetProgramiv(p, GL_LINK_STATUS, &ok);
                if (ok) { if (++hits % 50 == 1) log("shader cache: %d loaded, %d built", hits, misses); return p; }
                glDeleteProgram(p);
            }
        }
    }
    misses++;
    GLuint v = compile(GL_VERTEX_SHADER, vs, err);
    GLuint f = v ? compile(GL_FRAGMENT_SHADER, fs, err) : 0;
    if (!v || !f) { if (v) glDeleteShader(v); return 0; }
    GLuint p = glCreateProgram();
    glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[4096];
        glGetProgramInfoLog(p, sizeof buf, nullptr, buf);
        err = buf;
        glDeleteProgram(p);
        return 0;
    }
    if (!path.empty()) {
        GLint len = 0;
        glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
        if (len > 0) {
            std::vector<uint8_t> data(4 + (size_t)len);
            GLenum fmt = 0;
            GLsizei got = 0;
            glGetProgramBinary(p, len, &got, &fmt, data.data() + 4);
            memcpy(data.data(), &fmt, 4);
            std::string tmp = path + ".tmp";
            if (got > 0) {
                if (FILE* o = fopen(tmp.c_str(), "wb")) {
                    bool good = fwrite(data.data(), 1, 4 + (size_t)got, o) == 4 + (size_t)got;
                    fclose(o);
                    if (good) rename(tmp.c_str(), path.c_str()); else remove(tmp.c_str());
                }
            }
        }
    }
    return p;
}

static bool has_s3tc() {
    static int v = -1;
    if (v < 0) {
        v = 0;
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i)
            if (const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i))
                if (!strcmp(e, "GL_EXT_texture_compression_s3tc")) v = 1;
        log("DXT textures to the GPU compressed: %s", v ? "on" : "this GPU can't (no GL_EXT_texture_compression_s3tc), decoded as before");
    }
    return v != 0;
}

// render targets in the game's own precision: float (HDR) and 10-bit targets stay float / 10-bit instead of 8-bit, which
// would clamp lighting above 1 and band the darks before the game's tone mapping (Alan Wake's American Nightmare)
static int g_float_rt = -1, g_float_blend = 0, g_float_linear = 0;
static bool has_float_rt() {
    if (g_float_rt < 0) {
        g_float_rt = 0;
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i)
            if (const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i)) {
                if (!strcmp(e, "GL_EXT_color_buffer_float")) g_float_rt = 1;
                if (!strcmp(e, "GL_EXT_float_blend")) g_float_blend = 1;
                if (!strcmp(e, "GL_OES_texture_float_linear")) g_float_linear = 1;
            }
        if (const char* e = getenv("KILN_FLOAT_RT")) g_float_rt = atoi(e) ? g_float_rt : 0;   // desktop testing
        log("float render targets: %s%s%s", g_float_rt ? "on" : "this GPU can't (no GL_EXT_color_buffer_float), 8-bit as before",
            g_float_rt ? (g_float_blend ? ", 32-bit blending" : ", no 32-bit blending") : "",
            g_float_rt ? (g_float_linear ? ", 32-bit filtering" : ", no 32-bit filtering") : "");
        // a 32-bit float target is used as 16-bit unless the GPU can both blend into it and filter it (sampled with
        // linear filtering, an unfilterable one reads as black)
        g_float_blend = g_float_blend && g_float_linear;
    }
    return g_float_rt != 0;
}
struct RtFormat { GLenum internal = GL_RGBA8, format = GL_RGBA, type = GL_UNSIGNED_BYTE; bool one_g = false, one_b = false; };
static RtFormat rt_format(uint32_t fmt) {
    RtFormat f;
    bool fl = has_float_rt();
    switch (fmt) {
    case F_A16B16G16R16F: if (fl) { f.internal = GL_RGBA16F; f.type = GL_HALF_FLOAT; } break;
    // a 32-bit float target can only be blended into with GL_EXT_float_blend; without it, a draw blending into one
    // fails outright, so they're 16-bit there
    case F_A32B32G32R32F: if (fl) { f.internal = g_float_blend ? GL_RGBA32F : GL_RGBA16F; f.type = g_float_blend ? GL_FLOAT : GL_HALF_FLOAT; } break;
    case F_R16F: if (fl) { f.internal = GL_R16F; f.format = GL_RED; f.type = GL_HALF_FLOAT; f.one_g = f.one_b = true; } break;
    case F_R32F: if (fl) { f.internal = g_float_blend ? GL_R32F : GL_R16F; f.format = GL_RED; f.type = g_float_blend ? GL_FLOAT : GL_HALF_FLOAT; f.one_g = f.one_b = true; } break;
    case F_G16R16F: if (fl) { f.internal = GL_RG16F; f.format = GL_RG; f.type = GL_HALF_FLOAT; f.one_b = true; } break;
    case F_G32R32F: if (fl) { f.internal = g_float_blend ? GL_RG32F : GL_RG16F; f.format = GL_RG; f.type = g_float_blend ? GL_FLOAT : GL_HALF_FLOAT; f.one_b = true; } break;
    case F_A2B10G10R10: case F_A2R10G10B10: f.internal = GL_RGB10_A2; f.type = GL_UNSIGNED_INT_2_10_10_10_REV; break;
    default: break;
    }
    static std::set<uint32_t> told;   // the render target formats the game uses, once each
    if (told.insert(fmt).second) log("d3d9: render target format %u -> GL %04X", fmt, f.internal);
    return f;
}
// Float textures the game fills itself (LockRect) keep their float data: they went through the 8-bit converter, which
// clamped them to 0..1 (Alan Wake's American Nightmare's sky and ambient colour tables), and into a texture made as a
// float render target the 8-bit upload failed outright. 32-bit ones stay 32-bit where the GPU can filter them.
static bool is_float_fmt(uint32_t f) { return f >= F_R16F && f <= F_A32B32G32R32F; }
static RtFormat tex_float_format(uint32_t fmt) {
    has_float_rt();   // (reads the extensions)
    RtFormat f;
    bool f32 = g_float_linear != 0;
    switch (fmt) {
    case F_A16B16G16R16F: f.internal = GL_RGBA16F; f.type = GL_HALF_FLOAT; break;
    case F_A32B32G32R32F: f.internal = f32 ? GL_RGBA32F : GL_RGBA16F; f.type = f32 ? GL_FLOAT : GL_HALF_FLOAT; break;
    case F_R16F: f.internal = GL_R16F; f.format = GL_RED; f.type = GL_HALF_FLOAT; f.one_g = f.one_b = true; break;
    case F_R32F: f.internal = f32 ? GL_R32F : GL_R16F; f.format = GL_RED; f.type = f32 ? GL_FLOAT : GL_HALF_FLOAT; f.one_g = f.one_b = true; break;
    case F_G16R16F: f.internal = GL_RG16F; f.format = GL_RG; f.type = GL_HALF_FLOAT; f.one_b = true; break;
    case F_G32R32F: f.internal = f32 ? GL_RG32F : GL_RG16F; f.format = GL_RG; f.type = f32 ? GL_FLOAT : GL_HALF_FLOAT; f.one_b = true; break;
    }
    return f;
}
static uint16_t f32_to_f16(float v) {
    uint32_t x; memcpy(&x, &v, 4);
    uint32_t sign = (x >> 16) & 0x8000, e = (x >> 23) & 0xFF, m = x & 0x7FFFFF;
    if (e == 0xFF) return (uint16_t)(sign | 0x7C00 | (m ? 0x200 : 0));
    int ne = (int)e - 127 + 15;
    if (ne >= 31) return (uint16_t)(sign | 0x7C00);
    if (ne <= 0) { if (ne < -10) return (uint16_t)sign; m |= 0x800000; return (uint16_t)(sign | (m >> (14 - ne))); }
    return (uint16_t)(sign | (ne << 10) | (m >> 13));
}
// Uploads one level of a float texture from the game's memory as float data; false when it isn't stored as float.
static bool float_upload(Tex* t, GLenum tg, int gl_level, const uint8_t* src, uint32_t w, uint32_t h) {
    if (!is_float_fmt(t->fmt)) return false;
    GLenum in = t->rt_internal;
    bool half_dst = in == GL_RGBA16F || in == GL_R16F || in == GL_RG16F;
    bool full_dst = in == GL_RGBA32F || in == GL_R32F || in == GL_RG32F;
    if (!half_dst && !full_dst) return false;
    int comps = (t->fmt == F_A16B16G16R16F || t->fmt == F_A32B32G32R32F) ? 4 : (t->fmt == F_G16R16F || t->fmt == F_G32R32F) ? 2 : 1;
    bool half_src = t->fmt == F_A16B16G16R16F || t->fmt == F_R16F || t->fmt == F_G16R16F;
    uint32_t pitch = pitch_of(t->fmt, w), row = w * comps * (half_src ? 2 : 4);
    std::vector<uint8_t> out((size_t)w * h * comps * (half_dst ? 2 : 4));
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src + (size_t)y * pitch;
        uint8_t* d = &out[(size_t)y * w * comps * (half_dst ? 2 : 4)];
        if (half_src == half_dst) memcpy(d, s, row);
        else for (uint32_t i = 0; i < w * comps; ++i) {   // only 32-bit to 16-bit happens (16-bit sources go to 16-bit)
            float v; memcpy(&v, s + 4 * i, 4);
            uint16_t hv = f32_to_f16(v); memcpy(d + 2 * i, &hv, 2);
        }
    }
    GLenum fmt = comps == 4 ? GL_RGBA : comps == 2 ? GL_RG : GL_RED;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(tg, gl_level, 0, 0, (GLsizei)w, (GLsizei)h, fmt, half_dst ? GL_HALF_FLOAT : GL_FLOAT, out.data());
    static std::set<uint32_t> told;
    if (told.insert(t->fmt).second) log("d3d9: the game fills float textures (format %u) itself: uploaded as float", t->fmt);
    return true;
}

// Direct3D gives 1 for the channels a one- or two-channel float format lacks; GL gives 0
static void rt_format_swizzle(GLenum target, const RtFormat& f) {
    if (f.one_g) glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_ONE);
    if (f.one_b) glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_ONE);
}

// A new render target starts out zeroed. GL leaves a new texture's contents undefined: desktop drivers hand out zeroed
// memory, but phone drivers (Adreno) can hand back a freed texture's old pixels. A game that reads a target before every
// pixel of it is drawn (Alan Wake's American Nightmare's lighting passes only touch lit areas) then picks up garbage
// (another pass's depth values as alpha, ~35): hard-edged black / cyan / white blotches. DXVK zeroes them as well.
static void zero_new_target(GLenum target, GLuint tex, uint32_t levels, uint32_t w, uint32_t h) {
    if (!kgt::direct()) { kgt::defer([=] { zero_new_target(target, tex, levels, w, h); }); return; }
    static GLuint fbo = 0;
    if (!fbo) glGenFramebuffers(1, &fbo);
    GLint prev = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean cm[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, cm);
    GLfloat cc[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 0);
    for (uint32_t l = 0; l < std::max(1u, levels); ++l) {
        if ((w >> l) == 0 && (h >> l) == 0) break;
        for (int f = 0; f < (target == GL_TEXTURE_CUBE_MAP ? 6 : 1); ++f) {
            GLenum tg = target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D;
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tg, tex, (GLint)l);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) glClear(GL_COLOR_BUFFER_BIT);
        }
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev);
    if (sc) glEnable(GL_SCISSOR_TEST);
    glColorMask(cm[0], cm[1], cm[2], cm[3]);
    glClearColor(cc[0], cc[1], cc[2], cc[3]);
}

static void tex_alloc(Tex* t) {
    if (t->allocated) return;
    gl_touched();
    glGenTextures(1, &t->gl);
    glBindTexture(t->target, t->gl);
    // the per-game performance switches, for plain 2D textures the game fills itself
    if (t->kind == 0 && !t->is_rt) {
        if (kplat::perf(kplat::PERF_HALF_TEX) && t->levels > 1 && !(t->usage & 0x400) && !is_float_fmt(t->fmt) && std::max(t->w, t->h) >= 1024)
            t->skip = 1;   // (not with D3DUSAGE_AUTOGENMIPMAP: only the largest level comes from the game there)
        uint32_t bw = t->lw(t->skip), bh = t->lh(t->skip);
        if (kplat::perf(kplat::PERF_DXT_GPU) && is_dxt(t->fmt) && bw % 4 == 0 && bh % 4 == 0 && has_s3tc())
            t->cfmt = t->fmt == F_DXT1 ? 0x83F1 : (t->fmt == F_DXT2 || t->fmt == F_DXT3) ? 0x83F2 : 0x83F3;   // DXT1 (RGBA), DXT3, DXT5
        if (t->cfmt) {
            glTexStorage2D(GL_TEXTURE_2D, (GLsizei)(t->levels - t->skip), t->cfmt, (GLsizei)bw, (GLsizei)bh);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)(t->levels - t->skip) - 1);
            t->allocated = true;
            return;
        }
    }
    RtFormat rf;
    if (t->is_rt && !is_depth(t->fmt) && t->kind != 2) rf = rt_format(t->fmt);
    else if (is_float_fmt(t->fmt) && t->kind != 2) rf = tex_float_format(t->fmt);
    if (rf.internal != GL_RGBA8) {   // a float or 10-bit render target texture
        for (uint32_t l = 0; l < t->levels; ++l) {
            if (t->kind == 1)
                for (int f = 0; f < 6; ++f)
                    glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, rf.internal, t->lw(l), t->lw(l), 0, rf.format, rf.type, nullptr);
            else
                glTexImage2D(GL_TEXTURE_2D, l, rf.internal, t->lw(l), t->lh(l), 0, rf.format, rf.type, nullptr);
        }
        rt_format_swizzle(t->target, rf);
        glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, (GLint)t->levels - 1);
        t->rt_internal = rf.internal;
        t->allocated = true;
        zero_new_target(t->target, t->gl, t->levels, t->w, t->h);
        return;
    }
    for (uint32_t l = 0; l + t->skip < t->levels; ++l) {
        if (t->kind == 1) {
            for (int f = 0; f < 6; ++f)
                glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, l, GL_RGBA8, t->lw(l), t->lw(l), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        } else if (t->kind == 2) {
            glTexImage3D(GL_TEXTURE_3D, l, GL_RGBA8, t->lw(l), t->lh(l), std::max(1u, t->d >> l), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        } else {
            glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, t->lw(l + t->skip), t->lh(l + t->skip), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
    }
    glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, (GLint)(t->levels - t->skip) - 1);
    t->allocated = true;
    if (t->is_rt && t->kind != 2 && !is_depth(t->fmt)) zero_new_target(t->target, t->gl, t->levels, t->w, t->h);
}

static void tex_upload(Tex* t, int face, int level) {
    uint32_t idx = face * t->levels + level;
    if (idx >= t->mem.size() || !t->mem[idx]) return;
    gl_touched();
    tex_alloc(t);
    uint32_t w = t->lw(level), h = t->kind == 1 ? t->lw(level) : t->lh(level);
    std::vector<uint8_t> rgba;
    if (t->kind == 2) {
        uint32_t dd = std::max(1u, t->d >> level);
        std::vector<uint8_t> all;
        for (uint32_t z = 0; z < dd; ++z) {
            to_rgba(t->fmt, KMEM + t->mem[idx] + z * level_bytes(t->fmt, w, h), w, h, pitch_of(t->fmt, w), rgba);
            all.insert(all.end(), rgba.begin(), rgba.end());
        }
        glBindTexture(GL_TEXTURE_3D, t->gl);
        glTexSubImage3D(GL_TEXTURE_3D, level, 0, 0, 0, w, h, dd, GL_RGBA, GL_UNSIGNED_BYTE, all.data());
        return;
    }
    if (level < (int)t->skip) return;   // a level the GPU copy leaves out (half-size switch)
    int gl_level = level - (int)t->skip;
    glBindTexture(t->target, t->gl);
    if (t->cfmt) {   // the blocks as they are
        glCompressedTexSubImage2D(GL_TEXTURE_2D, gl_level, 0, 0, (GLsizei)w, (GLsizei)h, t->cfmt, (GLsizei)level_bytes(t->fmt, w, h), KMEM + t->mem[idx]);
        return;
    }
    if (is_dxt(t->fmt)) {   // the GPU decodes it where it can (a phone whose driver takes no S3TC)
        int bc = t->fmt == F_DXT1 ? 1 : (t->fmt == F_DXT2 || t->fmt == F_DXT3) ? 2 : 3;
        GLenum tg = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        if (!kgt::direct()) {   // decoded on the drawing thread (from a copy), the CPU decoder there if that fails
            uint32_t pitch = pitch_of(t->fmt, w), fmt = t->fmt;
            GLuint gl = t->gl;
            const uint8_t* src = (const uint8_t*)kgt::copy(KMEM + t->mem[idx], level_bytes(t->fmt, w, h));
            kgt::defer([=] {
                if (kgl_bc::decode(bc, tg, gl, gl_level, 0, 0, 0, (int)w, (int)h, src, pitch, log)) return;
                std::vector<uint8_t> px;
                to_rgba(fmt, src, w, h, pitch, px);
                ::glBindTexture(tg == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP, gl);
                ::glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                ::glTexSubImage2D(tg, gl_level, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            });
            kgt::set_unpack_alignment(1);
            return;
        }
        if (kgl_bc::decode(bc, tg, t->gl, gl_level, 0, 0, 0, (int)w, (int)h, KMEM + t->mem[idx], pitch_of(t->fmt, w), log)) return;
    }
    if (float_upload(t, t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D, gl_level, KMEM + t->mem[idx], w, h)) return;
    to_rgba(t->fmt, KMEM + t->mem[idx], w, h, pitch_of(t->fmt, w), rgba);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D, gl_level, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
}

static uint32_t surf_new(Device* d, Surf* s);
static uint32_t tex_new(Device* d, int kind, uint32_t w, uint32_t h, uint32_t dep, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
    Tex* t = new Tex();
    t->kind = kind;
    t->w = w; t->h = kind == 1 ? w : h; t->d = dep;
    if (levels == 0) { levels = 1; uint32_t m = std::max(w, h); while (m > 1) { m >>= 1; levels++; } }
    t->levels = levels; t->usage = usage; t->fmt = fmt; t->pool = pool;
    t->target = kind == 1 ? GL_TEXTURE_CUBE_MAP : kind == 2 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    t->is_rt = (usage & 1) != 0 || is_depth(fmt);
    int faces = kind == 1 ? 6 : 1;
    t->mem.assign(faces * levels, 0);
    t->surfs.assign(faces * levels, 0);
    t->obj = com_new(kind == 1 ? c_cube : kind == 2 ? c_vol : c_tex, t);
    (void)d;
    if (t->is_rt) tex_alloc(t);
    return t->obj;
}

static Surf* tex_surface(Device* d, Tex* t, int face, int level) {
    uint32_t idx = face * t->levels + level;
    if (!t->surfs[idx]) {
        Surf* s = new Surf();
        s->tex = t; s->face = face; s->level = level;
        s->w = t->lw(level); s->h = t->kind == 1 ? t->lw(level) : t->lh(level);
        s->fmt = t->fmt; s->usage = t->usage; s->pool = t->pool;
        t->surfs[idx] = surf_new(d, s);
    }
    return H<Surf>(t->surfs[idx]);
}

static uint32_t surf_new(Device* d, Surf* s) {
    (void)d;
    s->obj = com_new(c_surf, s);
    return s->obj;
}

static Surf* make_rt_surface(uint32_t w, uint32_t h, uint32_t fmt, bool depth) {
    gl_touched();
    Surf* s = new Surf();
    s->w = w; s->h = h; s->fmt = fmt;
    if (depth) {
        glGenRenderbuffers(1, &s->gl_rb);
        glBindRenderbuffer(GL_RENDERBUFFER, s->gl_rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    } else {
        glGenTextures(1, &s->gl_tex);
        glBindTexture(GL_TEXTURE_2D, s->gl_tex);
        RtFormat rf = rt_format(fmt);
        glTexImage2D(GL_TEXTURE_2D, 0, rf.internal, w, h, 0, rf.format, rf.type, nullptr);
        rt_format_swizzle(GL_TEXTURE_2D, rf);
        s->rt_internal = rf.internal;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        zero_new_target(GL_TEXTURE_2D, s->gl_tex, 1, w, h);
    }
    s->usage = depth ? 2 : 1;
    s->obj = com_new(c_surf, s);
    return s;
}

// colour GL texture name + level for a surface (0 if none)
static GLuint surf_color_tex(Surf* s, int* level, GLenum* target) {
    *level = 0;
    *target = GL_TEXTURE_2D;
    if (!s) return 0;
    if (s->tex) {
        tex_alloc(s->tex);
        *level = s->level;
        *target = s->tex->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + s->face : GL_TEXTURE_2D;
        return s->tex->gl;
    }
    return s->gl_tex;
}


// ------------------------------------------------------------------ render-target probe
// For a few frames of each run (around 10 s and 40 s in), each time the game moves to another render target the one
// it leaves is read back at five points, and any NaN, infinity or all-black result is logged with the shaders of
// its last draw (and the first offending pixel shader's code): which pass makes a picture go black or blow out.
// The readbacks stall the GPU, so only those frames do it.
struct Probe {
    int draws = 0;
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    int bad = 0;
    bool dumped_glsl = false;
    bool dumped_neg = false;
    // state at the pass's last draw (by the time the target changes the game may already have rebound things)
    const Tex* tex[16] = {};
    uint32_t ss[16][14] = {};
    float psc[224][4] = {};
    uint32_t rs[256] = {};
};
// D3DSAMP_SRGBTEXTURE only applies to 8-bit colour formats (and DXT); Direct3D 9 ignores it on float, 10/16-bit and
// depth textures. Decoding an HDR texture as sRGB would push its values through a 2.4 power (8.0 becomes ~150).
static bool srgb_capable(const Tex* t) {
    if (!t) return false;
    if (t->rt_internal != GL_RGBA8) return false;
    switch (t->fmt) {
    case 31: case 34: case 35: case 36: case 81: case 111: case 112: case 113: case 114: case 115: case 116: return false;
    }
    return !(t->fmt >= 70 && t->fmt <= 85);   // depth / stencil formats
}

// Direct3D 9 samples pixel i at screen position i, GL at i + 0.5, so the geometry moves half a pixel right and down
// (down in Direct3D's picture; the y flip turns that into -y here). It moved the other way, a whole pixel off: the
// last column and row fell outside a game's own half-pixel-corrected full-screen quads, and a 1x1 target (the
// auto-exposure luminance at the end of a downsample chain) got no pixel at all and stayed 0, so the exposure ran away
// (Alan Wake's American Nightmare: blown-out picture, black and cyan blotches). Like Wine, a hair under half a pixel
// (63/128; in clip units 63/64 of 1/size), so sample points never land exactly on an edge.
static const float k_halfpx = 63.0f / 64.0f;

static Probe g_probe;
static bool probe_frame(Device* d) {
    static const int at = getenv("KILN_PROBE_AT") ? atoi(getenv("KILN_PROBE_AT")) : -1;   // desktop testing: probe that frame instead
    if (at >= 0) return d->frame == at;
    return (d->frame >= 300 && d->frame < 303) || (d->frame >= 1200 && d->frame < 1203);
}
static void probe_target(Device* d, Surf* c, const char* why) {
    if (!c || !g_probe.draws) { g_probe.draws = 0; return; }
    GLenum ri = c->tex ? c->tex->rt_internal : c->rt_internal;
    bool fl = ri != GL_RGBA8 && ri != GL_RGB10_A2;
    uint32_t w = c->w, h = c->h;
    const uint32_t px[5][2] = {{w / 2, h / 2}, {w / 4, h / 4}, {3 * w / 4, h / 4}, {w / 4, 3 * h / 4}, {3 * w / 4, 3 * h / 4}};
    float v[5][4];
    // the whole target is read back, so NaN, infinity and negative pixels anywhere are counted (not just 5 points)
    std::vector<float> all((size_t)w * h * 4);
    if (fl) glReadPixels(0, 0, (GLint)w, (GLint)h, GL_RGBA, GL_FLOAT, all.data());
    else {
        std::vector<uint8_t> b((size_t)w * h * 4);
        glReadPixels(0, 0, (GLint)w, (GLint)h, GL_RGBA, GL_UNSIGNED_BYTE, b.data());
        for (size_t i = 0; i < b.size(); ++i) all[i] = b[i] / 255.f;
    }
    for (int i = 0; i < 5; ++i) for (int k = 0; k < 4; ++k) v[i][k] = all[((size_t)px[i][1] * w + px[i][0]) * 4 + k];
    size_t nan = 0, inf = 0, neg = 0, big = 0, black = 0;
    float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f}, mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    for (size_t p = 0; p < (size_t)w * h; ++p) {
        const float* q = &all[p * 4];
        bool n = false, f = false, ng = false, bg = false;
        for (int k = 0; k < 4; ++k) {
            if (std::isnan(q[k])) { n = true; continue; }
            if (std::isinf(q[k])) { f = true; continue; }
            if (k < 3 && q[k] < -0.5f) ng = true;   // clearly negative colour (tiny negatives in alpha are harmless)
            if (q[k] > 1000) bg = true;
            mn[k] = std::min(mn[k], q[k]);
            mx[k] = std::max(mx[k], q[k]);
        }
        nan += n; inf += f; neg += ng; big += bg;
        black += q[0] == 0 && q[1] == 0 && q[2] == 0;
    }
    GLenum e = glGetError();
    const size_t tot = (size_t)w * h;
    const char* verdict = nan ? "NaN" : inf ? "INFINITE" : black == tot ? "all black" : "ok";
    log("probe frame %d %s: tex %p %ux%u fmt %u (GL %04X), %d draws, vs %08X ps %08X: %s; centre %g %g %g %g, corners %g %g %g / %g %g %g%s%s%s", d->frame, why,
        (const void*)c->tex, w, h, c->tex ? c->tex->fmt : c->fmt, ri, g_probe.draws, g_probe.vs ? g_probe.vs->obj : 0, g_probe.ps ? g_probe.ps->obj : 0, verdict,
        v[0][0], v[0][1], v[0][2], v[0][3], v[1][0], v[1][1], v[1][2], v[4][0], v[4][1], v[4][2], e ? " (readback failed)" : "",
        g_probe.ps && g_probe.ps->tr.glsl.find("gl_FrontFacing") != std::string::npos ? " [uses vFace]" : "",
        g_probe.ps && g_probe.ps->tr.glsl.find("dFd") != std::string::npos ? " [uses dsx/dsy]" : "");
    log("probe   pixels %zu: NaN %zu, inf %zu, negative colour %zu, over 1000 %zu, black %zu; min %g %g %g %g, max %g %g %g %g", tot, nan, inf, neg,
        big, black, mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3]);
    const bool bad_nan = (nan || inf) && !g_probe.dumped_glsl;
    const bool bad_neg = fl && neg * 100 > tot && !g_probe.dumped_neg;   // over 1% clearly negative colour on a float target
    if ((bad_nan || bad_neg) && g_probe.ps) {
        if (bad_nan) g_probe.dumped_glsl = true;
        if (bad_neg) g_probe.dumped_neg = true;
        const std::string& g = g_probe.ps->tr.glsl;
        log("probe: the first pass with %s, its pixel shader (%zu chars), line by line:", bad_nan ? "NaN/infinity" : "negative colour", g.size());
        size_t at = 0, n = 0;
        std::string chunk;
        while (at < g.size() && n < 600) {   // whole lines, grouped up to ~700 characters a log line
            size_t e = g.find('\n', at);
            if (e == std::string::npos) e = g.size();
            std::string ln = g.substr(at, e - at);
            at = e + 1;
            if (!chunk.empty() && chunk.size() + ln.size() > 700) { log("probe ps %03zu| %s", n++, chunk.c_str()); chunk.clear(); }
            chunk += (chunk.empty() ? "" : " \u00b6 ") + ln;
        }
        if (!chunk.empty()) log("probe ps %03zu| %s", n++, chunk.c_str());
        for (int r = 0; r < 224; r += 2)   // the pixel shader constants in use (c0-c223), two a line, all-zero pairs skipped
            if (memcmp(g_probe.psc[r], "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 32))
                log("probe pc[%d] %g %g %g %g | pc[%d] %g %g %g %g", r, g_probe.psc[r][0], g_probe.psc[r][1], g_probe.psc[r][2], g_probe.psc[r][3], r + 1,
                    g_probe.psc[r + 1][0], g_probe.psc[r + 1][1], g_probe.psc[r + 1][2], g_probe.psc[r + 1][3]);
        log("probe blend: enable %u src %u dst %u op %u, separate alpha %u (%u %u %u), colour write %X", g_probe.rs[27], g_probe.rs[19], g_probe.rs[20],
            g_probe.rs[171], g_probe.rs[206], g_probe.rs[207], g_probe.rs[208], g_probe.rs[209], g_probe.rs[168]);
        for (auto& sm : g_probe.ps->tr.samplers) {   // every sampler the shader reads, as bound at its last draw
            int k = sm.reg;
            if (k < 0 || k >= 16) continue;
            if (const Tex* t = g_probe.tex[k])
                log("probe s%d: tex %p %ux%u fmt %u (GL %04X) srgb %u filter %u/%u/%u addr %u/%u", k, (const void*)t, t->w, t->h, t->fmt,
                    t->rt_internal, g_probe.ss[k][11], g_probe.ss[k][5], g_probe.ss[k][6], g_probe.ss[k][7], g_probe.ss[k][1], g_probe.ss[k][2]);
            else log("probe s%d: NOTHING BOUND", k);
        }
    }
    g_probe.draws = 0;
}

static void bind_fbo(Device* d) {
    static Surf* last_c[4] = {nullptr, nullptr, nullptr, nullptr};
    static Surf* last_ds = nullptr;
    static uint32_t last_epoch = 0;
    if (last_epoch == g_gl_epoch && last_c[0] == d->rt[0] && last_c[1] == d->rt[1] && last_c[2] == d->rt[2] && last_c[3] == d->rt[3] &&
        last_ds == d->ds) return;
    if (probe_frame(d) && last_epoch == g_gl_epoch && last_c[0] && last_c[0] != d->rt[0]) probe_target(d, last_c[0], "left");
    else if (last_c[0] != d->rt[0]) g_probe.draws = 0;   // a depth-only change keeps counting into the same target
    last_epoch = g_gl_epoch;
    for (int k = 0; k < 4; ++k) last_c[k] = d->rt[k];
    last_ds = d->ds;
    if (d->rt[1] || d->rt[2] || d->rt[3]) {   // multiple render targets: shaders write oC0-oC3
        std::vector<uint64_t> key;
        GLuint ct[4] = {0, 0, 0, 0};
        int lv[4] = {0, 0, 0, 0};
        GLenum tg[4] = {GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_2D};
        for (int k = 0; k < 4; ++k) {
            ct[k] = surf_color_tex(d->rt[k], &lv[k], &tg[k]);
            key.push_back((uint64_t)ct[k] << 32 | (uint64_t)lv[k] << 8 | (uint64_t)(tg[k] - GL_TEXTURE_2D));
        }
        GLuint dr = d->ds ? d->ds->gl_rb : 0;
        key.push_back(dr);
        auto it = d->mrt_fbos.find(key);
        if (it != d->mrt_fbos.end()) { glBindFramebuffer(GL_FRAMEBUFFER, it->second); return; }
        GLuint fbo;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        GLenum bufs[4];
        for (int k = 0; k < 4; ++k) {
            if (ct[k]) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + k, tg[k], ct[k], lv[k]);
            bufs[k] = ct[k] ? GL_COLOR_ATTACHMENT0 + k : GL_NONE;
        }
        glDrawBuffers(4, bufs);
        if (dr) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, dr);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) log("FBO incomplete: %x (%u colour targets, depth %u)", st, (ct[0] != 0) + (ct[1] != 0) + (ct[2] != 0) + (ct[3] != 0), dr);
        d->mrt_fbos[key] = fbo;
        return;
    }
    Surf* c = d->rt[0];
    int lvl;
    GLenum tgt;
    GLuint ct = surf_color_tex(c, &lvl, &tgt);
    GLuint dr = d->ds ? d->ds->gl_rb : 0;
    auto key = std::make_pair(ct * 64 + (GLuint)lvl * 8 + (tgt - GL_TEXTURE_2D == 0 ? 0 : 1 + (tgt - GL_TEXTURE_CUBE_MAP_POSITIVE_X)), dr);
    auto it = d->fbos.find(key);
    GLuint fbo;
    if (it == d->fbos.end()) {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        if (ct) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tgt, ct, lvl);
        if (dr) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, dr);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) log("FBO incomplete: %x (color %u depth %u)", st, ct, dr);
        d->fbos[key] = fbo;
    } else {
        fbo = it->second;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    }
}

// ------------------------------------------------------------------ state application
static GLenum blend_factor(uint32_t b, bool alpha) {
    switch (b) {
    case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA; case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR; case 11: return GL_SRC_ALPHA_SATURATE;
    case 12: return GL_SRC_ALPHA; case 13: return GL_ONE_MINUS_SRC_ALPHA;
    case 14: return alpha ? GL_CONSTANT_ALPHA : GL_CONSTANT_COLOR; case 15: return alpha ? GL_ONE_MINUS_CONSTANT_ALPHA : GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}
static GLenum blend_op(uint32_t o) {
    switch (o) { case 2: return GL_FUNC_SUBTRACT; case 3: return GL_FUNC_REVERSE_SUBTRACT; case 4: return GL_MIN; case 5: return GL_MAX; default: return GL_FUNC_ADD; }
}
static GLenum stencil_op(uint32_t o) {
    switch (o) { case 2: return GL_ZERO; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR;
    case 6: return GL_INVERT; case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; default: return GL_KEEP; }
}

static void apply_states(Device* d) {
    const uint32_t* rs = d->rs;
    {
        static const uint16_t used[] = {7, 14, 19, 20, 22, 23, 27, 52, 53, 54, 55, 56, 57, 58, 59, 168, 171, 174, 175, 185, 186, 187, 188, 189, 193, 195, 206, 207, 208, 209};
        constexpr int nu = sizeof used / sizeof used[0];
        uint32_t key[nu + 11];
        for (int k = 0; k < nu; ++k) key[k] = rs[used[k]];
        key[nu] = d->ds != nullptr;
        memcpy(&key[nu + 1], d->scissor, 16);
        memcpy(&key[nu + 5], d->viewport, 24);
        static uint32_t last[nu + 11];
        static uint32_t last_epoch = 0;
        if (last_epoch == g_gl_epoch && !memcmp(key, last, sizeof key)) return;
        memcpy(last, key, sizeof key);
        last_epoch = g_gl_epoch;
    }
    bool z = rs[7] != 0;
    if (z && d->ds) { glEnable(GL_DEPTH_TEST); glDepthFunc(0x200 + (rs[23] ? rs[23] - 1 : 3)); }
    else glDisable(GL_DEPTH_TEST);
    glDepthMask(rs[14] && d->ds ? GL_TRUE : GL_FALSE);
    if (rs[27]) {
        glEnable(GL_BLEND);
        if (rs[206]) glBlendFuncSeparate(blend_factor(rs[19], false), blend_factor(rs[20], false), blend_factor(rs[207], true), blend_factor(rs[208], true));
        else if (rs[19] == 12) glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        else if (rs[19] == 13) glBlendFunc(GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA);
        else glBlendFuncSeparate(blend_factor(rs[19], false), blend_factor(rs[20], false), blend_factor(rs[19], true), blend_factor(rs[20], true));
        glBlendEquationSeparate(blend_op(rs[171]), blend_op(rs[206] ? rs[209] : rs[171]));
        uint32_t bf = rs[193];
        glBlendColor(((bf >> 16) & 255) / 255.0f, ((bf >> 8) & 255) / 255.0f, (bf & 255) / 255.0f, (bf >> 24) / 255.0f);
    } else glDisable(GL_BLEND);
    uint32_t cull = rs[22];
    // Rendering is y-flipped, so Direct3D's front faces (clockwise) are counter-clockwise in GL. GL's "front" always means
    // Direct3D's front: vFace (gl_FrontFacing) and the two-sided stencil's CW/CCW ops then match in every cull mode.
    glFrontFace(GL_CCW);
    if (cull == 1) glDisable(GL_CULL_FACE);
    else { glEnable(GL_CULL_FACE); glCullFace(cull == 3 ? GL_BACK : GL_FRONT); }
    if (rs[52]) {
        glEnable(GL_STENCIL_TEST);
        if (rs[185]) {
            glStencilFuncSeparate(GL_FRONT, 0x200 + (rs[56] ? rs[56] - 1 : 7), (GLint)rs[57], rs[58]);
            glStencilOpSeparate(GL_FRONT, stencil_op(rs[53]), stencil_op(rs[54]), stencil_op(rs[55]));
            glStencilFuncSeparate(GL_BACK, 0x200 + (rs[189] ? rs[189] - 1 : 7), (GLint)rs[57], rs[58]);
            glStencilOpSeparate(GL_BACK, stencil_op(rs[186]), stencil_op(rs[187]), stencil_op(rs[188]));
        } else {
            glStencilFunc(0x200 + (rs[56] ? rs[56] - 1 : 7), (GLint)rs[57], rs[58]);
            glStencilOp(stencil_op(rs[53]), stencil_op(rs[54]), stencil_op(rs[55]));
        }
        glStencilMask(rs[59]);
    } else glDisable(GL_STENCIL_TEST);
    uint32_t cw = rs[168];
    glColorMask(cw & 1, (cw >> 1) & 1, (cw >> 2) & 1, (cw >> 3) & 1);
    if (rs[174]) { glEnable(GL_SCISSOR_TEST); glScissor(d->scissor[0], d->scissor[1], d->scissor[2] - d->scissor[0], d->scissor[3] - d->scissor[1]); }
    else glDisable(GL_SCISSOR_TEST);
    float bias;
    memcpy(&bias, &rs[195], 4);
    float slope;
    memcpy(&slope, &rs[175], 4);
    if (bias != 0 || slope != 0) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(slope, bias * 16777215.0f); }
    else glDisable(GL_POLYGON_OFFSET_FILL);
    glViewport((GLint)d->viewport[0], (GLint)d->viewport[1], (GLsizei)d->viewport[2], (GLsizei)d->viewport[3]);
    float mn, mx;
    memcpy(&mn, &d->viewport[4], 4);
    memcpy(&mx, &d->viewport[5], 4);
    glDepthRangef(mn, mx);
}

static GLenum wrap_mode(uint32_t a) {
    switch (a) { case 2: case 5: return GL_MIRRORED_REPEAT; case 3: case 4: return GL_CLAMP_TO_EDGE; default: return GL_REPEAT; }
}

// Vertex shader textures (vs_3_0 texldl; Direct3D's D3DVERTEXTEXTURESAMPLER0-3, kept in tex[16-19]) on GL units 16-19.
// They were never bound: the vertex shader's s0 was the same GL uniform as the pixel shader's s0, so it read the pixel
// shader's texture (Alan Wake's American Nightmare's characters read their spherical-harmonics ambient light from a
// vertex texture and got the depth buffer instead: huge and negative light on Alan and others).
static void bind_vertex_textures(Device* d, const std::vector<ShaderSampler>& samplers) {
    static GLuint smp[4] = {};
    static GLuint bound[4] = {};
    static uint32_t epoch[4] = {};
    for (auto& s : samplers) {
        if (s.reg < 0 || s.reg >= 4) continue;
        int u = 16 + s.reg;
        Tex* t = d->tex[u];
        if (t) tex_alloc(t);
        GLenum tg = t ? t->target : (s.type == 3 ? GL_TEXTURE_CUBE_MAP : s.type == 4 ? GL_TEXTURE_3D : GL_TEXTURE_2D);
        GLuint gl = t ? t->gl : 0;
        if (bound[s.reg] != gl || epoch[s.reg] != g_gl_epoch) {
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(tg, gl);
            bound[s.reg] = gl; epoch[s.reg] = g_gl_epoch;
        }
        if (!smp[s.reg]) glGenSamplers(1, &smp[s.reg]);
        const uint32_t* ss = d->ss[u];
        glSamplerParameteri(smp[s.reg], GL_TEXTURE_WRAP_S, wrap_mode(ss[1]));
        glSamplerParameteri(smp[s.reg], GL_TEXTURE_WRAP_T, wrap_mode(ss[2]));
        glSamplerParameteri(smp[s.reg], GL_TEXTURE_WRAP_R, wrap_mode(ss[3]));
        bool lin = ss[6] != 1;
        glSamplerParameteri(smp[s.reg], GL_TEXTURE_MAG_FILTER, lin && ss[5] != 1 ? GL_LINEAR : GL_NEAREST);
        glSamplerParameteri(smp[s.reg], GL_TEXTURE_MIN_FILTER, (!t || t->levels <= 1 || ss[7] == 0) ? (lin ? GL_LINEAR : GL_NEAREST)
                                                                : (lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST));
        glBindSampler(u, smp[s.reg]);
    }
}

static void bind_textures(Device* d, const std::vector<ShaderSampler>* samplers, uint32_t ff_mask) {
    struct Unit { GLuint gl = 0; GLenum target = 0; uint32_t epoch = 0; GLuint smp_bound = 0; GLint p[5] = {-1, -1, -1, -1, -1}; };
    static Unit units[16];
    uint32_t used = 0;
    GLenum target[16];
    if (samplers) {
        for (auto& s : *samplers)
            if (s.reg >= 0 && s.reg < 16) {
                used |= 1u << s.reg;
                target[s.reg] = s.type == 3 ? GL_TEXTURE_CUBE_MAP : s.type == 4 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
            }
    } else {
        used = ff_mask & 0xFFFF;
        for (int u = 0; u < 16; ++u) target[u] = GL_TEXTURE_2D;
    }
    Surf* rt0 = d->rt[0];
    GLuint rt_gl = (rt0 && rt0->tex) ? rt0->tex->gl : (rt0 ? rt0->gl_tex : 0);
    bool rt_copied = false;
    for (int u = 0; u < 16; ++u) {
        if (!((used >> u) & 1)) continue;
        Tex* t = d->tex[u];
        if (t) tex_alloc(t);
        Unit& U = units[u];
        GLenum tg = t ? t->target : target[u];
        GLuint gl = t ? t->gl : 0;
        bool fb_loop = gl && gl == rt_gl && tg == GL_TEXTURE_2D && rt0 && rt0->w && rt0->h;
        if (fb_loop) {
            if (!rt_copied) {
                glActiveTexture(GL_TEXTURE0 + u);
                // the copy keeps the target's own precision (a float target copied to 8 bits would clamp)
                GLenum rt_int = rt0->tex ? rt0->tex->rt_internal : rt0->rt_internal;
                if (!d->fb_copy_tex || d->fb_copy_w != rt0->w || d->fb_copy_h != rt0->h || d->fb_copy_internal != rt_int) {
                    if (!d->fb_copy_tex) glGenTextures(1, &d->fb_copy_tex);
                    glBindTexture(GL_TEXTURE_2D, d->fb_copy_tex);
                    RtFormat rf = rt_int == GL_RGBA8 ? RtFormat{} : rt_format(rt0->tex ? rt0->tex->fmt : rt0->fmt);
                    glTexImage2D(GL_TEXTURE_2D, 0, rf.internal, (GLsizei)rt0->w, (GLsizei)rt0->h, 0, rf.format, rf.type, nullptr);
                    rt_format_swizzle(GL_TEXTURE_2D, rf);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
                    d->fb_copy_w = rt0->w; d->fb_copy_h = rt0->h; d->fb_copy_internal = rt_int;
                } else {
                    glBindTexture(GL_TEXTURE_2D, d->fb_copy_tex);
                }
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, (GLsizei)rt0->w, (GLsizei)rt0->h);
                U.gl = d->fb_copy_tex; U.target = GL_TEXTURE_2D; U.epoch = g_gl_epoch; U.smp_bound = 0;
                rt_copied = true;
            }
            gl = d->fb_copy_tex;
        }
        if (U.epoch != g_gl_epoch || U.gl != gl || U.target != tg) {
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(tg, gl);
            U.gl = gl; U.target = tg; U.epoch = g_gl_epoch; U.smp_bound = 0;
        }
        if (!t) continue;
        const uint32_t* ss = d->ss[u];
        GLuint smp = d->samplers[u];
        GLint p[5];
        p[0] = wrap_mode(ss[1]); p[1] = wrap_mode(ss[2]); p[2] = wrap_mode(ss[3]);
        p[3] = ss[5] == 1 ? GL_NEAREST : GL_LINEAR;
        bool lin = ss[6] != 1;
        if (fb_loop || t->levels <= 1 || ss[7] == 0) p[4] = lin ? GL_LINEAR : GL_NEAREST;
        else if (ss[7] == 1) p[4] = lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
        else p[4] = lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
        static const GLenum pn[5] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_MIN_FILTER};
        for (int k = 0; k < 5; ++k)  // sampler objects are ours alone, so their parameters never go stale
            if (U.p[k] != p[k]) { glSamplerParameteri(smp, pn[k], p[k]); U.p[k] = p[k]; }
        if (U.smp_bound != smp) { glBindSampler(u, smp); U.smp_bound = smp; }
    }
}

// ------------------------------------------------------------------ fixed-function emulation
static VDecl* fvf_to_decl(Device* d, uint32_t fvf) {
    auto it = d->fvf_decls.find(fvf);
    if (it != d->fvf_decls.end()) return it->second;
    VDecl* v = new VDecl();
    v->fvf = fvf;
    uint16_t off = 0;
    uint32_t pos = fvf & 0x400E;
    if (pos == 0x002) { v->elems.push_back({0, off, 2, 0, 0, 0}); off += 12; }
    else if (pos == 0x004) { v->elems.push_back({0, off, 3, 0, 9, 0}); off += 16; }
    else if (pos == 0x4002) { v->elems.push_back({0, off, 3, 0, 0, 0}); off += 16; }
    else if (pos >= 0x006 && pos <= 0x00E) {
        v->elems.push_back({0, off, 2, 0, 0, 0});
        off += 12;
        int nb = (int)(pos - 0x006) / 2 + 1; // number of blend weights (+ possibly indices)
        off += (uint16_t)(4 * nb);
    }
    if (fvf & 0x010) { v->elems.push_back({0, off, 2, 0, 3, 0}); off += 12; }
    if (fvf & 0x020) { off += 4; }
    if (fvf & 0x040) { v->elems.push_back({0, off, 4, 0, 10, 0}); off += 4; }
    if (fvf & 0x080) { v->elems.push_back({0, off, 4, 0, 10, 1}); off += 4; }
    int ntex = (fvf >> 8) & 0xF;
    for (int k = 0; k < ntex; ++k) {
        int fmt = (fvf >> (16 + 2 * k)) & 3;
        int comps = fmt == 0 ? 2 : fmt == 1 ? 3 : fmt == 2 ? 4 : 1;
        v->elems.push_back({0, off, (uint8_t)(comps - 1), 0, 5, (uint8_t)k});
        off += (uint16_t)(4 * comps);
    }
    d->fvf_decls[fvf] = v;
    return v;
}

// fixed function attribute locations
static int ff_location(int usage, int index) {
    switch (usage) {
    case 0: case 9: return 0;
    case 3: return 1;
    case 10: return 2 + (index & 1);
    case 5: return 4 + (index & 7);
    default: return -1;
    }
}

static std::string ff_arg(uint32_t a, const char* cur) {
    std::string v;
    switch (a & 0xF) {
    case 0: v = "v_col0"; break;                 // DIFFUSE
    case 1: v = cur; break;                      // CURRENT
    case 2: v = "tx"; break;                     // TEXTURE
    case 3: v = "k_tfactor"; break;              // TFACTOR
    case 4: v = "v_col1"; break;                 // SPECULAR
    case 5: v = "tempreg"; break;
    default: v = cur; break;
    }
    if (a & 0x10) v = "(vec4(1.0)-" + v + ")";   // COMPLEMENT
    if (a & 0x20) v = "vec4(" + v + ".a)";       // ALPHAREPLICATE
    return v;
}
static std::string ff_op(uint32_t op, const std::string& a1, const std::string& a2, const std::string& cur) {
    switch (op) {
    case 2: return a1;
    case 3: return a2;
    case 4: return a1 + "*" + a2;
    case 5: return "2.0*" + a1 + "*" + a2;
    case 6: return "4.0*" + a1 + "*" + a2;
    case 7: return a1 + "+" + a2;
    case 8: return a1 + "+" + a2 + "-0.5";
    case 9: return "2.0*(" + a1 + "+" + a2 + "-0.5)";
    case 10: return a1 + "-" + a2;
    case 11: return a1 + "+" + a2 + "-" + a1 + "*" + a2;
    case 12: return "mix(" + a2 + "," + a1 + ",v_col0.a)";
    case 13: return "mix(" + a2 + "," + a1 + ",tx.a)";
    case 14: return "mix(" + a2 + "," + a1 + ",k_tfactor.a)";
    case 16: return "mix(" + a2 + "," + a1 + "," + cur + ".a)";
    case 24: return "vec4(clamp(dot(" + a1 + ".rgb-0.5," + a2 + ".rgb-0.5)*4.0,0.0,1.0))";
    default: return a1 + "*" + a2;
    }
}

static Program* ff_program_build(Device* d, VDecl* decl, uint32_t* tex_mask);
static Program* ff_program(Device* d, VDecl* decl, uint32_t* tex_mask) {
    // the lookup key below is costly to build, and consecutive draws usually share it
    uint32_t in[2 + 4 * 7 + 1];
    int n = 0;
    in[n++] = d->rs[137]; in[n++] = d->rs[28];
    for (int s = 0; s < 4; ++s) {
        for (int k = 1; k <= 6; ++k) in[n++] = d->tss[s][k];
        in[n++] = d->tss[s][11] & 0xF;
    }
    in[n++] = (d->tex[0] ? 1 : 0) | (d->tex[1] ? 2 : 0) | (d->tex[2] ? 4 : 0) | (d->tex[3] ? 8 : 0);
    static uint32_t last_in[sizeof in / 4];
    static VDecl* last_decl = nullptr;
    static Program* last_pr = nullptr;
    static uint32_t last_mask = 0;
    if (last_pr && last_decl == decl && !memcmp(in, last_in, sizeof in)) { *tex_mask = last_mask; return last_pr; }
    last_pr = ff_program_build(d, decl, &last_mask);
    last_decl = decl;
    memcpy(last_in, in, sizeof in);
    *tex_mask = last_mask;
    return last_pr;
}
static Program* ff_program_build(Device* d, VDecl* decl, uint32_t* tex_mask) {
    if (!kgt::direct()) return kgt::sync([&] { return ff_program_build(d, decl, tex_mask); });
    bool rhw = false, has_normal = false, has_col0 = false, has_col1 = false;
    int ntc = 0;
    for (auto& e : decl->elems) {
        if (e.usage == 9) rhw = true;
        if (e.usage == 3) has_normal = true;
        if (e.usage == 10 && e.index == 0) has_col0 = true;
        if (e.usage == 10 && e.index == 1) has_col1 = true;
        if (e.usage == 5) ntc = std::max(ntc, (int)e.index + 1);
    }
    // D3D lights vertices without normals too: emissive and ambient light (Gamebryo's interface quads get their
    // colour that way: lit, no normal and no vertex colour, the material's emissive colour)
    bool lighting = d->rs[137] && !rhw;
    bool fog = d->rs[28] != 0;
    std::string key;
    key += rhw ? 'R' : 'T';
    key += has_col0 ? 'C' : '-';
    key += has_col1 ? 'S' : '-';
    key += lighting ? (has_normal ? 'L' : 'l') : '-';
    key += fog ? 'F' : '-';
    key += std::to_string(ntc);
    int stages = 0;
    *tex_mask = 0;
    for (int s = 0; s < 4; ++s) {
        uint32_t cop = d->tss[s][1];
        if (cop == 1 || cop == 0) break;
        stages++;
        key += "|" + std::to_string(cop) + "," + std::to_string(d->tss[s][2]) + "," + std::to_string(d->tss[s][3]) + "," +
               std::to_string(d->tss[s][4]) + "," + std::to_string(d->tss[s][5]) + "," + std::to_string(d->tss[s][6]) + "," +
               std::to_string(d->tss[s][11] & 0xF) + (d->tex[s] ? "t" : "n");
        if (d->tex[s]) *tex_mask |= 1u << s;
    }
    auto it = d->ff_programs.find(key);
    if (it != d->ff_programs.end()) return &it->second;

    std::string vs = "#version 300 es\nprecision highp float;\n"
                     "layout(location=0) in vec4 a_pos;\nlayout(location=1) in vec3 a_nrm;\n"
                     "layout(location=2) in vec4 a_col0;\nlayout(location=3) in vec4 a_col1;\n";
    for (int k = 0; k < 8; ++k) vs += "layout(location=" + std::to_string(4 + k) + ") in vec4 a_tc" + std::to_string(k) + ";\n";
    vs += "uniform mat4 k_wvp;\nuniform mat4 k_wv;\nuniform vec4 k_vp;\nuniform vec4 k_posfix;\nuniform vec4 k_amb;\n"
          "uniform vec4 k_ldir[4];\nuniform vec4 k_ldif[4];\nuniform vec4 k_matdif;\nuniform vec4 k_matamb;\n"
          "uniform int k_colvtx;\nuniform vec4 k_fogp;\nuniform vec4 k_matemi;\nuniform ivec4 k_msrc;\n"
          "out vec4 v_col0;\nout vec4 v_col1;\nout vec4 v_tc[8];\nout float v_fog;\n";
    // the same values under the names shaders use (varying_name), so a pixel shader can follow this vertex stage
    vs += "out vec4 k_color0;\nout vec4 k_color1;\nout vec4 k_fog0;\n";
    for (int k = 0; k < 8; ++k) vs += "out vec4 k_texcoord" + std::to_string(k) + ";\n";
    vs += "void main() {\n  vec4 P;\n";
    if (rhw) vs += "  float w = a_pos.w != 0.0 ? 1.0/a_pos.w : 1.0;\n"
                   "  P = vec4(((a_pos.x-k_vp.x)/k_vp.z)*2.0-1.0, 1.0-((a_pos.y-k_vp.y)/k_vp.w)*2.0, a_pos.z, 1.0) * w;\n";
    else vs += "  P = k_wvp * vec4(a_pos.xyz, 1.0);\n";
    vs += std::string("  vec4 c0 = ") + (has_col0 ? "a_col0.zyxw" : "vec4(1.0)") + ";\n";
    vs += std::string("  vec4 c1 = ") + (has_col1 ? "a_col1.zyxw" : "vec4(0.0)") + ";\n";
    if (lighting) {
        // the material's colours, each from the material or a vertex colour (D3DRS_*MATERIALSOURCE, when the vertex
        // has that colour); emissive + ambient * (global + lights' ambient) + the lights' diffuse
        std::string c0s = has_col0 ? "c0" : "k_matdif", c1s = has_col1 ? "c1" : "k_matdif";
        auto pick = [&](const char* idx, const char* mat) {
            return std::string("(k_msrc.") + idx + "==1 ? " + (has_col0 ? "c0" : mat) + " : k_msrc." + idx + "==2 ? " + (has_col1 ? "c1" : mat) + " : " + mat + ")";
        };
        (void)c0s; (void)c1s;
        vs += "  vec4 md = " + pick("x", "k_matdif") + ";\n";
        vs += "  vec4 ma = " + pick("y", "k_matamb") + ";\n";
        vs += "  vec4 me = " + pick("z", "k_matemi") + ";\n";
        vs += "  vec3 acc = me.rgb + k_amb.rgb * ma.rgb;\n";
        if (has_normal)
            vs += "  vec3 n = normalize(mat3(k_wv) * a_nrm);\n"
                  "  for (int i = 0; i < 4; ++i) acc += k_ldif[i].rgb * md.rgb * max(dot(n, -k_ldir[i].xyz), 0.0);\n";
        vs += "  c0 = vec4(clamp(acc,0.0,1.0), md.a);\n";
    }
    vs += "  v_col0 = c0; v_col1 = c1;\n";
    for (int k = 0; k < 8; ++k) vs += "  v_tc[" + std::to_string(k) + "] = a_tc" + std::to_string(k) + ";\n";
    if (fog) vs += rhw ? "  v_fog = c1.a;\n" : "  float z = (k_wv * vec4(a_pos.xyz,1.0)).z;\n  v_fog = clamp((k_fogp.y - z) / max(k_fogp.y - k_fogp.x, 1e-6), 0.0, 1.0);\n";
    else vs += "  v_fog = 1.0;\n";
    vs += "  k_color0 = v_col0; k_color1 = v_col1; k_fog0 = vec4(v_fog);\n";
    for (int k = 0; k < 8; ++k) vs += "  k_texcoord" + std::to_string(k) + " = v_tc[" + std::to_string(k) + "];\n";
    vs += "  P.xy += k_posfix.xy * P.w;\n  P.y *= k_posfix.z;\n  P.z = P.z * 2.0 - P.w;\n  gl_Position = P;\n}\n";

    std::string fs = "#version 300 es\nprecision highp float;\n"
                     "in vec4 v_col0;\nin vec4 v_col1;\nin vec4 v_tc[8];\nin float v_fog;\n"
                     "uniform vec4 k_tfactor;\nuniform vec4 k_fogcol;\nuniform int k_atfunc;\nuniform float k_atref;\n";
    for (int s = 0; s < 4; ++s) fs += "uniform sampler2D s" + std::to_string(s) + ";\n";
    fs += "layout(location=0) out vec4 oC0;\nvoid main() {\n  vec4 cur = v_col0;\n  vec4 tempreg = vec4(0.0);\n  vec4 tx;\n";
    for (int s = 0; s < stages; ++s) {
        int tci = (int)(d->tss[s][11] & 0xF);
        fs += "  tx = " + (d->tex[s] ? "texture(s" + std::to_string(s) + ", v_tc[" + std::to_string(tci) + "].xy)" : std::string("vec4(1.0)")) + ";\n";
        std::string ca = ff_op(d->tss[s][1], ff_arg(d->tss[s][2], "cur"), ff_arg(d->tss[s][3], "cur"), "cur");
        uint32_t aop = d->tss[s][4];
        std::string aa = (aop == 1 || aop == 0) ? "cur" : ff_op(aop, ff_arg(d->tss[s][5], "cur"), ff_arg(d->tss[s][6], "cur"), "cur");
        fs += "  { vec4 cc = " + ca + "; vec4 ac = " + aa + "; cur = vec4(cc.rgb, ac.a); }\n";
    }
    if (has_col1 && d->rs[29]) fs += "  cur.rgb += v_col1.rgb;\n";
    if (fog) fs += "  cur.rgb = mix(k_fogcol.rgb, cur.rgb, v_fog);\n";
    fs += "  oC0 = clamp(cur, 0.0, 1.0);\n"
          "  if (k_atfunc != 8) {\n    float a = floor(oC0.a*255.0+0.5); float r = k_atref;\n"
          "    bool pass = k_atfunc==2 ? a<r : k_atfunc==3 ? a==r : k_atfunc==4 ? a<=r : k_atfunc==5 ? a>r :"
          " k_atfunc==6 ? a!=r : k_atfunc==7 ? a>=r : false;\n    if (!pass) discard;\n  }\n}\n";

    Program pr;
    std::string err;
    pr.src_vs = vs;
    pr.src_fs = fs;
    pr.prog = build_program(vs, fs, err);
    if (!pr.prog) log("fixed-function program failed (%s): %s", key.c_str(), err.c_str());
    else {
        pr.ok = true;
        const char* names[] = {"k_wvp", "k_wv", "k_vp", "k_posfix", "k_amb", "k_ldir", "k_ldif", "k_matdif", "k_matamb",
                               "k_colvtx", "k_fogp", "k_tfactor", "k_fogcol", "k_atfunc", "k_atref", "k_matemi", "k_msrc"};
        for (int k = 0; k < 17; ++k) pr.ff_loc[k] = glGetUniformLocation(pr.prog, names[k]);
        glUseProgram(pr.prog);
        gl_touched();
        for (int s = 0; s < 4; ++s) glUniform1i(glGetUniformLocation(pr.prog, ("s" + std::to_string(s)).c_str()), s);
        log("fixed-function program: %s", key.c_str());
    }
    return &(d->ff_programs[key] = pr);
}

static void mat_mul(const float* a, const float* b, float* o) {
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + col];
            o[r * 4 + col] = s;
        }
}

// ------------------------------------------------------------------ shader programs
static const char* const k_ff_uniforms[17] = {"k_wvp", "k_wv", "k_vp", "k_posfix", "k_amb", "k_ldir", "k_ldif", "k_matdif", "k_matamb",
                                              "k_colvtx", "k_fogp", "k_tfactor", "k_fogcol", "k_atfunc", "k_atref", "k_matemi", "k_msrc"};
static void program_locations(Program& pr) {
    if (!kgt::direct()) { kgt::sync([&] { program_locations(pr); }); return; }
    pr.loc_c = glGetUniformLocation(pr.prog, "c");
    pr.loc_ci = glGetUniformLocation(pr.prog, "ci");
    pr.loc_cb = glGetUniformLocation(pr.prog, "cb");
    pr.loc_posfix = glGetUniformLocation(pr.prog, "k_posfix");
    pr.loc_bgra = glGetUniformLocation(pr.prog, "k_bgra");
    pr.loc_atfunc = glGetUniformLocation(pr.prog, "k_atfunc");
    pr.loc_atref = glGetUniformLocation(pr.prog, "k_atref");
    pr.loc_srgbw = glGetUniformLocation(pr.prog, "k_srgbw");
    pr.loc_srgbt = glGetUniformLocation(pr.prog, "k_srgbt");
    pr.loc_pc = glGetUniformLocation(pr.prog, "pc");
    pr.loc_pci = glGetUniformLocation(pr.prog, "pci");
    pr.loc_pcb = glGetUniformLocation(pr.prog, "pcb");
    if (pr.loc_c >= 0) {
        pr.c_elem.resize(256);
        for (int i = 0; i < 256; ++i) pr.c_elem[i] = glGetUniformLocation(pr.prog, ("c[" + std::to_string(i) + "]").c_str());
    }
    if (pr.loc_pc >= 0) {
        pr.pc_elem.resize(224);
        for (int i = 0; i < 224; ++i) pr.pc_elem[i] = glGetUniformLocation(pr.prog, ("pc[" + std::to_string(i) + "]").c_str());
    }
    for (int k = 0; k < 17; ++k) pr.ff_loc[k] = glGetUniformLocation(pr.prog, k_ff_uniforms[k]);
    glUseProgram(pr.prog);
    gl_touched();
    for (int s = 0; s < 16; ++s) {
        pr.loc_samp[s] = glGetUniformLocation(pr.prog, ("s" + std::to_string(s)).c_str());
        if (pr.loc_samp[s] >= 0) glUniform1i(pr.loc_samp[s], s);
    }
    for (int s = 0; s < 4; ++s) {   // vertex texture samplers (D3DVERTEXTEXTURESAMPLER0-3): units 16-19
        GLint l = glGetUniformLocation(pr.prog, ("vs" + std::to_string(s)).c_str());
        if (l >= 0) glUniform1i(l, 16 + s);
    }
}
// One shader with the fixed-function stage for the other half. The fixed-function vertex stage also writes the
// varyings shaders use; the fixed-function pixel stage is given a header that reads them instead of its own.
static Program* mixed_program(Device* d, Program* ffp) {
    auto key = std::make_tuple(ffp, d->vs, d->ps);
    auto it = d->mixed_programs.find(key);
    if (it != d->mixed_programs.end()) return &it->second;
    Program pr;
    std::string vs, fs, err;
    if (d->vs) {
        vs = d->vs->tr.glsl;
        fs = ffp->src_fs;
        std::string ins = "in vec4 v_col0;\nin vec4 v_col1;\nin vec4 v_tc[8];\nin float v_fog;\n";
        std::string rep = "in vec4 k_color0;\nin vec4 k_color1;\nin vec4 k_fog0;\n";
        for (int k = 0; k < 8; ++k) rep += "in vec4 k_texcoord" + std::to_string(k) + ";\n";
        rep += "vec4 v_col0;\nvec4 v_col1;\nvec4 v_tc[8];\nfloat v_fog;\n";
        std::string init = "void main() {\n  v_col0 = k_color0; v_col1 = k_color1; v_fog = clamp(k_fog0.x, 0.0, 1.0);\n";
        for (int k = 0; k < 8; ++k) init += "  v_tc[" + std::to_string(k) + "] = k_texcoord" + std::to_string(k) + ";\n";
        size_t a = fs.find(ins), b = fs.find("void main() {\n");
        if (a == std::string::npos || b == std::string::npos || !d->vs->tr.ok || d->vs->tr.major >= 3) {
            // shader model 3 vertex shaders only write the varyings they declare
            log("no fixed-function pixel stage for this vertex shader");
            return &(d->mixed_programs[key] = pr);
        }
        fs.replace(b, 14, init);
        fs.replace(a, ins.size(), rep);
    } else {
        vs = ffp->src_vs;
        fs = d->ps->tr.glsl;
    }
    pr.prog = build_program(vs, fs, err);
    if (!pr.prog) { log("mixed program failed: %s", err.c_str()); fprintf(stderr, "--- vs\n%s\n--- ps\n%s\n", vs.c_str(), fs.c_str()); }
    else {
        pr.ok = true;
        program_locations(pr);
    }
    return &(d->mixed_programs[key] = pr);
}
static Program* shader_program(Device* d) {
    auto key = std::make_pair(d->vs, d->ps);
    auto it = d->programs.find(key);
    if (it != d->programs.end()) return &it->second;
    Program pr;
    std::string err;
    pr.prog = build_program(d->vs->tr.glsl, d->ps->tr.glsl, err);
    if (!pr.prog) {   // (the shaders straight to stderr: the log's lines are cut short)
        log("shader program failed: %s", err.c_str());
        fprintf(stderr, "--- vs\n%s\n--- ps\n%s\n", d->vs->tr.glsl.c_str(), d->ps->tr.glsl.c_str());
    }
    if (pr.prog) {
        pr.ok = true;
        program_locations(pr);
    }
    return &(d->programs[key] = pr);
}

// ------------------------------------------------------------------ drawing
static void upload_dirty(Buf* b, GLenum target) {
    if (!b->gl) {
        glGenBuffers(1, &b->gl);
        glBindBuffer(target, b->gl);
        glBufferData(target, b->size, KMEM + b->mem, GL_DYNAMIC_DRAW);
        b->dirty_lo = 0xFFFFFFFFu; b->dirty_hi = 0;
        return;
    }
    if (b->dirty_lo < b->dirty_hi) {
        glBindBuffer(target, b->gl);
        glBufferSubData(target, b->dirty_lo, b->dirty_hi - b->dirty_lo, KMEM + b->mem + b->dirty_lo);
        g_vb_bytes += b->dirty_hi - b->dirty_lo;
        if (kiln_switch("KILN_VBLOG")) {
            static int n = 0;
            if (n++ < 400) krt::log("VBUP buf %p size %u usage %X pool %u range %u-%u", (void*)b, b->size, b->usage, b->pool, b->dirty_lo, b->dirty_hi);
        }
        b->dirty_lo = 0xFFFFFFFFu; b->dirty_hi = 0;
    }
}

static GLenum prim_mode(uint32_t t) {
    switch (t) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 4: return GL_TRIANGLES;
    case 5: return GL_TRIANGLE_STRIP; case 6: return GL_TRIANGLE_FAN; default: return GL_TRIANGLES; }
}
static uint32_t prim_verts(uint32_t t, uint32_t n) {
    switch (t) { case 1: return n; case 2: return n * 2; case 3: return n + 1; case 4: return n * 3; case 5: case 6: return n + 2; default: return n * 3; }
}

// Sends the constant registers changed since this program last drew. `ser` holds each register's
// change serial; `elem` the GL location of each array element (-1 past the array's active size).
static void upload_consts(const float (*src)[4], const uint32_t* ser, int n, uint32_t& seen, uint32_t now, uint32_t bank_last,
                          const std::vector<ShaderDefF>& deff, const std::vector<GLint>& elem) {
    if (seen >= bank_last) { seen = now; return; }  // nothing in this bank changed since the last upload
    int lo = -1, hi = -1;
    for (int r = 0; r < n; ++r)
        if (ser[r] > seen) { if (lo < 0) lo = r; hi = r; }
    seen = now;
    if (lo < 0 || elem.empty()) return;
    while (hi >= lo && elem[hi] < 0) --hi;  // trailing elements the shader never reads
    while (lo <= hi && elem[lo] < 0) ++lo;  // leading elements the shader never reads
    if (hi < lo) return;
    float tmp[256][4];
    memcpy(tmp[lo], src[lo], 16 * (hi - lo + 1));
    for (auto& df : deff) if (df.reg >= lo && df.reg <= hi) memcpy(tmp[df.reg], df.v, 16);
    glUniform4fv(elem[lo], hi - lo + 1, tmp[lo]);
}

static void use_program(GLuint prog) {
    static GLuint last = 0;
    static uint32_t last_epoch = 0;
    if (last == prog && last_epoch == g_gl_epoch) return;
    glUseProgram(prog);
    last = prog;
    last_epoch = g_gl_epoch;
}

// Sets up program, uniforms, textures and vertex attributes. `up_stride` != 0 for the *UP draws,
// whose vertices sit in the up_vbo ring (the caller copies them there and draws at the right offset).
// Scene kind for touch controls: draws that test and write depth are 3D world geometry; title screens,
// menus and movies are drawn without depth. g_depth_draws counts them in the frame being built.
static int g_depth_draws = 0;
static std::atomic<int> g_depth_draws_last{0};
int kiln_scene_depth_draws() { return g_depth_draws_last.load(); }
static void scene_frame_end() {
    g_depth_draws_last = g_depth_draws;
    static const bool slog = kiln_switch("KILN_SCENELOG") != nullptr;
    static int f = 0;
    if (slog && ++f % 30 == 0) krt::log("scene: frame %d depth draws %d menu %d paused %d", f, g_depth_draws, kiln_in_menu(), kiln_is_paused());
    g_depth_draws = 0;
}
// Where the time of a draw goes, for the perf log: [0] states, [1] program + constants + textures,
// [2] vertex layout, [3] whole draw call (the rest is copying data and the GL draw itself).
static inline uint64_t dticks() {
#if defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return __builtin_ia32_rdtsc();
#endif
}
static uint64_t g_dt[4];
static uint64_t g_dt_draws = 0;
struct DrawTimer {
    uint64_t t0 = dticks();
    ~DrawTimer() { g_dt[3] += dticks() - t0; g_dt_draws++; }
};
static void menu_quads_frame_end();
// uniforms of a program made from shaders (both, or one of them with fixed-function stages)
static void shader_uniforms(Device* d, Program* pr, VDecl* decl, float vpw, float vph) {
    if (d->vs) upload_consts(d->vsc, d->vsc_ser, 256, pr->vs_seen, d->cser, d->vs_last, d->vs->tr.deff, pr->c_elem);
    if (d->ps) upload_consts(d->psc, d->psc_ser, 224, pr->ps_seen, d->cser, d->ps_last, d->ps->tr.deff, pr->pc_elem);
    if (!pr->ints_valid || memcmp(pr->last_ci, d->vsi, sizeof pr->last_ci) || memcmp(pr->last_pci, d->psi, sizeof pr->last_pci) ||
        memcmp(pr->last_cb, d->vsb, sizeof pr->last_cb) || memcmp(pr->last_pcb, d->psb, sizeof pr->last_pcb)) {
        if (pr->loc_ci >= 0) {
            int32_t tmp[16][4]; memcpy(tmp, d->vsi, sizeof tmp);
            if (d->vs) for (auto& di : d->vs->tr.defi) if (di.reg >= 0 && di.reg < 16) memcpy(tmp[di.reg], di.v, 16);
            glUniform4iv(pr->loc_ci, 16, &tmp[0][0]);
        }
        if (pr->loc_pci >= 0) {
            int32_t tmp[16][4]; memcpy(tmp, d->psi, sizeof tmp);
            if (d->ps) for (auto& di : d->ps->tr.defi) if (di.reg >= 0 && di.reg < 16) memcpy(tmp[di.reg], di.v, 16);
            glUniform4iv(pr->loc_pci, 16, &tmp[0][0]);
        }
        if (pr->loc_cb >= 0) {
            GLint tmp[16]; for (int k = 0; k < 16; ++k) tmp[k] = (GLint)d->vsb[k];
            if (d->vs) for (auto& db : d->vs->tr.defb) if (db.reg >= 0 && db.reg < 16) tmp[db.reg] = db.v ? 1 : 0;
            glUniform1iv(pr->loc_cb, 16, tmp);
        }
        if (pr->loc_pcb >= 0) {
            GLint tmp[16]; for (int k = 0; k < 16; ++k) tmp[k] = (GLint)d->psb[k];
            if (d->ps) for (auto& db : d->ps->tr.defb) if (db.reg >= 0 && db.reg < 16) tmp[db.reg] = db.v ? 1 : 0;
            glUniform1iv(pr->loc_pcb, 16, tmp);
        }
        memcpy(pr->last_ci, d->vsi, sizeof pr->last_ci); memcpy(pr->last_pci, d->psi, sizeof pr->last_pci);
        memcpy(pr->last_cb, d->vsb, sizeof pr->last_cb); memcpy(pr->last_pcb, d->psb, sizeof pr->last_pcb);
        pr->ints_valid = true;
    }
    if (pr->loc_posfix >= 0 && (pr->last_posfix[0] != vpw || pr->last_posfix[1] != vph)) {
        glUniform4f(pr->loc_posfix, k_halfpx / vpw, -k_halfpx / vph, -1.0f, 0.0f);
        pr->last_posfix[0] = vpw; pr->last_posfix[1] = vph;
    }
    int atf = d->rs[15] ? (int)d->rs[25] : 8;
    float atr = (float)(d->rs[24] & 255);
    if (pr->loc_atfunc >= 0 && pr->last_atf != atf) { glUniform1i(pr->loc_atfunc, atf); pr->last_atf = atf; }
    if (pr->loc_atref >= 0 && pr->last_atr != atr) { glUniform1f(pr->loc_atref, atr); pr->last_atr = atr; }
    if (pr->loc_srgbw >= 0 || pr->loc_srgbt >= 0) {   // D3DRS_SRGBWRITEENABLE (194), D3DSAMP_SRGBTEXTURE (11)
        int sw = d->rs[194] ? 1 : 0, st = 0;
        if (Surf* r0 = d->rt[0]) {   // Direct3D 9 doesn't convert writes to float targets
            GLenum ri = r0->tex ? r0->tex->rt_internal : r0->rt_internal;
            if (ri != GL_RGBA8) sw = 0;
        }
        for (int k = 0; k < 16; ++k) if (d->ss[k][11] && srgb_capable(d->tex[k])) st |= 1 << k;
        if (pr->loc_srgbw >= 0 && pr->last_srgbw != sw) { glUniform1i(pr->loc_srgbw, sw); pr->last_srgbw = sw; }
        if (pr->loc_srgbt >= 0 && pr->last_srgbt != st) { glUniform1i(pr->loc_srgbt, st); pr->last_srgbt = st; }
        static bool told_w = false, told_t = false;
        if (sw && !told_w) { told_w = true; log("d3d9: the game writes sRGB (SRGBWRITEENABLE)"); }
        if (st && !told_t) { told_t = true; log("d3d9: the game reads sRGB textures (SRGBTEXTURE, samplers %X)", st); }
    }
    if (d->vs && pr->bgra_decl != decl) {
        int bgra = 0;
        for (auto& e : decl->elems)
            if (e.type == 4)
                for (auto& in : d->vs->tr.inputs)
                    if (in.usage == e.usage && in.index == e.index) bgra |= 1 << in.reg;
        pr->bgra_decl = decl;
        pr->bgra_val = bgra;
    }
    if (pr->loc_bgra >= 0 && pr->last_bgra != pr->bgra_val) { glUniform1i(pr->loc_bgra, pr->bgra_val); pr->last_bgra = pr->bgra_val; }
}
// uniforms of the fixed-function stages (only those the program has are set)
static void ff_uniforms(Device* d, Program* pr, float vpw, float vph) {
    Program::FFU u;
    memset(&u, 0, sizeof u);
    mat_mul(d->transforms[256], d->transforms[2], u.wv);   // world * view
    mat_mul(u.wv, d->transforms[3], u.wvp);                 // * projection
    u.vp[0] = (float)d->viewport[0]; u.vp[1] = (float)d->viewport[1]; u.vp[2] = vpw; u.vp[3] = vph;
    u.posfix[0] = k_halfpx / vpw; u.posfix[1] = -k_halfpx / vph; u.posfix[2] = -1.0f;
    uint32_t amb = d->rs[139];
    u.amb[0] = ((amb >> 16) & 255) / 255.f; u.amb[1] = ((amb >> 8) & 255) / 255.f; u.amb[2] = (amb & 255) / 255.f; u.amb[3] = 1.f;
    int nl = 0;
    for (int i = 0; i < 8 && nl < 4; ++i) {
        if (!d->light_on[i]) continue;
        const float* L = d->lights[i];
        // D3DLIGHT9: Type, Diffuse(4), Specular(4), Ambient(4), Position(3), Direction(3), ...
        float dir[3] = {L[17], L[18], L[19]};
        const float* V = d->transforms[2];
        float* o = &u.ldir[nl * 4];
        for (int k = 0; k < 3; ++k) o[k] = dir[0] * V[0 * 4 + k] + dir[1] * V[1 * 4 + k] + dir[2] * V[2 * 4 + k];
        float len = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        if (len > 0) for (int k = 0; k < 3; ++k) o[k] /= len;
        memcpy(&u.ldif[nl * 4], &L[1], 16);
        for (int k = 0; k < 3; ++k) u.amb[k] += L[9 + k];   // the light's ambient colour joins the global one
        nl++;
    }
    memcpy(u.md, &d->material[0], 16);
    memcpy(u.ma, &d->material[4], 16);
    u.colvtx = d->rs[141] ? 1 : 0;
    memcpy(u.me, &d->material[12], 16);
    // D3DRS_DIFFUSEMATERIALSOURCE (145), AMBIENT (147), EMISSIVE (148): only with D3DRS_COLORVERTEX
    u.msrc[0] = u.colvtx ? (int)d->rs[145] : 0; u.msrc[1] = u.colvtx ? (int)d->rs[147] : 0; u.msrc[2] = u.colvtx ? (int)d->rs[148] : 0;
    memcpy(&u.fogp[0], &d->rs[36], 4);
    memcpy(&u.fogp[1], &d->rs[37], 4);
    uint32_t tf = d->rs[60];
    u.tf[0] = ((tf >> 16) & 255) / 255.f; u.tf[1] = ((tf >> 8) & 255) / 255.f; u.tf[2] = (tf & 255) / 255.f; u.tf[3] = (tf >> 24) / 255.f;
    uint32_t fc = d->rs[34];
    u.fc[0] = ((fc >> 16) & 255) / 255.f; u.fc[1] = ((fc >> 8) & 255) / 255.f; u.fc[2] = (fc & 255) / 255.f; u.fc[3] = 1.f;
    u.atf = d->rs[15] ? (int)d->rs[25] : 8;
    u.atr = (float)(d->rs[24] & 255);
    Program::FFU& l = pr->ffu;
    bool all = !pr->ffu_valid;
#define FFCH(f) (all || memcmp(&u.f, &l.f, sizeof u.f))
    if (FFCH(wvp)) glUniformMatrix4fv(pr->ff_loc[0], 1, GL_FALSE, u.wvp);
    if (FFCH(wv)) glUniformMatrix4fv(pr->ff_loc[1], 1, GL_FALSE, u.wv);
    if (FFCH(vp)) glUniform4fv(pr->ff_loc[2], 1, u.vp);
    if (FFCH(posfix)) glUniform4fv(pr->ff_loc[3], 1, u.posfix);
    if (FFCH(amb)) glUniform4fv(pr->ff_loc[4], 1, u.amb);
    if (FFCH(ldir)) glUniform4fv(pr->ff_loc[5], 4, u.ldir);
    if (FFCH(ldif)) glUniform4fv(pr->ff_loc[6], 4, u.ldif);
    if (FFCH(md)) glUniform4fv(pr->ff_loc[7], 1, u.md);
    if (FFCH(ma)) glUniform4fv(pr->ff_loc[8], 1, u.ma);
    if (FFCH(colvtx)) glUniform1i(pr->ff_loc[9], u.colvtx);
    if (FFCH(me) && pr->ff_loc[15] >= 0) glUniform4fv(pr->ff_loc[15], 1, u.me);
    if (FFCH(msrc) && pr->ff_loc[16] >= 0) glUniform4iv(pr->ff_loc[16], 1, u.msrc);
    if (FFCH(fogp)) glUniform4fv(pr->ff_loc[10], 1, u.fogp);
    if (FFCH(tf)) glUniform4fv(pr->ff_loc[11], 1, u.tf);
    if (FFCH(fc)) glUniform4fv(pr->ff_loc[12], 1, u.fc);
    if (FFCH(atf)) glUniform1i(pr->ff_loc[13], u.atf);
    if (FFCH(atr)) glUniform1f(pr->ff_loc[14], u.atr);
#undef FFCH
    l = u;
    pr->ffu_valid = true;
}
static bool setup_draw(Device* d, int32_t base_vertex, uint32_t up_stride) {
    uint64_t st0 = dticks();
    if (d->rs[7] && d->rs[14]) g_depth_draws++;
    bind_fbo(d);
    apply_states(d);
    uint64_t st1 = dticks();
    g_dt[0] += st1 - st0;
    VDecl* decl = d->decl ? d->decl : (d->fvf ? fvf_to_decl(d, d->fvf) : nullptr);
    if (!decl) return false;
    bool use_shaders = d->vs && d->ps;
    Program* pr;
    uint32_t ff_mask = 0;
    float vpw = (float)std::max(1u, d->viewport[2]), vph = (float)std::max(1u, d->viewport[3]);
    if (use_shaders) {
        pr = shader_program(d);
        if (!pr->ok) return false;
        use_program(pr->prog);
        shader_uniforms(d, pr, decl, vpw, vph);
        bind_textures(d, &d->ps->tr.samplers, 0);
        if (!d->vs->tr.samplers.empty()) bind_vertex_textures(d, d->vs->tr.samplers);
    } else if (d->vs || d->ps) {
        Program* ffp = ff_program(d, decl, &ff_mask);
        if (!ffp->ok) return false;
        pr = mixed_program(d, ffp);
        if (!pr->ok) return false;
        use_program(pr->prog);
        shader_uniforms(d, pr, decl, vpw, vph);
        ff_uniforms(d, pr, vpw, vph);
        if (d->ps) bind_textures(d, &d->ps->tr.samplers, 0);
        else bind_textures(d, nullptr, ff_mask);
        if (d->vs && !d->vs->tr.samplers.empty()) bind_vertex_textures(d, d->vs->tr.samplers);
    } else {
        pr = ff_program(d, decl, &ff_mask);
        if (!pr->ok) return false;
        use_program(pr->prog);
        ff_uniforms(d, pr, vpw, vph);
        bind_textures(d, nullptr, ff_mask);
    }

    uint64_t st2 = dticks();
    g_dt[1] += st2 - st1;
    struct VTime { uint64_t t; ~VTime() { g_dt[2] += dticks() - t; } } vtime{st2};
    // vertex attributes: re-point them only when the layout or the buffers behind it changed
    uint64_t key[2 + 16 * 3];
    int nk = 0;
    key[nk++] = (uint64_t)(uintptr_t)decl;
    key[nk++] = d->vs ? (uint64_t)(uintptr_t)d->vs : 1;
    uint32_t smask = 0;
    for (auto& e : decl->elems) if (e.type != 17 && e.stream < 16) smask |= 1u << e.stream;
    for (int st = 0; st < 16; ++st) {
        if (!((smask >> st) & 1)) continue;
        if (up_stride) {
            if (st == 0) { key[nk++] = 0xFFFFFFFFull; key[nk++] = up_stride; }
            continue;
        }
        Stream& s = d->streams[st];
        if (s.buf) upload_dirty(s.buf, GL_ARRAY_BUFFER);
        bool inst = (d->freq[st] & 0x80000000u) != 0;
        key[nk++] = (uint64_t)(uintptr_t)s.buf;
        key[nk++] = ((uint64_t)d->freq[st] << 32) | s.stride;
        key[nk++] = (uint32_t)(s.offset + (inst ? 0u : (uint32_t)((int64_t)base_vertex * s.stride)));
    }
    static uint64_t last_key[2 + 16 * 3];
    static int last_nk = -1;
    static uint32_t last_epoch = 0;
    glBindVertexArray(d->vao);
    if (last_epoch == g_gl_epoch && last_nk == nk && !memcmp(key, last_key, nk * 8)) return true;
    last_epoch = g_gl_epoch;
    last_nk = nk;
    memcpy(last_key, key, nk * 8);

    for (int k = 0; k < 16; ++k) glDisableVertexAttribArray(k);
    for (auto& e : decl->elems) {
        if (e.type == 17) continue; // UNUSED
        int loc = -1;
        if (d->vs) {
            for (auto& in : d->vs->tr.inputs) if (in.usage == e.usage && in.index == e.index) { loc = in.reg; break; }
            if (loc < 0 && e.usage == 9) for (auto& in : d->vs->tr.inputs) if (in.usage == 0 && in.index == e.index) { loc = in.reg; break; }
        } else loc = ff_location(e.usage, e.index);
        if (loc < 0 || loc >= 16) continue;
        uint32_t stride, base, divisor = 0;
        GLuint vbo;
        if (up_stride) {
            if (e.stream != 0) continue;
            stride = up_stride; base = 0; vbo = g_vring.buf;
        } else {
            Stream& s = d->streams[e.stream];
            if (!s.buf) continue;
            stride = s.stride;
            uint32_t f = d->freq[e.stream];
            if (f & 0x80000000u) divisor = std::max(1u, f & 0x3FFFFFFFu);   // per instance: the base vertex doesn't apply
            base = s.offset + (divisor ? 0u : (uint32_t)((int64_t)base_vertex * stride));
            vbo = s.buf->gl;
        }
        GLint n;
        GLenum ty;
        GLboolean norm = GL_FALSE;
        switch (e.type) {
        case 0: n = 1; ty = GL_FLOAT; break;
        case 1: n = 2; ty = GL_FLOAT; break;
        case 2: n = 3; ty = GL_FLOAT; break;
        case 3: n = 4; ty = GL_FLOAT; break;
        case 4: n = 4; ty = GL_UNSIGNED_BYTE; norm = GL_TRUE; break;
        case 5: n = 4; ty = GL_UNSIGNED_BYTE; break;
        case 6: n = 2; ty = GL_SHORT; break;
        case 7: n = 4; ty = GL_SHORT; break;
        case 8: n = 4; ty = GL_UNSIGNED_BYTE; norm = GL_TRUE; break;
        case 9: n = 2; ty = GL_SHORT; norm = GL_TRUE; break;
        case 10: n = 4; ty = GL_SHORT; norm = GL_TRUE; break;
        case 11: n = 2; ty = GL_UNSIGNED_SHORT; norm = GL_TRUE; break;
        case 12: n = 4; ty = GL_UNSIGNED_SHORT; norm = GL_TRUE; break;
        case 15: n = 2; ty = GL_HALF_FLOAT; break;
        case 16: n = 4; ty = GL_HALF_FLOAT; break;
        default: continue;
        }
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(loc);
        glVertexAttribPointer(loc, n, ty, norm, stride, (const void*)(uintptr_t)(base + e.offset));
        glVertexAttribDivisor(loc, divisor);
    }
    g_probe.draws++;
    g_probe.vs = d->vs;
    g_probe.ps = d->ps;
    if (probe_frame(d)) {
        for (int k = 0; k < 16; ++k) { g_probe.tex[k] = d->tex[k]; memcpy(g_probe.ss[k], d->ss[k], sizeof g_probe.ss[k]); }
        memcpy(g_probe.psc, d->psc, sizeof g_probe.psc);
        memcpy(g_probe.rs, d->rs, sizeof g_probe.rs);
    }
    return true;
}

// Appends `bytes` to a stream ring, aligned (as an absolute buffer offset) to `align`; returns that
// offset. Data bigger than a segment is not expected (a segment is several MB).
static uint32_t ring_put(StreamRing& r, const void* data, uint32_t bytes, uint32_t align) {
    auto place = [&]() -> uint32_t {
        uint32_t base = r.cur * r.seg;
        uint32_t abs = base + r.off;
        if (align > 1) abs = (abs + align - 1) / align * align;
        return abs;
    };
    uint32_t abs = place();
    if (abs + bytes > (r.cur + 1) * r.seg) {
        ring_next(r);
        abs = place();
    }
    g_up_bytes += bytes;
    if (r.ptr && !kgt::direct()) {   // written by the drawing thread, after its wait for that segment
        const void* src = kgt::copy(data, bytes);
        uint8_t* dst = r.ptr + abs;
        kgt::defer([dst, src, bytes] { memcpy(dst, src, bytes); });
    } else if (r.ptr) {
        memcpy(r.ptr + abs, data, bytes);
    } else {
        glBindBuffer(r.target, r.buf);
        glBufferSubData(r.target, abs, bytes, data);
    }
    r.off = abs + bytes - r.cur * r.seg;
    return abs;
}

// ------------------------------------------------------------------ IDirect3D9
static void D3D9_GetAdapterCount(KCpu* c) { ret(c, 1, 1); }
static void D3D9_GetAdapterIdentifier(KCpu* c) {
    uint32_t p = A(3);
    memset(KMEM + p, 0, 1100);
    gputs(p, "pocketkiln.dll");
    gputs(p + 512, "PocketKiln OpenGL ES Renderer");
    gputs(p + 1024, "\\\\.\\DISPLAY1");
    wr32(p + 1056, 0x00080012); wr32(p + 1060, 0x00060001);
    wr32(p + 1064, 0x10DE); wr32(p + 1068, 0x0402);
    // DeviceIdentifier: fixed, so a game that saves which adapter it was set up for finds the same one each time
    // (GTR2 compares it with its Config.ini's VIDEOGUID: 504B4C4E-0001-4B49-4C4E-504F434B4554)
    // (layout: VendorId 1064, DeviceId 1068, SubSysId 1072, Revision 1076, DeviceIdentifier 1080, WHQLLevel 1096)
    wr32(p + 1080, 0x504B4C4E); wr16(p + 1084, 0x0001); wr16(p + 1086, 0x4B49);
    { static const uint8_t d4[8] = {0x4C, 0x4E, 0x50, 0x4F, 0x43, 0x4B, 0x45, 0x54}; for (int k = 0; k < 8; ++k) wr8(p + 1088 + k, d4[k]); }
    ret(c, 4, 0);
}
static const uint32_t k_modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1366, 768}, {1600, 900}, {1920, 1080}};
// plus the resolution the game was set to fill the screen with, if any
static uint32_t mode_count() { return 8 + (g_fill_w ? 1 : 0); }
static void D3D9_GetAdapterModeCount(KCpu* c) { ret(c, 3, mode_count()); }
static void D3D9_EnumAdapterModes(KCpu* c) {
    uint32_t m = A(3), p = A(4);
    if (m >= mode_count()) { ret(c, 5, D3DERR_INVALIDCALL); return; }
    wr32(p, m < 8 ? k_modes[m][0] : g_fill_w); wr32(p + 4, m < 8 ? k_modes[m][1] : g_fill_h); wr32(p + 8, 60); wr32(p + 12, F_X8R8G8B8);
    ret(c, 5, 0);
}
static void D3D9_GetAdapterDisplayMode(KCpu* c) {
    uint32_t p = A(2);
    wr32(p, 1920); wr32(p + 4, 1080); wr32(p + 8, 60); wr32(p + 12, F_X8R8G8B8);
    ret(c, 3, 0);
}
static void D3D9_CheckDeviceType(KCpu* c) { ret(c, 6, 0); }
static void D3D9_CheckDeviceFormat(KCpu* c) {
    uint32_t fmt = A(6);
    bool ok = fmt != F_P8 && fmt != 0;
    if (kiln_switch("KILN_TEXLOG")) log("CheckDeviceFormat usage %X type %u format %u -> %s", A(4), A(5), fmt, ok ? "yes" : "no");
    ret(c, 7, ok ? 0 : D3DERR_NOTAVAILABLE);
}
// (this, adapter, device type, format, windowed, multisample type, quality levels*): 2x, 4x and 8x and the non-maskable kind
// are reported. Multisampled surfaces are made as ordinary ones (the sample count is left out), so a game that requires
// antialiasing (Alan Wake's American Nightmare refuses to start without it) runs, without the antialiasing.
static void D3D9_CheckDeviceMultiSampleType(KCpu* c) {
    uint32_t t = A(5);
    bool ok = t == 0 || t == 1 || t == 2 || t == 4 || t == 8;
    if (A(6)) wr32(A(6), ok ? (t == 1 ? 4 : 1) : 0);
    ret(c, 7, ok ? 0 : D3DERR_NOTAVAILABLE);
}
static void D3D9_CheckDepthStencilMatch(KCpu* c) { ret(c, 6, 0); }
static void fill_caps(uint32_t p) {
    memset(KMEM + p, 0, 304);
    auto W = [&](uint32_t off, uint32_t v) { wr32(p + off, v); };
    auto WF = [&](uint32_t off, float v) { uint32_t u; memcpy(&u, &v, 4); wr32(p + off, u); };
    W(0, 1);
    W(8, 0x20000);                         // Caps: READ_SCANLINE
    W(12, 0xE0020000u);                    // Caps2: CANAUTOGENMIPMAP | FULLSCREENGAMMA | DYNAMICTEXTURES
    W(16, 0x3A0);
    W(20, 0x8000000Fu);                    // presentation intervals
    W(28, 0x001BBEF0u);                    // DevCaps (HW T&L, pure device, etc.)
    W(32, 0x000E6FF2u);
    W(36, 0x07732191u);
    W(40, 0xFF); W(44, 0x3FFF); W(48, 0x3FFF); W(52, 0xFF);
    W(56, 0x00084208u);
    W(60, 0x0001EC45u);                    // TextureCaps (no POW2 restriction)
    W(64, 0x03030700u); W(68, 0x03030300u); W(72, 0x03030300u);
    W(76, 0x3F); W(80, 0x3F); W(84, 0x1F);
    W(88, 8192); W(92, 8192); W(96, 2048); W(100, 8192); W(104, 8192); W(108, 16);
    WF(112, 1e10f); WF(116, -1e8f); WF(120, -1e8f); WF(124, 1e8f); WF(128, 1e8f);
    W(136, 0x1FF); W(140, 0x80008); W(144, 0x03FEFFFF); W(148, 8); W(152, 8);
    W(156, 0x17B); W(160, 8); W(164, 8); W(168, 4); W(172, 0);
    WF(176, 256.0f); W(180, 0xFFFFF); W(184, 0xFFFFFF); W(188, 16); W(192, 255);
    W(196, 0xFFFE0300u); W(200, 256); W(204, 0xFFFF0300u); WF(208, 8.0f);
    W(212, 0x51); W(224, 0); W(228, 0); W(232, 1); W(236, 0x30F); W(240, 4); W(244, 0x03000300);
    W(248, 1); W(252, 24); W(256, 32); W(260, 4);
    W(264, 0x1F); W(268, 24); W(272, 32); W(276, 4); W(280, 512);
    W(284, 0x03000300); W(288, 65535); W(292, 65535); W(296, 32768); W(300, 32768);
}
static void D3D9_GetDeviceCaps(KCpu* c) { fill_caps(A(3)); ret(c, 4, 0); }
static void D3D9_GetAdapterMonitor(KCpu* c) { ret(c, 2, 0x50001); }

static void init_default_states(Device* d) {
    uint32_t* rs = d->rs;
    rs[7] = 1; rs[8] = 3; rs[9] = 2; rs[14] = 1; rs[16] = 1; rs[19] = 2; rs[20] = 1; rs[22] = 3; rs[23] = 4; rs[25] = 8;
    rs[53] = rs[54] = rs[55] = 1; rs[56] = 8; rs[58] = rs[59] = 0xFFFFFFFFu; rs[60] = 0xFFFFFFFFu;
    rs[186] = rs[187] = rs[188] = 1; rs[189] = 8;
    rs[136] = 1; rs[137] = 1; rs[141] = 1; rs[145] = 1; rs[146] = 2; rs[168] = 0xF; rs[171] = 1; rs[207] = 2; rs[208] = 1; rs[209] = 1;
    float one = 1.0f;
    memcpy(&rs[37], &one, 4); memcpy(&rs[38], &one, 4); memcpy(&rs[154], &one, 4);
    for (int s = 0; s < 8; ++s) {
        d->tss[s][1] = s == 0 ? 4 : 1; d->tss[s][2] = 2; d->tss[s][3] = 1;
        d->tss[s][4] = s == 0 ? 2 : 1; d->tss[s][5] = 2; d->tss[s][6] = 1; d->tss[s][11] = (uint32_t)s;
    }
    for (int s = 0; s < 20; ++s) { d->ss[s][1] = d->ss[s][2] = d->ss[s][3] = 1; d->ss[s][5] = d->ss[s][6] = 1; d->ss[s][10] = 1; }
    for (auto& m : d->transforms) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
}

// (IDirect3D9Ex::CreateDeviceEx has a display mode before [out]: n arguments)
static void create_device(KCpu* c, uint32_t out, int n) {
    uint32_t pp = A(5);
    Device* d = new Device();
    for (int k = 0; k < 14; ++k) d->pp[k] = rd32(pp + 4 * k);
    uint32_t w = d->pp[0] ? d->pp[0] : 640, h = d->pp[1] ? d->pp[1] : 480;
    log("CreateDevice backbuffer %ux%u fmt %u windowed %u autodepth %u (%u) flags %X, perf switches %X", w, h, d->pp[2], d->pp[8], d->pp[9], d->pp[10], A(4), kplat::perf_flags());
    g_gl_thread = std::this_thread::get_id();
    // Without D3DCREATE_FPU_PRESERVE, Direct3D 9 switches the calling thread's x87 FPU to single precision,
    // round to nearest. The game's float maths was written (and tuned) under that mode.
    if (!(A(4) & 0x2u)) c->fcw = (uint16_t)(c->fcw & ~0xF00u);
    if (!kplat::gl_init((int)w, (int)h)) { ret(c, n, D3DERR_NOTAVAILABLE); return; }
    if (g_want_render_thread) kgt::start([] { kplat::gl_release(); return true; }, [] { return kplat::gl_acquire(); });
    log("GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    preload_shader_cache();
    d->pp[0] = w; d->pp[1] = h;
    for (int k = 0; k < 14; ++k) wr32(pp + 4 * k, d->pp[k]);
    d->d3d9 = A(0);
    d->focus_wnd = A(3);
    if (!d->pp[8]) window_fit_mode(d->pp[7] ? d->pp[7] : d->focus_wnd, (int)w, (int)h);   // full screen
    else window_fit_windowed(d->pp[7] ? d->pp[7] : d->focus_wnd, (int)w, (int)h);
    glGenVertexArrays(1, &d->vao);
    ring_init(g_vring, GL_ARRAY_BUFFER, 4u << 20);
    glBindVertexArray(d->vao);
    ring_init(g_iring, GL_ELEMENT_ARRAY_BUFFER, 2u << 20);
    glBindVertexArray(0);
    for (auto& v : d->vsc_ser) v = 1;
    for (auto& v : d->psc_ser) v = 1;
    gl_touched();
    glGenSamplers(16, d->samplers);
    d->backbuffer = make_rt_surface(w, h, F_X8R8G8B8, false);
    d->backbuffer->is_backbuffer = true;
    if (d->pp[9]) d->autodepth = make_rt_surface(w, h, d->pp[10], true);
    d->rt[0] = d->backbuffer;
    d->ds = d->autodepth;
    d->viewport[2] = w; d->viewport[3] = h;
    float one = 1.0f;
    memcpy(&d->viewport[5], &one, 4);
    d->scissor[2] = (int32_t)w; d->scissor[3] = (int32_t)h;
    init_default_states(d);
    for (int ch = 0; ch < 3; ++ch) for (int k = 0; k < 256; ++k) d->gamma[ch][k] = (uint16_t)(k * 257);
    d->obj = com_new(c_dev, d);
    g_dev = d;
    wr32(out, d->obj);
    // blit program for Present
    std::string err;
    GLuint v = compile(GL_VERTEX_SHADER,
                       "#version 300 es\nlayout(location=0) in vec2 p;\nout vec2 uv;\nuniform vec4 r;\nuniform vec4 s;\n"
                       "void main(){ uv = s.xy + vec2(p.x, 1.0-p.y) * s.zw; gl_Position = vec4(r.xy + p*r.zw, 0.0, 1.0); }\n", err);
    GLuint f = compile(GL_FRAGMENT_SHADER,
                       "#version 300 es\nprecision mediump float;\nin vec2 uv;\nuniform sampler2D t;\nuniform sampler2D g;\nuniform int ramp;\nout vec4 o;\n"
                       "void main(){ vec3 c = texture(t, uv).rgb;\n"
                       "  if (ramp != 0) { vec3 x = clamp(c, 0.0, 1.0) * (255.0 / 256.0) + 0.5 / 256.0;\n"
                       "    c = vec3(texture(g, vec2(x.r, 0.5)).r, texture(g, vec2(x.g, 0.5)).g, texture(g, vec2(x.b, 0.5)).b); }\n"
                       "  o = vec4(c, 1.0); }\n", err);
    d->blit_prog = link(v, f, err);
    float quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenBuffers(1, &d->blit_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, d->blit_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    ret(c, n, 0);
}
static void D3D9_CreateDevice(KCpu* c) { create_device(c, A(6), 7); }
static void D3D9_CreateDeviceEx(KCpu* c) { create_device(c, A(7), 8); }

// ------------------------------------------------------------------ IDirect3DDevice9
#define DEV Device* d = H<Device>(A(0))

static void Dev_TestCooperativeLevel(KCpu* c) { ret(c, 1, 0); }
static void Dev_GetAvailableTextureMem(KCpu* c) { ret(c, 1, 512u << 20); }
static void Dev_GetDirect3D(KCpu* c) { DEV; wr32(A(1), d->d3d9); ret(c, 2, 0); }
static void Dev_GetDeviceCaps(KCpu* c) { fill_caps(A(1)); ret(c, 2, 0); }
static void Dev_GetDisplayMode(KCpu* c) {
    DEV;
    uint32_t p = A(2);
    wr32(p, d->pp[0]); wr32(p + 4, d->pp[1]); wr32(p + 8, 60); wr32(p + 12, F_X8R8G8B8);
    ret(c, 3, 0);
}
static void Dev_GetCreationParameters(KCpu* c) {
    DEV;
    uint32_t p = A(1);
    wr32(p, 0); wr32(p + 4, 1); wr32(p + 8, g_proc.main_hwnd); wr32(p + 12, 0x40);
    (void)d;
    ret(c, 2, 0);
}
static void reset_device(KCpu* c, int n) {
    DEV;
    uint32_t pp = A(1);
    log("Device Reset %ux%u", rd32(pp), rd32(pp + 4));
    for (int k = 0; k < 14; ++k) d->pp[k] = rd32(pp + 4 * k);
    if (!d->pp[0]) d->pp[0] = d->backbuffer->w;
    if (!d->pp[1]) d->pp[1] = d->backbuffer->h;
    if (d->pp[0] != d->backbuffer->w || d->pp[1] != d->backbuffer->h) {
        d->backbuffer = make_rt_surface(d->pp[0], d->pp[1], F_X8R8G8B8, false);
        d->backbuffer->is_backbuffer = true;
        if (d->pp[9]) d->autodepth = make_rt_surface(d->pp[0], d->pp[1], d->pp[10], true);
    }
    for (int k = 0; k < 14; ++k) wr32(pp + 4 * k, d->pp[k]);
    d->rt[0] = d->backbuffer;
    for (int k = 1; k < 4; ++k) d->rt[k] = nullptr;
    d->ds = d->autodepth;
    d->viewport[0] = d->viewport[1] = 0; d->viewport[2] = d->pp[0]; d->viewport[3] = d->pp[1];
    init_default_states(d);
    if (!d->pp[8]) window_fit_mode(d->pp[7] ? d->pp[7] : d->focus_wnd, (int)d->pp[0], (int)d->pp[1]);   // full screen
    ret(c, n, 0);
}
static void Dev_Reset(KCpu* c) { reset_device(c, 2); }
static void Dev_ResetEx(KCpu* c) { reset_device(c, 3); }   // (and a display mode)

// Debug: KILN_CAMDUMP=f1,f2,... logs the view/projection matrices and snapshots guest memory
// (image + heap) to camdump_<f>.bin at those presented frames.
extern "C" uint32_t kiln_heap_top();
// KILN_LOGFRAME=n: log every transform / vertex shader constant upload during presented frame n, with the caller.
static int g_dbg_frame = 0;
static bool dbg_log_now() {
    static int want = kiln_switch("KILN_LOGFRAME") ? atoi(kiln_switch("KILN_LOGFRAME")) : -1;
    return g_dbg_frame + 1 == want;
}
static void debug_camdump(Device* d) {
    static const char* spec = kiln_switch("KILN_CAMDUMP");
    int frame = ++g_dbg_frame;
    if (!spec) return;
    char key[16];
    snprintf(key, sizeof key, "%d", frame);
    std::string s = std::string(",") + spec + ",";
    if (s.find(std::string(",") + key + ",") == std::string::npos) return;
    const float* v = d->transforms[2];
    const float* p = d->transforms[3];
    krt::log("camdump frame %d view: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", frame, v[0], v[1], v[2], v[3], v[4], v[5],
             v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
    krt::log("camdump frame %d proj: %g %g %g %g", frame, p[0], p[5], p[10], p[14]);
    for (int r = 0; r < 24; ++r)
        krt::log("camdump frame %d vsc%d: %g %g %g %g", frame, r, d->vsc[r][0], d->vsc[r][1], d->vsc[r][2], d->vsc[r][3]);
    char name[64];
    snprintf(name, sizeof name, "camdump_%d.bin", frame);
    if (FILE* f = fopen(name, "wb")) {
        uint32_t regions[2][2] = {{0x00400000u, 0x06600000u}, {0x08000000u, kiln_heap_top()}};
        for (auto& r : regions) {
            fwrite(&r[0], 4, 1, f);
            fwrite(&r[1], 4, 1, f);
            fwrite(KMEM + r[0], 1, r[1] - r[0], f);
        }
        fclose(f);
    }
}

// ------------------------------------------------------------------ performance overlay / log
// Once a second the log gets the frame time split into game code and runtime categories; the overlay shows
// FPS (big) and below it ms per frame for: game code (white), rendering (orange), present/swap (cyan),
// audio + waits + other runtime calls (grey).
bool g_perf_overlay = true;
static uint32_t g_draw_count, g_const_count;
struct PerfSec { double fps, game, render, present, rest; };
static PerfSec g_perf_shown{};

static void ov_rect(int x, int ytop, int w, int h, int sh) {
    glScissor(x, sh - (ytop + h), w, h);
    glClear(GL_COLOR_BUFFER_BIT);
}
static int ov_text(int x, int ytop, int s, const char* txt, int sh) {
    static const uint8_t segs[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
    int t = std::max(2, s / 4);
    for (const char* p = txt; *p; ++p) {
        if (*p == '.') { ov_rect(x, ytop + 2 * s + 2 * t, t, t, sh); x += 2 * t; continue; }
        if (*p < '0' || *p > '9') { x += s / 2; continue; }
        uint8_t m = segs[*p - '0'];
        if (m & 0x01) ov_rect(x + t, ytop, s, t, sh);
        if (m & 0x02) ov_rect(x + s + t, ytop + t, t, s, sh);
        if (m & 0x04) ov_rect(x + s + t, ytop + 2 * t + s, t, s, sh);
        if (m & 0x08) ov_rect(x + t, ytop + 2 * s + 2 * t, s, t, sh);
        if (m & 0x10) ov_rect(x, ytop + 2 * t + s, t, s, sh);
        if (m & 0x20) ov_rect(x, ytop + t, t, s, sh);
        if (m & 0x40) ov_rect(x + t, ytop + s + t, s, t, sh);
        x += s + 3 * t;
    }
    return x;
}
static void perf_overlay(int sh) {
    const PerfSec& p = g_perf_shown;
    if (p.fps <= 0) return;
    glEnable(GL_SCISSOR_TEST);
    char b[32];
    int x0 = 24, y0 = 24;
    glClearColor(0, 0, 0, 0.6f);
    ov_rect(x0 - 8, y0 - 8, 380, 112, sh);
    snprintf(b, sizeof b, "%.0f", p.fps);
    if (p.fps >= 50) glClearColor(0.3f, 1, 0.3f, 1); else if (p.fps >= 28) glClearColor(1, 0.85f, 0.2f, 1); else glClearColor(1, 0.3f, 0.3f, 1);
    ov_text(x0, y0, 18, b, sh);
    const struct { double v; float r, g, bl; } parts[] = {
        {p.game, 1, 1, 1}, {p.render, 1, 0.6f, 0.2f}, {p.present, 0.3f, 0.9f, 1}, {p.rest, 0.6f, 0.6f, 0.6f}};
    int x = x0;
    for (auto& q : parts) {
        snprintf(b, sizeof b, "%.1f", q.v);
        glClearColor(q.r, q.g, q.bl, 1);
        x = ov_text(x, y0 + 62, 9, b, sh) + 16;
    }
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
}

static void perf_frame_start() {
    static double last = -1, sec_start = -1;
    static double acc_frame, acc_game, acc_render, acc_present, acc_audio, acc_wait, acc_other;
    static uint32_t frames, acc_draws, acc_consts;
    extern double g_last_present_secs;
    double now = now_seconds();
    double secs[4];
    uint32_t calls[4];
    perf_take(secs, calls);
    if (last >= 0) {
        double ft = now - last;
        double render = std::max(0.0, secs[1] - g_last_present_secs);
        acc_frame += ft;
        acc_render += render;
        acc_present += g_last_present_secs;
        acc_audio += secs[2];
        acc_wait += secs[3];
        acc_other += secs[0];
        acc_game += std::max(0.0, ft - secs[0] - secs[1] - secs[2] - secs[3]);
        acc_draws += g_draw_count;
        acc_consts += g_const_count;
        frames++;
    } else {
        sec_start = now;
    }
    g_draw_count = g_const_count = 0;
    last = now;
    if (now - sec_start >= 1.0 && frames) {
        double n = frames, ms = 1000.0 / n;
        g_perf_shown = {n / (now - sec_start), acc_game * ms, acc_render * ms, acc_present * ms, (acc_audio + acc_wait + acc_other) * ms};
        krt::log("perf: %.1f fps | frame %.1f ms = game %.1f + render %.1f + present %.1f + audio %.1f + wait %.1f + other %.1f | %u draws, %u const uploads, %u KB UP + %u KB buffer data per frame",
                 g_perf_shown.fps, acc_frame * ms, acc_game * ms, acc_render * ms, acc_present * ms, acc_audio * ms, acc_wait * ms, acc_other * ms,
                 (unsigned)(acc_draws / n), (unsigned)(acc_consts / n), (unsigned)(g_up_bytes / n / 1024), (unsigned)(g_vb_bytes / n / 1024));
        g_up_bytes = g_vb_bytes = 0;
        static int nsec = 0;
        static uint32_t top_frames = 0;
        top_frames += frames;
        if (++nsec % 5 == 0) {
            perf_log_top(top_frames, 10);
            top_frames = 0;
            // the cost of one draw on average, split up (microseconds)
            static double us = 0;
            if (us == 0) { uint64_t c0 = dticks(); double w0 = now_seconds(); while (now_seconds() - w0 < 0.002) {} us = (now_seconds() - w0) * 1e6 / (double)(dticks() - c0); }
            if (g_dt_draws) {
                double n = (double)g_dt_draws;
                krt::log("draw cost (us per draw over %llu draws): total %.1f = states %.1f + program/constants/textures %.1f + vertex layout %.1f + copy and GL draw %.1f",
                         (unsigned long long)g_dt_draws, g_dt[3] * us / n, g_dt[0] * us / n, g_dt[1] * us / n, g_dt[2] * us / n,
                         (double)(g_dt[3] - g_dt[0] - g_dt[1] - g_dt[2]) * us / n);
            }
            memset(g_dt, 0, sizeof g_dt);
            g_dt_draws = 0;
        }
        acc_frame = acc_game = acc_render = acc_present = acc_audio = acc_wait = acc_other = 0;
        acc_draws = acc_consts = frames = 0;
        sec_start = now;
    }
}
double g_last_present_secs = 0;
std::atomic<int> g_bb_w{0}, g_bb_h{0};  // back buffer size, for mapping screen taps
std::atomic<uint32_t> g_presents{0};     // frames shown so far

static float g_present_src[4] = {0, 0, 0, 0};   // left, top, right, bottom (none: all of the back buffer)
static bool g_d3d8 = false;                     // the program asked for Direct3D 8
static void present(Device* d) {
    double present_t0 = now_seconds();
    on_gl([f = d->frame] {   // a GL error during the frame (a draw the driver refused): the first few, so a log shows them
        static int told = 0;
        GLenum e = glGetError();
        if (e != GL_NO_ERROR && told < 8) { ++told; log("d3d9: GL error %04X during frame %d", e, f); }
    });
    gl_touched();
    ring_next(g_vring);
    ring_next(g_iring);
    scene_frame_end();
    menu_quads_frame_end();
    perf_frame_start();
    cheats_apply();
    debug_camdump(d);
    if (probe_frame(d) && d->rt[0]) { bind_fbo(d); probe_target(d, d->rt[0], "presented"); }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    int sw = kplat::surface_width(), sh = kplat::surface_height();
    glViewport(0, 0, sw, sh);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    float bw = (float)d->backbuffer->w, bh = (float)d->backbuffer->h;
    g_bb_w = d->backbuffer->w; g_bb_h = d->backbuffer->h;
    // the part of the back buffer that is shown (Present's source rectangle, kept for Direct3D 8: GameMaker 8 makes
    // a back buffer the size of the screen and shows the part its room takes)
    float su = 0, sv = 0, sw_ = 1, sh_ = 1;
    if (g_present_src[2] > g_present_src[0] && g_present_src[3] > g_present_src[1]) {
        su = g_present_src[0] / bw; sv = g_present_src[1] / bh;
        sw_ = (g_present_src[2] - g_present_src[0]) / bw; sh_ = (g_present_src[3] - g_present_src[1]) / bh;
        bw = (float)(g_present_src[2] - g_present_src[0]); bh = (float)(g_present_src[3] - g_present_src[1]);
        g_bb_w = (uint32_t)bw; g_bb_h = (uint32_t)bh;
    }
    g_presents++;
    float sx = sw / bw, sy = sh / bh, s = std::min(sx, sy);
    float w = bw * s / sw * 2, h = bh * s / sh * 2;
    glUseProgram(d->blit_prog);
    static GLint loc_r = -2, loc_t = -2, loc_ramp = -2, loc_g = -2;   // (the blit program is made once)
    if (loc_r == -2) {
        loc_r = glGetUniformLocation(d->blit_prog, "r"); loc_t = glGetUniformLocation(d->blit_prog, "t");
        loc_ramp = glGetUniformLocation(d->blit_prog, "ramp"); loc_g = glGetUniformLocation(d->blit_prog, "g");
    }
    glUniform4f(loc_r, -w / 2, -h / 2, w, h);
    { static GLint loc_s = -2; if (loc_s == -2) loc_s = glGetUniformLocation(d->blit_prog, "s"); glUniform4f(loc_s, su, sv, sw_, sh_); }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, d->backbuffer->gl_tex);
    glBindSampler(0, 0);
    glUniform1i(loc_t, 0);
    // the game's gamma ramp (its brightness setting on PC): a 256-entry lookup per channel
    if (d->gamma_dirty) {
        d->gamma_dirty = false;
        uint8_t px[256 * 4];
        for (int k = 0; k < 256; ++k) {
            for (int ch = 0; ch < 3; ++ch) px[k * 4 + ch] = (uint8_t)(d->gamma[ch][k] >> 8);
            px[k * 4 + 3] = 255;
        }
        if (!d->gamma_tex) glGenTextures(1, &d->gamma_tex);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, d->gamma_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    bool ramp = !d->gamma_identity && d->gamma_tex;
    glUniform1i(loc_ramp, ramp ? 1 : 0);
    if (ramp) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, d->gamma_tex);
        glBindSampler(1, 0);
        glUniform1i(loc_g, 1);
        glActiveTexture(GL_TEXTURE0);
    }
    glBindVertexArray(d->vao);
    for (int k = 0; k < 16; ++k) glDisableVertexAttribArray(k);
    glBindBuffer(GL_ARRAY_BUFFER, d->blit_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (g_perf_overlay) perf_overlay(sh);
    if (kgt::g_on) {   // the swap is played on the drawing thread; the game goes on with the next frame
        int f = d->frame++;
        kgt::defer([f] { kplat::gl_swap(); kplat::on_frame(f); });
        kgt::submit(true);
        kgt::log_stats();
    } else {
        kplat::gl_swap();
        kplat::on_frame(d->frame++);
    }
    g_last_present_secs = now_seconds() - present_t0;
}
static void debug_poke() {   // debug: KILN_POKE=addr=value,... written before every present
    static const char* q0 = kiln_switch("KILN_POKE");
    for (const char* q = q0; q && *q;) {
        uint32_t ad = (uint32_t)strtoul(q, (char**)&q, 16);
        if (*q != '=') break;
        uint32_t v = (uint32_t)strtoul(q + 1, (char**)&q, 16);
        wr32(ad, v);
        if (*q == ',') ++q;
    }
}
static void present(KCpu* c, int n) {
    DEV;
    debug_poke();
    if (const char* t = kiln_switch("KILN_FPTRAP")) {   // debug: trap the first invalid float operation after frame n
        static bool on = false;
#if defined(__x86_64__) || defined(__i386__)
        if (!on && g_dbg_frame >= atoi(t)) { on = true; feenableexcept(FE_INVALID); log("FP trap on"); }
#else
        (void)on; (void)t;
#endif
    }
    if (g_d3d8) {
        if (A(1)) for (int k = 0; k < 4; ++k) g_present_src[k] = (float)(int32_t)rd32(A(1) + 4 * k);
        else g_present_src[2] = g_present_src[3] = 0;
    }
    present(d);
    ret(c, n, 0);
}
static void Dev_Present(KCpu* c) { present(c, 5); }
static void Dev_PresentEx(KCpu* c) { present(c, 6); }   // (and flags)
static void Dev_GetBackBuffer(KCpu* c) {
    DEV;
    com_addref_obj(d->backbuffer->obj);
    wr32(A(4), d->backbuffer->obj);
    ret(c, 5, 0);
}
// (this, swapchain, flags, D3DGAMMARAMP*): WORD red[256], green[256], blue[256]
static void Dev_SetGammaRamp(KCpu* c) {
    DEV;
    uint32_t p = A(3);
    if (p) {
        bool ident = true;
        for (int ch = 0; ch < 3; ++ch)
            for (int k = 0; k < 256; ++k) {
                uint16_t v;
                memcpy(&v, KMEM + p + (ch * 256 + k) * 2, 2);
                d->gamma[ch][k] = v;
                if (std::abs((int)v - k * 257) > 257) ident = false;
            }
        d->gamma_identity = ident;
        d->gamma_dirty = true;
        log("d3d9: gamma ramp set%s (mid-grey 128 -> %u, 64 -> %u)", ident ? " (identity)" : "", d->gamma[0][128] >> 8, d->gamma[0][64] >> 8);
    }
    ret(c, 4, 0);
}
static void Dev_GetGammaRamp(KCpu* c) {
    DEV;
    if (A(2)) memcpy(KMEM + A(2), d->gamma, sizeof d->gamma);
    ret(c, 3, 0);
}
static void Dev_GetRasterStatus(KCpu* c) { wr32(A(2), 0); wr32(A(2) + 4, 0); ret(c, 3, 0); }

static void Dev_CreateTexture(KCpu* c) {
    DEV;
    uint32_t o = tex_new(d, 0, A(1), A(2), 1, A(3), A(4), A(5), A(6));
    // KILN_TEXLOG: the textures the game makes (size, levels, usage, format, pool)
    if (kiln_switch("KILN_TEXLOG")) log("texture %ux%u levels %u usage %X format %u pool %u", A(1), A(2), A(3), A(4), A(5), A(6));
    wr32(A(7), o);
    ret(c, 9, 0);
}
static void Dev_CreateVolumeTexture(KCpu* c) {
    DEV;
    uint32_t o = tex_new(d, 2, A(1), A(2), A(3), A(4), A(5), A(6), A(7));
    wr32(A(8), o);
    ret(c, 10, 0);
}
static void Dev_CreateCubeTexture(KCpu* c) {
    DEV;
    uint32_t o = tex_new(d, 1, A(1), A(1), 1, A(2), A(3), A(4), A(5));
    wr32(A(6), o);
    ret(c, 8, 0);
}
static void Dev_CreateVertexBuffer(KCpu* c) {
    Buf* b = new Buf();
    b->size = A(1); b->usage = A(2); b->fvf = A(3); b->pool = A(4);
    b->mem = galloc(std::max(16u, b->size), true);
    b->obj = com_new(c_vb, b);
    wr32(A(5), b->obj);
    ret(c, 7, 0);
}
static void Dev_CreateIndexBuffer(KCpu* c) {
    Buf* b = new Buf();
    b->size = A(1); b->usage = A(2); b->fmt = A(3); b->pool = A(4);
    b->index = true;
    b->mem = galloc(std::max(16u, b->size), true);
    b->obj = com_new(c_ib, b);
    wr32(A(5), b->obj);
    ret(c, 7, 0);
}
static void Dev_CreateRenderTarget(KCpu* c) {
    Surf* s = make_rt_surface(A(1), A(2), A(3), false);
    wr32(A(7), s->obj);
    ret(c, 9, 0);
}
static void Dev_CreateDepthStencilSurface(KCpu* c) {
    Surf* s = make_rt_surface(A(1), A(2), A(3), true);
    wr32(A(7), s->obj);
    ret(c, 9, 0);
}
static void Dev_CreateOffscreenPlainSurface(KCpu* c) {
    Surf* s = new Surf();
    s->w = A(1); s->h = A(2); s->fmt = A(3); s->pool = A(4);
    s->obj = com_new(c_surf, s);
    wr32(A(5), s->obj);
    ret(c, 7, 0);
}
// ---- Direct3D 9Ex (Windows Vista's): what GameMaker: Studio's runner asks for. The same device with a few more
// methods; the shared handles and usages the Ex forms add aren't used.
static void Dev_CreateRenderTargetEx(KCpu* c) {
    Surf* s = make_rt_surface(A(1), A(2), A(3), false);
    wr32(A(7), s->obj);
    ret(c, 10, 0);
}
static void Dev_CreateDepthStencilSurfaceEx(KCpu* c) {
    Surf* s = make_rt_surface(A(1), A(2), A(3), true);
    wr32(A(7), s->obj);
    ret(c, 10, 0);
}
static void Dev_CreateOffscreenPlainSurfaceEx(KCpu* c) {
    Surf* s = new Surf();
    s->w = A(1); s->h = A(2); s->fmt = A(3); s->pool = A(4);
    s->obj = com_new(c_surf, s);
    wr32(A(5), s->obj);
    ret(c, 8, 0);
}
static void mode_ex(uint32_t p, uint32_t w, uint32_t h) {   // D3DDISPLAYMODEEX (its Size stays as given)
    wr32(p + 4, w); wr32(p + 8, h); wr32(p + 12, 60); wr32(p + 16, F_X8R8G8B8); wr32(p + 20, 1 /* progressive */);
}
static void Dev_GetDisplayModeEx(KCpu* c) {   // (this, swap chain, mode*, rotation*)
    DEV;
    if (A(2)) mode_ex(A(2), d->pp[0], d->pp[1]);
    if (A(3)) wr32(A(3), 1);
    ret(c, 4, 0);
}
static void Dev_GetMaximumFrameLatency(KCpu* c) { if (A(1)) wr32(A(1), 3); ret(c, 2, 0); }
static void Dev_GetGPUThreadPriority(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, 0); }
static void D3D9_GetAdapterModeCountEx(KCpu* c) { ret(c, 3, mode_count()); }
static void D3D9_EnumAdapterModesEx(KCpu* c) {   // (this, adapter, filter*, mode, mode*)
    uint32_t m = A(3), p = A(4);
    if (m >= mode_count()) { ret(c, 5, D3DERR_INVALIDCALL); return; }
    mode_ex(p, m < 8 ? k_modes[m][0] : g_fill_w, m < 8 ? k_modes[m][1] : g_fill_h);
    ret(c, 5, 0);
}
static void D3D9_GetAdapterDisplayModeEx(KCpu* c) {   // (this, adapter, mode*, rotation*)
    if (A(2)) mode_ex(A(2), 1920, 1080);
    if (A(3)) wr32(A(3), 1);
    ret(c, 4, 0);
}
static void D3D9_GetAdapterLUID(KCpu* c) { if (A(2)) { wr32(A(2), 1); wr32(A(2) + 4, 0); } ret(c, 3, 0); }
static void Direct3DCreate9Ex(KCpu* c);

static void Dev_SetRenderTarget(KCpu* c) {
    DEV;
    uint32_t idx = A(1);
    Surf* s = H<Surf>(A(2));
    if (idx < 4) d->rt[idx] = s;
    if (idx == 0 && s) {
        d->viewport[0] = d->viewport[1] = 0; d->viewport[2] = s->w; d->viewport[3] = s->h;
        float z0 = 0, z1 = 1;
        memcpy(&d->viewport[4], &z0, 4); memcpy(&d->viewport[5], &z1, 4);
        d->scissor[0] = d->scissor[1] = 0; d->scissor[2] = (int32_t)s->w; d->scissor[3] = (int32_t)s->h;
    }
    ret(c, 3, 0);
}
static void Dev_GetRenderTarget(KCpu* c) {
    DEV;
    uint32_t idx = A(1);
    Surf* s = idx < 4 ? d->rt[idx] : nullptr;
    if (!s) { wr32(A(2), 0); ret(c, 3, 0x8876086Cu); return; }
    com_addref_obj(s->obj);
    wr32(A(2), s->obj);
    ret(c, 3, 0);
}
static void Dev_SetDepthStencilSurface(KCpu* c) {
    DEV;
    d->ds = H<Surf>(A(1));
    ret(c, 2, 0);
}
static void Dev_GetDepthStencilSurface(KCpu* c) {
    DEV;
    if (!d->ds) { wr32(A(1), 0); ret(c, 2, 0x8876086Cu); return; }
    com_addref_obj(d->ds->obj);
    wr32(A(1), d->ds->obj);
    ret(c, 2, 0);
}
static void Dev_BeginScene(KCpu* c) { DEV; d->in_scene = true; ret(c, 1, 0); }
static void Dev_EndScene(KCpu* c) { DEV; d->in_scene = false; ret(c, 1, 0); }
static void Dev_Clear(KCpu* c) {
    DEV;
    uint32_t count = A(1), rects = A(2), flags = A(3), color = A(4);
    float z = argf(c, 5);
    uint32_t stencil = A(6);
    gl_touched();
    bind_fbo(d);
    glViewport((GLint)d->viewport[0], (GLint)d->viewport[1], (GLsizei)d->viewport[2], (GLsizei)d->viewport[3]);
    glColorMask(1, 1, 1, 1);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, (color >> 24) / 255.f);
    glClearDepthf(z);
    glClearStencil((GLint)stencil);
    GLbitfield mask = 0;
    if (flags & 1) mask |= GL_COLOR_BUFFER_BIT;
    if ((flags & 2) && d->ds) mask |= GL_DEPTH_BUFFER_BIT;
    if ((flags & 4) && d->ds) mask |= GL_STENCIL_BUFFER_BIT;
    glEnable(GL_SCISSOR_TEST);
    if (count && rects) {
        for (uint32_t i = 0; i < count; ++i) {
            int32_t l = (int32_t)rd32(rects + 16 * i), t = (int32_t)rd32(rects + 16 * i + 4);
            int32_t r = (int32_t)rd32(rects + 16 * i + 8), b = (int32_t)rd32(rects + 16 * i + 12);
            glScissor(l, t, r - l, b - t);
            glClear(mask);
        }
    } else {
        glScissor((GLint)d->viewport[0], (GLint)d->viewport[1], (GLsizei)d->viewport[2], (GLsizei)d->viewport[3]);
        // "Tile-based GPU (Mali) help": a clear of the whole target says its old contents aren't needed
        if (kplat::perf(kplat::PERF_TILE_DISCARD) && d->rt[0] && !d->viewport[0] && !d->viewport[1] &&
            d->viewport[2] == d->rt[0]->w && d->viewport[3] == d->rt[0]->h) {
            GLenum att[2]; GLsizei n = 0;
            if (mask & GL_COLOR_BUFFER_BIT) att[n++] = GL_COLOR_ATTACHMENT0;
            if ((mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) == (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) att[n++] = GL_DEPTH_STENCIL_ATTACHMENT;
            if (n) glInvalidateFramebuffer(GL_FRAMEBUFFER, n, att);
        }
        glClear(mask);
    }
    glDisable(GL_SCISSOR_TEST);
    ret(c, 7, 0);
}
static void Dev_SetTransform(KCpu* c) {
    DEV;
    uint32_t st = A(1);
    if (st < 512) memcpy(d->transforms[st], KMEM + A(2), 64);
    if (dbg_log_now()) {
        const float* f = (const float*)(KMEM + A(2));
        krt::log("XFORM %u from %08X src %08X: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", st, rd32(c->esp), A(2), f[0], f[1], f[2], f[3],
                 f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
    }
    ret(c, 3, 0);
}
static void Dev_GetTransform(KCpu* c) {
    DEV;
    uint32_t st = A(1);
    if (st < 512) memcpy(KMEM + A(2), d->transforms[st], 64);
    ret(c, 3, 0);
}
static void Dev_MultiplyTransform(KCpu* c) {
    DEV;
    uint32_t st = A(1);
    if (st < 512) { float m[16], r[16]; memcpy(m, KMEM + A(2), 64); mat_mul(m, d->transforms[st], r); memcpy(d->transforms[st], r, 64); }
    ret(c, 3, 0);
}
static void Dev_SetViewport(KCpu* c) { DEV; memcpy(d->viewport, KMEM + A(1), 24); ret(c, 2, 0); }
static void Dev_GetViewport(KCpu* c) { DEV; memcpy(KMEM + A(1), d->viewport, 24); ret(c, 2, 0); }
static void Dev_SetMaterial(KCpu* c) { DEV; memcpy(d->material, KMEM + A(1), 68); ret(c, 2, 0); }
static void Dev_GetMaterial(KCpu* c) { DEV; memcpy(KMEM + A(1), d->material, 68); ret(c, 2, 0); }
static void Dev_SetLight(KCpu* c) { DEV; if (A(1) < 8) memcpy(d->lights[A(1)], KMEM + A(2), 104); ret(c, 3, 0); }
static void Dev_GetLight(KCpu* c) { DEV; if (A(1) < 8) memcpy(KMEM + A(2), d->lights[A(1)], 104); ret(c, 3, 0); }
static void Dev_LightEnable(KCpu* c) { DEV; if (A(1) < 8) d->light_on[A(1)] = A(2) != 0; ret(c, 3, 0); }
static void Dev_GetLightEnable(KCpu* c) { DEV; wr32(A(2), A(1) < 8 && d->light_on[A(1)]); ret(c, 3, 0); }
static void Dev_SetRenderState(KCpu* c) { DEV; uint32_t s = A(1); if (s < 256) d->rs[s] = A(2); ret(c, 3, 0); }
static void Dev_GetRenderState(KCpu* c) { DEV; uint32_t s = A(1); wr32(A(2), s < 256 ? d->rs[s] : 0); ret(c, 3, 0); }
// A state block: a copy of device state, and which parts of it the block holds. CreateStateBlock's blocks hold
// everything of their kind (all, pixel or vertex state); a recorded one (BeginStateBlock .. EndStateBlock) holds
// only what was set while recording, and recording leaves the device as it was, as in Direct3D 9.
struct StateSnap {
    uint32_t rs[256] = {};
    uint32_t tss[8][33] = {};
    uint32_t ss[20][14] = {};
    Tex* tex[20] = {};
    float transforms[512][16] = {};
    uint32_t viewport[6] = {};
    int32_t scissor[4] = {};
    float vsc[256][4] = {}, psc[224][4] = {};
    int32_t vsi[16][4] = {}, psi[16][4] = {};
    uint32_t vsb[16] = {}, psb[16] = {};
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    VDecl* decl = nullptr;
    uint32_t fvf = 0;
    Stream streams[16];
    uint32_t freq[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    Buf* ib = nullptr;
    float material[17] = {};
    float lights[8][26] = {};
    bool light_on[8] = {};
};
struct SnapMask {   // which parts a block holds
    bool rs[256], tss[8][33], ss[20][14], tex[20], tr[512], vp, sc, vsc[256], psc[224], vsi[16], psi[16], vsb[16], psb[16];
    bool vs, ps, decl, fvf, streams[16], freq[16], ib, material, lights[8], light_on[8];
};
static void snap_get(const Device* d, StateSnap& s) {
    memcpy(s.rs, d->rs, sizeof s.rs); memcpy(s.tss, d->tss, sizeof s.tss); memcpy(s.ss, d->ss, sizeof s.ss);
    memcpy(s.tex, d->tex, sizeof s.tex); memcpy(s.transforms, d->transforms, sizeof s.transforms);
    memcpy(s.viewport, d->viewport, sizeof s.viewport); memcpy(s.scissor, d->scissor, sizeof s.scissor);
    memcpy(s.vsc, d->vsc, sizeof s.vsc); memcpy(s.psc, d->psc, sizeof s.psc); memcpy(s.vsi, d->vsi, sizeof s.vsi);
    memcpy(s.psi, d->psi, sizeof s.psi); memcpy(s.vsb, d->vsb, sizeof s.vsb); memcpy(s.psb, d->psb, sizeof s.psb);
    s.vs = d->vs; s.ps = d->ps; s.decl = d->decl; s.fvf = d->fvf;
    for (int i = 0; i < 16; ++i) { s.streams[i] = d->streams[i]; s.freq[i] = d->freq[i]; }
    s.ib = d->ib;
    memcpy(s.material, d->material, sizeof s.material); memcpy(s.lights, d->lights, sizeof s.lights);
    memcpy(s.light_on, d->light_on, sizeof s.light_on);
}
// copies the masked parts from one copy to another (to = a block's copy when capturing, from = it when applying)
#define SNAP_COPY(F) for (size_t i_ = 0; i_ < sizeof m.F / sizeof m.F[0]; ++i_) if (m.F[i_]) memcpy(&to.F[i_], &from.F[i_], sizeof to.F[i_])
template <class To, class From>
static void snap_copy(To& to, const From& from, const SnapMask& m, bool& vsc_changed, bool& psc_changed) {
    for (int i = 0; i < 256; ++i) if (m.rs[i]) to.rs[i] = from.rs[i];
    for (int k = 0; k < 8; ++k) for (int i = 0; i < 33; ++i) if (m.tss[k][i]) to.tss[k][i] = from.tss[k][i];
    for (int k = 0; k < 20; ++k) for (int i = 0; i < 14; ++i) if (m.ss[k][i]) to.ss[k][i] = from.ss[k][i];
    for (int i = 0; i < 20; ++i) if (m.tex[i]) to.tex[i] = from.tex[i];
    for (int i = 0; i < 512; ++i) if (m.tr[i]) memcpy(to.transforms[i], from.transforms[i], 64);
    if (m.vp) memcpy(to.viewport, from.viewport, sizeof to.viewport);
    if (m.sc) memcpy(to.scissor, from.scissor, sizeof to.scissor);
    for (int i = 0; i < 256; ++i) if (m.vsc[i]) { memcpy(to.vsc[i], from.vsc[i], 16); vsc_changed = true; }
    for (int i = 0; i < 224; ++i) if (m.psc[i]) { memcpy(to.psc[i], from.psc[i], 16); psc_changed = true; }
    SNAP_COPY(vsi); SNAP_COPY(psi); SNAP_COPY(vsb); SNAP_COPY(psb);
    if (m.vs) to.vs = from.vs;
    if (m.ps) to.ps = from.ps;
    if (m.decl) to.decl = from.decl;
    if (m.fvf) to.fvf = from.fvf;
    for (int i = 0; i < 16; ++i) {
        if (m.streams[i]) to.streams[i] = from.streams[i];
        if (m.freq[i]) to.freq[i] = from.freq[i];
    }
    if (m.ib) to.ib = from.ib;
    if (m.material) memcpy(to.material, from.material, sizeof to.material);
    for (int i = 0; i < 8; ++i) if (m.lights[i]) memcpy(to.lights[i], from.lights[i], sizeof to.lights[i]);
    SNAP_COPY(light_on);
}
#undef SNAP_COPY
static void mask_type(SnapMask& m, uint32_t type) {   // D3DSBT_ALL 1, PIXELSTATE 2, VERTEXSTATE 3
    memset(&m, 0, sizeof m);
    bool all = type == 1, px = all || type == 2, vx = all || type == 3;
    memset(m.rs, 1, sizeof m.rs);
    if (all) {
        memset(m.tex, 1, sizeof m.tex); memset(m.tr, 1, sizeof m.tr); m.vp = m.sc = true;
        memset(m.streams, 1, sizeof m.streams); m.ib = true;
    }
    if (px) {
        memset(m.tss, 1, sizeof m.tss);
        for (int k = 0; k < 16; ++k) memset(m.ss[k], 1, sizeof m.ss[k]);
        m.ps = true; memset(m.psc, 1, sizeof m.psc); memset(m.psi, 1, sizeof m.psi); memset(m.psb, 1, sizeof m.psb);
    }
    if (vx) {
        for (int k = 16; k < 20; ++k) memset(m.ss[k], 1, sizeof m.ss[k]);
        m.vs = m.decl = m.fvf = true; memset(m.vsc, 1, sizeof m.vsc); memset(m.vsi, 1, sizeof m.vsi);
        memset(m.vsb, 1, sizeof m.vsb); memset(m.freq, 1, sizeof m.freq);
        m.material = true; memset(m.lights, 1, sizeof m.lights);
        memset(m.light_on, 1, sizeof m.light_on);
    }
}
// what changed between two copies (what was set while recording; a value set to what it already was is missed,
// which changes nothing unless the block is applied later over a different value)
#define DIFF(F) for (size_t i_ = 0; i_ < sizeof m.F / sizeof m.F[0]; ++i_) m.F[i_] = memcmp(&a.F[i_], &b.F[i_], sizeof a.F[i_]) != 0
static void mask_diff(SnapMask& m, const StateSnap& a, const StateSnap& b) {
    memset(&m, 0, sizeof m);
    DIFF(rs); DIFF(tex); DIFF(vsc); DIFF(psc); DIFF(vsi); DIFF(psi); DIFF(vsb); DIFF(psb); DIFF(lights); DIFF(light_on);
    for (int k = 0; k < 8; ++k) for (int i = 0; i < 33; ++i) m.tss[k][i] = a.tss[k][i] != b.tss[k][i];
    for (int k = 0; k < 20; ++k) for (int i = 0; i < 14; ++i) m.ss[k][i] = a.ss[k][i] != b.ss[k][i];
    for (int i = 0; i < 512; ++i) m.tr[i] = memcmp(a.transforms[i], b.transforms[i], 64) != 0;
    m.vp = memcmp(a.viewport, b.viewport, sizeof a.viewport) != 0;
    m.sc = memcmp(a.scissor, b.scissor, sizeof a.scissor) != 0;
    m.vs = a.vs != b.vs; m.ps = a.ps != b.ps; m.decl = a.decl != b.decl; m.fvf = a.fvf != b.fvf;
    for (int i = 0; i < 16; ++i) {
        m.streams[i] = a.streams[i].buf != b.streams[i].buf || a.streams[i].offset != b.streams[i].offset ||
                       a.streams[i].stride != b.streams[i].stride;
        m.freq[i] = a.freq[i] != b.freq[i];
    }
    m.ib = a.ib != b.ib;
    m.material = memcmp(a.material, b.material, sizeof a.material) != 0;
}
#undef DIFF
struct SnapRef {   // the device's state seen as a copy, so snap_copy can read or write it directly
    uint32_t (&rs)[256]; uint32_t (&tss)[8][33]; uint32_t (&ss)[20][14]; Tex* (&tex)[20]; float (&transforms)[512][16];
    uint32_t (&viewport)[6]; int32_t (&scissor)[4]; float (&vsc)[256][4]; float (&psc)[224][4];
    int32_t (&vsi)[16][4]; int32_t (&psi)[16][4]; uint32_t (&vsb)[16]; uint32_t (&psb)[16];
    Shader*& vs; Shader*& ps; VDecl*& decl; uint32_t& fvf; Stream (&streams)[16]; uint32_t (&freq)[16]; Buf*& ib;
    float (&material)[17]; float (&lights)[8][26]; bool (&light_on)[8];
};
static SnapRef dev_ref(Device* d) {
    return {d->rs, d->tss, d->ss, d->tex, d->transforms, d->viewport, d->scissor, d->vsc, d->psc, d->vsi, d->psi, d->vsb,
            d->psb, d->vs, d->ps, d->decl, d->fvf, d->streams, d->freq, d->ib, d->material, d->lights, d->light_on};
}
static void constants_changed(Device* d, bool vsc, bool psc) {   // the shader constants must be uploaded again
    if (vsc) { uint32_t ser = ++d->cser; for (int i = 0; i < 256; ++i) d->vsc_ser[i] = ser; d->vs_last = ser; }
    if (psc) { uint32_t ser = ++d->cser; for (int i = 0; i < 224; ++i) d->psc_ser[i] = ser; d->ps_last = ser; }
}
static void sb_capture(Device* d, StateBlockH* sb) {   // the block's parts take the device's current values
    if (!d || !sb || !sb->snap) return;
    bool v = false, p = false;
    SnapRef r = dev_ref(d);
    snap_copy(*sb->snap, r, *sb->mask, v, p);
}
static void sb_apply(Device* d, StateBlockH* sb) {     // the device takes the block's parts
    if (!d || !sb || !sb->snap) return;
    bool v = false, p = false;
    SnapRef r = dev_ref(d);
    snap_copy(r, *sb->snap, *sb->mask, v, p);
    constants_changed(d, v, p);
}
static StateBlockH* sb_new(Device* d) {
    StateBlockH* sb = new StateBlockH();
    sb->snap = new StateSnap();
    sb->mask = new SnapMask();
    if (d) snap_get(d, *sb->snap);
    return sb;
}
static StateSnap* g_recording = nullptr;   // the device's state when BeginStateBlock was called
static void Dev_CreateStateBlock(KCpu* c) {
    DEV;
    StateBlockH* sb = sb_new(d);
    sb->type = A(1) ? A(1) : 1;
    mask_type(*sb->mask, sb->type);
    sb->obj = com_new(c_sb, sb);
    wr32(A(2), sb->obj);
    ret(c, 3, 0);
}
static void Dev_BeginStateBlock(KCpu* c) {
    DEV;
    if (g_recording) { ret(c, 1, 0x8876086Cu); return; }   // D3DERR_INVALIDCALL: already recording
    g_recording = new StateSnap();
    snap_get(d, *g_recording);
    ret(c, 1, 0);
}
static void Dev_EndStateBlock(KCpu* c) {
    DEV;
    StateBlockH* sb = sb_new(d);   // holds the state as set while recording
    sb->type = 0;
    if (g_recording) {
        mask_diff(*sb->mask, *sb->snap, *g_recording);
        bool v = false, p = false;   // and the device goes back to how it was
        SnapRef r = dev_ref(d);
        SnapMask all; memset(&all, 1, sizeof all);
        snap_copy(r, *g_recording, all, v, p);
        constants_changed(d, true, true);
        delete g_recording;
        g_recording = nullptr;
    } else mask_type(*sb->mask, 1);
    sb->obj = com_new(c_sb, sb);
    wr32(A(1), sb->obj);
    ret(c, 2, 0);
}
static void SB_Capture(KCpu* c) { sb_capture(g_dev, H<StateBlockH>(A(0))); ret(c, 1, 0); }
static void SB_Apply(KCpu* c) { sb_apply(g_dev, H<StateBlockH>(A(0))); ret(c, 1, 0); }
static void SB_Release(KCpu* c) {
    StateBlockH* sb = H<StateBlockH>(A(0));
    com_release(c);
    if (c->eax == 0 && sb) { delete sb->snap; sb->snap = nullptr; delete sb->mask; sb->mask = nullptr; }
}
static int samp_index(uint32_t s) { return s >= 257 ? 16 + (int)(s - 257) : (int)s; }
static void Dev_GetTexture(KCpu* c) {
    DEV;
    int s = samp_index(A(1));
    Tex* t = s < 20 ? d->tex[s] : nullptr;
    if (t) com_addref_obj(t->obj);
    wr32(A(2), t ? t->obj : 0);
    ret(c, 3, 0);
}
static void Dev_SetTexture(KCpu* c) {
    DEV;
    int s = samp_index(A(1));
    if (s < 20) d->tex[s] = H<Tex>(A(2));
    ret(c, 3, 0);
}
static void Dev_GetTextureStageState(KCpu* c) { DEV; wr32(A(3), A(1) < 8 && A(2) < 33 ? d->tss[A(1)][A(2)] : 0); ret(c, 4, 0); }
static void Dev_SetTextureStageState(KCpu* c) { DEV; if (A(1) < 8 && A(2) < 33) d->tss[A(1)][A(2)] = A(3); ret(c, 4, 0); }
static void Dev_GetSamplerState(KCpu* c) { DEV; int s = samp_index(A(1)); wr32(A(3), s < 20 && A(2) < 14 ? d->ss[s][A(2)] : 0); ret(c, 4, 0); }
static void Dev_SetSamplerState(KCpu* c) { DEV; int s = samp_index(A(1)); if (s < 20 && A(2) < 14) d->ss[s][A(2)] = A(3); ret(c, 4, 0); }
static void Dev_ValidateDevice(KCpu* c) { wr32(A(1), 1); ret(c, 2, 0); }
static void Dev_SetScissorRect(KCpu* c) { DEV; memcpy(d->scissor, KMEM + A(1), 16); ret(c, 2, 0); }
static void Dev_GetScissorRect(KCpu* c) { DEV; memcpy(KMEM + A(1), d->scissor, 16); ret(c, 2, 0); }

// Dynamic vertex buffers are refilled a little at a time between draws (lock with NOOVERWRITE,
// draw, repeat). Mirroring that with glBufferSubData into one large GL buffer the GPU is still
// reading makes mobile drivers stall or copy the whole buffer on every draw, so such draws instead
// copy just the vertices they use into the stream ring, as the *UP draws do.
static Buf* streamed_vb(Device* d) {
    if (d->freq[0] != 1) return nullptr;
    Stream& s0 = d->streams[0];
    if (!s0.buf || !(s0.buf->usage & 0x200) || !s0.stride) return nullptr;
    VDecl* decl = d->decl ? d->decl : (d->fvf ? fvf_to_decl(d, d->fvf) : nullptr);
    if (!decl) return nullptr;
    for (auto& e : decl->elems) if (e.type != 17 && e.stream != 0) return nullptr;
    return s0.buf;
}

static void quad_log(Device* d, const uint8_t* v, uint32_t nv, uint32_t stride);
// KILN_DRAWLOG=<frame>: one line per draw in that presented frame with the state that decides how it looks;
// KILN_DRAWSTOP=<n> leaves out every frame's draws after the n-th (true = skip this draw)
// KILN_NEGCHECK=<frame> (desktop testing): before each draw of that frame, read back every float target bound and log
// the first draw after which one holds negative colour: the draw that made it
static void neg_check(Device* d, const char* kind) {
    static const char* spec = getenv("KILN_NEGCHECK");
    if (spec && getenv("KILN_PSHACK")) {   // c223.x = 1 only in the checked frame, for frame-gated shader hacks
        float want = d->frame == atoi(spec) ? 1.f : 0.f;
        if (d->psc[223][0] != want) { d->psc[223][0] = want; d->psc_ser[223] = ++d->cser; d->ps_last = d->cser; }
    }
    if (!spec || d->frame != atoi(spec)) return;
    static int n = 0;
    static std::set<const void*> bad;
    static const void* prev_ps = nullptr; static const void* prev_vs = nullptr;
    static int prev_n = 0;
    static std::string prev_desc, prev_glsl;
    static float prev_pc[224][4];
    static Tex* prev_tex[16];
    static std::string prev_defs;
    ++n;
    static GLuint fbo = 0;
    if (!fbo) glGenFramebuffers(1, &fbo);
    GLint was = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
    static Surf* prev_rt[4] = {};
    for (int k = 0; k < 4; ++k) {
        Surf* c = prev_rt[k];   // what the previous draw wrote
        if (!c || bad.count(c)) continue;
        GLenum ri = c->tex ? c->tex->rt_internal : c->rt_internal;
        if (ri == GL_RGBA8 || ri == GL_RGB10_A2) continue;
        int lv = 0; GLenum tg = GL_TEXTURE_2D;
        GLuint t = surf_color_tex(c, &lv, &tg);
        if (!t) continue;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tg, t, lv);
        std::vector<float> px((size_t)c->w * c->h * 4);
        glReadPixels(0, 0, (GLint)c->w, (GLint)c->h, GL_RGBA, GL_FLOAT, px.data());
        size_t neg = 0; float mn = 0, cm[4] = {0, 0, 0, 0};
        for (size_t i = 0; i < px.size(); ++i) { cm[i & 3] = std::min(cm[i & 3], px[i]); if ((i & 3) != 3 && px[i] < -0.5f) { ++neg; mn = std::min(mn, px[i]); } }
        if (getenv("KILN_PSHACK") && neg) log("NEG: channel minimums %g %g %g %g", cm[0], cm[1], cm[2], cm[3]);
        if (neg) {
            bad.insert(c);
            {   // where: a PPM, negative pixels red, the rest grey by brightness
                char nm[96]; snprintf(nm, sizeof nm, "/tmp/awdump/negmask_%d.ppm", prev_n);
                if (FILE* f = fopen(nm, "wb")) {
                    fprintf(f, "P6 %u %u 255\n", c->w, c->h);
                    for (int y = (int)c->h - 1; y >= 0; --y)
                        for (uint32_t x = 0; x < c->w; ++x) {
                            const float* q = &px[((size_t)y * c->w + x) * 4];
                            bool n = q[0] < -0.5f || q[1] < -0.5f || q[2] < -0.5f;
                            float l = std::min(1.f, std::max(0.f, (q[0] + q[1] + q[2]) / 3.f));
                            unsigned char rgb[3] = {(unsigned char)(n ? 255 : l * 200), (unsigned char)(n ? 0 : l * 200), (unsigned char)(n ? 0 : l * 200)};
                            fwrite(rgb, 1, 3, f);
                        }
                    fclose(f);
                }
            }
            log("NEG: target %p (rt%d %ux%u) has %zu negative colour values (min %g) before draw %d; made by draw %d: %s", (void*)c->tex, k,
                c->w, c->h, neg, mn, n, prev_n, prev_desc.c_str());
            if (prev_ps) log("NEG: that draw's ps %p vs %p", prev_ps, prev_vs);
            for (int u = 0; u < 16; ++u) {   // and its float inputs: already negative going in?
                Tex* it = prev_tex[u];
                if (!it || it->rt_internal == GL_RGBA8 || it->kind != 0 || !it->gl) continue;
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, it->gl, 0);
                std::vector<float> q((size_t)it->w * it->h * 4);
                glReadPixels(0, 0, (GLint)it->w, (GLint)it->h, GL_RGBA, GL_FLOAT, q.data());
                size_t ng = 0, nan = 0; float lo = 0, hi = 0;
                for (size_t i = 0; i < q.size(); ++i) { if (q[i] != q[i]) { ++nan; continue; } if ((i & 3) != 3 && q[i] < -0.5f) ++ng; lo = std::min(lo, q[i]); hi = std::max(hi, q[i]); }
                log("NEG:   input s%d %p %ux%u: %zu negative, %zu NaN, range %g .. %g", u, (void*)it, it->w, it->h, ng, nan, lo, hi);
            }
            if (prev_glsl.size()) {
                char nm[96]; snprintf(nm, sizeof nm, "/tmp/awdump/neg_%d.glsl", prev_n);
                if (FILE* f = fopen(nm, "w")) { fputs(prev_glsl.c_str(), f); fprintf(f, "\n// constants\n"); for (int r = 0; r < 224; ++r) fprintf(f, "// pc[%d] %g %g %g %g\n", r, prev_pc[r][0], prev_pc[r][1], prev_pc[r][2], prev_pc[r][3]); fputs(prev_defs.c_str(), f); fclose(f); }
            }
        }
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
    char b[512];
    std::string tx;
    for (int k = 0; k < 8; ++k) if (Tex* t = d->tex[k]) { char q[96]; snprintf(q, sizeof q, " s%d=%p/%ux%u/f%u/L%u/u%X/m%u%u%u.%u.%u", k, (void*)t, t->w, t->h, t->fmt, t->levels, t->usage, d->ss[k][5], d->ss[k][6], d->ss[k][7], d->ss[k][8], d->ss[k][9]); tx += q; }
    { char q[64]; Surf* r = d->rt[0]; snprintf(q, sizeof q, " rt0 %ux%u lvl %d", r ? r->w : 0, r ? r->h : 0, r ? r->level : -1); tx += q; }
    snprintf(b, sizeof b, "%s rt %p %p %p %p ab %u %u>%u op %u cw %X%s", kind, d->rt[0] ? (void*)d->rt[0]->tex : nullptr,
             d->rt[1] ? (void*)d->rt[1]->tex : nullptr, d->rt[2] ? (void*)d->rt[2]->tex : nullptr, d->rt[3] ? (void*)d->rt[3]->tex : nullptr,
             d->rs[27], d->rs[19], d->rs[20], d->rs[171], d->rs[168], tx.c_str());
    for (int k = 0; k < 4; ++k) prev_rt[k] = d->rt[k];
    prev_glsl = d->ps ? d->ps->tr.glsl : std::string();
    for (int u = 0; u < 16; ++u) prev_tex[u] = d->tex[u];
    prev_defs.clear();
    if (d->vs) prev_defs += "\n/* VS:\n" + d->vs->tr.glsl + "\n*/\n";
    if (VDecl* dc = d->decl) { for (auto& e : dc->elems) { char q[96]; snprintf(q, sizeof q, "// decl s%u+%u type %u usage %u.%u\n", e.stream, e.offset, e.type, e.usage, e.index); prev_defs += q; } }
    if (d->ps) for (auto& df : d->ps->tr.deff) { char q[128]; snprintf(q, sizeof q, "// def c%d %g %g %g %g\n", df.reg, df.v[0], df.v[1], df.v[2], df.v[3]); prev_defs += q; }
    memcpy(prev_pc, d->psc, sizeof prev_pc);
    prev_desc = b; prev_n = n; prev_ps = d->ps ? (const void*)(uintptr_t)d->ps->obj : nullptr; prev_vs = d->vs ? (const void*)(uintptr_t)d->vs->obj : nullptr;
    if (getenv("KILN_NEGLIST")) log("draw %d: %s ps %p", n, b, prev_ps);
}

// KILN_LOG1X1=1 (desktop testing): log every 1x1 float target's value after it's drawn (auto-exposure tracking)
static void log_1x1(Device* d) {
    static const bool on = getenv("KILN_LOG1X1") != nullptr;
    if (!on) return;
    static Surf* prev = nullptr;
    static uint32_t prev_ps = 0;
    static GLuint fbo = 0;
    if (prev) {
        if (!fbo) glGenFramebuffers(1, &fbo);
        GLint was = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
        int lv = 0; GLenum tg = GL_TEXTURE_2D;
        GLuint t = surf_color_tex(prev, &lv, &tg);
        float v[4] = {};
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tg, t, lv);
        glReadPixels((GLint)prev->w / 2, (GLint)prev->h / 2, 1, 1, GL_RGBA, GL_FLOAT, v);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
        log("1x1 frame %d: %ux%u %p by ps %08X = %g %g %g %g", d->frame, prev->w, prev->h, (void*)prev->tex, prev_ps, v[0], v[1], v[2], v[3]);
        prev = nullptr;
    }
    Surf* r = d->rt[0];
    if (r && r->w <= 128 && r->h <= 128 && (r->tex ? r->tex->rt_internal : r->rt_internal) != GL_RGBA8) { prev = r; prev_ps = d->ps ? d->ps->obj : 0; }
}

static bool draw_log(Device* d, const char* kind, uint32_t type, uint32_t count) {
    log_1x1(d);
    neg_check(d, kind);
    static const char* spec = kiln_switch("KILN_DRAWLOG");
    static const char* stop = kiln_switch("KILN_DRAWSTOP");
    if (!spec && !stop) return false;
    static int n = 0, frame = -1;
    if (d->frame != frame) { frame = d->frame; n = 0; }
    ++n;
    if (stop && n > atoi(stop)) return true;   // every frame, so the screenshots show it
    if (!spec || g_dbg_frame + 1 != atoi(spec)) return false;
    std::string tx;
    for (int k = 0; k < 4; ++k)
        if (Tex* t = d->tex[k]) { char b[48]; snprintf(b, sizeof b, " t%d=%ux%u/f%u", k, t->w, t->h, t->fmt); tx += b; }
    Surf* rt = d->rt[0];
    log("draw %d %s prim %u n %u rt %ux%u%s vp %u,%u %ux%u vs %p ps %p fvf %X cw %X z %u/%u ab %u %u>%u at %u ref %u fog %u cull %u "
        "op0 %u(%X,%X) aop0 %u op1 %u%s",
        n, kind, type, count, rt ? rt->w : 0, rt ? rt->h : 0, rt && rt->is_backbuffer ? " bb" : "", d->viewport[0], d->viewport[1],
        d->viewport[2], d->viewport[3], (void*)d->vs, (void*)d->ps, d->decl ? 0xDEC1u : d->fvf, d->rs[168], d->rs[7], d->rs[14], d->rs[27], d->rs[19],
        d->rs[20], d->rs[15], d->rs[24], d->rs[28], d->rs[22], d->tss[0][1], d->tss[0][2], d->tss[0][3], d->tss[0][4], d->tss[1][1],
        tx.c_str());
    if (kiln_switch("KILN_DRAWSHADERS")) {   // and the shaders' GLSL (each once) and the first constants
        static std::set<const void*> shown;
        auto dump = [](const char* kind, const void* sh, const std::string& glsl) {   // whole, to a file (the log cuts lines)
            char name[64]; snprintf(name, sizeof name, "draw%s_%p.glsl", kind, sh);
            if (FILE* f = fopen(name, "w")) { fputs(glsl.c_str(), f); fclose(f); }
            log("draw %s %p: %s", kind, sh, name);
        };
        if (d->vs && shown.insert(d->vs).second) dump("vs", d->vs, d->vs->tr.glsl);
        if (d->ps && shown.insert(d->ps).second) dump("ps", d->ps, d->ps->tr.glsl);
        static const int nvsc = kiln_switch("KILN_DRAWSHADERS") ? std::max(12, atoi(kiln_switch("KILN_DRAWSHADERS"))) : 12;
        for (int r = 0; r < nvsc && r < 256; ++r)
            log("  vsc%d %g %g %g %g", r, d->vsc[r][0], d->vsc[r][1], d->vsc[r][2], d->vsc[r][3]);
        log("  vsi0 %d %d %d %d", d->vsi[0][0], d->vsi[0][1], d->vsi[0][2], d->vsi[0][3]);
        for (int r = 0; r < 4; ++r)
            log("  psc%d %g %g %g %g", r, d->psc[r][0], d->psc[r][1], d->psc[r][2], d->psc[r][3]);
        if (VDecl* dc = d->decl) {
            std::string el;
            for (auto& e : dc->elems) { char b[48]; snprintf(b, sizeof b, " s%u+%u t%u u%u.%u", e.stream, e.offset, e.type, e.usage, e.index); el += b; }
            log("  decl%s", el.c_str());
        }
        if (Buf* vb = d->streams[0].buf) {
            uint32_t st = d->streams[0].stride, at = vb->mem + d->streams[0].offset;
            for (int k = 0; k < 3 && st; ++k) {
                const float* f = (const float*)(KMEM + at + k * st);
                log("  v%d %g %g %g %g | %g %g %g %g", k, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
            }
        }
    }
    return false;
}
static void Dev_DrawPrimitive(KCpu* c) {
    DEV;
    g_draw_count++;
    DrawTimer dtimer;
    if (!kplat::draw_enabled()) { ret(c, 4, 0); return; }
    uint32_t type = A(1), start = A(2), count = A(3);
    uint32_t nv = prim_verts(type, count);
    if (draw_log(d, "DP", type, count)) { ret(c, 4, 0); return; }
    if (Buf* vb = count ? streamed_vb(d) : nullptr) {
        uint32_t stride = d->streams[0].stride;
        uint64_t src = (uint64_t)d->streams[0].offset + (uint64_t)start * stride;
        if (src + (uint64_t)nv * stride <= vb->size) quad_log(d, KMEM + vb->mem + src, nv, stride);
        static const int dp_dump = kiln_switch("KILN_DRAWSHADERS") && kiln_switch("KILN_DRAWLOG") ? atoi(kiln_switch("KILN_DRAWLOG")) : -1;
        if (dp_dump >= 0 && g_dbg_frame + 1 == dp_dump)
            for (uint32_t k = 0; k < 3 && k < nv; ++k) {
                const float* f = (const float*)(KMEM + vb->mem + src + k * stride);
                if (k == 0 && kiln_switch("KILN_PEEK")) {   // debug: guest words, KILN_PEEK=addr,addr,...
                    std::string pk; const char* q = kiln_switch("KILN_PEEK");
                    while (*q) { uint32_t ad = (uint32_t)strtoul(q, (char**)&q, 16); char t[40]; snprintf(t, sizeof t, " [%X]=%08X", ad, rd32(ad)); pk += t; if (*q == ',') ++q; else break; }
                    log("  peek%s", pk.c_str());
                }
                log("  DP start %u stride %u: v%u %g %g %g | %08X | %g %g", start, stride, k, f[0], f[1], f[2], *(const uint32_t*)&f[3], f[4], f[5]);
            }
        if (src + (uint64_t)nv * stride <= vb->size && setup_draw(d, 0, stride)) {
            uint32_t off = ring_put(g_vring, KMEM + vb->mem + src, nv * stride, stride);
            glDrawArrays(prim_mode(type), (GLint)(off / stride), (GLsizei)nv);
        }
    } else if (count && setup_draw(d, 0, 0))
        glDrawArrays(prim_mode(type), (GLint)start, (GLsizei)nv);
    ret(c, 4, 0);
}
static void Dev_SetStreamSourceFreq(KCpu* c) {   // (this, stream, setting)
    DEV;
    if (A(1) >= 16) { ret(c, 3, D3DERR_INVALIDCALL); return; }
    d->freq[A(1)] = A(2) ? A(2) : 1;
    ret(c, 3, 0);
}
static void Dev_GetStreamSourceFreq(KCpu* c) { DEV; if (A(1) < 16 && A(2)) wr32(A(2), d->freq[A(1)]); ret(c, 3, A(1) < 16 ? 0 : D3DERR_INVALIDCALL); }
static void Dev_DrawIndexedPrimitive(KCpu* c) {
    DEV;
    g_draw_count++;
    DrawTimer dtimer;
    if (!kplat::draw_enabled()) { ret(c, 7, 0); return; }
    uint32_t type = A(1), start_index = A(5), count = A(6);
    int32_t base = (int32_t)A(2);
    uint32_t minv = A(3), numv = A(4);
    if (draw_log(d, "DIP", type, count)) { ret(c, 7, 0); return; }
    Buf* vb = count && d->ib ? streamed_vb(d) : nullptr;
    bool drew = false;
    if (vb) {
        // scan the drawn indices for the true [imin, imax] range instead of trusting the game's minv/numv hint
        uint32_t stride = d->streams[0].stride;
        uint32_t ni = prim_verts(type, count);
        bool i32 = d->ib->fmt == F_INDEX32;
        uint64_t ib_end = (uint64_t)start_index * (i32 ? 4 : 2) + (uint64_t)ni * (i32 ? 4 : 2);
        if (ni > 0 && ib_end <= d->ib->size && (uint64_t)ni * 4 <= g_iring.seg) {
            uint32_t ia = d->ib->mem + start_index * (i32 ? 4 : 2);
            uint32_t imin = 0xFFFFFFFFu, imax = 0;
            if (i32) {
                for (uint32_t k = 0; k < ni; ++k) { uint32_t v = rd32(ia + 4 * k); if (v < imin) imin = v; if (v > imax) imax = v; }
            } else {
                for (uint32_t k = 0; k < ni; ++k) { uint32_t v = rd16(ia + 2 * k); if (v < imin) imin = v; if (v > imax) imax = v; }
            }
            uint64_t span = (uint64_t)imax - imin + 1;
            int64_t src = (int64_t)d->streams[0].offset + ((int64_t)base + imin) * stride;
            if (src >= 0 && (uint64_t)src + span * stride <= vb->size && span * stride <= g_vring.seg && setup_draw(d, 0, stride)) {
                uint32_t off = ring_put(g_vring, KMEM + vb->mem + src, (uint32_t)(span * stride), stride);
                int64_t first = (int64_t)(off / stride) - imin;
                static std::vector<uint32_t> ix;
                ix.resize(ni);
                if (i32) for (uint32_t k = 0; k < ni; ++k) ix[k] = (uint32_t)(rd32(ia + 4 * k) + first);
                else for (uint32_t k = 0; k < ni; ++k) ix[k] = (uint32_t)(rd16(ia + 2 * k) + first);
                uint32_t ioff = ring_put(g_iring, ix.data(), ni * 4, 4);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring.buf);
                glDrawElements(prim_mode(type), (GLsizei)ni, GL_UNSIGNED_INT, (const void*)(uintptr_t)ioff);
                drew = true;
            }
        }
    }
    if (!drew && count && d->ib && setup_draw(d, base, 0)) {
        upload_dirty(d->ib, GL_ELEMENT_ARRAY_BUFFER);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, d->ib->gl);  // VAO state; the *UP path points it at its ring
        bool i32 = d->ib->fmt == F_INDEX32;
        uint32_t inst = (d->freq[0] & 0x40000000u) ? (d->freq[0] & 0x3FFFFFFFu) : 1;   // hardware instancing
        if (inst > 1)
            glDrawElementsInstanced(prim_mode(type), (GLsizei)prim_verts(type, count), i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                    (const void*)(uintptr_t)(start_index * (i32 ? 4 : 2)), (GLsizei)inst);
        else
            glDrawElements(prim_mode(type), (GLsizei)prim_verts(type, count), i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                           (const void*)(uintptr_t)(start_index * (i32 ? 4 : 2)));
    }
    ret(c, 7, 0);
}
// KILN_QUADLOG=<frame,frame>: list the screen rectangles of pre-transformed (2D) draws at those frames
// Menu touch: while the game is in a menu, the flat quads drawn this frame (in 0..1 of the viewport)
struct MenuQuad { float x0, y0, x1, y1; const void* tex; uint32_t col; };
static std::vector<MenuQuad> g_mq_build, g_mq_last;
static std::mutex g_mq_mu;
static bool g_mq_on = false;  // set per frame: game is in a menu
// A pointer the game draws itself (Unreal games hide the Windows one): the frame's last draw is one small picture,
// its whole texture, a few frames running. Touch controls take that as "a menu is up".
static uint32_t g_soft_cursor_at = ~0u;   // g_draw_count when a pointer-like picture was drawn
static int g_soft_cursor_frames = 0;
static std::atomic<bool> g_soft_cursor{false};
extern "C" int kiln_soft_cursor() { return g_soft_cursor.load() ? 1 : 0; }
static void menu_quads_frame_end() {
    if (g_soft_cursor_at == g_draw_count) ++g_soft_cursor_frames; else g_soft_cursor_frames = 0;
    g_soft_cursor_at = ~0u;
    bool on = g_soft_cursor_frames >= 3;
    if (on != g_soft_cursor.load() && kiln_switch("KILN_CURSORLOG")) krt::log("cursor: game-drawn pointer %s, frame %u", on ? "on" : "off", g_presents.load());
    g_soft_cursor = on;
    {
        std::lock_guard<std::mutex> lk(g_mq_mu);
        g_mq_last.swap(g_mq_build);
    }
    g_mq_build.clear();
    g_mq_on = kiln_in_menu() == 1;
}
std::vector<MenuQuad> menu_quads_snapshot() {
    std::lock_guard<std::mutex> lk(g_mq_mu);
    return g_mq_last;
}

static void quad_log(Device* d, const uint8_t* v, uint32_t nv, uint32_t stride) {
    static const char* spec = kiln_switch("KILN_QUADLOG");
    if (!nv || !stride) return;
    bool logit = spec && (std::string(",") + spec + ",").find("," + std::to_string(g_dbg_frame) + ",") != std::string::npos;
    bool record = g_mq_on && nv == 4;
    Tex* ct = d->tex[0];
    bool cursorish = (nv == 4 || nv == 6) && ct && ct->levels == 1 && ct->w <= 64 && ct->h <= 64;
    if (!logit && !record && !cursorish) return;
    VDecl* decl = d->decl ? d->decl : (d->fvf ? fvf_to_decl(d, d->fvf) : nullptr);
    if (!decl) return;
    int pos = -1, col = -1;
    for (auto& e : decl->elems) { if (e.usage == 9) pos = e.offset; if (e.usage == 10 && e.index == 0) col = e.offset; }
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    bool xyz = pos < 0;
    float m[16];
    if (xyz) {
        for (auto& e : decl->elems) if (e.usage == 0 && e.index == 0) pos = e.offset;
        if (pos < 0) return;
        if (logit && d->vs && kiln_switch("KILN_QUADRAW")) {
            float a[3], b[3];
            memcpy(a, v + pos, 12); memcpy(b, v + 2 * stride + pos, 12);
            krt::log("quadraw v0 %g %g %g v2 %g %g %g | c0 %g %g %g %g c1 %g %g %g %g c2 %g %g %g %g c3 %g %g %g %g c4 %g %g %g %g c5 %g %g %g %g",
                     a[0], a[1], a[2], b[0], b[1], b[2], d->vsc[0][0], d->vsc[0][1], d->vsc[0][2], d->vsc[0][3], d->vsc[1][0], d->vsc[1][1],
                     d->vsc[1][2], d->vsc[1][3], d->vsc[2][0], d->vsc[2][1], d->vsc[2][2], d->vsc[2][3], d->vsc[3][0], d->vsc[3][1], d->vsc[3][2],
                     d->vsc[3][3], d->vsc[4][0], d->vsc[4][1], d->vsc[4][2], d->vsc[4][3], d->vsc[5][0], d->vsc[5][1], d->vsc[5][2], d->vsc[5][3]);
            static bool dumped = false;
            if (!dumped) { dumped = true; krt::log("quad vs: %s", d->vs->tr.glsl.c_str()); }
        }
        if (d->vs) {
            // the game's 2D shader: r0 = v0.x*c[N] + v0.y*c[N+1] + v0.z*c[N+2]; oPos = r0 + c[N+3]
            size_t at = d->vs->tr.glsl.find("v0.xxxx*c[");
            if (at == std::string::npos) return;
            int base = atoi(d->vs->tr.glsl.c_str() + at + 10);
            if (base < 0 || base > 252) return;
            for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) m[r * 4 + k] = d->vsc[base + r][k];
        } else {
            float wv[16];
            mat_mul(d->transforms[256], d->transforms[2], wv);
            mat_mul(wv, d->transforms[3], m);
        }
    }
    for (uint32_t i = 0; i < nv; ++i) {
        float x, y;
        memcpy(&x, v + i * stride + pos, 4); memcpy(&y, v + i * stride + pos + 4, 4);
        if (xyz) {
            float z; memcpy(&z, v + i * stride + pos + 8, 4);
            float cx = x * m[0] + y * m[4] + z * m[8] + m[12], cy = x * m[1] + y * m[5] + z * m[9] + m[13];
            float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
            if (cw == 0) cw = 1;
            x = d->viewport[0] + (cx / cw * 0.5f + 0.5f) * d->viewport[2];
            y = d->viewport[1] + (0.5f - cy / cw * 0.5f) * d->viewport[3];
        }
        x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
    uint32_t cv = 0;
    if (col >= 0) memcpy(&cv, v + col, 4);
    if (cursorish) {
        // the whole texture, at about its own size
        int tc = -1;
        for (auto& e : decl->elems) if (e.usage == 5 && e.index == 0 && e.type == 1) tc = e.offset;
        float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
        for (uint32_t i = 0; tc >= 0 && i < nv; ++i) {
            float uv[2]; memcpy(uv, v + i * stride + tc, 8);
            u0 = std::min(u0, uv[0]); v0 = std::min(v0, uv[1]); u1 = std::max(u1, uv[0]); v1 = std::max(v1, uv[1]);
        }
        float w = x1 - x0, h = y1 - y0;
        if (tc >= 0 && u0 > -0.02f && v0 > -0.02f && u0 < 0.02f && v0 < 0.02f && u1 > 0.98f && v1 > 0.98f && u1 < 1.02f && v1 < 1.02f &&
            w >= ct->w * 0.5f && h >= ct->h * 0.5f && w <= ct->w * 4.0f && h <= ct->h * 4.0f)
            g_soft_cursor_at = g_draw_count;
    }
    if (logit) {
        // texture coordinates (set 0) range, and the texture's size, levels and format
        int tc = -1;
        for (auto& e : decl->elems) if (e.usage == 5 && e.index == 0 && e.type == 1) tc = e.offset;
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
        if (tc >= 0) {
            u0 = v0 = 1e9f; u1 = v1 = -1e9f;
            for (uint32_t i = 0; i < nv; ++i) {
                float uv[2]; memcpy(uv, v + i * stride + tc, 8);
                u0 = std::min(u0, uv[0]); v0 = std::min(v0, uv[1]); u1 = std::max(u1, uv[0]); v1 = std::max(v1, uv[1]);
            }
        }
        Tex* t = d->tex[0];
        krt::log("quad f%d %.0f,%.0f-%.0f,%.0f nv %u tex %p col %08X uv %.3f,%.3f-%.3f,%.3f tex %ux%u lv %u f %u", g_dbg_frame, x0, y0, x1, y1, nv,
                 (void*)t, cv, u0, v0, u1, v1, t ? t->w : 0, t ? t->h : 0, t ? t->levels : 0, t ? t->fmt : 0);
    }
    if (record) {
        float vw = (float)std::max(1u, d->viewport[2]), vh = (float)std::max(1u, d->viewport[3]);
        MenuQuad q{(x0 - d->viewport[0]) / vw, (y0 - d->viewport[1]) / vh, (x1 - d->viewport[0]) / vw, (y1 - d->viewport[1]) / vh, d->tex[0], cv};
        if (q.x1 - q.x0 < 0.9f && q.y1 - q.y0 < 0.9f && q.x1 > q.x0 && q.y1 > q.y0 && g_mq_build.size() < 512) g_mq_build.push_back(q);
    }
}

static void Dev_DrawPrimitiveUP(KCpu* c) {
    DEV;
    g_draw_count++;
    DrawTimer dtimer;
    if (!kplat::draw_enabled()) { d->streams[0].buf = nullptr; ret(c, 5, 0); return; }
    uint32_t type = A(1), count = A(2), data = A(3), stride = A(4);
    uint32_t nv = prim_verts(type, count);
    if (draw_log(d, "DPUP", type, count)) { d->streams[0].buf = nullptr; ret(c, 5, 0); return; }
    quad_log(d, KMEM + data, nv, stride);
    if (count && stride && setup_draw(d, 0, stride)) {
        uint32_t off = ring_put(g_vring, KMEM + data, nv * stride, stride);
        glDrawArrays(prim_mode(type), (GLint)(off / stride), (GLsizei)nv);
    }
    d->streams[0].buf = nullptr;
    ret(c, 5, 0);
}
static void Dev_DrawIndexedPrimitiveUP(KCpu* c) {
    DEV;
    g_draw_count++;
    DrawTimer dtimer;
    if (!kplat::draw_enabled()) { d->streams[0].buf = nullptr; d->ib = nullptr; ret(c, 9, 0); return; }
    uint32_t type = A(1), minv = A(2), numv = A(3), count = A(4), idx = A(5), ifmt = A(6), data = A(7), stride = A(8);
    uint32_t ni = prim_verts(type, count);
    if (draw_log(d, "DIPUP", type, count)) { d->streams[0].buf = nullptr; d->ib = nullptr; ret(c, 9, 0); return; }
    bool i32 = ifmt == F_INDEX32;
    if (count && stride && setup_draw(d, 0, stride)) {
        uint32_t off = ring_put(g_vring, KMEM + data, (minv + numv) * stride, stride);
        // the vertices land at ring offset `first`; rebase the indices instead of re-pointing attributes
        uint32_t first = off / stride;
        static std::vector<uint32_t> ix;
        ix.resize(ni);
        if (i32) for (uint32_t k = 0; k < ni; ++k) ix[k] = rd32(idx + 4 * k) + first;
        else for (uint32_t k = 0; k < ni; ++k) ix[k] = (uint32_t)rd16(idx + 2 * k) + first;
        uint32_t ioff = ring_put(g_iring, ix.data(), ni * 4, 4);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring.buf);
        glDrawElements(prim_mode(type), (GLsizei)ni, GL_UNSIGNED_INT, (const void*)(uintptr_t)ioff);
    }
    d->streams[0].buf = nullptr;
    d->ib = nullptr;
    ret(c, 9, 0);
}
static void Dev_CreateVertexDeclaration(KCpu* c) {
    VDecl* v = new VDecl();
    uint32_t p = A(1);
    for (int k = 0; k < 64; ++k, p += 8) {
        VElem e;
        e.stream = rd16(p); e.offset = rd16(p + 2); e.type = rd8(p + 4); e.method = rd8(p + 5); e.usage = rd8(p + 6); e.index = rd8(p + 7);
        if (e.stream == 0xFF) break;
        v->elems.push_back(e);
    }
    v->obj = com_new(c_decl, v);
    wr32(A(2), v->obj);
    ret(c, 3, 0);
}
static void Dev_SetVertexDeclaration(KCpu* c) { DEV; d->decl = H<VDecl>(A(1)); ret(c, 2, 0); }
static void Dev_GetVertexDeclaration(KCpu* c) { DEV; wr32(A(1), d->decl ? d->decl->obj : 0); ret(c, 2, 0); }
static void Dev_SetFVF(KCpu* c) { DEV; d->fvf = A(1); d->decl = nullptr; ret(c, 2, 0); }
static void Dev_GetFVF(KCpu* c) { DEV; wr32(A(1), d->fvf); ret(c, 2, 0); }
static uint32_t make_shader(uint32_t func, bool pixel) {
    Shader* s = new Shader();
    s->tr = translate_d3d9_shader((const uint32_t*)(KMEM + func), 65536);
    if (!s->tr.ok) log("shader translation failed: %s", s->tr.error.c_str());
    s->obj = com_new(pixel ? c_ps : c_vs, s);
    return s->obj;
}
static void Dev_CreateVertexShader(KCpu* c) { wr32(A(2), make_shader(A(1), false)); ret(c, 3, 0); }
static void Dev_SetVertexShader(KCpu* c) { DEV; d->vs = H<Shader>(A(1)); ret(c, 2, 0); }
static void Dev_GetVertexShader(KCpu* c) { DEV; wr32(A(1), d->vs ? d->vs->obj : 0); ret(c, 2, 0); }
static void Dev_SetVertexShaderConstantF(KCpu* c) {
    DEV;
    uint32_t r = A(1), n = A(3);
    if (r + n <= 256) {
        memcpy(d->vsc[r], KMEM + A(2), 16 * n);
        ++d->cser;
        for (uint32_t k = 0; k < n; ++k) d->vsc_ser[r + k] = d->cser;
        d->vs_last = d->cser;
    }
    g_const_count++;
    if (dbg_log_now()) {
        const float* f = (const float*)(KMEM + A(2));
        krt::log("VSC c%u n%u from %08X src %08X: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", r, n, rd32(c->esp), A(2), f[0], f[1], f[2],
                 f[3], n > 1 ? f[4] : 0, n > 1 ? f[5] : 0, n > 1 ? f[6] : 0, n > 1 ? f[7] : 0, n > 2 ? f[8] : 0, n > 2 ? f[9] : 0,
                 n > 2 ? f[10] : 0, n > 2 ? f[11] : 0, n > 3 ? f[12] : 0, n > 3 ? f[13] : 0, n > 3 ? f[14] : 0, n > 3 ? f[15] : 0);
    }
    ret(c, 4, 0);
}
static void Dev_GetVertexShaderConstantF(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); if (r + n <= 256) memcpy(KMEM + A(2), d->vsc[r], 16 * n); ret(c, 4, 0); }
static void Dev_SetVertexShaderConstantI(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); if (r + n <= 16) memcpy(d->vsi[r], KMEM + A(2), 16 * n); ret(c, 4, 0); }
static void Dev_SetVertexShaderConstantB(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); for (uint32_t k = 0; k < n && r + k < 16; ++k) d->vsb[r + k] = rd32(A(2) + 4 * k) ? 1 : 0; ret(c, 4, 0); }
static void Dev_SetStreamSource(KCpu* c) {
    DEV;
    uint32_t s = A(1);
    if (s < 16) { d->streams[s].buf = H<Buf>(A(2)); d->streams[s].offset = A(3); d->streams[s].stride = A(4); }
    ret(c, 5, 0);
}
static void Dev_GetStreamSource(KCpu* c) {
    DEV;
    uint32_t s = A(1);
    Stream& st = d->streams[s & 15];
    wr32(A(2), st.buf ? st.buf->obj : 0);
    if (A(3)) wr32(A(3), st.offset);
    if (A(4)) wr32(A(4), st.stride);
    ret(c, 5, 0);
}
static void Dev_SetIndices(KCpu* c) { DEV; d->ib = H<Buf>(A(1)); ret(c, 2, 0); }
static void Dev_GetIndices(KCpu* c) { DEV; wr32(A(1), d->ib ? d->ib->obj : 0); ret(c, 2, 0); }
static void Dev_CreatePixelShader(KCpu* c) { wr32(A(2), make_shader(A(1), true)); ret(c, 3, 0); }
static void Dev_SetPixelShader(KCpu* c) { DEV; d->ps = H<Shader>(A(1)); ret(c, 2, 0); }
static void Dev_GetPixelShader(KCpu* c) { DEV; wr32(A(1), d->ps ? d->ps->obj : 0); ret(c, 2, 0); }
static void Dev_SetPixelShaderConstantF(KCpu* c) {
    DEV;
    uint32_t r = A(1), n = A(3);
    if (r + n <= 224) {
        memcpy(d->psc[r], KMEM + A(2), 16 * n);
        ++d->cser;
        for (uint32_t k = 0; k < n; ++k) d->psc_ser[r + k] = d->cser;
        d->ps_last = d->cser;
    }
    ret(c, 4, 0);
}
static void Dev_GetPixelShaderConstantF(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); if (r + n <= 224) memcpy(KMEM + A(2), d->psc[r], 16 * n); ret(c, 4, 0); }
static void Dev_SetPixelShaderConstantI(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); if (r + n <= 16) memcpy(d->psi[r], KMEM + A(2), 16 * n); ret(c, 4, 0); }
static void Dev_SetPixelShaderConstantB(KCpu* c) { DEV; uint32_t r = A(1), n = A(3); for (uint32_t k = 0; k < n && r + k < 16; ++k) d->psb[r + k] = rd32(A(2) + 4 * k) ? 1 : 0; ret(c, 4, 0); }
static void Dev_StretchRect(KCpu* c) {
    DEV;
    Surf* src = H<Surf>(A(1));
    Surf* dst = H<Surf>(A(3));
    if (src && dst) {
        int sl, dl;
        GLenum st, dt;
        GLuint stx = surf_color_tex(src, &sl, &st), dtx = surf_color_tex(dst, &dl, &dt);
        if (stx && dtx) {
            gl_touched();
            GLuint fb[2];
            glGenFramebuffers(2, fb);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[0]);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, st, stx, sl);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dt, dtx, dl);
            int32_t sr[4] = {0, 0, (int32_t)src->w, (int32_t)src->h}, dr[4] = {0, 0, (int32_t)dst->w, (int32_t)dst->h};
            if (A(2)) memcpy(sr, KMEM + A(2), 16);
            if (A(4)) memcpy(dr, KMEM + A(4), 16);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(sr[0], sr[1], sr[2], sr[3], dr[0], dr[1], dr[2], dr[3], GL_COLOR_BUFFER_BIT, A(5) == 1 ? GL_NEAREST : GL_LINEAR);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(2, fb);
        }
    }
    (void)d;
    ret(c, 6, 0);
}
static void Dev_ColorFill(KCpu* c) {
    DEV;
    Surf* s = H<Surf>(A(1));
    Surf* saved = d->rt[0];
    uint32_t vp[6];
    memcpy(vp, d->viewport, 24);
    d->rt[0] = s;
    d->viewport[0] = d->viewport[1] = 0; d->viewport[2] = s ? s->w : 1; d->viewport[3] = s ? s->h : 1;
    gl_touched();
    bind_fbo(d);
    uint32_t color = A(3);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, (color >> 24) / 255.f);
    glClear(GL_COLOR_BUFFER_BIT);
    d->rt[0] = saved;
    memcpy(d->viewport, vp, 24);
    ret(c, 4, 0);
}
static void Dev_UpdateTexture(KCpu* c) {
    DEV;
    Tex* s = H<Tex>(A(1));
    Tex* t = H<Tex>(A(2));
    if (s && t) {
        int faces = s->kind == 1 ? 6 : 1;
        // levels pair up by size, as Direct3D does when the two have different level counts (a game streaming in a
        // texture's small levels first updates from a source with fewer, smaller levels)
        uint32_t off_s = 0, off_t = 0;
        while (off_s < s->levels && s->lw(off_s) > t->lw(0)) ++off_s;
        while (off_t < t->levels && t->lw(off_t) > s->lw(0)) ++off_t;
        static const bool ulog = kiln_switch("KILN_UPDLOG") != nullptr;
        if (ulog) log("UpdateTexture %ux%u/%u levels -> %ux%u/%u levels (from %u, to %u) fmt %X", s->w, s->h, s->levels, t->w, t->h, t->levels, off_s, off_t, s->fmt);
        for (int f = 0; f < faces; ++f)
            for (uint32_t l = 0; l + off_s < s->levels && l + off_t < t->levels; ++l) {
                uint32_t si = f * s->levels + l + off_s, ti = f * t->levels + l + off_t;
                if (!s->mem[si]) continue;
                uint32_t sl = l + off_s;
                uint32_t bytes = level_bytes(s->fmt, s->lw(sl), s->kind == 1 ? s->lw(sl) : s->lh(sl)) * (s->kind == 2 ? std::max(1u, s->d >> sl) : 1);
                if (!t->mem[ti]) t->mem[ti] = galloc(bytes);
                memcpy(KMEM + t->mem[ti], KMEM + s->mem[si], bytes);
                tex_upload(t, f, (int)(l + off_t));
            }
    }
    (void)d;
    ret(c, 3, 0);
}
static void Dev_GetRenderTargetData(KCpu* c) { static int n = 0; if (n++ < 5) log("STUB GetRenderTargetData"); ret(c, 3, 0); }
// Copies a system-memory surface (or a rectangle of it) into a GPU one. Alan Wake's American Nightmare fills its sky /
// ambient colour table (an 8x1 32-bit float texture) this way every frame; it was a no-op, so that table stayed empty.
static void Dev_UpdateSurface(KCpu* c) {
    Surf* s = H<Surf>(A(1));
    Surf* t = H<Surf>(A(3));
    if (s && t && s->fmt == t->fmt && !is_dxt(s->fmt)) {
        uint32_t sx = 0, sy = 0, w = s->w, h = s->h, dx = 0, dy = 0;
        if (A(2)) { sx = rd32(A(2)); sy = rd32(A(2) + 4); w = rd32(A(2) + 8) - sx; h = rd32(A(2) + 12) - sy; }
        if (A(4)) { dx = rd32(A(4)); dy = rd32(A(4) + 4); }
        uint32_t mem = 0;
        if (s->tex) { uint32_t idx = s->face * s->tex->levels + s->level; if (idx < s->tex->mem.size()) mem = s->tex->mem[idx]; }
        else mem = s->lockmem;
        w = std::min(w, t->w > dx ? t->w - dx : 0); h = std::min(h, t->h > dy ? t->h - dy : 0);
        int lv = 0; GLenum tg = GL_TEXTURE_2D;
        GLuint gt = surf_color_tex(t, &lv, &tg);
        if (mem && gt && w && h) {
            gl_touched();
            uint32_t pitch = pitch_of(s->fmt, s->w), bp = bpp(s->fmt);
            const uint8_t* src = KMEM + mem + (size_t)sy * pitch + (size_t)sx * bp;
            GLenum in = t->tex ? t->tex->rt_internal : t->rt_internal;
            glBindTexture(tg == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP, gt);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (is_float_fmt(s->fmt) && in != GL_RGBA8 && in != GL_RGB10_A2) {
                int comps = (s->fmt == F_A16B16G16R16F || s->fmt == F_A32B32G32R32F) ? 4 : (s->fmt == F_G16R16F || s->fmt == F_G32R32F) ? 2 : 1;
                bool half_src = s->fmt == F_A16B16G16R16F || s->fmt == F_R16F || s->fmt == F_G16R16F;
                bool half_dst = in == GL_RGBA16F || in == GL_R16F || in == GL_RG16F;
                std::vector<uint8_t> out((size_t)w * h * comps * (half_dst ? 2 : 4));
                for (uint32_t y = 0; y < h; ++y) {
                    const uint8_t* r = src + (size_t)y * pitch;
                    uint8_t* o = &out[(size_t)y * w * comps * (half_dst ? 2 : 4)];
                    if (half_src == half_dst) memcpy(o, r, (size_t)w * comps * (half_src ? 2 : 4));
                    else for (uint32_t i = 0; i < w * comps; ++i) { float v; memcpy(&v, r + 4 * i, 4); uint16_t hv = f32_to_f16(v); memcpy(o + 2 * i, &hv, 2); }
                }
                glTexSubImage2D(tg, lv, (GLint)dx, (GLint)dy, (GLsizei)w, (GLsizei)h, comps == 4 ? GL_RGBA : comps == 2 ? GL_RG : GL_RED,
                                half_dst ? GL_HALF_FLOAT : GL_FLOAT, out.data());
            } else if (!is_float_fmt(s->fmt)) {
                std::vector<uint8_t> rgba;
                to_rgba(s->fmt, src, w, h, pitch, rgba);
                glTexSubImage2D(tg, lv, (GLint)dx, (GLint)dy, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            }
        }
    }
    ret(c, 5, 0);
}
static void Dev_CreateQuery(KCpu* c) {
    if (A(2)) wr32(A(2), com_new(c_query, nullptr));
    ret(c, 3, 0);
}
static void Dev_GetSwapChain(KCpu* c) { DEV; wr32(A(2), com_new(c_swap, d)); ret(c, 3, 0); }

// ------------------------------------------------------------------ resources
static void Res_GetDevice(KCpu* c) { if (g_dev) { com_addref_obj(g_dev->obj); wr32(A(1), g_dev->obj); } ret(c, 2, 0); }

static void Tex_GetLevelCount(KCpu* c) { ret(c, 1, H<Tex>(A(0))->levels); }
static void Tex_GetType(KCpu* c) { Tex* t = H<Tex>(A(0)); ret(c, 1, t->kind == 1 ? 5 : t->kind == 2 ? 4 : 3); }
static void write_desc(uint32_t p, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool, uint32_t w, uint32_t h) {
    wr32(p, fmt); wr32(p + 4, type); wr32(p + 8, usage); wr32(p + 12, pool); wr32(p + 16, 0); wr32(p + 20, 0); wr32(p + 24, w); wr32(p + 28, h);
}
static void Tex_GetLevelDesc(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    uint32_t l = A(1);
    write_desc(A(2), t->fmt, 3, t->usage, t->pool, t->lw(l), t->kind == 1 ? t->lw(l) : t->lh(l));
    if (t->kind == 2) { wr32(A(2) + 24, t->lw(l)); wr32(A(2) + 28, t->lh(l)); wr32(A(2) + 32, std::max(1u, t->d >> l)); }
    ret(c, 3, 0);
}
static void Tex_GetSurfaceLevel(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    Surf* s = tex_surface(g_dev, t, 0, (int)A(1));
    com_addref_obj(s->obj);
    wr32(A(2), s->obj);
    ret(c, 3, 0);
}
static void tex_lock(Tex* t, int face, uint32_t level, uint32_t out) {
    uint32_t idx = face * t->levels + level;
    uint32_t w = t->lw(level), h = t->kind == 1 ? t->lw(level) : t->lh(level);
    uint32_t bytes = level_bytes(t->fmt, w, h) * (t->kind == 2 ? std::max(1u, t->d >> level) : 1);
    if (!t->mem[idx]) t->mem[idx] = galloc(bytes, true);
    wr32(out, pitch_of(t->fmt, w));
    if (t->kind == 2) { wr32(out + 4, level_bytes(t->fmt, w, h)); wr32(out + 8, t->mem[idx]); }
    else wr32(out + 4, t->mem[idx]);
}
static void Tex_LockRect(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    uint32_t level = A(1), out = A(2), rect = A(3);
    tex_lock(t, 0, level, out);
    if (rect) {
        uint32_t x = rd32(rect), y = rd32(rect + 4);
        uint32_t pitch = rd32(out);
        uint32_t off = is_dxt(t->fmt) ? (y / 4) * pitch + (x / 4) * (t->fmt == F_DXT1 ? 8 : 16) : y * pitch + x * bpp(t->fmt);
        wr32(out + 4, rd32(out + 4) + off);
    }
    ret(c, 5, 0);
}
static void Tex_UnlockRect(KCpu* c) { Tex* t = H<Tex>(A(0)); tex_upload(t, 0, (int)A(1)); ret(c, 2, 0); }
static void Tex_GenerateMipSubLevels(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    tex_alloc(t);
    gl_touched();
    glBindTexture(t->target, t->gl);
    if (!t->cfmt) glGenerateMipmap(t->target);   // (compressed textures can't make their own levels)
    ret(c, 1, 0);
}
static void Cube_GetCubeMapSurface(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    Surf* s = tex_surface(g_dev, t, (int)A(1), (int)A(2));
    com_addref_obj(s->obj);
    wr32(A(3), s->obj);
    ret(c, 4, 0);
}
static void Cube_LockRect(KCpu* c) { Tex* t = H<Tex>(A(0)); tex_lock(t, (int)A(1), A(2), A(3)); ret(c, 6, 0); }
static void Cube_UnlockRect(KCpu* c) { Tex* t = H<Tex>(A(0)); tex_upload(t, (int)A(1), (int)A(2)); ret(c, 3, 0); }
static void Vol_LockBox(KCpu* c) { Tex* t = H<Tex>(A(0)); tex_lock(t, 0, A(1), A(2)); ret(c, 5, 0); }
static void Vol_UnlockBox(KCpu* c) { Tex* t = H<Tex>(A(0)); tex_upload(t, 0, (int)A(1)); ret(c, 2, 0); }
// IDirect3DVolume9: one level of a volume texture (Gamebryo fills volume textures level by level through these)
struct VolLevel { Tex* t; uint32_t level; uint32_t obj; };
static std::map<std::pair<Tex*, uint32_t>, VolLevel*> g_vol_levels;
static void VolTex_GetVolumeLevel(KCpu* c) {
    Tex* t = H<Tex>(A(0));
    uint32_t level = A(1);
    if (!t || level >= t->levels) { if (A(2)) wr32(A(2), 0); ret(c, 3, D3DERR_INVALIDCALL); return; }
    VolLevel*& v = g_vol_levels[{t, level}];
    if (!v) { v = new VolLevel{t, level, 0}; v->obj = com_new(c_volume, v); }
    com_addref_obj(v->obj);
    wr32(A(2), v->obj);
    ret(c, 3, 0);
}
static void Volume_GetContainer(KCpu* c) {
    VolLevel* v = H<VolLevel>(A(0));
    com_addref_obj(v->t->obj);
    wr32(A(2), v->t->obj);
    ret(c, 3, 0);
}
static void Volume_GetDesc(KCpu* c) {   // D3DVOLUME_DESC
    VolLevel* v = H<VolLevel>(A(0));
    uint32_t p = A(1);
    wr32(p, v->t->fmt); wr32(p + 4, 3); wr32(p + 8, v->t->usage); wr32(p + 12, v->t->pool);   // D3DRTYPE_VOLUME
    wr32(p + 16, v->t->lw((int)v->level)); wr32(p + 20, v->t->lh((int)v->level)); wr32(p + 24, std::max(1u, v->t->d >> v->level));
    ret(c, 2, 0);
}
static void Volume_LockBox(KCpu* c) { VolLevel* v = H<VolLevel>(A(0)); tex_lock(v->t, 0, v->level, A(1)); ret(c, 4, 0); }
static void Volume_UnlockBox(KCpu* c) { VolLevel* v = H<VolLevel>(A(0)); tex_upload(v->t, 0, (int)v->level); ret(c, 1, 0); }

static void Surf_GetDesc(KCpu* c) {
    Surf* s = H<Surf>(A(0));
    write_desc(A(1), s->fmt, 1, s->usage, s->pool, s->w, s->h);
    ret(c, 2, 0);
}
static void Surf_GetContainer(KCpu* c) {
    Surf* s = H<Surf>(A(0));
    if (s->tex) { com_addref_obj(s->tex->obj); wr32(A(2), s->tex->obj); ret(c, 3, 0); }
    else { wr32(A(2), 0); ret(c, 3, 0x80004002u); }
}
// Render targets (the back buffer included) are GL textures; locking one reads it back into guest memory and
// unlocking writes it back. Games draw movies this way (SWAT 4's Bink player locks the back buffer). Rows are
// stored top-down in both, so no flip. 32-bit formats only.
static bool surf_rt_lockable(const Surf* s) { return s->gl_tex && (s->fmt == F_A8R8G8B8 || s->fmt == F_X8R8G8B8); }
static void surf_rt_readback(Surf* s) {
    gl_touched();
    GLuint fb;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->gl_tex, 0);
    uint8_t* p = KMEM + s->lockmem;
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, (GLsizei)s->w, (GLsizei)s->h, GL_RGBA, GL_UNSIGNED_BYTE, p);
    for (size_t k = 0, n = (size_t)s->w * s->h; k < n; ++k) std::swap(p[4 * k], p[4 * k + 2]);   // RGBA -> BGRA
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fb);
}
static void surf_rt_upload(Surf* s) {
    gl_touched();
    size_t n = (size_t)s->w * s->h;
    std::vector<uint8_t> rgba(4 * n);
    const uint8_t* p = KMEM + s->lockmem;
    bool opaque = s->fmt == F_X8R8G8B8;
    for (size_t k = 0; k < n; ++k) {
        rgba[4 * k] = p[4 * k + 2]; rgba[4 * k + 1] = p[4 * k + 1]; rgba[4 * k + 2] = p[4 * k];
        rgba[4 * k + 3] = opaque ? 255 : p[4 * k + 3];
    }
    glBindTexture(GL_TEXTURE_2D, s->gl_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)s->w, (GLsizei)s->h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
}
static void Surf_LockRect(KCpu* c) {
    Surf* s = H<Surf>(A(0));
    uint32_t out = A(1);
    uint32_t rect = A(2);
    if (kiln_switch("KILN_MOVIELOG") && rect) {
        static int n = 0;
        if (n++ < 5) log("Surf_LockRect rect %d,%d-%d,%d flags %X", rd32(rect), rd32(rect + 4), rd32(rect + 8), rd32(rect + 12), A(3));
    }
    if (s->tex) {
        tex_lock(s->tex, s->face, (uint32_t)s->level, out);
        if (rect) {  // point at the rectangle's first pixel, as Tex_LockRect does
            uint32_t x = rd32(rect), y = rd32(rect + 4), pitch = rd32(out);
            uint32_t off = is_dxt(s->fmt) ? (y / 4) * pitch + (x / 4) * (s->fmt == F_DXT1 ? 8 : 16) : y * pitch + x * bpp(s->fmt);
            wr32(out + 4, rd32(out + 4) + off);
        }
        ret(c, 4, 0);
        return;
    }
    if (!s->lockmem) s->lockmem = galloc(level_bytes(s->fmt, s->w, s->h), true);
    uint32_t pitch = pitch_of(s->fmt, s->w);
    wr32(out, pitch);
    wr32(out + 4, s->lockmem);
    if (surf_rt_lockable(s)) surf_rt_readback(s);
    if (rect) {   // point at the rectangle's first pixel (any surface: render targets and offscreen plain ones)
        uint32_t x = rd32(rect), y = rd32(rect + 4);
        uint32_t off = is_dxt(s->fmt) ? (y / 4) * pitch + (x / 4) * (s->fmt == F_DXT1 ? 8 : 16) : y * pitch + x * bpp(s->fmt);
        wr32(out + 4, s->lockmem + off);
    }
    ret(c, 4, 0);
}
static void Surf_UnlockRect(KCpu* c) {
    Surf* s = H<Surf>(A(0));
    if (kiln_switch("KILN_MOVIELOG") && s->tex) {
        static int n = 0;
        if (++n % 60 == 0) {
            const uint8_t* p = KMEM + s->tex->mem[s->face * s->tex->levels + s->level];
            uint32_t pitch = pitch_of(s->fmt, s->w);
            const uint8_t* m = p + (s->h / 2) * pitch + (s->w / 2) * bpp(s->fmt);
            log("UnlockRect %ux%u fmt %u mem %08X mid: %02X %02X %02X %02X %02X %02X %02X %02X", s->w, s->h, s->fmt, s->tex->mem[s->face * s->tex->levels + s->level],
                m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        }
    }
    if (s->tex) tex_upload(s->tex, s->face, s->level);
    else if (s->lockmem && surf_rt_lockable(s)) surf_rt_upload(s);
    ret(c, 1, 0);
}
static void Surf_GetDC(KCpu* c) { wr32(A(1), 0x60001); ret(c, 2, 0); }

static void Buf_Lock(KCpu* c) {
    Buf* b = H<Buf>(A(0));
    uint32_t off = A(1), size = A(2);
    if (size == 0) size = b->size - off;
    b->dirty_lo = std::min(b->dirty_lo, off);
    b->dirty_hi = std::max(b->dirty_hi, std::min(b->size, off + size));
    wr32(A(3), b->mem + off);
    ret(c, 5, 0);
}
static void Buf_Unlock(KCpu* c) {
    static const bool nancheck = kiln_switch("KILN_NANCHECK") != nullptr;
    if (nancheck) {   // debug: who filled a vertex buffer with NaN positions
        Buf* b = H<Buf>(A(0));
        static int shown = 0;
        if (b && !b->index && b->dirty_hi > b->dirty_lo && shown < 8) {
            const uint32_t* w = (const uint32_t*)(KMEM + b->mem + b->dirty_lo);
            uint32_t n = (b->dirty_hi - b->dirty_lo) / 4;
            for (uint32_t i = 0; i < n && i < 4096; ++i)
                if (i + 2 < n && ((w[i] & 0x7F800000u) == 0x7F800000u && (w[i] & 0x7FFFFFu)) &&
                    ((w[i + 1] & 0x7F800000u) == 0x7F800000u && (w[i + 1] & 0x7FFFFFu)) &&
                    ((w[i + 2] & 0x7F800000u) == 0x7F800000u && (w[i + 2] & 0x7FFFFFu))) {
                    std::string st;
                    for (int k = 0; k < 64; ++k) { uint32_t v = rd32(c->esp + 4 * k); if (v >= 0x400000 && v < 0x1600000) { char t[12]; snprintf(t, sizeof t, " %08X", v); st += t; } }
                    log("NaN in vertex buffer (word %u of %u, %08X, fvf %X size %u lo %u), called from%s", i, n, w[i], b->fvf, b->size, b->dirty_lo, st.c_str());
                    std::string ws;
                    for (uint32_t k = i >= 12 ? i - 12 : 0; k < i + 12 && k < n; ++k) { char t[12]; snprintf(t, sizeof t, " %08X", w[k]); ws += t; }
                    log("  words:%s", ws.c_str());
                    ++shown;
                    break;
                }
        }
    }
    ret(c, 1, 0);
}
static void VB_GetDesc(KCpu* c) {
    Buf* b = H<Buf>(A(0));
    uint32_t p = A(1);
    wr32(p, 100); wr32(p + 4, 2); wr32(p + 8, b->usage); wr32(p + 12, b->pool); wr32(p + 16, b->size); wr32(p + 20, b->fvf);
    ret(c, 2, 0);
}
static void IB_GetDesc(KCpu* c) {
    Buf* b = H<Buf>(A(0));
    uint32_t p = A(1);
    wr32(p, b->fmt); wr32(p + 4, 7); wr32(p + 8, b->usage); wr32(p + 12, b->pool); wr32(p + 16, b->size);
    ret(c, 2, 0);
}
static void Shader_GetFunction(KCpu* c) {
    Shader* s = H<Shader>(A(0));
    uint32_t bytes = (uint32_t)s->tr.tokens.size() * 4;
    if (A(1)) memcpy(KMEM + A(1), s->tr.tokens.data(), bytes);
    wr32(A(2), bytes);
    ret(c, 3, 0);
}
static void Query_GetData(KCpu* c) { if (A(1) && A(2) >= 4) wr32(A(1), 1); ret(c, 4, 0); }
static void Swap_Present(KCpu* c) { Device* d = H<Device>(A(0)); if (d) present(d); ret(c, 6, 0); }
static void Swap_GetBackBuffer(KCpu* c) {
    Device* d = H<Device>(A(0));
    com_addref_obj(d->backbuffer->obj);
    wr32(A(3), d->backbuffer->obj);
    ret(c, 4, 0);
}
static void Swap_GetPresentParameters(KCpu* c) { Device* d = H<Device>(A(0)); memcpy(KMEM + A(1), d->pp, 56); ret(c, 2, 0); }

static void unknown_qi(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }

bool dxvk9_enabled();
uint32_t dxvk9_create(uint32_t sdk);
bool dxvk9_owns(uint32_t obj);
void dxvk9_set_constants(uint32_t dev, bool pixel, int kind, uint32_t reg, const void* data, uint32_t count);
uint32_t dxvk9_create_texture(uint32_t dev, int kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
void dxvk9_texture_info(uint32_t tex, uint32_t* w, uint32_t* h, uint32_t* levels, uint32_t* fmt);
void dxvk9_fill_texture_rgba(uint32_t tex, int face, int level, const uint8_t* rgba, uint32_t w, uint32_t h);

static void Direct3DCreate9Ex(KCpu* c) {   // (sdk version, IDirect3D9Ex**)
    if (dxvk9_enabled()) { if (A(1)) wr32(A(1), 0); ret(c, 2, D3DERR_NOTAVAILABLE); return; }
    log("Direct3DCreate9Ex(%u)", A(0));
    wr32(A(1), com_new(c_d3d9, nullptr));
    ret(c, 2, 0);
}
static void Direct3DCreate9(KCpu* c) {
    // the game's renderer can be DXVK (rt_dxvk9.cpp): its Direct3D 9 objects are then DXVK's, carried across
    if (dxvk9_enabled()) { ret(c, 1, dxvk9_create(A(0))); return; }
    log("Direct3DCreate9(%u)", A(0));
    ret(c, 1, com_new(c_d3d9, nullptr));
}

#undef A

// ------------------------------------------------------------------ method tables
static std::vector<ComMethod> iunknown() { return {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, com_release}}; }
static std::vector<ComMethod> resource() {
    auto v = iunknown();
    std::vector<ComMethod> r = {{"GetDevice", 2, Res_GetDevice}, {"SetPrivateData", 5, nullptr}, {"GetPrivateData", 4, nullptr, 0x88760866u},
                                {"FreePrivateData", 2, nullptr}, {"SetPriority", 2, nullptr}, {"GetPriority", 1, nullptr}, {"PreLoad", 1, nullptr},
                                {"GetType", 1, Tex_GetType}};
    v.insert(v.end(), r.begin(), r.end());
    return v;
}
static std::vector<ComMethod> basetex() {
    auto v = resource();
    std::vector<ComMethod> r = {{"SetLOD", 2, nullptr}, {"GetLOD", 1, nullptr}, {"GetLevelCount", 1, Tex_GetLevelCount},
                                {"SetAutoGenFilterType", 2, nullptr}, {"GetAutoGenFilterType", 1, nullptr, 2},
                                {"GenerateMipSubLevels", 1, Tex_GenerateMipSubLevels}};
    v.insert(v.end(), r.begin(), r.end());
    return v;
}

// the device capabilities PocketKiln reports (also with the DXVK renderer: the game then takes the paths it was tested on)
void d3d9_fill_caps(uint32_t p) { fill_caps(p); }

// PocketKiln's own IDirect3D9 methods by name (the DXVK renderer keeps its adapter identity and display modes)
HostFn d3d9_builtin(const char* method) {
    for (auto& m : c_d3d9.methods) if (!strcmp(m.name, method)) return m.fn;
    return nullptr;
}

void register_d3d8();   // rt_d3d8.inc
void register_d3d9() {
    reg_import("d3d9.dll", "Direct3DCreate9", Direct3DCreate9);
    reg_import("d3d9.dll", "Direct3DCreate9Ex", Direct3DCreate9Ex);
    register_d3d8();
    c_d3d9.methods = iunknown();
    std::vector<ComMethod> m9 = {
        {"RegisterSoftwareDevice", 2, nullptr}, {"GetAdapterCount", 1, D3D9_GetAdapterCount},
        {"GetAdapterIdentifier", 4, D3D9_GetAdapterIdentifier}, {"GetAdapterModeCount", 3, D3D9_GetAdapterModeCount},
        {"EnumAdapterModes", 5, D3D9_EnumAdapterModes}, {"GetAdapterDisplayMode", 3, D3D9_GetAdapterDisplayMode},
        {"CheckDeviceType", 6, D3D9_CheckDeviceType}, {"CheckDeviceFormat", 7, D3D9_CheckDeviceFormat},
        {"CheckDeviceMultiSampleType", 7, D3D9_CheckDeviceMultiSampleType}, {"CheckDepthStencilMatch", 6, D3D9_CheckDepthStencilMatch},
        {"CheckDeviceFormatConversion", 5, nullptr}, {"GetDeviceCaps", 4, D3D9_GetDeviceCaps},
        {"GetAdapterMonitor", 2, D3D9_GetAdapterMonitor}, {"CreateDevice", 7, D3D9_CreateDevice},
        // IDirect3D9Ex
        {"GetAdapterModeCountEx", 3, D3D9_GetAdapterModeCountEx}, {"EnumAdapterModesEx", 5, D3D9_EnumAdapterModesEx},
        {"GetAdapterDisplayModeEx", 4, D3D9_GetAdapterDisplayModeEx}, {"CreateDeviceEx", 8, D3D9_CreateDeviceEx},
        {"GetAdapterLUID", 3, D3D9_GetAdapterLUID}};
    c_d3d9.methods.insert(c_d3d9.methods.end(), m9.begin(), m9.end());

    c_dev.methods = iunknown();
    std::vector<ComMethod> md = {
        {"TestCooperativeLevel", 1, Dev_TestCooperativeLevel}, {"GetAvailableTextureMem", 1, Dev_GetAvailableTextureMem},
        {"EvictManagedResources", 1, nullptr}, {"GetDirect3D", 2, Dev_GetDirect3D}, {"GetDeviceCaps", 2, Dev_GetDeviceCaps},
        {"GetDisplayMode", 3, Dev_GetDisplayMode}, {"GetCreationParameters", 2, Dev_GetCreationParameters},
        {"SetCursorProperties", 4, nullptr}, {"SetCursorPosition", 4, nullptr}, {"ShowCursor", 2, nullptr},
        {"CreateAdditionalSwapChain", 3, nullptr, D3DERR_NOTAVAILABLE}, {"GetSwapChain", 3, Dev_GetSwapChain},
        {"GetNumberOfSwapChains", 1, nullptr, 1}, {"Reset", 2, Dev_Reset}, {"Present", 5, Dev_Present},
        {"GetBackBuffer", 5, Dev_GetBackBuffer}, {"GetRasterStatus", 3, Dev_GetRasterStatus}, {"SetDialogBoxMode", 2, nullptr},
        {"SetGammaRamp", 4, Dev_SetGammaRamp}, {"GetGammaRamp", 3, Dev_GetGammaRamp}, {"CreateTexture", 9, Dev_CreateTexture},
        {"CreateVolumeTexture", 10, Dev_CreateVolumeTexture}, {"CreateCubeTexture", 8, Dev_CreateCubeTexture},
        {"CreateVertexBuffer", 7, Dev_CreateVertexBuffer}, {"CreateIndexBuffer", 7, Dev_CreateIndexBuffer},
        {"CreateRenderTarget", 9, Dev_CreateRenderTarget}, {"CreateDepthStencilSurface", 9, Dev_CreateDepthStencilSurface},
        {"UpdateSurface", 5, Dev_UpdateSurface}, {"UpdateTexture", 3, Dev_UpdateTexture},
        {"GetRenderTargetData", 3, Dev_GetRenderTargetData}, {"GetFrontBufferData", 3, nullptr},
        {"StretchRect", 6, Dev_StretchRect}, {"ColorFill", 4, Dev_ColorFill},
        {"CreateOffscreenPlainSurface", 7, Dev_CreateOffscreenPlainSurface}, {"SetRenderTarget", 3, Dev_SetRenderTarget},
        {"GetRenderTarget", 3, Dev_GetRenderTarget}, {"SetDepthStencilSurface", 2, Dev_SetDepthStencilSurface},
        {"GetDepthStencilSurface", 2, Dev_GetDepthStencilSurface}, {"BeginScene", 1, Dev_BeginScene}, {"EndScene", 1, Dev_EndScene},
        {"Clear", 7, Dev_Clear}, {"SetTransform", 3, Dev_SetTransform}, {"GetTransform", 3, Dev_GetTransform},
        {"MultiplyTransform", 3, Dev_MultiplyTransform}, {"SetViewport", 2, Dev_SetViewport}, {"GetViewport", 2, Dev_GetViewport},
        {"SetMaterial", 2, Dev_SetMaterial}, {"GetMaterial", 2, Dev_GetMaterial}, {"SetLight", 3, Dev_SetLight},
        {"GetLight", 3, Dev_GetLight}, {"LightEnable", 3, Dev_LightEnable}, {"GetLightEnable", 3, Dev_GetLightEnable},
        {"SetClipPlane", 3, nullptr}, {"GetClipPlane", 3, nullptr}, {"SetRenderState", 3, Dev_SetRenderState},
        {"GetRenderState", 3, Dev_GetRenderState}, {"CreateStateBlock", 3, Dev_CreateStateBlock}, {"BeginStateBlock", 1, Dev_BeginStateBlock},
        {"EndStateBlock", 2, Dev_EndStateBlock}, {"SetClipStatus", 2, nullptr}, {"GetClipStatus", 2, nullptr},
        {"GetTexture", 3, Dev_GetTexture}, {"SetTexture", 3, Dev_SetTexture}, {"GetTextureStageState", 4, Dev_GetTextureStageState},
        {"SetTextureStageState", 4, Dev_SetTextureStageState}, {"GetSamplerState", 4, Dev_GetSamplerState},
        {"SetSamplerState", 4, Dev_SetSamplerState}, {"ValidateDevice", 2, Dev_ValidateDevice}, {"SetPaletteEntries", 3, nullptr},
        {"GetPaletteEntries", 3, nullptr}, {"SetCurrentTexturePalette", 2, nullptr}, {"GetCurrentTexturePalette", 2, nullptr},
        {"SetScissorRect", 2, Dev_SetScissorRect}, {"GetScissorRect", 2, Dev_GetScissorRect},
        {"SetSoftwareVertexProcessing", 2, nullptr}, {"GetSoftwareVertexProcessing", 1, nullptr}, {"SetNPatchMode", 2, nullptr},
        {"GetNPatchMode", 1, nullptr}, {"DrawPrimitive", 4, Dev_DrawPrimitive}, {"DrawIndexedPrimitive", 7, Dev_DrawIndexedPrimitive},
        {"DrawPrimitiveUP", 5, Dev_DrawPrimitiveUP}, {"DrawIndexedPrimitiveUP", 9, Dev_DrawIndexedPrimitiveUP},
        {"ProcessVertices", 7, nullptr}, {"CreateVertexDeclaration", 3, Dev_CreateVertexDeclaration},
        {"SetVertexDeclaration", 2, Dev_SetVertexDeclaration}, {"GetVertexDeclaration", 2, Dev_GetVertexDeclaration},
        {"SetFVF", 2, Dev_SetFVF}, {"GetFVF", 2, Dev_GetFVF}, {"CreateVertexShader", 3, Dev_CreateVertexShader},
        {"SetVertexShader", 2, Dev_SetVertexShader}, {"GetVertexShader", 2, Dev_GetVertexShader},
        {"SetVertexShaderConstantF", 4, Dev_SetVertexShaderConstantF}, {"GetVertexShaderConstantF", 4, Dev_GetVertexShaderConstantF},
        {"SetVertexShaderConstantI", 4, Dev_SetVertexShaderConstantI}, {"GetVertexShaderConstantI", 4, nullptr},
        {"SetVertexShaderConstantB", 4, Dev_SetVertexShaderConstantB}, {"GetVertexShaderConstantB", 4, nullptr},
        {"SetStreamSource", 5, Dev_SetStreamSource}, {"GetStreamSource", 5, Dev_GetStreamSource},
        {"SetStreamSourceFreq", 3, Dev_SetStreamSourceFreq}, {"GetStreamSourceFreq", 3, Dev_GetStreamSourceFreq}, {"SetIndices", 2, Dev_SetIndices},
        {"GetIndices", 2, Dev_GetIndices}, {"CreatePixelShader", 3, Dev_CreatePixelShader}, {"SetPixelShader", 2, Dev_SetPixelShader},
        {"GetPixelShader", 2, Dev_GetPixelShader}, {"SetPixelShaderConstantF", 4, Dev_SetPixelShaderConstantF},
        {"GetPixelShaderConstantF", 4, Dev_GetPixelShaderConstantF}, {"SetPixelShaderConstantI", 4, Dev_SetPixelShaderConstantI},
        {"GetPixelShaderConstantI", 4, nullptr}, {"SetPixelShaderConstantB", 4, Dev_SetPixelShaderConstantB},
        {"GetPixelShaderConstantB", 4, nullptr}, {"DrawRectPatch", 4, nullptr}, {"DrawTriPatch", 4, nullptr},
        {"DeletePatch", 2, nullptr}, {"CreateQuery", 3, Dev_CreateQuery},
        // IDirect3DDevice9Ex
        {"SetConvolutionMonoKernel", 5, nullptr}, {"ComposeRects", 9, nullptr}, {"PresentEx", 6, Dev_PresentEx},
        {"GetGPUThreadPriority", 2, Dev_GetGPUThreadPriority}, {"SetGPUThreadPriority", 2, nullptr}, {"WaitForVBlank", 2, nullptr},
        {"CheckResourceResidency", 3, nullptr}, {"SetMaximumFrameLatency", 2, nullptr},
        {"GetMaximumFrameLatency", 2, Dev_GetMaximumFrameLatency}, {"CheckDeviceState", 2, nullptr},
        {"CreateRenderTargetEx", 10, Dev_CreateRenderTargetEx}, {"CreateOffscreenPlainSurfaceEx", 8, Dev_CreateOffscreenPlainSurfaceEx},
        {"CreateDepthStencilSurfaceEx", 10, Dev_CreateDepthStencilSurfaceEx}, {"ResetEx", 3, Dev_ResetEx},
        {"GetDisplayModeEx", 4, Dev_GetDisplayModeEx}};
    c_dev.methods.insert(c_dev.methods.end(), md.begin(), md.end());

    c_tex.methods = basetex();
    c_tex.methods.insert(c_tex.methods.end(), {{"GetLevelDesc", 3, Tex_GetLevelDesc}, {"GetSurfaceLevel", 3, Tex_GetSurfaceLevel},
                                               {"LockRect", 5, Tex_LockRect}, {"UnlockRect", 2, Tex_UnlockRect}, {"AddDirtyRect", 2, nullptr}});
    c_cube.methods = basetex();
    c_cube.methods.insert(c_cube.methods.end(), {{"GetLevelDesc", 3, Tex_GetLevelDesc}, {"GetCubeMapSurface", 4, Cube_GetCubeMapSurface},
                                                 {"LockRect", 6, Cube_LockRect}, {"UnlockRect", 3, Cube_UnlockRect}, {"AddDirtyRect", 3, nullptr}});
    c_vol.methods = basetex();
    c_vol.methods.insert(c_vol.methods.end(), {{"GetLevelDesc", 3, Tex_GetLevelDesc}, {"GetVolumeLevel", 3, VolTex_GetVolumeLevel},
                                               {"LockBox", 5, Vol_LockBox}, {"UnlockBox", 2, Vol_UnlockBox}, {"AddDirtyBox", 2, nullptr}});
    {
        auto r = resource();
        c_volume.methods.assign(r.begin(), r.begin() + 7);   // IUnknown, GetDevice and the private data
        c_volume.methods.insert(c_volume.methods.end(), {{"GetContainer", 3, Volume_GetContainer}, {"GetDesc", 2, Volume_GetDesc},
                                                         {"LockBox", 4, Volume_LockBox}, {"UnlockBox", 1, Volume_UnlockBox}});
    }
    c_surf.methods = resource();
    c_surf.methods[10].fn = nullptr; c_surf.methods[10].def = 1; // GetType -> D3DRTYPE_SURFACE
    c_surf.methods.insert(c_surf.methods.end(), {{"GetContainer", 3, Surf_GetContainer}, {"GetDesc", 2, Surf_GetDesc},
                                                 {"LockRect", 4, Surf_LockRect}, {"UnlockRect", 1, Surf_UnlockRect},
                                                 {"GetDC", 2, Surf_GetDC}, {"ReleaseDC", 2, nullptr}});
    c_vb.methods = resource();
    c_vb.methods[10].fn = nullptr; c_vb.methods[10].def = 6;
    c_vb.methods.insert(c_vb.methods.end(), {{"Lock", 5, Buf_Lock}, {"Unlock", 1, Buf_Unlock}, {"GetDesc", 2, VB_GetDesc}});
    c_ib.methods = resource();
    c_ib.methods[10].fn = nullptr; c_ib.methods[10].def = 7;
    c_ib.methods.insert(c_ib.methods.end(), {{"Lock", 5, Buf_Lock}, {"Unlock", 1, Buf_Unlock}, {"GetDesc", 2, IB_GetDesc}});
    c_decl.methods = iunknown();
    c_decl.methods.insert(c_decl.methods.end(), {{"GetDevice", 2, Res_GetDevice}, {"GetDeclaration", 3, nullptr}});
    c_vs.methods = iunknown();
    c_vs.methods.insert(c_vs.methods.end(), {{"GetDevice", 2, Res_GetDevice}, {"GetFunction", 3, Shader_GetFunction}});
    c_ps.methods = c_vs.methods;
    c_sb.methods = {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, SB_Release},
                    {"GetDevice", 2, Res_GetDevice}, {"Capture", 1, SB_Capture}, {"Apply", 1, SB_Apply}};
    c_query.methods = iunknown();
    c_query.methods.insert(c_query.methods.end(), {{"GetDevice", 2, Res_GetDevice}, {"GetType", 1, nullptr, 8},
                                                   {"GetDataSize", 1, nullptr, 4}, {"Issue", 2, nullptr}, {"GetData", 4, Query_GetData}});
    c_swap.methods = iunknown();
    c_swap.methods.insert(c_swap.methods.end(), {{"Present", 6, Swap_Present}, {"GetFrontBufferData", 2, nullptr},
                                                 {"GetBackBuffer", 4, Swap_GetBackBuffer}, {"GetRasterStatus", 2, nullptr},
                                                 {"GetDisplayMode", 2, nullptr}, {"GetDevice", 2, Res_GetDevice},
                                                 {"GetPresentParameters", 2, Swap_GetPresentParameters}});
}

#include "rt_d3d8.inc"   // Direct3D 8 on the same renderer

} // namespace krt

namespace krt {
void d3d9_set_constants(uint32_t dev, bool pixel, int kind, uint32_t reg, const void* data, uint32_t count) {
    if (dxvk9_owns(dev)) { dxvk9_set_constants(dev, pixel, kind, reg, data, count); return; }
    Device* d = d3d9_device_from(dev);
    if (!d) return;
    if (kind == 0) {
        if (pixel) { if (reg + count <= 224) memcpy(d->psc[reg], data, 16 * count); }
        else if (reg + count <= 256) memcpy(d->vsc[reg], data, 16 * count);
    } else if (kind == 1) {
        if (reg + count <= 16) memcpy(pixel ? d->psi[reg] : d->vsi[reg], data, 16 * count);
    } else {
        for (uint32_t k = 0; k < count && reg + k < 16; ++k) (pixel ? d->psb : d->vsb)[reg + k] = ((const uint32_t*)data)[k] ? 1 : 0;
    }
}
uint32_t d3d9_create_texture(uint32_t dev, int kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
    if (dxvk9_owns(dev)) return dxvk9_create_texture(dev, kind, w, h, depth, levels, usage, fmt, pool);
    return tex_new(d3d9_device_from(dev), kind, w, h, depth, levels, usage, fmt, pool);
}
void d3d9_to_rgba(uint32_t f, const uint8_t* src, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out) {
    to_rgba(f, src, w, h, pitch, out);
}
bool d3d9_from_rgba(uint32_t f, const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pitch) {
    return from_rgba(f, rgba, w, h, dst, pitch);
}
uint32_t d3d9_format_pitch(uint32_t f, uint32_t w) { return pitch_of(f, w); }
bool d3d9_format_is_dxt(uint32_t f) { return is_dxt(f); }
void d3d9_texture_info(uint32_t tex, uint32_t* w, uint32_t* h, uint32_t* levels, uint32_t* fmt) {
    if (dxvk9_owns(tex)) { dxvk9_texture_info(tex, w, h, levels, fmt); return; }
    Tex* t = H<Tex>(tex);
    if (!t) return;
    if (w) *w = t->w; if (h) *h = t->h; if (levels) *levels = t->levels; if (fmt) *fmt = t->fmt;
}
void d3d9_fill_texture_rgba(uint32_t tex, int face, int level, const uint8_t* rgba, uint32_t w, uint32_t h) {
    if (dxvk9_owns(tex)) { dxvk9_fill_texture_rgba(tex, face, level, rgba, w, h); return; }
    Tex* t = H<Tex>(tex);
    if (!t) return;
    // store as A8R8G8B8 in the staging memory, then upload
    uint32_t idx = face * t->levels + level;
    uint32_t lw = t->lw(level), lh = t->kind == 1 ? t->lw(level) : t->lh(level);
    if (t->fmt != F_A8R8G8B8 && t->fmt != F_X8R8G8B8) t->fmt = F_A8R8G8B8;
    if (!t->mem[idx]) t->mem[idx] = galloc(lw * lh * 4, true);
    uint8_t* dst = KMEM + t->mem[idx];
    for (uint32_t y = 0; y < std::min(h, lh); ++y)
        for (uint32_t x = 0; x < std::min(w, lw); ++x) {
            const uint8_t* s = rgba + ((size_t)y * w + x) * 4;
            uint8_t* o = dst + ((size_t)y * lw + x) * 4;
            o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = s[3];
        }
    tex_upload(t, face, level);
}
} // namespace krt
