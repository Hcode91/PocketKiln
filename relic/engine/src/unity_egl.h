// PocketKiln – EGL and the game window for the Unity host.
#pragma once
#include "cpu.h"

namespace po {

struct UnityEgl {
    void *window = nullptr;   // ANativeWindow on a phone; none on a computer (an off-screen surface is used)
    int width = 1280, height = 720;
    std::atomic<uint32_t> frames{0};
    std::function<void()> before_swap;
    // For engines whose window Android's GLSurfaceView used to make: open the window (and the first time a context),
    // let go of it, and show a frame.
    std::function<bool()> attach;
    std::function<void()> detach, present;
};

void register_unity_egl(Runtime &rt, UnityEgl &st);

}  // namespace po
