// The same headset for games that draw with Vulkan: their pictures, and showing them on the phone's screen with the
// game's own device and queue (OpenXR lets a runtime use the queue while the game is in the calls that come here).
// The camera's picture of the room isn't done here: such a game gets the sky.

#include "spirv.inc"

struct VkCalls {
    void *lib = nullptr; PFN_vkGetInstanceProcAddr instance = nullptr;
#define VK_INSTANCE_CALLS(X) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceFormatProperties) X(GetDeviceProcAddr) X(GetPhysicalDeviceSurfaceSupportKHR) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) X(DestroySurfaceKHR)
#define VK_DEVICE_CALLS(X) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) \
    X(CreateSampler) X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) X(CreateRenderPass) X(DestroyRenderPass) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateFence) X(DestroyFence) \
    X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit) X(CmdPipelineBarrier) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdPushConstants) X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR)
#define D(n) PFN_vk##n n = nullptr;
    VK_INSTANCE_CALLS(D) VK_DEVICE_CALLS(D)
#undef D
    bool open() {
        if (instance) return true;
#ifdef __ANDROID__
        lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#else
        lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
        if (lib) instance = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
        return instance != nullptr;
    }
    /** False when the game's Vulkan lacks something needed to show a picture. */
    bool load(VkInstance i, VkDevice d) {
        if (!open()) return false;
        const char *missing = nullptr;
#define L(n) n = (PFN_vk##n)instance(i, "vk" #n); if (!n) missing = "vk" #n;
        VK_INSTANCE_CALLS(L)
#undef L
        if (!GetDeviceProcAddr) { LOG("this Vulkan can't be used: no vkGetDeviceProcAddr"); return false; }
#define L(n) n = (PFN_vk##n)GetDeviceProcAddr(d, "vk" #n); if (!n) missing = "vk" #n;
        VK_DEVICE_CALLS(L)
#undef L
        if (missing) LOG("the game's Vulkan has no %s", missing);
        return !missing;
    }
} vk;

/** A game's swapchain: its pictures, and what's needed to read them. */
struct VkPics {
    std::vector<VkImage> image; std::vector<VkDeviceMemory> memory; std::vector<VkImageView> view; std::vector<VkDescriptorSet> set; std::vector<bool> ready;
    VkDescriptorPool pool = VK_NULL_HANDLE; VkImageAspectFlags aspect = 0; VkImageLayout home = VK_IMAGE_LAYOUT_UNDEFINED;   // home: the layout a game gets and gives them back in
};

struct VkShow {
    static constexpr int FLYING = 2;                      // pictures being drawn at once
    struct Flight { VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cmd = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; VkSemaphore got = VK_NULL_HANDLE; };
    struct Target { VkImage image; VkImageView view; VkFramebuffer frame; VkSemaphore drawn; };
    VkInstance instance = VK_NULL_HANDLE; VkPhysicalDevice gpu = VK_NULL_HANDLE; VkDevice device = VK_NULL_HANDLE; VkQueue queue = VK_NULL_HANDLE; uint32_t family = 0;
    Flight flight[FLYING]; int turn = 0; uint64_t count = 0;
    std::deque<std::pair<uint64_t, std::unique_ptr<VkPics>>> retired;    // given up by the game, maybe still being drawn from
    VkSampler sampler = VK_NULL_HANDLE; VkDescriptorSetLayout setLayout = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE; VkFormat format = VK_FORMAT_UNDEFINED; VkPipeline pipe[4] = {};      // opaque, blended, blended by plain alpha, sky
    VkSurfaceKHR surface = VK_NULL_HANDLE; VkSwapchainKHR chain = VK_NULL_HANDLE; std::vector<Target> target; VkExtent2D size{}; int serial = -1; bool lost = false;
    struct Push { float at[16], part[4], more[4]; };

    static bool good(VkResult r, const char *what) { if (r < 0) LOG("Vulkan: %s failed (%d)", what, r); return r >= 0; }

