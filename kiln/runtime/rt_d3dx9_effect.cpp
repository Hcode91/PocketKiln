// PocketKiln runtime - the D3DX9 effects framework: ID3DXEffect and ID3DXEffectPool for compiled effects (fx_2_0
// binaries, the .fxo / .bfx files games ship), D3DXCreateEffect and D3DXCreateEffectPool.
//
// An effect is read into parameters (with annotations, arrays and structs), techniques, passes and their states, and
// the objects they use (shaders, strings). Applying a pass sets its states on the device through the device's own
// COM interface (or the game's ID3DXEffectStateManager), so the effect works with everything rt_d3d9.cpp does:
// render, texture-stage and sampler states, textures, transforms, lights, materials, shaders and their constants.
// Shader constants come from the effect's parameters by the names in each shader's constant table (CTAB), and from
// its preshader: the part of the shader the compiler moved to the CPU (PRES/FXLC), run here as the D3DX runtime does.
// States whose value is an expression (FXLC) or an array selection are worked out the same way.
//
// The file layout and the meaning of the preshader code follow Wine's d3dx9 (dlls/d3dx9_36/effect.c, preshader.c),
// read for reference; this is PocketKiln's own implementation.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <strings.h>

#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace krt {

void com_addref_obj(uint32_t obj);   // rt_core.cpp

#define A(n) arg(c, n)

namespace {
bool g_fast_effects = false;

constexpr uint32_t S_OK_ = 0, E_FAIL_ = 0x80004005u, E_NOTIMPL_ = 0x80004001u, D3DERR_INVALIDCALL_ = 0x8876086Cu,
                   D3DXERR_INVALIDDATA_ = 0x88760B59u;

// D3DXPARAMETER_CLASS / D3DXPARAMETER_TYPE
enum : uint32_t { PC_SCALAR, PC_VECTOR, PC_MATRIX_ROWS, PC_MATRIX_COLUMNS, PC_OBJECT, PC_STRUCT };
enum : uint32_t {
    PT_VOID, PT_BOOL, PT_INT, PT_FLOAT, PT_STRING, PT_TEXTURE, PT_TEXTURE1D, PT_TEXTURE2D, PT_TEXTURE3D, PT_TEXTURECUBE,
    PT_SAMPLER, PT_SAMPLER1D, PT_SAMPLER2D, PT_SAMPLER3D, PT_SAMPLERCUBE, PT_PIXELSHADER, PT_VERTEXSHADER
};
bool is_sampler(uint32_t t) { return t >= PT_SAMPLER && t <= PT_SAMPLERCUBE; }
bool is_texture(uint32_t t) { return t >= PT_TEXTURE && t <= PT_TEXTURECUBE; }
bool is_shader(uint32_t t) { return t == PT_PIXELSHADER || t == PT_VERTEXSHADER; }

// ------------------------------------------------------------------ the state table
// Each state of a pass or sampler names an entry here: what kind of device state it sets, and which one.
enum StateClass { SC_LIGHTENABLE, SC_FVF, SC_LIGHT, SC_MATERIAL, SC_NPATCHMODE, SC_PIXELSHADER, SC_RENDERSTATE,
                  SC_SETSAMPLER, SC_SAMPLERSTATE, SC_TEXTURE, SC_TEXTURESTAGE, SC_TRANSFORM, SC_VERTEXSHADER,
                  SC_SHADERCONST };
struct StateKind { StateClass cls; uint32_t op; };
enum { SCT_VSFLOAT, SCT_VSBOOL, SCT_VSINT, SCT_PSFLOAT, SCT_PSBOOL, SCT_PSINT };

std::vector<StateKind> make_state_table() {
    std::vector<StateKind> t;
    // render states, in the effect format's order (D3DRS_ values)
    static const uint16_t rs[] = {7, 8, 9, 14, 15, 16, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 34, 35, 36, 37, 38, 48,
        52, 53, 54, 55, 56, 57, 58, 59, 60, 128, 129, 130, 131, 132, 133, 134, 135, 198, 199, 200, 201, 202, 203, 204, 205,
        136, 137, 139, 140, 141, 142, 143, 145, 146, 147, 148, 151, 152, 154, 155, 166, 156, 157, 158, 159, 160, 161, 162,
        163, 165, 167, 168, 170, 171, 172, 173, 174, 175, 176, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189,
        190, 191, 192, 193, 194, 195, 206, 207, 208, 209};
    for (uint16_t r : rs) t.push_back({SC_RENDERSTATE, r});
    static const uint8_t tss[] = {1, 26, 2, 3, 4, 27, 5, 6, 28, 7, 8, 9, 10, 11, 22, 23, 24, 32};   // D3DTSS_
    for (uint8_t s : tss) t.push_back({SC_TEXTURESTAGE, s});
    t.push_back({SC_NPATCHMODE, 0});
    t.push_back({SC_FVF, 0});
    for (uint32_t ts : {3u, 2u, 256u, 16u}) t.push_back({SC_TRANSFORM, ts});   // projection, view, world, texture0
    for (uint32_t m = 0; m < 5; ++m) t.push_back({SC_MATERIAL, m});
    for (uint32_t l = 0; l < 13; ++l) t.push_back({SC_LIGHT, l});
    t.push_back({SC_LIGHTENABLE, 0});
    t.push_back({SC_VERTEXSHADER, 0});
    t.push_back({SC_PIXELSHADER, 0});
    for (uint32_t k : {SCT_VSFLOAT, SCT_VSBOOL, SCT_VSINT, SCT_VSFLOAT, SCT_VSFLOAT, SCT_VSFLOAT, SCT_VSFLOAT, SCT_VSFLOAT,
                       SCT_PSFLOAT, SCT_PSBOOL, SCT_PSINT, SCT_PSFLOAT, SCT_PSFLOAT, SCT_PSFLOAT, SCT_PSFLOAT, SCT_PSFLOAT})
        t.push_back({SC_SHADERCONST, (uint32_t)k});
    t.push_back({SC_TEXTURE, 0});
    for (uint32_t s = 1; s <= 13; ++s) t.push_back({SC_SAMPLERSTATE, s});   // D3DSAMP_ADDRESSU .. DMAPOFFSET
    t.push_back({SC_SETSAMPLER, 0});
    return t;
}
const std::vector<StateKind>& state_table() { static std::vector<StateKind> t = make_state_table(); return t; }

// ------------------------------------------------------------------ data model
struct Root { std::shared_ptr<std::vector<uint8_t>> buf; };   // a parameter tree's values (shared ones: the pool's)
struct Sampler;
struct Eval;

struct Param {
    std::string name, semantic, full_name;
    uint32_t cls = 0, type = 0, rows = 0, cols = 0, elements = 0, member_count = 0, flags = 0, bytes = 0;
    std::vector<Param> members;   // array elements, or struct members
    std::vector<Param> annos;     // top-level parameters only
    Root* root = nullptr;
    uint32_t off = 0;             // where its value starts in the root's buffer
    std::shared_ptr<Sampler> sampler;   // sampler parameters: their states
    uint32_t object_id = ~0u;
    std::unique_ptr<Eval> eval;   // shaders: constants and preshader; FXLC states: the expression
    uint32_t handle = 0, gname = 0, gsemantic = 0;
    bool top = false;
    uint8_t* data() { return root && root->buf && off + bytes <= root->buf->size() ? root->buf->data() + off : nullptr; }
    uint32_t u32(uint32_t i = 0) { uint8_t* d = data(); uint32_t v = 0; if (d && 4 * i + 4 <= bytes) memcpy(&v, d + 4 * i, 4); return v; }
};

enum StateType { ST_CONSTANT, ST_PARAMETER, ST_FXLC, ST_ARRAY_SELECTOR };
struct State {
    uint32_t op = 0, index = 0;
    StateType type = ST_CONSTANT;
    Param param;
    Param* ref = nullptr;
    std::unique_ptr<Root> root;
};
struct Sampler { std::vector<State> states; };

struct Pass {
    std::string name;
    std::vector<Param> annos;
    std::vector<State> states;
    uint32_t handle = 0, gname = 0;
};
struct Technique {
    std::string name;
    std::vector<Param> annos;
    std::vector<Pass> passes;
    uint32_t handle = 0, gname = 0;
};
struct Object { std::vector<uint8_t> data; Param* param = nullptr; uint32_t gcopy = 0; };

// ------------------------------------------------------------------ constant tables (CTAB)
// The registers a shader (or preshader) reads, by name, with their type so values can be laid out in them.
struct CType {
    uint32_t cls = 0, type = 0, rows = 0, cols = 0, elements = 0;
    std::vector<CType> members;
};
struct CConst { std::string name; uint32_t regset = 0, reg = 0, count = 0; CType t; };

const uint32_t* find_comment(const uint32_t* p, size_t count, uint32_t fourcc, uint32_t* size) {
    while (count > 2 && (*p & 0xFFFF) == 0xFFFE) {
        uint32_t sz = *p >> 16;
        if (!sz || sz + 1 > count) break;
        if (p[1] == fourcc) { *size = sz; return p + 2; }
        count -= sz + 1;
        p += sz + 1;
    }
    return nullptr;
}

bool read_ctype(const uint8_t* base, size_t size, uint32_t off, CType& t, int depth = 0) {
    if (off + 16 > size || depth > 8) return false;
    auto u16 = [&](uint32_t o) { uint16_t v; memcpy(&v, base + o, 2); return (uint32_t)v; };
    t.cls = u16(off); t.type = u16(off + 2); t.rows = u16(off + 4); t.cols = u16(off + 6); t.elements = u16(off + 8);
    uint32_t nm = u16(off + 10), mi; memcpy(&mi, base + off + 12, 4);
    for (uint32_t i = 0; i < nm; ++i) {
        if (mi + 8 * i + 8 > size) return false;
        uint32_t to; memcpy(&to, base + mi + 8 * i + 4, 4);
        CType m;
        if (!read_ctype(base, size, to, m, depth + 1)) return false;
        t.members.push_back(std::move(m));
    }
    return true;
}

// comment-token list starting at p (count words): the CTAB in it
std::vector<CConst> read_ctab(const uint32_t* p, size_t count) {
    std::vector<CConst> out;
    uint32_t sz = 0;
    const uint32_t* ct = find_comment(p, count, 0x42415443u /* CTAB */, &sz);
    if (!ct || sz < 8) return out;
    const uint8_t* base = (const uint8_t*)ct;
    size_t size = (size_t)(sz - 1) * 4;
    uint32_t n, info;
    memcpy(&n, base + 12, 4);
    memcpy(&info, base + 16, 4);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t e = info + 20 * i;
        if (e + 20 > size) break;
        CConst k;
        uint32_t name_off, type_off;
        uint16_t rs, ri, rc;
        memcpy(&name_off, base + e, 4); memcpy(&rs, base + e + 4, 2); memcpy(&ri, base + e + 6, 2); memcpy(&rc, base + e + 8, 2);
        memcpy(&type_off, base + e + 12, 4);
        if (name_off < size) k.name.assign((const char*)base + name_off, strnlen((const char*)base + name_off, size - name_off));
        k.regset = rs; k.reg = ri; k.count = rc;
        if (!read_ctype(base, size, type_off, k.t)) continue;
        out.push_back(std::move(k));
    }
    return out;
}

// ------------------------------------------------------------------ preshaders
enum Table { T_IMMED, T_CONST, T_INPUT, T_OCONST, T_OBCONST, T_OICONST, T_TEMP, T_COUNT };
struct Reg { int table = T_COUNT; uint32_t offset = 0; };
struct Operand { Reg reg, index; };
struct Ins { uint32_t op = 0; uint32_t nin = 0; bool scalar = false; uint32_t comps = 1; Operand in[8]; Operand out; };

