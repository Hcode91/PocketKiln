// PocketKiln - desktop test runner for a recompiled 64-bit game.
// Usage: kiln-run64 <game.exe> <game_dir> <save_dir>
// KILN_ACHIEVEMENTS=ACH_A,ACH_B: the game's Steam achievement API names, in list order
// SPDX-License-Identifier: MIT
#include "../runtime64/k64_host.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

// the desktop platform layer's test hook for the 32-bit runtime's menu taps; 64-bit games have none yet
extern "C" int kiln_menu_tap(float, float) { return 0; }

// the recompiled game, linked in
extern "C" {
extern const char k64_funcs[];
extern const uint64_t k64_nfuncs;
void k64_set_function_table(const void* table, uint64_t count);
}

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: %s <game.exe> <game_dir> <save_dir>\n", argv[0]); return 2; }
    if (const char* l = std::getenv("KILN_LOG")) k64::log_set_file(l);
    k64_set_function_table(k64_funcs, k64_nfuncs);
    if (const char* a = std::getenv("KILN_ACHIEVEMENTS")) {
        std::vector<std::string> names;
        std::stringstream ss(a);
        for (std::string n; std::getline(ss, n, ',');) if (!n.empty()) names.push_back(n);
        k64::set_achievement_names(names);
    }
    return k64::run_game(argv[1], argv[2], argv[3]);
}
