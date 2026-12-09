// PocketKiln runtime - the parts of D3DX9 (d3dx9_43.dll) the game uses.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"
#include "rt_d3d9.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../../third_party/stb/stb_image.h"

#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

// ------------------------------------------------------------------ constant tables
struct CConst {
    std::string name;
    uint16_t regset = 0, reg = 0, count = 0;
    uint16_t cls = 0, type = 0, rows = 0, cols = 0, elems = 0;
    uint32_t name_ptr = 0;     // guest string
    uint32_t default_ptr = 0;  // guest pointer into the CTAB copy
};
struct CTable {
    bool pixel = false;
    uint32_t buf = 0, size = 0;    // guest copy of the CTAB block
    uint32_t creator = 0, version = 0;
    std::vector<CConst> consts;
};
static ComClass c_ctab{"ID3DXConstantTable", {}};
static constexpr uint32_t HBASE = 0xFF000000u;

static CTable* ct(uint32_t obj) { return (CTable*)com_host(obj); }

static int find_const(CTable* t, uint32_t h) {
    if (h >= HBASE && h < HBASE + t->consts.size()) return (int)(h - HBASE);
    if (h && h < 0xF0000000u) {
        std::string n = gstr(h, 256);
        for (size_t k = 0; k < t->consts.size(); ++k) if (t->consts[k].name == n) return (int)k;
    }
    return -1;
}

static void D3DXGetShaderConstantTable(KCpu* c) {
    uint32_t fn = A(0), out = A(1);
    uint32_t ver = rd32(fn);
    CTable* t = new CTable();
    t->pixel = (ver >> 16) == 0xFFFF;
    // locate the CTAB comment
    for (uint32_t p = fn + 4; p < fn + 4 * 65536;) {
        uint32_t tok = rd32(p);
        if (tok == 0x0000FFFF) break;
        if ((tok & 0xFFFF) == 0xFFFE) {
            uint32_t len = (tok >> 16) & 0x7FFF;
            if (len >= 1 && rd32(p + 4) == 0x42415443u) { // 'CTAB'
                uint32_t base = p + 8;
                uint32_t size = (len - 1) * 4;
                t->buf = galloc(size, true);
                t->size = size;
                memcpy(KMEM + t->buf, KMEM + base, size);
                uint32_t b = t->buf;
                t->creator = b + rd32(b + 4);
                t->version = rd32(b + 8);
                uint32_t n = rd32(b + 12), info = b + rd32(b + 16);
                for (uint32_t k = 0; k < n; ++k) {
                    uint32_t ci = info + 20 * k;
                    CConst cc;
                    cc.name_ptr = b + rd32(ci);
                    cc.name = gstr(cc.name_ptr, 256);
                    cc.regset = rd16(ci + 4); cc.reg = rd16(ci + 6); cc.count = rd16(ci + 8);
                    uint32_t ti = b + rd32(ci + 12);
                    cc.cls = rd16(ti); cc.type = rd16(ti + 2); cc.rows = rd16(ti + 4); cc.cols = rd16(ti + 6); cc.elems = rd16(ti + 8);
                    uint32_t dv = rd32(ci + 16);
                    cc.default_ptr = dv ? b + dv : 0;
                    t->consts.push_back(cc);
                }
                break;
            }
            p += 4 + 4 * len;
            continue;
        }
        break;
    }
    wr32(out, com_new(c_ctab, t));
    ret(c, 2, 0);
}

