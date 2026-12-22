// PocketKiln runtime - the parts of D3DX9 (d3dx9_43.dll; the other d3dx9_NN.dll use the same) the games use.
// Shader compiling and assembling are in rt_d3dx9_shader.cpp.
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

// An ID3DXConstantTable for the shader byte code at guest `fn` (from its CTAB comment, if any)
uint32_t d3dx_constant_table(uint32_t fn) {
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
    return com_new(c_ctab, t);
}
static void D3DXGetShaderConstantTable(KCpu* c) {
    wr32(A(1), d3dx_constant_table(A(0)));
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
    uint32_t d = dev;   // the device object (its renderer may be DXVK)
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
            uint32_t d = A(1);   // the device object (its renderer may be DXVK)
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
        uint32_t d = dev;   // the device object (its renderer may be DXVK)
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
            char hex[3 * 24 + 1] = "";
            for (uint32_t k = 0; k < size && k < 24; ++k) snprintf(hex + 3 * k, 4, "%02X ", p[k]);
            log("D3DX: could not decode image (%u bytes): %s; it starts %s", size, stbi_failure_reason(), hex);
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
        uint32_t d = dev;   // the device object (its renderer may be DXVK)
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

// The ...FromFileExA forms: the file read into guest memory, then as from memory
static uint32_t load_file_guest(uint32_t name, uint32_t* size) {
    std::string hp = host_path(gstr(name, 1024));
    FILE* f = hp.empty() ? nullptr : fopen(hp.c_str(), "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t a = n > 0 ? galloc((uint32_t)n) : 0;
    if (a && fread(KMEM + a, 1, (size_t)n, f) != (size_t)n) { gfree(a); a = 0; }
    fclose(f);
    *size = (uint32_t)n;
    return a;
}
// D3DXCreateTextureFromFileExA(dev, file, w, h, mips, usage, fmt, pool, filter, mipfilter, colorkey, info, palette, out)
static void D3DXCreateTextureFromFileExA(KCpu* c) {
    uint32_t size = 0, data = load_file_guest(A(1), &size);
    if (!data) { log("D3DXCreateTextureFromFileExA: %s not found", gstr(A(1), 1024).c_str()); ret(c, 14, 0x88760B59u); return; }
    D3DX_load_common(c, A(0), data, size, A(10), A(11), A(13), 0);
    uint32_t r = c->eax;
    gfree(data);
    ret(c, 14, r);
}
// D3DXCreateCubeTextureFromFileExA(dev, file, size, mips, usage, fmt, pool, filter, mipfilter, colorkey, info, palette, out)
static void D3DXCreateCubeTextureFromFileExA(KCpu* c) {
    uint32_t size = 0, data = load_file_guest(A(1), &size);
    if (!data) { log("D3DXCreateCubeTextureFromFileExA: %s not found", gstr(A(1), 1024).c_str()); ret(c, 13, 0x88760B59u); return; }
    D3DX_load_common(c, A(0), data, size, A(9), A(10), A(12), 1);
    uint32_t r = c->eax;
    gfree(data);
    ret(c, 13, r);
}

static void D3DXCreateVolumeTextureFromFileInMemoryEx(KCpu* c) {
    uint32_t dev = A(0), out = A(15);
    uint32_t d = dev;   // the device object (its renderer may be DXVK)
    wr32(out, d3d9_create_texture(d, 2, 4, 4, 4, 1, 0, 21, 1));
    ret(c, 16, 0);
}
static void D3DXCreateTexture(KCpu* c) {
    uint32_t d = A(0);   // the device object (its renderer may be DXVK)
    uint32_t w = A(1) ? A(1) : 256, h = A(2) ? A(2) : 256;
    uint32_t fmt = A(5) ? A(5) : 21;
    if (kiln_switch("KILN_MOVIELOG")) log("D3DXCreateTexture %ux%u levels %u usage %X fmt %u pool %u", w, h, A(3), A(4), fmt, A(6));
    wr32(A(7), d3d9_create_texture(d, 0, w, h, 1, A(3) == 0xFFFFFFFFu ? 0 : A(3), A(4), fmt, A(6)));
    ret(c, 8, 0);
}
static void D3DXCreateCubeTexture(KCpu* c) {
    uint32_t d = A(0);   // the device object (its renderer may be DXVK)
    wr32(A(6), d3d9_create_texture(d, 1, A(1), A(1), 1, A(2), A(3), A(4) ? A(4) : 21, A(5)));
    ret(c, 7, 0);
}
static void D3DXCreateVolumeTexture(KCpu* c) {
    uint32_t d = A(0);   // the device object (its renderer may be DXVK)
    wr32(A(8), d3d9_create_texture(d, 2, A(1), A(2), A(3), A(4), A(5), A(6) ? A(6) : 21, A(7)));
    ret(c, 9, 0);
}
static void D3DXFilterTexture(KCpu* c) {
    uint32_t tex = A(0);
    uint32_t vt = rd32(tex);
    call_guest(cpu_current(), rd32(vt + 4 * 16), {tex}); // GenerateMipSubLevels
    ret(c, 4, 0);
}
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

// ------------------------------------------------------------------ images: info, loading into surfaces, filling
struct DdsInfo { uint32_t w = 0, h = 0, depth = 1, mips = 1, fmt = 0, data = 0; bool cube = false, volume = false; };
static bool dds_parse(const uint8_t* p, uint32_t size, DdsInfo& d) {
    if (size < 128 || memcmp(p, "DDS ", 4) != 0) return false;
    auto u = [&](uint32_t o) { return *(const uint32_t*)(p + o); };
    d.h = u(12); d.w = u(16); d.depth = std::max(1u, u(24)); d.mips = std::max(1u, u(28));
    d.fmt = ddsfmt_to_d3d(u(80), u(84), u(88), u(92), u(104));
    d.cube = (u(112) & 0x200) != 0;
    d.volume = (u(112) & 0x200000) != 0;
    d.data = 128;
    return true;
}
// D3DXIMAGE_FILEFORMAT from the first bytes
static uint32_t image_file_format(const uint8_t* p, uint32_t size) {
    if (size >= 4 && memcmp(p, "DDS ", 4) == 0) return 4;
    if (size >= 2 && p[0] == 'B' && p[1] == 'M') return 0;
    if (size >= 3 && p[0] == 0xFF && p[1] == 0xD8) return 1;
    if (size >= 4 && p[0] == 0x89 && p[1] == 'P') return 3;
    return 2;   // TGA (no magic number)
}
static bool image_info(const uint8_t* p, uint32_t size, uint32_t info) {
    DdsInfo d;
    if (dds_parse(p, size, d)) {
        wr32(info, d.w); wr32(info + 4, d.h); wr32(info + 8, d.depth); wr32(info + 12, d.mips); wr32(info + 16, d.fmt);
        wr32(info + 20, d.cube ? 5u : d.volume ? 4u : 3u); wr32(info + 24, 4);
        return true;
    }
    int w = 0, h = 0, n = 0;
    if (!stbi_info_from_memory(p, (int)size, &w, &h, &n)) return false;
    wr32(info, (uint32_t)w); wr32(info + 4, (uint32_t)h); wr32(info + 8, 1); wr32(info + 12, 1);
    wr32(info + 16, n == 4 || n == 2 ? 21u : 22u); wr32(info + 20, 3); wr32(info + 24, image_file_format(p, size));
    return true;
}
// D3DXGetImageInfoFromFileInMemory(pSrcData, SrcDataSize, pSrcInfo)
static void D3DXGetImageInfoFromFileInMemory(KCpu* c) {
    bool ok = A(2) && image_info(KMEM + A(0), A(1), A(2));
    ret(c, 3, ok || !A(2) ? 0 : 0x88760B59u);
}
static bool read_game_file(const std::string& win, std::vector<uint8_t>& out) {
    std::string host = host_path(win);
    FILE* f = host.empty() ? nullptr : fopen(host.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return true;
}
// D3DXGetImageInfoFromFileA(pSrcFile, pSrcInfo)
static void D3DXGetImageInfoFromFileA(KCpu* c) {
    std::vector<uint8_t> data;
    if (!read_game_file(gstr(A(0), 1024), data)) { ret(c, 2, 0x88760B59u); return; }
    uint32_t tmp = galloc((uint32_t)data.size() + 1);
    memcpy(KMEM + tmp, data.data(), data.size());
    bool ok = image_info(KMEM + tmp, (uint32_t)data.size(), A(1));
    gfree(tmp);
    ret(c, 2, ok ? 0 : 0x88760B59u);
}

// An image's top level as RGBA8 (DDS of any format the runtime reads, or BMP/TGA/PNG/JPG)
static bool decode_rgba(const uint8_t* p, uint32_t size, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
    DdsInfo d;
    if (dds_parse(p, size, d)) {
        uint32_t pitch = d3d9_format_pitch(d.fmt, d.w);
        uint32_t rows = d3d9_format_is_dxt(d.fmt) ? std::max(1u, (d.h + 3) / 4) : d.h;
        if (d.data + (uint64_t)pitch * rows > size) return false;
        d3d9_to_rgba(d.fmt, p + d.data, d.w, d.h, pitch, rgba);
        w = d.w; h = d.h;
        return true;
    }
    int iw = 0, ih = 0, n = 0;
    stbi_uc* img = stbi_load_from_memory(p, (int)size, &iw, &ih, &n, 4);
    if (!img) return false;
    rgba.assign(img, img + (size_t)iw * ih * 4);
    stbi_image_free(img);
    w = (uint32_t)iw; h = (uint32_t)ih;
    return true;
}

// D3DXLoadSurfaceFromFileInMemory(pDestSurface, pDestPalette, pDestRect, pSrcData, SrcDataSize, pSrcRect, Filter, ColorKey, pSrcInfo)
static void D3DXLoadSurfaceFromFileInMemory(KCpu* c) {
    uint32_t surf = A(0), drect = A(2), data = A(3), size = A(4), srect = A(5), key = A(7), info = A(8);
    const uint8_t* p = KMEM + data;
    if (info && !image_info(p, size, info)) { ret(c, 9, 0x88760B59u); return; }
    uint32_t vt = rd32(surf);
    KCpu* cpu = cpu_current();
    uint32_t desc = galloc(32, true), lr = galloc(8, true);
    call_guest(cpu, rd32(vt + 4 * 12), {surf, desc});   // GetDesc
    uint32_t fmt = rd32(desc), sw = rd32(desc + 24), sh = rd32(desc + 28);
    uint32_t dx0 = 0, dy0 = 0, dx1 = sw, dy1 = sh;
    if (drect) { dx0 = rd32(drect); dy0 = rd32(drect + 4); dx1 = rd32(drect + 8); dy1 = rd32(drect + 12); }
    uint32_t dw = dx1 > dx0 ? dx1 - dx0 : 0, dh = dy1 > dy0 ? dy1 - dy0 : 0;
    uint32_t hr = 0;
    DdsInfo dds;
    bool raw = !srect && !key && dds_parse(p, size, dds) && dds.fmt == fmt && dds.w == dw && dds.h == dh;
    std::vector<uint8_t> rgba, scaled;
    uint32_t iw = 0, ih = 0;
    if (!raw && !decode_rgba(p, size, rgba, iw, ih)) hr = 0x88760B59u;
    if (!hr && call_guest(cpu, rd32(vt + 4 * 13), {surf, lr, drect, 0}) != 0) hr = 0x8876086Cu;   // LockRect
    if (!hr) {
        uint32_t pitch = rd32(lr), bits = rd32(lr + 4);
        if (raw) {
            uint32_t row = d3d9_format_pitch(fmt, dw);
            uint32_t rows = d3d9_format_is_dxt(fmt) ? std::max(1u, (dh + 3) / 4) : dh;
            if (dds.data + (uint64_t)row * rows <= size)
                for (uint32_t y = 0; y < rows; ++y) memcpy(KMEM + bits + (size_t)y * pitch, p + dds.data + (size_t)y * row, row);
        } else {
            uint32_t sx0 = 0, sy0 = 0, sx1 = iw, sy1 = ih;
            if (srect) { sx0 = rd32(srect); sy0 = rd32(srect + 4); sx1 = rd32(srect + 8); sy1 = rd32(srect + 12); }
            sx1 = std::min(sx1, iw); sy1 = std::min(sy1, ih);
            uint32_t cw = sx1 > sx0 ? sx1 - sx0 : 1, ch = sy1 > sy0 ? sy1 - sy0 : 1;
            scaled.resize((size_t)dw * dh * 4);
            for (uint32_t y = 0; y < dh; ++y)
                for (uint32_t x = 0; x < dw; ++x) {
                    uint32_t ux = std::min(iw - 1, sx0 + (uint32_t)((uint64_t)x * cw / dw)), uy = std::min(ih - 1, sy0 + (uint32_t)((uint64_t)y * ch / dh));
                    uint8_t* o = &scaled[((size_t)y * dw + x) * 4];
                    memcpy(o, &rgba[((size_t)uy * iw + ux) * 4], 4);
                    if (key) {
                        uint32_t argb = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
                        if (argb == key) o[0] = o[1] = o[2] = o[3] = 0;
                    }
                }
            if (!d3d9_from_rgba(fmt, scaled.data(), dw, dh, KMEM + bits, pitch)) {
                log("D3DXLoadSurfaceFromFileInMemory: can't write format %u", fmt);
                hr = 0x8876086Cu;
            }
        }
        call_guest(cpu, rd32(vt + 4 * 14), {surf});   // UnlockRect
    }
    gfree(desc); gfree(lr);
    ret(c, 9, hr);
}

// D3DXLoadSurfaceFromSurface(pDestSurface, pDestPalette, pDestRect, pSrcSurface, pSrcPalette, pSrcRect, Filter, ColorKey)
static void D3DXLoadSurfaceFromSurface(KCpu* c) {
    uint32_t dst = A(0), drect = A(2), src = A(3), srect = A(5), key = A(7);
    KCpu* cpu = cpu_current();
    uint32_t dvt = rd32(dst), svt = rd32(src);
    uint32_t desc = galloc(32, true), lr = galloc(8, true);
    call_guest(cpu, rd32(svt + 4 * 12), {src, desc});
    uint32_t sfmt = rd32(desc), sw = rd32(desc + 24), sh = rd32(desc + 28);
    call_guest(cpu, rd32(dvt + 4 * 12), {dst, desc});
    uint32_t dfmt = rd32(desc), dw0 = rd32(desc + 24), dh0 = rd32(desc + 28);
    uint32_t sx0 = 0, sy0 = 0, sx1 = sw, sy1 = sh, dx0 = 0, dy0 = 0, dx1 = dw0, dy1 = dh0;
    if (srect) { sx0 = rd32(srect); sy0 = rd32(srect + 4); sx1 = std::min(sw, rd32(srect + 8)); sy1 = std::min(sh, rd32(srect + 12)); }
    if (drect) { dx0 = rd32(drect); dy0 = rd32(drect + 4); dx1 = rd32(drect + 8); dy1 = rd32(drect + 12); }
    uint32_t cw = sx1 > sx0 ? sx1 - sx0 : 0, ch = sy1 > sy0 ? sy1 - sy0 : 0, dw = dx1 > dx0 ? dx1 - dx0 : 0, dh = dy1 > dy0 ? dy1 - dy0 : 0;
    uint32_t hr = 0;
    std::vector<uint8_t> rgba, out;
    if (!cw || !ch || !dw || !dh) hr = 0x8876086Cu;
    else if (call_guest(cpu, rd32(svt + 4 * 13), {src, lr, 0, 0x10}) != 0) hr = 0x8876086Cu;   // LockRect, read-only
    else {
        d3d9_to_rgba(sfmt, KMEM + rd32(lr + 4), sw, sh, rd32(lr), rgba);
        call_guest(cpu, rd32(svt + 4 * 14), {src});
        out.resize((size_t)dw * dh * 4);
        for (uint32_t y = 0; y < dh; ++y)
            for (uint32_t x = 0; x < dw; ++x) {
                uint32_t ux = sx0 + (uint32_t)((uint64_t)x * cw / dw), uy = sy0 + (uint32_t)((uint64_t)y * ch / dh);
                uint8_t* o = &out[((size_t)y * dw + x) * 4];
                memcpy(o, &rgba[((size_t)uy * sw + ux) * 4], 4);
                if (key) {
                    uint32_t argb = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
                    if (argb == key) o[0] = o[1] = o[2] = o[3] = 0;
                }
            }
        if (call_guest(cpu, rd32(dvt + 4 * 13), {dst, lr, drect, 0}) != 0) hr = 0x8876086Cu;
        else {
            if (!d3d9_from_rgba(dfmt, out.data(), dw, dh, KMEM + rd32(lr + 4), rd32(lr))) {
                log("D3DXLoadSurfaceFromSurface: can't write format %u", dfmt);
                hr = 0x8876086Cu;
            }
            call_guest(cpu, rd32(dvt + 4 * 14), {dst});
        }
    }
    gfree(desc); gfree(lr);
    ret(c, 8, hr);
}


// D3DXLoadSurfaceFromMemory(dest, dest palette, dest rect, src memory, src format, src pitch, src palette, src rect,
// filter, color key): as D3DXLoadSurfaceFromSurface, from pixels in memory. The same format at the same size is
// copied row by row (block-compressed and float formats too); otherwise through RGBA, scaled by point sampling.
static void D3DXLoadSurfaceFromMemory(KCpu* c) {
    uint32_t dst = A(0), drect = A(2), smem = A(3), sfmt = A(4), spitch = A(5), srect = A(7), key = A(9);
    KCpu* cpu = cpu_current();
    if (!srect || !smem) { ret(c, 10, 0x8876086Cu); return; }
    uint32_t sx0 = rd32(srect), sy0 = rd32(srect + 4), sx1 = rd32(srect + 8), sy1 = rd32(srect + 12);
    uint32_t dvt = rd32(dst);
    uint32_t desc = galloc(32, true), lr = galloc(8, true);
    call_guest(cpu, rd32(dvt + 4 * 12), {dst, desc});
    uint32_t dfmt = rd32(desc), dw0 = rd32(desc + 24), dh0 = rd32(desc + 28);
    uint32_t dx0 = 0, dy0 = 0, dx1 = dw0, dy1 = dh0;
    if (drect) { dx0 = rd32(drect); dy0 = rd32(drect + 4); dx1 = rd32(drect + 8); dy1 = rd32(drect + 12); }
    uint32_t cw = sx1 > sx0 ? sx1 - sx0 : 0, ch = sy1 > sy0 ? sy1 - sy0 : 0, dw = dx1 > dx0 ? dx1 - dx0 : 0, dh = dy1 > dy0 ? dy1 - dy0 : 0;
    uint32_t hr = 0;
    auto block = [](uint32_t f) { return f == 0x31545844u || f == 0x32545844u || f == 0x33545844u || f == 0x34545844u || f == 0x35545844u ||
                                         f == 0x31495441u || f == 0x32495441u; };   // DXT1-5, ATI1/ATI2
    if (!cw || !ch || !dw || !dh) hr = 0x8876086Cu;
    else if (sfmt == dfmt && cw == dw && ch == dh && sx0 == 0 && sy0 == 0 && !key) {
        if (call_guest(cpu, rd32(dvt + 4 * 13), {dst, lr, drect, 0}) != 0) hr = 0x8876086Cu;
        else {
            uint32_t dpitch = rd32(lr), dbits = rd32(lr + 4);
            uint32_t rows = block(sfmt) ? (ch + 3) / 4 : ch, n = std::min(spitch, dpitch);
            for (uint32_t y = 0; y < rows; ++y) memcpy(KMEM + dbits + (size_t)y * dpitch, KMEM + smem + (size_t)y * spitch, n);
            call_guest(cpu, rd32(dvt + 4 * 14), {dst});
        }
    } else {
        std::vector<uint8_t> rgba, out;
        uint32_t row0 = block(sfmt) ? sy0 / 4 : sy0;
        d3d9_to_rgba(sfmt, KMEM + smem + (size_t)row0 * spitch, sx1, ch, spitch, rgba);
        if (rgba.size() < (size_t)sx1 * ch * 4) { log("D3DXLoadSurfaceFromMemory: can't read format %u", sfmt); hr = 0x8876086Cu; }
        else {
            out.resize((size_t)dw * dh * 4);
            for (uint32_t y = 0; y < dh; ++y)
                for (uint32_t x = 0; x < dw; ++x) {
                    uint32_t ux = sx0 + (uint32_t)((uint64_t)x * cw / dw), uy = (uint32_t)((uint64_t)y * ch / dh);
                    uint8_t* o = &out[((size_t)y * dw + x) * 4];
                    memcpy(o, &rgba[((size_t)uy * sx1 + ux) * 4], 4);
                    if (key) {
                        uint32_t argb = (uint32_t)o[3] << 24 | (uint32_t)o[0] << 16 | (uint32_t)o[1] << 8 | o[2];
                        if (argb == key) o[0] = o[1] = o[2] = o[3] = 0;
                    }
                }
            if (call_guest(cpu, rd32(dvt + 4 * 13), {dst, lr, drect, 0}) != 0) hr = 0x8876086Cu;
            else {
                if (!d3d9_from_rgba(dfmt, out.data(), dw, dh, KMEM + rd32(lr + 4), rd32(lr))) {
                    log("D3DXLoadSurfaceFromMemory: can't write format %u", dfmt);
                    hr = 0x8876086Cu;
                }
                call_guest(cpu, rd32(dvt + 4 * 14), {dst});
            }
        }
    }
    gfree(desc); gfree(lr);
    ret(c, 10, hr);
}


static uint16_t half_from(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    uint32_t sign = (u >> 16) & 0x8000;
    int e = (int)((u >> 23) & 0xFF) - 127 + 15;
    uint32_t m = u & 0x7FFFFF;
    if (e <= 0) return (uint16_t)sign;
    if (e >= 31) return (uint16_t)(sign | 0x7C00);
    return (uint16_t)(sign | (uint32_t)e << 10 | (m >> 13));
}
// Writes one level's texels (RGBA floats) in format fmt
static bool write_float_texels(uint32_t fmt, const std::vector<float>& v, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pitch) {
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const float* t = &v[((size_t)y * w + x) * 4];
            uint8_t* d = dst + (size_t)y * pitch;
            switch (fmt) {
            case 114: memcpy(d + 4 * x, t, 4); break;                                   // R32F
            case 115: memcpy(d + 8 * x, t, 8); break;                                   // G32R32F
            case 116: memcpy(d + 16 * x, t, 16); break;                                 // A32B32G32R32F
            case 111: { uint16_t hv = half_from(t[0]); memcpy(d + 2 * x, &hv, 2); break; }   // R16F
            case 112: for (int k = 0; k < 2; ++k) { uint16_t hv = half_from(t[k]); memcpy(d + 4 * x + 2 * k, &hv, 2); } break;
            case 113: for (int k = 0; k < 4; ++k) { uint16_t hv = half_from(t[k]); memcpy(d + 8 * x + 2 * k, &hv, 2); } break;
            default: return false;
            }
        }
    return true;
}
static void write_texels(uint32_t fmt, const std::vector<float>& v, uint32_t w, uint32_t h, uint32_t bits, uint32_t pitch) {
    if (write_float_texels(fmt, v, w, h, KMEM + bits, pitch)) return;
    std::vector<uint8_t> rgba(v.size());
    for (size_t k = 0; k < v.size(); ++k) rgba[k] = (uint8_t)std::lround(std::min(1.0f, std::max(0.0f, v[k])) * 255.0f);
    if (!d3d9_from_rgba(fmt, rgba.data(), w, h, KMEM + bits, pitch)) log("D3DXFillTexture: can't write format %u", fmt);
}

// D3DXFillTexture(pTexture, pFunction, pData): pFunction(D3DXVECTOR4* out, const D3DXVECTOR2* coord, const D3DXVECTOR2* texel_size, pData)
// D3DXFillVolumeTexture(pVolumeTexture, pFunction, pData): pFunction(D3DXVECTOR4* out, const D3DXVECTOR3* coord,
// const D3DXVECTOR3* texel_size, pData) for every texel of every level
static void D3DXFillVolumeTexture(KCpu* c) {
    uint32_t tex = A(0), fn = A(1), data = A(2);
    KCpu* cpu = cpu_current();
    uint32_t vt = rd32(tex);
    uint32_t levels = call_guest(cpu, rd32(vt + 4 * 13), {tex});   // GetLevelCount
    uint32_t desc = galloc(32, true), lb = galloc(16, true), args = galloc(48, true);
    for (uint32_t l = 0; l < levels; ++l) {
        call_guest(cpu, rd32(vt + 4 * 17), {tex, l, desc});   // GetLevelDesc: a D3DVOLUME_DESC
        uint32_t fmt = rd32(desc), w = rd32(desc + 16), h = rd32(desc + 20), d = rd32(desc + 24);
        if (!w || !h || !d) continue;
        float size[3] = {1.0f / (float)w, 1.0f / (float)h, 1.0f / (float)d};
        memcpy(KMEM + args + 32, size, 12);
        if (call_guest(cpu, rd32(vt + 4 * 19), {tex, l, lb, 0, 0}) != 0) continue;   // LockBox
        uint32_t row = rd32(lb), slice = rd32(lb + 4), bits = rd32(lb + 8);
        std::vector<float> v((size_t)w * h * 4);
        for (uint32_t z = 0; z < d; ++z) {
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    float co[3] = {((float)x + 0.5f) / (float)w, ((float)y + 0.5f) / (float)h, ((float)z + 0.5f) / (float)d};
                    memcpy(KMEM + args + 16, co, 12);
                    memset(KMEM + args, 0, 16);
                    call_guest(cpu, fn, {args, args + 16, args + 32, data});
                    memcpy(&v[((size_t)y * w + x) * 4], KMEM + args, 16);
                }
            write_texels(fmt, v, w, h, bits + z * slice, row);
        }
        call_guest(cpu, rd32(vt + 4 * 20), {tex, l});   // UnlockBox
    }
    gfree(desc); gfree(lb); gfree(args);
    ret(c, 3, 0);
}
// D3DXCreateVolumeTextureFromFileExA(dev, file, w, h, depth, mips, usage, fmt, pool, filter, mipfilter, colorkey,
// info, palette, out): as the in-memory form
static void D3DXCreateVolumeTextureFromFileExA(KCpu* c) {
    log("D3DXCreateVolumeTextureFromFileExA(%s): a placeholder 4x4x4 texture", gstr(A(1), 1024).c_str());
    wr32(A(14), d3d9_create_texture(A(0), 2, 4, 4, 4, 1, 0, 21, 1));
    ret(c, 15, 0);
}


static void D3DXFillTexture(KCpu* c) {
    uint32_t tex = A(0), fn = A(1), data = A(2);
    KCpu* cpu = cpu_current();
    uint32_t vt = rd32(tex);
    uint32_t levels = call_guest(cpu, rd32(vt + 4 * 13), {tex});   // GetLevelCount
    uint32_t desc = galloc(32, true), lr = galloc(8, true), args = galloc(32, true);
    for (uint32_t l = 0; l < levels; ++l) {
        call_guest(cpu, rd32(vt + 4 * 17), {tex, l, desc});   // GetLevelDesc
        uint32_t fmt = rd32(desc), w = rd32(desc + 24), h = rd32(desc + 28);
        std::vector<float> v((size_t)w * h * 4);
        float size[2] = {1.0f / (float)w, 1.0f / (float)h};
        memcpy(KMEM + args + 24, size, 8);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                float co[2] = {((float)x + 0.5f) / (float)w, ((float)y + 0.5f) / (float)h};
                memcpy(KMEM + args + 16, co, 8);
                memset(KMEM + args, 0, 16);
                call_guest(cpu, fn, {args, args + 16, args + 24, data});
                memcpy(&v[((size_t)y * w + x) * 4], KMEM + args, 16);
            }
        if (call_guest(cpu, rd32(vt + 4 * 19), {tex, l, lr, 0, 0}) == 0) {   // LockRect
            write_texels(fmt, v, w, h, rd32(lr + 4), rd32(lr));
            call_guest(cpu, rd32(vt + 4 * 20), {tex, l});
        }
    }
    gfree(desc); gfree(lr); gfree(args);
    ret(c, 3, 0);
}
// D3DXFillCubeTexture(pCubeTexture, pFunction, pData): pFunction(D3DXVECTOR4* out, const D3DXVECTOR3* dir, const D3DXVECTOR3* texel_size, pData)
static void D3DXFillCubeTexture(KCpu* c) {
    uint32_t tex = A(0), fn = A(1), data = A(2);
    KCpu* cpu = cpu_current();
    uint32_t vt = rd32(tex);
    uint32_t levels = call_guest(cpu, rd32(vt + 4 * 13), {tex});
    uint32_t desc = galloc(32, true), lr = galloc(8, true), args = galloc(48, true);
    for (uint32_t l = 0; l < levels; ++l) {
        call_guest(cpu, rd32(vt + 4 * 17), {tex, l, desc});
        uint32_t fmt = rd32(desc), n = rd32(desc + 24);
        float size[3] = {2.0f / (float)n, 2.0f / (float)n, 0.0f};
        memcpy(KMEM + args + 32, size, 12);
        for (uint32_t face = 0; face < 6; ++face) {
            std::vector<float> v((size_t)n * n * 4);
            for (uint32_t y = 0; y < n; ++y)
                for (uint32_t x = 0; x < n; ++x) {
                    float u = ((float)x + 0.5f) / (float)n * 2.0f - 1.0f, w = ((float)y + 0.5f) / (float)n * 2.0f - 1.0f, d[3];
                    switch (face) {
                    case 0: d[0] = 1; d[1] = -w; d[2] = -u; break;
                    case 1: d[0] = -1; d[1] = -w; d[2] = u; break;
                    case 2: d[0] = u; d[1] = 1; d[2] = w; break;
                    case 3: d[0] = u; d[1] = -1; d[2] = -w; break;
                    case 4: d[0] = u; d[1] = -w; d[2] = 1; break;
                    default: d[0] = -u; d[1] = -w; d[2] = -1; break;
                    }
                    memcpy(KMEM + args + 16, d, 12);
                    memset(KMEM + args, 0, 16);
                    call_guest(cpu, fn, {args, args + 16, args + 32, data});
                    memcpy(&v[((size_t)y * n + x) * 4], KMEM + args, 16);
                }
            if (call_guest(cpu, rd32(vt + 4 * 19), {tex, face, l, lr, 0, 0}) == 0) {
                write_texels(fmt, v, n, n, rd32(lr + 4), rd32(lr));
                call_guest(cpu, rd32(vt + 4 * 20), {tex, face, l});
            }
        }
    }
    gfree(desc); gfree(lr); gfree(args);
    ret(c, 3, 0);
}

