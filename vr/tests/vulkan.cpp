// Plays the part of a Vulkan game against the stand-in headset, on a computer with a software Vulkan (Mesa's lavapipe):
//   g++ -std=c++17 -I../runtime vulkan.cpp ../runtime/*.cpp -lEGL -lGLESv2 -lvulkan -ldl -o vulkan && ./vulkan
// With Vulkan's validation layer installed it also fails on anything that layer complains about.
#include "controls.h"
#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
void kilnTestWindow(void *); void kilnTestStyle(bool vulkan, bool hands); uint64_t kilnTestFrames();
void kilnTestPicture(int, int) {}
static int bad = 0, complaints = 0;
static void check(bool ok, const char *w) { printf("%s %s\n", ok ? "ok  " : "FAIL", w); bad += !ok; }
static void need(VkResult r, const char *w) { if (r) { printf("FAIL %s: %d\n", w, r); exit(1); } }
static VkBool32 VKAPI_PTR complaint(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *d, void *) { if (++complaints < 12) printf("     Vulkan: %s\n", d->pMessage); return VK_FALSE; }

static VkPhysicalDevice gpu; static VkDevice dev; static VkQueue queue; static VkCommandPool pool;
static uint32_t kind(uint32_t bits, VkMemoryPropertyFlags w) { VkPhysicalDeviceMemoryProperties m; vkGetPhysicalDeviceMemoryProperties(gpu, &m); for (uint32_t k = 0; k < m.memoryTypeCount; ++k) if (bits >> k & 1 && (m.memoryTypes[k].propertyFlags & w) == w) return k; return 0; }
template <class F> static void now(F f) {
    VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1}; VkCommandBuffer c; vkAllocateCommandBuffers(dev, &a, &c);
    VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(c, &b); f(c); vkEndCommandBuffer(c);
    VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO}; s.commandBufferCount = 1; s.pCommandBuffers = &c; vkQueueSubmit(queue, 1, &s, VK_NULL_HANDLE); vkQueueWaitIdle(queue); vkFreeCommandBuffers(dev, pool, 1, &c);
}
static void to(VkCommandBuffer c, VkImage i, VkImageLayout a, VkImageLayout b) { VkImageMemoryBarrier m{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; m.oldLayout = a; m.newLayout = b; m.srcAccessMask = m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; m.image = i; m.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}; vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &m); }

static std::vector<unsigned char> screen; static int pw, ph; static bool bgr;
void kilnTestVulkan(VkPhysicalDevice, VkDevice, VkQueue, uint32_t, VkImage im, VkFormat f, int w, int h) {   // the picture, just before the screen gets it
    pw = w; ph = h; bgr = f == VK_FORMAT_B8G8R8A8_UNORM; screen.resize(w * h * 4);
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; b.size = screen.size(); b.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; VkBuffer x; vkCreateBuffer(dev, &b, nullptr, &x); VkMemoryRequirements q; vkGetBufferMemoryRequirements(dev, x, &q);
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = q.size; a.memoryTypeIndex = kind(q.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT); VkDeviceMemory m; vkAllocateMemory(dev, &a, nullptr, &m); vkBindBufferMemory(dev, x, m, 0);
    now([&](VkCommandBuffer c) { to(c, im, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); VkBufferImageCopy r{}; r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = {(uint32_t)w, (uint32_t)h, 1}; vkCmdCopyImageToBuffer(c, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x, 1, &r); to(c, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR); });
    void *p; vkMapMemory(dev, m, 0, b.size, 0, &p); memcpy(screen.data(), p, screen.size()); vkUnmapMemory(dev, m); vkDestroyBuffer(dev, x, nullptr); vkFreeMemory(dev, m, nullptr);
}
/** A colour on the screen, from its top left. */
static bool is(float x, float y, int r, int g, int b, int off = 4) { unsigned char *p = &screen[(int(y * (ph - 1)) * pw + int(x * (pw - 1))) * 4]; int c[3]{p[bgr ? 2 : 0], p[1], p[bgr ? 0 : 2]}; bool ok = abs(c[0] - r) <= off && abs(c[1] - g) <= off && abs(c[2] - b) <= off; if (!ok) printf("     at %.2f %.2f: %d %d %d, not %d %d %d\n", x, y, c[0], c[1], c[2], r, g, b); return ok; }

