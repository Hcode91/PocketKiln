// PocketKiln - the Cell PPU recompiler: a PS3 game's PowerPC code into C (one function per guest function).
// SPDX-License-Identifier: MIT
#pragma once
#include "kiln/ps3elf.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace kiln {

struct RecompPpuOptions {
    std::vector<uint32_t> extra_entries;   // more functions (learned from runs: jump-table targets, callbacks)
    uint32_t funcs_per_file = 400;
};

struct RecompPpuStats {
    size_t jump_tables = 0;
    size_t functions = 0, instructions = 0, files = 0;
    std::map<std::string, size_t> unimplemented;   // mnemonic-ish -> count
    std::map<std::string, size_t> via_runtime;     // done by a runtime helper (AltiVec for now)
    size_t bad_decodes = 0;
};

// Writes ppu_funcs_NNN.c, ppu_table.c and ppu_imports.c into out_dir.
bool recomp_ppu(const Ps3Elf& elf, const RecompPpuOptions& opt, const std::string& out_dir, RecompPpuStats& st, std::string& err);

} // namespace kiln
