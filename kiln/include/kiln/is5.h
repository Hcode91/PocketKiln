// PocketKiln - InstallShield 5 cabinets (data1.cab with "ISc(" at its start: games of 1997-2000 on CD).
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace kiln {

// is this a cabinet is5_extract reads (whole, with its header inside it)?
bool is5_is(const std::string& cab);
// Unpacks what the installer would put in the game's folder into [out_dir], each file group where its component says
// (what goes to Windows' own folders is left out). "" when done, else what went wrong.
std::string is5_extract(const std::string& cab, const std::string& out_dir, const std::function<void(uint64_t, uint64_t)>& progress);

}  // namespace kiln
