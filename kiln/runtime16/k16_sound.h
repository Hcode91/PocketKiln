// PocketKiln - PC-98 sound (the PC-9801-86 board: YM2608 and 86 PCM). See k16_sound.cpp.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace k16snd {
void reset();
// the board's ports (188h-18Eh, A460h-A46Eh): true if handled. now_us: the runtime's clock
bool io_in(uint32_t port, double now_us, uint32_t& v);
bool io_out(uint32_t port, uint32_t v, double now_us);
// brings sound and timers up to now; true while the board asks for an interrupt
bool update(double now_us);
// the host takes up to frames stereo 16-bit frames (at rate()); returns how many it got
int take(int16_t* out, int frames);
int rate();
}
