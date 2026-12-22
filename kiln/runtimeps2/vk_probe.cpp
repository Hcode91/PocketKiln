// What the phone's Vulkan driver can do, in the log once at the start: the Vulkan version of the GS renderer (being
// written) reads the pixel it is drawing over, as the OpenGL one does with framebuffer fetch, and which way it can do
// that depends on the driver.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <cstring>
#include <string>
#include <vector>
#include "ee_internal.h"

namespace ps2 {

void vk_probe() {
    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { log("Vulkan: no libvulkan here"); return; }
    auto getInst = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!getInst) { log("Vulkan: no vkGetInstanceProcAddr"); return; }
    auto createInstance = (PFN_vkCreateInstance)getInst(nullptr, "vkCreateInstance");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "PocketKiln";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (!createInstance || createInstance(&ici, nullptr, &inst) != VK_SUCCESS) { log("Vulkan: no instance"); return; }
    auto enumDev = (PFN_vkEnumeratePhysicalDevices)getInst(inst, "vkEnumeratePhysicalDevices");
    auto props = (PFN_vkGetPhysicalDeviceProperties)getInst(inst, "vkGetPhysicalDeviceProperties");
    auto enumExt = (PFN_vkEnumerateDeviceExtensionProperties)getInst(inst, "vkEnumerateDeviceExtensionProperties");
    auto destroy = (PFN_vkDestroyInstance)getInst(inst, "vkDestroyInstance");
    uint32_t n = 0;
    enumDev(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    if (n) enumDev(inst, &n, devs.data());
    if (!n) log("Vulkan: no device");
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceProperties p;
        props(devs[i], &p);
        uint32_t ne = 0;
        enumExt(devs[i], nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> ext(ne);
        if (ne) enumExt(devs[i], nullptr, &ne, ext.data());
        static const char* want[] = {"VK_EXT_rasterization_order_attachment_access", "VK_ARM_rasterization_order_attachment_access",
                                     "VK_EXT_attachment_feedback_loop_layout", "VK_KHR_dynamic_rendering", "VK_KHR_dynamic_rendering_local_read",
                                     "VK_EXT_fragment_shader_interlock", "VK_QCOM_tile_shading", "VK_EXT_shader_tile_image"};
        std::string have;
        for (const char* w : want) {
            bool yes = false;
            for (const auto& e : ext) if (!std::strcmp(e.extensionName, w)) yes = true;
            have += std::string(have.empty() ? "" : ", ") + (w + 3) + (yes ? " yes" : " no");
        }
        log("Vulkan: %s, Vulkan %u.%u.%u, driver %u.%u.%u (%08X), %u extensions; %s", p.deviceName, VK_VERSION_MAJOR(p.apiVersion),
            VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), VK_VERSION_MAJOR(p.driverVersion), VK_VERSION_MINOR(p.driverVersion),
            VK_VERSION_PATCH(p.driverVersion), p.driverVersion, ne, have.c_str());
    }
    destroy(inst, nullptr);
}

}  // namespace ps2
