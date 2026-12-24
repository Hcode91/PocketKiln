// PocketKiln - games split over an exe and DLLs
// SPDX-License-Identifier: MIT
#include "kiln/modules.h"
#include "kiln/analyse.h"
#include "kiln/recomp.h"

#include <cstdio>

#include <algorithm>
#include <cctype>
#include <dirent.h>

namespace kiln {

std::map<uint32_t, std::string> known_replacements(const PeImage& pe) {
    std::map<uint32_t, std::string> out;
    // appMemcpy: push ebp; mov ebp,esp; push ebx/esi/edi; (cmp [GIsMMX],0 | mov eax,[&GIsMMX]; cmp [eax],0); je far;
    // then mov ecx,[ebp+10h]; mov edi,[ebp+8]; mov esi,[ebp+0Ch]; mov ebx,ecx; cld; cmp ecx,40h
    static const uint8_t tail[] = {0x8B, 0x4D, 0x10, 0x8B, 0x7D, 0x08, 0x8B, 0x75, 0x0C, 0x8B, 0xD9, 0xFC, 0x83, 0xF9, 0x40};
    for (const auto& s : pe.sections()) {
        if (!s.executable()) continue;
        const uint8_t* p = pe.ptr_va(pe.image_base() + s.va);
        uint32_t n = std::min(s.vsize, s.raw_size);
        for (uint32_t k = 0; p && k + 40 <= n; ++k) {
            if (p[k] != 0x55 || p[k + 1] != 0x8B || p[k + 2] != 0xEC || p[k + 3] != 0x53 || p[k + 4] != 0x56 || p[k + 5] != 0x57) continue;
            uint32_t t;
            if (p[k + 6] == 0xA1 && p[k + 11] == 0x83 && p[k + 12] == 0x38 && p[k + 13] == 0x00 && p[k + 14] == 0x0F && p[k + 15] == 0x84)
                t = k + 20;   // the flag through an imported pointer
            else if (p[k + 6] == 0x83 && p[k + 7] == 0x3D && p[k + 12] == 0x00 && p[k + 13] == 0x0F && p[k + 14] == 0x84)
                t = k + 19;   // the flag in this module
            else continue;
            if (std::equal(tail, tail + sizeof tail, p + t)) out[pe.image_base() + s.va + k] = "memcpy";
        }
    }
    return out;
}

std::string module_stem(const std::string& file) {
    std::string s = file;
    size_t dot = s.find_last_of('.');
    if (dot != std::string::npos) s = s.substr(0, dot);
    for (auto& ch : s) ch = std::isalnum((unsigned char)ch) ? (char)std::tolower((unsigned char)ch) : '_';
    return s;
}

static std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

// the file in [dir] named [name], ignoring case ("" if none)
static std::string find_in(const std::string& dir, const std::string& name) {
    DIR* d = opendir(dir.c_str());
    if (!d) return "";
    std::string want = lower(name), found;
    while (dirent* e = readdir(d))
        if (lower(e->d_name) == want) { found = dir + "/" + e->d_name; break; }
    closedir(d);
    return found;
}

bool load_game_modules(const std::string& exe_path, const std::vector<std::string>& dlls, std::vector<GameModule>& out,
                       std::string& err) {
    out.clear();
    size_t slash = exe_path.find_last_of('/');
    std::string dir = slash == std::string::npos ? "." : exe_path.substr(0, slash);
    auto add = [&](const std::string& file, const std::string& path) {
        GameModule m;
        m.file = file;
        m.stem = module_stem(file);
        m.path = path;
        m.pe = std::make_shared<PeImage>();
        if (!m.pe->load(path)) { err = file + ": " + m.pe->error(); return false; }
        for (auto& o : out)
            if (o.stem == m.stem) { err = file + ": two modules named " + m.stem; return false; }
        out.push_back(std::move(m));
        return true;
    };
    if (!add(exe_path.substr(slash == std::string::npos ? 0 : slash + 1), exe_path)) return false;
    for (const auto& f : dlls) {
        // a full path: a DLL the game unpacked from its own data when it ran (kept in its save folder, see
        // rt_kernel32.cpp's keep_unpacked), named as the file is
        if (!f.empty() && f[0] == '/') {
            if (!add(f.substr(f.find_last_of('/') + 1), f)) return false;
            continue;
        }
        // in the game folder, or a folder inside it ("HuniePop_Data/Mono/mono.dll"): each step found ignoring case.
        // The module is known by its file's name alone, as the game loads it.
        std::string p = dir, rest = f;
        for (size_t cut; !p.empty() && (cut = rest.find('/')) != std::string::npos; rest = rest.substr(cut + 1)) p = find_in(p, rest.substr(0, cut));
        if (!p.empty()) p = find_in(p, rest);
        if (p.empty()) { err = "the game folder has no " + f; return false; }
        if (!add(rest, p)) return false;
    }
    // the ranges taken so far (64 KB aligned)
    std::vector<std::pair<uint64_t, uint64_t>> taken;
    auto span = [](const PeImage& pe) {
        return std::make_pair((uint64_t)pe.image_base(), ((uint64_t)pe.image_base() + pe.size_of_image() + 0xFFFF) & ~0xFFFFull);
    };
    auto clashes = [&](uint64_t lo, uint64_t hi) {
        for (auto& [a, b] : taken) if (lo < b && a < hi) return true;
        return false;
    };
    for (auto& m : out)
        if (&m == &out[0] || !m.pe->has_relocs()) {
            auto s = span(*m.pe);
            if (clashes(s.first, s.second)) { err = m.file + " can't be moved and overlaps another module"; return false; }
            taken.push_back(s);
        }
    uint64_t next = 0x01000000;
    for (auto& m : out) {
        if (&m == &out[0] || !m.pe->has_relocs()) continue;
        uint64_t size = (m.pe->size_of_image() + 0xFFFFull) & ~0xFFFFull;
        while (clashes(next, next + size)) next += 0x10000;
        if (next + size > 0x08000000) { err = "the game's DLLs don't fit below the heap"; return false; }
        if (!m.pe->rebase((uint32_t)next)) { err = m.file + ": " + m.pe->error(); return false; }
        taken.push_back({next, next + size});
        next += size;
    }
    return true;
}


bool recompile_game_modules(const std::string& exe_path, const std::string& out_dir, const GameConfig& gc,
                            const std::function<void(const char*, uint64_t, uint64_t)>& progress, ModulesRecompStats& stats,
                            std::string& err) {
    std::vector<GameModule> mods;
    if (!load_game_modules(exe_path, gc.modules, mods, err)) return false;
    stats.modules = mods.size();
    // every module's exported functions, at the addresses the modules are placed at
    std::map<std::string, std::pair<std::map<std::string, uint32_t>, std::map<uint16_t, uint32_t>>> exported;
    for (const auto& m : mods) {
        auto& [by_name, by_ord] = exported[lower(m.file)];
        for (const auto& e : m.pe->exports()) {
            if (!e.rva || !e.forward.empty()) continue;
            uint32_t va = m.pe->image_base() + e.rva;
            if (!m.pe->is_code_va(va)) continue;
            if (!e.name.empty()) by_name[e.name] = va;
            by_ord[e.ordinal] = va;
        }
    }
    for (size_t k = 0; k < mods.size(); ++k) {
        const auto& m = mods[k];
        const PeImage& pe = *m.pe;
        if (progress) progress("modules", k, mods.size());
        Analyser a(pe);
        AnalysisOptions aopt;
        for (uint32_t va : gc.extra_entries) if (pe.contains_va(va)) aopt.extra_entries.push_back(va);
        std::map<uint32_t, std::string> hle;
        for (auto& [va, n] : gc.hle) if (pe.contains_va(va)) hle[va] = n;
        for (auto& [va, n] : known_replacements(pe)) hle.emplace(va, n);
        for (auto& [va, n] : hle) aopt.extra_entries.push_back(va);
        for (const auto& e : pe.exports())
            if (e.rva && pe.is_code_va(pe.image_base() + e.rva)) aopt.extra_entries.push_back(pe.image_base() + e.rva);
        a.run(aopt);
        RecompOptions opt;
        opt.out_dir = out_dir;
        opt.module = k == 0 ? "" : m.stem;
        opt.hle = hle;
        for (const auto& im : pe.imports()) {
            std::string dll = lower(im.dll);
            if (auto al = gc.module_aliases.find(dll); al != gc.module_aliases.end()) dll = al->second;
            auto ex = exported.find(dll);
            if (ex == exported.end()) continue;
            if (!im.name.empty()) {
                auto f = ex->second.first.find(im.name);
                if (f != ex->second.first.end()) opt.import_targets[im.iat_va] = f->second;
            } else {
                auto f = ex->second.second.find(im.ordinal);
                if (f != ex->second.second.end()) opt.import_targets[im.iat_va] = f->second;
            }
        }
        stats.direct_imports += opt.import_targets.size();
        RecompStats st;
        if (!recompile(pe, a, opt, st, err)) { err = m.file + ": " + err; return false; }
        stats.functions += st.functions; stats.instructions += st.instructions; stats.files += st.files; stats.c_bytes += st.c_bytes;
        for (auto& [n, c] : st.unimplemented) stats.unimplemented[n] += c;
    }
    FILE* f = std::fopen((out_dir + "/k_modules.c").c_str(), "wb");
    if (!f) { err = "cannot write k_modules.c"; return false; }
    std::fprintf(f, "/* Generated by PocketKiln: the game's DLLs' function tables. */\n#include \"kiln_rt.h\"\n");
    for (size_t k = 1; k < mods.size(); ++k)
        std::fprintf(f, "extern const unsigned kiln_func_count_%s;\nextern const struct {uint32_t va;KFunc fn;} kiln_funcs_%s[];\n",
                     mods[k].stem.c_str(), mods[k].stem.c_str());
    std::fprintf(f, "void kiln_register_modules(void (*add)(const void* table, unsigned count)) {\n");
    for (size_t k = 1; k < mods.size(); ++k)
        std::fprintf(f, "    add(kiln_funcs_%s, kiln_func_count_%s);\n", mods[k].stem.c_str(), mods[k].stem.c_str());
    std::fprintf(f, "}\n");
    std::fclose(f);
    stats.files += 1;
    if (progress) progress("modules", mods.size(), mods.size());
    return true;
}

} // namespace kiln