static void CT_GetBufferPointer(KCpu* c) { ret(c, 1, ct(A(0))->buf); }
static void CT_GetBufferSize(KCpu* c) { ret(c, 1, ct(A(0))->size); }
static void CT_GetDesc(KCpu* c) {
    CTable* t = ct(A(0));
    wr32(A(1), t->creator); wr32(A(1) + 4, t->version); wr32(A(1) + 8, (uint32_t)t->consts.size());
    ret(c, 2, 0);
}
static void CT_GetConstantDesc(KCpu* c) {
    CTable* t = ct(A(0));
    int i = find_const(t, A(1));
    uint32_t p = A(2);
    if (i < 0) { ret(c, 4, 0x8876086Cu); return; }
    const CConst& k = t->consts[i];
    if (p) {
        wr32(p, k.name_ptr); wr32(p + 4, k.regset); wr32(p + 8, k.reg); wr32(p + 12, k.count);
        wr32(p + 16, k.cls); wr32(p + 20, k.type); wr32(p + 24, k.rows); wr32(p + 28, k.cols);
        wr32(p + 32, k.elems); wr32(p + 36, 0); wr32(p + 40, 4u * k.rows * k.cols * std::max<uint16_t>(1, k.elems));
        wr32(p + 44, k.default_ptr);
    }
    if (A(3)) wr32(A(3), 1);
    ret(c, 4, 0);
}
static void CT_GetSamplerIndex(KCpu* c) {
    CTable* t = ct(A(0));
    int i = find_const(t, A(1));
    ret(c, 2, i >= 0 ? t->consts[i].reg : 0xFFFFFFFFu);
}
static void CT_GetConstant(KCpu* c) {
    CTable* t = ct(A(0));
    uint32_t idx = A(2);
    ret(c, 3, A(1) == 0 && idx < t->consts.size() ? HBASE + idx : 0);
}
static void CT_GetConstantByName(KCpu* c) {
    CTable* t = ct(A(0));
    std::string n = gstr(A(2), 256);
    uint32_t h = 0;
    for (size_t k = 0; k < t->consts.size(); ++k) if (t->consts[k].name == n) { h = HBASE + (uint32_t)k; break; }
    ret(c, 3, h);
}
static void CT_GetConstantElement(KCpu* c) { ret(c, 3, A(1)); }

// write `n` floats as the constant's registers (respecting class)
static void put_floats(CTable* t, uint32_t dev, const CConst& k, const float* v, uint32_t n, bool transpose_matrix) {
    Device* d = d3d9_device_from(dev);
    if (k.regset == 0 || k.regset == 1) { // bool / int registers
        std::vector<int32_t> vals(std::max<uint32_t>(n, 4), 0);
        for (uint32_t i = 0; i < n; ++i) vals[i] = (int32_t)v[i];
        if (k.regset == 0) d3d9_set_constants(d, t->pixel, 2, k.reg, vals.data(), std::min<uint32_t>(n, k.count));
        else {
            std::vector<int32_t> r(4 * k.count, 0);
            for (uint32_t i = 0; i < n && i < r.size(); ++i) r[i] = vals[i];
            d3d9_set_constants(d, t->pixel, 1, k.reg, r.data(), k.count);
        }
        return;
    }
    if (k.regset != 2) return;
    std::vector<float> regs(4 * k.count, 0.0f);
    if (k.cls == 2 || k.cls == 3) {
        // matrices: v holds row-major 4x4s
        uint32_t rows = k.rows ? k.rows : 4, cols = k.cols ? k.cols : 4;
        uint32_t per = k.cls == 3 ? cols : rows; // registers per element
        uint32_t nm = std::max<uint32_t>(1, n / 16);
        for (uint32_t m = 0; m < nm; ++m) {
            const float* M = v + 16 * m;
            for (uint32_t r = 0; r < per; ++r) {
                uint32_t reg = m * per + r;
                if (reg >= k.count) break;
                for (uint32_t col = 0; col < 4; ++col) {
                    bool columns = (k.cls == 3) != transpose_matrix;
                    regs[4 * reg + col] = columns ? M[col * 4 + r] : M[r * 4 + col];
                }
            }
        }
    } else if (k.cls == 1) {
        uint32_t cols = k.cols ? k.cols : 4;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t reg = i / cols, comp = i % cols;
            if (reg < k.count) regs[4 * reg + comp] = v[i];
        }
    } else {
        for (uint32_t i = 0; i < n && i < k.count; ++i) regs[4 * i] = v[i];
    }
    d3d9_set_constants(d, t->pixel, 0, k.reg, regs.data(), k.count);
}

