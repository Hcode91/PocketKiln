// PocketKiln runtime - D3DX9 shader compiling and assembling (D3DXCompileShader, D3DXAssembleShader and their
// FromFile forms), and ID3DXBuffer.
//
// HLSL is compiled by vkd3d-shader (LGPL, a separate shared library loaded at run time: libvkd3d-shader.so),
// which also preprocesses assembly source. Shader assembly (vs/ps 1.x and 2.x without declarations) is turned
// into Direct3D 9 byte code here. Compiled shaders are kept in the save folder, keyed by everything that went
// into them, so they are only compiled once.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <vkd3d_shader.h>   // third_party/vkd3d/include

#include <dlfcn.h>
#include <sys/stat.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace krt {

uint32_t d3dx_constant_table(uint32_t code);   // rt_d3dx9.cpp

#define A(n) arg(c, n)

static constexpr uint32_t D3DXERR_INVALIDDATA = 0x88760B59u, E_FAIL = 0x80004005u;

// ------------------------------------------------------------------ ID3DXBuffer
struct XBuf { uint32_t mem = 0, size = 0; };
static ComClass c_xbuf{"ID3DXBuffer", {}};
static std::mutex g_xbuf_mu;
static std::map<uint32_t, uint32_t> g_xbuf_refs;   // object -> references

static uint32_t xbuf_new(const void* data, uint32_t size) {
    XBuf* b = new XBuf();
    b->size = size;
    b->mem = galloc(size ? size : 4, true);
    if (size) memcpy(KMEM + b->mem, data, size);
    uint32_t obj = com_new(c_xbuf, b);
    std::lock_guard<std::mutex> lk(g_xbuf_mu);
    g_xbuf_refs[obj] = 1;
    return obj;
}
static uint32_t xbuf_text(const std::string& s) { return xbuf_new(s.c_str(), (uint32_t)s.size() + 1); }
static void XB_QueryInterface(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }
static void XB_AddRef(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_xbuf_mu);
    ret(c, 1, ++g_xbuf_refs[A(0)]);
}
static void XB_Release(KCpu* c) {
    uint32_t obj = A(0), r;
    {
        std::lock_guard<std::mutex> lk(g_xbuf_mu);
        auto it = g_xbuf_refs.find(obj);
        r = it == g_xbuf_refs.end() || it->second == 0 ? 0 : --it->second;
        if (it != g_xbuf_refs.end() && r == 0) g_xbuf_refs.erase(it);
    }
    if (r == 0)
        if (XBuf* b = (XBuf*)com_host(obj)) { gfree(b->mem); b->mem = 0; }   // the guest object itself is left
    ret(c, 1, r);
}
static void XB_GetBufferPointer(KCpu* c) { XBuf* b = (XBuf*)com_host(A(0)); ret(c, 1, b ? b->mem : 0); }
static void XB_GetBufferSize(KCpu* c) { XBuf* b = (XBuf*)com_host(A(0)); ret(c, 1, b ? b->size : 0); }

// D3DXCreateBuffer(NumBytes, ppBuffer)
static void D3DXCreateBuffer(KCpu* c) {
    std::vector<uint8_t> z(A(0));
    wr32(A(1), xbuf_new(z.data(), A(0)));
    ret(c, 2, 0);
}

// ------------------------------------------------------------------ vkd3d-shader
struct Vkd3d {
    bool tried = false;
    void* lib = nullptr;
    PFN_vkd3d_shader_compile compile = nullptr;
    // (the header's PFN_vkd3d_shader_preprocess says void; the function returns int)
    int (*preprocess)(const vkd3d_shader_compile_info*, vkd3d_shader_code*, char**) = nullptr;
    PFN_vkd3d_shader_free_messages free_messages = nullptr;
    PFN_vkd3d_shader_free_shader_code free_code = nullptr;
};
static Vkd3d g_vk;
static std::mutex g_vk_mu;

static bool vkd3d_load() {
    if (g_vk.tried) return g_vk.lib != nullptr;
    g_vk.tried = true;
    for (const char* n : {"libvkd3d-shader.so", "libvkd3d-shader.so.1"})
        if ((g_vk.lib = dlopen(n, RTLD_NOW))) break;
    if (g_vk.lib) {
        g_vk.compile = (PFN_vkd3d_shader_compile)dlsym(g_vk.lib, "vkd3d_shader_compile");
        g_vk.preprocess = (decltype(g_vk.preprocess))dlsym(g_vk.lib, "vkd3d_shader_preprocess");
        g_vk.free_messages = (PFN_vkd3d_shader_free_messages)dlsym(g_vk.lib, "vkd3d_shader_free_messages");
        g_vk.free_code = (PFN_vkd3d_shader_free_shader_code)dlsym(g_vk.lib, "vkd3d_shader_free_shader_code");
        if (!g_vk.compile || !g_vk.preprocess || !g_vk.free_messages || !g_vk.free_code) { dlclose(g_vk.lib); g_vk.lib = nullptr; }
    }
    log("D3DX: vkd3d-shader %s", g_vk.lib ? "loaded" : "not found: shaders can't be compiled");
    return g_vk.lib != nullptr;
}

// What the game passed: #defines (D3DXMACRO list), an ID3DXInclude, and the folder a file came from
struct ShaderInput {
    std::string source, name;
    std::vector<std::pair<std::string, std::string>> macros;
    uint32_t include = 0;      // guest ID3DXInclude*, or 0
    std::string file_dir;      // Windows folder of a FromFile source ("" for memory)
};

static std::vector<std::pair<std::string, std::string>> read_macros(uint32_t p) {
    std::vector<std::pair<std::string, std::string>> m;
    for (; p && rd32(p); p += 8) m.push_back({gstr(rd32(p), 256), rd32(p + 4) ? gstr(rd32(p + 4), 4096) : std::string()});
    return m;
}

