// PocketKiln - 64-bit games split over an exe and DLLs (Unity: UnityPlayer.dll, GameAssembly.dll, ...)
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/pe64.h"
#include "kiln/recomp64.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace kiln {

struct GameModule64 {
    std::string file;     // as named in the game, e.g. UnityPlayer.dll or Cats_Data/Plugins/x86_64/lib_burst_generated.dll
    std::string name;     // the file's own name, lowercase (what LoadLibrary and GetModuleHandle ask for)
    std::string stem;     // for symbols and file names: lowercase letters, digits and _, e.g. unityplayer
    std::string path;     // host path
    std::shared_ptr<Pe64Image> pe;   // loaded and moved to its place
    uint32_t import_base = 0;        // its first import's number in the runtime's import table
};

// Loads the exe and the DLLs [dlls] (paths relative to the exe's folder, matched without regard to case) and places
// them: the exe at its own base; each DLL at its own base if that's free, otherwise after the last module placed.
// Imports are numbered across the modules in this order. The recompiler and the runtime both call this, so they agree.
// The exe is out[0].
bool load_game_modules64(const std::string& exe_path, const std::vector<std::string>& dlls, std::vector<GameModule64>& out,
                         std::string& err);

// A PS5 game (a dump's folder): eboot.bin first, then the game's own modules (every .prx / .sprx outside sce_sys,
// in name order), each laid out after the last from kPs5Base, 16 MB aligned. Imports numbered in this order, as above.
constexpr uint64_t kPs5Base = 0x800000000ull;
bool load_ps5_modules(const std::string& game_dir, std::vector<GameModule64>& out, std::string& err);

struct Modules64Stats {
    Recomp64Stats total;
    size_t modules = 0;
};
// Recompiles every module: the exe as k64_*.c (as a game in one exe is), each DLL as k64_<stem>_*.c, and
// k64_modules.c, which lists the DLLs' function tables for the runtime.
bool recompile_game_modules64(const std::string& exe_path, const std::vector<std::string>& dlls, Recomp64Options opt,
                              Modules64Stats& st, std::string& err);
// The same for a PS5 game folder (load_ps5_modules): the eboot as k64_*.c, each module as k64_<stem>_*.c.
bool recompile_ps5_modules(const std::string& game_dir, Recomp64Options opt, Modules64Stats& st, std::string& err);

} // namespace kiln
