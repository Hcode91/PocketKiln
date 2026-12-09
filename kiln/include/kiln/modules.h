// PocketKiln - games split over an exe and DLLs: loading them and deciding where each goes
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/pe.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace kiln {

struct GameModule {
    std::string file;     // as named in the game's folder, e.g. Core.dll
    std::string stem;     // for symbols and file names: lowercase letters, digits and _, e.g. core
    std::string path;     // host path
    std::shared_ptr<PeImage> pe;   // loaded and moved to its place
};

// Loads the exe and the DLLs [dlls] (file names in the exe's folder, matched without regard to case) and places
// them: the exe and any DLL without relocations at their own base; every other DLL, in the order given, one after
// another from 0x01000000, below the runtime's heap. The recompiler and the runtime both call this, so they agree.
// The exe is out[0].
bool load_game_modules(const std::string& exe_path, const std::vector<std::string>& dlls, std::vector<GameModule>& out,
                       std::string& err);

// Functions in [pe] that are replaced by the runtime wherever they appear (address -> runtime name, as the config's
// "hle"): Unreal Engine 2's appMemcpy, which jumps into unrolled copies by computed address.
std::map<uint32_t, std::string> known_replacements(const PeImage& pe);

// The name used for a module's symbols: lowercase, anything but letters and digits becomes _
std::string module_stem(const std::string& file);

} // namespace kiln
