// PocketKiln PS2 runtime - the Graphics Synthesizer, in software: its 4 MB of memory in the GS's own block
// layouts, the GIF (tags: packed, register list, image), primitives drawn with the GS's pixel pipeline
// (texture with CLUTs, fog, alpha test, destination alpha test, depth test, alpha blending, masks), transfers,
// and the display circuits.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace ps2 {

GsHost g_gs_host;

namespace {

uint8_t* VRAM;   // 4 MB

enum Psm {
    CT32 = 0x00, CT24 = 0x01, CT16 = 0x02, CT16S = 0x0A, T8 = 0x13, T4 = 0x14, T8H = 0x1B, T4HL = 0x24, T4HH = 0x2C,
    Z32 = 0x30, Z24 = 0x31, Z16 = 0x32, Z16S = 0x3A,
};

// ---- the memory layouts (page / block / column arrangement of each format) ----
const uint8_t bt32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const uint8_t btz32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
const uint8_t bt16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const uint8_t bt16s[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
const uint8_t btz16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
const uint8_t btz16s[8][4] = {{8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}, {24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}};
const uint8_t ct32[8][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}, {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
                            {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47}, {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
const uint8_t ct16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59}, {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91}, {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123}, {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
const uint8_t ct8[16][16] = {
    {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
    {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23}, {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
    {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86}, {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
    {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119}, {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
    {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182}, {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
    {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151}, {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
    {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214}, {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
    {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247}, {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}};
uint16_t ct4[16][32];   // built from the 8-bit columns' pattern (see init)

// a format's page and block shapes (all powers of two: shifts and masks below)
struct Layout { int pw, ph, bw, bh, bpp; const uint8_t* bt; int btw; int pws, phs, bws, bhs; };
constexpr int lg2(int v) { return v <= 1 ? 0 : 1 + lg2(v / 2); }
constexpr Layout mk(int pw, int ph, int bw, int bh, int bpp, const uint8_t* bt, int btw) {
    return {pw, ph, bw, bh, bpp, bt, btw, lg2(pw), lg2(ph), lg2(bw), lg2(bh)};
}
const Layout L_CT32 = mk(64, 32, 8, 8, 32, &bt32[0][0], 8), L_Z32 = mk(64, 32, 8, 8, 32, &btz32[0][0], 8),
             L_CT16 = mk(64, 64, 16, 8, 16, &bt16[0][0], 4), L_CT16S = mk(64, 64, 16, 8, 16, &bt16s[0][0], 4),
             L_Z16 = mk(64, 64, 16, 8, 16, &btz16[0][0], 4), L_Z16S = mk(64, 64, 16, 8, 16, &btz16s[0][0], 4),
             L_T8 = mk(128, 64, 16, 16, 8, &bt32[0][0], 8), L_T4 = mk(128, 128, 32, 16, 4, &bt16[0][0], 4);
inline const Layout& layout_of(int psm) {
    switch (psm) {
    case CT32: case CT24: case T8H: case T4HL: case T4HH: return L_CT32;
    case Z32: case Z24: return L_Z32;
    case CT16: return L_CT16;
    case CT16S: return L_CT16S;
    case Z16: return L_Z16;
    case Z16S: return L_Z16S;
    case T8: return L_T8;
    case T4: return L_T4;
    default: return L_CT32;
    }
}

// by format (PSM is 6 bits)
struct LayoutTable {
    const Layout* l[64];
    LayoutTable() { for (int i = 0; i < 64; ++i) l[i] = &layout_of(i); }
};
const LayoutTable g_layouts;
inline const Layout& layout(int psm) { return *g_layouts.l[psm & 63]; }

// the element's index in the memory, in units of the format's element size
inline uint32_t elem(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    const Layout& l = layout(psm);
    uint32_t per_row = std::max<uint32_t>(1, (bw * 64) >> l.pws);
    uint32_t page = (y >> l.phs) * per_row + (x >> l.pws);
    uint32_t bx = (x & (l.pw - 1)) >> l.bws, by = (y & (l.ph - 1)) >> l.bhs;
    uint32_t blk = (bp + page * 32 + l.bt[by * l.btw + bx]) & 0x3FFF;
    uint32_t cx = x & (l.bw - 1), cy = y & (l.bh - 1);
    switch (l.bpp) {
    case 32: return blk * 64 + ct32[cy][cx];
    case 16: return blk * 128 + ct16[cy][cx];
    case 8: return blk * 256 + ct8[cy][cx];
    default: return blk * 512 + ct4[cy][cx];
    }
}

uint32_t read_px(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    uint32_t e = elem(psm, bp, bw, x, y);
    switch (psm) {
    case CT32: case Z32: { uint32_t v; std::memcpy(&v, VRAM + e * 4, 4); return v; }
    case CT24: case Z24: { uint32_t v; std::memcpy(&v, VRAM + e * 4, 4); return v & 0xFFFFFF; }
    case CT16: case CT16S: case Z16: case Z16S: { uint16_t v; std::memcpy(&v, VRAM + e * 2, 2); return v; }
    case T8: return VRAM[e];
    case T4: return (VRAM[e >> 1] >> ((e & 1) * 4)) & 15;
    case T8H: return VRAM[e * 4 + 3];
    case T4HL: return VRAM[e * 4 + 3] & 15;
    case T4HH: return VRAM[e * 4 + 3] >> 4;
    }
    return 0;
}

void write_px(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    uint32_t e = elem(psm, bp, bw, x, y);
    switch (psm) {
    case CT32: case Z32: std::memcpy(VRAM + e * 4, &v, 4); return;
    case CT24: case Z24: { uint32_t o; std::memcpy(&o, VRAM + e * 4, 4); o = (o & 0xFF000000u) | (v & 0xFFFFFF); std::memcpy(VRAM + e * 4, &o, 4); return; }
    case CT16: case CT16S: case Z16: case Z16S: { uint16_t h = (uint16_t)v; std::memcpy(VRAM + e * 2, &h, 2); return; }
    case T8: VRAM[e] = (uint8_t)v; return;
    case T4: { uint8_t& b = VRAM[e >> 1]; b = (e & 1) ? (uint8_t)((b & 0x0F) | (v << 4)) : (uint8_t)((b & 0xF0) | (v & 15)); return; }
    case T8H: VRAM[e * 4 + 3] = (uint8_t)v; return;
    case T4HL: VRAM[e * 4 + 3] = (uint8_t)((VRAM[e * 4 + 3] & 0xF0) | (v & 15)); return;
    case T4HH: VRAM[e * 4 + 3] = (uint8_t)((VRAM[e * 4 + 3] & 0x0F) | (v << 4)); return;
    }
}

inline uint32_t c16to32(uint32_t v, uint32_t ta0, uint32_t ta1, bool aem) {
    uint32_t r = (v & 0x1F) << 3, g = ((v >> 5) & 0x1F) << 3, b = ((v >> 10) & 0x1F) << 3;
    uint32_t a = (v & 0x8000) ? ta1 : (aem && !(v & 0x7FFF)) ? 0 : ta0;
    return r | g << 8 | b << 16 | a << 24;
}
inline uint32_t c32to16(uint32_t v) {
    return ((v >> 3) & 0x1F) | (((v >> 11) & 0x1F) << 5) | (((v >> 19) & 0x1F) << 10) | ((v >> 31) << 15);
}

// ---- registers ----
struct Ctx {
    uint64_t tex0 = 0, tex1 = 0, clamp = 0, xyoffset = 0, scissor = 0, alpha = 0, test = 0, fba = 0, frame = 0, zbuf = 0, miptbp1 = 0, miptbp2 = 0;
};
Ctx g_ctx[2];
uint64_t g_prim = 0, g_prmode = 0, g_prmodecont = 1, g_rgbaq = 0, g_st = 0, g_uv = 0, g_fog = 0, g_texclut = 0, g_texa = 0, g_fogcol = 0;
uint64_t g_dimx = 0, g_dthe = 0, g_colclamp = 1, g_pabe = 0, g_scanmsk = 0;
uint64_t g_bitbltbuf = 0, g_trxpos = 0, g_trxreg = 0;
float g_q = 1.0f;
uint64_t g_priv[0x80];   // privileged registers by (offset >> 4)
uint64_t g_csr = 0, g_imr = 0xFF00;
uint32_t g_clut[256];    // the CLUT buffer, as 32-bit colours (16-bit entries are expanded when loaded)

// the current transfer (host -> local)
struct Xfer { bool on = false; int psm = 0; uint32_t bp = 0, bw = 0, x0 = 0, y0 = 0, w = 0, h = 0, x = 0, y = 0; uint64_t pend = 0; int pend_bits = 0; } g_x;

struct Vtx { int32_t x, y; uint32_t z; uint8_t r, g, b, a; float s, t, q; uint32_t u, v; uint8_t f; };
Vtx g_vq[3];
int g_vn = 0;   // vertices queued

int ctxi() { uint64_t p = (g_prmodecont & 1) ? g_prim : g_prmode; return (p >> 9) & 1; }
uint64_t attr() { return (g_prmodecont & 1) ? g_prim : g_prmode; }

template <typename T> T bits(uint64_t v, int lo, int n) { return (T)((v >> lo) & ((1ull << n) - 1)); }

// ---- textures ----
void load_clut(uint64_t tex0) {
    uint32_t cbp = bits<uint32_t>(tex0, 37, 14), cpsm = bits<uint32_t>(tex0, 51, 4), csm = bits<uint32_t>(tex0, 55, 1);
    uint32_t csa = bits<uint32_t>(tex0, 56, 5), psm = bits<uint32_t>(tex0, 20, 6);
    int n = (psm == T8 || psm == T8H) ? 256 : 16;
    uint32_t ta0 = bits<uint32_t>(g_texa, 0, 8), ta1 = bits<uint32_t>(g_texa, 32, 8);
    bool aem = bits<uint32_t>(g_texa, 15, 1);
    uint32_t cpsm_fmt = cpsm == 0 ? CT32 : cpsm == 2 ? CT16 : CT16S;
    for (int i = 0; i < n; ++i) {
        uint32_t x, y;
        if (csm == 0) {   // CSM1: 16x16 (8-bit) or 8x2 (4-bit), with bits 3 and 4 of the index swapped for 256 entries
            int k = n == 256 ? ((i & 0xE7) | ((i & 8) << 1) | ((i & 16) >> 1)) : i;
            x = k & (n == 256 ? 15 : 7);
            y = k / (n == 256 ? 16 : 8);
        } else {          // CSM2: a line at TEXCLUT's offset
            x = bits<uint32_t>(g_texclut, 6, 6) * 16 + (uint32_t)i;
            y = bits<uint32_t>(g_texclut, 12, 10);
        }
        uint32_t cbw = csm == 0 ? 1 : bits<uint32_t>(g_texclut, 0, 6);
        uint32_t v = read_px((int)cpsm_fmt, cbp, cbw ? cbw : 1, x, y);
        uint32_t c = cpsm == 0 ? v : c16to32(v, ta0, ta1, aem);
        int dst = n == 16 ? (int)((csa & 15) * 16 + (uint32_t)i) : i;
        if (cpsm != 0 && n == 16 && csa >= 16) dst = (int)(((csa - 16) & 15) * 16 + (uint32_t)i);
        g_clut[dst & 255] = c;
    }
}

void maybe_load_clut(uint64_t tex0) {
    uint32_t cld = bits<uint32_t>(tex0, 61, 3), psm = bits<uint32_t>(tex0, 20, 6);
    if (psm != T8 && psm != T4 && psm != T8H && psm != T4HL && psm != T4HH) return;
    static uint32_t cbp0 = ~0u, cbp1 = ~0u;
    uint32_t cbp = bits<uint32_t>(tex0, 37, 14);
    bool load = false;
    switch (cld) {
    case 1: load = true; break;
    case 2: load = true; cbp0 = cbp; break;
    case 3: load = true; cbp1 = cbp; break;
    case 4: load = cbp != cbp0; cbp0 = cbp; break;
    case 5: load = cbp != cbp1; cbp1 = cbp; break;
    }
    if (load) load_clut(tex0);
}

struct Tex {
    uint32_t tbp, tbw, psm, w, h, tcc, tfx, csa, cpsm;
    uint32_t wms, wmt, minu, maxu, minv, maxv;
    uint32_t ta0, ta1;
    bool aem, bilinear;
};

uint32_t texel(const Tex& t, int u, int v) {
    auto wrap = [](int c, uint32_t size, uint32_t mode, uint32_t mn, uint32_t mx) -> int {
        switch (mode) {
        case 0: return c & (int)(size - 1);
        case 1: return std::clamp(c, 0, (int)size - 1);
        case 2: return std::clamp(c, (int)mn, (int)mx);
        default: return (int)(((uint32_t)c & mn) | mx);   // region repeat: UMSK / UFIX
        }
    };
    u = wrap(u, t.w, t.wms, t.minu, t.maxu);
    v = wrap(v, t.h, t.wmt, t.minv, t.maxv);
    uint32_t raw = read_px((int)t.psm, t.tbp, t.tbw ? t.tbw : 1, (uint32_t)u, (uint32_t)v);
    switch (t.psm) {
    case CT32: case Z32: return raw;
    case CT24: case Z24: return (raw & 0xFFFFFF) | ((t.aem && !(raw & 0xFFFFFF)) ? 0 : t.ta0 << 24);
    case CT16: case CT16S: case Z16: case Z16S: return c16to32(raw, t.ta0, t.ta1, t.aem);
    case T8: case T8H: return g_clut[raw & 255];
    case T4: case T4HL: case T4HH: return g_clut[(t.cpsm ? 0 : 0) + ((t.csa & 15) * 16 + (raw & 15)) % 256];
    }
    return raw;
}

uint32_t sample(const Tex& t, float u, float v) {   // u, v in texels
    if (!t.bilinear) return texel(t, (int)std::floor(u), (int)std::floor(v));
    u -= 0.5f;
    v -= 0.5f;
    int u0 = (int)std::floor(u), v0 = (int)std::floor(v);
    float fu = u - u0, fv = v - v0;
    if (fu == 0 && fv == 0) return texel(t, u0, v0);   // on a texel's centre: that texel alone (the weights are 1, 0)
    uint32_t c00, c10, c01, c11;
    if (t.psm == CT32 && u0 >= 0 && v0 >= 0 && (uint32_t)u0 + 1 < t.w && (uint32_t)v0 + 1 < t.h &&
        (t.wms < 2 || (t.wms == 2 && (uint32_t)u0 >= t.minu && (uint32_t)u0 + 1 <= t.maxu)) &&
        (t.wmt < 2 || (t.wmt == 2 && (uint32_t)v0 >= t.minv && (uint32_t)v0 + 1 <= t.maxv))) {
        // the four inside a 32-bit texture, none wrapped or clamped: straight from memory (what texel() would read)
        uint32_t tbw = t.tbw ? t.tbw : 1;
        auto at = [&](uint32_t x, uint32_t y) { uint32_t v; std::memcpy(&v, VRAM + elem(CT32, t.tbp, tbw, x, y) * 4, 4); return v; };
        c00 = at((uint32_t)u0, (uint32_t)v0); c10 = at((uint32_t)u0 + 1, (uint32_t)v0);
        c01 = at((uint32_t)u0, (uint32_t)v0 + 1); c11 = at((uint32_t)u0 + 1, (uint32_t)v0 + 1);
    } else {
        c00 = texel(t, u0, v0); c10 = texel(t, u0 + 1, v0); c01 = texel(t, u0, v0 + 1); c11 = texel(t, u0 + 1, v0 + 1);
    }
    uint32_t out = 0;
    for (int k = 0; k < 32; k += 8) {
        float a = (float)((c00 >> k) & 255) * (1 - fu) + (float)((c10 >> k) & 255) * fu;
        float b = (float)((c01 >> k) & 255) * (1 - fu) + (float)((c11 >> k) & 255) * fu;
        out |= (uint32_t)(a * (1 - fv) + b * fv + 0.5f) << k;
    }
    return out;
}

// ---- pixels ----
struct Draw {
    const Ctx* c;
    uint64_t prim;
    bool tme, fge, abe, iip, fst;
    Tex tex;
    // frame / depth
    uint32_t fbp, fbw, fpsm, fbmsk;
    uint32_t zbp, zpsm;
    bool zmsk;
    // tests
    bool ate, date, zte;
    uint32_t atst, aref, afail, datm, ztst;
    uint32_t a, b, cc, d, fix;
    bool pabe, fba, colclamp;
    int sx0, sx1, sy0, sy1;
    uint32_t fogcol;
};

void setup(Draw& d) {
    int ci = ctxi();
    d.c = &g_ctx[ci];
    d.prim = attr();
    d.iip = (d.prim >> 3) & 1;
    d.tme = (d.prim >> 4) & 1;
    d.fge = (d.prim >> 5) & 1;
    d.abe = (d.prim >> 6) & 1;
    d.fst = (d.prim >> 8) & 1;
    const Ctx& c = *d.c;
    d.fbp = bits<uint32_t>(c.frame, 0, 9) * 32;
    d.fbw = bits<uint32_t>(c.frame, 16, 6);
    d.fpsm = bits<uint32_t>(c.frame, 24, 6);
    d.fbmsk = bits<uint32_t>(c.frame, 32, 32);
    d.zbp = bits<uint32_t>(c.zbuf, 0, 9) * 32;
    d.zpsm = bits<uint32_t>(c.zbuf, 24, 4) | 0x30;
    d.zmsk = bits<uint32_t>(c.zbuf, 32, 1);
    d.ate = bits<uint32_t>(c.test, 0, 1);
    d.atst = bits<uint32_t>(c.test, 1, 3);
    d.aref = bits<uint32_t>(c.test, 4, 8);
    d.afail = bits<uint32_t>(c.test, 12, 2);
    d.date = bits<uint32_t>(c.test, 14, 1);
    d.datm = bits<uint32_t>(c.test, 15, 1);
    d.zte = bits<uint32_t>(c.test, 16, 1);
    d.ztst = bits<uint32_t>(c.test, 17, 2);
    d.a = bits<uint32_t>(c.alpha, 0, 2);
    d.b = bits<uint32_t>(c.alpha, 2, 2);
    d.cc = bits<uint32_t>(c.alpha, 4, 2);
    d.d = bits<uint32_t>(c.alpha, 6, 2);
    d.fix = bits<uint32_t>(c.alpha, 32, 8);
    d.pabe = g_pabe & 1;
    d.fba = c.fba & 1;
    d.colclamp = g_colclamp & 1;
    d.sx0 = bits<int>(c.scissor, 0, 11);
    d.sx1 = bits<int>(c.scissor, 16, 11);
    d.sy0 = bits<int>(c.scissor, 32, 11);
    d.sy1 = bits<int>(c.scissor, 48, 11);
    d.fogcol = (uint32_t)g_fogcol;
    if (d.tme) {
        uint64_t t0 = c.tex0;
        Tex& t = d.tex;
        t.tbp = bits<uint32_t>(t0, 0, 14);
        t.tbw = bits<uint32_t>(t0, 14, 6);
        t.psm = bits<uint32_t>(t0, 20, 6);
        t.w = 1u << std::min(bits<uint32_t>(t0, 26, 4), 10u);
        t.h = 1u << std::min(bits<uint32_t>(t0, 30, 4), 10u);
        t.tcc = bits<uint32_t>(t0, 34, 1);
        t.tfx = bits<uint32_t>(t0, 35, 2);
        t.cpsm = bits<uint32_t>(t0, 51, 4);
        t.csa = bits<uint32_t>(t0, 56, 5);
        t.wms = bits<uint32_t>(c.clamp, 0, 2);
        t.wmt = bits<uint32_t>(c.clamp, 2, 2);
        t.minu = bits<uint32_t>(c.clamp, 4, 10);
        t.maxu = bits<uint32_t>(c.clamp, 14, 10);
        t.minv = bits<uint32_t>(c.clamp, 24, 10);
        t.maxv = bits<uint32_t>(c.clamp, 34, 10);
        t.ta0 = bits<uint32_t>(g_texa, 0, 8);
        t.ta1 = bits<uint32_t>(g_texa, 32, 8);
        t.aem = bits<uint32_t>(g_texa, 15, 1);
        t.bilinear = bits<uint32_t>(c.tex1, 5, 1);
    }
}

inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// one pixel: colour (r,g,b,a), z, texture coordinates (texels), fog
void pixel(const Draw& d, int x, int y, int r, int g, int b, int a, uint32_t z, float u, float v, int fog) {
    if (x < d.sx0 || x > d.sx1 || y < d.sy0 || y > d.sy1) return;
    if (d.tme) {
        uint32_t t = sample(d.tex, u, v);
        int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = (t >> 24) & 255;
        switch (d.tex.tfx) {
        case 0: r = clamp8(r * tr >> 7); g = clamp8(g * tg >> 7); b = clamp8(b * tb >> 7); if (d.tex.tcc) a = clamp8(a * ta >> 7); break;
        case 1: r = tr; g = tg; b = tb; if (d.tex.tcc) a = ta; break;
        case 2: r = clamp8((r * tr >> 7) + a); g = clamp8((g * tg >> 7) + a); b = clamp8((b * tb >> 7) + a); if (d.tex.tcc) a = clamp8(a + ta); break;
        case 3: r = clamp8((r * tr >> 7) + a); g = clamp8((g * tg >> 7) + a); b = clamp8((b * tb >> 7) + a); if (d.tex.tcc) a = ta; break;
        }
    }
    if (d.fge) {
        int fr = d.fogcol & 255, fg = (d.fogcol >> 8) & 255, fb = (d.fogcol >> 16) & 255;
        r = (r * fog + fr * (255 - fog)) >> 8;
        g = (g * fog + fg * (255 - fog)) >> 8;
        b = (b * fog + fb * (255 - fog)) >> 8;
    }
    bool write_rgb = true, write_a = true, write_z = !d.zmsk;
    if (d.ate) {
        bool pass;
        switch (d.atst) {
        case 0: pass = false; break;
        case 1: pass = true; break;
        case 2: pass = (uint32_t)a < d.aref; break;
        case 3: pass = (uint32_t)a <= d.aref; break;
        case 4: pass = (uint32_t)a == d.aref; break;
        case 5: pass = (uint32_t)a >= d.aref; break;
        case 6: pass = (uint32_t)a > d.aref; break;
        default: pass = (uint32_t)a != d.aref; break;
        }
        if (!pass) {
            switch (d.afail) {
            case 0: return;
            case 1: write_z = false; break;
            case 2: write_rgb = write_a = false; break;
            case 3: write_a = false; write_z = false; break;
            }
        }
    }
    uint32_t fbw = d.fbw ? d.fbw : 1;
    uint32_t dst = read_px((int)d.fpsm, d.fbp, fbw, (uint32_t)x, (uint32_t)y);
    bool f16 = d.fpsm == CT16 || d.fpsm == CT16S;
    uint32_t dc = f16 ? c16to32(dst, 0, 0x80, false) : d.fpsm == CT24 ? (dst | 0x80000000u) : dst;
    if (d.date) {
        uint32_t abit = f16 ? (dst >> 15) & 1 : (dst >> 31) & 1;
        if (abit != d.datm) return;
    }
    if (d.zte) {
        uint32_t zb = d.zbp, zf = d.zpsm;
        uint32_t zmax = zf == Z32 ? 0xFFFFFFFFu : zf == Z24 ? 0xFFFFFF : 0xFFFF;
        if (z > zmax) z = zmax;
        if (d.ztst == 0) return;
        if (d.ztst != 1) {
            uint32_t zd = read_px((int)zf, zb, fbw, (uint32_t)x, (uint32_t)y);
            if (d.ztst == 2 ? z < zd : z <= zd) return;
        }
        if (write_z) write_px((int)zf, zb, fbw, (uint32_t)x, (uint32_t)y, z);
    }
    if (!write_rgb && !write_a) return;
    if (d.abe && (!d.pabe || (a & 0x80))) {
        int cs[3] = {r, g, b}, cd[3] = {(int)(dc & 255), (int)((dc >> 8) & 255), (int)((dc >> 16) & 255)};
        int ad = (int)(dc >> 24);
        int C = d.cc == 0 ? a : d.cc == 1 ? ad : (int)d.fix;
        int out[3];
        for (int k = 0; k < 3; ++k) {
            int A = d.a == 0 ? cs[k] : d.a == 1 ? cd[k] : 0;
            int B = d.b == 0 ? cs[k] : d.b == 1 ? cd[k] : 0;
            int D = d.d == 0 ? cs[k] : d.d == 1 ? cd[k] : 0;
            out[k] = ((A - B) * C >> 7) + D;
        }
        r = out[0];
        g = out[1];
        b = out[2];
    }
    if (d.colclamp) { r = clamp8(r); g = clamp8(g); b = clamp8(b); }
    else { r &= 255; g &= 255; b &= 255; }
    uint32_t aa = (uint32_t)a & 255;
    if (d.fba) aa |= 0x80;
    uint32_t col = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | aa << 24;
    if (!write_a) col = (col & 0xFFFFFF) | (dc & 0xFF000000u);
    if (f16) {
        uint32_t c16 = c32to16(col);
        uint32_t m = c32to16(d.fbmsk) | ((d.fbmsk >> 31) << 15);
        write_px((int)d.fpsm, d.fbp, fbw, (uint32_t)x, (uint32_t)y, (c16 & ~m) | (dst & m));
    } else {
        write_px((int)d.fpsm, d.fbp, fbw, (uint32_t)x, (uint32_t)y, (col & ~d.fbmsk) | (dst & d.fbmsk));
    }
}

// ---- primitives ----
struct Pt { float x, y, z, r, g, b, a, u, v, q, f; };

Pt to_pt(const Draw& d, const Vtx& v) {
    Pt p;
    int ox = bits<int>(d.c->xyoffset, 0, 16), oy = bits<int>(d.c->xyoffset, 32, 16);
    p.x = (float)(v.x - ox) / 16.0f;
    p.y = (float)(v.y - oy) / 16.0f;
    p.z = (float)v.z;
    p.r = v.r; p.g = v.g; p.b = v.b; p.a = v.a;
    p.f = v.f;
    if (d.fst) { p.u = (float)v.u / 16.0f; p.v = (float)v.v / 16.0f; p.q = 1.0f; }
    else { p.u = v.s * (float)d.tex.w; p.v = v.t * (float)d.tex.h; p.q = v.q; }
    return p;
}

void tri(const Draw& d, Pt a, Pt b, Pt c, const Pt& flat) {
    float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0) return;
    if (area < 0) { std::swap(b, c); area = -area; }
    int minx = (int)std::ceil(std::min({a.x, b.x, c.x})), maxx = (int)std::ceil(std::max({a.x, b.x, c.x})) - 1;
    int miny = (int)std::ceil(std::min({a.y, b.y, c.y})), maxy = (int)std::ceil(std::max({a.y, b.y, c.y})) - 1;
    minx = std::max(minx, d.sx0); maxx = std::min(maxx, d.sx1);
    miny = std::max(miny, d.sy0); maxy = std::min(maxy, d.sy1);
    if (minx > maxx || miny > maxy) return;
    bool persp = d.tme && !d.fst;
    // attributes divided by q for perspective
    auto edge = [](const Pt& p, const Pt& q, float x, float y) { return (q.x - p.x) * (y - p.y) - (q.y - p.y) * (x - p.x); };
    // top-left rule: an edge owns its pixels if it's a top or left edge
    auto bias = [](const Pt& p, const Pt& q) { float dy = q.y - p.y, dx = q.x - p.x; return (dy < 0 || (dy == 0 && dx > 0)) ? 0.0f : -1e-4f; };
    float b0 = bias(b, c), b1 = bias(c, a), b2 = bias(a, b);
    float inv = 1.0f / area;
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            float px = (float)x, py = (float)y;
            float w0 = edge(b, c, px, py), w1 = edge(c, a, px, py), w2 = edge(a, b, px, py);
            if (w0 + b0 < 0 || w1 + b1 < 0 || w2 + b2 < 0) continue;
            w0 *= inv; w1 *= inv; w2 *= inv;
            int r, g, bb, al;
            if (d.iip) {
                r = (int)(a.r * w0 + b.r * w1 + c.r * w2);
                g = (int)(a.g * w0 + b.g * w1 + c.g * w2);
                bb = (int)(a.b * w0 + b.b * w1 + c.b * w2);
                al = (int)(a.a * w0 + b.a * w1 + c.a * w2);
            } else {
                r = (int)flat.r; g = (int)flat.g; bb = (int)flat.b; al = (int)flat.a;
            }
            double z = (double)a.z * w0 + (double)b.z * w1 + (double)c.z * w2;
            float u = 0, v = 0;
            if (d.tme) {
                if (persp) {
                    float q = a.q * w0 + b.q * w1 + c.q * w2;
                    float s = a.u * w0 + b.u * w1 + c.u * w2, t = a.v * w0 + b.v * w1 + c.v * w2;
                    if (q != 0) { u = s / q; v = t / q; }
                } else {
                    u = a.u * w0 + b.u * w1 + c.u * w2;
                    v = a.v * w0 + b.v * w1 + c.v * w2;
                }
            }
            int fog = (int)(a.f * w0 + b.f * w1 + c.f * w2);
            pixel(d, x, y, r, g, bb, al, (uint32_t)std::min(z, 4294967295.0), u, v, fog);
        }
    }
}

void sprite(const Draw& d, Pt a, Pt b) {
    if (a.x > b.x) std::swap(a.x, b.x), std::swap(a.u, b.u);
    if (a.y > b.y) std::swap(a.y, b.y), std::swap(a.v, b.v);
    int x0 = (int)std::ceil(a.x), x1 = (int)std::ceil(b.x) - 1, y0 = (int)std::ceil(a.y), y1 = (int)std::ceil(b.y) - 1;
    x0 = std::max(x0, d.sx0); x1 = std::min(x1, d.sx1);
    y0 = std::max(y0, d.sy0); y1 = std::min(y1, d.sy1);
    float du = (b.x - a.x) != 0 ? (b.u - a.u) / (b.x - a.x) : 0, dv = (b.y - a.y) != 0 ? (b.v - a.v) / (b.y - a.y) : 0;
    bool persp = d.tme && !d.fst;
    // a flat fill (clears): nothing read back, the same colour and depth everywhere - as pixel() would write them
    bool fmt_ok = d.fpsm == CT32 || d.fpsm == CT24 || d.fpsm == CT16 || d.fpsm == CT16S;
    if (!d.tme && !d.fge && !d.abe && !d.ate && !d.date && d.fbmsk == 0 && fmt_ok && (!d.zte || d.ztst == 1)) {
        int r = (int)b.r, g = (int)b.g, bl = (int)b.b;
        if (d.colclamp) { r = clamp8(r); g = clamp8(g); bl = clamp8(bl); } else { r &= 255; g &= 255; bl &= 255; }
        uint32_t aa = ((uint32_t)(int)b.a & 255) | (d.fba ? 0x80u : 0u);
        uint32_t col = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)bl << 16 | aa << 24;
        if (d.fpsm == CT16 || d.fpsm == CT16S) col = c32to16(col);
        uint32_t fbw = d.fbw ? d.fbw : 1, zf = d.zpsm;
        bool wz = d.zte && !d.zmsk;
        uint32_t z = (uint32_t)b.z, zmax = zf == Z32 ? 0xFFFFFFFFu : zf == Z24 ? 0xFFFFFF : 0xFFFF;
        if (z > zmax) z = zmax;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                if (wz) write_px((int)zf, d.zbp, fbw, (uint32_t)x, (uint32_t)y, z);
                write_px((int)d.fpsm, d.fbp, fbw, (uint32_t)x, (uint32_t)y, col);
            }
        return;
    }
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            float u = a.u + du * ((float)x - a.x), v = a.v + dv * ((float)y - a.y);
            if (persp && b.q != 0) { u /= b.q; v /= b.q; }
            pixel(d, x, y, (int)b.r, (int)b.g, (int)b.b, (int)b.a, (uint32_t)b.z, u, v, (int)b.f);
        }
}

void line(const Draw& d, const Pt& a, const Pt& b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    int n = (int)std::max(std::fabs(dx), std::fabs(dy));
    for (int i = 0; i <= n; ++i) {
        float t = n ? (float)i / (float)n : 0;
        const Pt& c = d.iip ? a : b;
        int r = d.iip ? (int)(a.r + (b.r - a.r) * t) : (int)c.r, g = d.iip ? (int)(a.g + (b.g - a.g) * t) : (int)c.g;
        int bb = d.iip ? (int)(a.b + (b.b - a.b) * t) : (int)c.b, al = d.iip ? (int)(a.a + (b.a - a.a) * t) : (int)c.a;
        float u = a.u + (b.u - a.u) * t, v = a.v + (b.v - a.v) * t;
        pixel(d, (int)std::lround(a.x + dx * t), (int)std::lround(a.y + dy * t), r, g, bb, al, (uint32_t)(a.z + (b.z - a.z) * t), u, v, (int)b.f);
    }
}

unsigned long g_prims = 0;
// speed: host time spent drawing, uploading images and presenting (microseconds), shown in the log every 5 seconds
uint64_t g_us_draw = 0, g_us_xfer = 0, g_us_present = 0;
inline uint64_t now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void kick(bool draw) {
    Vtx v;
    // the vertex from the current registers (XYZ* already stored x, y, z, f into g_vq slot)
    (void)v;
    int type = (int)(g_prim & 7);
    int need = type == 0 ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : 3;
    if (g_vn < need) return;
    if (draw) {
        uint64_t t0 = now_us();
        struct Timed { uint64_t t0; ~Timed() { g_us_draw += now_us() - t0; } } timed{t0};
        Draw d;
        setup(d);
        Pt p[3];
        for (int i = 0; i < need; ++i) p[i] = to_pt(d, g_vq[i]);
        g_prims++;
        switch (type) {
        case 0: pixel(d, (int)p[0].x, (int)p[0].y, (int)p[0].r, (int)p[0].g, (int)p[0].b, (int)p[0].a, (uint32_t)p[0].z, p[0].u / p[0].q, p[0].v / p[0].q, (int)p[0].f); break;
        case 1: case 2: line(d, p[0], p[1]); break;
        case 3: case 4: case 5: tri(d, p[0], p[1], p[2], p[2]); break;
        case 6: sprite(d, p[0], p[1]); break;
        }
    }
    // what stays queued for the next primitive
    switch (type) {
    case 0: case 1: case 3: case 6: g_vn = 0; break;
    case 2: g_vq[0] = g_vq[1]; g_vn = 1; break;
    case 4: g_vq[0] = g_vq[1]; g_vq[1] = g_vq[2]; g_vn = 2; break;
    case 5: g_vq[1] = g_vq[2]; g_vn = 2; break;
    }
}

void vertex(uint64_t xyz, uint32_t z, uint8_t f, bool draw) {
    if (g_vn >= 3) g_vn = 2;
    Vtx& v = g_vq[g_vn++];
    v.x = (int32_t)(xyz & 0xFFFF);
    v.y = (int32_t)((xyz >> 16) & 0xFFFF);
    v.z = z;
    v.f = f;
    v.r = (uint8_t)g_rgbaq; v.g = (uint8_t)(g_rgbaq >> 8); v.b = (uint8_t)(g_rgbaq >> 16); v.a = (uint8_t)(g_rgbaq >> 24);
    uint32_t sbits = (uint32_t)g_st, tbits = (uint32_t)(g_st >> 32);
    std::memcpy(&v.s, &sbits, 4);
    std::memcpy(&v.t, &tbits, 4);
    v.q = g_q;
    v.u = bits<uint32_t>(g_uv, 0, 14);
    v.v = bits<uint32_t>(g_uv, 16, 14);
    kick(draw);
}

// ---- transfers ----
int psm_bits(int psm);
std::vector<uint8_t> g_readback;   // local -> host: the pixels waiting to be read
size_t g_readback_at = 0;
void xfer_start(uint64_t dir) {
    uint32_t xdir = dir & 3;
    g_x.on = false;
    uint32_t sbp = bits<uint32_t>(g_bitbltbuf, 0, 14), sbw = bits<uint32_t>(g_bitbltbuf, 16, 6), spsm = bits<uint32_t>(g_bitbltbuf, 24, 6);
    uint32_t dbp = bits<uint32_t>(g_bitbltbuf, 32, 14), dbw = bits<uint32_t>(g_bitbltbuf, 48, 6), dpsm = bits<uint32_t>(g_bitbltbuf, 56, 6);
    uint32_t ssax = bits<uint32_t>(g_trxpos, 0, 11), ssay = bits<uint32_t>(g_trxpos, 16, 11), dsax = bits<uint32_t>(g_trxpos, 32, 11), dsay = bits<uint32_t>(g_trxpos, 48, 11);
    uint32_t w = bits<uint32_t>(g_trxreg, 0, 12), h = bits<uint32_t>(g_trxreg, 32, 12);
    if (xdir == 0) {
        g_x = Xfer{true, (int)dpsm, dbp, dbw ? dbw : 1, dsax, dsay, w, h, dsax, dsay, 0, 0};
    } else if (xdir == 2) {   // local -> local
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t v = read_px((int)spsm, sbp, sbw ? sbw : 1, (ssax + x) & 2047, (ssay + y) & 2047);
                write_px((int)dpsm, dbp, dbw ? dbw : 1, (dsax + x) & 2047, (dsay + y) & 2047, v);
            }
    } else if (xdir == 1) {   // local -> host: packed as it would be sent, read by the next VIF1 transfer to memory
        int bpp = psm_bits((int)spsm);
        g_readback.assign(((size_t)w * h * bpp + 7) / 8, 0);
        size_t bit = 0;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x, bit += bpp) {
                uint32_t v = read_px((int)spsm, sbp, sbw ? sbw : 1, (ssax + x) & 2047, (ssay + y) & 2047);
                for (int k = 0; k < bpp; k += 4) {
                    size_t b = bit + k;
                    g_readback[b >> 3] |= (uint8_t)(((v >> k) & 15) << (b & 4));
                }
            }
        g_readback_at = 0;
    }
}


int psm_bits(int psm) {
    switch (psm) {
    case CT32: case Z32: return 32;
    case CT24: case Z24: return 24;
    case CT16: case CT16S: case Z16: case Z16S: return 16;
    case T8: case T8H: return 8;
    default: return 4;
    }
}

void xfer_data(const uint8_t* p, size_t bytes) {
    if (!g_x.on) return;
    int bpp = psm_bits(g_x.psm);
    if (g_x.pend_bits == 0 && (bpp == 32 || bpp == 16 || bpp == 8)) {   // whole pixels: no bits left over between them
        size_t step = (size_t)bpp / 8, i = 0;
        for (; i + step <= bytes; i += step) {
            uint32_t v = 0;
            std::memcpy(&v, p + i, step);
            write_px(g_x.psm, g_x.bp, g_x.bw, g_x.x & 2047, g_x.y & 2047, v);
            if (++g_x.x >= g_x.x0 + g_x.w) { g_x.x = g_x.x0; if (++g_x.y >= g_x.y0 + g_x.h) { g_x.on = false; return; } }
        }
        p += i;
        bytes -= i;
    }
    for (size_t i = 0; i < bytes; ++i) {
        g_x.pend |= (uint64_t)p[i] << g_x.pend_bits;
        g_x.pend_bits += 8;
        while (g_x.pend_bits >= bpp) {
            uint32_t v = (uint32_t)(g_x.pend & ((1ull << bpp) - 1));
            g_x.pend >>= bpp;
            g_x.pend_bits -= bpp;
            if (g_x.y < g_x.y0 + g_x.h) write_px(g_x.psm, g_x.bp, g_x.bw, g_x.x & 2047, g_x.y & 2047, v);
            if (++g_x.x >= g_x.x0 + g_x.w) { g_x.x = g_x.x0; g_x.y++; }
            if (g_x.y >= g_x.y0 + g_x.h) { g_x.on = false; return; }
        }
    }
}

// ---- registers ----
void write_reg(int r, uint64_t v) {
    switch (r) {
    case 0x00: g_prim = v; g_vn = 0; break;
    case 0x01: g_rgbaq = v; { uint32_t q = (uint32_t)(v >> 32); std::memcpy(&g_q, &q, 4); } break;
    case 0x02: g_st = v; break;
    case 0x03: g_uv = v; break;
    case 0x04: vertex(v, (uint32_t)(v >> 32) & 0xFFFFFF, (uint8_t)(v >> 56), true); break;   // XYZF2
    case 0x05: vertex(v, (uint32_t)(v >> 32), 0, true); break;                                // XYZ2
    case 0x06: case 0x07: g_ctx[r - 6].tex0 = v; maybe_load_clut(v); break;
    case 0x08: case 0x09: g_ctx[r - 8].clamp = v; break;
    case 0x0A: g_fog = v; break;
    case 0x0C: vertex(v, (uint32_t)(v >> 32) & 0xFFFFFF, (uint8_t)(v >> 56), false); break;  // XYZF3
    case 0x0D: vertex(v, (uint32_t)(v >> 32), 0, false); break;                               // XYZ3
    case 0x14: case 0x15: g_ctx[r - 0x14].tex1 = v; break;
    case 0x16: case 0x17: {   // TEX2: the CLUT fields of TEX0
        uint64_t& t0 = g_ctx[r - 0x16].tex0;
        uint64_t mask = (0x3Full << 20) | (0x7FFFFFFFFull << 37);
        t0 = (t0 & ~mask) | (v & mask);
        maybe_load_clut(t0);
        break;
    }
    case 0x18: case 0x19: g_ctx[r - 0x18].xyoffset = v; break;
    case 0x1A: g_prmodecont = v; break;
    case 0x1B: g_prmode = v; break;
    case 0x1C: g_texclut = v; break;
    case 0x22: g_scanmsk = v; break;
    case 0x34: case 0x35: g_ctx[r - 0x34].miptbp1 = v; break;
    case 0x36: case 0x37: g_ctx[r - 0x36].miptbp2 = v; break;
    case 0x3B: g_texa = v; break;
    case 0x3D: g_fogcol = v; break;
    case 0x3F: break;   // TEXFLUSH
    case 0x40: case 0x41: g_ctx[r - 0x40].scissor = v; break;
    case 0x42: case 0x43: g_ctx[r - 0x42].alpha = v; break;
    case 0x44: g_dimx = v; break;
    case 0x45: g_dthe = v; break;
    case 0x46: g_colclamp = v; break;
    case 0x47: case 0x48: g_ctx[r - 0x47].test = v; break;
    case 0x49: g_pabe = v; break;
    case 0x4A: case 0x4B: g_ctx[r - 0x4A].fba = v; break;
    case 0x4C: case 0x4D: g_ctx[r - 0x4C].frame = v; break;
    case 0x4E: case 0x4F: g_ctx[r - 0x4E].zbuf = v; break;
    case 0x50: g_bitbltbuf = v; break;
    case 0x51: g_trxpos = v; break;
    case 0x52: g_trxreg = v; break;
    case 0x53: xfer_start(v); break;
    case 0x54: xfer_data((const uint8_t*)&v, 8); break;   // HWREG
    case 0x60:   // SIGNAL
        g_csr |= 1;
        if (!(g_imr & 0x100)) raise_intc(0);
        break;
    case 0x61:   // FINISH
        g_csr |= 2;
        if (!(g_imr & 0x200)) raise_intc(0);
        break;
    case 0x62: break;   // LABEL
    default: break;
    }
}

// ---- the GIF ----
struct GifPath {
    int left = 0;          // loops left in the current tag
    int nreg = 0, reg = 0;
    int flg = 0;
    uint64_t regs = 0;
    bool eop = false, active = false;
};
GifPath g_path[4];

} // namespace

size_t gs_readback(uint8_t* dst, size_t n) {
    size_t k = std::min(n, g_readback.size() - std::min(g_readback.size(), g_readback_at));
    if (k) std::memcpy(dst, g_readback.data() + g_readback_at, k);
    if (k < n) std::memset(dst + k, 0, n - k);
    g_readback_at += n;
    return k;
}

void gs_init_tables() {
    // 4-bit columns: rows 0-3 / 4-7 of a block, the rest the same plus 256 (the third and fourth columns)
    static const uint8_t base[8][8] = {{0, 8, 32, 40, 64, 72, 96, 104}, {16, 24, 48, 56, 80, 88, 112, 120},
                                       {65, 73, 97, 105, 1, 9, 33, 41}, {81, 89, 113, 121, 17, 25, 49, 57},
                                       {192, 200, 224, 232, 128, 136, 160, 168}, {208, 216, 240, 248, 144, 152, 176, 184},
                                       {129, 137, 161, 169, 193, 201, 225, 233}, {145, 153, 177, 185, 209, 217, 241, 249}};
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 32; ++x)
            ct4[y][x] = (uint16_t)(base[y & 7][x & 7] + 2 * (x >> 3) + (y >= 8 ? 256 : 0));
}

void gs_write_priv(uint32_t a, uint64_t v) {
    uint32_t o = (a >> 4) & 0x7F;
    if (a >= 0x12001000) {
        switch (a & 0xFF0) {
        case 0x000:   // CSR: writing 1 clears an event; RESET
            if (v & 0x200) { g_csr = 0; std::memset(g_path, 0, sizeof g_path); }
            g_csr &= ~(v & 0x1F);
            return;
        case 0x010: g_imr = v; return;
        case 0x040: return;   // BUSDIR
        case 0x080: return;   // SIGLBLID
        }
        return;
    }
    g_priv[o] = v;
}

uint64_t gs_read_priv(uint32_t a) {
    if (a >= 0x12001000) {
        if ((a & 0xFF0) == 0) return g_csr | (0x1Bull << 16) | (0x55ull << 24);   // revision / id
        if ((a & 0xFF0) == 0x10) return g_imr;
        return 0;
    }
    return g_priv[(a >> 4) & 0x7F];
}

void hw_vsync_gs(bool start) {
    if (start) { g_csr |= 8; g_csr ^= 0x2000; }   // VSINT, FIELD
}

size_t gif_packet(const uint8_t* qw, size_t nqw, int path) {
    GifPath& p = g_path[path & 3];
    size_t i = 0;
    while (i < nqw) {
        const uint8_t* q = qw + i * 16;
        if (p.left == 0) {
            if (p.eop && path == 1) { p.eop = false; return i; }
            uint64_t tag, regs;
            std::memcpy(&tag, q, 8);
            std::memcpy(&regs, q + 8, 8);
            i++;
            p.left = (int)(tag & 0x7FFF);
            p.eop = (tag >> 15) & 1;
            if ((tag >> 46) & 1) write_reg(0, (tag >> 47) & 0x7FF);
            p.flg = (int)((tag >> 58) & 3);
            p.nreg = (int)((tag >> 60) & 15);
            if (!p.nreg) p.nreg = 16;
            p.regs = regs;
            p.reg = 0;
            if (p.left == 0) {
                if (p.eop) { p.eop = false; if (path == 1) return i; }
                continue;
            }
            continue;
        }
        switch (p.flg) {
        case 0: {   // PACKED
            int r = (int)((p.regs >> (4 * p.reg)) & 15);
            uint64_t lo, hi;
            std::memcpy(&lo, q, 8);
            std::memcpy(&hi, q + 8, 8);
            switch (r) {
            case 0x0: write_reg(0, lo & 0x7FF); break;
            case 0x1: {   // RGBAQ: one byte from each word; Q from the last ST
                uint32_t w[4];
                std::memcpy(w, q, 16);
                uint32_t qb;
                std::memcpy(&qb, &g_q, 4);
                uint64_t v = (w[0] & 255) | (w[1] & 255) << 8 | (w[2] & 255) << 16 | (uint64_t)(w[3] & 255) << 24 | (uint64_t)qb << 32;
                g_rgbaq = v;
                break;
            }
            case 0x2: { g_st = lo; uint32_t qq = (uint32_t)hi; std::memcpy(&g_q, &qq, 4); break; }
            case 0x3: g_uv = (lo & 0x3FFF) | ((lo >> 32) & 0x3FFF) << 16; break;
            case 0x4: {   // XYZF2 (ADC: XYZF3)
                uint64_t xy = (lo & 0xFFFF) | ((lo >> 32) & 0xFFFF) << 16;
                uint32_t z = (uint32_t)(hi >> 4) & 0xFFFFFF;
                uint8_t f = (uint8_t)(hi >> 36);
                vertex(xy, z, f, !((hi >> 47) & 1));
                break;
            }
            case 0x5: {   // XYZ2 (ADC: XYZ3)
                uint64_t xy = (lo & 0xFFFF) | ((lo >> 32) & 0xFFFF) << 16;
                vertex(xy, (uint32_t)hi, 0, !((hi >> 47) & 1));
                break;
            }
            case 0xA: g_fog = (hi >> 36) & 255; break;
            case 0xE: write_reg((int)(hi & 0xFF), lo); break;   // A+D
            case 0xF: break;
            default: write_reg(r, lo); break;
            }
            if (++p.reg >= p.nreg) { p.reg = 0; p.left--; }
            i++;
            break;
        }
        case 1: {   // REGLIST: two 64-bit registers a quadword
            for (int h = 0; h < 2 && p.left > 0; ++h) {
                int r = (int)((p.regs >> (4 * p.reg)) & 15);
                uint64_t v;
                std::memcpy(&v, q + 8 * h, 8);
                if (r != 0xE && r != 0xF) write_reg(r, v);
                if (++p.reg >= p.nreg) { p.reg = 0; p.left--; }
            }
            i++;
            break;
        }
        default: {  // IMAGE
            size_t n = std::min<size_t>((size_t)p.left, nqw - i);
            { uint64_t t0 = now_us(); xfer_data(q, n * 16); g_us_xfer += now_us() - t0; }
            p.left -= (int)n;
            i += n;
            break;
        }
        }
        if (p.left == 0 && p.eop) {
            p.eop = false;
            if (path == 1) return i;
        }
    }
    return i;
}

void gif_transfer(const uint8_t* qw, size_t nqw, int path) {
    static bool inited = false;
    if (!inited) { gs_init_tables(); inited = true; }
    if (!VRAM) VRAM = (uint8_t*)calloc(1, 4 << 20);
    gif_packet(qw, nqw, path);
}

static void present_frame();
void gs_present() {
    uint64_t t0 = now_us();
    present_frame();
    g_us_present += now_us() - t0;
    // every 5 seconds (250 PAL vsyncs): the game's own frame rate (its display buffer flips) and where host time went
    static int vs = 0, flips = 0;
    static uint64_t last_fb = ~0ull, last_prims = 0;
    uint64_t fb = g_priv[(g_priv[0] & 2) ? 9 : 7];
    if (fb != last_fb) { flips++; last_fb = fb; }
    if (++vs == 250) {
        log("speed: %.1f game frames a second; GS each second: drawing %llu ms (%lu primitives), image uploads %llu ms, "
            "showing %llu ms", flips / 5.0, (unsigned long long)g_us_draw / 5000, (g_prims - last_prims) / 5,
            (unsigned long long)g_us_xfer / 5000, (unsigned long long)g_us_present / 5000);
        vs = flips = 0;
        last_prims = g_prims;
        g_us_draw = g_us_xfer = g_us_present = 0;
    }
}
static void present_frame() {
    if (!VRAM) VRAM = (uint8_t*)calloc(1, 4 << 20);
    static int frame = 0;
    frame++;
    uint64_t pmode = g_priv[0];
    int circ = (pmode & 2) ? 1 : (pmode & 1) ? 0 : -1;
    if (g_trace >= 1 && frame % 50 == 0)
        log("frame %d: %lu primitives so far, PMODE %llX DISPFB %llX/%llX FRAME %llX", frame, g_prims, (unsigned long long)pmode,
            (unsigned long long)g_priv[7], (unsigned long long)g_priv[9], (unsigned long long)g_ctx[0].frame);
    if (circ < 0 || !g_gs_host.frame) return;
    uint64_t dispfb = g_priv[circ ? 9 : 7], display = g_priv[circ ? 10 : 8];
    uint32_t fbp = bits<uint32_t>(dispfb, 0, 9) * 32, fbw = bits<uint32_t>(dispfb, 9, 6), psm = bits<uint32_t>(dispfb, 15, 5);
    uint32_t dbx = bits<uint32_t>(dispfb, 32, 11), dby = bits<uint32_t>(dispfb, 43, 11);
    uint32_t magh = bits<uint32_t>(display, 23, 4) + 1, magv = bits<uint32_t>(display, 27, 2) + 1;
    uint32_t dw = bits<uint32_t>(display, 32, 12) + 1, dh = bits<uint32_t>(display, 44, 11) + 1;
    int w = (int)(dw / magh), h = (int)(dh / magv);
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return;
    // interlaced, frame mode (FFMD 1): each field is a whole picture (every line of it), so the buffer is half the
    // display's height; field mode reads alternate lines of a full-height buffer
    if ((g_priv[2] & 1) && (g_priv[2] & 2) && h > 300) h /= 2;
    std::vector<uint32_t> img((size_t)w * h);
    int fmt = psm == 0 ? CT32 : psm == 1 ? CT24 : psm == 2 ? CT16 : CT16S;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t v = read_px(fmt, fbp, fbw ? fbw : 1, (dbx + (uint32_t)x) & 2047, (dby + (uint32_t)y) & 2047);
            if (fmt == CT16 || fmt == CT16S) v = c16to32(v, 0, 0x80, false);
            img[(size_t)y * w + x] = v | 0xFF000000u;
        }
    g_gs_host.frame(img.data(), w, h);
}

} // namespace ps2