// ------------------------------------------------------------------ more maths
static void get3(uint32_t p, float v[3]) { memcpy(v, KMEM + p, 12); }
static void norm3(float v[3]) {
    float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0) for (int k = 0; k < 3; ++k) v[k] /= l;
}
static void cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0];
}
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// D3DXMatrixLookAtLH(pOut, pEye, pAt, pUp)
static void D3DXMatrixLookAtLH(KCpu* c) {
    float eye[3], at[3], up[3], z[3], x[3], y[3];
    get3(A(1), eye); get3(A(2), at); get3(A(3), up);
    for (int k = 0; k < 3; ++k) z[k] = at[k] - eye[k];
    norm3(z);
    cross3(up, z, x); norm3(x);
    cross3(z, x, y);
    float m[16] = {x[0], y[0], z[0], 0, x[1], y[1], z[1], 0, x[2], y[2], z[2], 0, -dot3(x, eye), -dot3(y, eye), -dot3(z, eye), 1};
    memcpy(KMEM + A(0), m, 64);
    ret(c, 4, A(0));
}
// D3DXMatrixOrthoLH(pOut, w, h, zn, zf)
static void D3DXMatrixOrthoLH(KCpu* c) {
    float w = argf(c, 1), h = argf(c, 2), zn = argf(c, 3), zf = argf(c, 4);
    float m[16] = {2 / w, 0, 0, 0, 0, 2 / h, 0, 0, 0, 0, 1 / (zf - zn), 0, 0, 0, zn / (zn - zf), 1};
    memcpy(KMEM + A(0), m, 64);
    ret(c, 5, A(0));
}
// D3DXMatrixPerspectiveOffCenterLH(pOut, l, r, b, t, zn, zf)
static void D3DXMatrixPerspectiveOffCenterLH(KCpu* c) {
    float l = argf(c, 1), r = argf(c, 2), b = argf(c, 3), t = argf(c, 4), zn = argf(c, 5), zf = argf(c, 6);
    float m[16] = {2 * zn / (r - l), 0, 0, 0, 0, 2 * zn / (t - b), 0, 0,
                   (l + r) / (l - r), (t + b) / (b - t), zf / (zf - zn), 1, 0, 0, zn * zf / (zn - zf), 0};
    memcpy(KMEM + A(0), m, 64);
    ret(c, 7, A(0));
}
// D3DXMatrixReflect(pOut, pPlane): reflection about the (normalised) plane
static void D3DXMatrixReflect(KCpu* c) {
    float p[4];
    memcpy(p, KMEM + A(1), 16);
    float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    if (l > 0) for (int k = 0; k < 4; ++k) p[k] /= l;
    float a = p[0], b = p[1], cc = p[2], d = p[3];
    float m[16] = {1 - 2 * a * a, -2 * a * b, -2 * a * cc, 0, -2 * b * a, 1 - 2 * b * b, -2 * b * cc, 0,
                   -2 * cc * a, -2 * cc * b, 1 - 2 * cc * cc, 0, -2 * d * a, -2 * d * b, -2 * d * cc, 1};
    memcpy(KMEM + A(0), m, 64);
    ret(c, 2, A(0));
}
// D3DXPlaneTransform(pOut, pPlane, pM): the plane as a row vector times M (M is the inverse transpose)
static void D3DXPlaneTransform(KCpu* c) {
    float p[4], m[16], o[4];
    memcpy(p, KMEM + A(1), 16);
    memcpy(m, KMEM + A(2), 64);
    for (int k = 0; k < 4; ++k) o[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] + p[3] * m[12 + k];
    memcpy(KMEM + A(0), o, 16);
    ret(c, 3, A(0));
}
// D3DXVec2Normalize(pOut, pV)
static void D3DXVec2Normalize(KCpu* c) {
    float v[2];
    memcpy(v, KMEM + A(1), 8);
    float l = std::sqrt(v[0] * v[0] + v[1] * v[1]);
    if (l > 0) { v[0] /= l; v[1] /= l; } else v[0] = v[1] = 0;
    memcpy(KMEM + A(0), v, 8);
    ret(c, 2, A(0));
}
// D3DXVec3Normalize(pOut, pV)
static void D3DXVec3Normalize(KCpu* c) {
    float v[3];
    get3(A(1), v);
    float l = std::sqrt(dot3(v, v));
    if (l > 0) for (int k = 0; k < 3; ++k) v[k] /= l;
    else v[0] = v[1] = v[2] = 0;
    memcpy(KMEM + A(0), v, 12);
    ret(c, 2, A(0));
}
// D3DXVec3Hermite(pOut, pV1, pT1, pV2, pT2, s)
static void D3DXVec3Hermite(KCpu* c) {
    float v1[3], t1[3], v2[3], t2[3], o[3], s = argf(c, 5);
    get3(A(1), v1); get3(A(2), t1); get3(A(3), v2); get3(A(4), t2);
    float s2 = s * s, s3 = s2 * s;
    float h1 = 2 * s3 - 3 * s2 + 1, h2 = s3 - 2 * s2 + s, h3 = -2 * s3 + 3 * s2, h4 = s3 - s2;
    for (int k = 0; k < 3; ++k) o[k] = h1 * v1[k] + h2 * t1[k] + h3 * v2[k] + h4 * t2[k];
    memcpy(KMEM + A(0), o, 12);
    ret(c, 6, A(0));
}

