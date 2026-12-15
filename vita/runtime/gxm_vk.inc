/* PocketKiln - the PS Vita runtime's Vulkan renderer, the second of two (the game page's Renderer setting, which
 * sets VITA_RENDERER=vulkan; OpenGL ES, namespace gl in gxm.cpp, is the other). Included into gxm.cpp, it draws the
 * same recorded scenes: the Vita's shaders through Vita3K's translator straight to SPIR-V for Vulkan.
 *
 * Built for a tiled phone GPU (Adreno): each GXM scene is one render pass (colour loaded and stored, depth cleared
 * unless the game loads it and only stored when it asks), the render targets stay sampleable between passes with
 * no copies, each frame's draw data goes in one host-visible ring the draws point into with dynamic offsets, the
 * shaders' uniforms come from uniform buffers (fast constant memory) where they fit, and new pipelines are built on
 * a worker thread (draws needing one are skipped until it's ready) and kept in a pipeline cache file.
 * On a desktop with no window (vita-run, Mesa's lavapipe) it draws off screen and VITA_SHOTS saves frames. */

namespace vkr {

#define VKR(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) rt_log("[vk] %s failed: %d", #x, (int)r_); } while (0)

/* the present blit (vk_blit_*.inc: glslangValidator -V of these):
   vertex:   layout(location = 0) out vec2 uv; layout(push_constant) uniform P { vec4 rect; } pc;
             void main() { vec2 p = vec2((gl_VertexIndex & 1) * 2, (gl_VertexIndex >> 1) * 2); uv = p;
                           gl_Position = vec4(mix(pc.rect.xy, pc.rect.zw, p), 0.0, 1.0); }
   fragment: layout(location = 0) in vec2 uv; layout(set = 0, binding = 0) uniform sampler2D t; layout(location = 0) out vec4 c;
             void main() { c = vec4(texture(t, uv).rgb, 1.0); } */
static const uint32_t vk_blit_vert[] = {
#include "vk_blit_vert.inc"
};
static const uint32_t vk_blit_frag[] = {
#include "vk_blit_frag.inc"
};

static bool ready, broken;
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceProperties props;
static VkPhysicalDeviceMemoryProperties memprops;
static VkFormat depth_format = VK_FORMAT_UNDEFINED;
static VkPipelineCache pcache;
static std::string pcache_path;
static std::mutex pcache_lock;
static uint32_t ubo_limit = 65536;   // the largest uniform block bound as a uniform buffer
static const VkDeviceSize SSBO_RANGE = 1u << 20;

// ------------------------------------------------------------------ memory, buffers, images
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
struct Buffer { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; uint8_t *map = nullptr; VkDeviceSize size = 0; };
static Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b; b.size = size;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size; ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKR(vkCreateBuffer(dev, &ci, nullptr, &b.buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b.buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKR(vkAllocateMemory(dev, &ai, nullptr, &b.mem));
    VKR(vkBindBufferMemory(dev, b.buf, b.mem, 0));
    VKR(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, (void **)&b.map));
    return b;
}
static void free_buffer(Buffer &b) {
    if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
    if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
    b = Buffer{};
}

struct Image {
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED; uint32_t w = 0, h = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
};
static const VkComponentMapping IDENTITY_MAP = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
static Image make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect, const VkComponentMapping &map = IDENTITY_MAP) {
    Image im; im.w = w; im.h = h; im.fmt = fmt; im.aspect = aspect;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = {std::max(w, 1u), std::max(h, 1u), 1};
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKR(vkCreateImage(dev, &ci, nullptr, &im.img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im.img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, 0);
    VKR(vkAllocateMemory(dev, &ai, nullptr, &im.mem));
    VKR(vkBindImageMemory(dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt; vi.components = map;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    VKR(vkCreateImageView(dev, &vi, nullptr, &im.view));
    return im;
}

// ------------------------------------------------------------------ frames in flight
static const int FRAMES = 2;
static const VkDeviceSize RING_SIZE = 48u << 20;
static const uint32_t MAX_QUERIES = 1024;
struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE; VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> pools; size_t pool_at = 0;
    VkDescriptorSet set0[4] = {};
    std::vector<std::function<void()>> trash;   // destroyed once the GPU is done with this frame
    Buffer ring; VkDeviceSize head = 0;
    VkQueryPool qp = VK_NULL_HANDLE; uint32_t q_used = 0;
    std::vector<std::pair<uint32_t, std::string>> q_what; int q_kind = 0;   // profile: query pairs and what they timed
    bool submitted = false, gpu_timed = false;
};
static Frame frames[FRAMES];
static int fi;
static bool recording;
static double wait_secs;   // time spent waiting for the GPU or the screen this frame
static Frame &cur() { return frames[fi]; }
static void later(std::function<void()> f) { cur().trash.push_back(std::move(f)); }
static void destroy_image_later(Image im) {
    if (!im.img) return;
    later([im] { vkDestroyImageView(dev, im.view, nullptr); vkDestroyImage(dev, im.img, nullptr); vkFreeMemory(dev, im.mem, nullptr); });
}

// the frame's ring: draw data, from the frame's start
static VkDeviceSize ring_align = 256;
static VkDeviceSize ring_put(const void *p, size_t n, size_t min = 0) {
    Frame &f = cur();
    VkDeviceSize off = (f.head + ring_align - 1) / ring_align * ring_align;
    size_t m = std::max(n, min);
    if (off + m > RING_SIZE) {
        static int told; if (told++ < 5) rt_log("[vk] this frame's draw data is over %u MB: some is dropped", (unsigned)(RING_SIZE >> 20));
        return VK_WHOLE_SIZE;
    }
    if (n) memcpy(f.ring.map + off, p, n);
    if (m > n) memset(f.ring.map + off + n, 0, m - n);
    f.head = off + m;
    return off;
}

// ------------------------------------------------------------------ descriptor layouts
static VkDescriptorSetLayout set0_layout[4];   // by (vertex uniforms in a uniform buffer, fragment ones) bits
static VkDescriptorSetLayout empty_layout, vtex_layout, ftex_layout;
static VkPipelineLayout pipe_layout[4];
static VkSampler sampler_cache(VkFilter mag, VkFilter min, VkSamplerAddressMode u, VkSamplerAddressMode v) {
    static std::map<uint32_t, VkSampler> m;
    uint32_t k = (uint32_t)mag | (uint32_t)min << 4 | (uint32_t)u << 8 | (uint32_t)v << 12;
    auto it = m.find(k);
    if (it != m.end()) return it->second;
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = mag; ci.minFilter = min; ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = u; ci.addressModeV = v; ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.maxLod = 0.25f; ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s; VKR(vkCreateSampler(dev, &ci, nullptr, &s));
    return m[k] = s;
}
static VkDescriptorSet alloc_set(VkDescriptorSetLayout layout) {
    Frame &f = cur();
    for (;;) {
        if (f.pool_at == f.pools.size()) {
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 * 512}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 64},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 64}};
            VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            ci.maxSets = 512; ci.poolSizeCount = 3; ci.pPoolSizes = sizes;
            VkDescriptorPool p; VKR(vkCreateDescriptorPool(dev, &ci, nullptr, &p));
            f.pools.push_back(p);
        }
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = f.pools[f.pool_at]; ai.descriptorSetCount = 1; ai.pSetLayouts = &layout;
        VkDescriptorSet s;
        if (vkAllocateDescriptorSets(dev, &ai, &s) == VK_SUCCESS) return s;
        f.pool_at++;
    }
}

// ------------------------------------------------------------------ device
static VkSurfaceKHR vk_surface;
static VkSwapchainKHR swapchain;
static std::vector<VkImage> sc_images;
static std::vector<VkImageView> sc_views;
static std::vector<VkFramebuffer> sc_fbs;
static VkFormat sc_format = VK_FORMAT_UNDEFINED;
static VkExtent2D sc_extent;
static VkRenderPass present_pass;
static VkPipeline blit_pipe;
static VkPipelineLayout blit_layout;
static VkDescriptorSetLayout blit_set_layout;
static bool headless, swapchain_bad;
static Image off_img;   // headless: the screen
static VkFramebuffer off_fb;
static PFN_vkCreateSwapchainKHR p_vkCreateSwapchainKHR;
static PFN_vkDestroySwapchainKHR p_vkDestroySwapchainKHR;
static PFN_vkGetSwapchainImagesKHR p_vkGetSwapchainImagesKHR;
static PFN_vkAcquireNextImageKHR p_vkAcquireNextImageKHR;
static PFN_vkQueuePresentKHR p_vkQueuePresentKHR;

static VkRenderPass make_present_pass(VkFormat fmt, VkImageLayout final_layout) {
    VkAttachmentDescription a{};
    a.format = fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; a.finalLayout = final_layout;
    VkAttachmentReference r{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &r;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0; dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = 1; ci.pAttachments = &a; ci.subpassCount = 1; ci.pSubpasses = &sp; ci.dependencyCount = 1; ci.pDependencies = &dep;
    VkRenderPass rp; VKR(vkCreateRenderPass(dev, &ci, nullptr, &rp));
    return rp;
}

static void destroy_swapchain() {
    if (!dev) return;
    vkDeviceWaitIdle(dev);
    for (VkFramebuffer f : sc_fbs) vkDestroyFramebuffer(dev, f, nullptr);
    for (VkImageView v : sc_views) vkDestroyImageView(dev, v, nullptr);
    sc_fbs.clear(); sc_views.clear(); sc_images.clear();
    if (swapchain) p_vkDestroySwapchainKHR(dev, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
}

static bool make_swapchain() {
    VkSurfaceCapabilitiesKHR caps;
    VKR(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, vk_surface, &caps));
    uint32_t n = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n); vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surface, &n, fmts.data());
    VkSurfaceFormatKHR pick = fmts.empty() ? VkSurfaceFormatKHR{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : fmts[0];
    for (auto &f : fmts) if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM) { pick = f; break; }
    // the picture is drawn upright for the window as it is (the window's size, landscape) and the system turns it
    // if the screen is rotated from its natural way up
    int ww = 0, wh = 0;
    platform_window_size(&ww, &wh);
    VkExtent2D ext = caps.currentExtent;
    if (ww > 0 && wh > 0) ext = {(uint32_t)ww, (uint32_t)wh};
    if (ext.width == 0xFFFFFFFFu || ext.width == 0) ext = {(uint32_t)screen_w, (uint32_t)screen_h};
    VkSurfaceTransformFlagBitsKHR xf = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    uint32_t count = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR ca = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & ca)) ca = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = vk_surface; ci.minImageCount = count; ci.imageFormat = pick.format; ci.imageColorSpace = pick.colorSpace;
    ci.imageExtent = ext; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.preTransform = xf; ci.compositeAlpha = ca;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR; ci.clipped = VK_TRUE;
    VkResult r = p_vkCreateSwapchainKHR(dev, &ci, nullptr, &swapchain);
    if (r != VK_SUCCESS) { rt_log("[vk] vkCreateSwapchainKHR: %d", (int)r); return false; }
    rt_log("[vk] swapchain %ux%u, %u images, format %d (screen turned %#x, current size %ux%u)", ext.width, ext.height, count, (int)pick.format,
           (unsigned)caps.currentTransform, caps.currentExtent.width, caps.currentExtent.height);
    if (pick.format != sc_format) {
        if (present_pass) vkDestroyRenderPass(dev, present_pass, nullptr);
        present_pass = make_present_pass(pick.format, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        if (blit_pipe) { vkDestroyPipeline(dev, blit_pipe, nullptr); blit_pipe = VK_NULL_HANDLE; }
    }
    sc_format = pick.format; sc_extent = ext;
    screen_w = (int)ext.width; screen_h = (int)ext.height;
    n = 0; p_vkGetSwapchainImagesKHR(dev, swapchain, &n, nullptr);
    sc_images.resize(n); p_vkGetSwapchainImagesKHR(dev, swapchain, &n, sc_images.data());
    for (VkImage im : sc_images) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = sc_format; vi.components = IDENTITY_MAP;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView v; VKR(vkCreateImageView(dev, &vi, nullptr, &v)); sc_views.push_back(v);
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = present_pass; fci.attachmentCount = 1; fci.pAttachments = &v; fci.width = ext.width; fci.height = ext.height; fci.layers = 1;
        VkFramebuffer fb; VKR(vkCreateFramebuffer(dev, &fci, nullptr, &fb)); sc_fbs.push_back(fb);
    }
    swapchain_bad = false;
    return true;
}