static XrPosef I{{0, 0, 0, 1}, {0, 0, 0}};
#define FN(n) PFN_xr##n n = nullptr; xrGetInstanceProcAddr(inst, "xr" #n, (PFN_xrVoidFunction *)&n); if (!n) { check(false, "function xr" #n); return 1; }

static int play(bool newer) {
    printf("-- %s\n", newer ? "XR_KHR_vulkan_enable2, as Unity's OpenXR plugin and Unreal do" : "XR_KHR_vulkan_enable, as Meta's plugin does");
    XrInstance inst = XR_NULL_HANDLE; const char *ext[]{newer ? "XR_KHR_vulkan_enable2" : "XR_KHR_vulkan_enable", "XR_FB_foveation", "XR_FB_foveation_configuration", "XR_FB_swapchain_update_state"};
    XrInstanceCreateInfo ii{XR_TYPE_INSTANCE_CREATE_INFO}; strcpy(ii.applicationInfo.applicationName, "test"); ii.applicationInfo.apiVersion = XR_CURRENT_API_VERSION; ii.enabledExtensionCount = 4; ii.enabledExtensionNames = ext;
    kilnTestStyle(false, false); check(xrCreateInstance(&ii, &inst) == XR_ERROR_EXTENSION_NOT_PRESENT, "no Vulkan for a game that isn't known to need it");
    kilnTestStyle(true, true); check(xrCreateInstance(&ii, &inst) == XR_SUCCESS, "a Vulkan game finds a headset");
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO}; gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY; XrSystemId id; xrGetSystem(inst, &gi, &id);
    FN(GetVulkanGraphicsRequirementsKHR); XrGraphicsRequirementsVulkanKHR rq{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR}; check(GetVulkanGraphicsRequirementsKHR(inst, id, &rq) == XR_SUCCESS, "it says which Vulkan");
    // the game's own Vulkan
    VkInstance vi; VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_1; std::vector<const char *> ie, de; const char *layer = "VK_LAYER_KHRONOS_validation"; bool valid = false;
    uint32_t n = 0; vkEnumerateInstanceLayerProperties(&n, nullptr); std::vector<VkLayerProperties> lp(n); vkEnumerateInstanceLayerProperties(&n, lp.data()); for (auto &l : lp) valid |= !strcmp(l.layerName, layer);
    if (valid) ie.push_back("VK_EXT_debug_utils"); else puts("     (no validation layer here)");
    auto words = [&](std::string s, std::vector<const char *> &v) { for (char *w = strtok(strdup(s.c_str()), " "); w; w = strtok(nullptr, " ")) v.push_back(w); };
    if (!newer) { char b[500]; FN(GetVulkanInstanceExtensionsKHR); GetVulkanInstanceExtensionsKHR(inst, id, sizeof b, &n, b); words(b, ie); FN(GetVulkanDeviceExtensionsKHR); GetVulkanDeviceExtensionsKHR(inst, id, sizeof b, &n, b); words(b, de); }
    VkDebugUtilsMessengerCreateInfoEXT dm{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT}; dm.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT; dm.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT; dm.pfnUserCallback = complaint;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, valid ? &dm : nullptr}; ic.pApplicationInfo = &ai; ic.enabledExtensionCount = ie.size(); ic.ppEnabledExtensionNames = ie.data(); ic.enabledLayerCount = valid; ic.ppEnabledLayerNames = &layer;
    VkResult vr = VK_SUCCESS;
    if (newer) { FN(CreateVulkanInstanceKHR); XrVulkanInstanceCreateInfoKHR x{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR}; x.systemId = id; x.pfnGetInstanceProcAddr = vkGetInstanceProcAddr; x.vulkanCreateInfo = &ic; CreateVulkanInstanceKHR(inst, &x, &vi, &vr); need(vr, "instance"); }
    else need(vkCreateInstance(&ic, nullptr, &vi), "instance");
    VkDebugUtilsMessengerEXT msg = VK_NULL_HANDLE; if (valid) ((PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vi, "vkCreateDebugUtilsMessengerEXT"))(vi, &dm, nullptr, &msg);
    if (newer) { FN(GetVulkanGraphicsDevice2KHR); XrVulkanGraphicsDeviceGetInfoKHR x{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR}; x.systemId = id; x.vulkanInstance = vi; check(GetVulkanGraphicsDevice2KHR(inst, &x, &gpu) == XR_SUCCESS && gpu, "the GPU to use"); }
    else { FN(GetVulkanGraphicsDeviceKHR); check(GetVulkanGraphicsDeviceKHR(inst, id, vi, &gpu) == XR_SUCCESS && gpu, "the GPU to use"); }
    float one = 1; VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qc.queueCount = 1; qc.pQueuePriorities = &one; VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qc; dc.enabledExtensionCount = de.size(); dc.ppEnabledExtensionNames = de.data();
    if (newer) { FN(CreateVulkanDeviceKHR); XrVulkanDeviceCreateInfoKHR x{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR}; x.systemId = id; x.pfnGetInstanceProcAddr = vkGetInstanceProcAddr; x.vulkanPhysicalDevice = gpu; x.vulkanCreateInfo = &dc; CreateVulkanDeviceKHR(inst, &x, &dev, &vr); need(vr, "device"); }
    else need(vkCreateDevice(gpu, &dc, nullptr, &dev), "device");
    vkGetDeviceQueue(dev, 0, 0, &queue); VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; vkCreateCommandPool(dev, &pc, nullptr, &pool);

    XrGraphicsBindingVulkanKHR gb{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR}; gb.instance = vi; gb.physicalDevice = gpu; gb.device = dev; XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO, &gb}; si.systemId = id; XrSession s;
    check(xrCreateSession(inst, &si, &s) == XR_SUCCESS, "session"); XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO}; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; check(xrBeginSession(s, &bi) == XR_SUCCESS, "begun");
    XrReferenceSpaceCreateInfo ri{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; ri.poseInReferenceSpace = I; XrSpace view, stage, metas; ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; xrCreateReferenceSpace(s, &ri, &view); ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; xrCreateReferenceSpace(s, &ri, &stage);
    ri.referenceSpaceType = (XrReferenceSpaceType)1000043000; check(xrCreateReferenceSpace(s, &ri, &metas) == XR_SUCCESS, "Meta's plugin has something to measure from");
    FN(CreateFoveationProfileFB); FN(UpdateSwapchainFB); XrFoveationProfileFB fp; XrFoveationProfileCreateInfoFB fi{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB}; check(CreateFoveationProfileFB(s, &fi, &fp) == XR_SUCCESS, "foveation is accepted");
    uint32_t cnt; xrEnumerateSwapchainFormats(s, 0, &cnt, nullptr); std::vector<int64_t> fm(cnt); xrEnumerateSwapchainFormats(s, cnt, &cnt, fm.data()); check(cnt && fm[0] == VK_FORMAT_R8G8B8A8_SRGB, "the kinds of picture there are");
    int win[2] = {1170, 540}; kilnTestWindow(win); const int W = 640, H = 288;

    auto make = [&](int64_t f, int w, int h, int layers, XrSwapchainUsageFlags use) { XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO}; ci.format = f; ci.sampleCount = ci.faceCount = ci.mipCount = 1; ci.width = w; ci.height = h; ci.arraySize = layers; ci.usageFlags = use; XrSwapchain c = XR_NULL_HANDLE; check(xrCreateSwapchain(s, &ci, &c) == XR_SUCCESS, "pictures to draw into"); return c; };
    const XrSwapchainUsageFlags USE = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    XrSwapchain depth = make(fm.back(), W, H, 2, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT); uint32_t di; check(xrAcquireSwapchainImage(depth, nullptr, &di) == XR_SUCCESS && xrReleaseSwapchainImage(depth, nullptr) == XR_SUCCESS, "depth pictures");
    // four colours as four blocks sent from a buffer: red, green over blue, grey (or white over see-through for a panel)
    auto paint = [&](XrSwapchain sc, int w, int h, int layers, const unsigned char (*col)[4]) {
        uint32_t k, i; xrEnumerateSwapchainImages(sc, 0, &k, nullptr); std::vector<XrSwapchainImageVulkanKHR> im(k, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR}); xrEnumerateSwapchainImages(sc, k, &k, (XrSwapchainImageBaseHeader *)im.data()); check(xrAcquireSwapchainImage(sc, nullptr, &i) == XR_SUCCESS, "a picture to draw");
        VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; b.size = w * h * 4; b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT; VkBuffer x; vkCreateBuffer(dev, &b, nullptr, &x); VkMemoryRequirements q; vkGetBufferMemoryRequirements(dev, x, &q); VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = q.size; a.memoryTypeIndex = kind(q.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT); VkDeviceMemory m; vkAllocateMemory(dev, &a, nullptr, &m); vkBindBufferMemory(dev, x, m, 0);
        unsigned char *p; vkMapMemory(dev, m, 0, b.size, 0, (void **)&p); for (int yy = 0; yy < h; ++yy) for (int xx = 0; xx < w; ++xx) memcpy(p + (yy * w + xx) * 4, col[(yy >= h / 2) * 2 + (xx >= w / 2)], 4); vkUnmapMemory(dev, m);
        now([&](VkCommandBuffer c) { to(c, im[i].image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); VkBufferImageCopy r{}; r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, uint32_t(layers - 1), 1}; r.imageExtent = {(uint32_t)w, (uint32_t)h, 1}; vkCmdCopyBufferToImage(c, x, im[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r); to(c, im[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); });
        vkDestroyBuffer(dev, x, nullptr); vkFreeMemory(dev, m, nullptr); xrWaitSwapchainImage(sc, nullptr); xrReleaseSwapchainImage(sc, nullptr);
    };
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    auto show = [&](std::vector<const XrCompositionLayerBaseHeader *> ls) { xrWaitFrame(s, nullptr, &fs); xrBeginFrame(s, nullptr); XrFrameEndInfo e{XR_TYPE_FRAME_END_INFO}; e.layerCount = ls.size(); e.layers = ls.data(); return xrEndFrame(s, &e) == XR_SUCCESS; };
    const unsigned char four[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {128, 128, 128, 255}};
    for (int64_t f : {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM}) for (int layers = 1; layers <= 2; ++layers) {
        XrSwapchain sc = make(f, W, H, layers, USE); uint64_t was = kilnTestFrames(); bool all = true;
        for (int k = 0; k < 5; ++k) {
            paint(sc, W, H, layers, four); XrCompositionLayerProjectionView pv[2]; for (auto &v : pv) v = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, nullptr, I, {}, {sc, {{0, 0}, {W, H}}, uint32_t(layers - 1)}};
            XrCompositionLayerProjection pl{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, stage, 2, pv}; all &= show({(XrCompositionLayerBaseHeader *)&pl});
        }
        check(all && kilnTestFrames() == was + 5 && pw == 1170 && ph == 540, "every picture was shown, filling the screen");
        check(is(.25, .25, 255, 0, 0) && is(.75, .25, 0, 255, 0) && is(.25, .75, 0, 0, 255) && is(.75, .75, 128, 128, 128) && is(0, 0, 255, 0, 0) && is(1, 1, 128, 128, 128), "right way up, right way round, right brightness");
        xrDestroySwapchain(sc);
    }
    { // a see-through world over the sky, and a panel in it: 1 m wide, 2 m ahead, above the middle
        const unsigned char clear[4][4] = {}, half[4][4] = {{255, 255, 255, 255}, {128, 0, 0, 128}, {0, 0, 0, 0}, {255, 255, 0, 255}};
        XrSwapchain world = make(VK_FORMAT_R8G8B8A8_UNORM, W, H, 1, USE), sign = make(VK_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, USE); paint(world, W, H, 1, clear); paint(sign, 64, 64, 1, half);
        XrCompositionLayerPassthroughFB room{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB}; XrCompositionLayerProjectionView pv[2]; for (auto &v : pv) v = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, nullptr, I, {}, {world, {{0, 0}, {W, H}}, 0}};
        XrCompositionLayerProjection pl{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT, stage, 2, pv};
        XrCompositionLayerQuad ql{XR_TYPE_COMPOSITION_LAYER_QUAD, nullptr, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT, view, XR_EYE_VISIBILITY_BOTH, {sign, {{0, 0}, {64, 64}}, 0}, {{0, 0, 0, 1}, {0, .5f, -2}}, {1, 1}};
        show({(XrCompositionLayerBaseHeader *)&room, (XrCompositionLayerBaseHeader *)&pl, (XrCompositionLayerBaseHeader *)&ql});
        // 62 degrees tall (70 with bare hands): the panel is from the middle line up to 1 m of the 1.4 m above it
        const float up = .5f - .5f * .75f / (2 * .70f), low = .5f - .5f * .25f / (2 * .70f);
        check(is(.47, up, 255, 255, 255), "a panel in the world, its top left"); unsigned char *p = &screen[(int(up * (ph - 1)) * pw + int(.53 * (pw - 1))) * 4]; int red = p[bgr ? 2 : 0], blue = p[bgr ? 0 : 2]; check(red > 128 && red < 145 && blue > 4 && blue < 30, "half see-through over the sky");
        check(is(.53, low, 255, 255, 0), "and its bottom right"); p = &screen[(int(.9 * (ph - 1)) * pw + int(.1 * (pw - 1))) * 4]; check(p[0] + p[1] + p[2] > 20 && p[0] + p[1] + p[2] < 150, "the night sky behind"); unsigned char a = p[3]; check(a == 255, "the screen is solid");
        xrDestroySwapchain(sign); xrDestroySwapchain(world);
    }
    XrSwapchain sc = make(VK_FORMAT_R8G8B8A8_SRGB, W, H, 1, USE); paint(sc, W, H, 1, four); XrCompositionLayerProjectionView pv[2]; for (auto &v : pv) v = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, nullptr, I, {}, {sc, {{0, 0}, {W, H}}, 0}}; XrCompositionLayerProjection pl{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, stage, 2, pv};
    int win2[2] = {640, 300}; kilnTestWindow(win2); check(show({(XrCompositionLayerBaseHeader *)&pl}) && pw == 640 && ph == 300, "a new screen is taken up");
    uint64_t k = kilnTestFrames(); kilnTestWindow(nullptr); check(show({(XrCompositionLayerBaseHeader *)&pl}) && kilnTestFrames() == k, "no screen: the game goes on"); kilnTestWindow(win); check(show({(XrCompositionLayerBaseHeader *)&pl}) && kilnTestFrames() == k + 1 && pw == 1170, "the screen is back");
    for (int i = 0; i < 12; ++i) show({(XrCompositionLayerBaseHeader *)&pl});   // what was given up is cleared away
    xrDestroySwapchain(sc); xrDestroySwapchain(depth); xrEndSession(s); check(xrDestroySession(s) == XR_SUCCESS, "the session ends"); xrDestroyInstance(inst);
    vkDestroyCommandPool(dev, pool, nullptr); vkDestroyDevice(dev, nullptr); if (msg) ((PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(vi, "vkDestroyDebugUtilsMessengerEXT"))(vi, msg, nullptr); vkDestroyInstance(vi, nullptr);
    check(!complaints, "Vulkan has nothing to complain about");
    return 0;
}
int main() { if (play(false) || play(true)) bad = 1; printf("%d failed\n", bad); return bad; }
