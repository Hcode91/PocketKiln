// PocketKiln PS3 runtime - a software RSX: keeps the NV4097 method state the FIFO writes and draws with it into
// guest memory (local memory at 0xC0000000 or IO-mapped main memory): vertex programs and fragment programs are
// interpreted, triangles rasterised with perspective-correct attributes, textures sampled (linear / swizzled /
// DXT), blending and depth tested. It is the reference renderer: slow, simple, and what the GPU path is checked
// against.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"
#include "rsx_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>
#include <zlib.h>

namespace ps3 {

uint32_t gcm_offset_to_ea(uint32_t off, uint32_t location);   // ppu_gcm.cpp: location 0 local, 1 main (io)

bool rsx_write_png(const std::string& path, uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch);
namespace rsx {

uint32_t reg[0x10000 / 4];          // method registers by (method >> 2)
uint32_t vp_ucode[512 * 4];         // transform program slots
uint32_t vp_load = 0;               // next word to write
float vp_const[468 * 4];
uint32_t vc_load = 0;
uint64_t vp_const_serial = 0;
uint64_t vp_ucode_serial = 0;       // goes up whenever vp_ucode is written
uint32_t vp_const_lo = ~0u, vp_const_hi = 0;   // the floats of vp_const written since the GL renderer last took them
V4 attr_const[16];                  // SET_VERTEX_DATA*_M (immediate attributes)
uint32_t prim = 0;                  // between BEGIN and END
std::vector<uint32_t> draw_first, draw_count;   // DRAW_ARRAYS ranges
std::vector<uint32_t> idx_first, idx_count;     // DRAW_INDEX_ARRAY ranges
std::vector<uint32_t> inline_data;              // INLINE_ARRAY words
uint64_t draws = 0, tris = 0;
// immediate mode: inside BEGIN_END with no arrays, writing attribute 0 (the position) sends a vertex with the
// current values of all of them (Bink's movies are drawn this way)
std::vector<ImmVtx> imm_verts;
void imm_attr_written(uint32_t i, bool last) {
    if (i == 0 && last && prim != 0) { ImmVtx v; memcpy(v.a, attr_const, sizeof v.a); imm_verts.push_back(v); }
}



// ---------------------------------------------------------------- memory
uint32_t ea_of(uint32_t off, uint32_t loc) { return gcm_offset_to_ea(off, loc); }

// ---------------------------------------------------------------- vertex program
struct VpState {
    V4 tmp[48], out[16];
    int addr[4] = {0, 0, 0, 0};
    V4 cc[2];
};

V4 swz(const V4& v, uint32_t s) {   // s: 8 bits, x at bits 6-7 .. w at 0-1
    V4 r;
    r.x = v[(s >> 6) & 3]; r.y = v[(s >> 4) & 3]; r.z = v[(s >> 2) & 3]; r.w = v[s & 3];
    return r;
}

V4 vp_src(VpState& st, const V4* in, uint32_t src, uint32_t d1, uint32_t d3, bool abs) {
    uint32_t type = src & 3;
    V4 v;
    switch (type) {
    case 1: v = st.tmp[(src >> 2) & 63]; break;
    case 2: v = in[(d1 >> 8) & 15]; break;
    case 3: {
        uint32_t ci = (d1 >> 12) & 1023;
        if (d3 & 2) ci += st.addr[0];
        if (ci < 468) memcpy(&v, &vp_const[ci * 4], 16);
        break;
    }
    default: break;
    }
    uint32_t s = ((src >> 8) & 3) | (((src >> 10) & 3) << 2) | (((src >> 12) & 3) << 4) | (((src >> 14) & 3) << 6);
    v = swz(v, s);
    if (abs) for (int i = 0; i < 4; ++i) v[i] = std::fabs(v[i]);
    if (src & (1 << 16)) for (int i = 0; i < 4; ++i) v[i] = -v[i];
    return v;
}

void run_vp(const V4* in, VpState& st) {
    uint32_t pc = R(0x1EA0);   // TRANSFORM_PROGRAM_START
    for (int i = 0; i < 16; ++i) st.out[i] = V4{0, 0, 0, 1};
    for (int steps = 0; steps < 512 && pc < 512; ++steps) {
        const uint32_t* d = &vp_ucode[pc * 4];
        uint32_t d0 = d[0], d1 = d[1], d2 = d[2], d3 = d[3];
        uint32_t src0 = ((d1 & 0xFF) << 9) | (d2 >> 23);
        uint32_t src1 = (d2 >> 6) & 0x1FFFF;
        uint32_t src2 = ((d2 & 0x3F) << 11) | (d3 >> 21);
        uint32_t vop = (d1 >> 22) & 31, sop = (d1 >> 27) & 31;
        V4 a = vp_src(st, in, src0, d1, d3, d0 & (1 << 21));
        V4 b = vp_src(st, in, src1, d1, d3, d0 & (1 << 22));
        V4 c = vp_src(st, in, src2, d1, d3, d0 & (1 << 23));
        bool sat = d0 & (1 << 26);
        auto write = [&](V4 r, bool vec, uint32_t mask) {
            if (sat) for (int i = 0; i < 4; ++i) r[i] = std::min(std::max(r[i], 0.0f), 1.0f);
            uint32_t tmpi = vec ? (d0 >> 15) & 63 : (d3 >> 7) & 63;   // dst_tmp / sca_dst_tmp
            uint32_t outi = (d3 >> 2) & 31;
            bool to_out = vec ? (d0 & (1u << 30)) != 0 : !(d0 & (1u << 30));
            for (int i = 0; i < 4; ++i) {
                if (!(mask & (8 >> i))) continue;
                if (tmpi != 63) st.tmp[tmpi][i] = r[i];
                if (to_out && outi != 31 && outi < 16) st.out[outi][i] = r[i];
            }
        };
        if (vop) {
            V4 r;
            switch (vop) {
            case 1: r = a; break;
            case 2: for (int i = 0; i < 4; ++i) r[i] = a[i] * b[i]; break;
            case 3: for (int i = 0; i < 4; ++i) r[i] = a[i] + c[i]; break;
            case 4: for (int i = 0; i < 4; ++i) r[i] = a[i] * b[i] + c[i]; break;
            case 5: r.x = r.y = r.z = r.w = a.x * b.x + a.y * b.y + a.z * b.z; break;
            case 6: r.x = r.y = r.z = r.w = a.x * b.x + a.y * b.y + a.z * b.z + b.w; break;
            case 7: r.x = r.y = r.z = r.w = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; break;
            case 8: r = V4{1, a.y * b.y, a.z, b.w}; break;
            case 9: for (int i = 0; i < 4; ++i) r[i] = std::min(a[i], b[i]); break;
            case 10: for (int i = 0; i < 4; ++i) r[i] = std::max(a[i], b[i]); break;
            case 11: for (int i = 0; i < 4; ++i) r[i] = a[i] < b[i] ? 1.f : 0.f; break;
            case 12: for (int i = 0; i < 4; ++i) r[i] = a[i] >= b[i] ? 1.f : 0.f; break;
            case 13: st.addr[0] = (int)std::floor(a.x); pc++; continue;   // ARL
            case 14: for (int i = 0; i < 4; ++i) r[i] = a[i] - std::floor(a[i]); break;
            case 15: for (int i = 0; i < 4; ++i) r[i] = std::floor(a[i]); break;
            case 16: for (int i = 0; i < 4; ++i) r[i] = a[i] == b[i] ? 1.f : 0.f; break;
            case 17: r = V4{0, 0, 0, 0}; break;
            case 18: for (int i = 0; i < 4; ++i) r[i] = a[i] > b[i] ? 1.f : 0.f; break;
            case 19: for (int i = 0; i < 4; ++i) r[i] = a[i] <= b[i] ? 1.f : 0.f; break;
            case 20: for (int i = 0; i < 4; ++i) r[i] = a[i] != b[i] ? 1.f : 0.f; break;
            case 21: r = V4{1, 1, 1, 1}; break;
            case 22: for (int i = 0; i < 4; ++i) r[i] = a[i] > 0 ? 1.f : a[i] < 0 ? -1.f : 0.f; break;
            default: r = a; break;
            }
            write(r, true, (d3 >> 13) & 15);
        }
        if (sop) {
            float x = c.x, v = 0;
            bool flow = false;
            switch (sop) {
            case 1: v = x; break;
            case 2: v = 1.f / x; break;
            case 3: v = std::min(std::max(1.f / x, 5.42101e-20f), 1.884467e19f); break;
            case 4: v = 1.f / std::sqrt(std::fabs(x)); break;
            case 5: case 14: v = std::exp2(x); break;
            case 6: case 13: v = std::log2(std::fabs(x)); break;
            case 7: {
                V4 l{1, std::max(c.x, 0.f), 0, 1};
                l.z = c.x > 0 ? std::pow(std::max(c.y, 0.f), std::min(std::max(c.w, -127.9961f), 127.9961f)) : 0;
                write(l, false, (d3 >> 17) & 15);
                flow = true;
                break;
            }
            case 15: v = std::sin(x); break;
            case 16: v = std::cos(x); break;
            default: flow = true; break;   // branches: straight-line code only
            }
            if (!flow) write(V4{v, v, v, v}, false, (d3 >> 17) & 15);
        }
        if (d3 & 1) break;   // end
        ++pc;
    }
}

// ---------------------------------------------------------------- fetch vertices
int attr_type_size(uint32_t type) {
    switch (type) { case 1: case 5: return 2; case 2: return 4; case 3: return 2; case 4: case 7: return 1; case 6: return 4; }
    return 4;
}
float half_to_float(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, f;
    if (e == 0) { if (!m) f = s << 31; else { float v = std::ldexp((float)m, -24); return s ? -v : v; } }
    else if (e == 31) f = (s << 31) | 0x7F800000 | (m << 13);
    else f = (s << 31) | ((e + 112) << 23) | (m << 13);
    return f32(f);
}

void fetch_vertex(uint32_t index, V4* in) {
    uint32_t base_off = R(0x1738), base_idx = R(0x173C);
    for (int a = 0; a < 16; ++a) {
        uint32_t fmt = R(0x1740 + 4 * a), off = R(0x1680 + 4 * a);
        uint32_t type = fmt & 15, size = (fmt >> 4) & 15, stride = (fmt >> 8) & 0xFF, freq = fmt >> 16;
        if (!size) { in[a] = attr_const[a]; continue; }
        uint32_t i = index;
        if (stride == 0) i = 0;
        else if (freq > 1) {
            uint32_t op = (R(0x1FC0) >> a) & 1;   // FREQUENCY_DIVIDER_OPERATION: 1 modulo, 0 divide
            i = op ? i % freq : i / freq;
        }
        uint32_t ea = ea_of((off & 0x7FFFFFFF) + base_off + (i + (stride ? base_idx : 0)) * stride, off >> 31);
        V4 v{0, 0, 0, 1};
        if (type == 6) {   // CMP: 11:11:10 signed normalised
            uint32_t w = r32(ea);
            auto sx = [](uint32_t x, int bits) { int32_t s = (int32_t)(x << (32 - bits)) >> (32 - bits); return (float)s / (float)((1 << (bits - 1)) - 1); };
            v.x = sx(w & 0x7FF, 11); v.y = sx((w >> 11) & 0x7FF, 11); v.z = sx(w >> 22, 10);
        } else {
            for (uint32_t k = 0; k < size && k < 4; ++k) {
                float f = 0;
                switch (type) {
                case 1: f = (float)(int16_t)r16(ea + 2 * k) / 32767.f; break;
                case 2: f = f32(r32(ea + 4 * k)); break;
                case 3: f = half_to_float(r16(ea + 2 * k)); break;
                case 4: f = PPUMEM[ea + k] / 255.f; break;
                case 5: f = (float)(int16_t)r16(ea + 2 * k); break;
                case 7: f = PPUMEM[ea + k]; break;
                }
                v[k] = f;
            }
            if (type == 4 && size == 4 && (fmt & 0)) {}
        }
        in[a] = v;
    }
}

// ---------------------------------------------------------------- textures

uint32_t morton(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    // the RSX swizzle: interleave x and y bits while both have bits left, then the rest of the longer one
    uint32_t off = 0, bit = 0;
    uint32_t lw = 0, lh = 0;
    while ((1u << lw) < w) ++lw;
    while ((1u << lh) < h) ++lh;
    uint32_t i = 0;
    while (lw || lh) {
        if (lw) { off |= ((x >> i) & 1) << bit++; --lw; }
        if (lh) { off |= ((y >> i) & 1) << bit++; --lh; }
        ++i;
    }
    return off;
}

uint32_t dxt_color(uint32_t ea, uint32_t x, uint32_t y, int kind) {
    uint32_t bx = x & 3, by = y & 3;
    uint32_t cblock = kind == 1 ? ea : ea + 8;
    uint16_t c0 = (uint16_t)(PPUMEM[cblock + 1] << 8 | PPUMEM[cblock]), c1 = (uint16_t)(PPUMEM[cblock + 3] << 8 | PPUMEM[cblock + 2]);
    uint32_t bits = PPUMEM[cblock + 4] | PPUMEM[cblock + 5] << 8 | PPUMEM[cblock + 6] << 16 | (uint32_t)PPUMEM[cblock + 7] << 24;
    auto ex = [](uint16_t c, int& r, int& g, int& b) { r = (c >> 11) * 255 / 31; g = ((c >> 5) & 63) * 255 / 63; b = (c & 31) * 255 / 31; };
    int r0, g0, b0, r1, g1, b1;
    ex(c0, r0, g0, b0); ex(c1, r1, g1, b1);
    uint32_t sel = (bits >> (2 * (by * 4 + bx))) & 3;
    int r, g, b, a = 255;
    if (c0 > c1 || kind != 1) {
        switch (sel) {
        case 0: r = r0; g = g0; b = b0; break;
        case 1: r = r1; g = g1; b = b1; break;
        case 2: r = (2 * r0 + r1) / 3; g = (2 * g0 + g1) / 3; b = (2 * b0 + b1) / 3; break;
        default: r = (r0 + 2 * r1) / 3; g = (g0 + 2 * g1) / 3; b = (b0 + 2 * b1) / 3; break;
        }
    } else {
        switch (sel) {
        case 0: r = r0; g = g0; b = b0; break;
        case 1: r = r1; g = g1; b = b1; break;
        case 2: r = (r0 + r1) / 2; g = (g0 + g1) / 2; b = (b0 + b1) / 2; break;
        default: r = g = b = 0; a = 0; break;
        }
    }
    if (kind == 3) {   // DXT2/3: explicit 4-bit alpha
        uint32_t ai = by * 4 + bx;
        uint8_t byte = PPUMEM[ea + ai / 2];
        a = ((ai & 1) ? byte >> 4 : byte & 15) * 17;
    } else if (kind == 5) {
        int a0 = PPUMEM[ea], a1 = PPUMEM[ea + 1];
        uint64_t ab = 0;
        for (int k = 0; k < 6; ++k) ab |= (uint64_t)PPUMEM[ea + 2 + k] << (8 * k);
        uint32_t s = (ab >> (3 * (by * 4 + bx))) & 7;
        if (s == 0) a = a0;
        else if (s == 1) a = a1;
        else if (a0 > a1) a = ((8 - s) * a0 + (s - 1) * a1) / 7;
        else if (s == 6) a = 0;
        else if (s == 7) a = 255;
        else a = ((6 - s) * a0 + (s - 1) * a1) / 5;
    }
    return (uint32_t)a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

V4 texel(const Tex& t, int x, int y) {
    auto wrapc = [](int v, uint32_t n, uint32_t mode) {
        if (mode == 1) { v %= (int)n; if (v < 0) v += n; return v; }   // wrap
        return std::min(std::max(v, 0), (int)n - 1);                     // clamp
    };
    x = wrapc(x, t.w, t.wrap_s);
    y = wrapc(y, t.h, t.wrap_t);
    uint32_t argb = 0;
    uint32_t f = t.fmt & ~0x60u;
    auto addr = [&](uint32_t bpp) {
        return t.linear ? t.ea + y * t.pitch + x * bpp : t.ea + morton(x, y, t.w, t.h) * bpp;
    };
    switch (f) {
    case 0x85: case 0x9E: argb = r32(addr(4)); if (f == 0x9E) argb |= 0xFF000000; break;
    case 0x81: { uint8_t v = PPUMEM[addr(1)]; argb = 0xFF000000 | v * 0x010101u; break; }
    case 0x84: { uint16_t v = r16(addr(2)); argb = 0xFF000000 | ((v >> 11) * 255 / 31) << 16 | (((v >> 5) & 63) * 255 / 63) << 8 | (v & 31) * 255 / 31; break; }
    case 0x82: case 0x9D: { uint16_t v = r16(addr(2)); argb = ((v & 0x8000) || f == 0x9D ? 0xFF000000 : 0) | (((v >> 10) & 31) * 255 / 31) << 16 | (((v >> 5) & 31) * 255 / 31) << 8 | (v & 31) * 255 / 31; break; }
    case 0x83: { uint16_t v = r16(addr(2)); argb = ((v >> 12) * 17) << 24 | (((v >> 8) & 15) * 17) << 16 | (((v >> 4) & 15) * 17) << 8 | (v & 15) * 17; break; }
    case 0x8B: { uint16_t v = r16(addr(2)); argb = 0xFF000000 | (v >> 8) << 8 | (v & 0xFF); break; }
    case 0x86: case 0x87: case 0x88: {
        uint32_t bw = (t.w + 3) / 4, bsz = f == 0x86 ? 8 : 16;
        uint32_t ea = t.ea + ((y / 4) * bw + (x / 4)) * bsz;
        argb = dxt_color(ea, x, y, f == 0x86 ? 1 : f == 0x87 ? 3 : 5);
        break;
    }
    case 0x95: { uint32_t v = r32(addr(4)); uint32_t y8 = v >> 24, x8 = (v >> 8) & 0xFF; argb = y8 << 24 | x8 << 16 | y8 << 8 | x8; break; }   // Y16_X16: A G = Y, R B = X
    case 0x94: { uint32_t x8 = r16(addr(2)) >> 8; argb = 0xFF000000 | x8 * 0x010101u; break; }                                        // X16
    case 0x97: { uint16_t v = r16(addr(2)); argb = (v & 1 ? 0xFF000000 : 0) | ((v >> 11) * 255 / 31) << 16 | (((v >> 6) & 31) * 255 / 31) << 8 | ((v >> 1) & 31) * 255 / 31; break; }   // R5G5B5A1
    case 0x9A: {   // W16Z16Y16X16 float
        uint32_t a = addr(8);
        return V4{half_to_float(r16(a)), half_to_float(r16(a + 2)), half_to_float(r16(a + 4)), half_to_float(r16(a + 6))};
    }
    case 0x9B: { uint32_t a = addr(16); return V4{f32(r32(a)), f32(r32(a + 4)), f32(r32(a + 8)), f32(r32(a + 12))}; }
    case 0x9C: { float v = f32(r32(addr(4))); return V4{v, v, v, v}; }
    default: argb = 0xFFFF00FF; break;
    }
    V4 c{((argb >> 16) & 0xFF) / 255.f, ((argb >> 8) & 0xFF) / 255.f, (argb & 0xFF) / 255.f, (argb >> 24) / 255.f};
    // remap (CONTROL1): which channel feeds each output (A R G B order, 2 bits each) and 0/1 overrides
    uint32_t rm = t.remap & 0xFFFF;
    if (rm != 0xAAE4 && rm) {
        float src[4] = {c.w, c.x, c.y, c.z};   // A R G B
        float o[4];
        for (int k = 0; k < 4; ++k) {
            uint32_t sel = (rm >> (2 * k)) & 3, op = (rm >> (8 + 2 * k)) & 3;
            o[k] = op == 0 ? 0.f : op == 1 ? 1.f : src[sel];
        }
        c = V4{o[1], o[2], o[3], o[0]};
    }
    return c;
}

Tex tex_state(int i) {
    Tex t;
    uint32_t b = 0x1A00 + 0x20 * i;
    uint32_t fmt = R(b + 4), ctl0 = R(b + 0xC), rect = R(b + 0x18), addr = R(b + 8);
    t.enabled = (ctl0 >> 31) & 1;
    t.fmt = (fmt >> 8) & 0xFF;
    t.linear = (t.fmt & 0x20) != 0;
    t.unnorm = (t.fmt & 0x40) != 0;
    t.cube = (fmt & 4) != 0;
    t.w = std::max(1u, rect >> 16);
    t.h = std::max(1u, rect & 0xFFFF);
    t.ea = ea_of(R(b), (fmt & 3) == 2 ? 1 : 0);
    t.pitch = R(0x1840 + 4 * i) & 0xFFFFF;   // TEXTURE_CONTROL3: pitch
    if (!t.pitch) t.pitch = t.w * 4;
    t.remap = R(b + 0x10);
    t.wrap_s = addr & 15;
    t.wrap_t = (addr >> 8) & 15;
    t.mips = std::max(1u, (fmt >> 16) & 15);
    return t;
}

V4 sample(int unit, V4 uv) {
    Tex t = tex_state(unit);
    if (!t.ea) return V4{0, 0, 0, 1};
    float u = t.unnorm ? uv.x : uv.x * t.w, v = t.unnorm ? uv.y : uv.y * t.h;
    // bilinear
    float fu = u - 0.5f, fv = v - 0.5f;
    int x0 = (int)std::floor(fu), y0 = (int)std::floor(fv);
    float ax = fu - x0, ay = fv - y0;
    V4 c00 = texel(t, x0, y0), c10 = texel(t, x0 + 1, y0), c01 = texel(t, x0, y0 + 1), c11 = texel(t, x0 + 1, y0 + 1);
    V4 r;
    for (int k = 0; k < 4; ++k) r[k] = (c00[k] * (1 - ax) + c10[k] * ax) * (1 - ay) + (c01[k] * (1 - ax) + c11[k] * ax) * ay;
    return r;
}

// ---------------------------------------------------------------- fragment program

inline uint32_t fpw(uint32_t ea) { uint32_t v = r32(ea); return (v << 16) | (v >> 16); }

FpProgram load_fp() {
    FpProgram p;
    uint32_t sp = R(0x8E4);
    uint32_t ea = ea_of(sp & ~3u, (sp & 3) == 2 ? 1 : 0);
    for (int i = 0; i < 4096; ++i) {
        uint32_t d0 = fpw(ea), d1 = fpw(ea + 4), d2 = fpw(ea + 8), d3 = fpw(ea + 12);
        p.w.insert(p.w.end(), {d0, d1, d2, d3});
        ea += 16;
        // an inline constant follows any instruction that reads one
        bool c = ((d1 & 3) == 2) || ((d2 & 3) == 2) || ((d3 & 3) == 2);
        if (c) {
            p.w.insert(p.w.end(), {fpw(ea), fpw(ea + 4), fpw(ea + 8), fpw(ea + 12)});
            ea += 16;
        }
        if (d0 & 1) break;
    }
    return p;
}

struct FpIn { V4 v[15]; };

static uint16_t float_to_half(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int e = (int)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFF;
    if (((x >> 23) & 0xFF) == 0xFF) return (uint16_t)(sign | 0x7C00 | (m ? 0x200 : 0));
    if (e >= 31) return (uint16_t)(sign | 0x7BFF);   // the RSX saturates halves rather than going to infinity
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign;
        m |= 0x800000;
        return (uint16_t)(sign | (m >> (14 - e)));
    }
    return (uint16_t)(sign | e << 10 | m >> 13);
}
// the half registers live inside the full ones: H2n is R n's x and y words (two halves each), H2n+1 its z and w
struct FpRegs {
    V4 r[48];
    V4 geth(uint32_t i) const {
        const V4& R = r[(i >> 1) % 48];
        uint32_t w0, w1;
        memcpy(&w0, &R.x + (i & 1) * 2, 4);
        memcpy(&w1, &R.x + (i & 1) * 2 + 1, 4);
        return V4{half_to_float(w0 & 0xFFFF), half_to_float(w0 >> 16), half_to_float(w1 & 0xFFFF), half_to_float(w1 >> 16)};
    }
    void seth(uint32_t i, int k, float v) {
        V4& R = r[(i >> 1) % 48];
        float& slot = R[(i & 1) * 2 + (k >> 1)];
        uint32_t w;
        memcpy(&w, &slot, 4);
        uint32_t hv = float_to_half(v);
        w = (k & 1) ? (w & 0xFFFF) | hv << 16 : (w & 0xFFFF0000u) | hv;
        memcpy(&slot, &w, 4);
    }
};

V4 run_fp(const FpProgram& p, const FpIn& in, bool& kill, V4* mrt = nullptr) {
    FpRegs regs;
    for (auto& v : regs.r) v = V4{};
    V4* r = regs.r;
    V4 cc[2] = {};
    kill = false;
    size_t i = 0;
    while (i + 4 <= p.w.size()) {
        uint32_t d0 = p.w[i], s0 = p.w[i + 1], s1 = p.w[i + 2], s2 = p.w[i + 3];
        bool has_c = ((s0 & 3) == 2) || ((s1 & 3) == 2) || ((s2 & 3) == 2);
        V4 cst;
        if (has_c && i + 8 <= p.w.size()) for (int k = 0; k < 4; ++k) cst[k] = f32(p.w[i + 4 + k]);
        uint32_t op = (d0 >> 24) & 63;   // OPDEST: end 0, dest 1-6, fp16 7, set_cond 8, mask 9-12, attr 13-16, tex 17-20, opcode 24-29, no_dest 30, saturate 31
        if (s1 >> 31) op |= 0x40;   // branch opcodes
        auto src = [&](uint32_t s, bool absb) {
            V4 v;
            uint32_t type = s & 3, idx = (s >> 2) & 63;
            bool half = (s >> 8) & 1;
            if (type == 0) v = half ? regs.geth(idx) : r[idx];
            else if (type == 1) { uint32_t a = (d0 >> 13) & 15; v = a < 15 ? in.v[a] : V4{}; }
            else if (type == 2) v = cst;
            uint32_t sw = (s >> 9) & 0xFF;
            V4 o;
            o.x = v[sw & 3]; o.y = v[(sw >> 2) & 3]; o.z = v[(sw >> 4) & 3]; o.w = v[(sw >> 6) & 3];
            if (absb) for (int k = 0; k < 4; ++k) o[k] = std::fabs(o[k]);
            if ((s >> 17) & 1) for (int k = 0; k < 4; ++k) o[k] = -o[k];
            return o;
        };
        V4 a = src(s0, (s0 >> 29) & 1), b = src(s1, (s1 >> 18) & 1), c = src(s2, (s2 >> 18) & 1);
        // execution condition (SRC0): lt 18, eq 19, gr 20, swizzle 21-28, which condition register 31
        bool c_lt = (s0 >> 18) & 1, c_eq = (s0 >> 19) & 1, c_gr = (s0 >> 20) & 1;
        bool always = c_lt && c_eq && c_gr;
        bool pass[4] = {true, true, true, true};
        if (!always) {
            const V4& cr = cc[(s0 >> 31) & 1];
            for (int k = 0; k < 4; ++k) {
                float v = cr[(s0 >> (21 + 2 * k)) & 3];
                pass[k] = (v < 0 && c_lt) || (v == 0 && c_eq) || (v > 0 && c_gr);
            }
        }
        auto cond_any = [&] { return pass[0] || pass[1] || pass[2] || pass[3]; };
        V4 res;
        bool write = true;
        switch (op) {
        case 0x00: write = false; break;
        case 0x01: res = a; break;
        case 0x02: for (int k = 0; k < 4; ++k) res[k] = a[k] * b[k]; break;
        case 0x03: for (int k = 0; k < 4; ++k) res[k] = a[k] + b[k]; break;
        case 0x04: for (int k = 0; k < 4; ++k) res[k] = a[k] * b[k] + c[k]; break;
        case 0x05: { float d = a.x * b.x + a.y * b.y + a.z * b.z; res = V4{d, d, d, d}; break; }
        case 0x06: { float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; res = V4{d, d, d, d}; break; }
        case 0x07: res = V4{1, a.y * b.y, a.z, b.w}; break;
        case 0x08: for (int k = 0; k < 4; ++k) res[k] = std::min(a[k], b[k]); break;
        case 0x09: for (int k = 0; k < 4; ++k) res[k] = std::max(a[k], b[k]); break;
        case 0x0A: for (int k = 0; k < 4; ++k) res[k] = a[k] < b[k]; break;
        case 0x0B: for (int k = 0; k < 4; ++k) res[k] = a[k] >= b[k]; break;
        case 0x0C: for (int k = 0; k < 4; ++k) res[k] = a[k] <= b[k]; break;
        case 0x0D: for (int k = 0; k < 4; ++k) res[k] = a[k] > b[k]; break;
        case 0x0E: for (int k = 0; k < 4; ++k) res[k] = a[k] != b[k]; break;
        case 0x0F: for (int k = 0; k < 4; ++k) res[k] = a[k] == b[k]; break;
        case 0x10: for (int k = 0; k < 4; ++k) res[k] = a[k] - std::floor(a[k]); break;
        case 0x11: for (int k = 0; k < 4; ++k) res[k] = std::floor(a[k]); break;
        case 0x12: write = false; if (cond_any()) kill = true; break;   // KIL: discard where the condition holds
        case 0x17: case 0x18: case 0x19: case 0x2F: case 0x31: {   // TEX TXP TXD TXL TXB
            V4 uv = a;
            if (op == 0x18 && uv.w != 0) { uv.x /= uv.w; uv.y /= uv.w; }
            res = sample((d0 >> 17) & 15, uv);
            break;
        }
        case 0x1A: { float v = 1.f / a.x; res = V4{v, v, v, v}; break; }
        case 0x1B: { float v = 1.f / std::sqrt(std::fabs(a.x)); res = V4{v, v, v, v}; break; }
        case 0x1C: { float v = std::exp2(a.x); res = V4{v, v, v, v}; break; }
        case 0x1D: { float v = std::log2(a.x); res = V4{v, v, v, v}; break; }
        case 0x1F: for (int k = 0; k < 4; ++k) res[k] = a[k] * b[k] + (1 - a[k]) * c[k]; break;   // LRP
        case 0x22: { float v = std::cos(a.x); res = V4{v, v, v, v}; break; }
        case 0x23: { float v = std::sin(a.x); res = V4{v, v, v, v}; break; }
        case 0x26: { float v = std::pow(a.x, b.x); res = V4{v, v, v, v}; break; }
        case 0x2E: { float d = a.x * b.x + a.y * b.y + c.z; res = V4{d, d, d, d}; break; }   // DP2A
        case 0x38: { float d = a.x * b.x + a.y * b.y; res = V4{d, d, d, d}; break; }
        case 0x39: { float l = 1.f / std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); res = V4{a.x * l, a.y * l, a.z * l, a.w}; break; }
        case 0x3A: for (int k = 0; k < 4; ++k) res[k] = a[k] / b.x; break;
        case 0x3B: { float s = 1.f / std::sqrt(b.x); for (int k = 0; k < 4; ++k) res[k] = a[k] * s; break; }
        case 0x15: case 0x16: res = V4{0, 0, 0, 0}; break;   // DDX DDY: no neighbours here
        default: write = false; break;
        }
        static const bool nan_trace = getenv("KILN_RSX_NAN") != nullptr;
        if (nan_trace && write) {   // desktop: the first instructions that turn numbers into NaN
            static std::atomic<int> left{20};
            bool rn = false, inn = false;
            for (int k = 0; k < 4; ++k) { rn |= std::isnan(res[k]); inn |= std::isnan(a[k]) || std::isnan(b[k]) || std::isnan(c[k]); }
            static std::atomic<bool> dumped{false};
            if (rn && !inn && !dumped.exchange(true)) {
                std::fprintf(stderr, "[rsx] NaN program (%zu words):", p.w.size());
                for (uint32_t w : p.w) std::fprintf(stderr, " %08X", w);
                std::fprintf(stderr, "\n");
            }
            if (rn && !inn && left-- > 0)
                std::fprintf(stderr, "[rsx] NaN from op %02X at word %zu (%08X %08X %08X %08X): a %g %g %g %g b %g %g %g %g c %g %g %g %g\n", op, i, d0, s0, s1, s2,
                             a.x, a.y, a.z, a.w, b.x, b.y, b.z, b.w, c.x, c.y, c.z, c.w);
        }
        if (write) {
            uint32_t scale = (s1 >> 28) & 7;
            static const float sc[8] = {1, 2, 4, 8, 1, 0.5f, 0.25f, 0.125f};
            for (int k = 0; k < 4; ++k) res[k] *= sc[scale];
            if ((d0 >> 31) & 1) for (int k = 0; k < 4; ++k) res[k] = std::min(std::max(res[k], 0.f), 1.f);
            if ((d0 >> 8) & 1)   // set_cond: the result also goes to the condition register (SRC0 bit 30 picks which)
                for (int k = 0; k < 4; ++k)
                    if (((d0 >> (9 + k)) & 1) && pass[k]) cc[(s0 >> 30) & 1][k] = res[k];
        }
        if (write && !((d0 >> 30) & 1)) {   // !no_dest
            uint32_t dst = (d0 >> 1) & 63;
            bool half = (d0 >> 7) & 1;
            for (int k = 0; k < 4; ++k)
                if (((d0 >> (9 + k)) & 1) && pass[k]) {
                    if (half) regs.seth(dst, k, res[k]);
                    else r[dst][k] = res[k];
                }
        }
        i += has_c ? 8 : 4;
        if (d0 & 1) break;
    }
    bool r32out = (R(0x1D60) & 0x40) != 0;   // SHADER_CONTROL: 32-bit output registers
    if (mrt) {   // more render targets: R0 R2 R3 R4, or H0 H4 H6 H8
        mrt[0] = r32out ? r[0] : regs.geth(0);
        mrt[1] = r32out ? r[2] : regs.geth(4);
        mrt[2] = r32out ? r[3] : regs.geth(6);
        mrt[3] = r32out ? r[4] : regs.geth(8);
    }
    return r32out ? r[0] : regs.geth(0);
}

// ---------------------------------------------------------------- surfaces and rasteriser
Surface surface() {
    Surface s;
    uint32_t f = R(0x208);
    s.fmt = f & 31;
    s.zfmt = (f >> 5) & 7;
    s.swizzled = ((f >> 8) & 15) == 2;
    uint32_t ch = R(0x200), cv = R(0x204);
    s.x = ch & 0xFFFF; s.w = ch >> 16;
    s.y = cv & 0xFFFF; s.h = cv >> 16;
    s.zpitch = R(0x22C);
    uint32_t zdma = R(0x198);
    s.depth_ea = ea_of(R(0x214), (zdma & 0xF) == 1 ? 1 : 0);
    // surface A: offset 0x210 pitch 0x20C dma 0x194; B: 0x218 0x21C 0x18C; C: 0x288 0x280 0x1B4; D: 0x28C 0x284 0x1B8
    static const uint32_t off_r[4] = {0x210, 0x218, 0x288, 0x28C}, pitch_r[4] = {0x20C, 0x21C, 0x280, 0x284}, dma_r[4] = {0x194, 0x18C, 0x1B4, 0x1B8};
    uint32_t t = R(0x220);
    int list[4], n = 0;
    switch (t) {
    case 0x01: list[n++] = 0; break;
    case 0x02: list[n++] = 1; break;
    case 0x13: list[n++] = 0; list[n++] = 1; break;
    case 0x17: list[n++] = 0; list[n++] = 1; list[n++] = 2; break;
    case 0x1F: list[n++] = 0; list[n++] = 1; list[n++] = 2; list[n++] = 3; break;
    default: break;   // 0: no colour output
    }
    for (int k = 0; k < n; ++k) {
        int sfc = list[k];
        s.target_ea[k] = ea_of(R(off_r[sfc]), (R(dma_r[sfc]) & 0xF) == 1 ? 1 : 0);
        s.target_pitch[k] = R(pitch_r[sfc]);
        s.target_out[k] = t == 0x02 ? 0 : k;   // a lone B gets output 0; with MRT, A B C D take outputs 0 1 2 3
    }
    s.ntargets = n;
    s.color_ea = n ? s.target_ea[0] : ea_of(R(0x210), (R(0x194) & 0xF) == 1 ? 1 : 0);
    s.pitch = n ? s.target_pitch[0] : R(0x20C);
    return s;
}

inline uint32_t pack_color(const V4& c, uint32_t fmt) {
    auto b = [](float v) { return (uint32_t)(std::min(std::max(v, 0.f), 1.f) * 255.f + 0.5f); };
    if (fmt == 14 || fmt == 15 || fmt == 16) return b(c.w) << 24 | b(c.z) << 16 | b(c.y) << 8 | b(c.x);   // A8B8G8R8
    return b(c.w) << 24 | b(c.x) << 16 | b(c.y) << 8 | b(c.z);
}
inline V4 unpack_color(uint32_t p, uint32_t fmt) {
    if (fmt == 14 || fmt == 15 || fmt == 16)
        return V4{(p & 0xFF) / 255.f, ((p >> 8) & 0xFF) / 255.f, ((p >> 16) & 0xFF) / 255.f, (p >> 24) / 255.f};
    return V4{((p >> 16) & 0xFF) / 255.f, ((p >> 8) & 0xFF) / 255.f, (p & 0xFF) / 255.f, (p >> 24) / 255.f};
}

float blend_factor(uint32_t f, const V4& s, const V4& d, const V4& k, int ch, bool alpha) {
    (void)alpha;
    switch (f) {
    case 0: return 0;
    case 1: return 1;
    case 0x300: return s[ch];
    case 0x301: return 1 - s[ch];
    case 0x302: return s.w;
    case 0x303: return 1 - s.w;
    case 0x304: return d.w;
    case 0x305: return 1 - d.w;
    case 0x306: return d[ch];
    case 0x307: return 1 - d[ch];
    case 0x308: return ch == 3 ? 1 : std::min(s.w, 1 - d.w);
    case 0x8001: return k[ch];
    case 0x8002: return 1 - k[ch];
    case 0x8003: return k.w;
    case 0x8004: return 1 - k.w;
    }
    return 1;
}

bool depth_pass(uint32_t func, float z, float stored) {
    switch (func) {
    case 0x200: return false;
    case 0x201: return z < stored;
    case 0x202: return z == stored;
    case 0x203: return z <= stored;
    case 0x204: return z > stored;
    case 0x205: return z != stored;
    case 0x206: return z >= stored;
    }
    return true;
}

static std::string hex8(uint32_t v) { char b[16]; snprintf(b, sizeof b, "%08X", v); return b; }
static int dbg_draws = -1;
static uint64_t dbg_pixels = 0, dbg_zfail = 0, dbg_kill = 0, dbg_afail = 0, dbg_written = 0;
static V4 dbg_last;
struct Vtx { V4 pos; V4 out[16]; };

void raster_clipped(const Vtx& v0, const Vtx& v1, const Vtx& v2, const FpProgram& fp, const Surface& s);
// clip against the plane w = eps first (anything behind the eye), keeping every output attribute interpolated
void raster_triangle(const Vtx& v0, const Vtx& v1, const Vtx& v2, const FpProgram& fp, const Surface& s) {
    const float eps = 1e-5f;
    const Vtx* in[3] = {&v0, &v1, &v2};
    int behind = 0;
    for (auto* v : in) behind += !(v->pos.w > eps);
    if (behind == 0) { raster_clipped(v0, v1, v2, fp, s); return; }
    if (behind == 3) return;
    Vtx out[4];
    int n = 0;
    for (int i = 0; i < 3; ++i) {
        const Vtx& a = *in[i];
        const Vtx& b = *in[(i + 1) % 3];
        bool ain = a.pos.w > eps, bin = b.pos.w > eps;
        if (ain) out[n++] = a;
        if (ain != bin) {
            float t = (eps - a.pos.w) / (b.pos.w - a.pos.w);
            Vtx& m = out[n++];
            for (int k = 0; k < 4; ++k) m.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * t;
            for (int o = 0; o < 16; ++o)
                for (int k = 0; k < 4; ++k) m.out[o][k] = a.out[o][k] + (b.out[o][k] - a.out[o][k]) * t;
        }
    }
    for (int i = 1; i + 1 < n; ++i) raster_clipped(out[0], out[i], out[i + 1], fp, s);
}
void raster_clipped(const Vtx& v0, const Vtx& v1, const Vtx& v2, const FpProgram& fp, const Surface& s) {
    float vs[4], vo[4];
    for (int k = 0; k < 4; ++k) { vs[k] = f32(R(0xA30 + 4 * k)); vo[k] = f32(R(0xA20 + 4 * k)); }
    struct P { float x, y, z, iw; const Vtx* v; } p[3];
    const Vtx* vv[3] = {&v0, &v1, &v2};
    for (int i = 0; i < 3; ++i) {
        const V4& c = vv[i]->pos;
        if (!(c.w > 0)) return;
        float iw = 1.f / c.w;
        p[i] = {c.x * iw * vs[0] + vo[0], c.y * iw * vs[1] + vo[1], c.z * iw * vs[2] + vo[2], iw, vv[i]};
    }
    float area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y);
    if (std::fabs(area) < 1e-8f) return;
    // facing: counter-clockwise as seen with y going up the screen (here y grows down the surface, so that's area < 0);
    // checked on inFAMOUS, whose city only lights fully this way round
    bool ccw = area < 0;
    bool is_front = (R(0x1834) == 0x900) ? !ccw : ccw;   // FRONT_FACE: CW 0x900, CCW 0x901
    if (R(0x183C)) {   // cull: GL_FRONT 0x404, GL_BACK 0x405, both 0x408
        uint32_t face = R(0x1830);
        if ((face == 0x405 && !is_front) || (face == 0x404 && is_front) || face == 0x408) return;
    }
    int minx = (int)std::floor(std::min({p[0].x, p[1].x, p[2].x})), maxx = (int)std::ceil(std::max({p[0].x, p[1].x, p[2].x}));
    int miny = (int)std::floor(std::min({p[0].y, p[1].y, p[2].y})), maxy = (int)std::ceil(std::max({p[0].y, p[1].y, p[2].y}));
    uint32_t sch = R(0x8C0), scv = R(0x8C4);
    int cx0 = std::max<int>(s.x, sch & 0xFFFF), cx1 = std::min<int>(s.x + s.w, (sch & 0xFFFF) + (sch >> 16));
    int cy0 = std::max<int>(s.y, scv & 0xFFFF), cy1 = std::min<int>(s.y + s.h, (scv & 0xFFFF) + (scv >> 16));
    if (!(sch >> 16)) { cx0 = s.x; cx1 = s.x + s.w; }
    if (!(scv >> 16)) { cy0 = s.y; cy1 = s.y + s.h; }
    minx = std::max(minx, cx0); maxx = std::min(maxx, cx1 - 1);
    miny = std::max(miny, cy0); maxy = std::min(maxy, cy1 - 1);
    if (minx > maxx || miny > maxy) return;
    ++tris;
    bool depth_test = R(0xA74), depth_write = R(0xA70);
    uint32_t depth_func = R(0xA6C);
    bool blend = R(0x310) & 1;
    uint32_t sf = R(0x314), df = R(0x318), eq = R(0x320);
    V4 kc = unpack_color(R(0x31C), 0);
    uint32_t cmask = R(0x324);   // A R G B bytes
    bool alpha_test = R(0x304);
    uint32_t alpha_func = R(0x308);
    float alpha_ref = (R(0x30C) & 0xFF) / 255.f;
    uint32_t outmask = R(0x1FF4);
    bool color_on = (R(0x220) & 0xF) != 0;
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((p[1].x - px) * (p[2].y - py) - (p[2].x - px) * (p[1].y - py)) / area;
            float w1 = ((p[2].x - px) * (p[0].y - py) - (p[0].x - px) * (p[2].y - py)) / area;
            float w2 = 1 - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float z = w0 * p[0].z + w1 * p[1].z + w2 * p[2].z;
            z = std::min(std::max(z, 0.f), 1.f);   // depth is clamped to the depth range (ZMIN_MAX_CONTROL; skies sit just past far)
            // depth (24-bit fixed in a 32-bit word, top 24 bits)
            uint32_t za = s.depth_ea + y * s.zpitch + x * 4;
            if (depth_test && s.zpitch) {
                float stored = (r32(za) >> 8) / 16777215.f;
                if (!depth_pass(depth_func, z, stored)) { ++dbg_zfail; continue; }
            }
            float iw = w0 * p[0].iw + w1 * p[1].iw + w2 * p[2].iw;
            float b0 = w0 * p[0].iw / iw, b1 = w1 * p[1].iw / iw, b2 = w2 * p[2].iw / iw;
            FpIn in;
            in.v[0] = V4{px, py, z, iw};
            in.v[14] = is_front ? V4{1, 1, 1, 1} : V4{-1, -1, -1, -1};   // ssa: which side faces the viewer
            auto interp = [&](int o) {
                V4 r;
                for (int k = 0; k < 4; ++k) r[k] = b0 * p[0].v->out[o][k] + b1 * p[1].v->out[o][k] + b2 * p[2].v->out[o][k];
                return r;
            };
            in.v[1] = interp(1);
            in.v[2] = interp(2);
            in.v[3] = interp(5);
            for (int t = 0; t < 8; ++t) in.v[4 + t] = interp(7 + t);
            (void)outmask;
            bool kill;
            V4 outs[4];
            V4 col = run_fp(fp, in, kill, outs);
            if (kill) { ++dbg_kill; continue; }
            ++dbg_pixels;
            dbg_last = col;
            if (alpha_test) {
                float a = col.w;
                bool pass = depth_pass(alpha_func, a, alpha_ref) || alpha_func == 0x207;
                if (!pass) { ++dbg_afail; continue; }
            }
            for (int tgt = 0; color_on && tgt < s.ntargets; ++tgt) {
                if (!s.target_pitch[tgt]) continue;
                const V4& src = outs[s.target_out[tgt]];
                uint32_t ca = s.target_ea[tgt] + y * s.target_pitch[tgt] + x * 4;
                V4 out = src;
                if (blend) {
                    V4 d = unpack_color(r32(ca), s.fmt);
                    for (int k = 0; k < 4; ++k) {
                        bool al = k == 3;
                        uint32_t sfk = al ? sf >> 16 : sf & 0xFFFF, dfk = al ? df >> 16 : df & 0xFFFF, e = al ? eq >> 16 : eq & 0xFFFF;
                        float S = src[k] * blend_factor(sfk, src, d, kc, k, al), D = d[k] * blend_factor(dfk, src, d, kc, k, al);
                        switch (e) {
                        case 0x800A: out[k] = S - D; break;
                        case 0x800B: out[k] = D - S; break;
                        case 0x8007: out[k] = std::min(src[k], d[k]); break;
                        case 0x8008: out[k] = std::max(src[k], d[k]); break;
                        default: out[k] = S + D; break;
                        }
                    }
                }
                uint32_t nv = pack_color(out, s.fmt), ov = r32(ca), m = 0;
                if (cmask & 0x01000000) m |= 0xFF000000;   // A
                if (cmask & 0x00010000) m |= 0x00FF0000;   // R
                if (cmask & 0x00000100) m |= 0x0000FF00;   // G
                if (cmask & 0x00000001) m |= 0x000000FF;   // B
                if (s.fmt == 14 || s.fmt == 15 || s.fmt == 16) m = (m & 0xFF00FF00) | ((m >> 16) & 0xFF) | ((m & 0xFF) << 16);
                w32(ca, (nv & m) | (ov & ~m));
                ++dbg_written;
            }
            if (depth_write && s.zpitch) {
                uint32_t zi = (uint32_t)(std::min(std::max(z, 0.f), 1.f) * 16777215.f);
                w32(za, (zi << 8) | (r32(za) & 0xFF));
            }
        }
    }
}