static bool make_surface() {
#ifdef __ANDROID__
    ANativeWindow *w = (ANativeWindow *)platform_window();
    if (!w) return false;
    VkAndroidSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    ci.window = w;
    VkResult r = vkCreateAndroidSurfaceKHR(inst, &ci, nullptr, &vk_surface);
    if (r != VK_SUCCESS) { rt_log("[vk] vkCreateAndroidSurfaceKHR: %d", (int)r); return false; }
    VkBool32 ok = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(phys, qfam, vk_surface, &ok);
    if (!ok) rt_log("[vk] the queue can't show on this surface");
    return true;
#else
    return false;
#endif
}
static void new_window() {   // the activity gave a new window (or came back from the background)
    destroy_swapchain();
    if (vk_surface) { vkDestroySurfaceKHR(inst, vk_surface, nullptr); vk_surface = VK_NULL_HANDLE; }
    if (make_surface()) make_swapchain();
}

static VkShaderModule module_of(const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes; ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE; VKR(vkCreateShaderModule(dev, &ci, nullptr, &m));
    return m;
}

static void make_blit_pipeline() {
    if (!blit_set_layout) {
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; ci.bindingCount = 1; ci.pBindings = &b;
        VKR(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &blit_set_layout));
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1; li.pSetLayouts = &blit_set_layout; li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pr;
        VKR(vkCreatePipelineLayout(dev, &li, nullptr, &blit_layout));
    }
    VkShaderModule vs = module_of(vk_blit_vert, sizeof vk_blit_vert), fs = module_of(vk_blit_frag, sizeof vk_blit_frag);
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{}; ba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vin; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pColorBlendState = &cb; ci.pDynamicState = &ds;
    ci.layout = blit_layout; ci.renderPass = present_pass;
    VKR(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &blit_pipe));
    vkDestroyShaderModule(dev, vs, nullptr); vkDestroyShaderModule(dev, fs, nullptr);
}

static void save_pipeline_cache() {
    if (pcache_path.empty() || !pcache) return;
    std::lock_guard<std::mutex> l(pcache_lock);
    size_t n = 0; vkGetPipelineCacheData(dev, pcache, &n, nullptr);
    std::vector<uint8_t> d(n);
    if (vkGetPipelineCacheData(dev, pcache, &n, d.data()) != VK_SUCCESS) return;
    std::string tmp = pcache_path + ".tmp";
    if (FILE *f = fopen(tmp.c_str(), "wb")) { fwrite(d.data(), 1, n, f); fclose(f); rename(tmp.c_str(), pcache_path.c_str()); }
}