// #include: through the game's ID3DXInclude if it gave one, else from the game's files next to the source
struct IncludeCtx { const ShaderInput* in; std::map<const void*, uint32_t> guest; };
static int open_include(const char* filename, bool local, const char* parent, void* ctx, vkd3d_shader_code* out) {
    (void)parent;
    IncludeCtx* ic = (IncludeCtx*)ctx;
    if (ic->in->include) {
        KCpu* c = cpu_current();
        uint32_t name = galloc((uint32_t)strlen(filename) + 1);
        gputs(name, filename);
        uint32_t pp = galloc(8, true);
        uint32_t vt = rd32(ic->in->include);
        uint32_t hr = call_guest(c, rd32(vt), {ic->in->include, local ? 0u : 1u, name, 0, pp, pp + 4});   // Open
        gfree(name);
        uint32_t data = rd32(pp), bytes = rd32(pp + 4);
        gfree(pp);
        if (hr & 0x80000000u) return -1;
        char* copy = (char*)malloc(bytes + 1);
        memcpy(copy, KMEM + data, bytes);
        copy[bytes] = 0;
        out->code = copy;
        out->size = bytes;
        ic->guest[copy] = data;
        return 0;
    }
    std::string win = std::string(filename);
    if (!(win.size() > 1 && win[1] == ':') && !ic->in->file_dir.empty()) win = ic->in->file_dir + "\\" + win;
    std::string host = host_path(win);
    FILE* f = host.empty() ? nullptr : fopen(host.c_str(), "rb");
    if (!f) return -1;
    std::string s;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    char* copy = (char*)malloc(s.size() + 1);
    memcpy(copy, s.data(), s.size() + 1);
    out->code = copy;
    out->size = s.size();
    return 0;
}
static void close_include(const vkd3d_shader_code* code, void* ctx) {
    IncludeCtx* ic = (IncludeCtx*)ctx;
    auto it = ic->guest.find(code->code);
    if (it != ic->guest.end()) {
        uint32_t vt = rd32(ic->in->include);
        call_guest(cpu_current(), rd32(vt + 4), {ic->in->include, it->second});   // Close
        ic->guest.erase(it);
    }
    free((void*)code->code);
}

// Runs vkd3d on `in`: HLSL to D3D9 byte code (entry/profile given) or, with entry empty, only the preprocessor.
static bool vkd3d_run(const ShaderInput& in, const std::string& entry, const std::string& profile, uint32_t flags,
                      std::vector<uint8_t>& out, std::string& messages) {
    std::lock_guard<std::mutex> lk(g_vk_mu);
    if (!vkd3d_load()) { messages = "vkd3d-shader (libvkd3d-shader.so) isn't available\n"; return false; }
    std::vector<vkd3d_shader_macro> macros;
    for (auto& m : in.macros) macros.push_back({m.first.c_str(), m.second.c_str()});
    IncludeCtx ic{&in, {}};
    vkd3d_shader_preprocess_info pp{};
    pp.type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO;
    pp.macros = macros.data();
    pp.macro_count = (unsigned)macros.size();
    pp.pfn_open_include = open_include;
    pp.pfn_close_include = close_include;
    pp.include_context = &ic;
    vkd3d_shader_hlsl_source_info hl{};
    hl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hl.next = &pp;
    hl.entry_point = entry.c_str();
    hl.profile = profile.c_str();
    std::vector<vkd3d_shader_compile_option> opts;
    if (flags & 0x8) opts.push_back({VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER, VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ROW_MAJOR});
    if (flags & 0x10) opts.push_back({VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER, VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_COLUMN_MAJOR});
    if (flags & 0x1000)   // D3DXSHADER_ENABLE_BACKWARDS_COMPATIBILITY
        opts.push_back({VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY, VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_MAP_SEMANTIC_NAMES});
    vkd3d_shader_compile_info ci{};
    ci.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    ci.next = entry.empty() ? (const void*)&pp : (const void*)&hl;
    ci.source.code = in.source.data();
    ci.source.size = in.source.size();
    ci.source_type = VKD3D_SHADER_SOURCE_HLSL;
    ci.target_type = VKD3D_SHADER_TARGET_D3D_BYTECODE;
    ci.options = opts.data();
    ci.option_count = (unsigned)opts.size();
    ci.log_level = VKD3D_SHADER_LOG_WARNING;
    ci.source_name = in.name.c_str();
    vkd3d_shader_code code{};
    char* msg = nullptr;
    int r = entry.empty() ? g_vk.preprocess(&ci, &code, &msg) : g_vk.compile(&ci, &code, &msg);
    if (msg) { messages = msg; g_vk.free_messages(msg); }
    if (r < 0) return false;
    out.assign((const uint8_t*)code.code, (const uint8_t*)code.code + code.size);
    g_vk.free_code(&code);
    return true;
}

// ------------------------------------------------------------------ compiled-shader cache (save folder)
static uint64_t fnv(const std::string& s, uint64_t h = 1469598103934665603ull) {
    for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
    return h;
}
static std::string cache_path(const std::string& key) {
    char name[64];
    snprintf(name, sizeof name, "%016llx%08x.bin", (unsigned long long)fnv(key), (unsigned)(fnv(key, 7) & 0xFFFFFFFFu));
    return g_proc.save_dir + "/kiln_shaders/" + name;
}
static bool cache_get(const std::string& key, std::vector<uint8_t>& out) {
    FILE* f = fopen(cache_path(key).c_str(), "rb");
    if (!f) return false;
    // stored: key length, key, code (the key is compared, so a hash collision only costs a compile)
    uint32_t kl = 0;
    bool ok = fread(&kl, 4, 1, f) == 1 && kl == key.size();
    std::string k(kl, '\0');
    ok = ok && fread(&k[0], 1, kl, f) == kl && k == key;
    if (ok) {
        out.clear();
        uint8_t buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    }
    fclose(f);
    return ok && !out.empty();
}
static void cache_put(const std::string& key, const std::vector<uint8_t>& code) {
    mkdir((g_proc.save_dir + "/kiln_shaders").c_str(), 0755);
    std::string p = cache_path(key), tmp = p + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    uint32_t kl = (uint32_t)key.size();
    bool ok = fwrite(&kl, 4, 1, f) == 1 && fwrite(key.data(), 1, kl, f) == kl && fwrite(code.data(), 1, code.size(), f) == code.size();
    ok = fclose(f) == 0 && ok;
    if (ok) rename(tmp.c_str(), p.c_str());
    else remove(tmp.c_str());
}
static std::string cache_key(const char* kind, const ShaderInput& in, const std::string& entry, const std::string& profile, uint32_t flags) {
    // bump the version when the compile path changes, so stale results aren't used
    std::string k = std::string(kind) + "|v2|" + entry + "|" + profile + "|" + std::to_string(flags & 0x1018) + "|";
    for (auto& m : in.macros) k += m.first + "=" + m.second + ";";
    return k + "|" + in.source;
}

