// what a player for the Wii U's games needs from the graphics side (gx2_gl.cpp)
#pragma once
#include <atomic>
#include <cstdint>
void gx2_set_log(void (*)(const char*));
void gx2_render_thread();       // runs for good on the thread whose GL context is current
extern std::atomic<uint32_t> gx2_swaps;
// each finished frame, its picture bound for reading: number, width, height, draws so far, draws left out
extern void (*gx2_on_frame)(uint64_t, uint32_t, uint32_t, uint64_t, uint64_t);