static std::vector<float> read_floats(uint32_t p, uint32_t n) {
    std::vector<float> v(n);
    memcpy(v.data(), KMEM + p, 4 * n);
    return v;
}

static void CT_SetDefaults(KCpu* c) {
    CTable* t = ct(A(0));
    for (auto& k : t->consts)
        if (k.default_ptr && k.regset == 2) {
            auto v = read_floats(k.default_ptr, 4u * k.count);
            Device* d = d3d9_device_from(A(1));
            d3d9_set_constants(d, t->pixel, 0, k.reg, v.data(), k.count);
        }
    ret(c, 2, 0);
}
#define CT_SETTER(name, nargs, body)                                    \
    static void name(KCpu* c) {                                         \
        CTable* t = ct(A(0));                                           \
        int i = find_const(t, A(2));                                    \
        if (i < 0) { ret(c, nargs, 0x8876086Cu); return; }              \
        const CConst& k = t->consts[i];                                 \
        body;                                                           \
        ret(c, nargs, 0);                                               \
    }
CT_SETTER(CT_SetValue, 5, { auto v = read_floats(A(3), A(4) / 4); put_floats(t, A(1), k, v.data(), (uint32_t)v.size(), false); })
CT_SETTER(CT_SetBool, 4, { float f = A(3) ? 1.0f : 0.0f; put_floats(t, A(1), k, &f, 1, false); })
CT_SETTER(CT_SetBoolArray, 5, { std::vector<float> v(A(4)); for (uint32_t j = 0; j < A(4); ++j) v[j] = rd32(A(3) + 4 * j) ? 1.f : 0.f; put_floats(t, A(1), k, v.data(), A(4), false); })
CT_SETTER(CT_SetInt, 4, { float f = (float)(int32_t)A(3); put_floats(t, A(1), k, &f, 1, false); })
CT_SETTER(CT_SetIntArray, 5, { std::vector<float> v(A(4)); for (uint32_t j = 0; j < A(4); ++j) v[j] = (float)(int32_t)rd32(A(3) + 4 * j); put_floats(t, A(1), k, v.data(), A(4), false); })
CT_SETTER(CT_SetFloat, 4, { float f = argf(c, 3); put_floats(t, A(1), k, &f, 1, false); })
CT_SETTER(CT_SetFloatArray, 5, { auto v = read_floats(A(3), A(4)); put_floats(t, A(1), k, v.data(), A(4), false); })
CT_SETTER(CT_SetVector, 4, { auto v = read_floats(A(3), 4); put_floats(t, A(1), k, v.data(), 4, false); })
CT_SETTER(CT_SetVectorArray, 5, { auto v = read_floats(A(3), 4 * A(4)); put_floats(t, A(1), k, v.data(), 4 * A(4), false); })
CT_SETTER(CT_SetMatrix, 4, { auto v = read_floats(A(3), 16); put_floats(t, A(1), k, v.data(), 16, false); })
CT_SETTER(CT_SetMatrixArray, 5, { auto v = read_floats(A(3), 16 * A(4)); put_floats(t, A(1), k, v.data(), 16 * A(4), false); })
CT_SETTER(CT_SetMatrixPointerArray, 5, { std::vector<float> v; for (uint32_t j = 0; j < A(4); ++j) { auto m = read_floats(rd32(A(3) + 4 * j), 16); v.insert(v.end(), m.begin(), m.end()); } put_floats(t, A(1), k, v.data(), (uint32_t)v.size(), false); })
CT_SETTER(CT_SetMatrixTranspose, 4, { auto v = read_floats(A(3), 16); put_floats(t, A(1), k, v.data(), 16, true); })
CT_SETTER(CT_SetMatrixTransposeArray, 5, { auto v = read_floats(A(3), 16 * A(4)); put_floats(t, A(1), k, v.data(), 16 * A(4), true); })
CT_SETTER(CT_SetMatrixTransposePointerArray, 5, { std::vector<float> v; for (uint32_t j = 0; j < A(4); ++j) { auto m = read_floats(rd32(A(3) + 4 * j), 16); v.insert(v.end(), m.begin(), m.end()); } put_floats(t, A(1), k, v.data(), (uint32_t)v.size(), true); })