// ------------------------------------------------------------------ loops over an int-register count
// vkd3d can't yet compile `for (int i = 0; i < count.x; i++)` where `count` is an int4 uniform in an i# register
// (a loop as many times as the game says, e.g. once per omni light). Such a uniform is turned into a float4 in
// c(240 + N) so the loop compiles (as shader model 3, which keeps loops), and afterwards the byte code is set back
// to read i#N: its reads of c(240 + N) become reads of i#N, which PocketKiln's shader translator allows, and its
// constant table entry says i#N again, so SetVertexShaderConstantI / the constant table set it as on Windows.
static constexpr int kIntAsFloatBase = 240;

static std::string rewrite_int_loops(const std::string& src, std::set<int>& regs) {
    static const std::regex decl(R"(\bint4(\s+(\w+)\s*:\s*register\s*\(\s*)i(\d+)(\s*\)))");
    static const std::regex loop(R"(\bfor\s*\(\s*int\s+(\w+)\s*=\s*0\s*;\s*\1\s*<\s*(\w+)\s*\.\s*x\s*;)");
    std::map<std::string, int> ints;
    for (std::sregex_iterator it(src.begin(), src.end(), decl), e; it != e; ++it) ints[(*it)[2]] = std::stoi((*it)[3]);
    std::set<std::string> used;
    for (std::sregex_iterator it(src.begin(), src.end(), loop), e; it != e; ++it)
        if (ints.count((*it)[2])) used.insert((*it)[2]);
    if (used.empty()) return src;
    std::string out;
    size_t pos = 0;
    for (std::sregex_iterator it(src.begin(), src.end(), decl), e; it != e; ++it) {
        if (!used.count((*it)[2])) continue;
        int n = std::stoi((*it)[3]);
        regs.insert(n);
        out += src.substr(pos, it->position() - pos);
        out += "float4" + (*it)[1].str() + "c" + std::to_string(kIntAsFloatBase + n) + (*it)[4].str();
        pos = it->position() + it->length();
    }
    return out + src.substr(pos);
}

static uint32_t reg_type(uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); }
static uint32_t set_reg(uint32_t t, uint32_t type, uint32_t num) {
    return (t & ~0x700007FFu & ~0x1800u) | (num & 0x7FF) | ((type & 7) << 28) | ((type & 0x18) << 8);
}

static void fix_int_loops(std::vector<uint8_t>& code, const std::set<int>& regs) {
    if (regs.empty() || code.size() < 8) return;
    uint32_t* t = (uint32_t*)code.data();
    size_t n = code.size() / 4;
    // i# registers vkd3d used for itself (a loop limit) that are the game's: moved to free ones from i15 down
    std::map<uint32_t, uint32_t> moved;
    uint32_t spare = 15;
    auto remap = [&](uint32_t num) {
        auto it = moved.find(num);
        if (it != moved.end()) return it->second;
        while (regs.count((int)spare)) --spare;
        return moved[num] = spare--;
    };
    for (size_t p = 1; p < n;) {
        uint32_t ins = t[p];
        uint32_t op = ins & 0xFFFF;
        if (op == 0xFFFF) break;
        if (op == 0xFFFE) {   // comment: the constant table
            uint32_t len = (ins >> 16) & 0x7FFF;
            if (len >= 1 && p + 1 + len <= n && t[p + 1] == 0x42415443u) {   // 'CTAB'
                uint8_t* b = (uint8_t*)&t[p + 2];
                uint32_t size = (len - 1) * 4;
                uint32_t cnt = *(uint32_t*)(b + 12), info = *(uint32_t*)(b + 16);
                for (uint32_t k = 0; k < cnt && info + 20 * (k + 1) <= size; ++k) {
                    uint8_t* ci = b + info + 20 * k;
                    uint16_t regset = *(uint16_t*)(ci + 4), reg = *(uint16_t*)(ci + 6);
                    if (regset == 2 && reg >= kIntAsFloatBase && regs.count(reg - kIntAsFloatBase)) {
                        *(uint16_t*)(ci + 4) = 1;
                        *(uint16_t*)(ci + 6) = (uint16_t)(reg - kIntAsFloatBase);
                    }
                }
            }
            p += 1 + len;
            continue;
        }
        uint32_t len = (ins >> 24) & 0xF;
        size_t first = p + 1, last = p + 1 + len;
        if (op == 31) first = last;                                          // dcl: nothing to change
        if (op == 81 || op == 48 || op == 47) last = std::min(last, first + 1);   // def/defi/defb: data follows
        for (size_t q = first; q < last && q < n; ++q) {
            uint32_t ty = reg_type(t[q]), num = t[q] & 0x7FF;
            if (ty == 7 && regs.count((int)num)) t[q] = set_reg(t[q], 7, remap(num));
            else if (ty == 2 && num >= (uint32_t)kIntAsFloatBase && regs.count((int)(num - kIntAsFloatBase)))
                t[q] = set_reg(t[q], 7, num - kIntAsFloatBase);
        }
        p += 1 + len;
    }
}

