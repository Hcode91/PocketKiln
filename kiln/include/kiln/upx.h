// PocketKiln - unpacking DLLs and exes packed with UPX (FMOD Ex's fmodex.dll is shipped so in many games): the
// recompiler needs the real code, which a packed file only holds compressed.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

// Whether a PE file is packed with UPX (its first section is named UPX...).
bool upx_packed(const std::vector<uint8_t>& file);

// Unpacks a UPX-packed 32-bit Windows PE (win32/pe; NRV2B, NRV2D or NRV2E, the call/jump filters) into the file it
// was: sections, imports, relocations and exports rebuilt as `upx -d` does (resources are left as they are).
// Returns false and says why in err.
bool upx_unpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& err);

} // namespace kiln
