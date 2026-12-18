// PocketKiln - 64-bit iPhone games: the runtime's own interfaces (the iOS libraries a game imports).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace ios64 {

// libc++.1.dylib / libc++abi symbols by Apple's names, as the NDK's libc++ (cxx.cpp); 0 if none
uint64_t cxx_lookup(const std::string& name);

} // namespace ios64
