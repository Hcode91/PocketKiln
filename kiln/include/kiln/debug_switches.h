// PocketKiln - testing switches.
// SPDX-License-Identifier: MIT
//
// The KILN_* environment switches (logging, memory dumps, tracing, scripted input...) are for testing on
// the desktop runner only. They exist only when KILN_DEBUG_SWITCHES is defined, which the build sets for
// desktop builds and never for Android, so release builds can't be steered by environment variables.
#pragma once
#include <cstdlib>

#ifdef KILN_DEBUG_SWITCHES
#define kiln_switch(name) ((const char*)std::getenv(name))
#else
#define kiln_switch(name) ((const char*)nullptr)
#endif
