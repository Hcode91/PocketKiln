// PocketKiln 64-bit runtime - the DXVK renderer: Direct3D 11 and DXGI from DXVK (libkilndxvk.so, Vulkan) instead
// of PocketKiln's own OpenGL ES implementation (k64_d3d11.cpp), when the game's renderer is DXVK (KILN_RENDERER=dxvk).
//
// The game gets DXVK's own COM objects: its code reads their vtables directly (host memory is the game's memory) and
// calls the methods there. Those addresses aren't game functions, so the dispatcher sends them here (dxvk_owns), and
// each call is made from the Win64 registers and stack to the host's calling convention. Every Direct3D 11 / DXGI
// method takes integers and pointers only, except a few with a float by value (found by name: the library exports
// its symbols), which are passed by hand. Present also counts the frame for PocketKiln and takes test screenshots.
// SPDX-License-Identifier: MIT
#include "k64_host.h"
#include "platform.h"

#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>
#include "../dxvk/dxvk_kiln.h"

#include <dlfcn.h>
#ifdef KILN_ADRENOTOOLS
#include <adrenotools/driver.h>
#endif
#include <link.h>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace k64 {

void frame_shown();

static void* g_lib = nullptr;
static int g_state = -1;   // -1 not decided, 0 off, 1 on
static std::vector<std::pair<uintptr_t, uintptr_t>> g_ranges;   // the library's mapped segments

static int find_ranges(dl_phdr_info* info, size_t, void* data) {
    auto* want = (const char*)data;
    if (!info->dlpi_name || !std::strstr(info->dlpi_name, want)) return 0;
    for (int k = 0; k < info->dlpi_phnum; ++k) {
        const ElfW(Phdr)& p = info->dlpi_phdr[k];
        if (p.p_type == PT_LOAD && (p.p_flags & PF_X)) g_ranges.push_back({info->dlpi_addr + p.p_vaddr, info->dlpi_addr + p.p_vaddr + p.p_memsz});
    }
    return 0;
}

// ---------------------------------------------------------------- window system for DXVK
static void wsi_size(void*, uint32_t* w, uint32_t* h) {
    int a = 0, b = 0;
    if (!kplat::display_size(&a, &b)) { a = kplat::surface_width(); b = kplat::surface_height(); }
    *w = a > 0 ? (uint32_t)a : 0;
    *h = b > 0 ? (uint32_t)b : 0;
}
static VkResult wsi_surface(void*, void*, PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkSurfaceKHR* out) {
#if defined(__ANDROID__)
    auto create = (PFN_vkCreateAndroidSurfaceKHR)gipa(inst, "vkCreateAndroidSurfaceKHR");
    void* win = kplat::native_window();
    if (!create || !win) { log("DXVK: no Android surface (%s)", create ? "no window" : "no vkCreateAndroidSurfaceKHR"); return VK_ERROR_INITIALIZATION_FAILED; }
    VkAndroidSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, nullptr, 0, (ANativeWindow*)win};
    return create(inst, &ci, nullptr, out);
#else
    auto create = (PFN_vkCreateHeadlessSurfaceEXT)gipa(inst, "vkCreateHeadlessSurfaceEXT");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkHeadlessSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, nullptr, 0};
    return create(inst, &ci, nullptr, out);