// ------------------------------------------------------------------ textures
struct Image { uint32_t w = 0, h = 0; std::vector<std::vector<uint8_t>> levels; int faces = 1; bool cube = false; };

static uint32_t ddsfmt_to_d3d(uint32_t pf_flags, uint32_t fourcc, uint32_t bits, uint32_t rmask, uint32_t amask) {
    if (pf_flags & 4) return fourcc;
    if (bits == 32) return amask ? (rmask == 0xFF ? 32u : 21u) : (rmask == 0xFF ? 33u : 22u);
    if (bits == 24) return 20;
    if (bits == 16) return amask == 0x8000 ? 25u : amask == 0xF000 ? 26u : rmask == 0x7C00 ? 24u : 23u;
    if (bits == 8) return amask ? 28u : 50u;
    return 21;
}

static void D3DX_load_common(KCpu* c, uint32_t dev, uint32_t data, uint32_t size, uint32_t colorkey, uint32_t info, uint32_t out, int want_kind) {
    const uint8_t* p = KMEM + data;
    uint32_t tex = 0;
    if (size >= 128 && memcmp(p, "DDS ", 4) == 0) {
        uint32_t h = *(const uint32_t*)(p + 12), w = *(const uint32_t*)(p + 16);
        uint32_t mips = std::max(1u, *(const uint32_t*)(p + 28));
        uint32_t pff = *(const uint32_t*)(p + 80), fourcc = *(const uint32_t*)(p + 84), bits = *(const uint32_t*)(p + 88);
        uint32_t rmask = *(const uint32_t*)(p + 92), amask = *(const uint32_t*)(p + 104);
        uint32_t caps2 = *(const uint32_t*)(p + 112);
        bool cube = (caps2 & 0x200) != 0;
        uint32_t fmt = ddsfmt_to_d3d(pff, fourcc, bits, rmask, amask);
        Device* d = d3d9_device_from(dev);
        tex = d3d9_create_texture(d, cube ? 1 : 0, w, h, 1, mips, 0, fmt, 1);
        // copy raw level data through the guest LockRect path: call the texture's own methods
        uint32_t off = 128;
        int faces = cube ? 6 : 1;
        uint32_t vt = rd32(tex);
        for (int f = 0; f < faces; ++f)
            for (uint32_t l = 0; l < mips; ++l) {
                uint32_t lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
                bool dxt = (pff & 4) != 0;
                uint32_t bytes = dxt ? std::max(1u, (lw + 3) / 4) * std::max(1u, (lh + 3) / 4) * (fourcc == 0x31545844 ? 8u : 16u) : lw * lh * (bits / 8);
                if (off + bytes > size) break;
                uint32_t lr = galloc(8);
                if (cube) call_guest(cpu_current(), rd32(vt + 4 * 19), {tex, (uint32_t)f, l, lr, 0, 0});
                else call_guest(cpu_current(), rd32(vt + 4 * 19), {tex, l, lr, 0, 0});
                uint32_t pitch = rd32(lr), bits_ptr = rd32(lr + 4);
                uint32_t row = dxt ? std::max(1u, (lw + 3) / 4) * (fourcc == 0x31545844 ? 8u : 16u) : lw * (bits / 8);
                uint32_t rows = dxt ? std::max(1u, (lh + 3) / 4) : lh;
                for (uint32_t y = 0; y < rows; ++y) memcpy(KMEM + bits_ptr + y * pitch, p + off + y * row, row);
                if (cube) call_guest(cpu_current(), rd32(vt + 4 * 20), {tex, (uint32_t)f, l});
                else call_guest(cpu_current(), rd32(vt + 4 * 20), {tex, l});
                gfree(lr);
                off += bytes;
            }
        if (info) {
            wr32(info, w); wr32(info + 4, h); wr32(info + 8, 1); wr32(info + 12, mips); wr32(info + 16, fmt);
            wr32(info + 20, cube ? 5 : 3); wr32(info + 24, 4);
        }
    } else {
        int w = 0, h = 0, n = 0;
        stbi_uc* img = stbi_load_from_memory(p, (int)size, &w, &h, &n, 4);
        if (!img) {
            log("D3DX: could not decode image (%u bytes): %s", size, stbi_failure_reason());
            wr32(out, 0);
            c->eax = 0x88760B59u; // D3DXERR_INVALIDDATA
            return;
        }
        if (colorkey) {
            for (int i = 0; i < w * h; ++i) {
                uint8_t* px = img + 4 * i;
                uint32_t argb = (uint32_t)px[3] << 24 | (uint32_t)px[0] << 16 | (uint32_t)px[1] << 8 | px[2];
                if (argb == colorkey) px[0] = px[1] = px[2] = px[3] = 0;
            }
        }
        Device* d = d3d9_device_from(dev);
        tex = d3d9_create_texture(d, want_kind, (uint32_t)w, (uint32_t)h, 1, 1, 0, 21, 1);
        d3d9_fill_texture_rgba(tex, 0, 0, img, (uint32_t)w, (uint32_t)h);
        stbi_image_free(img);
        if (info) {
            wr32(info, (uint32_t)w); wr32(info + 4, (uint32_t)h); wr32(info + 8, 1); wr32(info + 12, 1); wr32(info + 16, 21);
            wr32(info + 20, 3); wr32(info + 24, (p[0] == 'B' && p[1] == 'M') ? 0 : 3);
        }
    }
    wr32(out, tex);
    c->eax = 0;
}

