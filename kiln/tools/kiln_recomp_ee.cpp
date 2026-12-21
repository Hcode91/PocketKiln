// PocketKiln - kiln-recomp-ee <game.elf> <out_dir> [entries.txt]: recompiles a PS2 game's EE code into C.
// entries.txt: more function entries (hex addresses, one a line), e.g. learned from runs.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ee.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-recomp-ee <game.elf> <out_dir> [entries.txt]\n"); return 2; }
    kiln::Ps2Elf e;
    std::string err;
    if (!e.load(argv[1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    kiln::RecompEeOptions opt;
    if (argc > 3) {
        std::ifstream f(argv[3]);
        std::string line;
        while (std::getline(f, line)) if (uint32_t a = (uint32_t)std::strtoul(line.c_str(), nullptr, 16)) opt.extra_entries.push_back(a);
    }
    kiln::RecompEeStats st;
    if (!kiln::recomp_ee(e, opt, argv[2], st, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::printf("%zu functions, %zu instructions, %zu files; entry %08X, code %08X-%08X\n", st.functions, st.instructions, st.files,
                e.entry, e.text_start, e.text_end);
    size_t un = 0; for (auto& [k, v] : st.unimplemented) un += v;
    std::printf("not done yet: %zu instructions in %zu kinds\n", un, st.unimplemented.size());
    for (auto& [k, v] : st.unimplemented) std::printf("  %-24s %zu\n", k.c_str(), v);
    for (auto& [k, v] : st.via_runtime) std::printf("through the runtime: %-12s %zu\n", k.c_str(), v);
    return 0;
}
