// PocketKiln - LZH (LHA) archives (PC-98 games' installers)
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

struct LzhEntry {
    std::string name;     // with its folder, '/' separated
    std::string dir;
    std::string method;   // "-lh5-"...
    uint32_t size = 0, packed = 0;
    size_t offset = 0;    // the packed data, in the archive
    uint16_t crc = 0;
    bool check_crc = false;
};

// The archive's entries (header levels 0, 1, 2). False with err if it's damaged.
bool lzh_read(const std::vector<uint8_t>& archive, std::vector<LzhEntry>& entries, std::string& err);

// One entry's contents (-lh0-, -lh5-, -lh6-, -lh7-), its CRC checked.
bool lzh_extract(const std::vector<uint8_t>& archive, const LzhEntry& e, std::vector<uint8_t>& out, std::string& err);

} // namespace kiln
