// PocketKiln runtime - platform layer (window/GL context, input, audio, frame pacing).
// Implemented once for Android and once for the desktop test harness.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace kplat {

struct Pad {
    uint16_t buttons = 0;   // XInput button bits
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool connected = true;
};

// Creates the GL ES 3 context + surface and makes it current on the calling thread.
bool gl_init(int want_w, int want_h);
void gl_swap();
// Multi-thread GL handoff (engines that create the device on one thread and render on another).
void gl_release();
bool gl_acquire();
bool gl_acquire_shared();
int surface_width();
int surface_height();

// Input
void poll();                  // pump OS events (called from PeekMessage)
Pad pad();
bool key_down(int vk);        // Windows virtual key
// Typed text, oldest first: a character (a UTF-16 unit), or TEXT_KEY | vk for a key tapped (pressed and released, for
// Backspace and Enter); 0 when there's none. From the phone's on-screen keyboard.
constexpr uint32_t TEXT_KEY = 0x80000000u;
uint32_t text_take();
// Mouse: motion since the last call (screen pixels; touch drags on the phone), wheel clicks (+ = up) and the
// buttons held (bit 0 left, 1 right, 2 middle)
// A touch can also put the cursor at a point of the screen (abs: ax, ay in screen pixels), for tapping menus.
struct Mouse { int dx = 0, dy = 0, wheel = 0; uint32_t buttons = 0; bool abs = false; float ax = 0, ay = 0; };
Mouse mouse_take();
// The display the game is shown on (pixels, landscape), or false if not known. May wait briefly for the window.
bool display_size(int* w, int* h);
bool quit_requested();
bool paused();                // the app is in the background (the game waits in poll)

// Audio: interleaved stereo int16
void audio_init(int rate);
void audio_write(const int16_t* samples, int frames);
int audio_queued_frames();

// False when the frame being built won't be looked at (desktop harness KILN_SKIP_DRAW=1, except screenshot frames)
bool draw_enabled();

// Frame hook (screenshots / test harness); called after each Present
void on_frame(int frame_index);
// The window to draw in, for a Vulkan surface (DXVK): the Android window (waits for it), or null on the desktop
void* native_window();
// The test harness asked for a screenshot (its "shot" command); true once per request. Always false on the phone.
bool take_shot_request();

} // namespace kplat
