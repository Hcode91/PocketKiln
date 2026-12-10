// PocketKiln - host command-line recompiler
// Usage: kiln-recomp <game.exe> <out_dir>
// SPDX-License-Identifier: MIT
#include "kiln/analyse.h"
#include "kiln/pe.h"
#include "kiln/recomp.h"
#include "kiln/config.h"
#include "kiln/modules.h"

#include <map>

#include <chrono>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <string>

static int snippets(const char* in, const char* out) {
    FILE* f = std::fopen(in, "r");
    FILE* o = std::fopen(out, "w");
    if (!f || !o) return 1;
    std::fprintf(o, "#include \"kiln_rt.h\"\nextern uint32_t kiln_test_eflags_in, kiln_test_eflags_out;\n");
    char line[512];
    int count = 0;
    while (std::fgets(line, sizeof line, f)) {
        unsigned va;
        char hex[256], name[64];
        if (std::sscanf(line, "%63s %x %255s", name, &va, hex) != 3) continue;
        std::vector<uint8_t> b;
        for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) { unsigned v; std::sscanf(hex + i, "%2x", &v); b.push_back((uint8_t)v); }
        int n = 0;
        std::fputs(kiln::recompile_snippet(b.data(), b.size(), va, name, &n).c_str(), o);
        count++;
    }
    std::fclose(f);
    std::fclose(o);
    std::fprintf(stderr, "%d snippets\n", count);
    return 0;
}

// --funcs <game.exe> <list.txt> <out.c>: recompile the listed function addresses (one hex VA per line)
static int funcs(const char* exe, const char* list, const char* out) {
    kiln::PeImage pe;
    if (!pe.load(exe)) return 1;
    kiln::Analyser a(pe);
    a.run(kiln::AnalysisOptions{});
    FILE* f = std::fopen(list, "r");
    FILE* o = std::fopen(out, "w");
    if (!f || !o) return 1;
    std::fprintf(o, "#include \"kiln_rt.h\"\n");
    char line[64];
    int n = 0;
    while (std::fgets(line, sizeof line, f)) {
        unsigned va;
        if (std::sscanf(line, "%x", &va) != 1) continue;
        std::fprintf(o, "void f_%08X(KCpu*);\n", va);
        std::fputs(kiln::recompile_function(pe, a, va).c_str(), o);
        n++;
    }
    std::fclose(f);
    std::fclose(o);
    std::fprintf(stderr, "%d functions\n", n);
    return 0;
}

// A game split over an exe and DLLs (the config's "modules")
static int recompile_modules(const char* exe, const char* out, const kiln::GameConfig& gc, std::chrono::steady_clock::time_point t0) {
    kiln::ModulesRecompStats st;
    std::string err;
    if (!kiln::recompile_game_modules(exe, out, gc, nullptr, st, err)) { std::fprintf(stderr, "modules: %s\n", err.c_str()); return 1; }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "%zu modules: %llu functions, %llu instructions, %llu files, %.1f MB of C in %.1fs\n", st.modules,
                 (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files,
                 st.c_bytes / 1048576.0, secs);
    std::fprintf(stderr, "modules: %llu calls between modules bound directly\n", (unsigned long long)st.direct_imports);
    std::vector<std::pair<uint64_t, std::string>> un;
    for (auto& [k, v] : st.unimplemented) un.push_back({v, k});
    std::sort(un.rbegin(), un.rend());
    std::fprintf(stderr, "unimplemented / runtime-helper mnemonics:\n");
    for (auto& [v, k] : un) std::fprintf(stderr, "  %-24s %llu\n", k.c_str(), (unsigned long long)v);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--snippets") return snippets(argv[2], argv[3]);
    if (argc == 5 && std::string(argv[1]) == "--funcs") return funcs(argv[2], argv[3], argv[4]);
    if (argc < 3) { std::fprintf(stderr, "usage: %s <game.exe> <out_dir> [game.json]\n", argv[0]); return 2; }
    auto t0 = std::chrono::steady_clock::now();
    kiln::GameConfig gc;
    if (argc >= 4) {
        std::string err;
        if (!kiln::load_game_config(argv[3], gc, err)) { std::fprintf(stderr, "config: %s\n", err.c_str()); return 1; }
    }
    if (!gc.modules.empty()) return recompile_modules(argv[1], argv[2], gc, t0);
    kiln::PeImage pe;
    if (!pe.load(argv[1])) { std::fprintf(stderr, "load failed: %s\n", pe.error().c_str()); return 1; }
    kiln::Analyser a(pe);
    kiln::AnalysisOptions aopt;
    aopt.extra_entries = gc.extra_entries;
    for (auto& [va, n] : gc.hle) aopt.extra_entries.push_back(va);
    a.run(aopt);
    kiln::RecompOptions opt;
    opt.out_dir = argv[2];
    opt.hle = gc.hle;
    opt.progress = [](const char* p, uint64_t d, uint64_t t) { std::fprintf(stderr, "\r%s %llu/%llu  ", p, (unsigned long long)d, (unsigned long long)t); };
    kiln::RecompStats st;
    std::string err;
    if (!kiln::recompile(pe, a, opt, st, err)) { std::fprintf(stderr, "\nerror: %s\n", err.c_str()); return 1; }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "\n%llu functions, %llu instructions, %llu files, %.1f MB of C in %.1fs\n",
                 (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files,
                 st.c_bytes / 1048576.0, secs);
    std::fprintf(stderr, "flags across calls: %llu functions read caller flags, %llu return flags to callers\n",
                 (unsigned long long)st.flag_entry_funcs, (unsigned long long)st.flag_ret_funcs);
    std::vector<std::pair<uint64_t, std::string>> un;
    for (auto& [k, v] : st.unimplemented) un.push_back({v, k});
    std::sort(un.rbegin(), un.rend());
    std::fprintf(stderr, "unimplemented / runtime-helper mnemonics:\n");
    for (auto& [v, k] : un) std::fprintf(stderr, "  %-24s %llu\n", k.c_str(), (unsigned long long)v);
    return 0;
}