struct Regs {
    std::vector<double> immed;
    std::vector<float> f[T_COUNT];    // CONST, INPUT, OCONST, TEMP (floats)
    std::vector<int32_t> i;           // OICONST
    std::vector<uint32_t> b;          // OBCONST
    double get(int t, uint32_t o) const {
        switch (t) {
        case T_IMMED: return o < immed.size() ? immed[o] : 0.0;
        case T_OICONST: return o < i.size() ? i[o] : 0;
        case T_OBCONST: return o < b.size() ? b[o] : 0;
        default: return o < f[t].size() ? f[t][o] : 0.0;
        }
    }
    void set(int t, uint32_t o, double v) {
        switch (t) {
        case T_IMMED: if (o >= immed.size()) immed.resize(o + 1); immed[o] = v; break;
        case T_OICONST: if (o >= i.size()) i.resize(o + 4); i[o] = (int32_t)lrint(v); break;
        case T_OBCONST: if (o >= b.size()) b.resize(o + 1); b[o] = v != 0.0; break;
        default: if (o >= f[t].size()) f[t].resize((o | 3) + 1); f[t][o] = (float)v; break;
        }
    }
    size_t regs(int t) const {   // registers in a table
        switch (t) {
        case T_IMMED: return immed.size() / 4;
        case T_OICONST: return i.size() / 4;
        case T_OBCONST: return b.size();
        default: return f[t].size() / 4;
        }
    }
};
uint32_t comps_per_reg(int t) { return t == T_OBCONST ? 1 : 4; }

struct Input { CConst c; Param* p = nullptr; };
struct Eval {
    uint32_t ptype = 0;         // the parameter type this evaluates for (VS/PS shader, or the state's type)
    std::vector<Ins> ins;
    std::vector<Input> pres_in, shader_in;
    Regs r;
    std::vector<std::pair<int, std::pair<uint32_t, uint32_t>>> uploads;   // (table, (first register, count))
};

double op_eval(uint32_t op, const double* a, uint32_t n) {
    switch (op) {
    case 0x100: return a[0];
    case 0x101: return -a[0];
    case 0x103: return 1.0 / a[0];
    case 0x104: return a[0] - floor(a[0]);
    case 0x105: return pow(2.0, a[0]);
    case 0x106: { double v = fabs(a[0]); return v == 0.0 ? -INFINITY : log2(v); }
    case 0x107: { double v = fabs(a[0]); return v == 0.0 ? INFINITY : 1.0 / sqrt(v); }
    case 0x108: return sin(a[0]);
    case 0x109: return cos(a[0]);
    case 0x10a: return asin(a[0]);
    case 0x10b: return acos(a[0]);
    case 0x10c: return atan(a[0]);
    case 0x200: return fmin(a[0], a[1]);
    case 0x201: return fmax(a[0], a[1]);
    case 0x202: return a[0] < a[1] ? 1.0 : 0.0;
    case 0x203: return a[0] >= a[1] ? 1.0 : 0.0;
    case 0x204: return a[0] + a[1];
    case 0x205: return a[0] * a[1];
    case 0x206: return atan2(a[0], a[1]);
    case 0x208: return 0.0;   // div: as the D3DX runtime has it
    case 0x300: return a[0] >= 0.0 ? a[1] : a[2];
    case 0x500: { double s = 0; for (uint32_t i = 0; i < n; ++i) s += a[i] * a[n + i]; return s; }
    case 0x70e: return n == 6 ? a[0] * a[3] + a[1] * a[4] + a[2] * a[5] : a[0] * a[4] + a[1] * a[5] + a[2] * a[6] + a[3] * a[7];
    }
    return 0.0;
}
bool op_known(uint32_t op, uint32_t nin) {
    switch (op) {
    case 0x100: case 0x101: case 0x103: case 0x104: case 0x105: case 0x106: case 0x107: case 0x108: case 0x109:
    case 0x10a: case 0x10b: case 0x10c: return nin == 1;
    case 0x200: case 0x201: case 0x202: case 0x203: case 0x204: case 0x205: case 0x206: case 0x208: case 0x500: return nin == 2;
    case 0x300: return nin == 3;
    case 0x70e: return nin == 6 || nin == 8;
    }
    return false;
}

const uint32_t* parse_reg(const uint32_t* p, Reg& r) {
    static const int tab[8] = {T_COUNT, T_IMMED, T_CONST, T_INPUT, T_OCONST, T_OBCONST, T_OICONST, T_TEMP};
    if (p[0] >= 8 || tab[p[0]] == T_COUNT) return nullptr;
    r.table = tab[p[0]];
    r.offset = p[1];
    return p + 2;
}
const uint32_t* parse_operand(const uint32_t* p, size_t count, Operand& o) {
    if (count < 3 || (p[0] && count < 5)) return nullptr;
    if (p[0]) {
        if (p[0] != 1) return nullptr;
        if (!(p = parse_reg(p + 1, o.index))) return nullptr;
    } else { o.index.table = T_COUNT; ++p; }
    if (!(p = parse_reg(p, o.reg))) return nullptr;
    if (o.reg.table == T_OBCONST) o.reg.offset /= 4;
    return p;
}

// pres: the preshader's words (its version token first)
bool parse_preshader(Eval& ev, const uint32_t* pres, size_t count, std::string& err) {
    if (!count) return true;
    uint32_t sz = 0;
    if (const uint32_t* lit = find_comment(pres + 1, count - 1, 0x54494c43u /* CLIT */, &sz)) {
        uint32_t n = lit[0];
        if (n > (sz - 1) / 2) { err = "bad CLIT"; return false; }
        ev.r.immed.resize(n);
        memcpy(ev.r.immed.data(), lit + 1, n * 8);
    }
    const uint32_t* code = find_comment(pres + 1, count - 1, 0x434c5846u /* FXLC */, &sz);
    if (!code) return true;
    uint32_t n = *code++;
    size_t left = sz - 1;
    for (uint32_t i = 0; i < n; ++i) {
        if (left < 2) { err = "FXLC ends early"; return false; }
        Ins in;
        uint32_t raw = code[0];
        in.op = (raw & 0x7ff00000u) >> 20;
        in.comps = raw & 0xffff;
        in.scalar = (raw & 0x80000000u) != 0;
        in.nin = code[1];
        code += 2; left -= 2;
        if (in.comps < 1 || in.comps > 4 || in.nin > 8 || !op_known(in.op, in.nin)) {
            char b[96]; snprintf(b, sizeof b, "unknown preshader instruction %#x with %u inputs", in.op, in.nin); err = b; return false;
        }
        for (uint32_t k = 0; k <= in.nin; ++k) {
            Operand& o = k < in.nin ? in.in[k] : in.out;
            const uint32_t* q = parse_operand(code, left, o);
            if (!q) { err = "bad preshader operand"; return false; }
            left -= q - code; code = q;
        }
        ev.ins.push_back(in);
    }
    // its inputs: a constant table of its own, in the same comment list
    for (CConst& k : read_ctab(pres + 1, count - 1)) ev.pres_in.push_back({k, nullptr});
    return true;
}

void run_preshader(Eval& ev) {
    Regs& r = ev.r;
    double a[8];
    for (const Ins& in : ev.ins) {
        auto arg = [&](const Operand& o, uint32_t comp) {
            uint32_t base = 0;
            if (o.index.table != T_COUNT) base = (uint32_t)lrint(r.get(o.index.table, o.index.offset));
            uint32_t off = base * comps_per_reg(o.reg.table) + o.reg.offset + comp;
            size_t regs = r.regs(o.reg.table), reg = off / comps_per_reg(o.reg.table);
            if (o.index.table != T_COUNT && regs && reg >= regs) {   // out of range: wrapped, as the D3DX runtime does
                size_t wrap = regs;
                if (o.reg.table == T_CONST) for (wrap = 1; wrap < regs; wrap <<= 1) {}
                reg %= wrap;
                if (reg >= regs) return 0.0;
                off = (uint32_t)(reg * comps_per_reg(o.reg.table) + off % comps_per_reg(o.reg.table));
            }
            return r.get(o.reg.table, off);
        };
        if (in.op == 0x500) {   // dot: all components in, one out
            for (uint32_t k = 0; k < 2; ++k)
                for (uint32_t j = 0; j < in.comps; ++j) a[k * in.comps + j] = arg(in.in[k], in.scalar && !k ? 0 : j);
            r.set(in.out.reg.table, in.out.reg.offset, op_eval(in.op, a, in.comps));
            continue;
        }
        for (uint32_t j = 0; j < in.comps; ++j) {
            for (uint32_t k = 0; k < in.nin; ++k) a[k] = arg(in.in[k], in.scalar && !k ? 0 : j);
            r.set(in.out.reg.table, in.out.reg.offset + j, op_eval(in.op, a, in.nin));
        }
    }
}

// a parameter's value as a float / int (its own type converted)
double param_num(Param& p, uint32_t i) {
    uint32_t v = p.u32(i);
    if (p.type == PT_FLOAT) { float f; memcpy(&f, &v, 4); return f; }
    if (p.type == PT_BOOL) return v ? 1.0 : 0.0;
    return (double)(int32_t)v;
}

// Lays a parameter's value into registers as the constant's type says (matrices by row or column, arrays, structs).
void put_value(Regs& r, int table, const CType& t, Param& p, uint32_t& reg, uint32_t end, bool in_array = false) {
    if (reg >= end) return;
    if (!in_array && t.elements > 1) {
        CType el = t; el.elements = 1;
        uint32_t n = p.elements ? std::min<uint32_t>(p.elements, t.elements) : 1;
        for (uint32_t i = 0; i < n && reg < end; ++i) put_value(r, table, el, p.elements ? p.members[i] : p, reg, end, true);
        return;
    }
    if (t.cls == PC_STRUCT) {
        for (size_t i = 0; i < t.members.size() && i < p.members.size() && reg < end; ++i) put_value(r, table, t.members[i], p.members[i], reg, end);
        return;
    }
    if (p.elements && !p.members.empty()) { put_value(r, table, t, p.members[0], reg, end, true); return; }
    // Full float4 rows already have the register layout. Column-major matrices,
    // partial rows and conversions still need the component-wise path below.
    if (g_fast_effects && (table == T_OCONST || table == T_CONST) && p.type == PT_FLOAT &&
        p.cols == 4 && p.rows >= 1 && p.rows <= 4 && p.bytes >= p.rows * 16 &&
        ((t.cls == PC_VECTOR && p.rows == 1) || (t.cls == PC_MATRIX_ROWS && t.rows == p.rows))) {
        if (auto* src = p.data()) {
            uint32_t rows = std::min(p.rows, end - reg);
            auto& dst = r.f[table];
            if (dst.size() < (reg + rows) * 4) dst.resize((reg + rows) * 4);
            memcpy(dst.data() + reg * 4, src, rows * 16);
            reg += rows;
            return;
        }
    }
    auto val = [&](uint32_t row, uint32_t col) { return row < p.rows && col < p.cols ? param_num(p, row * p.cols + col) : 0.0; };
    uint32_t cpr = comps_per_reg(table);
    if (cpr == 1) {   // bools: one register a component
        for (uint32_t i = 0; i < std::max(1u, t.rows * t.cols) && reg < end; ++i) r.set(table, reg++, val(i / std::max(1u, p.cols), i % std::max(1u, p.cols)));
        return;
    }
    if (t.cls == PC_MATRIX_COLUMNS) {
        for (uint32_t c = 0; c < t.cols && reg < end; ++c, ++reg)
            for (uint32_t row = 0; row < 4; ++row) r.set(table, reg * 4 + row, row < t.rows ? val(row, c) : 0.0);
    } else if (t.cls == PC_MATRIX_ROWS) {
        for (uint32_t row = 0; row < t.rows && reg < end; ++row, ++reg)
            for (uint32_t c = 0; c < 4; ++c) r.set(table, reg * 4 + c, c < t.cols ? val(row, c) : 0.0);
    } else {   // scalar / vector: one register
        uint32_t n = std::max(1u, p.rows * p.cols);
        for (uint32_t c = 0; c < 4; ++c) r.set(table, reg * 4 + c, c < n ? param_num(p, c) : 0.0);
        ++reg;
    }
}

