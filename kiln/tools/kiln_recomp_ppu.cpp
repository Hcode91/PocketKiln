// PocketKiln - kiln-recomp-ppu <EBOOT.elf> <out_dir> [entries.txt]: recompiles a PS3 game's PPU code (and the SPU
// programs inside it) into C.
// entries.txt: more function entries (hex addresses, one a line), e.g. learned from runs.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ppu.h"
#include "kiln/recomp_spu.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-recomp-ppu <EBOOT.elf> <out_dir> [entries.txt]\n"); return 2; }
    kiln::Ps3Elf e;
    std::string err;
    if (!e.load(argv[1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    kiln::RecompPpuOptions opt;
    if (argc > 3) {
        std::ifstream f(argv[3]);
        std::string line;
        while (std::getline(f, line)) if (uint32_t a = (uint32_t)std::strtoul(line.c_str(), nullptr, 16)) opt.extra_entries.push_back(a);
    }
    kiln::RecompPpuStats st;
    if (!kiln::recomp_ppu(e, opt, argv[2], st, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    kiln::RecompSpuStats sst;
    // KILN_SPU_IMAGES: the game's spu_images ("ea:size:ls", comma-separated)
    const char* imgs = getenv("KILN_SPU_IMAGES");
    if (!kiln::recomp_spu(e, argv[2], sst, err, kiln::parse_spu_images(imgs ? imgs : ""))) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::printf("SPU: %zu programs, %zu SPURS jobs, %zu from KILN_SPU_IMAGES; %zu code sections, %zu instructions\n", sst.programs, sst.jobs,
                sst.extra, sst.sections, sst.instructions);
    std::printf("%zu jump tables; ", st.jump_tables);
    std::printf("%zu functions, %zu instructions, %zu files; %zu imports, entry %08X, toc %08X\n", st.functions, st.instructions, st.files,
                e.imports.size(), e.entry, e.toc);
    size_t un = 0; for (auto& [k, v] : st.unimplemented) un += v;
    std::printf("not done yet: %zu instructions in %zu kinds\n", un, st.unimplemented.size());
    for (auto& [k, v] : st.unimplemented) std::printf("  %-14s %zu\n", k.c_str(), v);
    size_t vr = 0; for (auto& [k, v] : st.via_runtime) vr += v;
    std::printf("AltiVec through the runtime: %zu instructions in %zu kinds\n", vr, st.via_runtime.size());
    if (getenv("KILN_LIST_VMX")) for (auto& [k, v] : st.via_runtime) std::printf("  %-8s %zu\n", k.c_str(), v);
    return 0;
}
