// PocketKiln - host command-line iPhone recompiler
// Usage: kiln-ios-recomp <game executable (Mach-O)> <out_dir>
// SPDX-License-Identifier: MIT
#include "kiln/ios_recomp.h"
#include <cstdio>

int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: %s <macho> <out_dir>\n", argv[0]); return 2; }
    kiln::ios::RecompResult r;
    std::string err;
    if (!kiln::ios::recompile(argv[1], argv[2], r, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    std::printf("%llu functions, %llu instructions, %llu files\n", (unsigned long long)r.functions,
                (unsigned long long)r.instructions, (unsigned long long)r.files);
    for (auto& [what, n] : r.problems) std::printf("  %s: %llu\n", what.c_str(), (unsigned long long)n);
    return 0;
}