int pres_table(uint32_t regset) { return regset == 0 ? T_OBCONST : regset == 1 ? T_OICONST : regset == 2 ? T_CONST : T_COUNT; }
int shader_table(uint32_t regset) { return regset == 0 ? T_OBCONST : regset == 1 ? T_OICONST : regset == 2 ? T_OCONST : T_COUNT; }

void load_inputs(Regs& r, std::vector<Input>& in, int (*table_of)(uint32_t)) {
    for (Input& i : in) {
        if (!i.p || i.p->cls == PC_OBJECT) continue;
        int t = table_of(i.c.regset);
        if (t == T_COUNT) continue;
        uint32_t reg = i.c.reg;
        put_value(r, t, i.c.t, *i.p, reg, i.c.reg + i.c.count);
    }
}

// ------------------------------------------------------------------ the effect
struct Pool {
    std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> shared;
};

struct Effect {
    uint32_t self = 0, device = 0, pool_obj = 0, manager = 0;
    Pool* pool = nullptr;
    std::vector<Param> params;
    std::vector<Technique> techniques;
    std::vector<Object> objects;
    std::deque<Root> roots;
    std::unordered_map<std::string, Param*> by_name;
    std::unordered_map<uint32_t, Param*> param_handles;
    std::unordered_map<uint32_t, Technique*> tech_handles;
    std::unordered_map<uint32_t, Pass*> pass_handles;
    Technique* current = nullptr;
    Pass* active_pass = nullptr;
    bool begun = false;
    uint32_t begin_flags = 0, saved_state = 0;
    uint32_t version = 1, applied_version = 0;
    // CommitChanges sends only what changed since the last pass was applied, as D3DX does: parameters carry a stamp
    // (g_param_stamp) when set, and a commit sends the states and constants whose parameters are newer than it
    uint32_t commit_stamp = 0;
    bool only_changed = false;
    uint8_t light[8][104] = {};
    uint32_t light_dirty = 0;
    uint8_t material[68] = {};
    bool material_dirty = false;
    uint32_t scratch = 0;   // guest memory for the pointer arguments of device calls
    uint32_t gcreator = 0;
};

std::mutex g_fx_mu;
ComClass c_effect{"ID3DXEffect", {}}, c_pool{"ID3DXEffectPool", {}};

Effect* FX(uint32_t obj) { return obj ? (Effect*)com_host(obj) : nullptr; }

Root* new_root(Effect& e, uint32_t bytes) {
    e.roots.push_back(Root{std::make_shared<std::vector<uint8_t>>(bytes)});
    return &e.roots.back();
}
void set_root(Param& p, Root* r, uint32_t off) {
    p.root = r; p.off = off;
    uint32_t o = off;
    for (Param& m : p.members) { set_root(m, r, o); o += m.bytes; }
}

// --- reading the binary
struct Reader {
    const uint8_t* data; size_t size;
    bool ok = true;
    uint32_t u32(size_t& at) { if (at + 4 > size) { ok = false; at = size; return 0; } uint32_t v; memcpy(&v, data + at, 4); at += 4; return v; }
    std::string name(uint32_t at) {
        size_t p = at;
        uint32_t n = u32(p);
        if (!n || p + n > size) return {};
        return std::string((const char*)data + p, strnlen((const char*)data + p, n));
    }
};

bool parse_typedef(Reader& rd, Param& p, size_t& at, const Param* parent, uint32_t flags) {
    p.flags = flags;
    if (!parent) {
        p.type = rd.u32(at); p.cls = rd.u32(at);
        p.name = rd.name(rd.u32(at));
        p.semantic = rd.name(rd.u32(at));
        p.elements = rd.u32(at);
        switch (p.cls) {
        case PC_VECTOR: p.cols = rd.u32(at); p.rows = rd.u32(at); p.bytes = 4 * p.rows * p.cols; break;
        case PC_SCALAR: case PC_MATRIX_ROWS: case PC_MATRIX_COLUMNS: p.rows = rd.u32(at); p.cols = rd.u32(at); p.bytes = 4 * p.rows * p.cols; break;
        case PC_STRUCT: p.member_count = rd.u32(at); break;
        case PC_OBJECT: p.bytes = is_sampler(p.type) ? 0 : 4; break;
        default: return false;
        }
    } else {
        p.type = parent->type; p.cls = parent->cls; p.name = parent->name; p.semantic = parent->semantic;
        p.elements = 0; p.member_count = parent->member_count; p.bytes = parent->bytes; p.rows = parent->rows; p.cols = parent->cols;
    }
    if (p.rows > 4 || p.cols > 4 || p.elements > 65536 || p.member_count > 4096) return false;
    if (p.elements) {
        size_t save = at;
        p.members.resize(p.elements);
        uint32_t total = 0;
        for (Param& m : p.members) { at = save; if (!parse_typedef(rd, m, at, &p, flags)) return false; total += m.bytes; }
        p.bytes = total;
    } else if (p.member_count) {
        p.members.resize(p.member_count);
        p.bytes = 0;
        for (Param& m : p.members) { if (!parse_typedef(rd, m, at, nullptr, flags)) return false; p.bytes += m.bytes; }
    }
    return rd.ok;
}

bool parse_state(Effect& e, Reader& rd, State& s, size_t& at);

// the value at `at` for a parameter (numbers were copied with the root; objects' ids and samplers' states read here)
bool parse_value(Effect& e, Reader& rd, Param& p, size_t& at) {
    if (p.elements) {
        for (Param& m : p.members) if (!parse_value(e, rd, m, at)) return false;
        return true;
    }
    if (p.cls == PC_STRUCT) {
        for (Param& m : p.members) if (!parse_value(e, rd, m, at)) return false;
        return true;
    }
    if (p.cls != PC_OBJECT) return true;
    if (is_sampler(p.type)) {
        p.sampler = std::make_shared<Sampler>();
        uint32_t n = rd.u32(at);
        if (n > 4096) return false;
        p.sampler->states.resize(n);
        for (State& s : p.sampler->states) if (!parse_state(e, rd, s, at)) return false;
        return true;
    }
    p.object_id = rd.u32(at);
    if (p.object_id >= e.objects.size()) return false;
    e.objects[p.object_id].param = &p;
    return rd.ok;
}

bool parse_init_value(Effect& e, Reader& rd, Param& p, uint32_t value_off) {
    Root* r = new_root(e, p.bytes);
    set_root(p, r, 0);
    if (p.cls != PC_OBJECT && p.bytes) {
        if (value_off + p.bytes > rd.size) return false;
        memcpy(r->buf->data(), rd.data + value_off, p.bytes);
    }
    size_t at = value_off;
    return parse_value(e, rd, p, at);
}

bool parse_annotation(Effect& e, Reader& rd, Param& a, size_t& at) {
    size_t t = rd.u32(at);
    uint32_t v = rd.u32(at);
    if (!parse_typedef(rd, a, t, nullptr, 2 /* D3DX_PARAMETER_ANNOTATION */)) return false;
    return parse_init_value(e, rd, a, v);
}

bool parse_state(Effect& e, Reader& rd, State& s, size_t& at) {
    s.op = rd.u32(at);
    if (s.op >= state_table().size()) { log("D3DX effect: unknown state %u", s.op); return false; }
    s.index = rd.u32(at);
    size_t t = rd.u32(at);
    uint32_t v = rd.u32(at);
    if (!parse_typedef(rd, s.param, t, nullptr, 0)) return false;
    StateClass sc = state_table()[s.op].cls;
    if ((sc == SC_VERTEXSHADER || sc == SC_PIXELSHADER || sc == SC_TEXTURE) && s.param.bytes < 4) s.param.bytes = 4;
    return parse_init_value(e, rd, s.param, v);
}

void make_eval(Effect& e, Param& p, const uint8_t* code, size_t size, uint32_t type);

void create_object(Effect& e, Object& o) {
    Param* p = o.param;
    if (!p || !p->data()) return;
    KCpu* c = cpu_current();
    if (p->type == PT_STRING) {
        std::string s((const char*)o.data.data(), strnlen((const char*)o.data.data(), o.data.size()));
        uint32_t g = gstrdup(s);
        memcpy(p->data(), &g, 4);
    } else if (is_shader(p->type) && o.data.size() >= 4) {
        if (!o.gcopy) { o.gcopy = galloc((uint32_t)o.data.size()); memcpy(hptr(o.gcopy), o.data.data(), o.data.size()); }
        uint32_t out = galloc(4, true);
        uint32_t vt = rd32(e.device);
        uint32_t hr = call_guest(c, rd32(vt + 4 * (p->type == PT_VERTEXSHADER ? 91 : 106)), {e.device, o.gcopy, out});
        uint32_t sh = hr ? 0 : rd32(out);
        gfree(out);
        if (!sh) log("D3DX effect: the device didn't create a %s shader (%#x)", p->type == PT_VERTEXSHADER ? "vertex" : "pixel", hr);
        memcpy(p->data(), &sh, 4);
    }
}

void make_eval(Effect& e, Param& p, const uint8_t* code, size_t size, uint32_t type) {
    auto ev = std::make_unique<Eval>();
    ev->ptype = type;
    const uint32_t* w = (const uint32_t*)code;
    size_t count = size / 4;
    std::string err;
    if (is_shader(type)) {
        if (!count || (w[0] & 0xFFFE0000u) != 0xFFFE0000u) return;
        uint32_t psz = 0;
        if (const uint32_t* pres = find_comment(w + 1, count - 1, 0x53455250u /* PRES */, &psz))
            if (!parse_preshader(*ev, pres, psz, err)) log("D3DX effect: preshader of %s not read: %s", p.name.c_str(), err.c_str());
        for (CConst& k : read_ctab(w + 1, count - 1)) {
            auto it = e.by_name.find(k.name);
            ev->shader_in.push_back({k, it == e.by_name.end() ? nullptr : it->second});
        }
    } else if (!parse_preshader(*ev, w, count, err)) {
        log("D3DX effect: expression for %s not read: %s", p.name.c_str(), err.c_str());
        return;
    }
    for (Input& i : ev->pres_in) { auto it = e.by_name.find(i.c.name); if (it != e.by_name.end()) i.p = it->second; }
    if (kiln_switch("KILN_FXLOG") && is_shader(type)) {   // debug: what a shader reads, and from where
        std::string m;
        for (Input& i : ev->shader_in) { char b[160]; snprintf(b, sizeof b, " %s%s@%u:%u%s", i.c.regset == 2 ? "c" : i.c.regset == 1 ? "i" : "b", i.c.name.c_str(), i.c.reg, i.c.count, i.p ? "" : "(none)"); m += b; }
        std::string pi;
        for (Input& i : ev->pres_in) { char b[160]; snprintf(b, sizeof b, " %s@%u:%u%s", i.c.name.c_str(), i.c.reg, i.c.count, i.p ? "" : "(none)"); pi += b; }
        std::string po;
        for (Ins& in : ev->ins) {
            char b[160]; int n = snprintf(b, sizeof b, " [op%X x%u t%d.%u <-", in.op, in.comps, in.out.reg.table, in.out.reg.offset);
            for (uint32_t k = 0; k < in.nin && n < 140; ++k) n += snprintf(b + n, sizeof b - n, " t%d.%u", in.in[k].reg.table, in.in[k].reg.offset);
            snprintf(b + n, sizeof b - n, "]"); po += b;
        }
        if (!ev->r.immed.empty()) { po += " immed:"; for (double v : ev->r.immed) { char b[24]; snprintf(b, sizeof b, " %g", v); po += b; } }
        log("fx %08X shader %s:%s | pres in:%s | pres out:%s", e.self, p.name.c_str(), m.c_str(), pi.c_str(), po.c_str());
    }
    // the registers sent to the shader: its inputs' ranges, and the preshader's outputs
    if (is_shader(type)) {
        std::map<int, std::vector<bool>> used;
        for (Input& i : ev->shader_in) {
            int t = shader_table(i.c.regset);
            if (t == T_COUNT || !i.p || i.p->cls == PC_OBJECT) continue;
            auto& u = used[t];
            if (u.size() < i.c.reg + i.c.count) u.resize(i.c.reg + i.c.count);
            for (uint32_t k = 0; k < i.c.count; ++k) u[i.c.reg + k] = true;
        }
        for (Ins& in : ev->ins) {
            int t = in.out.reg.table;
            if (t != T_OCONST && t != T_OICONST && t != T_OBCONST) continue;
            uint32_t reg = in.out.reg.offset / comps_per_reg(t);
            auto& u = used[t];
            if (u.size() <= reg) u.resize(reg + 1);
            u[reg] = true;
        }
        for (auto& [t, u] : used)
            for (uint32_t k = 0; k < u.size();) {
                if (!u[k]) { ++k; continue; }
                uint32_t s = k;
                while (k < u.size() && u[k]) ++k;
                ev->uploads.push_back({t, {s, k - s}});
            }
    }
    p.eval = std::move(ev);
}

