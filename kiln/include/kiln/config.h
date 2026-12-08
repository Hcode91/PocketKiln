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
    std::map<uint32_t, std::string> hle;            // guest function -> runtime replacement name
    std::map<std::string, uint32_t> tasks;          // task-system parameters (see rt_fiber.cpp)
};

bool load_game_config(const std::string& path, GameConfig& out, std::string& err);
bool parse_game_config(const std::string& text, GameConfig& out, std::string& err);

} // namespace kiln
