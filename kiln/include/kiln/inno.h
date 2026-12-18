// PocketKiln - Inno Setup installer reader (GOG offline installers): unpacks the files an installer puts in its
// application folder, so a game can be installed on the phone from the setup .exe (and its .bin parts).
// Supports Unicode installers from Inno Setup 5.5.0 up to 6.3.x, LZMA/LZMA2 or stored data, not encrypted, and older
// GOG installers whose game is a RAR archive in the .bin parts.
// The file formats follow innoextract by Daniel Scharrer (zlib licence); see NOTICES.md.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace kiln {

struct InnoInfo {
    std::string app_name;      // e.g. the game's title as the installer shows it
    std::string version;       // Inno Setup data version, e.g. "5.6.2"
    uint64_t app_bytes = 0;    // total size of the files that go into the application folder
    uint32_t app_files = 0;
};

// Reads the installer's headers. False (with err) if it isn't a supported Inno Setup installer.
bool inno_read_info(const std::string& setup_exe, InnoInfo& info, std::string& err);

// Unpacks every file the installer puts under {app} into out_dir (keeping the folder layout), checking each
// file's SHA-1. The .bin parts are looked for next to the .exe. progress(done, total, file) is called as data is
// written; returning false cancels. Returns false with err on failure or cancel.
bool inno_extract(const std::string& setup_exe, const std::string& out_dir, std::string& err,
                  const std::function<bool(uint64_t done, uint64_t total, const std::string& file)>& progress);

// Unpacks only the files under one folder of the game ("__redist/"), into out_dir.
bool inno_extract_folder(const std::string& setup_exe, const std::string& out_dir, const std::string& folder, std::string& err);

// Older GOG installers keep the game in a RAR archive in the .bin parts (unpacked by the installer's own script);
// inno_read_info and inno_extract include it. (gog_rar.cpp)
bool gog_rar_present(const std::string& setup_exe);
bool gog_rar_info(const std::string& setup_exe, uint64_t& bytes, uint32_t& files, std::string& err);
bool gog_rar_extract(const std::string& setup_exe, const std::string& out_dir, std::string& err, uint64_t done, uint64_t total,
                     const std::function<bool(uint64_t done, uint64_t total, const std::string& file)>& progress);

} // namespace kiln
