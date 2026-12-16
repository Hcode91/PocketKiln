// PocketKiln - what PocketKiln's DXVK build (libkilndxvk.so) adds for PocketKiln: the window system hooks.
// SPDX-License-Identifier: Zlib
#pragma once
#include <cstdint>
#include <vulkan/vulkan.h>

#define DXVK_KILN_EXPORT __attribute__((visibility("default")))

struct DxvkKilnWsi {
    void* user;
    // the surface's size in pixels
    void (*window_size)(void* user, uint32_t* w, uint32_t* h);
    // the Vulkan surface for the game's window (an Android surface, or a headless one)
    VkResult (*create_surface)(void* user, void* hwnd, PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkSurfaceKHR* out);
    // the instance extensions that surface needs
    const char* const* extensions;
    uint32_t extension_count;
};

extern "C" DXVK_KILN_EXPORT void dxvk_kiln_set_wsi(const DxvkKilnWsi* wsi);
