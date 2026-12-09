// PocketKiln - host command-line recompiler for 64-bit Windows games
// Usage: kiln-recomp64 <game.exe> <out_dir>
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"
#include "kiln/recomp64.h"

#include <chrono>
#include <cstdio>
#include <vector>
#include <algorithm>

int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: %s <game.exe> <out_dir>\n", argv[0]); return 2; }
    kiln::Pe64Image pe;
    if (!pe.load(argv[1])) { std::fprintf(stderr, "error: %s\n", pe.error().c_str()); return 1; }
    kiln::Recomp64Options opt;
    opt.out_dir = argv[2];
    kiln::Recomp64Stats st;
    std::string err;
    auto t0 = std::chrono::steady_clock::now();
    if (!kiln::recompile64(pe, opt, st, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%llu functions, %llu instructions, %llu files, %llu jump tables, %llu unresolved jumps, %llu bad decodes (%.1fs)\n",
                (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files,
                (unsigned long long)st.jump_tables, (unsigned long long)st.unresolved_jumps, (unsigned long long)st.bad_decodes, secs);
    auto top = [](const char* t, const std::map<std::string, uint64_t>& m) {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& [k, n] : m) v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        std::printf("%s (%zu):", t, v.size());
        for (auto& [n, k] : v) std::printf(" %s=%llu", k.c_str(), (unsigned long long)n);
        std::printf("\n");
    };
    top("unimplemented", st.unimplemented);
    top("via runtime", st.via_runtime);
    return 0;
}