void draw(const std::vector<uint32_t>& indices, const std::vector<ImmVtx>* imm = nullptr) {
    dbg_zfail = dbg_kill = dbg_afail = dbg_written = 0;
    Surface s = surface();
    static uint64_t dbg_skip = 0;   // KILN_RSX_LOG=count[,skip]: log `count` draws after the first `skip`
    if (dbg_draws < 0) {
        const char* e = getenv("KILN_RSX_LOG");
        dbg_draws = e ? atoi(e) : 0;
        if (e && strchr(e, ',')) dbg_skip = strtoull(strchr(e, ',') + 1, nullptr, 10);
    }
    if (!s.w || !s.h || s.swizzled) {
        static const bool surf_list = getenv("KILN_RSX_SURFLIST") != nullptr;
        static std::set<uint64_t> seen_skip;
        if (surf_list && seen_skip.insert((uint64_t)s.color_ea << 32 | s.w << 1 | s.swizzled).second)
            std::fprintf(stderr, "[rsx] skipped target at draw %llu: colour %08X %ux%u fmt %u%s (surface regs %08X %08X)\n", (unsigned long long)draws,
                         s.color_ea, s.w, s.h, s.fmt, s.swizzled ? " swizzled" : "", R(0x208), R(0x200));
        if (dbg_draws > 0 && draws >= dbg_skip) { --dbg_draws; std::fprintf(stderr, "[rsx] draw skipped: surface %ux%u%s\n", s.w, s.h, s.swizzled ? " swizzled" : ""); }
        ++draws;
        return;
    }
    FpProgram fp = load_fp();
    std::vector<Vtx> verts(indices.size());
    for (size_t i = 0; i < indices.size(); ++i) {
        V4 in[16];
        if (imm) memcpy(in, (*imm)[i].a, sizeof in);
        else fetch_vertex(indices[i], in);
        VpState st;
        run_vp(in, st);
        verts[i].pos = st.out[0];
        memcpy(verts[i].out, st.out, sizeof st.out);
    }
    auto tri = [&](size_t a, size_t b, size_t c) { raster_triangle(verts[a], verts[b], verts[c], fp, s); };
    size_t n = verts.size();
    switch (prim) {
    case 5: for (size_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2); break;
    case 6: for (size_t i = 0; i + 2 < n; ++i) (i & 1) ? tri(i + 1, i, i + 2) : tri(i, i + 1, i + 2); break;
    case 7: case 10: for (size_t i = 1; i + 1 < n; ++i) tri(0, i, i + 1); break;
    case 8: for (size_t i = 0; i + 3 < n; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break;
    case 9: for (size_t i = 0; i + 3 < n; i += 2) { tri(i, i + 1, i + 3); tri(i, i + 3, i + 2); } break;
    default: break;   // points and lines: not drawn yet
    }
    static const bool surf_list = getenv("KILN_RSX_SURFLIST") != nullptr;
    if (surf_list) {   // desktop: each render target the game draws to, once, with its colour mask and FP output setting
        static std::set<uint64_t> seen;
        uint64_t key = (uint64_t)s.color_ea << 32 | s.fmt << 24 | (R(0x324) ? 1u << 20 : 0) | (s.w & 0xFFFF);
        if (seen.insert(key).second)
            std::fprintf(stderr, "[rsx] new target at draw %llu: colour %08X %ux%u fmt %u pitch %u, z %08X zfmt %u, cmask %08X, shader ctrl %08X, mrt %08X\n",
                         (unsigned long long)draws, s.color_ea, s.w, s.h, s.fmt, s.pitch, s.depth_ea, s.zfmt, R(0x324), R(0x1D60), R(0x220));
    }
    static const char* surf_filter = getenv("KILN_RSX_LOG_SURF");   // only draws to colour surfaces at or above this address
    static const uint64_t big = getenv("KILN_RSX_LOG_BIG") ? strtoull(getenv("KILN_RSX_LOG_BIG"), nullptr, 10) : 0;   // only draws covering this many pixels
    bool big_ok = !big || dbg_zfail + dbg_kill + dbg_afail + dbg_written >= big;
    static const char* tex_filter = getenv("KILN_RSX_LOG_TEX");   // only draws sampling a texture at one of these addresses
    bool tex_ok = !tex_filter;
    if (tex_filter && dbg_draws > 0 && draws >= dbg_skip)
        for (int u = 0; u < 16 && !tex_ok; ++u) { Tex t = tex_state(u); tex_ok = t.enabled && t.ea != s.color_ea && strstr(tex_filter, hex8(t.ea).c_str()); }
    if (dbg_draws > 0 && draws >= dbg_skip && tex_ok && big_ok && (!surf_filter || strstr(surf_filter, hex8(s.color_ea).c_str()))) {
        --dbg_draws;
        std::fprintf(stderr, "[rsx] draw %llu: blend %u %08X/%08X eq %08X, prim %u, %zu verts, surface %08X %ux%u+%u+%u fmt %u pitch %u%s, z %08X; tris now %llu, "
                     "pixels %llu, last colour %.3f %.3f %.3f %.3f; pos0 %.2f %.2f %.2f %.2f; cmask %08X ctrl %08X tex0 %08X/%08X fmt %08X; vp %.1f %.1f %.1f %.1f z %.2f %.2f scissor %08X %08X cull %u/%X depth %u/%X\n",
                     (unsigned long long)draws, R(0x310) & 1, R(0x314), R(0x318), R(0x320), prim, verts.size(), s.color_ea, s.w, s.h, s.x, s.y, s.fmt, s.pitch, s.swizzled ? " swz" : "",
                     s.depth_ea, (unsigned long long)tris, (unsigned long long)dbg_pixels, dbg_last.x, dbg_last.y, dbg_last.z, dbg_last.w,
                     n ? verts[0].pos.x : 0, n ? verts[0].pos.y : 0, n ? verts[0].pos.z : 0, n ? verts[0].pos.w : 0, R(0x324), R(0x220),
                     R(0x1A00), R(0x1A04), R(0x1A04 + 4), f32(R(0xA30)), f32(R(0xA34)), f32(R(0xA20)), f32(R(0xA24)), f32(R(0xA38)), f32(R(0xA28)),
                     R(0x8C0), R(0x8C4), R(0x183C), R(0x1830), R(0xA74), R(0xA6C));
        std::fprintf(stderr, "[rsx]   fp at %08X (shader ctrl %08X), %zu words\n", R(0x8E4), R(0x1D60), fp.w.size());
        std::fprintf(stderr, "[rsx]   z-failed %llu, killed %llu, alpha-failed %llu, written %llu\n", (unsigned long long)dbg_zfail,
                     (unsigned long long)dbg_kill, (unsigned long long)dbg_afail, (unsigned long long)dbg_written);
        dbg_pixels = 0;
        static const bool brief = getenv("KILN_RSX_LOG_BRIEF") != nullptr;
        for (int u = 0; u < 4 && !brief; ++u) {
            Tex t = tex_state(u);
            if (!t.enabled) continue;
            uint32_t nz = 0;
            for (uint32_t k = 0; k < 4096; k += 4) nz += r32(t.ea + k) != 0;
            V4 c = texel(t, t.w / 2, t.h / 2);
            std::fprintf(stderr, "[rsx]   tex%d ea %08X %ux%u fmt %02X%s pitch %u remap %08X: %u/1024 non-zero words, centre %.2f %.2f %.2f %.2f\n", u, t.ea,
                         t.w, t.h, t.fmt, t.linear ? " linear" : "", t.pitch, t.remap, nz, c.x, c.y, c.z, c.w);
        }
        if (!brief) {
        std::fprintf(stderr, "[rsx]   fp %zu words:", fp.w.size());
        for (size_t k = 0; k < fp.w.size() && k < 512; ++k) std::fprintf(stderr, " %08X", fp.w[k]);
        std::fprintf(stderr, "\n[rsx]   v0 outs:");
        for (int o = 0; o < 16 && n; ++o) std::fprintf(stderr, " [%d] %.2f %.2f %.2f %.2f", o, verts[0].out[o].x, verts[0].out[o].y, verts[0].out[o].z, verts[0].out[o].w);
        std::fprintf(stderr, "\n");
        }
    }
    ++draws;
    static const char* dump_at = getenv("KILN_RSX_DUMP_AT");   // desktop: draw:ea[,draw:ea...] writes the 1280x720 surface after that draw
    if (dump_at)
        for (const char* q = dump_at; *q;) {
            uint64_t at = strtoull(q, (char**)&q, 10);
            uint32_t ea = *q == ':' ? strtoul(q + 1, (char**)&q, 16) : 0;
            if (at + 1 == draws && ea) {
                char nm[64];
                snprintf(nm, sizeof nm, "/tmp/ps3/after%llu_%08X.png", (unsigned long long)at, ea);
                rsx_write_png(nm, ea, 1280, 720, 5120);
            }
            if (*q == ',') ++q; else break;
        }
}

void flush_draw() {
    if (rsx_gl_active()) {   // the GPU draws it; restarts stay in the list (the strips start again there)
        // the usual draw (arrays in memory, a dense range of vertices) from what the GL renderer keeps of it
        if (imm_verts.empty() && (!draw_first.empty() || !idx_first.empty()) && rsx_gl_draw_kept()) {
            ++draws;
            draw_first.clear(); draw_count.clear(); idx_first.clear(); idx_count.clear(); inline_data.clear();
            return;
        }
        std::vector<uint32_t> idx;
        // (a draw comes in pieces of up to 256 vertices, whatever the primitive: a piece that starts where the last one ended
        // goes on with it, in the middle of a triangle too)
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
                    uint32_t j = idx_first[k] + i;
                    uint32_t v = u16 ? r16(ea + 2 * j) : r32(ea + 4 * j);
                    idx.push_back(restart && v == rindex ? RSX_RESTART : v);
                }
            }
        }
        if (!idx.empty()) rsx_gl_draw(idx, nullptr);
        else if (!imm_verts.empty()) rsx_gl_draw({}, &imm_verts);
        if (!idx.empty() || !imm_verts.empty()) ++draws;
        imm_verts.clear();
        draw_first.clear(); draw_count.clear(); idx_first.clear(); idx_count.clear(); inline_data.clear();
        return;
    }
    std::vector<uint32_t> idx;
    for (size_t k = 0; k < draw_first.size(); ++k)
        for (uint32_t i = 0; i < draw_count[k]; ++i) idx.push_back(draw_first[k] + i);
    if (!idx_first.empty()) {
        uint32_t ia = R(0x181C), id = R(0x1820);
        uint32_t ea = ea_of(ia, id & 1 ? 1 : 0);
        bool u16 = ((id >> 4) & 15) == 1;
        bool restart = R(0x1DAC) & 1;
        uint32_t rindex = R(0x1DB0);
        for (size_t k = 0; k < idx_first.size(); ++k)
            for (uint32_t i = 0; i < idx_count[k]; ++i) {
                uint32_t j = idx_first[k] + i;
                uint32_t v = u16 ? r16(ea + 2 * j) : r32(ea + 4 * j);
                if (restart && v == rindex) continue;
                idx.push_back(v);
            }
    }
    if (!idx.empty()) draw(idx);
    else if (!imm_verts.empty()) {   // immediate mode
        std::vector<uint32_t> seq(imm_verts.size());
        for (size_t i = 0; i < seq.size(); ++i) seq[i] = (uint32_t)i;
        draw(seq, &imm_verts);
    }
    imm_verts.clear();
    draw_first.clear(); draw_count.clear(); idx_first.clear(); idx_count.clear(); inline_data.clear();
}

