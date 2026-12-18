// PocketKiln - starting DXVK (libkilndxvk.so) for a game, shared by the 64-bit runtime (Direct3D 11, k64_dxvk.cpp)
// and the 32-bit one (Direct3D 9, rt_dxvk9.cpp): the library, PocketKiln's window system for it, the custom Vulkan
// driver chosen on the game's page, and DXVK's warnings into the game log. Header-only: each runtime gets its own copy.
// SPDX-License-Identifier: MIT
#pragma once
#include "platform.h"

#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>
#include "dxvk_kiln.h"

#include <dlfcn.h>
#ifdef KILN_ADRENOTOOLS
#include <adrenotools/driver.h>
#endif
#include <cstdlib>
#include <cstring>
#include <string>

namespace kdx {

using LogFn = void (*)(const char* fmt, ...);

// ---------------------------------------------------------------- window system for DXVK
static void wsi_size(void*, uint32_t* w, uint32_t* h) {
    int a = 0, b = 0;
    if (!kplat::display_size(&a, &b)) { a = kplat::surface_width(); b = kplat::surface_height(); }
    *w = a > 0 ? (uint32_t)a : 0;
    *h = b > 0 ? (uint32_t)b : 0;
}
static VkResult wsi_surface(void* user, void*, PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkSurfaceKHR* out) {
#if defined(__ANDROID__)
    auto create = (PFN_vkCreateAndroidSurfaceKHR)gipa(inst, "vkCreateAndroidSurfaceKHR");
    void* win = kplat::native_window();
    if (!create || !win) {
        if (user) ((LogFn)user)("DXVK: no Android surface (%s)", create ? "no window" : "no vkCreateAndroidSurfaceKHR");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkAndroidSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0, (ANativeWindow*)win};
    return create(inst, &ci, nullptr, out);
#else
    (void)user;
    auto create = (PFN_vkCreateHeadlessSurfaceEXT)gipa(inst, "vkCreateHeadlessSurfaceEXT");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkHeadlessSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, nullptr, 0};
    return create(inst, &ci, nullptr, out);
#endif
}
#if defined(__ANDROID__)
static const char* const k_exts[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
#else
static const char* const k_exts[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
#endif

// DXVK's warnings and errors, into the game log (user: the runtime's log function)
static void log_line(void* user, const char* line) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
    static int n = 0;
    if (user && n++ < 200) ((LogFn)user)("DXVK says: %s", l.c_str());
}

// The custom Vulkan driver chosen on the game's page (KILN_VK_DRIVER_DIR / KILN_VK_DRIVER_NAME): on Android, loaded
// under the system's Vulkan loader with libadrenotools, so a Turnip build or Qualcomm's own driver works the way it
// does in emulators; on the desktop, the .so's vk_icdGetInstanceProcAddr. Null: the system's driver.
static PFN_vkGetInstanceProcAddr load_custom_driver(LogFn log) {
    const char* dir = std::getenv("KILN_VK_DRIVER_DIR");
    const char* name = std::getenv("KILN_VK_DRIVER_NAME");
    if (!dir || !*dir || !name || !*name) return nullptr;
    std::string d(dir);
    if (d.back() != '/') d += '/';
#ifdef KILN_ADRENOTOOLS
    const char* hooks = std::getenv("KILN_NATIVE_LIB_DIR");
    std::string h = hooks ? hooks : "";
    if (!h.empty() && h.back() != '/') h += '/';
    void* lib = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, h.c_str(), d.c_str(), name, nullptr, nullptr);
    if (!lib) {
        log("Vulkan driver %s: couldn't load it (libadrenotools: %s); using the phone's own driver", name, dlerror());
        return nullptr;
    }
    auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#else
    void* lib = dlopen((d + name).c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        log("Vulkan driver %s: couldn't load it (%s); using the system's driver", name, dlerror());
        return nullptr;
    }
    auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#endif
    if (!gipa) {
        log("Vulkan driver %s: no vkGetInstanceProcAddr in it; using the system's driver", name);
        return nullptr;
    }
    // what the driver says it is
    auto create = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    bool gpu = false;   // a driver made for another GPU (a Turnip build on a Mali phone) loads but finds none
    if (create && create(&ci, nullptr, &inst) == VK_SUCCESS) {
        auto enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
        auto props = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
        uint32_t count = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (enumerate && props && enumerate(inst, &count, &pd) >= 0 && count && pd) {
            VkPhysicalDeviceProperties p{};
            props(pd, &p);
            gpu = true;
            log("Vulkan driver %s: loaded: %s, Vulkan %u.%u.%u, driver version %#x", name, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
                VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion);
        } else {
            log("Vulkan driver %s: loaded, but it shows no GPU (is it made for this phone's GPU?): using the phone's own driver", name);
        }
        auto destroy = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
        if (destroy) destroy(inst, nullptr);
    } else {
        log("Vulkan driver %s: loaded, but couldn't make a Vulkan instance (is it made for this phone's GPU?): using the phone's own driver", name);
    }
    return gpu ? gipa : nullptr;
}

// Opens the library and sets it up when the game's renderer is DXVK (KILN_RENDERER=dxvk). Null: not chosen, or it
// didn't load (logged). *custom_driver: whether a custom Vulkan driver is in use.
static void* open(LogFn log, bool* custom_driver) {
    const char* r = std::getenv("KILN_RENDERER");
    if (!r || std::strcmp(r, "dxvk") != 0) return nullptr;
    const char* path = std::getenv("KILN_DXVK_LIB");
    void* lib = dlopen(path && *path ? path : "libkilndxvk.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { log("DXVK: couldn't load the library (%s): using OpenGL ES", dlerror()); return nullptr; }
    auto set_wsi = (void (*)(const DxvkKilnWsi*))dlsym(lib, "dxvk_kiln_set_wsi");
    if (!set_wsi) { log("DXVK: the library has no dxvk_kiln_set_wsi: using OpenGL ES"); return nullptr; }
    DxvkKilnWsi w{(void*)log, wsi_size, wsi_surface, k_exts, (uint32_t)(sizeof k_exts / sizeof k_exts[0]), load_custom_driver(log),
                  nullptr, log_line};
    set_wsi(&w);
    if (custom_driver) *custom_driver = w.vulkan_gipa != nullptr;
    return lib;
}

// The log line when the test device couldn't be made.
static void log_no_device(LogFn log, const char* api, int32_t hr, bool custom_driver) {
    log("DXVK: couldn't make a %s device (%#x): %s lacks what DXVK needs (see DXVK's lines above); using OpenGL ES.%s", api, (uint32_t)hr,
        custom_driver ? "the custom Vulkan driver" : "the phone's own Vulkan driver",
        custom_driver ? "" : " (A Turnip driver may work: see the game page's Vulkan driver setting.)");
}

} // namespace kdx