static void D3DXCreateTextureFromFileInMemoryEx(KCpu* c) {
    uint32_t dev = A(0), data = A(1), size = A(2), key = A(11), info = A(12), out = A(14);
    D3DX_load_common(c, dev, data, size, key, info, out, 0);
    uint32_t r = c->eax;
    if (r) log("D3DXCreateTextureFromFileInMemoryEx failed");
    ret(c, 15, r);
}
static void D3DXCreateCubeTextureFromFileInMemoryEx(KCpu* c) {
    uint32_t dev = A(0), data = A(1), size = A(2), key = A(10), info = A(11), out = A(13);
    D3DX_load_common(c, dev, data, size, key, info, out, 1);
    uint32_t r = c->eax;
    ret(c, 14, r);
}
static void D3DXCreateVolumeTextureFromFileInMemoryEx(KCpu* c) {
    uint32_t dev = A(0), out = A(15);
    Device* d = d3d9_device_from(dev);
    wr32(out, d3d9_create_texture(d, 2, 4, 4, 4, 1, 0, 21, 1));
    ret(c, 16, 0);
}
static void D3DXCreateTexture(KCpu* c) {
    Device* d = d3d9_device_from(A(0));
    uint32_t w = A(1) ? A(1) : 256, h = A(2) ? A(2) : 256;
    uint32_t fmt = A(5) ? A(5) : 21;
    if (kiln_switch("KILN_MOVIELOG")) log("D3DXCreateTexture %ux%u levels %u usage %X fmt %u pool %u", w, h, A(3), A(4), fmt, A(6));
    wr32(A(7), d3d9_create_texture(d, 0, w, h, 1, A(3) == 0xFFFFFFFFu ? 0 : A(3), A(4), fmt, A(6)));
    ret(c, 8, 0);
}
static void D3DXCreateCubeTexture(KCpu* c) {
    Device* d = d3d9_device_from(A(0));
    wr32(A(6), d3d9_create_texture(d, 1, A(1), A(1), 1, A(2), A(3), A(4) ? A(4) : 21, A(5)));
    ret(c, 7, 0);
}
static void D3DXCreateVolumeTexture(KCpu* c) {
    Device* d = d3d9_device_from(A(0));
    wr32(A(8), d3d9_create_texture(d, 2, A(1), A(2), A(3), A(4), A(5), A(6) ? A(6) : 21, A(7)));
    ret(c, 9, 0);
}
static void D3DXFilterTexture(KCpu* c) {
    uint32_t tex = A(0);
    uint32_t vt = rd32(tex);
    call_guest(cpu_current(), rd32(vt + 4 * 16), {tex}); // GenerateMipSubLevels
    ret(c, 4, 0);
}
static void D3DXLoadSurfaceFromSurface(KCpu* c) { ret(c, 8, 0); }
static void D3DXSaveSurfaceToFileA(KCpu* c) { ret(c, 5, 0); }
static void D3DXSaveTextureToFileA(KCpu* c) { ret(c, 4, 0); }