#endif
}
#if defined(__ANDROID__)
static const char* const g_exts[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
#else
static const char* const g_exts[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
#endif

// DXVK's warnings and errors, into the game log
static void dxvk_log_line(void*, const char* line) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
    static int n = 0;
    if (n++ < 200) log("DXVK says: %s", l.c_str());
}

// The custom Vulkan driver chosen on the game's page (KILN_VK_DRIVER_DIR / KILN_VK_DRIVER_NAME): on Android, loaded
// under the system's Vulkan loader with libadrenotools, so a Turnip build or Qualcomm's own driver works the way it
// does in emulators; on the desktop, the .so's vk_icdGetInstanceProcAddr. Null: the system's driver.
static PFN_vkGetInstanceProcAddr load_custom_driver() {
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
    if (create && create(&ci, nullptr, &inst) == VK_SUCCESS) {
        auto enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
        auto props = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
        uint32_t count = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (enumerate && props && enumerate(inst, &count, &pd) >= 0 && count && pd) {
            VkPhysicalDeviceProperties p{};
            props(pd, &p);
            log("Vulkan driver %s: loaded: %s, Vulkan %u.%u.%u, driver version %#x", name, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
                VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion);
        } else {
            log("Vulkan driver %s: loaded, but it shows no GPU", name);
        }
        auto destroy = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
        if (destroy) destroy(inst, nullptr);
    } else {
        log("Vulkan driver %s: loaded, but couldn't make a Vulkan instance", name);
    }
    return gipa;
}

// Whether this game draws with DXVK: KILN_RENDERER=dxvk, and the library loads. Decided once.
bool dxvk_enabled() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* r = std::getenv("KILN_RENDERER");
        g_state = 0;
        if (!r || std::strcmp(r, "dxvk") != 0) return;
        const char* path = std::getenv("KILN_DXVK_LIB");
        g_lib = dlopen(path && *path ? path : "libkilndxvk.so", RTLD_NOW | RTLD_LOCAL);
        if (!g_lib) { log("DXVK: couldn't load the library (%s): using OpenGL", dlerror()); return; }
        auto set_wsi = (void (*)(const DxvkKilnWsi*))dlsym(g_lib, "dxvk_kiln_set_wsi");
        if (!set_wsi) { log("DXVK: the library has no dxvk_kiln_set_wsi: using OpenGL"); return; }
        DxvkKilnWsi w{nullptr, wsi_size, wsi_surface, g_exts, (uint32_t)(sizeof g_exts / sizeof g_exts[0]), load_custom_driver(),
                      nullptr, dxvk_log_line};
        set_wsi(&w);
        // a test device first: DXVK needs Vulkan features some drivers lack, and then the game uses OpenGL ES
        using CreateDev = int32_t (*)(void*, uint32_t, void*, uint32_t, const void*, uint32_t, uint32_t, void**, uint32_t*, void**);
        auto create = (CreateDev)dlsym(g_lib, "D3D11CreateDevice");
        void *dev = nullptr, *ctx = nullptr;
        uint32_t level = 0;
        int32_t hr = create ? create(nullptr, 1, nullptr, 0, nullptr, 0, 7, &dev, &level, &ctx) : -1;
        if (hr < 0 || !dev) {
            log("DXVK: couldn't make a Direct3D 11 device (%#x): %s lacks what DXVK needs (see DXVK's lines above); using OpenGL ES.%s", (uint32_t)hr,
                w.vulkan_gipa ? "the custom Vulkan driver" : "the phone's own Vulkan driver",
                w.vulkan_gipa ? "" : " (A Turnip driver may work: see the game page's Vulkan driver setting.)");
            return;
        }
        auto release = [](void* o) { if (o) ((uint32_t (*)(void*))(*(void***)o)[2])(o); };
        release(ctx);
        release(dev);
        log("DXVK: test device made (feature level %#x)", level);
        dl_iterate_phdr(find_ranges, (void*)"libkilndxvk");
        g_state = 1;
        log("DXVK renderer: Direct3D 11 and DXGI from DXVK (Vulkan), %s", w.vulkan_gipa ? "custom Vulkan driver" : "the phone's own Vulkan driver");
    });
    return g_state == 1;
}

bool dxvk_owns(uint64_t a) {
    if (g_state != 1) return false;
    for (auto& [lo, hi] : g_ranges) if (a >= lo && a < hi) return true;
    return false;
}

void* dxvk_symbol(const char* name) { return g_lib ? dlsym(g_lib, name) : nullptr; }

// ---------------------------------------------------------------- calls
enum Kind : uint8_t { K_PLAIN, K_CLEAR_DSV, K_SET_MIN_LOD, K_GET_MIN_LOD, K_PRESENT, K_PRESENT1 };
static Kind classify(uint64_t fn) {
    static std::mutex mu;
    static std::unordered_map<uint64_t, Kind> cache;
    std::lock_guard<std::mutex> lk(mu);
    auto it = cache.find(fn);
    if (it != cache.end()) return it->second;
    Kind k = K_PLAIN;
    Dl_info di{};
    if (dladdr((void*)(uintptr_t)fn, &di) && di.dli_sname && (uintptr_t)di.dli_saddr == fn) {
        const char* s = di.dli_sname;
        if (std::strstr(s, "ClearDepthStencilView")) k = K_CLEAR_DSV;
        else if (std::strstr(s, "SetResourceMinLOD")) k = K_SET_MIN_LOD;
        else if (std::strstr(s, "GetResourceMinLOD")) k = K_GET_MIN_LOD;
        else if (std::strstr(s, "SwapChain") && std::strstr(s, "Present1")) k = K_PRESENT1;
        else if (std::strstr(s, "SwapChain") && std::strstr(s, "7Present")) k = K_PRESENT;
    }
    cache.emplace(fn, k);
    return k;
}

static void screenshot(uint64_t swapchain);

using F12 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t);

