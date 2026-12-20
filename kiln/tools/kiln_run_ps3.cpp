// PocketKiln - desktop runner for a recompiled PS3 game, linked with the game's code (kiln-recomp-ppu's output).
//   kiln-run-ps3 <EBOOT.elf> <game folder (holding PS3_GAME)> [save folder]
// Environment: KILN_PS3_TRACE=1..4, KILN_PS3_SECONDS=n (stop after n seconds), KILN_PS3_FTRACE (each thread's last
// calls when it stops), KILN_PS3_SHOTS=dir[,every] (flipped frames as PNGs), KILN_SPU_INTERP (no recompiled SPU code)
// SPDX-License-Identifier: MIT
#include "../runtimeppc/ppu_host.h"
#include "../runtimeppc/spu_core.h"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>

using namespace ps3;
extern "C" const ps3::SpuSection spu_sections[];
extern "C" const unsigned spu_sections_n;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <EBOOT.elf> <game folder> [save folder]\n", argv[0]);
        return 2;
    }
    if (const char* t = getenv("KILN_PS3_TRACE")) g_trace = atoi(t);
    if (getenv("KILN_PS3_FTRACE")) ppu_trace_flag = 1;
    if (const char* s = getenv("KILN_PS3_SECONDS")) {
        int secs = atoi(s);
        std::thread([secs] {
            std::this_thread::sleep_for(std::chrono::seconds(secs));
            if (ppu_trace_flag) dump_threads("time's up");
            std::fprintf(stderr, "ps3: stopping after %d s\n", secs);
            std::fflush(stderr);
            _exit(0);
        }).detach();
    }
    g_ppu_table = ppu_table;
    g_ppu_table_n = ppu_table_n;
    g_spu_sections = spu_sections;
    g_spu_sections_n = spu_sections_n;
    std::string err = ps3_boot(argv[1], argv[2], argc > 3 ? argv[3] : std::string(argv[2]) + "/../ps3save");
    if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::fflush(stderr);
    return 0;
}