// ------------------------------------------------------------------ assembler (vs/ps 1.x, 2.x arithmetic)
namespace {
struct Asm {
    bool ps = false;
    int major = 0, minor = 0;
    std::vector<uint32_t> out;
    std::string err;
    int line = 0;

    bool fail(const std::string& m) { err += "line " + std::to_string(line) + ": " + m + "\n"; return false; }

    static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

    // register name -> (type, number)
    bool reg(const std::string& s0, uint32_t& type, uint32_t& num) {
        std::string s = lower(s0);
        struct R { const char* p; uint32_t t; } fixed[] = {
            {"opos", 4}, {"ofog", 4}, {"opts", 4}, {"odepth", 9}, {"al", 15}};
        for (auto& f : fixed)
            if (s == f.p) { type = f.t; num = s == "ofog" ? 1 : s == "opts" ? 2 : 0; return true; }
        size_t k = 0;
        while (k < s.size() && isalpha((unsigned char)s[k])) ++k;
        std::string pre = s.substr(0, k), digits = s.substr(k);
        if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) return false;
        num = (uint32_t)std::stoul(digits);
        if (pre == "r") type = 0;
        else if (pre == "v") type = 1;
        else if (pre == "c") type = 2;
        else if (pre == "t" || pre == "a") type = 3;
        else if (pre == "od") type = 5;
        else if (pre == "ot") type = 6;
        else if (pre == "i") type = 7;
        else if (pre == "oc") type = 8;
        else if (pre == "s") type = 10;
        else if (pre == "b") type = 14;
        else if (pre == "p") type = 19;
        else return false;
        return true;
    }
    static uint32_t tok(uint32_t type, uint32_t num) {
        return 0x80000000u | (num & 0x7FF) | ((type & 7) << 28) | ((type & 0x18) << 8);
    }
    static int comp(char ch) {
        switch (ch) {
        case 'x': case 'r': return 0;
        case 'y': case 'g': return 1;
        case 'z': case 'b': return 2;
        case 'w': case 'a': return 3;
        }
        return -1;
    }
    bool dst(const std::string& s, uint32_t mods, uint32_t& out_tok) {
        std::string r = s, m;
        size_t dot = s.find('.');
        if (dot != std::string::npos) { r = s.substr(0, dot); m = lower(s.substr(dot + 1)); }
        uint32_t type, num;
        if (!reg(r, type, num)) return fail("bad destination '" + s + "'");
        uint32_t mask = 0;
        if (m.empty()) mask = 0xF;
        for (char ch : m) {
            int k = comp(ch);
            if (k < 0) return fail("bad write mask '" + s + "'");
            mask |= 1u << k;
        }
        out_tok = tok(type, num) | (mask << 16) | mods;
        return true;
    }
    bool src(std::string s, uint32_t& out_tok) {
        bool neg = false, cmp = false;
        if (s.compare(0, 2, "1-") == 0) { cmp = true; s = s.substr(2); }
        if (!s.empty() && s[0] == '-') { neg = true; s = s.substr(1); }
        std::string sw;
        size_t dot = s.find('.');
        if (dot != std::string::npos) { sw = lower(s.substr(dot + 1)); s = s.substr(0, dot); }
        uint32_t mod = neg ? 1 : 0;
        std::string ls = lower(s);
        auto ends = [&](const char* suf) {
            size_t l = strlen(suf);
            if (ls.size() > l && ls.compare(ls.size() - l, l, suf) == 0) { ls.resize(ls.size() - l); s.resize(ls.size()); return true; }
            return false;
        };
        if (ends("_bx2")) mod = neg ? 5 : 4;
        else if (ends("_bias")) mod = neg ? 3 : 2;
        else if (ends("_x2")) mod = neg ? 8 : 7;
        else if (ends("_dz") || ends("_db")) mod = 9;
        else if (ends("_dw") || ends("_da")) mod = 10;
        else if (ends("_abs")) mod = neg ? 12 : 11;
        if (cmp) mod = 6;
        uint32_t type, num;
        if (!reg(s, type, num)) return fail("bad source '" + s + "'");
        uint32_t swz = 0xE4;
        if (!sw.empty()) {
            if (sw.size() > 4) return fail("bad swizzle '" + sw + "'");
            int c4[4];
            for (size_t k = 0; k < 4; ++k) {
                int v = comp(sw[std::min(k, sw.size() - 1)]);
                if (v < 0) return fail("bad swizzle '" + sw + "'");
                c4[k] = v;
            }
            swz = (uint32_t)(c4[0] | c4[1] << 2 | c4[2] << 4 | c4[3] << 6);
        }
        out_tok = tok(type, num) | (swz << 16) | (mod << 24);
        return true;
    }

    int opcode(const std::string& base) {
        static const std::map<std::string, int> ops = {
            {"nop", 0}, {"mov", 1}, {"add", 2}, {"sub", 3}, {"mad", 4}, {"mul", 5}, {"rcp", 6}, {"rsq", 7}, {"dp3", 8},
            {"dp4", 9}, {"min", 10}, {"max", 11}, {"slt", 12}, {"sge", 13}, {"exp", 14}, {"log", 15}, {"lit", 16},
            {"dst", 17}, {"lrp", 18}, {"frc", 19}, {"m4x4", 20}, {"m4x3", 21}, {"m3x4", 22}, {"m3x3", 23}, {"m3x2", 24},
            {"pow", 32}, {"crs", 33}, {"sgn", 34}, {"abs", 35}, {"nrm", 36}, {"sincos", 37}, {"mova", 46},
            {"texcoord", 64}, {"texcrd", 64}, {"texkill", 65}, {"tex", 66}, {"texld", 66}, {"texbem", 67}, {"texbeml", 68},
            {"texreg2ar", 69}, {"texreg2gb", 70}, {"texm3x2pad", 71}, {"texm3x2tex", 72}, {"texm3x3pad", 73},
            {"texm3x3tex", 74}, {"texm3x3spec", 76}, {"texm3x3vspec", 77}, {"expp", 78}, {"logp", 79}, {"cnd", 80},
            {"def", 81}, {"texreg2rgb", 82}, {"texdp3tex", 83}, {"texm3x2depth", 84}, {"texdp3", 85}, {"texm3x3", 86},
            {"texdepth", 87}, {"cmp", 88}, {"bem", 89}, {"dp2add", 90}, {"dsx", 91}, {"dsy", 92}, {"texldd", 93},
            {"texldl", 95}};
        auto it = ops.find(base);
        return it == ops.end() ? -1 : it->second;
    }

