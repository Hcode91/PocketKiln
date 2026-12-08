// PocketKiln runtime - entry point used by the Android app and the desktop test runner.
// SPDX-License-Identifier: MIT
#pragma once
#include <string>

struct KilnStartInfo {
    std::string exe_path;   // host path to the original game .exe (its data sections are loaded from it)
    std::string game_dir;   // host folder with the game's files
    std::string save_dir;   // host folder for saves/config written by the game
    std::string args;       // extra command line
    std::string config_path; // games/<id>.json (optional)
    int trace_imports = 0;
};

// Recompiled function table (symbols kiln_funcs / kiln_func_count of the game library)
extern "C" void kiln_set_function_table(const void* table, unsigned count);

// Runs the recompiled game on the calling thread. Returns the game's exit code.
int kiln_start(const KilnStartInfo& si);