// Calls DXVK function [fn] with the game's Win64 arguments; the return value goes to RAX (and XMM0 for a float).
// The caller pops the return address (as for any host function).
void dxvk_call(K64* c, uint64_t fn) {
    uint64_t a[12];
    for (int k = 0; k < 12; ++k) a[k] = arg(c, k);
    Kind kind = classify(fn);
    switch (kind) {
    case K_CLEAR_DSV: {   // (this, view, flags, FLOAT depth, UINT8 stencil)
        auto f = (void (*)(uint64_t, uint64_t, uint32_t, float, uint8_t))(uintptr_t)fn;
        f(a[0], a[1], (uint32_t)a[2], fargf(c, 3), (uint8_t)a[4]);
        return;
    }
    case K_SET_MIN_LOD: {   // (this, resource, FLOAT lod)
        auto f = (void (*)(uint64_t, uint64_t, float))(uintptr_t)fn;
        f(a[0], a[1], fargf(c, 2));
        return;
    }
    case K_GET_MIN_LOD: {   // FLOAT (this, resource)
        auto f = (float (*)(uint64_t, uint64_t))(uintptr_t)fn;
        float v = f(a[0], a[1]);
        std::memset(&c->x[0], 0, sizeof c->x[0]);
        c->x[0].f[0] = v;
        return;
    }
    case K_PRESENT:
    case K_PRESENT1:
        while (kplat::paused() && !kplat::quit_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        screenshot(a[0]);
        break;
    default: break;
    }
    static const bool trace = std::getenv("KILN_DXVK_TRACE") != nullptr;
    if (trace) {
        Dl_info di{};
        dladdr((void*)(uintptr_t)fn, &di);
        log("dxvk call %s+%#llx(%#llx, %#llx, %#llx, %#llx, %#llx) rbp %#llx rsp %#llx", di.dli_sname ? di.dli_sname : "?", (unsigned long long)((uintptr_t)fn - (uintptr_t)di.dli_fbase), (unsigned long long)a[0],
            (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4],
            (unsigned long long)c->r[5], (unsigned long long)c->r[4]);
    }
    uint64_t r = ((F12)(uintptr_t)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    ret(c, r);
    if (trace) log("dxvk   -> %#llx rbp %#llx rsp %#llx", (unsigned long long)r, (unsigned long long)c->r[5], (unsigned long long)c->r[4]);
    if (kind == K_PRESENT || kind == K_PRESENT1) {
        static int frame = 0;
        frame_shown();
        kplat::on_frame(frame++);
    }
}

// ---------------------------------------------------------------- test screenshots (desktop runner: "shot")
// The back buffer through DXVK's own API (vtable slots of IDXGISwapChain, ID3D11Texture2D, ID3D11Device and
// ID3D11DeviceContext), copied to a staging texture and written as <KILN_SHOT_DIR>/now.ppm.
template <typename R, typename... A> static R vcall(uint64_t obj, int slot, A... a) {
    auto fn = (R (*)(uint64_t, A...))(uintptr_t)(*(uint64_t*)(uintptr_t)(*(uint64_t*)(uintptr_t)obj + 8ull * slot));
    return fn(obj, a...);
}
static void screenshot(uint64_t sc) {
    if (!kplat::take_shot_request()) return;
    static const uint8_t IID_Tex2D[16] = {0xf2, 0xaa, 0x15, 0x6f, 0x08, 0xd2, 0x89, 0x4e, 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c};
    uint64_t tex = 0;
    if ((int32_t)vcall<uint64_t>(sc, 9, 0u, (uint64_t)(uintptr_t)IID_Tex2D, (uint64_t)(uintptr_t)&tex) < 0 || !tex) return;
    struct Desc { uint32_t w, h, mips, array, fmt, count, quality, usage, bind, cpu, misc; } d{};
    vcall<void>(tex, 10, (uint64_t)(uintptr_t)&d);
    uint64_t dev = 0, ctx = 0;
    vcall<void>(tex, 3, (uint64_t)(uintptr_t)&dev);
    if (dev) vcall<void>(dev, 40, (uint64_t)(uintptr_t)&ctx);
    Desc s = d;
    s.mips = 1; s.array = 1; s.count = 1; s.quality = 0; s.usage = 3; s.bind = 0; s.cpu = 0x20000; s.misc = 0;
    uint64_t staging = 0;
    if (dev && ctx && (int32_t)vcall<uint64_t>(dev, 5, (uint64_t)(uintptr_t)&s, (uint64_t)0, (uint64_t)(uintptr_t)&staging) >= 0 && staging) {
        vcall<void>(ctx, 47, staging, tex);
        struct Mapped { uint64_t data; uint32_t row, depth; } m{};
        if ((int32_t)vcall<uint64_t>(ctx, 14, staging, 0u, 1u, 0u, (uint64_t)(uintptr_t)&m) >= 0 && m.data) {
            const char* dir = std::getenv("KILN_SHOT_DIR");
            std::string path = std::string(dir ? dir : "shots") + "/now.ppm";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", d.w, d.h);
                bool bgra = d.fmt == 87 || d.fmt == 91;   // DXGI B8G8R8A8 (unorm / srgb)
                std::vector<uint8_t> row(d.w * 3);
                for (uint32_t y = 0; y < d.h; ++y) {
                    const uint8_t* p = (const uint8_t*)(uintptr_t)(m.data + (uint64_t)y * m.row);
                    for (uint32_t x = 0; x < d.w; ++x) {
                        row[3 * x] = p[4 * x + (bgra ? 2 : 0)]; row[3 * x + 1] = p[4 * x + 1]; row[3 * x + 2] = p[4 * x + (bgra ? 0 : 2)];
                    }
                    std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
                log("DXVK: screenshot %ux%u (format %u) written to %s", d.w, d.h, d.fmt, path.c_str());
            }
            vcall<void>(ctx, 15, staging, 0u);
        }
        vcall<uint32_t>(staging, 2);
    }
    if (ctx) vcall<uint32_t>(ctx, 2);
    if (dev) vcall<uint32_t>(dev, 2);
    vcall<uint32_t>(tex, 2);
}

} // namespace k64
