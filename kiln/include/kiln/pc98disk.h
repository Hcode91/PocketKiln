// PocketKiln - PC-98 floppy disk images: their sectors in order, and the files on them (FAT12)
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

// A floppy image (.fdd Virtual98, .d88/.88d, .fdi Anex86, .hdm or another raw image) as plain sectors in order.
// False with err if the format isn't one of these.
bool pc98_disk_flatten(const std::vector<uint8_t>& image, std::vector<uint8_t>& raw, std::string& err);

struct DiskFile {
    std::string path;               // folders '/' separated, as on the disk (Shift-JIS names kept as bytes)
    std::vector<uint8_t> data;
};

// Every file on a FAT12/FAT16 disk (the raw sectors from pc98_disk_flatten), with its folders.
bool fat_read_files(const std::vector<uint8_t>& raw, std::vector<DiskFile>& files, std::string& err);

} // namespace kiln
