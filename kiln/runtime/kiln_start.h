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
    std::string cheats;      // comma-separated ids from the game config's "cheats" to hold on
    std::string cheat_table; // a Cheat Engine table (.CT) the player imported for this game (optional)
    int perf_overlay = 1;    // FPS / frame timing overlay
    int trace_imports = 0;
};

// Recompiled function table (symbols kiln_funcs / kiln_func_count of the game library)
// Mirrors every runtime log line into a file (flushed per line). nullptr/"" closes it.
extern "C" void kiln_log_set_file(const char* path);

extern "C" void kiln_set_function_table(const void* table, unsigned count);
// A game split over DLLs: each DLL's table, added after the exe's (k_modules.c's kiln_register_modules calls it)
extern "C" void kiln_add_function_table(const void* table, unsigned count);

// Runs the recompiled game on the calling thread. Returns the game's exit code.
int kiln_start(const KilnStartInfo& si);