    bool statement(std::string text) {
        size_t a = text.find_first_not_of(" \t\r");
        if (a == std::string::npos) return true;
        text = text.substr(a);
        bool coissue = false;
        if (text[0] == '+') { coissue = true; text = text.substr(1); text = text.substr(std::min(text.size(), text.find_first_not_of(" \t"))); }
        size_t sp = text.find_first_of(" \t");
        std::string name = lower(text.substr(0, sp)), rest = sp == std::string::npos ? "" : text.substr(sp);
        std::string args;
        for (char ch : rest) if (!isspace((unsigned char)ch)) args += ch;
        if (out.empty()) {   // version: vs.1.1 / ps_2_0 / ps.1.4 ...
            std::string v = name + args;
            if (v.size() >= 6 && (v.compare(0, 2, "vs") == 0 || v.compare(0, 2, "ps") == 0) && (v[2] == '.' || v[2] == '_') &&
                isdigit((unsigned char)v[3]) && (v[4] == '.' || v[4] == '_')) {
                ps = v[0] == 'p';
                major = v[3] - '0';
                minor = isdigit((unsigned char)v[5]) ? v[5] - '0' : 1;   // vs_2_x / ps_2_x: the 2.x extensions
                if (major > 2) return fail("shader model " + v + " assembly isn't supported");
                out.push_back((ps ? 0xFFFF0000u : 0xFFFE0000u) | (uint32_t)major << 8 | (uint32_t)minor);
                return true;
            }
            return fail("expected a version (such as ps.1.1) before '" + name + "'");
        }
        if (name == "phase") { out.push_back(0xFFFDu); return true; }
        std::vector<std::string> ops;
        for (size_t p = 0; p <= args.size();) {
            size_t q = args.find(',', p);
            if (q == std::string::npos) q = args.size();
            if (q > p) ops.push_back(args.substr(p, q - p));
            p = q + 1;
        }
        // instruction modifiers: _sat _pp _centroid _x2 _x4 _x8 _d2 _d4 _d8
        std::string base = name;
        uint32_t mods = 0;
        size_t us = name.find('_');
        if (us != std::string::npos && name.compare(0, 4, "dcl_") != 0) {
            base = name.substr(0, us);
            std::string m = name.substr(us);
            for (size_t p = 0; p < m.size();) {
                size_t q = m.find('_', p + 1);
                std::string mod = m.substr(p + 1, (q == std::string::npos ? m.size() : q) - p - 1);
                if (mod == "sat") mods |= 1u << 20;
                else if (mod == "pp") mods |= 2u << 20;
                else if (mod == "centroid") mods |= 4u << 20;
                else if (mod == "x2") mods |= 1u << 24;
                else if (mod == "x4") mods |= 2u << 24;
                else if (mod == "x8") mods |= 3u << 24;
                else if (mod == "d2") mods |= 0xFu << 24;
                else if (mod == "d4") mods |= 0xEu << 24;
                else if (mod == "d8") mods |= 0xDu << 24;
                else return fail("unknown modifier '_" + mod + "' on '" + name + "'");
                if (q == std::string::npos) break;
                p = q;
            }
        }
        int op = opcode(base);
        if (op < 0) return fail(name.compare(0, 4, "dcl_") == 0 || name == "dcl" ? "declarations ('" + name + "') aren't supported"
                                                                                 : "unknown instruction '" + name + "'");
        std::vector<uint32_t> toks;
        if (op == 81) {   // def cN, x, y, z, w
            if (ops.size() != 5) return fail("def needs a register and four values");
            uint32_t d;
            if (!dst(ops[0], 0, d)) return false;
            toks.push_back(d);
            for (int k = 1; k < 5; ++k) {
                char* e = nullptr;
                float f = strtof(ops[k].c_str(), &e);
                if (!e || *e) return fail("bad number '" + ops[k] + "'");
                uint32_t u;
                memcpy(&u, &f, 4);
                toks.push_back(u);
            }
        } else if (op == 65 && ps && major < 2) {   // texkill tN: a destination
            if (ops.size() != 1) return fail("texkill needs one register");
            uint32_t d;
            if (!dst(ops[0], 0, d)) return false;
            toks.push_back(d);
        } else {
            for (size_t k = 0; k < ops.size(); ++k) {
                uint32_t t;
                if (k == 0 && op != 65) { if (!dst(ops[k], mods, t)) return false; }
                else if (!src(ops[k], t)) return false;
                toks.push_back(t);
            }
        }
        uint32_t ins = (uint32_t)op | (coissue ? 0x40000000u : 0);
        if (major >= 2) ins |= (uint32_t)toks.size() << 24;
        out.push_back(ins);
        out.insert(out.end(), toks.begin(), toks.end());
        return true;
    }

