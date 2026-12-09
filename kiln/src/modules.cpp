// PocketKiln - games split over an exe and DLLs
// SPDX-License-Identifier: MIT
#include "kiln/modules.h"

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
        std::string p = find_in(dir, f);
        if (p.empty()) { err = "the game folder has no " + f; return false; }
        if (!add(f, p)) return false;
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

} // namespace kiln
