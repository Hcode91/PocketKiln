// PocketKiln – C library, Linux and Android native functions for the Unity host (on top of the common shims).
#pragma once
#include "runtime.h"

namespace po {

// `properties`: Android system properties the game can read (ro.build.version.sdk, ro.product.model, ...).
void register_unity_shims(Runtime &rt, const std::map<std::string, std::string> &properties);

}  // namespace po