bool parse_resource(Effect& e, Reader& rd, size_t& at) {
    uint32_t tech = rd.u32(at), index = rd.u32(at), element = rd.u32(at), state_i = rd.u32(at), usage = rd.u32(at);
    State* s = nullptr;
    if (tech == 0xFFFFFFFFu) {
        if (index >= e.params.size()) { log("D3DX effect: resource param %u out of range (%zu)", index, e.params.size()); return false; }
        Param* p = &e.params[index];
        if (element != 0xFFFFFFFFu && p->elements) {
            if (element >= p->elements) { log("D3DX effect: resource element %u out of range (%u)", element, p->elements); return false; }
            p = &p->members[element];
        }
        if (!p->sampler || state_i >= p->sampler->states.size()) { log("D3DX effect: resource sampler state %u missing", state_i); return false; }
        s = &p->sampler->states[state_i];
    } else {
        if (tech >= e.techniques.size() || index >= e.techniques[tech].passes.size()) {
            log("D3DX effect: resource tech %u pass %u out of range", tech, index);
            return false;
        }
        Pass& ps = e.techniques[tech].passes[index];
        if (state_i >= ps.states.size()) { log("D3DX effect: resource state %u out of range (%zu)", state_i, ps.states.size()); return false; }
        s = &ps.states[state_i];
    }
    Param& p = s->param;
    uint32_t n = rd.u32(at);
    if (!rd.ok || at + n > rd.size) { log("D3DX effect: resource size %u out of bounds", n); return false; }
    const uint8_t* rdata = rd.data + at;
    at += (n + 3) & ~3u;
    switch (usage) {
    case 0:
        if (is_shader(p.type)) {
            if (p.object_id >= e.objects.size()) { log("D3DX effect: shader state has no object (%u)", p.object_id); return false; }
            Object& o = e.objects[p.object_id];
            o.data.assign(rdata, rdata + n);
            s->type = ST_CONSTANT;
            o.param = &p;
            if (!o.data.empty()) { create_object(e, o); make_eval(e, p, o.data.data(), o.data.size(), p.type); }
        } else if (p.type == PT_BOOL || p.type == PT_INT || p.type == PT_FLOAT || p.type == PT_STRING) {
            s->type = ST_FXLC;
            make_eval(e, p, rdata, n, p.type);
        } else log("D3DX effect: state value of type %u not handled", p.type);
        break;
    case 1: {
        s->type = ST_PARAMETER;
        std::string nm((const char*)rdata, strnlen((const char*)rdata, n));
        auto it = e.by_name.find(nm);
        if (it == e.by_name.end()) { log("D3DX effect: state names a parameter %s that isn't there", nm.c_str()); return false; }
        s->ref = it->second;
        if (is_shader(s->ref->type) && !s->ref->eval && s->ref->object_id < e.objects.size()) {
            Object& ro = e.objects[s->ref->object_id];
            if (!ro.data.empty()) make_eval(e, *s->ref, ro.data.data(), ro.data.size(), s->ref->type);
        }
        break;
    }
    case 2: {
        s->type = ST_ARRAY_SELECTOR;
        if (n < 4) return false;
        uint32_t len; memcpy(&len, rdata, 4);
        size_t off = 4 + ((len + 3) & ~3u);
        if (4 + len > n || off > n) return false;
        std::string nm((const char*)rdata + 4, strnlen((const char*)rdata + 4, len));
        auto it = e.by_name.find(nm);
        if (it == e.by_name.end()) { log("D3DX effect: array selector names %s, which isn't there", nm.c_str()); return false; }
        s->ref = it->second;
        make_eval(e, p, rdata + off, n - off, PT_INT);
        if (is_shader(s->ref->type))
            for (Param& m : s->ref->members)
                if (!m.eval && m.object_id < e.objects.size() && !e.objects[m.object_id].data.empty())
                    make_eval(e, m, e.objects[m.object_id].data.data(), e.objects[m.object_id].data.size(), m.type);
        break;
    }
    default: log("D3DX effect: unknown resource use %u", usage); break;
    }
    return true;
}

void add_names(Effect& e, Param& p, const std::string& full) {
    p.full_name = full;
    e.by_name.emplace(full, &p);
    for (Param& a : p.annos) add_names(e, a, full + "@" + a.name);
    if (p.elements) for (uint32_t i = 0; i < p.members.size(); ++i) add_names(e, p.members[i], full + "[" + std::to_string(i) + "]");
    else for (Param& m : p.members) add_names(e, m, full + "." + m.name);
}

void give_handles(Effect& e, Param& p) {
    p.handle = galloc(4, true);
    e.param_handles[p.handle] = &p;
    for (Param& a : p.annos) give_handles(e, a);
    for (Param& m : p.members) give_handles(e, m);
}

bool parse_effect(Effect& e, const uint8_t* data, size_t size, uint32_t start) {
    Reader rd{data, size};
    size_t at = start;
    uint32_t nparams = rd.u32(at), ntech = rd.u32(at);
    rd.u32(at);   // shader count
    uint32_t nobj = rd.u32(at);
    if (!rd.ok || nparams > 65536 || ntech > 65536 || nobj > 1000000) return false;
    e.objects.resize(nobj);
    e.params.resize(nparams);
    for (Param& p : e.params) {
        size_t t = rd.u32(at);
        uint32_t v = rd.u32(at);
        uint32_t flags = rd.u32(at), nanno = rd.u32(at);
        if (nanno > 4096 || !parse_typedef(rd, p, t, nullptr, flags) || !parse_init_value(e, rd, p, v)) return false;
        p.top = true;
        p.annos.resize(nanno);
        for (Param& a : p.annos) if (!parse_annotation(e, rd, a, at)) return false;
        add_names(e, p, p.name);
    }
    e.techniques.resize(ntech);
    for (Technique& t : e.techniques) {
        t.name = rd.name(rd.u32(at));
        uint32_t nanno = rd.u32(at), npass = rd.u32(at);
        if (nanno > 4096 || npass > 4096) return false;
        t.annos.resize(nanno);
        for (Param& a : t.annos) if (!parse_annotation(e, rd, a, at)) return false;
        t.passes.resize(npass);
        for (Pass& ps : t.passes) {
            ps.name = rd.name(rd.u32(at));
            uint32_t pa = rd.u32(at), ns = rd.u32(at);
            if (pa > 4096 || ns > 4096) return false;
            ps.annos.resize(pa);
            for (Param& a : ps.annos) if (!parse_annotation(e, rd, a, at)) return false;
            ps.states.resize(ns);
            for (State& s : ps.states) if (!parse_state(e, rd, s, at)) return false;
        }
    }
    uint32_t nstrings = rd.u32(at), nres = rd.u32(at);
    if (!rd.ok) return false;
    for (uint32_t i = 0; i < nstrings; ++i) {
        uint32_t id = rd.u32(at);
        uint32_t n = rd.u32(at);
        if (id >= e.objects.size() || at + n > size) return false;
        e.objects[id].data.assign(data + at, data + at + n);
        at += (n + 3) & ~3u;
        create_object(e, e.objects[id]);
    }
    for (uint32_t i = 0; i < nres; ++i) if (!parse_resource(e, rd, at)) { log("D3DX effect: resource %u not read", i); return false; }
    // shaders that are parameters (VertexShader = <name>): create them where nothing else did
    for (Object& o : e.objects)
        if (o.param && is_shader(o.param->type) && !o.data.empty() && !o.param->u32()) {
            create_object(e, o);
            if (!o.param->eval) make_eval(e, *o.param, o.data.data(), o.data.size(), o.param->type);
        }
    return rd.ok;
}

// ------------------------------------------------------------------ applying states
// through the game's state manager when it set one, else straight to the device (method numbers of each)
enum DevCall { D_TRANSFORM, D_MATERIAL, D_LIGHT, D_LIGHTENABLE, D_RENDERSTATE, D_TEXTURE, D_TSS, D_SAMPLER, D_NPATCH,
               D_FVF, D_VS, D_VSF, D_VSI, D_VSB, D_PS, D_PSF, D_PSI, D_PSB };
uint32_t dev_call(Effect& e, DevCall k, std::initializer_list<uint32_t> args) {
    static const uint8_t dev_idx[] = {44, 49, 51, 53, 57, 65, 67, 69, 79, 89, 92, 94, 96, 98, 107, 109, 111, 113};
    uint32_t obj = e.manager ? e.manager : e.device;
    uint32_t idx = e.manager ? 3 + (uint32_t)k : dev_idx[k];
    if (g_fast_effects) {
        // The Witcher issues thousands of these per frame. Build the stdcall frame directly
        // from the argument list, keeping the same vtable lookup and dispatch as call_guest.
        if (args.size() < 1 || args.size() > 3) return E_FAIL_;
        KCpu* c = cpu_current();
        uint32_t fn = rd32(rd32(obj) + 4 * idx);
        uint32_t saved_esp = c->esp;
        for (auto it = args.end(); it != args.begin();) kpush(c, *--it);
        kpush(c, obj);
        kpush(c, KRET_MAGIC);
        kiln_call(c, fn);
        c->esp = saved_esp;
        return c->eax;
    }
    std::vector<uint32_t> v{obj};
    v.insert(v.end(), args.begin(), args.end());
    KCpu* c = cpu_current();
    uint32_t fn = rd32(rd32(obj) + 4 * idx);
    switch (v.size()) {
    case 2: return call_guest(c, fn, {v[0], v[1]});
    case 3: return call_guest(c, fn, {v[0], v[1], v[2]});
    case 4: return call_guest(c, fn, {v[0], v[1], v[2], v[3]});
    default: return E_FAIL_;
    }
}
uint32_t scratch(Effect& e, const void* src, uint32_t n) {
    if (!e.scratch) e.scratch = galloc(65536);
    n = std::min<uint32_t>(n, 65536);
    memcpy(hptr(e.scratch), src, n);
    return e.scratch;
}
uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

void apply_state(Effect& e, State& s, uint32_t parent_index);

