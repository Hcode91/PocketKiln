// PocketKiln - kiln-recomp16 <out_dir> <program@PSP>... [entries.txt]: recompiles DOS / PC-98 programs (real mode)
// loaded at those PSP segments (hex). entries.txt: more functions, "SSSS:OOOO" per line; a file of "LLLLL XX" lines
// (the runtime's KILN_SMC) holds bytes the programs patch in themselves, to build the patched code.
// SPDX-License-Identifier: MIT
#include "kiln/recomp16.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: kiln-recomp16 <out_dir> <program@PSP>... [entries.txt]\n");
        return 2;
    }
    kiln::Recomp16Input in;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        size_t at = a.rfind('@');
        if (at != std::string::npos) { in.programs.push_back({a.substr(0, at), (uint16_t)std::strtoul(a.c_str() + at + 1, nullptr, 16)}); continue; }
        std::ifstream f(a);
        std::string line;
        while (std::getline(f, line)) {
            unsigned s, o;
            if (line.find(':') != std::string::npos) {
                if (std::sscanf(line.c_str(), "%x:%x", &s, &o) == 2) in.entries.push_back({(uint16_t)s, (uint16_t)o});
            } else if (std::sscanf(line.c_str(), "%x %x", &s, &o) == 2) in.patches.push_back({s, (uint8_t)o});   // (a KILN_SMC file)
        }
    }
    std::string report, err;
    if (!kiln::recomp16(in, argv[1], report, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::fputs(report.c_str(), stdout);
    return 0;
}