static void D3DXVec4Transform(KCpu* c) {
    float v[4], m[16], o[4];
    memcpy(v, KMEM + A(1), 16);
    memcpy(m, KMEM + A(2), 64);
    for (int col = 0; col < 4; ++col) o[col] = v[0] * m[col] + v[1] * m[4 + col] + v[2] * m[8 + col] + v[3] * m[12 + col];
    memcpy(KMEM + A(0), o, 16);
    ret(c, 3, A(0));
}
static void D3DXMatrixPerspectiveFovLH(KCpu* c) {
    float fovy = argf(c, 1), aspect = argf(c, 2), zn = argf(c, 3), zf = argf(c, 4);
    float ys = 1.0f / std::tan(fovy / 2), xs = ys / aspect;
    float m[16] = {xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, zf / (zf - zn), 1, 0, 0, -zn * zf / (zf - zn), 0};
    memcpy(KMEM + A(0), m, 64);
    ret(c, 5, A(0));
}

static void D3DXMatrixMultiply(KCpu* c) {
    float a[16], b[16], o[16];
    memcpy(a, KMEM + A(1), 64);
    memcpy(b, KMEM + A(2), 64);
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col) { float s = 0; for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + col]; o[r * 4 + col] = s; }
    memcpy(KMEM + A(0), o, 64);
    ret(c, 3, A(0));
}
static void D3DXMatrixInverse(KCpu* c) {
    double m[16], inv[16];
    float f[16];
    memcpy(f, KMEM + A(2), 64);
    for (int k = 0; k < 16; ++k) m[k] = f[k];
    inv[0] = m[5]*m[10]*m[15]-m[5]*m[11]*m[14]-m[9]*m[6]*m[15]+m[9]*m[7]*m[14]+m[13]*m[6]*m[11]-m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15]+m[4]*m[11]*m[14]+m[8]*m[6]*m[15]-m[8]*m[7]*m[14]-m[12]*m[6]*m[11]+m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15]-m[4]*m[11]*m[13]-m[8]*m[5]*m[15]+m[8]*m[7]*m[13]+m[12]*m[5]*m[11]-m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]+m[4]*m[10]*m[13]+m[8]*m[5]*m[14]-m[8]*m[6]*m[13]-m[12]*m[5]*m[10]+m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15]+m[1]*m[11]*m[14]+m[9]*m[2]*m[15]-m[9]*m[3]*m[14]-m[13]*m[2]*m[11]+m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15]-m[0]*m[11]*m[14]-m[8]*m[2]*m[15]+m[8]*m[3]*m[14]+m[12]*m[2]*m[11]-m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15]+m[0]*m[11]*m[13]+m[8]*m[1]*m[15]-m[8]*m[3]*m[13]-m[12]*m[1]*m[11]+m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14]-m[0]*m[10]*m[13]-m[8]*m[1]*m[14]+m[8]*m[2]*m[13]+m[12]*m[1]*m[10]-m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15]-m[1]*m[7]*m[14]-m[5]*m[2]*m[15]+m[5]*m[3]*m[14]+m[13]*m[2]*m[7]-m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15]+m[0]*m[7]*m[14]+m[4]*m[2]*m[15]-m[4]*m[3]*m[14]-m[12]*m[2]*m[7]+m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15]-m[0]*m[7]*m[13]-m[4]*m[1]*m[15]+m[4]*m[3]*m[13]+m[12]*m[1]*m[7]-m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]+m[0]*m[6]*m[13]+m[4]*m[1]*m[14]-m[4]*m[2]*m[13]-m[12]*m[1]*m[6]+m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11]+m[1]*m[7]*m[10]+m[5]*m[2]*m[11]-m[5]*m[3]*m[10]-m[9]*m[2]*m[7]+m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11]-m[0]*m[7]*m[10]-m[4]*m[2]*m[11]+m[4]*m[3]*m[10]+m[8]*m[2]*m[7]-m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]+m[0]*m[7]*m[9]+m[4]*m[1]*m[11]-m[4]*m[3]*m[9]-m[8]*m[1]*m[7]+m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10]-m[0]*m[6]*m[9]-m[4]*m[1]*m[10]+m[4]*m[2]*m[9]+m[8]*m[1]*m[6]-m[8]*m[2]*m[5];
    double det = m[0]*inv[0]+m[1]*inv[4]+m[2]*inv[8]+m[3]*inv[12];
    if (A(1)) { float df = (float)det; memcpy(KMEM + A(1), &df, 4); }
    if (det == 0) { ret(c, 3, 0); return; }
    for (int k = 0; k < 16; ++k) f[k] = (float)(inv[k] / det);
    memcpy(KMEM + A(0), f, 64);
    ret(c, 3, A(0));
}