// when each parameter tree (by its value buffer, so a pool's shared ones count for every effect) was last set
std::unordered_map<const void*, uint32_t> g_param_stamp;
uint32_t g_stamp = 1;
uint32_t stamp_of(const Param* p) {
    if (!p || !p->root || !p->root->buf) return 0;
    auto it = g_param_stamp.find(p->root->buf.get());
    return it == g_param_stamp.end() ? 0 : it->second;
}
bool changed(Effect& e, const Param* p) { return stamp_of(p) > e.commit_stamp; }
bool inputs_changed(Effect& e, Eval* ev, bool shader_inputs) {
    if (!ev) return false;
    for (Input& i : shader_inputs ? ev->shader_in : ev->pres_in) if (changed(e, i.p)) return true;
    return false;
}

void set_shader_constants(Effect& e, Param& sp, bool vs) {
    Eval* ev = sp.eval.get();
    if (!ev) return;
    bool all = !e.only_changed;
    bool pres = !ev->ins.empty() && (all || inputs_changed(e, ev, false));
    if (pres) {
        load_inputs(ev->r, ev->pres_in, pres_table);
        run_preshader(*ev);
    }
    if (all) load_inputs(ev->r, ev->shader_in, shader_table);
    // a commit: only the registers of parameters set since the last one, and the preshader's results if it ran
    // Keep short commit lists on the stack. Collect all ranges before calling the
    // state manager, which can change parameter stamps during a callback.
    using Upload = decltype(ev->uploads)::value_type;
    Upload local[16];
    size_t used = 0;
    std::vector<Upload> some;
    auto add = [&](Upload u) {
        if (g_fast_effects && used < 16) local[used++] = u;
        else some.push_back(u);
    };
    if (!all) {
        if (pres)
            for (Ins& in : ev->ins) {
                int t = in.out.reg.table;
                if (t != T_OCONST && t != T_OICONST && t != T_OBCONST) continue;
                add({t, {in.out.reg.offset / comps_per_reg(t), 1}});
            }
        for (Input& i : ev->shader_in) {
            if (!i.p || i.p->cls == PC_OBJECT || !changed(e, i.p)) continue;
            int t = shader_table(i.c.regset);
            if (t == T_COUNT || !i.c.count) continue;
            uint32_t reg = i.c.reg;
            put_value(ev->r, t, i.c.t, *i.p, reg, i.c.reg + i.c.count);
            add({t, {i.c.reg, i.c.count}});
        }
    }
    auto upload = [&](const Upload& u) {
        auto& [t, range] = u;
        uint32_t first = range.first, n = range.second;
        if (t == T_OCONST) {
            std::vector<float>& f = ev->r.f[T_OCONST];
            if (f.size() < (first + n) * 4) f.resize((first + n) * 4);
            dev_call(e, vs ? D_VSF : D_PSF, {first, scratch(e, &f[first * 4], n * 16), n});
        } else if (t == T_OICONST) {
            std::vector<int32_t>& v = ev->r.i;
            if (v.size() < (first + n) * 4) v.resize((first + n) * 4);
            dev_call(e, vs ? D_VSI : D_PSI, {first, scratch(e, &v[first * 4], n * 16), n});
        } else if (t == T_OBCONST) {
            std::vector<uint32_t>& b = ev->r.b;
            if (b.size() < first + n) b.resize(first + n);
            dev_call(e, vs ? D_VSB : D_PSB, {first, scratch(e, &b[first], n * 4), n});
        }
    };
    for (size_t i = 0; i < used; ++i) upload(local[i]);
    for (auto& u : all ? ev->uploads : some) upload(u);
    // samplers the shader reads: their states, on the registers it reads them from
    for (Input& i : ev->shader_in) {
        if (!i.p || i.p->cls != PC_OBJECT || !is_sampler(i.p->type)) continue;
        for (uint32_t k = 0; k < i.c.count; ++k) {
            Param& sp2 = i.p->elements ? i.p->members[std::min<size_t>(k, i.p->members.size() - 1)] : *i.p;
            if (!sp2.sampler) continue;
            for (State& st : sp2.sampler->states) apply_state(e, st, i.c.reg + k + (vs ? 257 : 0));
        }
    }
}

// the value a state sets: its own, a parameter's, an array element's, or an expression's
Param* state_value(Effect& e, State& s) {
    switch (s.type) {
    case ST_PARAMETER: return s.ref;
    case ST_CONSTANT: return &s.param;
    case ST_FXLC: {
        Eval* ev = s.param.eval.get();
        if (!ev) return nullptr;
        load_inputs(ev->r, ev->pres_in, pres_table);
        run_preshader(*ev);
        uint8_t* d = s.param.data();
        for (uint32_t i = 0; d && i < s.param.bytes / 4; ++i) {
            float f = i * 1 < ev->r.f[T_OCONST].size() ? ev->r.f[T_OCONST][i] : 0.f;
            uint32_t v = s.param.type == PT_FLOAT ? fbits(f) : s.param.type == PT_BOOL ? (f != 0.f) : (uint32_t)(int32_t)f;
            memcpy(d + 4 * i, &v, 4);
        }
        return &s.param;
    }
    case ST_ARRAY_SELECTOR: {
        Eval* ev = s.param.eval.get();
        if (!ev || !s.ref || s.ref->members.empty()) return nullptr;
        load_inputs(ev->r, ev->pres_in, pres_table);
        run_preshader(*ev);
        float f = ev->r.f[T_OCONST].empty() ? 0.f : ev->r.f[T_OCONST][0];
        int32_t i = (int32_t)f;
        if (i == -1) i = 0;
        if (i < 0 || (uint32_t)i >= s.ref->members.size()) return nullptr;
        return &s.ref->members[i];
    }
    }
    return nullptr;
}

void apply_state(Effect& e, State& s, uint32_t parent_index) {
    const StateKind& k = state_table()[s.op];
    bool shader_state = k.cls == SC_VERTEXSHADER || k.cls == SC_PIXELSHADER;
    bool resend = true;   // in a commit: whether the state's value itself changed
    if (e.only_changed) {
        switch (s.type) {
        case ST_PARAMETER: resend = changed(e, s.ref); break;
        case ST_CONSTANT: resend = false; break;
        case ST_FXLC: case ST_ARRAY_SELECTOR: resend = inputs_changed(e, s.param.eval.get(), false); break;
        }
        if (!resend && !shader_state && k.cls != SC_SETSAMPLER) return;
    }
    Param* p = state_value(e, s);
    if (!p) return;
    uint32_t v = p->u32();
    switch (k.cls) {
    case SC_RENDERSTATE: dev_call(e, D_RENDERSTATE, {k.op, v}); break;
    case SC_FVF: dev_call(e, D_FVF, {v}); break;
    case SC_TEXTURE: dev_call(e, D_TEXTURE, {parent_index == ~0u ? s.index : parent_index, is_texture(p->type) ? v : 0}); break;
    case SC_TEXTURESTAGE: dev_call(e, D_TSS, {s.index, k.op, v}); break;
    case SC_SETSAMPLER:
        if (p->sampler) for (State& st : p->sampler->states) apply_state(e, st, s.index);
        break;
    case SC_SAMPLERSTATE: dev_call(e, D_SAMPLER, {parent_index == ~0u ? s.index : parent_index, k.op, v}); break;
    case SC_VERTEXSHADER:
    case SC_PIXELSHADER: {
        bool vs = k.cls == SC_VERTEXSHADER;
        uint32_t sh = is_shader(p->type) ? v : 0;
        if (resend) dev_call(e, vs ? D_VS : D_PS, {sh});
        if (sh) {   // a newly chosen shader gets all its constants; the same one, only those that changed
            bool keep = e.only_changed;
            if (resend) e.only_changed = false;
            set_shader_constants(e, *p, vs);
            e.only_changed = keep;
        }
        break;
    }
    case SC_TRANSFORM:
        if (p->bytes >= 64) dev_call(e, D_TRANSFORM, {k.op + s.index, scratch(e, p->data(), 64)});
        break;
    case SC_LIGHTENABLE: dev_call(e, D_LIGHTENABLE, {s.index, v}); break;
    case SC_LIGHT: {
        if (s.index >= 8) break;
        static const uint8_t off[13] = {0, 4, 20, 36, 52, 64, 76, 80, 84, 88, 92, 96, 100};
        static const uint8_t len[13] = {4, 16, 16, 16, 12, 12, 4, 4, 4, 4, 4, 4, 4};
        if (k.op < 13 && p->data()) memcpy(e.light[s.index] + off[k.op], p->data(), std::min<uint32_t>(len[k.op], p->bytes));
        e.light_dirty |= 1u << s.index;
        break;
    }
    case SC_MATERIAL: {
        static const uint8_t off[5] = {0, 16, 32, 48, 64};
        if (k.op < 5 && p->data()) memcpy(e.material + off[k.op], p->data(), std::min<uint32_t>(k.op == 4 ? 4 : 16, p->bytes));
        e.material_dirty = true;
        break;
    }
    case SC_NPATCHMODE: dev_call(e, D_NPATCH, {v}); break;
    case SC_SHADERCONST: {
        bool b = k.op == SCT_VSBOOL || k.op == SCT_PSBOOL;
        uint32_t unit = b ? 4 : 16;
        uint32_t n = std::max(1u, (p->bytes + unit - 1) / unit);
        std::vector<uint8_t> buf(n * unit);
        if (p->data()) memcpy(buf.data(), p->data(), std::min<uint32_t>(p->bytes, (uint32_t)buf.size()));
        static const DevCall dc[] = {D_VSF, D_VSB, D_VSI, D_PSF, D_PSB, D_PSI};
        dev_call(e, dc[k.op], {s.index, scratch(e, buf.data(), (uint32_t)buf.size()), n});
        break;
    }
    }
}

void apply_pass(Effect& e, Pass& ps, bool only_changed = false) {
    e.only_changed = only_changed;
    for (State& s : ps.states) apply_state(e, s, ~0u);
    e.only_changed = false;
    e.commit_stamp = g_stamp;
    for (uint32_t i = 0; i < 8; ++i)
        if (e.light_dirty & (1u << i)) dev_call(e, D_LIGHT, {i, scratch(e, e.light[i], 104)});
    e.light_dirty = 0;
    if (e.material_dirty) dev_call(e, D_MATERIAL, {scratch(e, e.material, 68)});
    e.material_dirty = false;
    e.applied_version = e.version;
}

// ------------------------------------------------------------------ handles
Param* find_param(Effect& e, uint32_t h) {
    if (!h) return nullptr;
    auto it = e.param_handles.find(h);
    if (it != e.param_handles.end()) return it->second;
    auto n = e.by_name.find(gstr(h, 512));   // D3DX takes a parameter's name as its handle too
    return n == e.by_name.end() ? nullptr : n->second;
}
Technique* find_tech(Effect& e, uint32_t h) {
    if (!h) return nullptr;
    auto it = e.tech_handles.find(h);
    if (it != e.tech_handles.end()) return it->second;
    std::string n = gstr(h, 512);
    for (Technique& t : e.techniques) if (t.name == n) return &t;
    return nullptr;
}
Pass* find_pass(Effect& e, uint32_t h) {
    if (!h) return nullptr;
    auto it = e.pass_handles.find(h);
    return it == e.pass_handles.end() ? nullptr : it->second;
}
uint32_t gname(uint32_t& cache, const std::string& s) { if (!cache) cache = gstrdup(s); return cache; }

void addref(uint32_t obj) { if (obj) call_guest(cpu_current(), rd32(rd32(obj) + 4), {obj}); }
void release(uint32_t obj) { if (obj) call_guest(cpu_current(), rd32(rd32(obj) + 8), {obj}); }

void dirty(Effect& e, Param& p) {
    ++e.version;
    static const bool lg = kiln_switch("KILN_FXLOG") != nullptr;   // debug: which parameters a game sets
    static int n = 0;
    static const char* only = kiln_switch("KILN_FXLOG");
    if (lg && n < 3000 && (strlen(only) < 2 || p.name.find(only) != std::string::npos)) {
        ++n;
        std::string v;
        for (uint32_t i = 0; p.data() && p.cls != PC_OBJECT && i < p.bytes / 4 && i < 4; ++i) { float f; memcpy(&f, p.data() + 4 * i, 4); char b[24]; snprintf(b, sizeof b, " %g", f); v += b; }
        log("fx %08X set %s:%s", e.self, p.full_name.empty() ? p.name.c_str() : p.full_name.c_str(), v.c_str());
    }
    if (p.root && p.root->buf) g_param_stamp[p.root->buf.get()] = ++g_stamp;
}

