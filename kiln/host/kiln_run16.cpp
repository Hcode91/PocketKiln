// PocketKiln - kiln-run16: runs recompiled DOS / PC-98 programs on the desktop, for testing.
//   kiln-run16 <game_dir> <PROGRAM@PSP[:ARGS]>...   (the programs in order, as recompiled: drivers that stay resident
//   first; ARGS its command line, as the game's batch file gives it)
// Environment: KILN_SHOT_DIR (PNG screens), KILN_SHOT_EVERY (frames, 60), KILN_MAX_FRAMES (stop after), KILN_NOT_BUILT
// (where functions that aren't built yet are listed), KILN_INPUT ("frame:click:X:Y,frame:key:CODE,..." clicks and
// BIOS key codes, hex).
// SPDX-License-Identifier: MIT
#include "../runtime16/k16_host.h"
#include "../runtime16/k16_dosload.h"
#include "../runtime16/k16_sound.h"
#include "kiln/exepack.h"

#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"


static std::jmp_buf g_exit;
static int g_frame = 0, g_every = 60, g_max = 0;
static std::string g_shots;
struct In { int frame; std::string what; int a, b; };
static std::vector<In> g_input;

namespace pc98_host {
FILE* g_wav = nullptr;     // KILN_WAV: the sound, as a WAV file
uint32_t g_wav_frames = 0;
void wav_take() {
    if (!g_wav) return;
    int16_t buf[2048 * 2];
    int n;
    while ((n = k16snd::take(buf, 2048)) > 0) { fwrite(buf, 4, (size_t)n, g_wav); g_wav_frames += (uint32_t)n; }
}
void wav_header(uint32_t frames) {
    uint32_t rate = (uint32_t)k16snd::rate(), bytes = frames * 4;
    uint8_t h[44];
    auto w32 = [&](int o, uint32_t v) { memcpy(h + o, &v, 4); };
    auto w16 = [&](int o, uint16_t v) { memcpy(h + o, &v, 2); };
    memcpy(h, "RIFF", 4); w32(4, 36 + bytes); memcpy(h + 8, "WAVEfmt ", 8); w32(16, 16); w16(20, 1); w16(22, 2);
    w32(24, rate); w32(28, rate * 4); w16(32, 4); w16(34, 16); memcpy(h + 36, "data", 4); w32(40, bytes);
    fseek(g_wav, 0, SEEK_SET); fwrite(h, 1, 44, g_wav); fseek(g_wav, 0, SEEK_END);
}
void wav_close() { if (g_wav) { wav_take(); wav_header(g_wav_frames); fclose(g_wav); g_wav = nullptr; } }

void on_frame() {
    ++g_frame;
    wav_take();
    for (auto& e : g_input)
        if (e.frame == g_frame) {
            if (e.what == "click") { pc98::mouse_set(e.a, e.b, 1); }
            else if (e.what == "up") { pc98::mouse_set(e.a, e.b, 0); }
            else if (e.what == "move") { pc98::mouse_set(e.a, e.b, 0); }
            else if (e.what == "key") pc98::key_press(e.a, true);
        }
    if (!g_shots.empty() && g_frame % g_every == 0) {
        std::vector<uint32_t> px(640 * 400);
        pc98::render(px.data());
        char name[512];
        snprintf(name, sizeof name, "%s/frame_%05d.png", g_shots.c_str(), g_frame);
        stbi_write_png(name, 640, 400, 4, px.data(), 640 * 4);
    }
    if (g_max && g_frame >= g_max) { wav_close(); k16::log("done: %d frames", g_frame); std::fflush(stderr); std::_Exit(0); }
}
}

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: kiln-run16 <game_dir> <PROGRAM@PSP>...\n"); return 2; }
    k16::g.game_dir = argv[1];
    if (const char* s = getenv("KILN_SHOT_DIR")) g_shots = s;
    if (const char* s = getenv("KILN_SHOT_EVERY")) g_every = std::max(1, atoi(s));
    if (const char* s = getenv("KILN_MAX_FRAMES")) g_max = atoi(s);
    if (const char* f = getenv("KILN_PC98_FONT")) if (!pc98::load_font(f)) fprintf(stderr, "[kiln16] can't read the font %s\n", f);
    if (const char* s = getenv("KILN_INPUT")) {
        std::string all = s;
        size_t i = 0;
        while (i < all.size()) {
            size_t j = all.find(',', i);
            if (j == std::string::npos) j = all.size();
            std::string t = all.substr(i, j - i);
            In e{0, "", 0, 0};
            char what[16] = {0};
            if (sscanf(t.c_str(), "%d:%15[a-z]:%x:%d", &e.frame, what, &e.a, &e.b) >= 3) {
                e.what = what;
                if (e.what != "key") sscanf(t.c_str(), "%d:%15[a-z]:%d:%d", &e.frame, what, &e.a, &e.b);
                g_input.push_back(e);
            }
            i = j + 1;
        }
    }
    k16::g.mem.assign(0x110000 + 0x10000, 0);
    K16MEM = k16::g.mem.data();
    pc98::reset();
    k16::g.frame_hook = pc98_host::on_frame;
    if (const char* w = getenv("KILN_WAV")) if ((pc98_host::g_wav = fopen(w, "wb"))) pc98_host::wav_header(0);
    K16 cpu{};
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        size_t at = a.rfind('@');
        std::string name = a.substr(0, at);
        char* rest = nullptr;
        uint16_t psp = (uint16_t)strtoul(a.c_str() + at + 1, &rest, 16);
        std::string args = (rest && *rest == ':') ? std::string(rest + 1) : "";
        std::ifstream f(k16::g.game_dir + "/" + name, std::ios::binary);
        if (!f) k16::fatal("can't read %s", name.c_str());
        std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), {});
        if (kiln::exepack_packed(file)) {
            std::vector<uint8_t> un;
            std::string err;
            if (!kiln::exepack_unpack(file, un, err)) k16::fatal("%s: %s", name.c_str(), err.c_str());
            file.swap(un);
        }
        bool com = name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".com") == 0;
        K16Load l = k16_dos_load(K16MEM, file.data(), (uint32_t)file.size(), psp, com);
        if (l.err) k16::fatal("%s: %s", name.c_str(), l.err);
        if (!pc98::claim(psp, l.paras)) k16::log("%s: its memory at %04X isn't free", name.c_str(), psp);
        pc98::set_program(psp, name, args);
        pc98::note_image(psp, (uint32_t)file.size());
        k16::log("running %s %s (PSP %04X, entry %04X:%04X)", name.c_str(), args.c_str(), psp, l.cs, l.ip);
        memset(&cpu, 0, sizeof cpu);
        cpu.sr[K16_DS] = cpu.sr[K16_ES] = psp;
        cpu.sr[K16_SS] = l.ss;
        cpu.esp = l.sp;
        cpu.fl = K16_IF | 0x2;
        k16::g.psp = psp;
        k16::g.dta_seg = psp; k16::g.dta_off = 0x80;
        k16::g.exited = k16::g.tsr = false;
        if (setjmp(g_exit) == 0) k16::run(&cpu, l.cs, l.ip);
        k16::log("%s finished%s", name.c_str(), k16::g.tsr ? " (stays resident)" : "");
    }
    return 0;
}

// a program's end unwinds to main
extern "C" void k16_program_ended() { std::longjmp(g_exit, 1); }
