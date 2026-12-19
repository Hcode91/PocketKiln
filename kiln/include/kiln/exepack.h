// PocketKiln - DOS programs packed with Microsoft EXEPACK
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

// Whether an MZ program is packed with EXEPACK ("RB" in the unpacker's header at CS:0).
bool exepack_packed(const std::vector<uint8_t>& exe);

// The program as it was: an MZ file with its relocations, entry point and stack. False with err if damaged.
bool exepack_unpack(const std::vector<uint8_t>& exe, std::vector<uint8_t>& out, std::string& err);

} // namespace kiln
