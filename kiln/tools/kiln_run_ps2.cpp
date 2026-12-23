// PocketKiln - kiln-run-ps2 <game.elf> <disc.iso | folder>: runs a recompiled PS2 game on the desktop (tests).
// Links the game library made from kiln-recomp-ee's output. KILN_PS2_TRACE=1/2/3 for logs; KILN_PS2_SHOTS=dir
// saves frames as PPM; KILN_PS2_QUIT=n stops after n frames.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"
#include "kiln/recomp_ee.h"
#include "desktop_gl_ps2.h"

#include <chrono>
#include <thread>
#include <array>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" const EeTableEntry ee_table[];
extern "C" const unsigned ee_table_n;
extern "C" const EeOverlay* const ee_overlays[];

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-run-ps2 <game.elf> <disc.iso | folder>\n"); return 2; }
    static const ps2::GsGl gl = {desktop_gl_init, nullptr, nullptr};
    if (getenv("KILN_PS2_GL")) ps2::g_gs_host.gl = &gl;   // the GPU renderer (frames read back)
    if (const char* t = getenv("KILN_PS2_TRACE")) ps2::g_trace = atoi(t);
    if (const char* m = getenv("KILN_PS2_SAVE")) ps2::g_save_dir = m;   // memory card 1 is <this>/mc0

    // KILN_PS2_WAV=file: the game's sound as it would be heard (48 kHz stereo, taken in real time)
    if (const char* wav = getenv("KILN_PS2_WAV")) {
        static FILE* wf = std::fopen(wav, "wb");
        if (wf) std::thread([] {
            auto header = [](uint32_t bytes) {
                uint32_t rate = 48000, byte_rate = rate * 4, riff = 36 + bytes, fmt_len = 16;
                uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
                std::fseek(wf, 0, SEEK_SET);
                std::fwrite("RIFF", 1, 4, wf); std::fwrite(&riff, 4, 1, wf); std::fwrite("WAVEfmt ", 1, 8, wf);
                std::fwrite(&fmt_len, 4, 1, wf); std::fwrite(&pcm, 2, 1, wf); std::fwrite(&ch, 2, 1, wf); std::fwrite(&rate, 4, 1, wf);
                std::fwrite(&byte_rate, 4, 1, wf); std::fwrite(&align, 2, 1, wf); std::fwrite(&bits, 2, 1, wf);
                std::fwrite("data", 1, 4, wf); std::fwrite(&bytes, 4, 1, wf);
                std::fseek(wf, 0, SEEK_END);
            };
            header(0);
            uint32_t bytes = 0;
            auto next = std::chrono::steady_clock::now();
            for (int n = 0;; ++n) {
                int16_t buf[480 * 2];
                ps2::audio_mix(buf, 480);
                std::fwrite(buf, 4, 480, wf);
                bytes += 480 * 4;
                if (n % 100 == 99) { header(bytes); std::fflush(wf); }
                next += std::chrono::milliseconds(10);
                std::this_thread::sleep_until(next);
            }
        }).detach();
    }

    // frames: KILN_PS2_SHOTS=dir saves every KILN_PS2_SHOT_EVERY-th (default 25) as PPM; KILN_PS2_QUIT=n stops
    static std::string shots = getenv("KILN_PS2_SHOTS") ? getenv("KILN_PS2_SHOTS") : "";
    static int every = getenv("KILN_PS2_SHOT_EVERY") ? atoi(getenv("KILN_PS2_SHOT_EVERY")) : 25;
    static int quit = getenv("KILN_PS2_QUIT") ? atoi(getenv("KILN_PS2_QUIT")) : 0;
    // KILN_PS2_PRESS="frame:hexbits[:frames],...": holds pad buttons (PS2 bits, pressed = 1) from a frame for a
    // number of frames (default 10)
    static std::vector<std::array<int, 3>> presses;
    if (const char* p = getenv("KILN_PS2_PRESS")) {
        for (const char* s = p; *s;) {
            int f = 0, d = 10; unsigned b = 0;
            int got = std::sscanf(s, "%d:%x:%d", &f, &b, &d);
            if (got >= 2) presses.push_back({f, (int)b, got == 3 ? d : 10});
            const char* c = std::strchr(s, ',');
            if (!c) break;
            s = c + 1;
        }
    }
    ps2::g_gs_host.frame = [](const uint32_t* px, int w, int h) {
        static int n = 0;
        ++n;
        // KILN_PS2_TRACE_AT="from:to:level" traces only those frames
        static int tf = 0, tt = 0, tl = 0;
        static bool tparsed = (getenv("KILN_PS2_TRACE_AT") && std::sscanf(getenv("KILN_PS2_TRACE_AT"), "%d:%d:%d", &tf, &tt, &tl) == 3, true);
        (void)tparsed;
        if (tl && n == tf) ps2::g_trace = tl;
        if (tl && n == tt) ps2::g_trace = 0;
        // KILN_PS2_RECORD="from:to:file[,...]" records the GS's input for kiln-gs-replay
        static const std::string recs = getenv("KILN_PS2_RECORD") ? getenv("KILN_PS2_RECORD") : "";
        for (size_t i = 0; i < recs.size();) {
            size_t e = std::min(recs.find(',', i), recs.size());
            int a = 0, b = 0;
            char path[400];
            if (std::sscanf(recs.substr(i, e - i).c_str(), "%d:%d:%399s", &a, &b, path) == 3) { if (n == a) ps2::gs_record(path); if (n == b) ps2::gs_record(nullptr); }
            i = e + 1;
        }
        uint16_t held = 0;
        for (auto& p : presses) if (n >= p[0] && n < p[0] + p[2]) held |= (uint16_t)p[1];
        ps2::g_pad_buttons = (uint16_t)~held;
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
    std::string err = ps2::boot(argv[1], argv[2], ee_table, ee_table_n, ee_overlays);
    if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    return 0;
}