    bool run(const std::string& text) {
        size_t p = 0;
        bool ok = true;
        while (p < text.size()) {
            size_t q = text.find('\n', p);
            if (q == std::string::npos) q = text.size();
            std::string l = text.substr(p, q - p);
            ++line;
            for (const char* cm : {"//", ";"}) { size_t k = l.find(cm); if (k != std::string::npos) l.resize(k); }
            if (!l.empty() && l.find_first_not_of(" \t\r") != std::string::npos && l.find_first_not_of(" \t\r") == l.find('#'))
                l.clear();   // a line marker the preprocessor left
            if (!statement(l)) ok = false;
            p = q + 1;
        }
        if (out.empty()) ok = fail("no shader version");
        out.push_back(0x0000FFFFu);
        return ok;
    }
};
}  // namespace

// ------------------------------------------------------------------ D3DX entry points
static std::string read_file(const std::string& win, std::string* dir) {
    std::string host = host_path(win);
    FILE* f = host.empty() ? nullptr : fopen(host.c_str(), "rb");
    if (!f) return std::string("\x01", 1);   // marks "missing"
    std::string s;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    if (dir) {
        size_t k = win.find_last_of("\\/");
        *dir = k == std::string::npos ? "" : win.substr(0, k);
    }
    return s;
}

static void give(uint32_t pp, uint32_t obj) { if (pp) wr32(pp, obj); }

static uint32_t compile_shader(ShaderInput& in, uint32_t entry_p, uint32_t profile_p, uint32_t flags, uint32_t pp_shader,
                               uint32_t pp_err, uint32_t pp_ctab) {
    give(pp_shader, 0); give(pp_err, 0); give(pp_ctab, 0);
    std::string entry = entry_p ? gstr(entry_p, 256) : "main", profile = profile_p ? gstr(profile_p, 64) : "";
    static const bool shader_log = kiln_switch("KILN_SHADERLOG") != nullptr;
    std::string key = cache_key("hlsl", in, entry, profile, flags);
    std::vector<uint8_t> code;
    std::string msgs;
    bool cached = cache_get(key, code);
    if (!cached) {
        std::set<int> regs;
        ShaderInput rw = in;
        rw.source = rewrite_int_loops(in.source, regs);
        std::string prof = profile;
        if (!regs.empty() && prof.size() >= 4 && prof[3] == '2') prof = prof.substr(0, 3) + "3_0";
        bool ok = vkd3d_run(rw, entry, prof, flags, code, msgs);
        // Shader model 1 HLSL that vkd3d can't compile (it rejects some of its own ps_1_4 texld output) is compiled
        // for model 2: PocketKiln's translator takes either, and model 2 can do all that model 1 can.
        if (!ok && prof.size() >= 4 && prof[3] == '1') {
            std::string msgs2;
            std::string p2 = prof.substr(0, 3) + "2_0";
            if ((ok = vkd3d_run(rw, entry, p2, flags, code, msgs2))) {
                if (shader_log) log("D3DXCompileShader %s (%s, %s): compiled as %s", in.name.c_str(), entry.c_str(), profile.c_str(), p2.c_str());
                msgs = msgs2;
            }
        }
        if (!ok) {
            log("D3DXCompileShader %s (%s, %s) failed:\n%s", in.name.c_str(), entry.c_str(), profile.c_str(), msgs.c_str());
            give(pp_err, xbuf_text(msgs));
            return E_FAIL;
        }
        fix_int_loops(code, regs);
        cache_put(key, code);
        if (shader_log) log("D3DXCompileShader %s (%s, %s%s): %zu bytes", in.name.c_str(), entry.c_str(), profile.c_str(),
                            regs.empty() ? "" : ", loop over i# as shader model 3", code.size());
    }
    give(pp_shader, xbuf_new(code.data(), (uint32_t)code.size()));
    if (pp_ctab) {
        // the constant table is read from the byte code, as D3DXGetShaderConstantTable does
        uint32_t tmp = galloc((uint32_t)code.size());
        memcpy(KMEM + tmp, code.data(), code.size());
        give(pp_ctab, d3dx_constant_table(tmp));
        gfree(tmp);
    }
    if (!msgs.empty() && pp_err) give(pp_err, xbuf_text(msgs));
    return 0;
}

static uint32_t assemble_shader(ShaderInput& in, uint32_t pp_shader, uint32_t pp_err) {
    give(pp_shader, 0); give(pp_err, 0);
    static const bool shader_log = kiln_switch("KILN_SHADERLOG") != nullptr;
    std::string key = cache_key("asm", in, "", "", 0);
    std::vector<uint8_t> code;
    if (!cache_get(key, code)) {
        std::vector<uint8_t> pre;
        std::string msgs;
        if (!vkd3d_run(in, "", "", 0, pre, msgs)) {
            log("D3DXAssembleShader %s: preprocessing failed:\n%s", in.name.c_str(), msgs.c_str());
            give(pp_err, xbuf_text(msgs));
            return D3DXERR_INVALIDDATA;
        }
        Asm a;
        if (!a.run(std::string(pre.begin(), pre.end()))) {
            log("D3DXAssembleShader %s failed:\n%s", in.name.c_str(), a.err.c_str());
            give(pp_err, xbuf_text(a.err));
            return D3DXERR_INVALIDDATA;
        }
        code.assign((const uint8_t*)a.out.data(), (const uint8_t*)(a.out.data() + a.out.size()));
        cache_put(key, code);
        if (shader_log) log("D3DXAssembleShader %s: %zu bytes", in.name.c_str(), code.size());
    }
    give(pp_shader, xbuf_new(code.data(), (uint32_t)code.size()));
    return 0;
}

