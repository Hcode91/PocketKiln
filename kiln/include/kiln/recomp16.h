// PocketKiln - the 16-bit (real mode, DOS / PC-98) recompiler
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace kiln {

struct Recomp16Program {
    std::string path;   // .EXE (MZ, unpacked) or .COM
    uint16_t psp;       // where it's loaded, as the runtime will
};

struct Recomp16Input {
    std::vector<Recomp16Program> programs;
    std::vector<std::pair<uint16_t, uint16_t>> entries;   // more functions (segment, offset), e.g. learned from runs
    // bytes the programs change in themselves when they install (linear address, value; the runtime's KILN_SMC):
    // applied where they fall in instructions, so a TSR's patched code (ports, masks...) is what gets built
    std::vector<std::pair<uint32_t, uint8_t>> patches;
};

// Writes k16_funcs_NNN.c and k16_table.c into out_dir. report says what was found.
bool recomp16(const Recomp16Input& in, const std::string& out_dir, std::string& report, std::string& err);

} // namespace kiln
