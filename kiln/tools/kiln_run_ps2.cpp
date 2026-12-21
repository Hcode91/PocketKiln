// PocketKiln - kiln-run-ps2 <game.elf> <disc.iso | folder>: runs a recompiled PS2 game on the desktop (tests).
// Links the game library made from kiln-recomp-ee's output. KILN_PS2_TRACE=1/2/3 for logs; KILN_PS2_SHOTS=dir
// saves frames as PPM; KILN_PS2_QUIT=n stops after n frames.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"
#include "kiln/recomp_ee.h"

#include <cstdlib>
#include <sys/stat.h>

extern "C" const EeTableEntry ee_table[];
extern "C" const unsigned ee_table_n;

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-run-ps2 <game.elf> <disc.iso | folder>\n"); return 2; }
    if (const char* t = getenv("KILN_PS2_TRACE")) ps2::g_trace = atoi(t);
    kiln::Ps2Elf e;
    std::string err;
    if (!e.load(argv[1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    EE_RAM = (uint8_t*)calloc(1, 0x02000000);
    EE_SPR = (uint8_t*)calloc(1, 0x4000);
    ps2::IOP_RAM = (uint8_t*)calloc(1, 0x200000);
    for (int u = 0; u < 2; ++u) {
        ps2::VU_MEM[u] = (uint8_t*)calloc(1, 0x4000);
        ps2::VU_CODE[u] = (uint8_t*)calloc(1, 0x4000);
    }
    EE_VU0 = &ps2::g_vu[0];
    EE_VU0->vf[0].f[3] = 1.0f;
    for (auto& s : e.segs) std::memcpy(EE_RAM + (s.va & 0x1FFFFFF), s.data.data(), s.data.size());
    struct stat st;
    std::string disc = argv[2];
    ps2::g_disc = (stat(disc.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) ? ps2::open_dir(disc) : ps2::open_iso(disc);
    if (!ps2::g_disc) { std::fprintf(stderr, "can't open the disc %s\n", disc.c_str()); return 1; }
    ps2::register_table(ee_table, ee_table_n);
    // frames: KILN_PS2_SHOTS=dir saves every KILN_PS2_SHOT_EVERY-th (default 25) as PPM; KILN_PS2_QUIT=n stops
    static std::string shots = getenv("KILN_PS2_SHOTS") ? getenv("KILN_PS2_SHOTS") : "";
    static int every = getenv("KILN_PS2_SHOT_EVERY") ? atoi(getenv("KILN_PS2_SHOT_EVERY")) : 25;
    static int quit = getenv("KILN_PS2_QUIT") ? atoi(getenv("KILN_PS2_QUIT")) : 0;
    ps2::g_gs_host.frame = [](const uint32_t* px, int w, int h) {
        static int n = 0;
        ++n;
        if (!shots.empty() && every > 0 && n % every == 0) {
            char path[512];
            std::snprintf(path, sizeof path, "%s/f%05d.ppm", shots.c_str(), n);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", w, h);
                for (int i = 0; i < w * h; ++i) { uint8_t rgb[3] = {(uint8_t)px[i], (uint8_t)(px[i] >> 8), (uint8_t)(px[i] >> 16)}; std::fwrite(rgb, 1, 3, f); }
                std::fclose(f);
            }
        }
        if (quit && n >= quit) { std::fflush(stderr); std::_Exit(0); }
    };
    std::string name = argv[1];
    if (auto s = name.find_last_of('/'); s != std::string::npos) name = name.substr(s + 1);
    ps2::kernel_init(e.entry, 0, "cdrom0:\\" + name + ";1");
    ps2::sif_init();
    ps2::kernel_run();
    return 0;
}