static void unknown_qi(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }

#undef A

void register_d3dx9() {
#define R(n) reg_import("d3dx9_43.dll", #n, n)
    R(D3DXGetShaderConstantTable); R(D3DXCreateTextureFromFileInMemoryEx); R(D3DXCreateCubeTextureFromFileInMemoryEx);
    R(D3DXCreateVolumeTextureFromFileInMemoryEx); R(D3DXCreateTexture); R(D3DXCreateCubeTexture); R(D3DXCreateVolumeTexture);
    R(D3DXFilterTexture); R(D3DXLoadSurfaceFromSurface); R(D3DXSaveSurfaceToFileA); R(D3DXSaveTextureToFileA);
    R(D3DXVec4Transform); R(D3DXMatrixPerspectiveFovLH); R(D3DXMatrixMultiply); R(D3DXMatrixInverse);
#undef R
    c_ctab.methods = {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                      {"GetBufferPointer", 1, CT_GetBufferPointer}, {"GetBufferSize", 1, CT_GetBufferSize},
                      {"GetDesc", 2, CT_GetDesc}, {"GetConstantDesc", 4, CT_GetConstantDesc},
                      {"GetSamplerIndex", 2, CT_GetSamplerIndex}, {"GetConstant", 3, CT_GetConstant},
                      {"GetConstantByName", 3, CT_GetConstantByName}, {"GetConstantElement", 3, CT_GetConstantElement},
                      {"SetDefaults", 2, CT_SetDefaults}, {"SetValue", 5, CT_SetValue}, {"SetBool", 4, CT_SetBool},
                      {"SetBoolArray", 5, CT_SetBoolArray}, {"SetInt", 4, CT_SetInt}, {"SetIntArray", 5, CT_SetIntArray},
                      {"SetFloat", 4, CT_SetFloat}, {"SetFloatArray", 5, CT_SetFloatArray}, {"SetVector", 4, CT_SetVector},
                      {"SetVectorArray", 5, CT_SetVectorArray}, {"SetMatrix", 4, CT_SetMatrix},
                      {"SetMatrixArray", 5, CT_SetMatrixArray}, {"SetMatrixPointerArray", 5, CT_SetMatrixPointerArray},
                      {"SetMatrixTranspose", 4, CT_SetMatrixTranspose}, {"SetMatrixTransposeArray", 5, CT_SetMatrixTransposeArray},
                      {"SetMatrixTransposePointerArray", 5, CT_SetMatrixTransposePointerArray}};
}

} // namespace krt