void clear_surface(uint32_t mask) {
    if (rsx_gl_active()) { rsx_gl_clear(mask); return; }
    Surface s = surface();
    if (dbg_draws > 0 && draws >= 1) {
        static uint64_t skip = 0;
        if (!skip) { const char* e = getenv("KILN_RSX_LOG"); skip = e && strchr(e, ',') ? strtoull(strchr(e, ',') + 1, nullptr, 10) : 1; }
        if (draws >= skip) std::fprintf(stderr, "[rsx] clear %02X at draw %llu: colour %08X %ux%u value %08X, z %08X\n", mask, (unsigned long long)draws, s.color_ea, s.w, s.h, R(0x1D90), s.depth_ea);
    }
    if (!s.w || !s.h) return;
    uint32_t chz = R(0x1D98), cvt = R(0x1D9C);
    uint32_t x0 = chz & 0xFFFF, w = chz >> 16, y0 = cvt & 0xFFFF, h = cvt >> 16;
    if (!w) { x0 = s.x; w = s.w; }
    if (!h) { y0 = s.y; h = s.h; }
    if (mask & 0xF0 && s.pitch && !s.swizzled) {
        uint32_t c = R(0x1D90);   // A8R8G8B8
        if (s.fmt == 14 || s.fmt == 15 || s.fmt == 16) c = (c & 0xFF00FF00) | ((c >> 16) & 0xFF) | ((c & 0xFF) << 16);
        uint32_t m = (mask & 0x80 ? 0xFF000000 : 0) | (mask & 0x10 ? 0x00FF0000 : 0) | (mask & 0x20 ? 0x0000FF00 : 0) | (mask & 0x40 ? 0x000000FF : 0);
        for (int tgt = 0; tgt < std::max(1, s.ntargets); ++tgt) {
            uint32_t base = s.ntargets ? s.target_ea[tgt] : s.color_ea, pitch = s.ntargets ? s.target_pitch[tgt] : s.pitch;
            if (!pitch) continue;
            for (uint32_t y = y0; y < y0 + h; ++y)
                for (uint32_t x = x0; x < x0 + w; ++x) {
                    uint32_t a = base + y * pitch + x * 4;
                    w32(a, (c & m) | (r32(a) & ~m));
                }
        }
    }
    if (mask & 3 && s.zpitch) {
        uint32_t zv = R(0x1D8C);
        for (uint32_t y = y0; y < y0 + h; ++y)
            for (uint32_t x = x0; x < x0 + w; ++x) {
                uint32_t a = s.depth_ea + y * s.zpitch + x * 4;
                uint32_t o = r32(a);
                w32(a, ((mask & 1) ? zv & 0xFFFFFF00 : o & 0xFFFFFF00) | ((mask & 2) ? zv & 0xFF : o & 0xFF));
            }
    }
}

}  // namespace rsx
using namespace rsx;

