// PocketKiln PS2 runtime - what the GS's two renderers share (gs.cpp: software; gs_gl.cpp: OpenGL ES): the memory
// layouts of each pixel format, the decoded drawing state, and the calls the GIF side makes to the GPU renderer.
// SPDX-License-Identifier: MIT
#pragma once
#include "ee_internal.h"

#include <algorithm>
#include <cstring>

namespace ps2 {

extern uint8_t* GS_VRAM;   // 4 MB

enum Psm {
    CT32 = 0x00, CT24 = 0x01, CT16 = 0x02, CT16S = 0x0A, T8 = 0x13, T4 = 0x14, T8H = 0x1B, T4HL = 0x24, T4HH = 0x2C,
    Z32 = 0x30, Z24 = 0x31, Z16 = 0x32, Z16S = 0x3A,
};

// ---- the memory layouts (page / block / column arrangement of each format) ----
inline const uint8_t bt32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
inline const uint8_t btz32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
inline const uint8_t bt16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
inline const uint8_t bt16s[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
inline const uint8_t btz16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
inline const uint8_t btz16s[8][4] = {{8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}, {24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}};
inline const uint8_t ct32[8][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}, {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
                            {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47}, {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
inline const uint8_t ct16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59}, {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91}, {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123}, {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
inline const uint8_t ct8[16][16] = {
    {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
    {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23}, {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
    {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86}, {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
    {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119}, {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
    {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182}, {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
    {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151}, {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
    {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214}, {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
    {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247}, {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}};
inline uint16_t ct4[16][32];   // built from the 8-bit columns' pattern (see init)

// a format's page and block shapes (all powers of two: shifts and masks below)
struct Layout { int pw, ph, bw, bh, bpp; const uint8_t* bt; int btw; int pws, phs, bws, bhs; };
constexpr int lg2(int v) { return v <= 1 ? 0 : 1 + lg2(v / 2); }
constexpr Layout mk(int pw, int ph, int bw, int bh, int bpp, const uint8_t* bt, int btw) {
    return {pw, ph, bw, bh, bpp, bt, btw, lg2(pw), lg2(ph), lg2(bw), lg2(bh)};
}
inline const Layout L_CT32 = mk(64, 32, 8, 8, 32, &bt32[0][0], 8), L_Z32 = mk(64, 32, 8, 8, 32, &btz32[0][0], 8),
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
inline const LayoutTable g_layouts;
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

inline uint32_t read_px(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
    uint32_t e = elem(psm, bp, bw, x, y);
    switch (psm) {
    case CT32: case Z32: { uint32_t v; std::memcpy(&v, GS_VRAM + e * 4, 4); return v; }
    case CT24: case Z24: { uint32_t v; std::memcpy(&v, GS_VRAM + e * 4, 4); return v & 0xFFFFFF; }
    case CT16: case CT16S: case Z16: case Z16S: { uint16_t v; std::memcpy(&v, GS_VRAM + e * 2, 2); return v; }
    case T8: return GS_VRAM[e];
    case T4: return (GS_VRAM[e >> 1] >> ((e & 1) * 4)) & 15;
    case T8H: return GS_VRAM[e * 4 + 3];
    case T4HL: return GS_VRAM[e * 4 + 3] & 15;
    case T4HH: return GS_VRAM[e * 4 + 3] >> 4;
    }
    return 0;
}

inline void write_px(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
    uint32_t e = elem(psm, bp, bw, x, y);
    switch (psm) {
    case CT32: case Z32: std::memcpy(GS_VRAM + e * 4, &v, 4); return;
    case CT24: case Z24: { uint32_t o; std::memcpy(&o, GS_VRAM + e * 4, 4); o = (o & 0xFF000000u) | (v & 0xFFFFFF); std::memcpy(GS_VRAM + e * 4, &o, 4); return; }
    case CT16: case CT16S: case Z16: case Z16S: { uint16_t h = (uint16_t)v; std::memcpy(GS_VRAM + e * 2, &h, 2); return; }
    case T8: GS_VRAM[e] = (uint8_t)v; return;
    case T4: { uint8_t& b = GS_VRAM[e >> 1]; b = (e & 1) ? (uint8_t)((b & 0x0F) | (v << 4)) : (uint8_t)((b & 0xF0) | (v & 15)); return; }
    case T8H: GS_VRAM[e * 4 + 3] = (uint8_t)v; return;
    case T4HL: GS_VRAM[e * 4 + 3] = (uint8_t)((GS_VRAM[e * 4 + 3] & 0xF0) | (v & 15)); return;
    case T4HH: GS_VRAM[e * 4 + 3] = (uint8_t)((GS_VRAM[e * 4 + 3] & 0x0F) | (v << 4)); return;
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


template <typename T> T bits(uint64_t v, int lo, int n) { return (T)((v >> lo) & ((1ull << n) - 1)); }

// ---- drawing state ----
struct Ctx {
    uint64_t tex0 = 0, tex1 = 0, clamp = 0, xyoffset = 0, scissor = 0, alpha = 0, test = 0, fba = 0, frame = 0, zbuf = 0, miptbp1 = 0, miptbp2 = 0;
};

// an image transfer (host -> local)
struct Xfer { bool on = false; int psm = 0; uint32_t bp = 0, bw = 0, x0 = 0, y0 = 0, w = 0, h = 0, x = 0, y = 0; uint64_t pend = 0; int pend_bits = 0; };


struct Tex {
    uint32_t tbp, tbw, psm, w, h, tcc, tfx, csa, cpsm;
    uint32_t wms, wmt, minu, maxu, minv, maxv;
    uint32_t ta0, ta1;
    bool aem, bilinear;
};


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


inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

struct Pt { float x, y, z, r, g, b, a, u, v, q, f; };


int psm_bits(int psm);
bool xfer_put(Xfer& x, const uint8_t* p, size_t bytes);          // pixels into the memory; false once it's complete
void clut_load(uint64_t tex0, uint64_t texa, uint64_t texclut, uint32_t* clut);
struct Shown { uint32_t fbp, fbw, x, y; int psm, w, h; };        // the display circuit's picture

// ---- the GPU renderer (gs_gl.cpp), on a thread of its own ----
bool gpu_on();                                                   // started at the first call, if the host has GL
void gpu_prim(int type, const Draw& d, const Pt* p, bool fresh);   // fresh: [d] isn't the last one's
void gpu_clut(uint64_t tex0, uint64_t texa, uint64_t texclut);
void gpu_xfer_begin(const Xfer& x);
void gpu_xfer_data(const uint8_t* p, size_t n);
void gpu_copy(int spsm, uint32_t sbp, uint32_t sbw, uint32_t sx, uint32_t sy, int dpsm, uint32_t dbp, uint32_t dbw,
              uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);
bool gpu_read_small(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* out);   // up to 64 pixels of a depth buffer, without waiting
void gpu_read(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);   // brings it into GS_VRAM, all done before
void gpu_state(uint32_t* clut);                                  // GS_VRAM and the CLUT as they are now (recordings)
void gpu_show(const Shown& s);
void gpu_stats(char* out, size_t n);                             // for the speed line, since the last call

} // namespace ps2