// writes an object value (texture, shader, string) keeping references as D3DX does
void set_object(Param& p, uint32_t v) {
    uint32_t old = p.u32();
    if (is_texture(p.type) || is_shader(p.type)) { if (v) addref(v); if (old) release(old); }
    if (p.data()) memcpy(p.data(), &v, 4);
}

// ------------------------------------------------------------------ ID3DXBaseEffect
#define EFFECT Effect* e = FX(A(0)); if (!e) { ret(c, NARGS, D3DERR_INVALIDCALL_); return; }

void FX_QueryInterface(KCpu* c) { if (A(2)) wr32(A(2), A(0)); com_addref_obj(A(0)); ret(c, 3, S_OK_); }

#define NARGS 2
void FX_GetDesc(KCpu* c) {
    EFFECT
    uint32_t d = A(1);
    if (!d) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    wr32(d, gname(e->gcreator, "PocketKiln D3DX effects"));
    wr32(d + 4, (uint32_t)e->params.size()); wr32(d + 8, (uint32_t)e->techniques.size()); wr32(d + 12, 0);
    ret(c, 2, S_OK_);
}
#undef NARGS
#define NARGS 3
void FX_GetParameterDesc(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    uint32_t d = A(2);
    if (!p || !d) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    wr32(d, p->name.empty() ? 0 : gname(p->gname, p->name));
    wr32(d + 4, p->semantic.empty() ? 0 : gname(p->gsemantic, p->semantic));
    wr32(d + 8, p->cls); wr32(d + 12, p->type); wr32(d + 16, p->rows); wr32(d + 20, p->cols);
    wr32(d + 24, p->elements); wr32(d + 28, (uint32_t)p->annos.size()); wr32(d + 32, p->member_count);
    wr32(d + 36, p->flags); wr32(d + 40, p->bytes);
    ret(c, 3, S_OK_);
}
void FX_GetTechniqueDesc(KCpu* c) {
    EFFECT
    Technique* t = find_tech(*e, A(1));
    uint32_t d = A(2);
    if (!t || !d) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    wr32(d, gname(t->gname, t->name)); wr32(d + 4, (uint32_t)t->passes.size()); wr32(d + 8, (uint32_t)t->annos.size());
    ret(c, 3, S_OK_);
}
void FX_GetPassDesc(KCpu* c) {
    EFFECT
    Pass* ps = find_pass(*e, A(1));
    uint32_t d = A(2);
    if (!ps || !d) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    wr32(d, gname(ps->gname, ps->name)); wr32(d + 4, (uint32_t)ps->annos.size());
    uint32_t vs = 0, pxs = 0;
    for (State& s : ps->states) {
        StateClass sc = state_table()[s.op].cls;
        if (sc != SC_VERTEXSHADER && sc != SC_PIXELSHADER) continue;
        Param* p = s.type == ST_PARAMETER ? s.ref : &s.param;
        if (!p || p->object_id >= e->objects.size()) continue;
        Object& o = e->objects[p->object_id];
        if (!o.gcopy && !o.data.empty()) { o.gcopy = galloc((uint32_t)o.data.size()); memcpy(hptr(o.gcopy), o.data.data(), o.data.size()); }
        (sc == SC_VERTEXSHADER ? vs : pxs) = o.gcopy;
    }
    wr32(d + 8, vs); wr32(d + 12, pxs);
    ret(c, 3, S_OK_);
}
void FX_GetFunctionDesc(KCpu* c) { ret(c, 3, D3DERR_INVALIDCALL_); }
void FX_GetParameter(KCpu* c) {   // (this, parent, index)
    Effect* e = FX(A(0));
    if (!e) { ret(c, 3, 0); return; }
    uint32_t idx = A(2);
    if (!A(1)) { ret(c, 3, idx < e->params.size() ? e->params[idx].handle : 0); return; }
    Param* p = find_param(*e, A(1));
    ret(c, 3, p && idx < p->members.size() ? p->members[idx].handle : 0);
}
void FX_GetParameterByName(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !A(2)) { ret(c, 3, 0); return; }
    std::string n = gstr(A(2), 512);
    std::string full = n;
    if (A(1)) { Param* p = find_param(*e, A(1)); if (!p) { ret(c, 3, 0); return; } full = p->full_name + "." + n; }
    auto it = e->by_name.find(full);
    ret(c, 3, it == e->by_name.end() ? 0 : it->second->handle);
}
void FX_GetParameterBySemantic(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !A(2)) { ret(c, 3, 0); return; }
    std::string s = gstr(A(2), 512);
    auto same = [&](const std::string& a) { return a.size() == s.size() && strcasecmp(a.c_str(), s.c_str()) == 0; };
    if (A(1)) {
        Param* p = find_param(*e, A(1));
        if (p) for (Param& m : p->members) if (same(m.semantic)) { ret(c, 3, m.handle); return; }
    } else for (Param& p : e->params) if (same(p.semantic)) { ret(c, 3, p.handle); return; }
    ret(c, 3, 0);
}
void FX_GetParameterElement(KCpu* c) {
    Effect* e = FX(A(0));
    Param* p = e ? find_param(*e, A(1)) : nullptr;
    ret(c, 3, p && p->elements && A(2) < p->members.size() ? p->members[A(2)].handle : 0);
}
#undef NARGS
#define NARGS 2
void FX_GetTechnique(KCpu* c) { Effect* e = FX(A(0)); ret(c, 2, e && A(1) < e->techniques.size() ? e->techniques[A(1)].handle : 0); }
void FX_GetTechniqueByName(KCpu* c) { Effect* e = FX(A(0)); Technique* t = e && A(1) ? find_tech(*e, A(1)) : nullptr; ret(c, 2, t ? t->handle : 0); }
#undef NARGS
#define NARGS 3
void FX_GetPass(KCpu* c) {
    Effect* e = FX(A(0));
    Technique* t = e ? find_tech(*e, A(1)) : nullptr;
    ret(c, 3, t && A(2) < t->passes.size() ? t->passes[A(2)].handle : 0);
}
void FX_GetPassByName(KCpu* c) {
    Effect* e = FX(A(0));
    Technique* t = e ? find_tech(*e, A(1)) : nullptr;
    std::string n = A(2) ? gstr(A(2), 512) : std::string();
    if (t) for (Pass& ps : t->passes) if (ps.name == n) { ret(c, 3, ps.handle); return; }
    ret(c, 3, 0);
}
void FX_GetFunction(KCpu* c) { ret(c, 2, 0); }
void FX_GetFunctionByName(KCpu* c) { ret(c, 2, 0); }
std::vector<Param>* annos_of(Effect& e, uint32_t h) {
    if (Pass* ps = find_pass(e, h)) return &ps->annos;
    auto t = e.tech_handles.find(h);
    if (t != e.tech_handles.end()) return &t->second->annos;
    if (Param* p = find_param(e, h)) return &p->annos;
    if (Technique* tn = find_tech(e, h)) return &tn->annos;
    return nullptr;
}
void FX_GetAnnotation(KCpu* c) {
    Effect* e = FX(A(0));
    std::vector<Param>* a = e ? annos_of(*e, A(1)) : nullptr;
    ret(c, 3, a && A(2) < a->size() ? (*a)[A(2)].handle : 0);
}
void FX_GetAnnotationByName(KCpu* c) {
    Effect* e = FX(A(0));
    std::vector<Param>* a = e ? annos_of(*e, A(1)) : nullptr;
    std::string n = A(2) ? gstr(A(2), 512) : std::string();
    if (a) for (Param& p : *a) if (p.name == n) { ret(c, 3, p.handle); return; }
    ret(c, 3, 0);
}
#undef NARGS

// values ---------------------------------------------------------
float to_f(uint32_t type, uint32_t v) {
    if (type == PT_FLOAT) { float f; memcpy(&f, &v, 4); return f; }
    if (type == PT_BOOL) return v ? 1.f : 0.f;
    return (float)(int32_t)v;
}
uint32_t from_f(uint32_t type, float f) { return type == PT_FLOAT ? fbits(f) : type == PT_BOOL ? (f != 0.f) : (uint32_t)(int32_t)f; }
uint32_t convert(uint32_t to, uint32_t from, uint32_t v) {
    if (to == from) return v;
    if (to == PT_BOOL) return v != 0 && !(from == PT_FLOAT && to_f(from, v) == 0.f);
    return from_f(to, to_f(from, v));
}
bool numeric(Param& p) { return p.cls == PC_SCALAR || p.cls == PC_VECTOR || p.cls == PC_MATRIX_ROWS || p.cls == PC_MATRIX_COLUMNS; }

// the numeric leaves of a parameter, in order (arrays and structs flattened)
void leaves(Param& p, std::vector<Param*>& out) {
    if (!p.members.empty()) { for (Param& m : p.members) leaves(m, out); return; }
    if (numeric(p)) out.push_back(&p);
}

void write_numbers(Effect& e, Param& p, uint32_t src, uint32_t count, uint32_t src_type) {
    std::vector<Param*> lv;
    leaves(p, lv);
    uint32_t k = 0;
    for (Param* l : lv)
        for (uint32_t i = 0; i < l->rows * l->cols && k < count; ++i, ++k) {
            uint32_t v = convert(l->type, src_type, rd32(src + 4 * k));
            memcpy(l->data() + 4 * i, &v, 4);
        }
    dirty(e, p);
}
void read_numbers(Param& p, uint32_t dst, uint32_t count, uint32_t dst_type) {
    std::vector<Param*> lv;
    leaves(p, lv);
    uint32_t k = 0;
    for (Param* l : lv)
        for (uint32_t i = 0; i < l->rows * l->cols && k < count; ++i, ++k) wr32(dst + 4 * k, convert(dst_type, l->type, l->u32(i)));
}

#define NARGS 4
void FX_SetValue(KCpu* c) {   // (this, h, data, bytes)
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || A(3) < p->bytes) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    if (p->cls == PC_OBJECT) {
        if (is_sampler(p->type)) { ret(c, 4, E_FAIL_); return; }
        std::vector<Param*> objs;
        if (p->elements) for (Param& m : p->members) objs.push_back(&m); else objs.push_back(p);
        for (size_t i = 0; i < objs.size(); ++i) set_object(*objs[i], rd32(A(2) + 4 * (uint32_t)i));
    } else if (p->data()) memcpy(p->data(), hptr(A(2)), p->bytes);
    dirty(*e, *p);
    ret(c, 4, S_OK_);
}
void FX_GetValue(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || A(3) < p->bytes || (p->cls == PC_OBJECT && is_sampler(p->type))) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    if (p->data()) memcpy(hptr(A(2)), p->data(), p->bytes);
    if (p->cls == PC_OBJECT && (is_texture(p->type) || is_shader(p->type))) {
        if (p->elements) for (Param& m : p->members) addref(m.u32()); else addref(p->u32());
    }
    ret(c, 4, S_OK_);
}
#undef NARGS
#define NARGS 3
void set_one(KCpu* c, uint32_t type) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !numeric(*p) || p->elements) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    uint32_t v = A(2);
    uint32_t w = convert(p->type, type, v);
    if (p->data()) memcpy(p->data(), &w, 4);
    dirty(*e, *p);
    ret(c, 3, S_OK_);
}
void get_one(KCpu* c, uint32_t type) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !numeric(*p) || p->elements || !A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    wr32(A(2), convert(type, p->type, p->u32()));
    ret(c, 3, S_OK_);
}
void FX_SetBool(KCpu* c) { set_one(c, PT_BOOL); }
void FX_GetBool(KCpu* c) { get_one(c, PT_BOOL); }
void FX_SetInt(KCpu* c) { set_one(c, PT_INT); }
void FX_GetInt(KCpu* c) { get_one(c, PT_INT); }
void FX_SetFloat(KCpu* c) { set_one(c, PT_FLOAT); }
void FX_GetFloat(KCpu* c) { get_one(c, PT_FLOAT); }
#undef NARGS
#define NARGS 4
void set_array(KCpu* c, uint32_t type) {   // (this, h, values, count)
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2)) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    write_numbers(*e, *p, A(2), A(3), type);
    ret(c, 4, S_OK_);
}
void get_array(KCpu* c, uint32_t type) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2)) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    read_numbers(*p, A(2), A(3), type);
    ret(c, 4, S_OK_);
}
void FX_SetBoolArray(KCpu* c) { set_array(c, PT_BOOL); }
void FX_GetBoolArray(KCpu* c) { get_array(c, PT_BOOL); }
void FX_SetIntArray(KCpu* c) { set_array(c, PT_INT); }
void FX_GetIntArray(KCpu* c) { get_array(c, PT_INT); }
void FX_SetFloatArray(KCpu* c) { set_array(c, PT_FLOAT); }
void FX_GetFloatArray(KCpu* c) { get_array(c, PT_FLOAT); }
#undef NARGS

