// PocketKiln - iPhone (ARMv6 Mach-O) static recompiler.
// SPDX-License-Identifier: MIT
//
// A C++ port of PocketPear's Compile to Native recompiler (native/recomp: macho.py, arm.py, recomp.py).
// It writes exactly the same C as the Python version: each guest function becomes
// `void F_<addr>(CPU *c)`, branches inside a function become gotos, calls become C calls, calls
// through registers go to dispatch(), and imports go through ppn_imp[] (see ios/cpu.h).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace kiln::ios {

struct RecompResult {
    uint64_t functions = 0, instructions = 0, files = 0;
    std::map<std::string, uint64_t> problems;   // what the recompiler couldn't translate, and how often
    uint64_t vita_var_refs = 0;                 // PS Vita: imported-variable references patched
};

// Recompiles the Mach-O executable at [exe] into C files in [out_dir] (game.h, game_NNN.c, tables.c).
// [progress] gets ("discovering"|"writing", done, total). Returns false with [err] set on failure.
bool recompile(const std::string& exe, const std::string& out_dir, RecompResult& res, std::string& err,
               const std::function<void(const char*, uint64_t, uint64_t)>& progress = nullptr);

// Recompiles a decrypted PS Vita executable (eboot.elf) into C files in [out_dir]: the same files as
// recompile(), plus vita.c (imported variables, exports and TLS for the Vita runtime).
bool recompile_vita(const std::string& elf, const std::string& out_dir, RecompResult& res, std::string& err,
                    const std::function<void(const char*, uint64_t, uint64_t)>& progress = nullptr);

} // namespace kiln::ios
