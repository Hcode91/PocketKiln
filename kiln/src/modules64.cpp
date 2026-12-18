// PocketKiln - 64-bit games split over an exe and DLLs
// SPDX-License-Identifier: MIT
#include "kiln/modules64.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <dirent.h>
#include <cstring>
#include <functional>

namespace kiln {

static std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

static std::string stem_of(const std::string& file) {
    std::string s = file.substr(file.find_last_of("/\\") == std::string::npos ? 0 : file.find_last_of("/\\") + 1);
    size_t dot = s.find_last_of('.');
    if (dot != std::string::npos) s = s.substr(0, dot);
    for (auto& ch : s) ch = std::isalnum((unsigned char)ch) ? (char)std::tolower((unsigned char)ch) : '_';
    return s;
}

// [rel] (folders separated by /) under [dir], each part matched without regard to case ("" if missing)
static std::string find_ci(const std::string& dir, const std::string& rel) {
    std::string cur = dir;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string part = rel.substr(i, j - i), found;
        if (part == ".") {
            // stay in cur
        } else if (part == "..") {
            size_t sl = cur.find_last_of('/');
            if (sl != std::string::npos && sl > 0) cur = cur.substr(0, sl);
        } else if (!part.empty()) {
            DIR* d = opendir(cur.c_str());
            if (!d) return "";
            while (dirent* e = readdir(d))
                if (lower(e->d_name) == lower(part)) { found = e->d_name; break; }
            closedir(d);
            if (found.empty()) return "";
            cur += "/" + found;
        }
        i = j + 1;
    }
    return cur;
}

bool load_game_modules64(const std::string& exe_path, const std::vector<std::string>& dlls, std::vector<GameModule64>& out,
                         std::string& err) {
    out.clear();
    size_t slash = exe_path.find_last_of('/');
    std::string dir = slash == std::string::npos ? "." : exe_path.substr(0, slash);
    auto add = [&](const std::string& file, const std::string& path) {
        GameModule64 m;
        m.file = file;
        m.name = lower(file.substr(file.find_last_of("/\\") == std::string::npos ? 0 : file.find_last_of("/\\") + 1));
        m.stem = out.empty() ? "" : stem_of(file);
        m.path = path;
        m.pe = std::make_shared<Pe64Image>();
        if (!m.pe->load(path)) { err = file + ": " + m.pe->error(); return false; }
        for (auto& o : out)
            if (o.name == m.name || (!m.stem.empty() && o.stem == m.stem)) { err = file + ": two modules named " + m.name; return false; }
        out.push_back(std::move(m));
        return true;
    };
    if (!add(exe_path.substr(slash == std::string::npos ? 0 : slash + 1), exe_path)) return false;
    for (const auto& f : dlls) {
        std::string p = find_ci(dir, f);
        if (p.empty()) { err = "the game folder has no " + f; return false; }
        if (!add(f, p)) return false;
    }
    std::vector<std::pair<uint64_t, uint64_t>> taken;
    auto clashes = [&](uint64_t lo, uint64_t hi) {
        for (auto& [a, b] : taken) if (lo < b && a < hi) return true;
        return false;
    };
    uint64_t top = 0;
    for (auto& m : out) {
        uint64_t size = ((uint64_t)m.pe->size_of_image() + 0xFFFF) & ~0xFFFFull;
        uint64_t at = m.pe->image_base();
        if (clashes(at, at + size)) {
            if (&m == &out[0] || !m.pe->has_relocs()) { err = m.file + " can't be moved and overlaps another module"; return false; }
            at = (top + 0xFFFFFF) & ~0xFFFFFFull;    // 16 MB aligned, after the last one placed
            while (clashes(at, at + size)) at += 0x1000000;
            if (!m.pe->rebase(at)) { err = m.file + ": " + m.pe->error(); return false; }
        }
        taken.push_back({at, at + size});
        top = std::max(top, at + size);
    }
    uint32_t n = 0;
    for (auto& m : out) { m.import_base = n; n += (uint32_t)m.pe->imports().size(); }
    return true;
}

static bool recompile_modules(const std::vector<GameModule64>& mods, Recomp64Options opt, Modules64Stats& stats, std::string& err,
                              bool eh);

bool recompile_game_modules64(const std::string& exe_path, const std::vector<std::string>& dlls, Recomp64Options opt,
                              Modules64Stats& stats, std::string& err) {
    std::vector<GameModule64> mods;
    if (!load_game_modules64(exe_path, dlls, mods, err)) return false;
    return recompile_modules(mods, opt, stats, err, true);
}

