// PocketKiln - desktop test runner for a recompiled game.
// Usage: kiln-run <game.exe> <game_dir> <save_dir> [args]
// SPDX-License-Identifier: MIT
#include "../runtime/kiln_start.h"

#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <game.exe> <game_dir> <save_dir> [args]\n", argv[0]);
        return 2;
    }
    KilnStartInfo si;
    si.exe_path = argv[1];
    si.game_dir = argv[2];
    si.save_dir = argv[3];
    if (argc > 4) si.args = argv[4];
    if (getenv("KILN_CONFIG")) si.config_path = getenv("KILN_CONFIG");
    si.trace_imports = getenv("KILN_TRACE") ? atoi(getenv("KILN_TRACE")) : 0;
    return kiln_start(si);
}
