// PocketKiln - InstallShield 3 installer reader (self-extracting setup .exe files from the late 1990s and 2000:
// the game's files are in an archive starting 13 5D 65 8C, each squeezed with PKWARE's DCL "implode").
// Decompression is Mark Adler's blast (zlib licence, third_party/blast); see NOTICES.md.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace kiln {

struct Is3File {
    std::string group;   // the archive's folder ("Group1"): where it goes is decided by the installer's script
    std::string name;
    uint32_t size = 0;
};

// Lists the game's files (the setup .exe holds several archives: the largest one is the game's). False with err if
// it isn't an InstallShield 3 installer.
bool is3_list(const std::string& setup_exe, std::vector<Is3File>& files, std::string& err);

// Unpacks the game's files into out_dir: each group's files into the folder [groups] gives it ("" = out_dir itself;
// a group missing from it goes into a folder of its own name). A file already there by the same name (any case) is
// replaced and keeps its name, unless its path relative to out_dir matches one of [keep] (lower case, * and ?):
// e.g. a patch's cut-down videos don't replace the full ones from the game's own installer.
bool is3_extract(const std::string& setup_exe, const std::string& out_dir, const std::map<std::string, std::string>& groups,
                 const std::vector<std::string>& keep, std::string& err,
                 const std::function<bool(uint64_t done, uint64_t total, const std::string& file)>& progress);

} // namespace kiln
