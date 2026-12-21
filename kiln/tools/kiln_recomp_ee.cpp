// PocketKiln - kiln-recomp-ee <game.elf> <out_dir> [entries.txt] [--pac BIN.PAC [--skip A,B]] [--hle ADDR=name,...]: recompiles a PS2 game's EE code
// into C. entries.txt: more function entries (hex addresses, one a line), e.g. learned from runs. --pac: the code
// overlays in a Yuke's BIN.PAC (SNR2, linked when the game loads them) too. Always writes ee_overlays.c (the list).
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ee.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-recomp-ee <game.elf> <out_dir> [entries.txt]\n"); return 2; }
    kiln::Ps2Elf e;
    std::string err;
    if (!e.load(argv[1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    kiln::RecompEeOptions opt;
    std::string pac, skip;   // --skip NAME,NAME: overlays left out (the online ones)
    std::string entries;
    for (int i = 3; i < argc; ++i) {
        if (std::string(argv[i]) == "--pac" && i + 1 < argc) pac = argv[++i];
        else if (std::string(argv[i]) == "--skip" && i + 1 < argc) skip = std::string(",") + argv[++i] + ",";
        else if (std::string(argv[i]) == "--hle" && i + 1 < argc) opt.hle = kiln::parse_ee_hle(argv[++i]);   // ADDR=name,...
        else entries = argv[i];
    }
    if (!entries.empty()) {
        std::ifstream f(entries);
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
    for (auto& [k, v] : st.via_runtime) std::printf("through the runtime: %-20s %zu\n", k.c_str(), v);
    std::string list = "#include \"ee_rt.h\"\n";
    std::vector<std::string> names;
    if (!pac.empty()) {
        std::ifstream f(pac, std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
        std::vector<std::pair<std::string, std::vector<uint8_t>>> ovs;
        if (!kiln::yukes_overlays(d, ovs, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        for (auto& [name, file] : ovs) {
            if (skip.find("," + name + ",") != std::string::npos) continue;
            kiln::RecompEeStats os;
            if (!kiln::recomp_ee_overlay(name, file, argv[2], os, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
            std::printf("overlay %-4s: %zu functions, %zu instructions, %zu files\n", name.c_str(), os.functions, os.instructions, os.files);
            for (auto& [k, v] : os.unimplemented) std::printf("  not done yet: %-24s %zu\n", k.c_str(), v);
            names.push_back(name);
        }
    }
    for (auto& n : names) list += "extern const EeOverlay ov_" + n + "_desc;\n";
    list += "const EeOverlay* const ee_overlays[] = {";
    for (auto& n : names) list += "&ov_" + n + "_desc,";
    list += "0};\n";
    std::ofstream(std::string(argv[2]) + "/ee_overlays.c", std::ios::binary) << list;
    return 0;
}
