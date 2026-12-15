// PocketKiln - host command-line iPhone recompiler
// Usage: kiln-ios-recomp [--vita] <game executable (Mach-O, or a Vita eboot.elf)> <out_dir>
// SPDX-License-Identifier: MIT
#include "kiln/ios_recomp.h"
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    bool vita = argc == 4 && std::string(argv[1]) == "--vita";
    if (argc != 3 && !vita) { std::fprintf(stderr, "usage: %s [--vita] <macho|eboot.elf> <out_dir>\n", argv[0]); return 2; }
    kiln::ios::RecompResult r;
    std::string err;
    bool ok = vita ? kiln::ios::recompile_vita(argv[2], argv[3], r, err) : kiln::ios::recompile(argv[1], argv[2], r, err);
    if (vita) std::printf("%llu imported-variable references patched\n", (unsigned long long)r.vita_var_refs);
    if (!ok) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    std::printf("%llu functions, %llu instructions, %llu files\n", (unsigned long long)r.functions,
                (unsigned long long)r.instructions, (unsigned long long)r.files);
    for (auto& [what, n] : r.problems) std::printf("  %s: %llu\n", what.c_str(), (unsigned long long)n);
    return 0;
}
