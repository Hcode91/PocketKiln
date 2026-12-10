// PocketKiln - x86 (i386) to C static recompiler
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/analyse.h"
#include "kiln/pe.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace kiln {

struct RecompOptions {
    std::string out_dir;
    uint32_t funcs_per_file = 300;
    std::map<uint32_t, std::string> hle; // functions replaced by runtime implementations (kiln_hle_<name>)
    // A DLL of a game split over modules: its files are named <module>_k_*.c and its table kiln_funcs_<module>
    // (the exe keeps the plain names)
    std::string module;
    // Imports from the game's other modules: IAT slot -> the function it resolves to. Calls and jumps through
    // these slots are compiled as direct calls (the slots never change once the game is loaded).
    std::map<uint32_t, uint32_t> import_targets;
    std::function<void(const char*, uint64_t, uint64_t)> progress;
};

struct RecompStats {
    uint64_t functions = 0;
    uint64_t instructions = 0;
    uint64_t files = 0;
    uint64_t c_bytes = 0;
    std::map<std::string, uint64_t> unimplemented; // mnemonic -> count
    uint64_t flag_entry_funcs = 0; // functions that read caller flags at entry
    uint64_t flag_ret_funcs = 0;   // functions whose returned flags a caller reads
    uint64_t seh_funcs = 0;        // functions with an exception landing point
};

// Translates every function found by the analyser into C. Writes:
//   k_decls.h       prototypes for every recompiled function
//   k_funcs_NNN.c   function bodies
//   k_table.c       address -> function table used by the runtime dispatcher
// Test helper: C function `name` that runs the given instructions linearly. Flags come in from
// kiln_test_eflags_in and are written to kiln_test_eflags_out.
std::string recompile_snippet(const uint8_t* code, size_t len, uint32_t va, const std::string& name, int* ninsns);
// Recompiles one function exactly as the full build would (for the function-level difftest).
std::string recompile_function(const PeImage& pe, const Analyser& an, uint32_t va);

bool recompile(const PeImage& pe, const Analyser& an, const RecompOptions& opt, RecompStats& st, std::string& err);

} // namespace kiln