    bool start(const XrGraphicsBindingVulkanKHR &b) {
        instance = b.instance; gpu = b.physicalDevice; device = b.device; family = b.queueFamilyIndex;
        if (!vk.load(instance, device)) return false;
        vk.GetDeviceQueue(device, family, b.queueIndex, &queue);
        VkSamplerCreateInfo s{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; s.magFilter = s.minFilter = VK_FILTER_LINEAR; s.addressModeU = s.addressModeV = s.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        bool ok = good(vk.CreateSampler(device, &s, nullptr, &sampler), "making a sampler");
        VkDescriptorSetLayoutBinding at{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &sampler};
        VkDescriptorSetLayoutCreateInfo l{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; l.bindingCount = 1; l.pBindings = &at;
        ok = ok && good(vk.CreateDescriptorSetLayout(device, &l, nullptr, &setLayout), "making a layout");
        VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo p{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; p.setLayoutCount = 1; p.pSetLayouts = &setLayout; p.pushConstantRangeCount = 1; p.pPushConstantRanges = &range;
        ok = ok && good(vk.CreatePipelineLayout(device, &p, nullptr, &layout), "making a pipeline layout");
        for (Flight &f : flight) {
            VkCommandPoolCreateInfo c{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; c.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; c.queueFamilyIndex = family;
            ok = ok && good(vk.CreateCommandPool(device, &c, nullptr, &f.pool), "making a command pool");
            VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, f.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            ok = ok && good(vk.AllocateCommandBuffers(device, &a, &f.cmd), "making a command buffer");
            VkFenceCreateInfo n{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; n.flags = VK_FENCE_CREATE_SIGNALED_BIT; ok = ok && good(vk.CreateFence(device, &n, nullptr, &f.fence), "making a fence");
            VkSemaphoreCreateInfo m{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; ok = ok && good(vk.CreateSemaphore(device, &m, nullptr, &f.got), "making a semaphore");
        }
        return ok;
    }
    /** windowLock held, and nothing of the game's drawing any more. */
    void stop() {
        if (!device) return;
        if (vk.DeviceWaitIdle) vk.DeviceWaitIdle(device);
        while (!retired.empty()) { free(*retired.front().second); retired.pop_front(); }
        dropWindow();
        for (VkPipeline &p : pipe) if (p) vk.DestroyPipeline(device, p, nullptr);
        if (pass) vk.DestroyRenderPass(device, pass, nullptr);
        for (Flight &f : flight) { if (f.got) vk.DestroySemaphore(device, f.got, nullptr); if (f.fence) vk.DestroyFence(device, f.fence, nullptr); if (f.pool) vk.DestroyCommandPool(device, f.pool, nullptr); }
        if (layout) vk.DestroyPipelineLayout(device, layout, nullptr);
        if (setLayout) vk.DestroyDescriptorSetLayout(device, setLayout, nullptr);
        if (sampler) vk.DestroySampler(device, sampler, nullptr);
        *this = VkShow();
    }

    // -------------------------------------------------------- the game's pictures
    std::unique_ptr<VkPics> make(const XrSwapchainCreateInfo &i, int n) {
        auto p = std::make_unique<VkPics>(); VkFormat f = (VkFormat)i.format; bool depth = i.usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, ok = true;
        bool stencil = f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
        p->aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
        p->home = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkImageCreateInfo c{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; c.imageType = VK_IMAGE_TYPE_2D; c.format = f; c.extent = {i.width, i.height, 1}; c.mipLevels = std::max(1u, i.mipCount); c.arrayLayers = i.arraySize;
        c.samples = VK_SAMPLE_COUNT_1_BIT; c.tiling = VK_IMAGE_TILING_OPTIMAL; c.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) c.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) c.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) c.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_INPUT_ATTACHMENT_BIT_KHR) c.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        if (i.usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT) c.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        VkPhysicalDeviceMemoryProperties kinds; vk.GetPhysicalDeviceMemoryProperties(gpu, &kinds);
        for (int k = 0; ok && k < n; ++k) {
            VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; VkMemoryRequirements need;
            if (!(ok = good(vk.CreateImage(device, &c, nullptr, &image), "making a picture"))) break;
            p->image.push_back(image); p->ready.push_back(false);
            vk.GetImageMemoryRequirements(device, image, &need);
            uint32_t kind = 0; while (kind < kinds.memoryTypeCount && !(need.memoryTypeBits >> kind & 1 && kinds.memoryTypes[kind].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) ++kind;
            VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = need.size; a.memoryTypeIndex = kind;
            if (!(ok = kind < kinds.memoryTypeCount && good(vk.AllocateMemory(device, &a, nullptr, &memory), "finding memory for a picture"))) break;
            p->memory.push_back(memory);
            ok = good(vk.BindImageMemory(device, image, memory, 0), "giving a picture its memory");
        }
        if (ok && !depth) {
            VkDescriptorPoolSize each{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (uint32_t)n}; VkDescriptorPoolCreateInfo d{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; d.maxSets = n; d.poolSizeCount = 1; d.pPoolSizes = &each;
            ok = good(vk.CreateDescriptorPool(device, &d, nullptr, &p->pool), "making a descriptor pool");
            for (int k = 0; ok && k < n; ++k) {
                VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; v.image = p->image[k]; v.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; v.format = f; v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, i.arraySize};
                VkImageView view = VK_NULL_HANDLE; if (!(ok = good(vk.CreateImageView(device, &v, nullptr, &view), "looking at a picture"))) break;
                p->view.push_back(view);
                VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, p->pool, 1, &setLayout}; VkDescriptorSet set = VK_NULL_HANDLE;
                if (!(ok = good(vk.AllocateDescriptorSets(device, &a, &set), "making a descriptor"))) break;
                p->set.push_back(set);
                VkDescriptorImageInfo im{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; w.dstSet = set; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &im;
                vk.UpdateDescriptorSets(device, 1, &w, 0, nullptr);
            }
        }
        if (!ok) { free(*p); return nullptr; }
        return p;
    }
    void free(VkPics &p) {
        if (p.pool) vk.DestroyDescriptorPool(device, p.pool, nullptr);
        for (VkImageView v : p.view) vk.DestroyImageView(device, v, nullptr);
        for (VkImage i : p.image) vk.DestroyImage(device, i, nullptr);
        for (VkDeviceMemory m : p.memory) vk.FreeMemory(device, m, nullptr);
        p = VkPics();
    }
    void retire(std::unique_ptr<VkPics> p) { if (device && p) retired.push_back({count, std::move(p)}); }
    static void turnTo(VkCommandBuffer c, VkImage i, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags after, VkAccessFlags done, VkPipelineStageFlags before, VkAccessFlags next) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b.oldLayout = from; b.newLayout = to; b.srcAccessMask = done; b.dstAccessMask = next; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = i; b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}; vk.CmdPipelineBarrier(c, after, before, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    /** The next set of things to draw with, once the picture they last drew is done. */
    Flight *take() {
        Flight &f = flight[turn];
        VkResult r = vk.WaitForFences(device, 1, &f.fence, VK_TRUE, 1000000000);
        if (r != VK_SUCCESS) { if (!lost) LOG("Vulkan: the last picture never finished (%d)", r); lost = true; return nullptr; }
        lost = false; turn = (turn + 1) % FLYING;
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        return good(vk.BeginCommandBuffer(f.cmd, &b), "starting to draw") ? &f : nullptr;
    }
    bool send(Flight &f, VkSemaphore wait, VkSemaphore tell) {
        if (!good(vk.EndCommandBuffer(f.cmd), "drawing")) return false;
        VkPipelineStageFlags at = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO}; s.commandBufferCount = 1; s.pCommandBuffers = &f.cmd;
        if (wait) s.waitSemaphoreCount = 1, s.pWaitSemaphores = &wait, s.pWaitDstStageMask = &at;
        if (tell) s.signalSemaphoreCount = 1, s.pSignalSemaphores = &tell;
        vk.ResetFences(device, 1, &f.fence);
        if (good(vk.QueueSubmit(queue, 1, &s, f.fence), "handing over a picture")) return true;
        vk.DestroyFence(device, f.fence, nullptr); VkFenceCreateInfo n{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; n.flags = VK_FENCE_CREATE_SIGNALED_BIT; vk.CreateFence(device, &n, nullptr, &f.fence);   // it would never be signalled
        return false;
    }
    /** A game is promised its pictures in their usual layout from the first time it gets them. */
    void ready(VkPics &p, uint32_t k) {
        if (p.ready[k]) return;
        Flight *f = take(); if (!f) return;
        turnTo(f->cmd, p.image[k], p.aspect, VK_IMAGE_LAYOUT_UNDEFINED, p.home, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        p.ready[k] = send(*f, VK_NULL_HANDLE, VK_NULL_HANDLE);
    }

    // -------------------------------------------------------- the phone's screen
    void dropChain() {
        if (!chain) return;
        vk.DeviceWaitIdle(device);
        for (Target &t : target) { vk.DestroyFramebuffer(device, t.frame, nullptr); vk.DestroyImageView(device, t.view, nullptr); vk.DestroySemaphore(device, t.drawn, nullptr); }
        target.clear(); vk.DestroySwapchainKHR(device, chain, nullptr); chain = VK_NULL_HANDLE;
    }
    void dropWindow() { dropChain(); if (surface) vk.DestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }
    VkSurfaceKHR surfaceOn(ANativeWindow *w) {
        VkSurfaceKHR s = VK_NULL_HANDLE;
#ifdef __ANDROID__
        auto make = (PFN_vkCreateAndroidSurfaceKHR)vk.instance(instance, "vkCreateAndroidSurfaceKHR"); VkAndroidSurfaceCreateInfoKHR c{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR}; c.window = w;
#else
        (void)w; auto make = (PFN_vkCreateHeadlessSurfaceEXT)vk.instance(instance, "vkCreateHeadlessSurfaceEXT"); VkHeadlessSurfaceCreateInfoEXT c{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
#endif
        if (!make) { LOG("Vulkan: there's no way to draw on the screen"); return s; }
        if (!good(make(instance, &c, nullptr, &s), "taking the screen")) return VK_NULL_HANDLE;
        VkBool32 can = VK_FALSE; vk.GetPhysicalDeviceSurfaceSupportKHR(gpu, family, s, &can);
        if (!can) LOG("Vulkan: the game's queue can't show pictures");
        return s;
    }
    bool makePass(VkFormat f) {
        if (pass && f == format) return true;
        for (VkPipeline &p : pipe) if (p) vk.DestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
        if (pass) vk.DestroyRenderPass(device, pass, nullptr), pass = VK_NULL_HANDLE;
        format = f;
        VkAttachmentDescription a{}; a.format = f; a.samples = VK_SAMPLE_COUNT_1_BIT; a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE; a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference to{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}; VkSubpassDescription s{}; s.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; s.colorAttachmentCount = 1; s.pColorAttachments = &to;
        VkSubpassDependency d{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
        VkRenderPassCreateInfo r{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; r.attachmentCount = 1; r.pAttachments = &a; r.subpassCount = 1; r.pSubpasses = &s; r.dependencyCount = 1; r.pDependencies = &d;
        if (!good(vk.CreateRenderPass(device, &r, nullptr, &pass), "making a render pass")) return false;
        bool ok = true;
        for (int k = 0; ok && k < 4; ++k) ok = makePipe(k);
        return ok;
    }
    bool makePipe(int k) {
        VkShaderModule m[2] = {}; VkShaderModuleCreateInfo c[2] = {{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}, {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}}; bool sky = k == 3, ok = true;
        c[0].codeSize = sky ? sizeof SPV_sky_vert : sizeof SPV_quad_vert; c[0].pCode = sky ? SPV_sky_vert : SPV_quad_vert; c[1].codeSize = sky ? sizeof SPV_sky_frag : sizeof SPV_quad_frag; c[1].pCode = sky ? SPV_sky_frag : SPV_quad_frag;
        for (int i = 0; i < 2; ++i) ok = ok && good(vk.CreateShaderModule(device, &c[i], nullptr, &m[i]), "reading a shader");
        VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, m[0], "main"}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, m[1], "main"}};
        VkPipelineVertexInputStateCreateInfo in{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        VkPipelineViewportStateCreateInfo v{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; v.viewportCount = v.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo r{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; r.cullMode = VK_CULL_MODE_NONE; r.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState b{}; b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;   // the screen stays solid
        b.blendEnable = k == 1 || k == 2; b.srcColorBlendFactor = k == 2 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE; b.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; bs.attachmentCount = 1; bs.pAttachments = &b;
        const VkDynamicState dyn[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR}; VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; g.stageCount = 2; g.pStages = st; g.pVertexInputState = &in; g.pInputAssemblyState = &ia; g.pViewportState = &v; g.pRasterizationState = &r; g.pMultisampleState = &ms; g.pColorBlendState = &bs; g.pDynamicState = &ds; g.layout = layout; g.renderPass = pass;
        ok = ok && good(vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &g, nullptr, &pipe[k]), "making a pipeline");
        for (VkShaderModule x : m) if (x) vk.DestroyShaderModule(device, x, nullptr);
        return ok;
    }
    bool makeChain(ANativeWindow *w) {
        dropChain();
        VkSurfaceCapabilitiesKHR can; if (!good(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &can), "asking about the screen")) return false;
        size = can.currentExtent;
#ifdef __ANDROID__
        if (size.width == ~0u) size = {(uint32_t)std::max(1, ANativeWindow_getWidth(w)), (uint32_t)std::max(1, ANativeWindow_getHeight(w))};
#else
        size = {(uint32_t)((const int *)w)[0], (uint32_t)((const int *)w)[1]};
#endif
        if (!size.width || !size.height) return false;
        uint32_t n = 0; vk.GetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, nullptr); std::vector<VkSurfaceFormatKHR> f(n); vk.GetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, f.data());
        if (!n) { LOG("Vulkan: the screen takes no kind of picture"); return false; }
        VkSurfaceFormatKHR pick = f[0]; bool found = false;
        for (VkFormat want : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) for (auto &x : f) if (!found && x.format == want && x.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) pick = x, found = true;
        vk.GetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, nullptr); std::vector<VkPresentModeKHR> modes(n); vk.GetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, modes.data());
        VkSwapchainCreateInfoKHR c{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR}; c.surface = surface; c.imageFormat = pick.format; c.imageColorSpace = pick.colorSpace; c.imageExtent = size; c.imageArrayLayers = 1; c.clipped = VK_TRUE;
        c.minImageCount = std::max(3u, can.minImageCount + 1); if (can.maxImageCount) c.minImageCount = std::min(c.minImageCount, can.maxImageCount);
        c.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
#ifndef __ANDROID__
        c.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;        // the tests read it back
#endif
        c.preTransform = can.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : can.currentTransform;   // the phone turns it
        c.compositeAlpha = can.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        c.presentMode = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end() ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;   // xrWaitFrame already keeps time
        if (!good(vk.CreateSwapchainKHR(device, &c, nullptr, &chain), "getting pictures for the screen")) { chain = VK_NULL_HANDLE; return false; }
        if (!makePass(pick.format)) return false;
        vk.GetSwapchainImagesKHR(device, chain, &n, nullptr); std::vector<VkImage> im(n); vk.GetSwapchainImagesKHR(device, chain, &n, im.data());
        for (VkImage i : im) {
            Target t{i, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE}; VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; v.image = i; v.viewType = VK_IMAGE_VIEW_TYPE_2D; v.format = pick.format; v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            bool ok = good(vk.CreateImageView(device, &v, nullptr, &t.view), "looking at the screen");
            VkFramebufferCreateInfo b{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO}; b.renderPass = pass; b.attachmentCount = 1; b.pAttachments = &t.view; b.width = size.width; b.height = size.height; b.layers = 1;
            ok = ok && good(vk.CreateFramebuffer(device, &b, nullptr, &t.frame), "making a framebuffer");
            VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; ok = ok && good(vk.CreateSemaphore(device, &s, nullptr, &t.drawn), "making a semaphore");
            target.push_back(t); if (!ok) return false;
        }
        LOG("Vulkan: drawing on the screen, %ux%u, %u pictures, format %d, %s", size.width, size.height, n, pick.format, c.presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "newest first" : "in step");
        return true;
    }

    void quad(VkCommandBuffer c, const XrSwapchainSubImage &sub, const float *matrix, int kind);
    void present(const XrFrameEndInfo *info, const Frame &at);
} vks;

void VkShow::quad(VkCommandBuffer c, const XrSwapchainSubImage &sub, const float *matrix, int kind) {
    auto *s = (Swapchain *)sub.swapchain;
    if (!s || !s->vk || s->vk->set.empty() || !s->vk->ready[s->last]) return;
    const XrRect2Di &r = sub.imageRect; bool linear = s->format == VK_FORMAT_R8G8B8A8_SRGB || s->format == VK_FORMAT_B8G8R8A8_SRGB;
    Push p{{}, {(float)r.offset.x / s->w, (float)r.offset.y / s->h, (float)r.extent.width / s->w, (float)r.extent.height / s->h}, {(float)sub.imageArrayIndex, linear ? 1.f : 0.f, 0, 0}};
    memcpy(p.at, matrix, sizeof p.at);
    vk.CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[kind]);
    vk.CmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &s->vk->set[s->last], 0, nullptr);
    vk.CmdPushConstants(c, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vk.CmdDraw(c, 4, 1, 0, 0);
}

void VkShow::present(const XrFrameEndInfo *info, const Frame &at) {
    std::lock_guard<std::mutex> hold(windowLock);
    ++count;
    while (!retired.empty() && retired.front().first + 8 < count) { free(*retired.front().second); retired.pop_front(); }   // long since drawn
    if (serial != windowSerial) {
        dropWindow(); serial = windowSerial;
        if (window) surface = surfaceOn(window);
        if (surface) makeChain(window);
    }
    if (!surface || !window) return;
    if (!chain && !makeChain(window)) return;
    Flight *f = take(); if (!f) return;
    uint32_t k = 0; VkResult r = vk.AcquireNextImageKHR(device, chain, 200000000, f->got, VK_NULL_HANDLE, &k);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { dropChain(); return; }                // the screen changed size: a new one next time
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { if (r < 0) { LOG("Vulkan: the screen is gone (%d)", r); dropWindow(); } return; }
    VkCommandBuffer c = f->cmd; Target &t = target[k];

    // the pictures this frame is made of, read once the game's drawing into them is done
    std::vector<Swapchain *> used;
    auto use = [&](const XrSwapchainSubImage &s) { auto *x = (Swapchain *)s.swapchain; if (x && x->vk && !x->vk->set.empty() && x->vk->ready[x->last] && std::find(used.begin(), used.end(), x) == used.end()) used.push_back(x); };
    for (uint32_t i = 0; i < info->layerCount; ++i) if (auto *l = info->layers[i]) {
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && ((const XrCompositionLayerProjection *)l)->viewCount) use(((const XrCompositionLayerProjection *)l)->views[0].subImage);
        else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) use(((const XrCompositionLayerQuad *)l)->subImage);
    }
    for (Swapchain *x : used) turnTo(c, x->vk->image[x->last], x->vk->aspect, x->vk->home, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

    VkClearValue black{}; black.color.float32[3] = 1; VkRenderPassBeginInfo b{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; b.renderPass = pass; b.framebuffer = t.frame; b.renderArea = {{0, 0}, size}; b.clearValueCount = 1; b.pClearValues = &black;
    vk.CmdBeginRenderPass(c, &b, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport v{0, 0, (float)size.width, (float)size.height, 0, 1}; VkRect2D all{{0, 0}, size}; vk.CmdSetViewport(c, 0, 1, &v); vk.CmdSetScissor(c, 0, 1, &all);
    float tw, th; viewSize(tw, th);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader *l = info->layers[i];
        if (!l) continue;
        if ((int)l->type == XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB) {
            V3 x = rot(at.head.q, {tw, 0, 0}), y = rot(at.head.q, {0, th, 0}), z = rot(at.head.q, {0, 0, -1});
            Push p{{x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, behind == DAY ? 1.f : 0.f, 0, 0, 0}, {}, {}};
            vk.CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[3]);
            vk.CmdPushConstants(c, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p); vk.CmdDraw(c, 4, 1, 0, 0);
            continue;
        }
        int kind = !(l->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0 : l->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT ? 2 : 1;
        float m[16]; const XrSwapchainSubImage *s = placed(l, at, tw, th, m);
        if (s) quad(c, *s, m, kind);
    }
    vk.CmdEndRenderPass(c);
    for (Swapchain *x : used) turnTo(c, x->vk->image[x->last], x->vk->aspect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, x->vk->home, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (!send(*f, f->got, t.drawn)) { dropChain(); return; }
#ifndef __ANDROID__
    ::kilnTestVulkan(gpu, device, queue, family, t.image, format, size.width, size.height);
#endif
    VkPresentInfoKHR p{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR}; p.waitSemaphoreCount = 1; p.pWaitSemaphores = &t.drawn; p.swapchainCount = 1; p.pSwapchains = &chain; p.pImageIndices = &k;
    r = vk.QueuePresentKHR(queue, &p);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) dropChain();
    else if (r < 0) { LOG("Vulkan: showing a picture failed (%d)", r); dropWindow(); }   // until there's another window
    else ++framesShown;
}

// ------------------------------------------------------------------ OpenXR's Vulkan calls
// What the game's Vulkan needs for its pictures to be shown: most ask for these themselves.
const char *const VK_INSTANCE_WANTS[] = {"VK_KHR_surface",
#ifdef __ANDROID__
    "VK_KHR_android_surface"
#else
    "VK_EXT_headless_surface"
#endif
};
const char *const VK_DEVICE_WANTS[] = {"VK_KHR_swapchain"};

XR GetVulkanInstanceExtensionsKHR(XrInstance, XrSystemId, uint32_t cap, uint32_t *n, char *o) { return text(std::string(VK_INSTANCE_WANTS[0]) + " " + VK_INSTANCE_WANTS[1], cap, n, o); }
XR GetVulkanDeviceExtensionsKHR(XrInstance, XrSystemId, uint32_t cap, uint32_t *n, char *o) { return text(VK_DEVICE_WANTS[0], cap, n, o); }
XR GetVulkanGraphicsDeviceKHR(XrInstance, XrSystemId, VkInstance i, VkPhysicalDevice *o) {
    if (!vk.open()) return XR_ERROR_RUNTIME_FAILURE;
    auto list = (PFN_vkEnumeratePhysicalDevices)vk.instance(i, "vkEnumeratePhysicalDevices"); uint32_t n = 1;
    VkResult r = list ? list(i, &n, o) : VK_ERROR_INITIALIZATION_FAILED;
    return r >= 0 && n ? XR_SUCCESS : XR_ERROR_RUNTIME_FAILURE;   // a phone has one
}
XR GetVulkanGraphicsDevice2KHR(XrInstance x, const XrVulkanGraphicsDeviceGetInfoKHR *g, VkPhysicalDevice *o) { return GetVulkanGraphicsDeviceKHR(x, g->systemId, g->vulkanInstance, o); }
XR GetVulkanGraphicsRequirementsKHR(XrInstance, XrSystemId, XrGraphicsRequirementsVulkanKHR *r) { r->minApiVersionSupported = XR_MAKE_VERSION(1, 0, 0); r->maxApiVersionSupported = XR_MAKE_VERSION(1, 4, 0); return XR_SUCCESS; }
std::vector<const char *> wanted(const char *const *have, uint32_t n, const char *const *want, size_t m) {
    std::vector<const char *> v(have, have + n);
    for (size_t k = 0; k < m; ++k) if (std::none_of(v.begin(), v.end(), [&](const char *x) { return !strcmp(x, want[k]); })) v.push_back(want[k]);
    return v;
}
XR CreateVulkanInstanceKHR(XrInstance, const XrVulkanInstanceCreateInfoKHR *c, VkInstance *o, VkResult *r) {
    auto make = (PFN_vkCreateInstance)c->pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"); VkInstanceCreateInfo i = *c->vulkanCreateInfo;
    auto v = wanted(i.ppEnabledExtensionNames, i.enabledExtensionCount, VK_INSTANCE_WANTS, 2); i.enabledExtensionCount = v.size(); i.ppEnabledExtensionNames = v.data();
    *r = make ? make(&i, c->vulkanAllocator, o) : VK_ERROR_INITIALIZATION_FAILED; madeInstance = *r >= 0 ? *o : VK_NULL_HANDLE;
    return XR_SUCCESS;
}
XR CreateVulkanDeviceKHR(XrInstance, const XrVulkanDeviceCreateInfoKHR *c, VkDevice *o, VkResult *r) {
    auto make = (PFN_vkCreateDevice)c->pfnGetInstanceProcAddr(madeInstance, "vkCreateDevice"); VkDeviceCreateInfo i = *c->vulkanCreateInfo;
    auto v = wanted(i.ppEnabledExtensionNames, i.enabledExtensionCount, VK_DEVICE_WANTS, 1); i.enabledExtensionCount = v.size(); i.ppEnabledExtensionNames = v.data();
    *r = make ? make(c->vulkanPhysicalDevice, &i, c->vulkanAllocator, o) : VK_ERROR_INITIALIZATION_FAILED;
    return XR_SUCCESS;
}

// Foveation: a headset draws the edges of the view with less detail. A phone's screen is looked at all over, so it's
// accepted and not done; Meta's plugin shows nothing at all without it.
int foveation;
XR CreateFoveationProfileFB(XrSession, const XrFoveationProfileCreateInfoFB *, XrFoveationProfileFB *o) { *o = (XrFoveationProfileFB)&foveation; return XR_SUCCESS; }
XR DestroyFoveationProfileFB(XrFoveationProfileFB) { return XR_SUCCESS; }
XR UpdateSwapchainFB(XrSwapchain, const XrSwapchainStateBaseHeaderFB *) { return XR_SUCCESS; }
XR GetSwapchainStateFB(XrSwapchain, XrSwapchainStateBaseHeaderFB *) { return XR_SUCCESS; }
