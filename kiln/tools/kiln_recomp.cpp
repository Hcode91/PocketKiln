// PocketKiln - host command-line recompiler
// Usage: kiln-recomp <game.exe> <out_dir>
// SPDX-License-Identifier: MIT
#include "kiln/analyse.h"
#include "kiln/pe.h"
#include "kiln/recomp.h"
#include "kiln/config.h"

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

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--snippets") return snippets(argv[2], argv[3]);
    if (argc < 3) { std::fprintf(stderr, "usage: %s <game.exe> <out_dir> [game.json]\n", argv[0]); return 2; }
    kiln::PeImage pe;
    if (!pe.load(argv[1])) { std::fprintf(stderr, "load failed: %s\n", pe.error().c_str()); return 1; }
    auto t0 = std::chrono::steady_clock::now();
    kiln::GameConfig gc;
    if (argc >= 4) {
        std::string err;
        if (!kiln::load_game_config(argv[3], gc, err)) { std::fprintf(stderr, "config: %s\n", err.c_str()); return 1; }
    }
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
    std::vector<std::pair<uint64_t, std::string>> un;
    for (auto& [k, v] : st.unimplemented) un.push_back({v, k});
    std::sort(un.rbegin(), un.rend());
    std::fprintf(stderr, "unimplemented / runtime-helper mnemonics:\n");
    for (auto& [v, k] : un) std::fprintf(stderr, "  %-24s %llu\n", k.c_str(), (unsigned long long)v);
    return 0;
}
