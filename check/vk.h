#pragma once
static XrGraphicsBindingVulkanKHR bindVk{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkQueue renderQueue;
#define VK(expr) FAIL_CALL(expr, status == VK_SUCCESS)
#define EXT(name) PFN_xr##name xr##name; OK(xrGetInstanceProcAddr(instance, "xr" #name, (PFN_xrVoidFunction*)&xr##name))
static const void* startVk(bool second) {
    XrGraphicsRequirementsVulkanKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create.pApplicationInfo = &app;
    VkResult result;
    auto& b = bindVk;
    if (second) {
        EXT(GetVulkanGraphicsRequirements2KHR);
        EXT(CreateVulkanInstanceKHR);
        EXT(GetVulkanGraphicsDevice2KHR);
        OK(xrGetVulkanGraphicsRequirements2KHR(instance, systemId, &req));
        XrVulkanInstanceCreateInfoKHR x{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
        x.systemId = systemId;
        x.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        x.vulkanCreateInfo = &create;
        OK(xrCreateVulkanInstanceKHR(instance, &x, &b.instance, &result));
        VK(result);
        XrVulkanGraphicsDeviceGetInfoKHR g{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
        g.systemId = systemId;
        g.vulkanInstance = b.instance;
        OK(xrGetVulkanGraphicsDevice2KHR(instance, &g, &b.physicalDevice));
    } else {
        EXT(GetVulkanGraphicsRequirementsKHR);
        EXT(GetVulkanGraphicsDeviceKHR);
        OK(xrGetVulkanGraphicsRequirementsKHR(instance, systemId, &req));
        const char* names[] = {"VK_KHR_get_physical_device_properties2", "VK_KHR_surface", "VK_KHR_win32_surface"};
        create.enabledExtensionCount = 3;
        create.ppEnabledExtensionNames = names;
        VK(vkCreateInstance(&create, nullptr, &b.instance));
        OK(xrGetVulkanGraphicsDeviceKHR(instance, systemId, b.instance, &b.physicalDevice));
    }
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(b.physicalDevice, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(b.physicalDevice, &count, families.data());
    while (b.queueFamilyIndex < count && !(families[b.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++b.queueFamilyIndex;
    check(b.queueFamilyIndex < count, "graphics queue");
    float priority = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = b.queueFamilyIndex;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dc.queueCreateInfoCount = 1;
    dc.pQueueCreateInfos = &q;
    if (second) {
        EXT(CreateVulkanDeviceKHR);
        XrVulkanDeviceCreateInfoKHR x{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
        x.systemId = systemId;
        x.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        x.vulkanPhysicalDevice = b.physicalDevice;
        x.vulkanCreateInfo = &dc;
        OK(xrCreateVulkanDeviceKHR(instance, &x, &b.device, &result));
        VK(result);
    } else {
        const char* name = "VK_KHR_swapchain";
        dc.enabledExtensionCount = 1;
        dc.ppEnabledExtensionNames = &name;
        VK(vkCreateDevice(b.physicalDevice, &dc, nullptr, &b.device));
    }
    vkGetDeviceQueue(b.device, b.queueFamilyIndex, 0, &renderQueue);
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pc.queueFamilyIndex = b.queueFamilyIndex;
    VK(vkCreateCommandPool(b.device, &pc, nullptr, &pool));
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VK(vkAllocateCommandBuffers(b.device, &ai, &cmd));
    return &b;
}
static void paintVk(XrSwapchain sc, uint32_t idx, const XrSwapchainCreateInfo& ci, uint32_t left, uint32_t right) {
    VkImage image = imageOf<XrSwapchainImageVulkanKHR>(sc, idx, XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR).image;
    VK(vkResetCommandPool(bindVk.device, pool, 0));
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK(vkBeginCommandBuffer(cmd, &info));
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.image = image;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, ci.arraySize};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    for (uint32_t i = 0; i < ci.arraySize; ++i) {
        VkClearColorValue color;
        channels(i ? right : left, color.float32);
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, i, 1};
        vkCmdClearColorImage(cmd, image, b.newLayout, &color, 1, &r);
    }
    b.oldLayout = b.newLayout;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VK(vkQueueSubmit(renderQueue, 1, &si, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(renderQueue));
}
static void finishVk() {
    VK(vkDeviceWaitIdle(bindVk.device));
    vkDestroyCommandPool(bindVk.device, pool, nullptr);
    vkDestroyDevice(bindVk.device, nullptr);
    vkDestroyInstance(bindVk.instance, nullptr);
}