// vectors: each element takes up to 4 components of a D3DXVECTOR4
void vec_write(Effect& e, Param& p, uint32_t src) {
    uint32_t n = std::max(1u, p.rows * p.cols);
    for (uint32_t i = 0; i < n && i < 4; ++i) { uint32_t v = from_f(p.type, to_f(PT_FLOAT, rd32(src + 4 * i))); memcpy(p.data() + 4 * i, &v, 4); }
    dirty(e, p);
}
void vec_read(Param& p, uint32_t dst) {
    uint32_t n = std::max(1u, p.rows * p.cols);
    for (uint32_t i = 0; i < 4; ++i) wr32(dst + 4 * i, i < n ? fbits(to_f(p.type, p.u32(i))) : 0);
}
#define NARGS 3
void FX_SetVector(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || p->elements || !(p->cls == PC_SCALAR || p->cls == PC_VECTOR)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    vec_write(*e, *p, A(2));
    ret(c, 3, S_OK_);
}
void FX_GetVector(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || p->elements || !(p->cls == PC_SCALAR || p->cls == PC_VECTOR)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    vec_read(*p, A(2));
    ret(c, 3, S_OK_);
}
#undef NARGS
#define NARGS 4
void FX_SetVectorArray(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || !p->elements) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    for (uint32_t i = 0; i < A(3) && i < p->members.size(); ++i) vec_write(*e, p->members[i], A(2) + 16 * i);
    ret(c, 4, S_OK_);
}
void FX_GetVectorArray(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || !p->elements) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    for (uint32_t i = 0; i < A(3) && i < p->members.size(); ++i) vec_read(p->members[i], A(2) + 16 * i);
    ret(c, 4, S_OK_);
}
#undef NARGS

// matrices: the parameter keeps rows x columns in row order; a D3DXMATRIX is 4x4 in row order
void mat_write(Effect& e, Param& p, uint32_t src, bool transpose) {
    for (uint32_t i = 0; i < p.rows; ++i)
        for (uint32_t k = 0; k < p.cols; ++k) {
            uint32_t v = rd32(src + 4 * (transpose ? k * 4 + i : i * 4 + k));
            v = from_f(p.type, to_f(PT_FLOAT, v));
            memcpy(p.data() + 4 * (i * p.cols + k), &v, 4);
        }
    dirty(e, p);
}
void mat_read(Param& p, uint32_t dst, bool transpose) {
    for (uint32_t i = 0; i < 4; ++i)
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t v = i < p.rows && k < p.cols ? fbits(to_f(p.type, p.u32(i * p.cols + k))) : 0;
            wr32(dst + 4 * (transpose ? k * 4 + i : i * 4 + k), v);
        }
}
bool is_matrix(Param& p) { return p.cls == PC_MATRIX_ROWS || p.cls == PC_MATRIX_COLUMNS; }
#define NARGS 3
void mat_one(KCpu* c, bool set, bool transpose) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || p->elements || !is_matrix(*p)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    if (set) mat_write(*e, *p, A(2), transpose); else mat_read(*p, A(2), transpose);
    ret(c, 3, S_OK_);
}
void FX_SetMatrix(KCpu* c) { mat_one(c, true, false); }
void FX_GetMatrix(KCpu* c) { mat_one(c, false, false); }
void FX_SetMatrixTranspose(KCpu* c) { mat_one(c, true, true); }
void FX_GetMatrixTranspose(KCpu* c) { mat_one(c, false, true); }
#undef NARGS
#define NARGS 4
void mat_many(KCpu* c, bool set, bool transpose, bool pointers) {   // (this, h, matrices or pointers, count)
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !A(2) || !p->elements) { ret(c, 4, D3DERR_INVALIDCALL_); return; }
    for (uint32_t i = 0; i < A(3) && i < p->members.size(); ++i) {
        Param& m = p->members[i];
        if (!is_matrix(m)) break;
        uint32_t at = pointers ? rd32(A(2) + 4 * i) : A(2) + 64 * i;
        if (set) mat_write(*e, m, at, transpose); else mat_read(m, at, transpose);
    }
    ret(c, 4, S_OK_);
}
void FX_SetMatrixArray(KCpu* c) { mat_many(c, true, false, false); }
void FX_GetMatrixArray(KCpu* c) { mat_many(c, false, false, false); }
void FX_SetMatrixPointerArray(KCpu* c) { mat_many(c, true, false, true); }
void FX_GetMatrixPointerArray(KCpu* c) { mat_many(c, false, false, true); }
void FX_SetMatrixTransposeArray(KCpu* c) { mat_many(c, true, true, false); }
void FX_GetMatrixTransposeArray(KCpu* c) { mat_many(c, false, true, false); }
void FX_SetMatrixTransposePointerArray(KCpu* c) { mat_many(c, true, true, true); }
void FX_GetMatrixTransposePointerArray(KCpu* c) { mat_many(c, false, true, true); }
#undef NARGS
#define NARGS 3
void FX_SetString(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || p->type != PT_STRING || !A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    uint32_t g = gstrdup(gstr(A(2), 65536));
    memcpy(p->data(), &g, 4);
    ret(c, 3, S_OK_);
}
void FX_GetString(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || p->type != PT_STRING || !A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    wr32(A(2), p->u32());
    ret(c, 3, S_OK_);
}
void FX_SetTexture(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !is_texture(p->type) || p->elements) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    if (p->u32() != A(2)) { set_object(*p, A(2)); dirty(*e, *p); }
    ret(c, 3, S_OK_);
}
void FX_GetTexture(KCpu* c) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || !is_texture(p->type) || !A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    uint32_t t = p->u32();
    addref(t);
    wr32(A(2), t);
    ret(c, 3, S_OK_);
}
void get_shader(KCpu* c, uint32_t type) {
    EFFECT
    Param* p = find_param(*e, A(1));
    if (!p || p->type != type || !A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    uint32_t s = p->u32();
    addref(s);
    wr32(A(2), s);
    ret(c, 3, S_OK_);
}
void FX_GetPixelShader(KCpu* c) { get_shader(c, PT_PIXELSHADER); }
void FX_GetVertexShader(KCpu* c) { get_shader(c, PT_VERTEXSHADER); }
#undef NARGS
void FX_SetArrayRange(KCpu* c) { ret(c, 4, S_OK_); }

// ------------------------------------------------------------------ ID3DXEffect
#define NARGS 2
void FX_GetPool(KCpu* c) {
    EFFECT
    if (!A(1)) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    if (e->pool_obj) com_addref_obj(e->pool_obj);
    wr32(A(1), e->pool_obj);
    ret(c, 2, S_OK_);
}
void FX_SetTechnique(KCpu* c) {
    EFFECT
    Technique* t = find_tech(*e, A(1));
    if (!t) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    e->current = t;
    ret(c, 2, S_OK_);
}
void FX_GetCurrentTechnique(KCpu* c) { Effect* e = FX(A(0)); ret(c, 1, e && e->current ? e->current->handle : 0); }
void FX_ValidateTechnique(KCpu* c) { Effect* e = FX(A(0)); ret(c, 2, e && find_tech(*e, A(1)) ? S_OK_ : D3DERR_INVALIDCALL_); }
#undef NARGS
#define NARGS 3
void FX_FindNextValidTechnique(KCpu* c) {   // (this, after, out)
    EFFECT
    if (!A(2)) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    size_t i = 0;
    if (A(1)) {
        Technique* t = find_tech(*e, A(1));
        if (!t) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
        i = (size_t)(t - e->techniques.data()) + 1;
    }
    wr32(A(2), i < e->techniques.size() ? e->techniques[i].handle : 0);
    ret(c, 3, i < e->techniques.size() ? S_OK_ : 1 /* S_FALSE */);
}
void FX_IsParameterUsed(KCpu* c) { Effect* e = FX(A(0)); ret(c, 3, e && find_param(*e, A(1)) ? 1 : 0); }
void FX_Begin(KCpu* c) {   // (this, passes, flags)
    EFFECT
    if (!e->current) { ret(c, 3, D3DERR_INVALIDCALL_); return; }
    e->begin_flags = A(2);
    if (A(1)) wr32(A(1), (uint32_t)e->current->passes.size());
    // unless told not to, the device state is kept and put back at End (all of it, in a state block)
    if (!(e->begin_flags & 1) && !e->manager) {
        uint32_t out = galloc(4, true);
        uint32_t vt = rd32(e->device);
        if (!call_guest(c, rd32(vt + 4 * 59), {e->device, 1 /* D3DSBT_ALL */, out})) e->saved_state = rd32(out);
        gfree(out);
    }
    e->begun = true;
    ret(c, 3, S_OK_);
}
#undef NARGS
#define NARGS 2
void FX_BeginPass(KCpu* c) {
    EFFECT
    if (!e->begun || !e->current || A(1) >= e->current->passes.size() || e->active_pass) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    e->active_pass = &e->current->passes[A(1)];
    apply_pass(*e, *e->active_pass);
    ret(c, 2, S_OK_);
}
#undef NARGS
void FX_CommitChanges(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !e->active_pass) { ret(c, 1, e ? S_OK_ : D3DERR_INVALIDCALL_); return; }
    if (e->applied_version != e->version || (e->pool && e->commit_stamp != g_stamp)) apply_pass(*e, *e->active_pass, true);
    ret(c, 1, S_OK_);
}
void FX_EndPass(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !e->active_pass) { ret(c, 1, D3DERR_INVALIDCALL_); return; }
    e->active_pass = nullptr;
    ret(c, 1, S_OK_);
}
void FX_End(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !e->begun) { ret(c, 1, S_OK_); return; }
    e->begun = false;
    e->active_pass = nullptr;
    if (e->saved_state) {
        uint32_t sb = e->saved_state;
        e->saved_state = 0;
        call_guest(c, rd32(rd32(sb) + 4 * 5), {sb});   // IDirect3DStateBlock9::Apply
        release(sb);
    }
    ret(c, 1, S_OK_);
}
void FX_GetDevice(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !A(1)) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    addref(e->device);
    wr32(A(1), e->device);
    ret(c, 2, S_OK_);
}
void FX_OnLostDevice(KCpu* c) { ret(c, 1, S_OK_); }
void FX_OnResetDevice(KCpu* c) { ret(c, 1, S_OK_); }
void FX_SetStateManager(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    if (A(1)) addref(A(1));
    if (e->manager) release(e->manager);
    e->manager = A(1);
    static bool once = false;
    if (!once && A(1)) { once = true; log("D3DX effect: the game sets states through its own state manager"); }
    ret(c, 2, S_OK_);
}
void FX_GetStateManager(KCpu* c) {
    Effect* e = FX(A(0));
    if (!e || !A(1)) { ret(c, 2, D3DERR_INVALIDCALL_); return; }
    addref(e->manager);
    wr32(A(1), e->manager);
    ret(c, 2, S_OK_);
}
void FX_BeginParameterBlock(KCpu* c) { ret(c, 1, S_OK_); }
void FX_EndParameterBlock(KCpu* c) {
    static bool once = false;
    if (!once) { once = true; log("D3DX effect: parameter blocks aren't kept (the values are set directly)"); }
    ret(c, 1, 0);
}
void FX_ApplyParameterBlock(KCpu* c) { ret(c, 2, S_OK_); }
void FX_DeleteParameterBlock(KCpu* c) { ret(c, 2, S_OK_); }
void FX_CloneEffect(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, E_NOTIMPL_); }
void FX_SetRawValue(KCpu* c) {   // (this, h, data, byte offset, bytes)
    Effect* e = FX(A(0));
    Param* p = e ? find_param(*e, A(1)) : nullptr;
    if (!p || !A(2) || A(3) + A(4) > p->bytes || !p->data()) { ret(c, 5, D3DERR_INVALIDCALL_); return; }
    memcpy(p->data() + A(3), hptr(A(2)), A(4));
    dirty(*e, *p);
    ret(c, 5, S_OK_);
}

