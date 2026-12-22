// kiln-gs-replay: plays a GS recording (KILN_PS2_RECORD) through the software or the GPU renderer.
//   kiln-gs-replay sw|gl recording [out dir] [frames]
// With an out dir, every 5th frame is saved as PPM.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"
#include "desktop_gl_ps2.h"
#include "gs_int.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "kiln-gs-replay sw|gl recording [out dir] [frames]\n"); return 2; }
    static std::string out = argc > 3 ? argv[3] : "";
    int limit = argc > 4 ? atoi(argv[4]) : 1 << 30;
    static const ps2::GsGl gl = {desktop_gl_init, nullptr, nullptr};
    if (std::string(argv[1]) == "gl") ps2::g_gs_host.gl = &gl;
    static int n = 0;
    ps2::g_gs_host.frame = [](const uint32_t* px, int w, int h) {
        if (n++ % (getenv("EVERY") ? atoi(getenv("EVERY")) : 5) || out.empty()) return;
        FILE* f = std::fopen((out + "/" + std::to_string(10000 + n - 1) + ".ppm").c_str(), "wb");
        if (!f) return;
        std::fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; ++i) std::fwrite(&px[i], 1, 3, f);
        std::fclose(f);
    };
    auto t0 = std::chrono::steady_clock::now();
    bool ok = ps2::gs_replay(argv[2], limit);
    ps2::gs_finish();
    if (std::string(argv[1]) == "gl") {   // the GPU side's counts, which are kept as "each second" over five: so times five
        char b[640];
        ps2::gpu_stats(b, sizeof b);
        std::printf("a fifth of the totals: %s\n", b);
    }
    std::printf("%s: %d frames in %.2f s\n", ok ? "done" : "couldn't read it", n, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    std::fflush(nullptr);
    std::_Exit(ok ? 0 : 1);
}