static void unknown_qi(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }

#undef A

void register_d3dx9() {
#define R(n) reg_import("d3dx9_43.dll", #n, n)
    R(D3DXGetShaderConstantTable); R(D3DXCreateTextureFromFileInMemoryEx); R(D3DXCreateCubeTextureFromFileInMemoryEx);
    R(D3DXCreateVolumeTextureFromFileInMemoryEx); R(D3DXCreateTexture); R(D3DXCreateCubeTexture); R(D3DXCreateVolumeTexture);
    R(D3DXFilterTexture); R(D3DXLoadSurfaceFromSurface); R(D3DXSaveSurfaceToFileA); R(D3DXSaveTextureToFileA);
    R(D3DXVec4Transform); R(D3DXMatrixPerspectiveFovLH); R(D3DXMatrixMultiply); R(D3DXMatrixInverse);
    R(D3DXGetImageInfoFromFileInMemory); R(D3DXGetImageInfoFromFileA); R(D3DXLoadSurfaceFromFileInMemory);
    R(D3DXFillTexture); R(D3DXFillCubeTexture); R(D3DXMatrixLookAtLH); R(D3DXMatrixOrthoLH);
    R(D3DXMatrixPerspectiveOffCenterLH); R(D3DXMatrixReflect); R(D3DXPlaneTransform); R(D3DXVec2Normalize);
    R(D3DXVec3Normalize); R(D3DXVec3Hermite); R(D3DXCreateTextureFromFileExA); R(D3DXCreateCubeTextureFromFileExA);
    R(D3DXLoadSurfaceFromMemory); R(D3DXFillVolumeTexture); R(D3DXCreateVolumeTextureFromFileExA);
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