void build_classes() {
    if (!c_effect.methods.empty()) return;
    c_effect.methods = {
        {"QueryInterface", 3, FX_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
        {"GetDesc", 2, FX_GetDesc}, {"GetParameterDesc", 3, FX_GetParameterDesc}, {"GetTechniqueDesc", 3, FX_GetTechniqueDesc},
        {"GetPassDesc", 3, FX_GetPassDesc}, {"GetFunctionDesc", 3, FX_GetFunctionDesc}, {"GetParameter", 3, FX_GetParameter},
        {"GetParameterByName", 3, FX_GetParameterByName}, {"GetParameterBySemantic", 3, FX_GetParameterBySemantic},
        {"GetParameterElement", 3, FX_GetParameterElement}, {"GetTechnique", 2, FX_GetTechnique},
        {"GetTechniqueByName", 2, FX_GetTechniqueByName}, {"GetPass", 3, FX_GetPass}, {"GetPassByName", 3, FX_GetPassByName},
        {"GetFunction", 2, FX_GetFunction}, {"GetFunctionByName", 2, FX_GetFunctionByName},
        {"GetAnnotation", 3, FX_GetAnnotation}, {"GetAnnotationByName", 3, FX_GetAnnotationByName},
        {"SetValue", 4, FX_SetValue}, {"GetValue", 4, FX_GetValue},
        {"SetBool", 3, FX_SetBool}, {"GetBool", 3, FX_GetBool}, {"SetBoolArray", 4, FX_SetBoolArray}, {"GetBoolArray", 4, FX_GetBoolArray},
        {"SetInt", 3, FX_SetInt}, {"GetInt", 3, FX_GetInt}, {"SetIntArray", 4, FX_SetIntArray}, {"GetIntArray", 4, FX_GetIntArray},
        {"SetFloat", 3, FX_SetFloat}, {"GetFloat", 3, FX_GetFloat}, {"SetFloatArray", 4, FX_SetFloatArray}, {"GetFloatArray", 4, FX_GetFloatArray},
        {"SetVector", 3, FX_SetVector}, {"GetVector", 3, FX_GetVector}, {"SetVectorArray", 4, FX_SetVectorArray}, {"GetVectorArray", 4, FX_GetVectorArray},
        {"SetMatrix", 3, FX_SetMatrix}, {"GetMatrix", 3, FX_GetMatrix}, {"SetMatrixArray", 4, FX_SetMatrixArray},
        {"GetMatrixArray", 4, FX_GetMatrixArray}, {"SetMatrixPointerArray", 4, FX_SetMatrixPointerArray},
        {"GetMatrixPointerArray", 4, FX_GetMatrixPointerArray}, {"SetMatrixTranspose", 3, FX_SetMatrixTranspose},
        {"GetMatrixTranspose", 3, FX_GetMatrixTranspose}, {"SetMatrixTransposeArray", 4, FX_SetMatrixTransposeArray},
        {"GetMatrixTransposeArray", 4, FX_GetMatrixTransposeArray}, {"SetMatrixTransposePointerArray", 4, FX_SetMatrixTransposePointerArray},
        {"GetMatrixTransposePointerArray", 4, FX_GetMatrixTransposePointerArray},
        {"SetString", 3, FX_SetString}, {"GetString", 3, FX_GetString}, {"SetTexture", 3, FX_SetTexture}, {"GetTexture", 3, FX_GetTexture},
        {"GetPixelShader", 3, FX_GetPixelShader}, {"GetVertexShader", 3, FX_GetVertexShader}, {"SetArrayRange", 4, FX_SetArrayRange},
        {"GetPool", 2, FX_GetPool}, {"SetTechnique", 2, FX_SetTechnique}, {"GetCurrentTechnique", 1, FX_GetCurrentTechnique},
        {"ValidateTechnique", 2, FX_ValidateTechnique}, {"FindNextValidTechnique", 3, FX_FindNextValidTechnique},
        {"IsParameterUsed", 3, FX_IsParameterUsed}, {"Begin", 3, FX_Begin}, {"BeginPass", 2, FX_BeginPass},
        {"CommitChanges", 1, FX_CommitChanges}, {"EndPass", 1, FX_EndPass}, {"End", 1, FX_End}, {"GetDevice", 2, FX_GetDevice},
        {"OnLostDevice", 1, FX_OnLostDevice}, {"OnResetDevice", 1, FX_OnResetDevice}, {"SetStateManager", 2, FX_SetStateManager},
        {"GetStateManager", 2, FX_GetStateManager}, {"BeginParameterBlock", 1, FX_BeginParameterBlock},
        {"EndParameterBlock", 1, FX_EndParameterBlock}, {"ApplyParameterBlock", 2, FX_ApplyParameterBlock},
        {"DeleteParameterBlock", 2, FX_DeleteParameterBlock}, {"CloneEffect", 3, FX_CloneEffect}, {"SetRawValue", 5, FX_SetRawValue},
    };
    c_pool.methods = {{"QueryInterface", 3, FX_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release}};
}

// D3DXCreateEffectPool(ppPool)
void D3DXCreateEffectPool(KCpu* c) {
    build_classes();
    if (!A(0)) { ret(c, 1, D3DERR_INVALIDCALL_); return; }
    wr32(A(0), com_new(c_pool, new Pool()));
    ret(c, 1, S_OK_);
}

uint32_t create_effect(KCpu* c, uint32_t device, uint32_t src, uint32_t len, uint32_t pool_obj, uint32_t out, uint32_t errors) {
    build_classes();
    if (errors) wr32(errors, 0);
    if (!device || !src || !out) return D3DERR_INVALIDCALL_;
    wr32(out, 0);
    std::vector<uint8_t> bin(hptr(src), hptr(src) + len);
    uint32_t tag = 0, start = 0;
    if (bin.size() >= 8) { memcpy(&tag, bin.data(), 4); memcpy(&start, bin.data() + 4, 4); }
    if (tag != 0xFEFF0901u) {
        log("D3DX effect: not a compiled fx_2_0 effect (starts %08X, %u bytes): effects from source aren't supported", tag, len);
        return D3DXERR_INVALIDDATA_;
    }
    auto* e = new Effect();
    e->device = device;
    e->pool_obj = pool_obj;
    e->pool = pool_obj ? (Pool*)com_host(pool_obj) : nullptr;
    std::lock_guard<std::mutex> lk(g_fx_mu);
    if (!parse_effect(*e, bin.data() + 8, bin.size() - 8, start)) {
        log("D3DX effect: couldn't read the effect (%u bytes)", len);
        delete e;
        return D3DXERR_INVALIDDATA_;
    }
    // shared parameters (flag 1) use one value for every effect of the pool
    if (e->pool)
        for (Param& p : e->params) {
            if (!(p.flags & 1) || !p.root) continue;
            auto it = e->pool->shared.find(p.name);
            if (it == e->pool->shared.end()) e->pool->shared[p.name] = p.root->buf;
            else if (it->second->size() == p.root->buf->size()) p.root->buf = it->second;
        }
    for (Param& p : e->params) give_handles(*e, p);
    for (Technique& t : e->techniques) {
        t.handle = galloc(4, true);
        e->tech_handles[t.handle] = &t;
        for (Param& a : t.annos) give_handles(*e, a);
        for (Pass& ps : t.passes) {
            ps.handle = galloc(4, true);
            e->pass_handles[ps.handle] = &ps;
            for (Param& a : ps.annos) give_handles(*e, a);
        }
    }
    if (!e->techniques.empty()) e->current = &e->techniques[0];
    if (pool_obj) com_addref_obj(pool_obj);
    addref(device);
    e->self = com_new(c_effect, e);
    wr32(out, e->self);
    if (kiln_switch("KILN_FXLOG"))   // debug: the parameters' starting values
        for (Param& p : e->params) {
            if (p.cls == PC_OBJECT || !p.data()) continue;
            std::string v;
            for (uint32_t i = 0; i < p.bytes / 4 && i < 4; ++i) { float f; memcpy(&f, p.data() + 4 * i, 4); char b[24]; snprintf(b, sizeof b, " %g", p.type == PT_FLOAT ? f : (float)p.u32(i)); v += b; }
            log("fx %08X param %s%s:%s", e->self, p.name.c_str(), p.flags & 1 ? " (shared)" : "", v.c_str());
        }
    static int n = 0;
    if (n++ < 8 || n % 50 == 0)
        log("D3DX effect %d: %zu parameters, %zu techniques, %zu objects%s", n, e->params.size(), e->techniques.size(),
            e->objects.size(), e->pool ? " (with a pool)" : "");
    (void)c;
    return S_OK_;
}

// D3DXCreateEffect(device, data, length, defines, include, flags, pool, effect, errors)
void D3DXCreateEffect(KCpu* c) { ret(c, 9, create_effect(c, A(0), A(1), A(2), A(6), A(7), A(8))); }
// D3DXCreateEffectEx(device, data, length, defines, include, skip constants, flags, pool, effect, errors)
void D3DXCreateEffectEx(KCpu* c) { ret(c, 10, create_effect(c, A(0), A(1), A(2), A(7), A(8), A(9))); }
// D3DXCreateEffectCompiler(source, length, defines, include, flags, compiler, errors): no effect compiler here
void D3DXCreateEffectCompiler(KCpu* c) {
    if (A(5)) wr32(A(5), 0);
    if (A(6)) wr32(A(6), 0);
    static bool once = false;
    if (!once) { once = true; log("D3DX: D3DXCreateEffectCompiler isn't supported (compiled effects are)"); }
    ret(c, 7, E_NOTIMPL_);
}

} // namespace

void register_d3dx_effect(bool fast_effects) {
    g_fast_effects = fast_effects;
    if (fast_effects) log("D3DX9: Witcher EE fast effect calls enabled");
    for (const char* dll : {"d3dx9_43.dll"}) {
        reg_import(dll, "D3DXCreateEffect", D3DXCreateEffect);
        reg_import(dll, "D3DXCreateEffectEx", D3DXCreateEffectEx);
        reg_import(dll, "D3DXCreateEffectPool", D3DXCreateEffectPool);
        reg_import(dll, "D3DXCreateEffectCompiler", D3DXCreateEffectCompiler);
    }
}

} // namespace krt