namespace rsx { uint64_t state_serial = 1; }
// the registers a run of draws may change and still be drawn in one go (rsx_gl.cpp's Batch): where the arrays and
// indices are, the draw commands themselves, programs and their constants (looked at with each draw), textures, semaphores
static bool draw_register(uint32_t m) {
    return (m >= 0x1680 && m < 0x16C0) || (m >= 0x1710 && m < 0x1780) || (m >= 0x1800 && m < 0x1830) || (m >= 0x1840 && m < 0x1880)
        || (m >= 0x1A00 && m < 0x1C00) || (m >= 0x1D60 && m < 0x1D78) || m == 0x1DAC || m == 0x1DB0 || m == 0x1E9C || m == 0x1EA0
        || m == 0x1EFC || m == 0x1FC0 || (m >= 0x1F00 && m < 0x1F80) || (m >= 0xB80 && m < 0xC00) || m == 0x8E4 || m < 0x100;
}
void rsx_method(uint32_t m, uint32_t arg) {
    if (m >= 0x10000) return;
    if (reg[m >> 2] != arg) {
        reg[m >> 2] = arg;
        if (!draw_register(m)) ++state_serial;
    }
    if (m >= 0xB80 && m < 0xC00) {   // TRANSFORM_PROGRAM
        if (vp_load < 512 * 4) { vp_ucode[vp_load++] = arg; ++vp_ucode_serial; }
        return;
    }
    if (m >= 0x1F00 && m < 0x1F80) {   // TRANSFORM_CONSTANT
        if (vc_load < 468 * 4) {
            vp_const_lo = std::min(vp_const_lo, vc_load); vp_const_hi = std::max(vp_const_hi, vc_load);
            memcpy(&vp_const[vc_load++], &arg, 4); ++vp_const_serial;
        }
        return;
    }
    if (m >= 0x1C00 && m < 0x1D00) {   // VERTEX_DATA4F_M
        uint32_t i = (m - 0x1C00) / 16, k = ((m - 0x1C00) / 4) & 3;
        attr_const[i][k] = f32(arg);
        imm_attr_written(i, k == 3);
        return;
    }
    if (m >= 0x1880 && m < 0x1900) {   // VERTEX_DATA2F_M
        uint32_t i = (m - 0x1880) / 8, k = ((m - 0x1880) / 4) & 1;
        attr_const[i][k] = f32(arg);
        if (k == 1) { attr_const[i].z = 0; attr_const[i].w = 1; }
        imm_attr_written(i, k == 1);
        return;
    }
    if (m >= 0x1500 && m < 0x1600) {   // VERTEX_DATA3F_M (16 bytes apart, 3 used)
        uint32_t i = (m - 0x1500) / 16, k = ((m - 0x1500) / 4) & 3;
        if (k < 3) attr_const[i][k] = f32(arg);
        if (k == 2) { attr_const[i].w = 1; imm_attr_written(i, true); }
        return;
    }
    if (m >= 0x1E40 && m < 0x1E80) {   // VERTEX_DATA1F_M
        uint32_t i = (m - 0x1E40) / 4;
        attr_const[i] = V4{f32(arg), 0, 0, 1};
        imm_attr_written(i, true);
        return;
    }
    if (m >= 0x1940 && m < 0x1980) {   // VERTEX_DATA4UB_M
        uint32_t i = (m - 0x1940) / 4;
        attr_const[i] = V4{(arg & 0xFF) / 255.f, ((arg >> 8) & 0xFF) / 255.f, ((arg >> 16) & 0xFF) / 255.f, (arg >> 24) / 255.f};
        imm_attr_written(i, true);
        return;
    }
    switch (m) {
    case 0x1E9C: vp_load = arg * 4; break;           // TRANSFORM_PROGRAM_LOAD
    case 0x1EFC: vc_load = arg * 4; break;           // TRANSFORM_CONSTANT_LOAD
    case 0x1808:                                      // SET_BEGIN_END
        if (arg) { prim = arg; draw_first.clear(); draw_count.clear(); idx_first.clear(); idx_count.clear(); imm_verts.clear(); }
        else { flush_draw(); prim = 0; }
        break;
    case 0x1814: draw_first.push_back(arg & 0xFFFFFF); draw_count.push_back((arg >> 24) + 1); break;
    case 0x1824: idx_first.push_back(arg & 0xFFFFFF); idx_count.push_back((arg >> 24) + 1); break;
    case 0x1D94: clear_surface(arg); break;
    }
}

