// PocketKiln - 64-bit iPhone games: binding a game's imports to the runtime's iOS libraries.
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"

namespace ios64 {

uint64_t resolve_system(const std::string& name) {
    if (uint64_t a = libsystem_lookup(name)) return a;
    if (uint64_t a = dispatch_lookup(name)) return a;
    if (uint64_t a = dyld_lookup(name)) return a;
    if (uint64_t a = cxx_lookup(name)) return a;
    return 0;
}

} // namespace ios64
