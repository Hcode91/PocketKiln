// kiln-run-xna - runs an XNA game on the desktop (testing): kiln-run-xna <game.exe> <game dir> <save dir> <.NET pack's
// folder> <PocketKiln's XNA libraries and .NET's, in one folder> [trial]
// SPDX-License-Identifier: MIT
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include "xna_host.h"

extern "C" int kiln_menu_tap(float, float) { return 0; }

int main(int argc, char** argv) {
    if (argc < 6) { std::fprintf(stderr, "kiln-run-xna <game.exe> <game dir> <save dir> <runtime's native folder> <libraries folder> [trial]\n"); return 2; }
    kxna::Options o;
    o.exe = argv[1]; o.game_dir = argv[2]; o.save_dir = argv[3]; o.native = argv[4]; o.libs = argv[5];
    o.runtime = o.native + "/libcoreclr.so";
    o.trial = argc > 6;
    // KILN_ACHIEVEMENTS: a file with an achievement's rule on each line
    if (const char* p = std::getenv("KILN_ACHIEVEMENTS")) { std::ifstream f(p); for (std::string l; std::getline(f, l);) o.achievements.push_back(l); }
    return kxna::run(o);
}