static void init_frames();
static bool init() {
    if (ready) return true;
    if (broken) return false;
    broken = true;   // until it's all there
    headless = platform_window() == nullptr;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "PocketKiln"; app.apiVersion = VK_API_VERSION_1_1;
    std::vector<const char *> iext;
    if (!headless) {
        iext.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
        iext.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif
    }
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app; ici.enabledExtensionCount = (uint32_t)iext.size(); ici.ppEnabledExtensionNames = iext.data();
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) { rt_log("[vk] no Vulkan here (vkCreateInstance failed)"); return false; }
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
    if (!n) { rt_log("[vk] no Vulkan GPU"); return false; }
    std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices(inst, &n, pds.data());
    phys = pds[0];
    vkGetPhysicalDeviceProperties(phys, &props);
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    n = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qf(n); vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, qf.data());
    qfam = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    if (qfam == UINT32_MAX) { rt_log("[vk] no graphics queue"); return false; }
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueFamilyIndex = qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    std::vector<const char *> dext;
    if (!headless) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkPhysicalDeviceFeatures have{}; vkGetPhysicalDeviceFeatures(phys, &have);
    VkPhysicalDeviceFeatures want{};
    want.depthBiasClamp = have.depthBiasClamp; want.wideLines = have.wideLines; want.largePoints = have.largePoints;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics; want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    want.shaderClipDistance = have.shaderClipDistance; want.shaderInt16 = have.shaderInt16; want.shaderFloat64 = VK_FALSE;
    want.samplerAnisotropy = have.samplerAnisotropy; want.textureCompressionETC2 = have.textureCompressionETC2;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.enabledExtensionCount = (uint32_t)dext.size(); dci.ppEnabledExtensionNames = dext.data();
    dci.pEnabledFeatures = &want;
    if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) { rt_log("[vk] vkCreateDevice failed"); return false; }
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    rt_log("[vk] %s, Vulkan %u.%u.%u, driver %#x", props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion), props.driverVersion);
    ring_align = std::max<VkDeviceSize>({props.limits.minUniformBufferOffsetAlignment, props.limits.minStorageBufferOffsetAlignment, 16});
    ubo_limit = std::min<uint32_t>(props.limits.maxUniformBufferRange, 65536);
    for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(phys, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) { depth_format = f; break; }
    }
    if (!headless) {
        p_vkCreateSwapchainKHR = (PFN_vkCreateSwapchainKHR)vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR");
        p_vkDestroySwapchainKHR = (PFN_vkDestroySwapchainKHR)vkGetDeviceProcAddr(dev, "vkDestroySwapchainKHR");
        p_vkGetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR)vkGetDeviceProcAddr(dev, "vkGetSwapchainImagesKHR");
        p_vkAcquireNextImageKHR = (PFN_vkAcquireNextImageKHR)vkGetDeviceProcAddr(dev, "vkAcquireNextImageKHR");
        p_vkQueuePresentKHR = (PFN_vkQueuePresentKHR)vkGetDeviceProcAddr(dev, "vkQueuePresentKHR");
        if (!make_surface() || !make_swapchain()) { rt_log("[vk] can't show on the screen"); return false; }
    } else {
        sc_format = VK_FORMAT_R8G8B8A8_UNORM;
        present_pass = make_present_pass(sc_format, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        off_img = make_image(screen_w, screen_h, sc_format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = present_pass; fci.attachmentCount = 1; fci.pAttachments = &off_img.view; fci.width = screen_w; fci.height = screen_h; fci.layers = 1;
        VKR(vkCreateFramebuffer(dev, &fci, nullptr, &off_fb));
        sc_extent = {(uint32_t)screen_w, (uint32_t)screen_h};
        rt_log("[vk] drawing off screen at %dx%d", screen_w, screen_h);
    }

    // descriptor layouts: set 0 the render info blocks (0, 1) and the uniforms (2 vertex, 3 fragment), all with
    // dynamic offsets into the frame's ring; set 1 unused; sets 2 and 3 the vertex and fragment textures
    for (int v = 0; v < 4; v++) {
        VkDescriptorSetLayoutBinding b[4] = {
            {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
            {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
            {2, (v & 1) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
            {3, (v & 2) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}};
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; ci.bindingCount = 4; ci.pBindings = b;
        VKR(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &set0_layout[v]));
    }
    {
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VKR(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &empty_layout));
        VkDescriptorSetLayoutBinding b[16];
        for (int i = 0; i < 16; i++) b[i] = {(uint32_t)i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        ci.bindingCount = 16; ci.pBindings = b;
        VKR(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &vtex_layout));
        for (int i = 0; i < 16; i++) b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VKR(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &ftex_layout));
    }
    for (int v = 0; v < 4; v++) {
        VkDescriptorSetLayout sets[4] = {set0_layout[v], empty_layout, vtex_layout, ftex_layout};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; li.setLayoutCount = 4; li.pSetLayouts = sets;
        VKR(vkCreatePipelineLayout(dev, &li, nullptr, &pipe_layout[v]));
    }

    // the pipeline cache, beside the GL one (a file per driver)
    {
        std::string save = vrt_save_path;
        size_t slash = save.find_last_of('/');
        std::string dir = slash != std::string::npos && slash > 0 ? save.substr(0, slash) + "/shader_cache" : "shader_cache";
        mkdir(dir.c_str(), 0755);
        char name[80]; snprintf(name, sizeof name, "/vulkan_%08x_%08x_%08x.bin", props.vendorID, props.deviceID, props.driverVersion);
        pcache_path = dir + name;
        std::vector<uint8_t> d;
        if (FILE *f = fopen(pcache_path.c_str(), "rb")) {
            fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
            if (sz > 0) { d.resize(sz); if (fread(d.data(), 1, sz, f) != (size_t)sz) d.clear(); }
            fclose(f);
        }
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = d.size(); ci.pInitialData = d.empty() ? nullptr : d.data();
        if (vkCreatePipelineCache(dev, &ci, nullptr, &pcache) != VK_SUCCESS) { ci.initialDataSize = 0; ci.pInitialData = nullptr; VKR(vkCreatePipelineCache(dev, &ci, nullptr, &pcache)); }
        rt_log("[vk] pipeline cache: %s (%zu KB)", pcache_path.c_str(), d.size() / 1024);
        slist::open_dir(dir);
    }
    make_blit_pipeline();
    init_frames();
    ready = true; broken = false;
    return true;
}

static void init_frames() {
    for (Frame &f : frames) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.queueFamilyIndex = qfam;
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        VKR(vkCreateCommandPool(dev, &pci, nullptr, &f.pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ai.commandPool = f.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        VKR(vkAllocateCommandBuffers(dev, &ai, &f.cb));
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VKR(vkCreateFence(dev, &fci, nullptr, &f.fence));
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VKR(vkCreateSemaphore(dev, &sci, nullptr, &f.acquired)); VKR(vkCreateSemaphore(dev, &sci, nullptr, &f.rendered));
        // the ring, with room past its end for a uniform block bound from near it
        f.ring = make_buffer(RING_SIZE + SSBO_RANGE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qci.queryType = VK_QUERY_TYPE_TIMESTAMP; qci.queryCount = MAX_QUERIES;
        if (props.limits.timestampComputeAndGraphics) VKR(vkCreateQueryPool(dev, &qci, nullptr, &f.qp));
        // set 0 for each layout: the ring, by dynamic offsets
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 16}};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpi.maxSets = 4; dpi.poolSizeCount = 2; dpi.pPoolSizes = sizes;
        VkDescriptorPool dp; VKR(vkCreateDescriptorPool(dev, &dpi, nullptr, &dp));
        for (int v = 0; v < 4; v++) {
            VkDescriptorSetAllocateInfo sai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; sai.descriptorPool = dp; sai.descriptorSetCount = 1; sai.pSetLayouts = &set0_layout[v];
            VKR(vkAllocateDescriptorSets(dev, &sai, &f.set0[v]));
            VkDescriptorBufferInfo bi[4] = {{f.ring.buf, 0, sizeof(shader::RenderVertUniformBlock)}, {f.ring.buf, 0, sizeof(shader::RenderFragUniformBlock)},
                                            {f.ring.buf, 0, (v & 1) ? ubo_limit : SSBO_RANGE}, {f.ring.buf, 0, (v & 2) ? ubo_limit : SSBO_RANGE}};
            VkWriteDescriptorSet w[4];
            for (int k = 0; k < 4; k++) {
                w[k] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w[k].dstSet = f.set0[v]; w[k].dstBinding = k; w[k].descriptorCount = 1; w[k].pBufferInfo = &bi[k];
                w[k].descriptorType = k < 2 || (k == 2 && (v & 1)) || (k == 3 && (v & 2)) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
            }
            vkUpdateDescriptorSets(dev, 4, w, 0, nullptr);
        }
    }
}

// ------------------------------------------------------------------ the frame's command buffer
static void read_profile(Frame &f);
static void begin() {
    if (recording) return;
    Frame &f = cur();
    if (f.submitted) {
        double t0 = platform_time();
        vkWaitForFences(dev, 1, &f.fence, VK_TRUE, UINT64_MAX);
        wait_secs += platform_time() - t0;
        read_profile(f);
        f.submitted = false;
    }
    vkResetFences(dev, 1, &f.fence);
    for (auto &t : f.trash) t();
    f.trash.clear();
    for (VkDescriptorPool p : f.pools) vkResetDescriptorPool(dev, p, 0);
    f.pool_at = 0;
    f.head = 0;
    vkResetCommandPool(dev, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cb, &bi);
    f.q_used = 0; f.q_what.clear(); f.q_kind = prof_mode; f.gpu_timed = false;
    if (f.qp) {
        vkCmdResetQueryPool(f.cb, f.qp, 0, MAX_QUERIES);
        vkCmdWriteTimestamp(f.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, f.qp, 0);   // the frame's start (and 1 its end)
        f.q_used = 2; f.gpu_timed = true;
    }
    recording = true;
}
static uint32_t prof_begin(VkPipelineStageFlagBits stage) {
    Frame &f = cur();
    if (!f.qp || f.q_used + 2 > MAX_QUERIES) return UINT32_MAX;
    uint32_t q = f.q_used; f.q_used += 2;
    vkCmdWriteTimestamp(f.cb, stage, f.qp, q);
    return q;
}
static void prof_end(uint32_t q, std::string what) {
    if (q == UINT32_MAX) return;
    Frame &f = cur();
    vkCmdWriteTimestamp(f.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.qp, q + 1);
    f.q_what.push_back({q, std::move(what)});
}
static void read_profile(Frame &f) {
    if (!f.qp || !f.gpu_timed) return;
    std::vector<uint64_t> ts(f.q_used);
    if (vkGetQueryPoolResults(dev, f.qp, 0, f.q_used, ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    const double ms = props.limits.timestampPeriod / 1e6;
    perf_gpu += (ts[1] - ts[0]) * ms / 1000; perf_gpu_frames++;
    if (f.q_what.empty()) return;
    std::vector<std::pair<double, std::string>> t;
    double total = 0;
    for (auto &w : f.q_what) { double v = (ts[w.first + 1] - ts[w.first]) * ms; t.push_back({v, w.second}); total += v; }
    std::sort(t.begin(), t.end(), [](auto &a, auto &b) { return a.first > b.first; });
    rt_log("[gpu] %s: %zu timed, %.1f ms in all", f.q_kind == 1 ? "scenes" : "draws", t.size(), total);
    for (size_t i = 0; i < t.size() && i < (f.q_kind == 1 ? 8u : 12u); i++) rt_log("[gpu]   %.2f ms  %s", t[i].first, t[i].second.c_str());
    f.q_what.clear();
}

static void transition(Image &im, VkImageLayout to) {
    if (im.layout == to) return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = im.layout; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.img; b.subresourceRange = {im.aspect, 0, 1, 0, 1};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cur().cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    im.layout = to;
}

// ------------------------------------------------------------------ render targets
static VkFormat surface_format(uint32_t color_format) {
    switch (gxm::get_base_format((SceGxmColorFormat)color_format)) {
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case SCE_GXM_COLOR_BASE_FORMAT_F32: return VK_FORMAT_R32_SFLOAT;
    case SCE_GXM_COLOR_BASE_FORMAT_F16F16: return VK_FORMAT_R16G16_SFLOAT;
    case SCE_GXM_COLOR_BASE_FORMAT_F11F11F10: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}
struct Surface { Image im; uint32_t cformat = 0; uint64_t version = 0; };
struct SurfaceCopy { Image im; uint64_t version = ~0ull; };
static std::unordered_map<uint32_t, Surface> surfaces;
static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, SurfaceCopy> surface_copies;   // (address, width, height)
static std::unordered_map<uint32_t, Image> depths;
static VkComponentMapping mapping(const GLint *s);   // (textures, below)
/* depth drawn with no colour (shadow maps): images the game then samples at the depth buffer's address */
struct ShadowDepth { Image im; VkFramebuffer fb = VK_NULL_HANDLE; std::map<uint32_t, VkImageView> views; };
static std::unordered_map<uint32_t, ShadowDepth> shadow_depths;
static ShadowDepth &shadow_depth(uint32_t addr, uint32_t w, uint32_t h) {
    ShadowDepth &d = shadow_depths[addr];
    if (!d.im.img || d.im.w != w || d.im.h != h) {
        if (d.im.img) {
            VkFramebuffer f = d.fb; auto views = d.views;
            later([f, views] { if (f) vkDestroyFramebuffer(dev, f, nullptr); for (auto &v : views) vkDestroyImageView(dev, v.second, nullptr); });
            destroy_image_later(d.im);
        }
        d = ShadowDepth{};
        d.im = make_image(w, h, depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        transition(d.im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    }
    return d;
}
static VkImageView shadow_view(ShadowDepth &d, uint32_t swz) {   // the depth alone, as red (with the texture's swizzle)
    auto it = d.views.find(swz);
    if (it != d.views.end()) return it->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = d.im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = depth_format; vi.components = mapping(gl::sw1(swz));
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkImageView v = VK_NULL_HANDLE; VKR(vkCreateImageView(dev, &vi, nullptr, &v));
    return d.views[swz] = v;
}
static std::map<std::tuple<VkImageView, VkImageView, uint64_t>, VkFramebuffer> fbs;
static void forget_framebuffers(VkImageView v) {
    for (auto it = fbs.begin(); it != fbs.end();) {
        if (std::get<0>(it->first) == v || std::get<1>(it->first) == v) { VkFramebuffer f = it->second; later([f] { vkDestroyFramebuffer(dev, f, nullptr); }); it = fbs.erase(it); }
        else ++it;
    }
}
static Surface &surface(const GColorSurface &cs) {
    Surface &s = surfaces[cs.data];
    VkFormat fmt = surface_format(cs.colorFormat);
    if (!s.im.img || s.im.w != cs.width || s.im.h != cs.height || s.im.fmt != fmt) {
        if (s.im.img) { forget_framebuffers(s.im.view); destroy_image_later(s.im); }
        s.im = make_image(cs.width, cs.height, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        s.cformat = cs.colorFormat;
        s.version++;
        // start black, not undefined
        transition(s.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black{}; black.float32[3] = 1;
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cur().cb, s.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
        transition(s.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    return s;
}
static Image *depth_image(uint32_t addr, uint32_t w, uint32_t h) {
    Image &d = depths[addr];
    if (!d.img || d.w < w || d.h < h) {
        if (d.img) { forget_framebuffers(d.view); destroy_image_later(d); }
        d = make_image(std::max(w, d.w), std::max(h, d.h), depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                       VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        transition(d, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    return &d;
}
// render passes: (colour format, depth: none / cleared / loaded, depth kept)
static VkRenderPass render_pass(VkFormat color, int depth, bool keep_depth) {
    static std::map<std::tuple<VkFormat, int, bool>, VkRenderPass> m;
    auto key = std::make_tuple(color, depth, keep_depth);
    auto it = m.find(key);
    if (it != m.end()) return it->second;
    if (color == VK_FORMAT_UNDEFINED) {   // depth only (shadow maps): the depth stays in a layout shaders can sample
        VkAttachmentDescription d{};
        d.format = depth_format; d.samples = VK_SAMPLE_COUNT_1_BIT;
        d.loadOp = d.stencilLoadOp = depth == 2 ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        d.storeOp = d.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        d.initialLayout = depth == 2 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        d.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        VkAttachmentReference dr{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.pDepthStencilAttachment = &dr;
        VkSubpassDependency dep[2] = {};
        dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
        dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dep[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dep[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dep[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        dep[1].srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        dep[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ci.attachmentCount = 1; ci.pAttachments = &d; ci.subpassCount = 1; ci.pSubpasses = &sp; ci.dependencyCount = 2; ci.pDependencies = dep;
        VkRenderPass rp; VKR(vkCreateRenderPass(dev, &ci, nullptr, &rp));
        return m[key] = rp;
    }
    VkAttachmentDescription a[2] = {};
    a[0].format = color; a[0].samples = VK_SAMPLE_COUNT_1_BIT;
    a[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout = a[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    a[1].format = depth_format; a[1].samples = VK_SAMPLE_COUNT_1_BIT;
    a[1].loadOp = a[1].stencilLoadOp = depth == 2 ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    a[1].storeOp = a[1].stencilStoreOp = keep_depth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].initialLayout = a[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = depth ? &dr : nullptr;
    VkSubpassDependency dep[2] = {};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    dep[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = depth ? 2 : 1; ci.pAttachments = a; ci.subpassCount = 1; ci.pSubpasses = &sp; ci.dependencyCount = 2; ci.pDependencies = dep;
    VkRenderPass rp; VKR(vkCreateRenderPass(dev, &ci, nullptr, &rp));
    return m[key] = rp;
}
static VkFramebuffer framebuffer(VkRenderPass compat, Image &color, Image *depth) {
    // (a framebuffer works with any compatible pass: one per pair of images and size)
    uint64_t sz = (uint64_t)color.w << 32 | color.h;
    auto key = std::make_tuple(color.view, depth ? depth->view : VK_NULL_HANDLE, sz);
    auto it = fbs.find(key);
    if (it != fbs.end()) return it->second;
    VkImageView v[2] = {color.view, depth ? depth->view : VK_NULL_HANDLE};
    VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    ci.renderPass = compat; ci.attachmentCount = depth ? 2 : 1; ci.pAttachments = v; ci.width = color.w; ci.height = color.h; ci.layers = 1;
    VkFramebuffer f; VKR(vkCreateFramebuffer(dev, &ci, nullptr, &f));
    return fbs[key] = f;
}

// ------------------------------------------------------------------ textures from memory
struct Decoded { std::vector<uint8_t> px; VkFormat fmt = VK_FORMAT_UNDEFINED; uint32_t bpp = 4, stride = 0; VkComponentMapping map = IDENTITY_MAP; };
static VkComponentSwizzle sw(GLint g) {
    switch (g) { case GL_RED: return VK_COMPONENT_SWIZZLE_R; case GL_GREEN: return VK_COMPONENT_SWIZZLE_G; case GL_BLUE: return VK_COMPONENT_SWIZZLE_B;
    case GL_ALPHA: return VK_COMPONENT_SWIZZLE_A; case GL_ZERO: return VK_COMPONENT_SWIZZLE_ZERO; default: return VK_COMPONENT_SWIZZLE_ONE; }
}
static VkComponentMapping mapping(const GLint *s) { return {sw(s[0]), sw(s[1]), sw(s[2]), sw(s[3])}; }
/* the texture's mip 0 as a Vulkan format and pixels (the same conversions as gl::upload_texture; the 16-bit
   colour formats widened to RGBA8, which every GPU samples) */
static bool decode(const SceGxmTexture &t, Decoded &out) {
    using namespace gl;
    const uint32_t width = gxm::get_width(t), height = gxm::get_height(t);
    const SceGxmTextureFormat fmt = gxm::get_format(t);
    const SceGxmTextureBaseFormat base = gxm::get_base_format(fmt);
    const uint32_t swz = (fmt & 0x7000) >> 12;
    const auto type = t.texture_type();
    const uint8_t *src = M + ((uint32_t)t.data_addr << 2);
    uint32_t bpp = gxm::bits_per_pixel(base);
    const bool swizzled = type == SCE_GXM_TEXTURE_SWIZZLED || type == SCE_GXM_TEXTURE_CUBE || type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY;
    auto [bw, bh] = gxm::get_block_size(base);
    uint32_t align_w = bw, align_h = bh;
    if (type == SCE_GXM_TEXTURE_LINEAR) align_w = std::max(align_w, 8u);
    else if (type == SCE_GXM_TEXTURE_TILED) { align_w = std::max(align_w, 32u); align_h = std::max(align_h, 32u); }
    uint32_t stride = width, mem_h = height;
    auto pow2 = [](uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; };
    if (type == SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY || type == SCE_GXM_TEXTURE_CUBE_ARBITRARY) { stride = pow2(width); mem_h = pow2(height); }
    if (type == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        stride = gxm::get_stride_in_bytes(t) / std::max(1u, (bpp + 7) / 8);
        if (base == SCE_GXM_TEXTURE_BASE_FORMAT_P4) stride *= 2;
    }
    stride = (stride + align_w - 1) / align_w * align_w;
    mem_h = (mem_h + align_h - 1) / align_h * align_h;

    std::vector<uint8_t> a, b;
    bool type_done = false;
    const uint8_t *pix = src;
    const GLint *swiz = SW_ABGR;
    VkFormat vf = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t obpp = 4;
    if (base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 || base == SCE_GXM_TEXTURE_BASE_FORMAT_P4) {
        const uint32_t *pal = (const uint32_t *)(M + ((uint32_t)t.palette_addr << 6));
        a.resize((size_t)stride * mem_h * 4);
        uint32_t *o = (uint32_t *)a.data();
        for (size_t i = 0; i < (size_t)stride * mem_h; i++) {
            uint32_t idx = base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 ? src[i] : (src[i / 2] >> ((i & 1) * 4)) & 15;
            o[i] = pal[idx];
        }
        pix = a.data(); bpp = 32; swiz = sw4(swz);
    } else if (gxm::is_pvrt_format(base)) {
        a.resize((size_t)stride * mem_h * 4);
        renderer::texture::decompress_compressed_texture(base, a.data(), src, stride, mem_h);
        pix = a.data(); bpp = 32; swiz = sw4(swz);
    } else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10) {
        if (type != SCE_GXM_TEXTURE_LINEAR && type != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
            b.resize((size_t)stride * mem_h * 4 + 64);
            if (swizzled) renderer::texture::swizzled_texture_to_linear_texture(b.data(), src, stride, mem_h, 32);
            else renderer::texture::tiled_texture_to_linear_texture(b.data(), src, stride, mem_h, 32);
            src = b.data();
        }
        a.resize((size_t)stride * mem_h * 8);
        uint16_t *o = (uint16_t *)a.data();
        for (size_t i = 0; i < (size_t)stride * mem_h; i++) {
            uint32_t v; memcpy(&v, src + i * 4, 4);
            for (int k = 0; k < 3; k++) { uint32_t f = (v >> (10 * k)) & 0x3ff; o[i * 4 + k] = (uint16_t)(f << 5); }
            static const uint16_t alpha[4] = {0x0000, 0x3555, 0x3955, 0x3c00};
            o[i * 4 + 3] = alpha[v >> 30];
        }
        pix = a.data(); bpp = 64; vf = VK_FORMAT_R16G16B16A16_SFLOAT; obpp = 8; swiz = sw4(swz);
        type_done = true;
    } else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2) {
        a.resize((size_t)stride * mem_h * 4);
        renderer::texture::convert_U8U3U3U2_to_U8U8U8U8(a.data(), src, stride, mem_h);
        pix = a.data(); bpp = 32; swiz = sw4(swz);
    }
    if (!type_done && !gxm::is_pvrt_format(base) && type != SCE_GXM_TEXTURE_LINEAR && type != SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        b.resize((size_t)stride * mem_h * std::max(1u, (bpp + 7) / 8) + 64);
        if (swizzled && gxm::is_bcn_format(base)) renderer::texture::resolve_z_order_compressed_texture(base, b.data(), pix, stride, mem_h);
        else if (swizzled) renderer::texture::swizzled_texture_to_linear_texture(b.data(), pix, stride, mem_h, (uint8_t)bpp);
        else renderer::texture::tiled_texture_to_linear_texture(b.data(), pix, stride, mem_h, (uint8_t)bpp);
        pix = b.data();
    }
    // 16-bit colour to RGBA8: c is the 16-bit value, the four (shift, bits) fields give R, G, B, A (bits 0: none, 1)
    auto widen16 = [&](int rs, int rb, int gs, int gb, int bs, int bb, int as, int ab) {
        std::vector<uint8_t> d((size_t)stride * mem_h * 4);
        auto ch = [](uint32_t c, int s, int n) -> uint8_t { if (!n) return 255; uint32_t m = (1u << n) - 1; uint32_t v = (c >> s) & m; return (uint8_t)((v * 255 + m / 2) / m); };
        for (size_t i = 0; i < (size_t)stride * mem_h; i++) {
            uint16_t c; memcpy(&c, pix + i * 2, 2);
            d[i * 4] = ch(c, rs, rb); d[i * 4 + 1] = ch(c, gs, gb); d[i * 4 + 2] = ch(c, bs, bb); d[i * 4 + 3] = ch(c, as, ab);
        }
        a.swap(d); pix = a.data(); vf = VK_FORMAT_R8G8B8A8_UNORM; obpp = 4;
    };
    if (gxm::is_bcn_format(base)) {
        std::vector<uint8_t> d((size_t)stride * mem_h * 4);
        renderer::texture::decompress_compressed_texture(base, d.data(), pix, stride, mem_h);
        a.swap(d); pix = a.data();
        uint32_t nc = gxm::get_num_components(base);
        // (decompressed to 4 bytes a pixel whatever the channels: one- and two-channel ones read as R and RG)
        vf = VK_FORMAT_R8G8B8A8_UNORM; obpp = 4;
        swiz = nc == 1 ? sw1(swz) : nc == 2 ? sw2(swz) : sw4(swz);
        if (nc < 4) {   // GL uploads these as R8 / RG8 from the 4-byte pixels; keep R (and G), the rest as the swizzle says
            std::vector<uint8_t> d((size_t)stride * mem_h * nc);
            for (size_t i = 0; i < (size_t)stride * mem_h; i++) for (uint32_t k = 0; k < nc; k++) d[i * nc + k] = pix[i * 4 + k];
            a.swap(d); pix = a.data();
            vf = nc == 1 ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM; obpp = nc;
        }
    } else if (!type_done && !(base == SCE_GXM_TEXTURE_BASE_FORMAT_P8 || base == SCE_GXM_TEXTURE_BASE_FORMAT_P4 || gxm::is_pvrt_format(base) || base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2)) {
        switch (base) {
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8: vf = VK_FORMAT_R8G8B8A8_UNORM; obpp = 4; swiz = sw4(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8: vf = VK_FORMAT_R8G8B8A8_SNORM; obpp = 4; swiz = sw4(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8: vf = VK_FORMAT_R8_UNORM; obpp = 1; swiz = sw1(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8: vf = VK_FORMAT_R8_SNORM; obpp = 1; swiz = sw1(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8: vf = VK_FORMAT_R8G8_UNORM; obpp = 2; swiz = sw2(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8: vf = VK_FORMAT_R8G8_SNORM; obpp = 2; swiz = sw2(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U5U6U5: widen16(11, 5, 5, 6, 0, 5, 0, 0); swiz = swz == 1 ? SW_RGB : SW_BGR; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4: widen16(12, 4, 8, 4, 4, 4, 0, 4); swiz = sw4_4444(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U1U5U5U5: {
            if (!renderer::texture::is_u5u5u5u1(fmt)) {
                std::vector<uint8_t> d((size_t)stride * mem_h * 2);
                renderer::texture::convert_u1u5u5u5_to_u5u5u5u1(d.data(), pix, stride, mem_h);
                a.swap(d); pix = a.data();
            }
            widen16(11, 5, 6, 5, 1, 5, 0, 1); swiz = sw4_1555(swz);
            break;
        }
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16: vf = VK_FORMAT_R16_SFLOAT; obpp = 2; swiz = sw1(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16: vf = VK_FORMAT_R16G16_SFLOAT; obpp = 4; swiz = sw2(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16: vf = VK_FORMAT_R16G16B16A16_SFLOAT; obpp = 8; swiz = sw4(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32: vf = VK_FORMAT_R32_SFLOAT; obpp = 4; swiz = sw1(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32: vf = VK_FORMAT_R32G32_SFLOAT; obpp = 8; swiz = sw2(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10: vf = VK_FORMAT_A2B10G10R10_UNORM_PACK32; obpp = 4; swiz = sw4(swz); break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10: vf = VK_FORMAT_B10G11R11_UFLOAT_PACK32; obpp = 4; swiz = swz == 1 ? SW_RGB : SW_BGR; break;
        case SCE_GXM_TEXTURE_BASE_FORMAT_U16: vf = VK_FORMAT_R16_UNORM; obpp = 2; swiz = sw1(swz); break;   // (normalised: shadow depth maps)
        default: {
            static int told; if (told++ < 20) rt_log("[vk] texture format %#x is not handled yet", (unsigned)fmt);
            return false;
        }
        }
    }
    // tightly packed rows of the texture's width
    out.fmt = vf; out.bpp = obpp; out.stride = width; out.map = mapping(swiz);
    out.px.resize((size_t)width * height * obpp);
    for (uint32_t y = 0; y < height; y++) memcpy(out.px.data() + (size_t)y * width * obpp, pix + (size_t)y * stride * obpp, (size_t)width * obpp);
    return true;
}

struct TexEntry { Image im; uint64_t hash = 0, frame = 0; SceGxmTexture desc{}; VkComponentMapping map = IDENTITY_MAP; bool ok = false; };
static std::unordered_map<uint64_t, TexEntry> textures;
static uint64_t frame_no = 1;
static Image dummy;   // a black texture for anything that couldn't be made
static bool format_filters(VkFormat f) {
    static std::map<VkFormat, bool> m;
    auto it = m.find(f);
    if (it != m.end()) return it->second;
    VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(phys, f, &p);
    return m[f] = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}
static void upload(Image &im, const Decoded &d) {
    size_t n = d.px.size();
    VkBuffer src; VkDeviceSize off;
    Frame &f = cur();
    if (n <= (4u << 20) && (off = ring_put(d.px.data(), n)) != VK_WHOLE_SIZE) src = f.ring.buf;
    else {   // big: its own staging buffer, for this frame
        Buffer *b = new Buffer(make_buffer(n, VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
        memcpy(b->map, d.px.data(), n);
        later([b] { free_buffer(*b); delete b; });
        src = b->buf; off = 0;
    }
    transition(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c{};
    c.bufferOffset = off; c.bufferRowLength = d.stride; c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; c.imageExtent = {im.w, im.h, 1};
    vkCmdCopyBufferToImage(f.cb, src, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    transition(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}
static VkImageView memory_texture(const SceGxmTexture &t, VkFormat *fmt_out) {
    const uint32_t addr = (uint32_t)t.data_addr << 2;
    uint64_t key; memcpy(&key, &t, 8);
    key ^= (uint64_t)addr << 20 ^ ((uint64_t)gxm::get_format(t) << 1);
    uint64_t key2; memcpy(&key2, (const uint8_t *)&t + 8, 8);
    key ^= key2 * 31;
    TexEntry &e = textures[key];
    const uint32_t w = gxm::get_width(t), h = gxm::get_height(t);
    if (!e.im.img || e.frame != frame_no) {
        uint32_t bpp = gxm::bits_per_pixel(gxm::get_base_format(gxm::get_format(t)));
        size_t sz = std::min<size_t>((size_t)((w + 31) & ~31u) * ((h + 31) & ~31u) * bpp / 8, 64u << 20);
        uint64_t hsh = addr ? gl::fnv(M + addr, sz) : 0;
        bool need = !e.im.img || hsh != e.hash || memcmp(&e.desc, &t, sizeof t);
        if (need && addr) {
            Decoded d;
            e.ok = decode(t, d);
            if (e.ok) {
                bool same = e.im.img && e.im.w == w && e.im.h == h && e.im.fmt == d.fmt && !memcmp(&e.map, &d.map, sizeof d.map);
                if (!same) {
                    destroy_image_later(e.im);
                    e.im = make_image(w, h, d.fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, d.map);
                    e.map = d.map;
                }
                upload(e.im, d);
                e.hash = hsh;
            } else e.hash = 0;
            e.desc = t;
        }
        e.frame = frame_no;
    }
    if (!e.ok || !e.im.img) return dummy.view;
    if (fmt_out) *fmt_out = e.im.fmt;
    return e.im.view;
}
/* a render target sampled through a bigger texture (drawn at a lower resolution), or by the scene drawing into it:
   a copy, made before the pass */
static VkImageView surface_texture(uint32_t addr, uint32_t tw, uint32_t th, uint32_t scene_target, VkFormat *fmt_out) {
    Surface &rs = surfaces[addr];
    if (fmt_out) *fmt_out = rs.im.fmt;
    bool bigger = (tw > rs.im.w || th > rs.im.h) && tw <= 4096 && th <= 4096;
    if (!bigger && addr != scene_target) return rs.im.view;
    uint32_t cw = bigger ? tw : rs.im.w, ch = bigger ? th : rs.im.h;
    SurfaceCopy &c = surface_copies[{addr, cw, ch}];
    if (!c.im.img || c.im.fmt != rs.im.fmt) {
        destroy_image_later(c.im);
        c.im = make_image(cw, ch, rs.im.fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        transition(c.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black{}; black.float32[3] = 1;
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cur().cb, c.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
        c.version = ~0ull;
    }
    if (c.version != rs.version) {
        transition(rs.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        transition(c.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy cp{};
        cp.srcSubresource = cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.extent = {std::min(rs.im.w, cw), std::min(rs.im.h, ch), 1};
        vkCmdCopyImage(cur().cb, rs.im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        transition(rs.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        c.version = rs.version;
    }
    transition(c.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return c.im.view;
}
static VkSamplerAddressMode wrap(uint32_t m) {
    switch (m) { case SCE_GXM_TEXTURE_ADDR_REPEAT: case SCE_GXM_TEXTURE_ADDR_REPEAT_IGNORE_BORDER: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case SCE_GXM_TEXTURE_ADDR_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; }
}
static VkDescriptorImageInfo texture_info(const SceGxmTexture &t, uint32_t scene_target) {
    const uint32_t addr = (uint32_t)t.data_addr << 2;
    auto dit = shadow_depths.find(addr);
    if (dit != shadow_depths.end() && dit->second.im.img) {   // a shadow map the GPU drew: its depth, 0-1, in red
        bool lin = t.mag_filter == SCE_GXM_TEXTURE_FILTER_LINEAR && format_filters(depth_format);
        VkFilter f = lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        return {sampler_cache(f, f, wrap(t.uaddr_mode), wrap(t.vaddr_mode)), shadow_view(dit->second, (gxm::get_format(t) & 0x7000) >> 12),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    }
    VkFormat f = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageView v;
    auto sit = surfaces.find(addr);
    if (sit != surfaces.end() && sit->second.im.img) v = surface_texture(addr, gxm::get_width(t), gxm::get_height(t), scene_target, &f);
    else v = memory_texture(t, &f);
    VkFilter mag = t.mag_filter == SCE_GXM_TEXTURE_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkFilter min = (t.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED ? t.mag_filter : t.min_filter) == SCE_GXM_TEXTURE_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    if (!format_filters(f)) mag = min = VK_FILTER_NEAREST;
    return {sampler_cache(mag, min, wrap(t.uaddr_mode), wrap(t.vaddr_mode)), v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
}

// ------------------------------------------------------------------ shaders and pipelines
static FeatureState features() {
    FeatureState f{};
    f.direct_fragcolor = false;
    f.support_unknown_format = false;
    f.support_rgb_attributes = true;
    f.support_scaled_attribute_formats = true;
    f.discard_disabled_side = false;
    return f;
}
/* The translator gives a shader its uniforms in a storage buffer. A block of only vec4 arrays that fits is turned
   into a uniform buffer (Adreno reads those from fast constant memory): the SPIR-V's StorageBuffer pointers and
   variable become Uniform ones (the layouts agree for vec4 arrays). True if it did. */
static bool storage_to_uniform(std::vector<uint32_t> &spv, uint32_t limit) {
    if (spv.size() < 5) return false;
    std::unordered_map<uint32_t, uint32_t> consts, ptr_target;
    std::unordered_map<uint32_t, std::vector<uint32_t>> structs;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> arrays;   // id -> (element type, length id)
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> vectors;  // id -> (component type, count)
    std::unordered_set<uint32_t> floats;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> member_offset;
    uint32_t var_ptr = 0;
    int vars = 0;
    for (size_t i = 5; i < spv.size();) {
        uint32_t op = spv[i] & 0xffff, wc = spv[i] >> 16;
        if (!wc || i + wc > spv.size()) return false;
        const uint32_t *w = &spv[i];
        switch (op) {
        case 43: if (wc >= 4) consts[w[2]] = w[3]; break;                          // OpConstant
        case 22: floats.insert(w[1]); break;                                       // OpTypeFloat
        case 23: vectors[w[1]] = {w[2], w[3]}; break;                              // OpTypeVector
        case 28: arrays[w[1]] = {w[2], w[3]}; break;                               // OpTypeArray
        case 30: structs[w[1]] = std::vector<uint32_t>(w + 2, w + wc); break;      // OpTypeStruct
        case 32: ptr_target[w[1]] = w[3]; break;                                   // OpTypePointer
        case 72: if (wc >= 5 && w[3] == 35) member_offset[{w[1], w[2]}] = w[4]; break;   // OpMemberDecorate Offset
        case 59: if (w[3] == 12) { var_ptr = w[1]; vars++; } break;                // OpVariable StorageBuffer
        }
        i += wc;
    }
    if (vars != 1 || !ptr_target.count(var_ptr)) return false;
    auto st = structs.find(ptr_target[var_ptr]);
    if (st == structs.end()) return false;
    uint64_t size = 0;
    for (uint32_t m = 0; m < st->second.size(); m++) {
        auto ar = arrays.find(st->second[m]);
        if (ar == arrays.end()) return false;
        auto vec = vectors.find(ar->second.first);
        if (vec == vectors.end() || vec->second.second != 4 || !floats.count(vec->second.first)) return false;
        auto len = consts.find(ar->second.second);
        if (len == consts.end()) return false;
        auto off = member_offset.find({st->first, m});
        if (off == member_offset.end() || off->second % 16) return false;
        size = std::max<uint64_t>(size, off->second + (uint64_t)len->second * 16);
    }
    if (!size || size > limit) return false;
    for (size_t i = 5; i < spv.size();) {
        uint32_t op = spv[i] & 0xffff, wc = spv[i] >> 16;
        if (op == 32 && spv[i + 2] == 12) spv[i + 2] = 2;   // pointers
        if (op == 59 && spv[i + 3] == 12) spv[i + 3] = 2;   // the variable
        i += wc;
    }
    return true;
}
struct Module { VkShaderModule m = VK_NULL_HANDLE; bool ubo = false; };
static std::mutex mod_lock;
static std::unordered_map<uint64_t, Module> modules;
static Module vertex_module(const VertexProgram *vp, uint64_t key) {
    { std::lock_guard<std::mutex> l(mod_lock); auto it = modules.find(key); if (it != modules.end()) return it->second; }
    shader::Hints hints{};
    hints.attributes = &vp->attributes;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.vertex_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    for (auto &t : hints.fragment_textures) t = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    char name[32]; snprintf(name, sizeof name, "vert_%08x", vp->gxp);
    Module mod;
    try {
        std::vector<uint32_t> spv = shader::convert_gxp(*G_<SceGxmProgram>(vp->gxp), name, features(), shader::Target::SpirVVulkan, hints).spirv;
        mod.ubo = storage_to_uniform(spv, ubo_limit);
        if (const char *dd = getenv("VITA_DUMP_SPIRV")) { std::string p = std::string(dd) + "/" + name + ".spv"; if (FILE *f = fopen(p.c_str(), "wb")) { fwrite(spv.data(), 4, spv.size(), f); fclose(f); } }
        mod.m = module_of(spv.data(), spv.size() * 4);
    } catch (...) { rt_log("[vk] %s: translation failed", name); }
    std::lock_guard<std::mutex> l(mod_lock);
    return modules[key] = mod;
}
static Module fragment_module(const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex, uint64_t key) {
    { std::lock_guard<std::mutex> l(mod_lock); auto it = modules.find(key); if (it != modules.end()) return it->second; }
    shader::Hints hints{};
    hints.attributes = nullptr;
    hints.color_format = (SceGxmColorFormat)color_format;
    for (int i = 0; i < 16; i++) {
        hints.fragment_textures[i] = fp->textures_used[i] ? gxm::get_format(tex[i]) : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        hints.vertex_textures[i] = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }
    char name[32]; snprintf(name, sizeof name, "frag_%08x", fp->gxp);
    Module mod;
    try {
        std::vector<uint32_t> spv = shader::convert_gxp(*G_<SceGxmProgram>(fp->gxp), name, features(), shader::Target::SpirVVulkan, hints).spirv;
        mod.ubo = storage_to_uniform(spv, ubo_limit);
        if (const char *dd = getenv("VITA_DUMP_SPIRV")) { std::string p = std::string(dd) + "/" + name + ".spv"; if (FILE *f = fopen(p.c_str(), "wb")) { fwrite(spv.data(), 4, spv.size(), f); fclose(f); } }
        mod.m = module_of(spv.data(), spv.size() * 4);
    } catch (...) { rt_log("[vk] %s: translation failed", name); }
    std::lock_guard<std::mutex> l(mod_lock);
    return modules[key] = mod;
}

static VkBlendOp blend_op(uint32_t f) {
    switch (f) { case SCE_GXM_BLEND_FUNC_SUBTRACT: return VK_BLEND_OP_SUBTRACT; case SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case SCE_GXM_BLEND_FUNC_MIN: return VK_BLEND_OP_MIN; case SCE_GXM_BLEND_FUNC_MAX: return VK_BLEND_OP_MAX; default: return VK_BLEND_OP_ADD; }
}
static VkBlendFactor blend_factor(uint32_t f) {
    static const VkBlendFactor t[] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_DST_ALPHA};
    return f < 12 ? t[f] : VK_BLEND_FACTOR_ZERO;
}
static VkCompareOp compare(uint32_t f) { return (VkCompareOp)(f & 7); }   // GXM's order is Vulkan's: never, less, equal, ...
static VkStencilOp stencil_op(uint32_t o) {
    static const VkStencilOp t[] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP,
        VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return t[o & 7];
}
static VkPrimitiveTopology topology(uint32_t p) {
    switch (p >> 26) { case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST; case 2: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 3: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }
}
static bool vertex_format_ok(VkFormat f) {
    static std::map<VkFormat, bool> m;
    auto it = m.find(f);
    if (it != m.end()) return it->second;
    VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(phys, f, &p);
    return m[f] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}
/* a vertex attribute's format: type of each component, how many, normalised, integer (signed or not) */
static VkFormat attr_format(GLenum type, uint32_t comps, bool norm, bool integral, bool is_signed) {
    static const VkFormat u8[3][4] = {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM},
                                      {VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT},
                                      {VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8A8_USCALED}};
    static const VkFormat s8[3][4] = {{VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM},
                                      {VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT},
                                      {VK_FORMAT_R8_SSCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED}};
    static const VkFormat u16[3][4] = {{VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM},
                                       {VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT},
                                       {VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16A16_USCALED}};
    static const VkFormat s16[3][4] = {{VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM},
                                       {VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT},
                                       {VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED}};
    static const VkFormat f16[4] = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
    static const VkFormat f32[4] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
    static const VkFormat u32[2][4] = {{VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT},
                                       {VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT}};
    uint32_t c = std::clamp(comps, 1u, 4u) - 1;
    int kind = integral ? 1 : norm ? 0 : 2;
    bool sgn = integral ? is_signed : false;
    switch (type) {
    case GL_UNSIGNED_BYTE: return integral && sgn ? s8[1][c] : u8[kind][c];
    case GL_BYTE: return integral && !sgn ? u8[1][c] : s8[kind][c];
    case GL_UNSIGNED_SHORT: return integral && sgn ? s16[1][c] : u16[kind][c];
    case GL_SHORT: return integral && !sgn ? u16[1][c] : s16[kind][c];
    case GL_HALF_FLOAT: return f16[c];
    case GL_FLOAT: return integral ? u32[sgn][c] : f32[c];
    case GL_UNSIGNED_INT: default: return u32[sgn][c];
    }
}
static uint32_t format_comps(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_USCALED: case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_R8G8B8_SINT:
    case VK_FORMAT_R8G8B8_SSCALED: case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_USCALED:
    case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16_SSCALED: case VK_FORMAT_R16G16B16_SFLOAT: return 3;
    default: return 0;
    }
}

/* everything a pipeline depends on, packed (the key is its hash) */
struct PipeState {
    uint64_t vkey, fkey;
    uint32_t color_vk, depth_kind;   // the render pass's colour format, and 0 no depth / 1 depth
    uint32_t topology, cull, front_face_disabled, back_face_disabled;
    uint32_t blend_on, color_mask, c_op, a_op, c_src, c_dst, a_src, a_dst;
    uint32_t depth_func, depth_write, bias;
    uint32_t s_func[2], s_fail[2], s_zfail[2], s_pass[2];
};
struct BuildJob { uint64_t key; PipeState st; VertexProgram vp; FragmentProgram fp; uint32_t color_format; SceGxmTexture tex[16]; };
struct Pipe { VkPipeline p = VK_NULL_HANDLE; int layout = 0; bool failed = false; };
static std::mutex pipe_lock;
static std::condition_variable pipe_cv;
static std::unordered_map<uint64_t, Pipe> pipes;   // p null: being built (failed: never)
static std::deque<BuildJob> jobs;
static bool worker_started;
static int pipes_built, pipes_saved_at;
static double pipe_secs;

static VkPipeline build_pipeline(const BuildJob &j, int *layout_out) {
    double t0 = platform_time();
    const PipeState &s = j.st;
    Module vm = vertex_module(&j.vp, s.vkey), fm = fragment_module(&j.fp, j.color_format, j.tex, s.fkey);
    if (!vm.m || !fm.m) return VK_NULL_HANDLE;
    int layout = (vm.ubo ? 1 : 0) | (fm.ubo ? 2 : 0);
    *layout_out = layout;
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vm.m; st[0].pName = "main_vs";   // (the translator's entry points)
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fm.m; st[1].pName = "main_fs";

    // vertex input: a binding a stream, the attributes as gl::run_draw sets them up
    std::vector<VkVertexInputBindingDescription> binds;
    std::vector<VkVertexInputAttributeDescription> attrs;
    bool stream_used[16] = {};
    const VertexProgram *vp = &j.vp;
    for (const SceGxmVertexAttribute &a : vp->attributes) {
        auto info = vp->attr_infos.find(a.regIndex);
        if (info == vp->attr_infos.end() || a.streamIndex >= 16) continue;
        bool norm;
        GLenum type = gl::attr_type(a.format, &norm);
        uint32_t comps = a.componentCount;
        bool integral = false;
        const auto &ai = info->second;
        if (ai.regformat) {
            comps = ai.component_count;
            switch (ai.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8: case SCE_GXM_PARAMETER_TYPE_S8: case SCE_GXM_PARAMETER_TYPE_C10: type = GL_UNSIGNED_BYTE; break;
            case SCE_GXM_PARAMETER_TYPE_U16: case SCE_GXM_PARAMETER_TYPE_S16: case SCE_GXM_PARAMETER_TYPE_F16: type = GL_UNSIGNED_SHORT; break;
            default: type = GL_UNSIGNED_INT; break;
            }
            integral = true;
            if (ai.gxm_type == SCE_GXM_PARAMETER_TYPE_C10) comps = (comps * 10 + 7) / 8;
        } else {
            switch (ai.gxm_type) {
            case SCE_GXM_PARAMETER_TYPE_U8: case SCE_GXM_PARAMETER_TYPE_S8: case SCE_GXM_PARAMETER_TYPE_U16:
            case SCE_GXM_PARAMETER_TYPE_S16: case SCE_GXM_PARAMETER_TYPE_U32: case SCE_GXM_PARAMETER_TYPE_S32: integral = true; break;
            default: break;
            }
        }
        if (a.format == SCE_GXM_ATTRIBUTE_FORMAT_UNTYPED) integral = true;
        uint32_t arrays = 1, elem = 0;
        if (comps > 4) { arrays = (comps + 3) / 4; elem = 4 * gxm::attribute_format_size((SceGxmAttributeFormat)a.format); comps = 4; }
        for (uint32_t k = 0; k < arrays; k++) {
            uint32_t loc = ai.location + k;
            if (loc >= 16) continue;
            VkFormat f = attr_format(type, comps, norm, integral, ai.is_integer ? ai.is_signed : false);
            if (format_comps(f) == 3 && !vertex_format_ok(f)) f = (VkFormat)(f + 7);   // (RGB to RGBA: the same type, one more component)
            attrs.push_back({loc, a.streamIndex, f, a.offset + k * elem});
            stream_used[a.streamIndex] = true;
        }
    }
    for (uint32_t i = 0; i < 16 && i < vp->streams.size(); i++) if (stream_used[i]) {
        const SceGxmVertexStream &s2 = vp->streams[i];
        binds.push_back({i, s2.stride, gxm::is_stream_instancing((SceGxmIndexSource)s2.indexSource) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vin.vertexBindingDescriptionCount = (uint32_t)binds.size(); vin.pVertexBindingDescriptions = binds.data();
    vin.vertexAttributeDescriptionCount = (uint32_t)attrs.size(); vin.pVertexAttributeDescriptions = attrs.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = (VkPrimitiveTopology)s.topology;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1;
    // GXM's winding as the screen shows it, y down (as Vulkan's framebuffer is)
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    VkCullModeFlags cull = 0;
    if (s.cull == 2) cull |= VK_CULL_MODE_BACK_BIT; else if (s.cull == 1) cull |= VK_CULL_MODE_FRONT_BIT;
    if (s.front_face_disabled) cull |= VK_CULL_MODE_FRONT_BIT;
    if (s.back_face_disabled) cull |= VK_CULL_MODE_BACK_BIT;
    rs.cullMode = cull;
    rs.depthBiasEnable = s.bias ? VK_TRUE : VK_FALSE;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (s.depth_kind) {
        dss.depthTestEnable = VK_TRUE; dss.depthWriteEnable = s.depth_write ? VK_TRUE : VK_FALSE; dss.depthCompareOp = (VkCompareOp)s.depth_func;
        dss.stencilTestEnable = VK_TRUE;
        VkStencilOpState *side[2] = {&dss.front, &dss.back};
        for (int k = 0; k < 2; k++) {
            side[k]->compareOp = (VkCompareOp)s.s_func[k]; side[k]->failOp = (VkStencilOp)s.s_fail[k];
            side[k]->depthFailOp = (VkStencilOp)s.s_zfail[k]; side[k]->passOp = (VkStencilOp)s.s_pass[k];
            side[k]->compareMask = side[k]->writeMask = 0xff;
        }
        dss.maxDepthBounds = 1;
    }
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = s.color_mask;
    if (s.blend_on) {
        ba.blendEnable = VK_TRUE;
        ba.colorBlendOp = (VkBlendOp)s.c_op; ba.alphaBlendOp = (VkBlendOp)s.a_op;
        ba.srcColorBlendFactor = (VkBlendFactor)s.c_src; ba.dstColorBlendFactor = (VkBlendFactor)s.c_dst;
        ba.srcAlphaBlendFactor = (VkBlendFactor)s.a_src; ba.dstAlphaBlendFactor = (VkBlendFactor)s.a_dst;
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = s.color_vk == VK_FORMAT_UNDEFINED ? 0 : 1; cb.pAttachments = &ba;   // (none: depth only)
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; ds.dynamicStateCount = 6; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vin; ci.pInputAssemblyState = &ia; ci.pViewportState = &vps;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss; ci.pColorBlendState = &cb; ci.pDynamicState = &ds;
    ci.layout = pipe_layout[layout];
    ci.renderPass = render_pass((VkFormat)s.color_vk, s.depth_kind ? 1 : 0, false);   // (compatible with the loaded / stored ones)
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r;
    { std::lock_guard<std::mutex> l(pcache_lock); r = vkCreateGraphicsPipelines(dev, pcache, 1, &ci, nullptr, &p); }
    if (r != VK_SUCCESS) { rt_log("[vk] pipeline for %08x / %08x failed: %d", j.vp.gxp, j.fp.gxp, (int)r); return VK_NULL_HANDLE; }
    std::lock_guard<std::mutex> l(pipe_lock);
    pipes_built++; pipe_secs += platform_time() - t0;
    return p;
}
static void worker_main() {
    for (;;) {
        BuildJob j;
        {
            std::unique_lock<std::mutex> l(pipe_lock);
            pipe_cv.wait(l, [] { return !jobs.empty(); });
            j = std::move(jobs.front());
            jobs.pop_front();
        }
        int layout = 0;
        VkPipeline p = build_pipeline(j, &layout);
        std::lock_guard<std::mutex> l(pipe_lock);
        Pipe &e = pipes[j.key];
        e.p = p; e.layout = layout; e.failed = !p;
    }
}
static uint64_t vertex_key(const VertexProgram *vp) {
    uint64_t h = gl::gxp_hash(vp->gxp);
    if (!vp->attributes.empty()) h = gl::fnv_full(vp->attributes.data(), vp->attributes.size() * sizeof(SceGxmVertexAttribute), h);
    return gl::fnv_full("vkv1", 4, h);
}
static uint64_t fragment_key(const FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex) {
    uint64_t h = gl::fnv_full("vkf1", 4, gl::gxp_hash(fp->gxp));
    h = gl::fnv_full(&color_format, 4, h);
    for (int i = 0; i < 16; i++) if (fp->textures_used[i]) { uint32_t f = (uint32_t)gxm::get_format(tex[i]); h = gl::fnv_full(&f, 4, h); }
    return h;
}
static const Pipe *pipeline(const Draw &d, VertexProgram *vp, FragmentProgram *fp, uint32_t color_format, bool has_depth, bool depth_only) {
    PipeState s{};
    s.vkey = vertex_key(vp);
    s.fkey = fragment_key(fp, color_format, d.textures);
    s.color_vk = depth_only ? VK_FORMAT_UNDEFINED : surface_format(color_format);
    s.depth_kind = has_depth;
    s.topology = topology(d.prim);
    s.cull = d.st.cull;
    s.front_face_disabled = d.st.front_fp_mode ? 1 : 0;
    s.back_face_disabled = d.st.two_sided ? (d.st.back_fp_mode ? 1 : 0) : s.front_face_disabled;
    const SceGxmBlendInfo &bi = fp->blend;
    s.color_mask = 0xf;
    if (fp->has_blend) {
        s.color_mask = (bi.colorMask & SCE_GXM_COLOR_MASK_R ? 1 : 0) | (bi.colorMask & SCE_GXM_COLOR_MASK_G ? 2 : 0) |
                       (bi.colorMask & SCE_GXM_COLOR_MASK_B ? 4 : 0) | (bi.colorMask & SCE_GXM_COLOR_MASK_A ? 8 : 0);
        if (bi.colorFunc || bi.alphaFunc) {
            s.blend_on = 1;
            s.c_op = blend_op(bi.colorFunc); s.a_op = blend_op(bi.alphaFunc);
            s.c_src = blend_factor(bi.colorSrc); s.c_dst = blend_factor(bi.colorDst); s.a_src = blend_factor(bi.alphaSrc); s.a_dst = blend_factor(bi.alphaDst);
        }
    }
    if (d.st.front_fp_mode && (!d.st.two_sided || d.st.back_fp_mode)) s.color_mask = 0;
    if (s.front_face_disabled && s.back_face_disabled) s.front_face_disabled = s.back_face_disabled = 0;   // (draws depth / stencil only: nothing culled)
    if (has_depth) {
        s.depth_func = compare(d.st.front_depth_func >> 22);
        s.depth_write = d.st.front_depth_write == 0;
        s.bias = (d.st.front_bias_factor || d.st.front_bias_units) ? 1 : 0;
        const StencilSide *side[2] = {&d.st.front_stencil, d.st.two_sided ? &d.st.back_stencil : &d.st.front_stencil};
        for (int k = 0; k < 2; k++) {
            s.s_func[k] = compare(side[k]->func >> 25);
            s.s_fail[k] = stencil_op(side[k]->sfail); s.s_zfail[k] = stencil_op(side[k]->zfail); s.s_pass[k] = stencil_op(side[k]->zpass);
        }
    }
    uint64_t key = gl::fnv_full(&s, sizeof s);
    std::lock_guard<std::mutex> l(pipe_lock);
    auto it = pipes.find(key);
    if (it != pipes.end()) return it->second.p ? &it->second : nullptr;
    pipes[key] = Pipe{};
    { PipeState rs = s; rs.vkey = rs.fkey = 0; slist::add("vk", vp, fp, color_format, d.textures, &rs, sizeof rs); }   // (the keys are made again from the programs)
    if (!worker_started) { worker_started = true; std::thread(worker_main).detach(); }
    BuildJob j;
    j.key = key; j.st = s; j.vp = *vp; j.fp = *fp; j.color_format = color_format;
    memcpy(j.tex, d.textures, sizeof j.tex);
    jobs.push_back(std::move(j));
    pipe_cv.notify_one();
    return nullptr;
}

/* the warm-up (gxm.cpp): a pipeline from the shader list built now; false if it was there already */
static bool warm(PipeState st, VertexProgram *vp, FragmentProgram *fp, uint32_t color_format, const SceGxmTexture *tex) {
    st.vkey = vertex_key(vp);
    st.fkey = fragment_key(fp, color_format, tex);
    uint64_t key = gl::fnv_full(&st, sizeof st);
    { std::lock_guard<std::mutex> l(pipe_lock); if (pipes.count(key)) return false; }
    BuildJob j;
    j.key = key; j.st = st; j.vp = *vp; j.fp = *fp; j.color_format = color_format;
    memcpy(j.tex, tex, sizeof j.tex);
    int layout = 0;
    VkPipeline p = build_pipeline(j, &layout);
    std::lock_guard<std::mutex> l(pipe_lock);
    Pipe &e = pipes[key];
    e.p = p; e.layout = layout; e.failed = !p;
    return true;
}
/* the warm-up's progress: a bar across the middle of the screen */
static void progress(float frac) {
    if (!init()) return;
    begin();
    Frame &f = cur();
    uint32_t idx = 0;
    VkFramebuffer fb = off_fb;
    bool shown = false;
    if (!headless && swapchain && !swapchain_bad) {
        VkResult r = p_vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &idx);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) { fb = sc_fbs[idx]; shown = true; } else swapchain_bad = true;
    }
    if (shown || headless) {
        VkClearValue cv{}; cv.color.float32[3] = 1;
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = present_pass; bi.framebuffer = fb; bi.renderArea = {{0, 0}, sc_extent}; bi.clearValueCount = 1; bi.pClearValues = &cv;
        vkCmdBeginRenderPass(f.cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        int sw_ = (int)sc_extent.width, sh_ = (int)sc_extent.height;
        int bw = sw_ * 6 / 10, bh = std::max(8, sh_ / 60), x = (sw_ - bw) / 2, y = sh_ / 2 - bh / 2;
        VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        ca.clearValue.color = {{0.22f, 0.22f, 0.22f, 1}};
        VkClearRect rect{{{x, y}, {(uint32_t)bw, (uint32_t)bh}}, 0, 1};
        vkCmdClearAttachments(f.cb, 1, &ca, 1, &rect);
        uint32_t fw = (uint32_t)(bw * std::clamp(frac, 0.0f, 1.0f));
        if (fw) {
            ca.clearValue.color = {{0.9f, 0.9f, 0.9f, 1}};
            rect.rect.extent.width = fw;
            vkCmdClearAttachments(f.cb, 1, &ca, 1, &rect);
        }
        vkCmdEndRenderPass(f.cb);
    }
    if (f.qp) vkCmdWriteTimestamp(f.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.qp, 1);
    vkEndCommandBuffer(f.cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    si.commandBufferCount = 1; si.pCommandBuffers = &f.cb;
    if (shown) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f.acquired; si.pWaitDstStageMask = &ws; si.signalSemaphoreCount = 1; si.pSignalSemaphores = &f.rendered; }
    VKR(vkQueueSubmit(queue, 1, &si, f.fence));
    f.submitted = true;
    recording = false;
    if (shown) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &f.rendered; pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &idx;
        if (p_vkQueuePresentKHR(queue, &pi) == VK_ERROR_OUT_OF_DATE_KHR) swapchain_bad = true;
    }
    if (platform_frame() == 2 || (swapchain_bad && !headless)) new_window();
    fi = (fi + 1) % FRAMES;
}

// ------------------------------------------------------------------ scenes
struct DrawOffs { VkDeviceSize vi, fi, ub[2], stream[16], idx; };
static void run_scene(Scene &sc) {
    if (!init()) return;
    begin();
    Frame &f = cur();
    if (!dummy.img) {
        dummy = make_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        transition(dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black{}; black.float32[3] = 1;
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cb, dummy.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
        transition(dummy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    gl::stat_scenes++;
    if (gl::gxm_log) rt_log("[gxm] scene: surface %08x %ux%u format %08x, depth %08x, %zu draws", sc.color.data, sc.color.width, sc.color.height,
                        sc.color.colorFormat, sc.has_ds ? sc.ds.depth_data : 0, sc.draws.size());
    const bool depth_only = !sc.color.data && sc.has_ds && !sc.ds.disabled() && sc.ds.depth_data && sc.rt_w && sc.rt_h &&
                            depth_format != VK_FORMAT_UNDEFINED;
    if (!depth_only && (!sc.color.data || !sc.color.width || !sc.color.height)) return;
    Surface *sp = depth_only ? nullptr : &surface(sc.color);
    const bool has_depth = sc.has_ds && !sc.ds.disabled() && depth_format != VK_FORMAT_UNDEFINED;
    const uint32_t daddr = has_depth ? (sc.ds.depth_data ? sc.ds.depth_data : sc.ds.stencil_data ? sc.ds.stencil_data : 1) : 0;
    ShadowDepth *shadow = depth_only ? &shadow_depth(sc.ds.depth_data, sc.rt_w, sc.rt_h) : nullptr;
    Image *dimg = depth_only ? &shadow->im : has_depth ? depth_image(daddr, sc.color.width, sc.color.height) : nullptr;
    const uint32_t tw = depth_only ? sc.rt_w : sp->im.w, th = depth_only ? sc.rt_h : sp->im.h;
    gl::cur_color = sc.color;
    if (depth_only) { gl::cur_color.width = sc.rt_w; gl::cur_color.height = sc.rt_h; }

    // before the pass: each draw's pipeline, textures (uploads and copies) and data
    struct Ready { const Pipe *pipe; VkDescriptorSet vset, fset; DrawOffs o; };
    std::vector<Ready> rd(sc.draws.size());
    static bool nodraw = getenv("VITA_GXM_NODRAW") != nullptr;
    for (size_t i = 0; i < sc.draws.size() && !nodraw; i++) {
        const Draw &d = sc.draws[i];
        Ready &r = rd[i];
        r.pipe = nullptr;
        gl::stat_draws++;
        VertexProgram *vp = vp_of(d.st.vp);
        FragmentProgram *fp = fp_of(d.st.fp);
        if (!vp || !fp) continue;
        r.pipe = pipeline(d, vp, fp, sc.color.colorFormat, has_depth, depth_only);
        if (!r.pipe) continue;
        // textures: fragment units in set 3, vertex units in set 2
        VkDescriptorImageInfo img[32]; VkWriteDescriptorSet w[32]; int nw = 0;
        r.vset = alloc_set(vtex_layout); r.fset = alloc_set(ftex_layout);
        for (int k = 0; k < 16; k++) {
            if (d.frag_tex[k]) { img[nw] = texture_info(d.textures[k], sc.color.data); w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w[nw].dstSet = r.fset; w[nw].dstBinding = k;
                w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[nw].pImageInfo = &img[nw]; nw++; }
            if (d.vert_tex[k]) { img[nw] = texture_info(d.textures[16 + k], sc.color.data); w[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w[nw].dstSet = r.vset; w[nw].dstBinding = k;
                w[nw].descriptorCount = 1; w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[nw].pImageInfo = &img[nw]; nw++; }
        }
        if (nw) vkUpdateDescriptorSets(dev, nw, w, 0, nullptr);
        // data
        shader::RenderVertUniformBlock vi; shader::RenderFragUniformBlock fi;
        gl::make_info(d, vi, fi);
        r.o.vi = ring_put(&vi, sizeof vi);
        r.o.fi = ring_put(&fi, sizeof fi);
        r.o.ub[0] = ring_put(d.vert_ub.data(), d.vert_ub.size(), 16);
        r.o.ub[1] = ring_put(d.frag_ub.data(), d.frag_ub.size(), 16);
        for (int k = 0; k < 16; k++) r.o.stream[k] = d.streams[k].empty() ? 0 : ring_put(d.streams[k].data(), d.streams[k].size(), 16);
        r.o.idx = ring_put(d.indices.data(), d.indices.size(), 4);
        bool lost = r.o.vi == VK_WHOLE_SIZE || r.o.fi == VK_WHOLE_SIZE || r.o.ub[0] == VK_WHOLE_SIZE || r.o.ub[1] == VK_WHOLE_SIZE || r.o.idx == VK_WHOLE_SIZE;
        for (int k = 0; k < 16; k++) if (r.o.stream[k] == VK_WHOLE_SIZE) lost = true;
        if (lost) r.pipe = nullptr;
    }

    // the pass
    const int dkind = !has_depth ? 0 : sc.ds.force_load ? 2 : 1;
    VkRenderPass rp = render_pass(depth_only ? VK_FORMAT_UNDEFINED : sp->im.fmt, dkind, has_depth && sc.ds.force_store);
    VkFramebuffer fb;
    if (depth_only) {
        if (!shadow->fb) {
            VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            ci.renderPass = rp; ci.attachmentCount = 1; ci.pAttachments = &shadow->im.view; ci.width = tw; ci.height = th; ci.layers = 1;
            VKR(vkCreateFramebuffer(dev, &ci, nullptr, &shadow->fb));
        }
        fb = shadow->fb;
    } else fb = framebuffer(rp, sp->im, dimg);
    uint32_t scene_q = prof_mode == 1 ? prof_begin(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) : UINT32_MAX;
    VkClearValue clear[2] = {};
    clear[1].depthStencil = {std::clamp(sc.ds.background_depth, 0.0f, 1.0f), (uint32_t)sc.ds.stencil};
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = rp; bi.framebuffer = fb; bi.renderArea = {{0, 0}, {tw, th}};
    if (depth_only) clear[0] = clear[1];
    bi.clearValueCount = depth_only ? 1 : has_depth ? 2 : 1; bi.pClearValues = clear;
    vkCmdBeginRenderPass(f.cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    VkPipeline last = VK_NULL_HANDLE;
    for (size_t i = 0; i < sc.draws.size(); i++) {
        const Draw &d = sc.draws[i];
        const Ready &r = rd[i];
        if (!r.pipe) continue;
        gl::stat_drawn++;
        if (r.pipe->p != last) { vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r.pipe->p); last = r.pipe->p; }
        uint32_t dyn[4] = {(uint32_t)r.o.vi, (uint32_t)r.o.fi, (uint32_t)r.o.ub[0], (uint32_t)r.o.ub[1]};
        VkDescriptorSet sets[4] = {f.set0[r.pipe->layout], VK_NULL_HANDLE, r.vset, r.fset};
        vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout[r.pipe->layout], 0, 1, &sets[0], 4, dyn);
        vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout[r.pipe->layout], 2, 2, &sets[2], 0, nullptr);
        VkBuffer bufs[16]; VkDeviceSize offs[16];
        for (int k = 0; k < 16; k++) { bufs[k] = f.ring.buf; offs[k] = r.o.stream[k]; }
        vkCmdBindVertexBuffers(f.cb, 0, 16, bufs, offs);
        vkCmdBindIndexBuffer(f.cb, f.ring.buf, r.o.idx, d.index_type == SCE_GXM_INDEX_FORMAT_U32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        // viewport: GXM's (offset, scale) as is, y down like Vulkan's (a negative height flips); depth already in [0, 1]
        VkViewport v;
        if (d.st.viewport_enabled) {
            v.x = d.st.vp_off[0] - d.st.vp_scale[0]; v.width = 2 * d.st.vp_scale[0];
            v.y = d.st.vp_off[1] - d.st.vp_scale[1]; v.height = 2 * d.st.vp_scale[1];
            if (v.width < 0) { v.x += v.width; v.width = -v.width; }
        } else { v.x = 0; v.y = 0; v.width = (float)tw; v.height = (float)th; }
        v.minDepth = 0; v.maxDepth = 1;
        vkCmdSetViewport(f.cb, 0, 1, &v);
        VkRect2D sc2{{0, 0}, {tw, th}};
        if (d.st.clip_mode == SCE_GXM_REGION_CLIP_OUTSIDE) {
            int32_t x0 = std::min<int32_t>(d.st.clip_xmin, tw), y0 = std::min<int32_t>(d.st.clip_ymin, th);
            int32_t x1 = std::min<int32_t>(d.st.clip_xmax + 1, tw), y1 = std::min<int32_t>(d.st.clip_ymax + 1, th);
            sc2 = {{x0, y0}, {(uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0)}};
        } else if (d.st.clip_mode == SCE_GXM_REGION_CLIP_ALL) sc2 = {{0, 0}, {0, 0}};
        vkCmdSetScissor(f.cb, 0, 1, &sc2);
        vkCmdSetDepthBias(f.cb, (float)d.st.front_bias_units, 0, (float)d.st.front_bias_factor);
        const StencilSide &fs = d.st.front_stencil, &bs = d.st.two_sided ? d.st.back_stencil : d.st.front_stencil;
        vkCmdSetStencilCompareMask(f.cb, VK_STENCIL_FACE_FRONT_BIT, fs.cmask); vkCmdSetStencilCompareMask(f.cb, VK_STENCIL_FACE_BACK_BIT, bs.cmask);
        vkCmdSetStencilWriteMask(f.cb, VK_STENCIL_FACE_FRONT_BIT, fs.wmask); vkCmdSetStencilWriteMask(f.cb, VK_STENCIL_FACE_BACK_BIT, bs.wmask);
        vkCmdSetStencilReference(f.cb, VK_STENCIL_FACE_FRONT_BIT, fs.ref); vkCmdSetStencilReference(f.cb, VK_STENCIL_FACE_BACK_BIT, bs.ref);
        uint32_t q = prof_mode == 2 ? prof_begin(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) : UINT32_MAX;
        vkCmdDrawIndexed(f.cb, d.index_count, std::max(1u, d.instances), 0, 0, 0);
        if (q != UINT32_MAX) {
            VertexProgram *vp = vp_of(d.st.vp); FragmentProgram *fp = fp_of(d.st.fp);
            char w[200]; snprintf(w, sizeof w, "draw on %ux%u: vertex %08x fragment %08x, %u indices x%u", tw, th, vp ? vp->gxp : 0, fp ? fp->gxp : 0, d.index_count, d.instances);
            prof_end(q, w);
        }
    }
    vkCmdEndRenderPass(f.cb);
    if (scene_q != UINT32_MAX) {
        char w[160]; snprintf(w, sizeof w, "scene %08x %ux%u format %08x, %zu draws%s", sc.color.data, sc.color.width, sc.color.height,
                              sc.color.colorFormat, sc.draws.size(), has_depth ? ", depth" : "");
        prof_end(scene_q, w);
    }
    if (sp) sp->version++;
}

// ------------------------------------------------------------------ showing a frame
static Image mem_img;   // a frame buffer the game wrote itself
static void shot(const Image &im);
static void present(uint32_t base, uint32_t pitch, uint32_t fmt, uint32_t w, uint32_t h) {
    (void)fmt;
    if (!init()) { platform_frame(); return; }
    begin();
    Frame &f = cur();
    if (gl::gxm_log) rt_log("[gxm] present %08x %ux%u (pitch %u): %s; %d scenes, %d of %d draws drawn", base, w, h, pitch,
                        surfaces.count(base) ? "a render target" : "memory", gl::stat_scenes, gl::stat_drawn, gl::stat_draws);
    gl::stat_scenes = gl::stat_draws = gl::stat_drawn = 0;
    VkImageView src;
    auto it = surfaces.find(base);
    if (it != surfaces.end() && it->second.im.img) src = it->second.im.view;
    else {
        if (!mem_img.img || mem_img.w != w || mem_img.h != h) {
            destroy_image_later(mem_img);
            mem_img = make_image(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        Decoded d; d.fmt = VK_FORMAT_R8G8B8A8_UNORM; d.bpp = 4; d.stride = pitch;
        d.px.assign(M + base, M + base + (size_t)pitch * h * 4);
        upload(mem_img, d);
        src = mem_img.view;
    }
    // the screen
    double t0 = platform_time();
    uint32_t idx = 0;
    VkFramebuffer fb = off_fb;
    bool shown = false;
    if (!headless && swapchain && !swapchain_bad) {
        VkResult r = p_vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &idx);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) { fb = sc_fbs[idx]; shown = true; }   // (suboptimal: see below)
        else { swapchain_bad = true; rt_log("[vk] acquiring the screen: %d", (int)r); }
    }
    wait_secs += platform_time() - t0;
    if (shown || headless) {
        VkDescriptorSet set = alloc_set(blit_set_layout);
        VkDescriptorImageInfo ii{sampler_cache(VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE),
                                 src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = set; wr.dstBinding = 0; wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
        VkClearValue cv{}; cv.color.float32[3] = 1;
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = present_pass; bi.framebuffer = fb; bi.renderArea = {{0, 0}, sc_extent}; bi.clearValueCount = 1; bi.pClearValues = &cv;
        vkCmdBeginRenderPass(f.cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        if (!blit_pipe) make_blit_pipeline();
        vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, blit_pipe);
        vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, blit_layout, 0, 1, &set, 0, nullptr);
        // letterboxed to the Vita's 16:9
        int sw_ = (int)sc_extent.width, sh_ = (int)sc_extent.height;
        int vw = sw_, vh = sw_ * 544 / 960;
        if (vh > sh_) { vh = sh_; vw = sh_ * 960 / 544; }
        VkViewport v{(float)(sw_ - vw) / 2, (float)(sh_ - vh) / 2, (float)vw, (float)vh, 0, 1};
        VkRect2D sc{{0, 0}, sc_extent};
        vkCmdSetViewport(f.cb, 0, 1, &v); vkCmdSetScissor(f.cb, 0, 1, &sc);
        float rect[4] = {-1, -1, 1, 1};
        vkCmdPushConstants(f.cb, blit_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rect);
        vkCmdDraw(f.cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(f.cb);
    }
    if (f.qp) vkCmdWriteTimestamp(f.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.qp, 1);
    vkEndCommandBuffer(f.cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    si.commandBufferCount = 1; si.pCommandBuffers = &f.cb;
    if (shown) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f.acquired; si.pWaitDstStageMask = &ws; si.signalSemaphoreCount = 1; si.pSignalSemaphores = &f.rendered; }
    VKR(vkQueueSubmit(queue, 1, &si, f.fence));
    f.submitted = true;
    recording = false;
    t0 = platform_time();
    if (shown) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &f.rendered; pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &idx;
        VkResult r = p_vkQueuePresentKHR(queue, &pi);
        // only a swapchain that can't be shown any more is made again. "Suboptimal" comes every frame on a phone
        // turned from its natural way up (the system turns the picture): making it again each frame stalled the GPU
        if (r == VK_ERROR_OUT_OF_DATE_KHR) swapchain_bad = true;
    }
    if (headless) shot(off_img);
    int pf = platform_frame();
    wait_secs += platform_time() - t0;
    if (pf == 2 || (swapchain_bad && !headless)) new_window();
    perf_shaders += pipes_built; perf_shader_secs += pipe_secs; pipes_built = 0; pipe_secs = 0;
    static double saved_at = platform_time();
    if (platform_time() - saved_at > 10) { save_pipeline_cache(); saved_at = platform_time(); }
    perf_frame(wait_secs);
    wait_secs = 0;
    if (prof_request) { prof_mode = prof_request; prof_request = 0; } else prof_mode = 0;
    fi = (fi + 1) % FRAMES;
    frame_no++;
    gl::frame_no = frame_no;
}

// VITA_SHOTS on the desktop: the frame read back (waits for it)
static void shot(const Image &im) {
    static const char *dir = getenv("VITA_SHOTS");
    static int every = getenv("VITA_SHOT_EVERY") ? atoi(getenv("VITA_SHOT_EVERY")) : 30;
    static int n;
    if (!dir || (n++ % (every > 0 ? every : 30))) return;
    vkQueueWaitIdle(queue);
    Buffer b = make_buffer((VkDeviceSize)im.w * im.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ai.commandPool = cur().pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
    VkCommandBuffer cb; VKR(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; vkBeginCommandBuffer(cb, &bi);
    VkBufferImageCopy c{}; c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; c.imageExtent = {im.w, im.h, 1};
    vkCmdCopyImageToBuffer(cb, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buf, 1, &c);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    char path[1100]; snprintf(path, sizeof path, "%s/frame_%05d.ppm", dir, n - 1);
    if (FILE *fp = fopen(path, "wb")) {
        fprintf(fp, "P6\n%u %u\n255\n", im.w, im.h);
        for (size_t i = 0; i < (size_t)im.w * im.h; i++) fwrite(b.map + i * 4, 1, 3, fp);
        fclose(fp);
    }
    vkFreeCommandBuffers(dev, cur().pool, 1, &cb);
    free_buffer(b);
}

} // namespace vkr
