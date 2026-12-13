// PocketKiln - takes DLLs a game needs out of a redistributable installer that came with the game (for example the
// Visual C++ 2005 runtime, msvcr80.dll and msvcp80.dll, from the vcredist_x86.exe in a GOG game's __redist folder).
// The installer is searched for Microsoft cabinets, including ones inside installers and .msi files inside it, and a
// file is taken only when its SHA-1 matches the one asked for, so only the exact files the game was made with are used.
// Cabinets are read with libmspack (LGPL-2.1, third_party/libmspack).
// SPDX-License-Identifier: MIT
#pragma once

#include <map>
#include <string>

namespace kiln {

// want: lower-case hex SHA-1 -> file name to write in out_dir. Returns the number of wanted files written (each
// written once); err says what went wrong when none could be read.
int redist_extract(const std::string& installer, const std::string& out_dir, const std::map<std::string, std::string>& want,
                   std::string& err);

} // namespace kiln