// D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable)
static void D3DXCompileShader(KCpu* c) {
    ShaderInput in;
    in.source.assign((const char*)KMEM + A(0), A(1));
    in.name = "memory";
    in.macros = read_macros(A(2));
    in.include = A(3);
    ret(c, 10, compile_shader(in, A(4), A(5), A(6), A(7), A(8), A(9)));
}
// D3DXCompileShaderFromFileA(pSrcFile, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable)
static void D3DXCompileShaderFromFileA(KCpu* c) {
    ShaderInput in;
    in.name = gstr(A(0), 1024);
    in.source = read_file(in.name, &in.file_dir);
    if (in.source == std::string("\x01", 1)) {
        log("D3DXCompileShaderFromFileA: %s not found", in.name.c_str());
        give(A(6), 0); give(A(7), 0); give(A(8), 0);
        ret(c, 9, D3DXERR_INVALIDDATA);
        return;
    }
    in.macros = read_macros(A(1));
    in.include = A(2);
    ret(c, 9, compile_shader(in, A(3), A(4), A(5), A(6), A(7), A(8)));
}
// D3DXAssembleShader(pSrcData, SrcDataLen, pDefines, pInclude, Flags, ppShader, ppErrorMsgs)
static void D3DXAssembleShader(KCpu* c) {
    ShaderInput in;
    in.source.assign((const char*)KMEM + A(0), A(1));
    in.name = "memory";
    in.macros = read_macros(A(2));
    in.include = A(3);
    ret(c, 7, assemble_shader(in, A(5), A(6)));
}
// D3DXAssembleShaderFromFileA(pSrcFile, pDefines, pInclude, Flags, ppShader, ppErrorMsgs)
static void D3DXAssembleShaderFromFileA(KCpu* c) {
    ShaderInput in;
    in.name = gstr(A(0), 1024);
    in.source = read_file(in.name, &in.file_dir);
    if (in.source == std::string("\x01", 1)) {
        log("D3DXAssembleShaderFromFileA: %s not found", in.name.c_str());
        give(A(4), 0); give(A(5), 0);
        ret(c, 6, D3DXERR_INVALIDDATA);
        return;
    }
    in.macros = read_macros(A(1));
    in.include = A(2);
    ret(c, 6, assemble_shader(in, A(4), A(5)));
}


// D3DXPreprocessShaderFromFileA(pSrcFile, pDefines, pInclude, ppShaderText, ppErrorMsgs): the source with includes and
// macros worked in, as text
static void D3DXPreprocessShaderFromFileA(KCpu* c) {
    ShaderInput in;
    in.name = gstr(A(0), 1024);
    in.source = read_file(in.name, &in.file_dir);
    give(A(3), 0); give(A(4), 0);
    if (in.source == std::string("\x01", 1)) {
        log("D3DXPreprocessShaderFromFileA: %s not found", in.name.c_str());
        ret(c, 5, D3DXERR_INVALIDDATA);
        return;
    }
    in.macros = read_macros(A(1));
    in.include = A(2);
    std::vector<uint8_t> pre;
    std::string msgs;
    if (!vkd3d_run(in, "", "", 0, pre, msgs)) {
        give(A(4), xbuf_text(msgs));
        ret(c, 5, D3DXERR_INVALIDDATA);
        return;
    }
    give(A(3), xbuf_text(std::string(pre.begin(), pre.end())));
    if (!msgs.empty()) give(A(4), xbuf_text(msgs));
    ret(c, 5, 0);
}

// D3DXDisassembleShader(pShader, EnableColorCode, pComments, ppDisassembly): a game asks for this only to show or log
// shaders; it gets the shader's version and size as a comment
static void D3DXDisassembleShader(KCpu* c) {
    uint32_t ver = A(0) ? rd32(A(0)) : 0;
    char t[96];
    snprintf(t, sizeof t, "// %s_%u_%u shader\n", (ver >> 16) == 0xFFFE ? "vs" : "ps", (ver >> 8) & 0xFF, ver & 0xFF);
    give(A(3), xbuf_text(t));
    ret(c, 4, 0);
}

// a shader's tokens: the size in dwords up to and including the end token (0x0000FFFF)
static uint32_t shader_dwords(uint32_t fn) {
    if (!fn) return 0;
    for (uint32_t i = 1; i < (1u << 20); ) {
        uint32_t t = rd32(fn + 4 * i);
        if (t == 0x0000FFFFu) return i + 1;
        uint32_t op = t & 0xFFFF;
        if (op == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }   // a comment
        i += 1 + ((t >> 24) & 0xF);
    }
    return 0;
}
// D3DXGetShaderSize(pFunction): its size in bytes
static void D3DXGetShaderSize(KCpu* c) { ret(c, 1, 4 * shader_dwords(A(0))); }

static uint32_t guest_string(const char* s) {
    uint32_t a = galloc((uint32_t)strlen(s) + 1);
    memcpy(KMEM + a, s, strlen(s) + 1);
    return a;
}
// D3DXGetVertexShaderProfile / D3DXGetPixelShaderProfile(pDevice): the best the device runs, shader model 3
static void D3DXGetVertexShaderProfile(KCpu* c) { static uint32_t s = guest_string("vs_3_0"); ret(c, 1, s); }
static void D3DXGetPixelShaderProfile(KCpu* c) { static uint32_t s = guest_string("ps_3_0"); ret(c, 1, s); }

