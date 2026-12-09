// PocketKiln - game config (games/*.json) reader
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln {

struct GameConfig {
    std::string id, title, platform, exe, sha1;
    std::vector<uint32_t> extra_entries;
    // A game split over DLLs: the ones recompiled with the exe, in the order they're placed (file names in the
    // exe's folder). Empty for a single-exe game.
    std::vector<std::string> modules;
    std::map<uint32_t, std::string> hle;            // guest function -> runtime replacement name
    std::map<std::string, uint32_t> tasks;          // task-system parameters (see rt_fiber.cpp)
    struct CheatWrite { uint32_t addr; uint32_t size; uint32_t value; };
    struct Cheat { std::string name; std::vector<CheatWrite> writes; };
    std::map<std::string, Cheat> cheats;            // id -> memory values held every frame while enabled
    // Touch controls: the game's mode variable (16-bit) and the mode values that are gameplay. Other values
    // (title screens, menus, movies) get tap / swipe controls instead of the stick and camera.
    uint32_t mode_addr = 0;
    std::vector<uint32_t> play_modes;
    std::vector<uint32_t> highlight_cols;  // vertex colours (ARGB) of the menu highlights, for tapping menu items
    uint32_t pause_addr = 0;               // 32-bit value that is non-zero while the game's pause menu is open
    // Achievements: the game's table of achievement records (SetAchievement is handed a pointer into it)
    // and the number of achievements; their names live in the app.
    uint32_t ach_array = 0, ach_stride = 0, ach_count = 0;
};

bool load_game_config(const std::string& path, GameConfig& out, std::string& err);
bool parse_game_config(const std::string& text, GameConfig& out, std::string& err);

} // namespace kiln
