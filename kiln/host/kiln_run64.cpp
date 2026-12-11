// PocketKiln - desktop test runner for a recompiled 64-bit game.
// Usage: kiln-run64 <game.exe> <game_dir> <save_dir>
// KILN_DLLS=UnityPlayer.dll,GameAssembly.dll: the game's DLLs it was recompiled with (k64_modules.c)
// KILN_ACHIEVEMENTS=ACH_A,ACH_B: the game's Steam achievement API names, in list order
// KILN_TOUCH_UI="prompt_sprite,...|controls_sprite|do=does;do=does": touch prompts; KILN_TOUCH_MODE=1 turns them on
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
void k64_add_function_table(const void* table, uint64_t count);
__attribute__((weak)) void k64_register_modules(void (*add)(const void* table, uint64_t count));
}

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: %s <game.exe> <game_dir> <save_dir>\n", argv[0]); return 2; }
    if (const char* l = std::getenv("KILN_LOG")) k64::log_set_file(l);
    k64_set_function_table(k64_funcs, k64_nfuncs);
    if (k64_register_modules) k64_register_modules(k64_add_function_table);
    if (const char* d = std::getenv("KILN_DLLS")) {
        std::vector<std::string> dlls;
        std::stringstream ss(d);
        for (std::string n; std::getline(ss, n, ',');) if (!n.empty()) dlls.push_back(n);
        k64::set_game_dlls(dlls);
    }
    if (const char* a = std::getenv("KILN_ACHIEVEMENTS")) {
        std::vector<std::string> names;
        std::stringstream ss(a);
        for (std::string n; std::getline(ss, n, ',');) if (!n.empty()) names.push_back(n);
        k64::set_achievement_names(names);
    }
    if (const char* u = std::getenv("KILN_TOUCH_UI")) {
        std::string s = u;
        auto split = [](const std::string& v, char sep) {
            std::vector<std::string> out;
            std::stringstream ss(v);
            for (std::string x; std::getline(ss, x, sep);) if (!x.empty()) out.push_back(x);
            return out;
        };
        auto parts = split(s, '|');
        std::vector<std::pair<std::string, std::string>> lines;
        if (parts.size() > 2)
            for (auto& l : split(parts[2], ';')) {
                size_t e = l.find('=');
                lines.push_back({l.substr(0, e), e == std::string::npos ? "" : l.substr(e + 1)});
            }
        k64::gm_touch_ui(parts.size() > 0 ? split(parts[0], ',') : std::vector<std::string>{}, parts.size() > 1 ? parts[1] : "", lines);
    }
    if (const char* m = std::getenv("KILN_TOUCH_MODE")) k64::gm_touch_mode(*m == '1');
    return k64::run_game(argv[1], argv[2], argv[3]);
}
