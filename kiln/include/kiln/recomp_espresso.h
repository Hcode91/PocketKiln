// PocketKiln - the Espresso recompiler: a Wii U game's PowerPC code into C (one function per guest function).
// SPDX-License-Identifier: MIT
#pragma once
#include "kiln/rpl.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln {

struct RecompEspressoOptions {
    std::vector<uint32_t> extra_entries;
    uint32_t insns_per_file = 60000;
};
struct RecompEspressoStats {
    size_t functions = 0, instructions = 0, files = 0, jump_tables = 0, unknown_jumps = 0, code_words = 0;
    std::map<std::string, size_t> unimplemented;
};

// Writes esp_funcs_NNN.c and esp_table.c into out_dir. Imports become calls to wii_<module>__<name>(ESP*).
bool recomp_espresso(const Rpl& rpl, const RecompEspressoOptions& opt, const std::string& out_dir, RecompEspressoStats& st, std::string& err);

} // namespace kiln