// D3DXGetShaderInputSemantics / D3DXGetShaderOutputSemantics(pFunction, pSemantics, pCount): the D3DXSEMANTIC
// (usage, index) of each input / output register, from the shader's declarations (and, for outputs of a vertex shader
// before 3.0, the registers it writes)
static void shader_semantics(KCpu* c, bool outputs) {
    uint32_t fn = A(0), outp = A(1), cnt = A(2);
    std::vector<std::pair<uint32_t, uint32_t>> sem;
    auto add = [&](uint32_t u, uint32_t i) {
        for (auto& x : sem) if (x.first == u && x.second == i) return;
        sem.push_back({u, i});
    };
    if (fn) {
        uint32_t ver = rd32(fn);
        bool vs = (ver >> 16) == 0xFFFE;
        uint32_t major = (ver >> 8) & 0xFF;
        uint32_t n = shader_dwords(fn);
        for (uint32_t i = 1; i + 1 < n; ) {
            uint32_t t = rd32(fn + 4 * i);
            uint32_t op = t & 0xFFFF;
            if (op == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }
            uint32_t len = (t >> 24) & 0xF;
            auto regtype = [](uint32_t r) { return ((r >> 28) & 7) | ((r >> 8) & 0x18); };
            if (op == 0x1F && len >= 2) {   // dcl
                uint32_t d = rd32(fn + 4 * (i + 1)), r = rd32(fn + 4 * (i + 2));
                uint32_t rt = regtype(r), rn = r & 0x7FF;
                uint32_t usage = d & 0x1F, idx = (d >> 16) & 0xF;
                bool is_out = rt == 6 && major >= 3;               // o# (vs_3_0)
                bool is_in = rt == 1 || (rt == 3 && !vs);          // v#, and t# in a pixel shader
                if (!vs && major < 3) {                             // ps_2: v# are colours, t# texture coordinates
                    if (rt == 1) { usage = 10; idx = rn; }
                    if (rt == 3) { usage = 5; idx = rn; }
                }
                if (outputs ? is_out : is_in) add(usage, idx);
            } else if (outputs && len >= 1 && op != 0x51 && op != 0x30 && op != 0x31 && op != 0x1F) {
                // vs before 3.0 / any ps: what's written (oPos, oFog, oPts, oD#, oT#; a pixel shader's oC#, oDepth)
                uint32_t r = rd32(fn + 4 * (i + 1));
                uint32_t rt = regtype(r), rn = r & 0x7FF;
                if (vs && major < 3) {
                    if (rt == 4) add(rn == 0 ? 0 : rn == 1 ? 11 : 4, 0);   // POSITION, FOG, PSIZE
                    if (rt == 5) add(10, rn);                              // COLOR
                    if (rt == 6) add(5, rn);                               // TEXCOORD
                } else if (!vs) {
                    if (rt == 8) add(10, rn);                              // COLOR
                    if (rt == 9) add(12, 0);                               // DEPTH
                }
            }
            i += 1 + len;
        }
    }
    if (outp) for (size_t k = 0; k < sem.size(); ++k) { wr32(outp + 8 * (uint32_t)k, sem[k].first); wr32(outp + 8 * (uint32_t)k + 4, sem[k].second); }
    if (cnt) wr32(cnt, (uint32_t)sem.size());
    ret(c, 3, 0);
}
static void D3DXGetShaderInputSemantics(KCpu* c) { shader_semantics(c, false); }
static void D3DXGetShaderOutputSemantics(KCpu* c) { shader_semantics(c, true); }

// D3DXFloat32To16Array / D3DXFloat16To32Array(pOut, pIn, n): returns pOut
static void D3DXFloat32To16Array(KCpu* c) {
    for (uint32_t k = 0; k < A(2); ++k) {
        float f; uint32_t b = rd32(A(1) + 4 * k); memcpy(&f, &b, 4);
        uint32_t sgn = (b >> 16) & 0x8000, e = (b >> 23) & 0xFF, m = b & 0x7FFFFF;
        uint16_t h;
        if (e == 0xFF) h = (uint16_t)(sgn | 0x7C00 | (m ? 0x200 : 0));
        else {
            int ee = (int)e - 127 + 15;
            if (ee >= 31) h = (uint16_t)(sgn | 0x7BFF);   // D3DX clamps to the largest half rather than infinity
            else if (ee <= 0) {
                if (ee < -10) h = (uint16_t)sgn;
                else { uint32_t mm = (m | 0x800000) >> (1 - ee); h = (uint16_t)(sgn | ((mm + 0x1000) >> 13)); }
            } else {
                uint32_t v = ((uint32_t)ee << 10) | (m >> 13);
                if ((m & 0x1FFF) > 0x1000 || ((m & 0x1FFF) == 0x1000 && (v & 1))) ++v;   // round to nearest even
                h = (uint16_t)(sgn | std::min<uint32_t>(v, 0x7BFF));
            }
        }
        (void)f;
        wr16(A(0) + 2 * k, h);
    }
    ret(c, 3, A(0));
}
static void D3DXFloat16To32Array(KCpu* c) {
    for (uint32_t k = 0; k < A(2); ++k) {
        uint32_t h = rd16(A(1) + 2 * k);
        uint32_t sgn = (h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, b;
        if (e == 0) {
            if (!m) b = sgn;
            else { int ee = -1; do { m <<= 1; ++ee; } while (!(m & 0x400)); b = sgn | ((uint32_t)(127 - 15 - ee) << 23) | ((m & 0x3FF) << 13); }
        } else if (e == 31) b = sgn | 0x7F800000u | (m << 13);
        else b = sgn | ((e + 127 - 15) << 23) | (m << 13);
        wr32(A(0) + 4 * k, b);
    }
    ret(c, 3, A(0));
}

#undef A

void register_d3dx_effect(bool fast_effects);   // rt_d3dx9_effect.cpp

void register_d3dx9_shader(bool fast_effects) {
    register_d3dx_effect(fast_effects);
#define R(n) reg_import("d3dx9_43.dll", #n, n)
    R(D3DXCompileShader); R(D3DXCompileShaderFromFileA); R(D3DXAssembleShader); R(D3DXAssembleShaderFromFileA);
    R(D3DXCreateBuffer); R(D3DXPreprocessShaderFromFileA); R(D3DXDisassembleShader); R(D3DXGetShaderSize);
    R(D3DXGetVertexShaderProfile); R(D3DXGetPixelShaderProfile); R(D3DXGetShaderInputSemantics);
    R(D3DXGetShaderOutputSemantics); R(D3DXFloat32To16Array); R(D3DXFloat16To32Array);
#undef R
    c_xbuf.methods = {{"QueryInterface", 3, XB_QueryInterface}, {"AddRef", 1, XB_AddRef}, {"Release", 1, XB_Release},
                      {"GetBufferPointer", 1, XB_GetBufferPointer}, {"GetBufferSize", 1, XB_GetBufferSize}};
}

}  // namespace krt