uint64_t rsx_draw_count() { return draws; }
uint64_t rsx_tri_count() { return tris; }

// write the display buffer to a PNG (desktop checks of what the game shows)
bool rsx_write_png(const std::string& path, uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch) {
    std::vector<uint8_t> gl;   // drawn by the GPU: what it drew, laid out as in memory
    const uint8_t* src = PPUMEM;
    uint32_t base = ea;
    if (rsx_gl_read(ea, w, h, pitch, gl)) { src = gl.data(); base = 0; }
    auto r32 = [&](uint32_t a) { return (uint32_t)src[a] << 24 | src[a + 1] << 16 | src[a + 2] << 8 | src[a + 3]; };
    ea = base;
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t p = r32(ea + y * pitch + x * 4);   // X8R8G8B8
            raw.push_back((p >> 16) & 0xFF);
            raw.push_back((p >> 8) & 0xFF);
            raw.push_back(p & 0xFF);
        }
    }
    uLongf zlen = compressBound(raw.size());
    std::vector<uint8_t> z(zlen);
    compress2(z.data(), &zlen, raw.data(), raw.size(), 6);
    z.resize(zlen);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    auto be = [](uint32_t v, uint8_t* o) { o[0] = v >> 24; o[1] = v >> 16; o[2] = v >> 8; o[3] = v; };
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        uint8_t len[4];
        be((uint32_t)data.size(), len);
        fwrite(len, 1, 4, f);
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), data.begin(), data.end());
        fwrite(td.data(), 1, td.size(), f);
        uint8_t crc[4];
        be((uint32_t)crc32(0, td.data(), (uInt)td.size()), crc);
        fwrite(crc, 1, 4, f);
    };
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr(13);
    be(w, &ihdr[0]); be(h, &ihdr[4]);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
    return true;
}

}  // namespace ps3