static bool recompile_modules(const std::vector<GameModule64>& mods, Recomp64Options opt, Modules64Stats& stats, std::string& err,
                              bool eh) {
    stats.modules = mods.size();
    auto progress = opt.progress;
    for (size_t k = 0; k < mods.size(); ++k) {
        const auto& m = mods[k];
        Recomp64Options o = opt;
        o.module = m.stem;
        o.import_base = m.import_base;
        o.eh = eh;       // games split over DLLs are newer: their C++ and IL2CPP code throws and catches (Windows exceptions)
        // hooks are given for the exe's addresses; a DLL's are its own
        if (k) { o.hooks.clear(); o.extra_decls.clear(); o.selective = false; o.only.clear(); }
        if (o.selective) {
            // the module's own start functions and exports (other modules call them) are always built
            const auto& pe = *m.pe;
            o.only.insert(pe.entry_va());
            for (const auto& e : pe.exports()) if (e.rva) o.only.insert(pe.image_base() + e.rva);
            // and its global constructors (the init array: called one after another at start-up)
            const auto& ps = pe.ps5();
            for (uint64_t k = 0; k < ps.init_array_n; ++k)
                if (const uint8_t* q = pe.ptr_va(ps.init_array_va + 8 * k)) {
                    uint64_t fn;
                    std::memcpy(&fn, q, 8);
                    if (fn && fn != ~0ull) o.only.insert(fn);
                }
        }
        if (progress)
            o.progress = [&, k](const char* phase, uint64_t done, uint64_t total) {
                // each module's share of the whole, by its size
                progress(phase, k * 1000 + (total ? done * 1000 / total : 0), mods.size() * 1000);
            };
        Recomp64Stats st;
        if (!recompile64(*m.pe, o, st, err)) { err = m.file + ": " + err; return false; }
        auto& t = stats.total;
        t.built += st.built;
        t.functions += st.functions; t.instructions += st.instructions; t.files += st.files;
        t.eh_frames += st.eh_frames; t.eh_continuations += st.eh_continuations;
        t.jump_tables += st.jump_tables; t.unresolved_jumps += st.unresolved_jumps; t.bad_decodes += st.bad_decodes;
        for (auto& [n, c] : st.unimplemented) t.unimplemented[n] += c;
        for (auto& [n, c] : st.via_runtime) t.via_runtime[n] += c;
    }
    FILE* f = std::fopen((opt.out_dir + "/k64_modules.c").c_str(), "wb");
    if (!f) { err = "can't write k64_modules.c"; return false; }
    std::fprintf(f, "/* generated by PocketKiln: the game's DLLs' function tables */\n#include \"k64_rt.h\"\n");
    for (size_t k = 1; k < mods.size(); ++k)
        std::fprintf(f, "extern const char k64_funcs_%s[];\nextern const uint64_t k64_nfuncs_%s;\n", mods[k].stem.c_str(), mods[k].stem.c_str());
    std::fprintf(f, "void k64_register_modules(void (*add)(const void* table, uint64_t count)) {\n");
    for (size_t k = 1; k < mods.size(); ++k)
        std::fprintf(f, "    add(k64_funcs_%s, k64_nfuncs_%s);\n", mods[k].stem.c_str(), mods[k].stem.c_str());
    std::fprintf(f, "}\n");
    std::fclose(f);
    stats.total.files++;
    return true;
}

bool load_ps5_modules(const std::string& game_dir, std::vector<GameModule64>& out, std::string& err) {
    out.clear();
    std::vector<std::string> files;   // relative paths
    std::function<void(const std::string&, int)> walk = [&](const std::string& rel, int depth) {
        DIR* d = opendir((game_dir + (rel.empty() ? "" : "/" + rel)).c_str());
        if (!d) return;
        std::vector<std::pair<std::string, bool>> ents;
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            ents.push_back({n, e->d_type == DT_DIR});
        }
        closedir(d);
        for (auto& [n, dir] : ents) {
            std::string r = rel.empty() ? n : rel + "/" + n;
            if (dir) { if (lower(n) != "sce_sys" && depth < 6) walk(r, depth + 1); continue; }
            std::string l = lower(n);
            bool mod = l.size() > 4 && (l.compare(l.size() - 4, 4, ".prx") == 0 || (l.size() > 5 && l.compare(l.size() - 5, 5, ".sprx") == 0));
            if (mod) files.push_back(r);
        }
    };
    walk("", 0);
    std::sort(files.begin(), files.end());
    std::string eboot = find_ci(game_dir, "eboot.bin");
    if (eboot.empty()) { err = "the game folder has no eboot.bin"; return false; }
    files.insert(files.begin(), "eboot.bin");
    uint64_t at = kPs5Base;
    for (size_t k = 0; k < files.size(); ++k) {
        GameModule64 m;
        m.file = files[k];
        m.name = lower(files[k].substr(files[k].find_last_of('/') == std::string::npos ? 0 : files[k].find_last_of('/') + 1));
        m.stem = k ? stem_of(files[k]) : "";
        m.path = k ? game_dir + "/" + files[k] : eboot;
        for (auto& o : out)
            if (!m.stem.empty() && o.stem == m.stem) { err = files[k] + ": two modules named " + m.stem; return false; }
        m.pe = std::make_shared<Pe64Image>();
        if (!m.pe->load_ps5(m.path, at)) { err = files[k] + ": " + m.pe->error(); return false; }
        at = (at + m.pe->size_of_image() + 0xFFFFFF) & ~0xFFFFFFull;
        out.push_back(std::move(m));
    }
    uint32_t n = 0;
    for (auto& m : out) { m.import_base = n; n += (uint32_t)m.pe->imports().size(); }
    return true;
}

bool recompile_ps5_modules(const std::string& game_dir, Recomp64Options opt, Modules64Stats& stats, std::string& err) {
    std::vector<GameModule64> mods;
    if (!load_ps5_modules(game_dir, mods, err)) return false;
    return recompile_modules(mods, opt, stats, err, false);
}

} // namespace kiln
