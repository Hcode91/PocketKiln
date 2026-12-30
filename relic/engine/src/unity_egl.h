// PocketKiln – EGL and the game window for the Unity host.
#pragma once
#include "cpu.h"

namespace po {

struct UnityEgl {
    void *window = nullptr;   // ANativeWindow on a phone; none on a computer (an off-screen surface is used)
    int width = 1280, height = 720;
    std::atomic<uint32_t> frames{0};
    std::function<void()> before_swap;
};

void register_unity_egl(Runtime &rt, UnityEgl &st);

}  // namespace po
