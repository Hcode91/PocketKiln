// PocketKiln - the 16-bit runtime's own declarations (not seen by recompiled code)
// SPDX-License-Identifier: MIT
#pragma once

#include "k16_rt.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// the segment the runtime's own interrupt vectors point at (nothing is there: a vector still pointing here is the
// runtime's own service)
#define K16_STUB_SEG 0xF000

namespace k16 {

struct Machine {
    std::string game_dir;              // the folder DOS's drive A: is
    std::string cwd;                   // the current folder, DOS style, under it ("" = root)
    std::vector<uint8_t> mem;
    uint16_t dta_seg = 0, dta_off = 0x80;
    uint16_t psp = 0;                  // the running program's PSP
    bool exited = false;               // the running program ended (int 20h / 21h 4Ch / 31h)
    bool tsr = false;
    int exit_code = 0;
    uint32_t tick_ms = 0;              // time since start
    std::function<void(const char*)> log_hook, fatal_hook;
    std::function<void()> frame_hook;   // each video frame (screenshots, scripted input)
};
extern Machine g;

void log(const char* f, ...);
[[noreturn]] void fatal(const char* f, ...);
void run(K16* c, uint16_t seg, uint16_t off);

} // namespace k16

extern "C" {
int k16_bios_int(K16* c, uint32_t n);   // DOS, BIOS, mouse: 0 if not handled
void k16_program_ended();               // the running program ended: unwinds to the host (it doesn't return)
void k16_irq_wait(K16* c);              // hlt: until an interrupt
}

// k16_pc98.cpp
namespace pc98 {
void reset();
void render(uint32_t* rgba);           // the 640x400 screen
void frame();                          // a 1/56 s video frame passes (vsync)
void mouse_set(int x, int y, int buttons);
void key_press(int code, bool down);
bool claim(uint16_t psp, uint32_t paras);
void set_program(uint16_t psp, const std::string& name, const std::string& args);
// the program just loaded at psp spans bytes after its PSP: kept, to find what it changes in itself (KILN_SMC)
void note_image(uint16_t psp, uint32_t bytes);
uint32_t now_ms();
// the font for the text screen and the kanji character generator: a folder with Shinonome's shnm8x16r.bdf and
// shnmk16.bdf (public domain; assets/pc98), or a table made by tools/pc98font. Without one, text is blank.
bool load_font(const std::string& path);
}
