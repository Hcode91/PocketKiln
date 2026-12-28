// PocketKiln - XNA games: the .NET runtime with the game's own C# code, on PocketKiln's screen, pad and sound.
// SPDX-License-Identifier: MIT
#pragma once
#include <string>
#include <vector>

namespace kxna {
struct Options {
    std::string runtime;    // Mono's library (libmonosgen-2.0.so; on the desktop libcoreclr.so)
    std::string libs;       // the folder with the .NET libraries and PocketKiln's XNA (kiln/xna)
    std::string native;     // the folder with .NET's own native libraries (libSystem.Native.so)
    std::string exe;        // the game's .exe
    std::string game_dir;   // where its Content folder is
    std::string save_dir;
    std::vector<std::string> achievements;   // each one's rule (kiln/xna/Achievements.cs)
    bool trial = false;     // the Xbox package's licence says it's the trial
};
int run(const Options& o);
/** The next newly unlocked achievement, or -1. */
int poll_achievement();
void log(const char* fmt, ...);
void log_set_file(const char* path);
}
