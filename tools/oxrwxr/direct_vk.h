// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Included in namespace direct. Native Vulkan games give us the actual images
// and the graphics queue. No external-memory or Win32-handle support is needed.
static VkResult waitVulkan(rt::Session& s, uint64_t timeoutNs) {
    if (!s.vkUploadPending) return VK_SUCCESS;
    const auto status = vkWaitForFences(s.vkDevice, 1, &s.vkUploadFence, VK_TRUE, timeoutNs);
    // A late transfer may still reference swapchain images and the mapped
    // buffer. Drop that frame without resetting or freeing either resource.
    if (status != VK_SUCCESS && status != VK_TIMEOUT)
        Logf("[Direct] Vulkan upload fence failed (%d)", int(status));
    if (status != VK_SUCCESS && timeoutNs != UINT64_MAX) return status;
    if (status != VK_SUCCESS && status != VK_ERROR_DEVICE_LOST) vkQueueWaitIdle(s.vkQueue);
    s.vkUploadPending = false;
    return status;
}

static void destroyVulkan(rt::Swapchain& chain) {
    waitVulkan(rt::g_session, UINT64_MAX);
    VkDevice device = rt::g_session.vkDevice;
    for (VkImage image : chain.imagesVK) vkDestroyImage(device, image, nullptr);
    if (chain.resolvedVK) vkDestroyImage(device, chain.resolvedVK, nullptr);
    if (chain.convertedVK) vkDestroyImage(device, chain.convertedVK, nullptr);
    for (VkDeviceMemory memory : chain.imageMemoriesVK) vkFreeMemory(device, memory, nullptr);
}

static VkResult allocateImage(rt::Swapchain& chain, const VkImageCreateInfo& info, VkImage& out) {
    const auto& s = rt::g_session;
    VkImage image;
    VkResult result = vkCreateImage(s.vkDevice, &info, nullptr, &image);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(s.vkDevice, image, &req);
    uint32_t type = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) type = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    VkDeviceMemory memory;
    result = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT : vkAllocateMemory(s.vkDevice, &alloc, nullptr, &memory);
    if (result == VK_SUCCESS) {
        result = vkBindImageMemory(s.vkDevice, image, memory, 0);
        if (result == VK_SUCCESS) {
            chain.imageMemoriesVK.push_back(memory);
            out = image;
            return VK_SUCCESS;
        }
        vkFreeMemory(s.vkDevice, memory, nullptr);
    }
    vkDestroyImage(s.vkDevice, image, nullptr);
    return result;
}

static XrResult createVulkan(rt::Swapchain& chain, const XrSwapchainCreateInfo& ci) {
    chain.backend = rt::Swapchain::Backend::Vulkan;
    chain.vkFormat = static_cast<VkFormat>(ci.format);
    VkFormat target = VK_FORMAT_UNDEFINED;
    bool convert = false;
    switch (chain.vkFormat) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB: target = VK_FORMAT_R8G8B8A8_UNORM; break;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: target = VK_FORMAT_B8G8R8A8_UNORM; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            convert = true;
            target = VK_FORMAT_R8G8B8A8_UNORM;
            break;
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D16_UNORM: break;
        default: return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    }
    const bool enabled = target && chain.arraySize <= WXR_BRIDGE_MAX_VIEWS && directTransport &&
                         init() && (capabilities & WXR_BRIDGE_CAP_UPLOAD);
    if (ci.faceCount > 1 || ci.sampleCount > 64 ||
        (ci.sampleCount & (ci.sampleCount - 1)) || (ci.sampleCount > 1 && chain.mipCount != 1))
        return XR_ERROR_VALIDATION_FAILURE;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = chain.vkFormat;
    image.extent = {chain.width, chain.height, 1};
    image.mipLevels = chain.mipCount;
    image.arrayLayers = chain.arraySize;
    image.samples = static_cast<VkSampleCountFlagBits>(ci.sampleCount ? ci.sampleCount : 1);
    image.usage = target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT :
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) image.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) image.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) image.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) image.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_INPUT_ATTACHMENT_BIT_KHR) image.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT) image.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

    VkImageFormatProperties props;
    if (vkGetPhysicalDeviceImageFormatProperties(rt::g_session.vkPhysicalDevice, image.format, image.imageType,
            image.tiling, image.usage, image.flags, &props) != VK_SUCCESS || !(props.sampleCounts & image.samples))
        return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    if (chain.width > props.maxExtent.width || chain.height > props.maxExtent.height ||
        chain.mipCount > props.maxMipLevels || chain.arraySize > props.maxArrayLayers)
        return XR_ERROR_VALIDATION_FAILURE;

    // Publish only fully bound images. The caller releases the chain on failure.
    chain.imagesVK.resize(chain.imageCount);
    for (auto& handle : chain.imagesVK) {
        if (allocateImage(chain, image, handle) != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;
    }
    if (!target) return XR_SUCCESS;
    VkFormatProperties from;
    vkGetPhysicalDeviceFormatProperties(rt::g_session.vkPhysicalDevice, chain.vkFormat, &from);
    chain.vkFeatures = from.optimalTilingFeatures;
    // Preview also needs a single-sampled source, even with Direct disabled.
    image.flags = 0;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.mipLevels = 1;
    if (ci.sampleCount > 1 && allocateImage(chain, image, chain.resolvedVK) != VK_SUCCESS)
        return XR_ERROR_RUNTIME_FAILURE;
    if (!enabled) return XR_SUCCESS;
    if (convert) {
        // A mobile driver can render and copy FP16 or RGB10A2 without
        // supporting a blit to RGBA8. The native bridge accepts both directly.
        VkFormatProperties to;
        vkGetPhysicalDeviceFormatProperties(rt::g_session.vkPhysicalDevice, target, &to);
        if ((from.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
            (to.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            image.format = target;
            if (allocateImage(chain, image, chain.convertedVK) == VK_ERROR_DEVICE_LOST)
                return XR_ERROR_RUNTIME_FAILURE;
        }
        if (!chain.convertedVK) target = chain.vkFormat;
    }
    attachUpload(chain, target);
    return XR_SUCCESS;
}

static void freeVulkanBuffer(rt::Session& s) {
    auto& buffer = s.vkUpload;
    if (buffer.pixels) vkUnmapMemory(s.vkDevice, buffer.memory);
    if (buffer.handle) vkDestroyBuffer(s.vkDevice, buffer.handle, nullptr);
    if (buffer.memory) vkFreeMemory(s.vkDevice, buffer.memory, nullptr);
    buffer = {};
}

// One persistently mapped buffer holds every submitted layer for this frame.
// Reuse it across swapchains and resize only when the combined payload grows.
static bool ensureVulkanBuffer(rt::Session& s, VkDeviceSize bytes) {
    auto& buffer = s.vkUpload;
    if (buffer.capacity >= bytes) return true;
    freeVulkanBuffer(s);
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer handle;
    if (vkCreateBuffer(s.vkDevice, &info, nullptr, &handle) != VK_SUCCESS) return false;
    buffer.handle = handle;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s.vkDevice, handle, &req);
    if (req.size > SIZE_MAX) {
        freeVulkanBuffer(s);
        return false;
    }
    // CPU reads from uncached device memory can be very slow on a headset.
    // If Wine cannot map the first heap into a 32-bit process, try the others.
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(s.vkPhysicalDevice, &props);
    for (bool cached : {true, false}) {
        for (uint32_t type = 0; type < props.memoryTypeCount; ++type) {
            auto flags = props.memoryTypes[type].propertyFlags;
            if (!(req.memoryTypeBits & (1u << type)) || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ||
                cached != bool(flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) continue;
            VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
            VkDeviceMemory memory;
            if (vkAllocateMemory(s.vkDevice, &alloc, nullptr, &memory) != VK_SUCCESS) continue;
            void* pixels;
            if (vkMapMemory(s.vkDevice, memory, 0, VK_WHOLE_SIZE, 0, &pixels) != VK_SUCCESS) {
                vkFreeMemory(s.vkDevice, memory, nullptr);
                continue;
            }
            if (vkBindBufferMemory(s.vkDevice, handle, memory, 0) != VK_SUCCESS) {
                vkUnmapMemory(s.vkDevice, memory);
                vkFreeMemory(s.vkDevice, memory, nullptr);
                continue;
            }
            buffer.memory = memory;
            buffer.pixels = static_cast<uint8_t*>(pixels);
            buffer.coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
            buffer.capacity = bytes;
            return true;
        }
    }
    freeVulkanBuffer(s);
    return false;
}

// Preview and Direct can alternate while the compositor reconnects. Both
// paths must leave the selected eye in the layout expected by the game.
template<typename Read>
static void readVulkanLayer(VkCommandBuffer cmd, const rt::Swapchain& chain, uint32_t layer, bool convert, Read readImage) {
    const VkImage original = chain.imagesVK[chain.lastReleased];
    VkImage src = original;
    VkImageSubresourceLayers sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    VkExtent3D extent{chain.width, chain.height, 1};
    auto barrier = [&](VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                       VkAccessFlags before, VkAccessFlags after) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = before;
        b.dstAccessMask = after;
        b.oldLayout = oldLayout;
        b.newLayout = newLayout;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &b);
    };
    // OpenXR specifies COLOR_ATTACHMENT_OPTIMAL for released Vulkan color images.
    constexpr auto color = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    constexpr auto read = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, write = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier(original, color, read, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (chain.resolvedVK) {
        barrier(chain.resolvedVK, VK_IMAGE_LAYOUT_UNDEFINED, write, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageResolve resolve{sub, {}, sub, {}, extent};
        vkCmdResolveImage(cmd, src, read, chain.resolvedVK, write, 1, &resolve);
        src = chain.resolvedVK;
        barrier(src, write, read, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (convert && chain.convertedVK) {
        barrier(chain.convertedVK, VK_IMAGE_LAYOUT_UNDEFINED, write, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkOffset3D end{static_cast<int32_t>(chain.width), static_cast<int32_t>(chain.height), 1};
        VkImageBlit blit{sub, {{}, end}, sub, {{}, end}};
        vkCmdBlitImage(cmd, src, read, chain.convertedVK, write, 1, &blit, VK_FILTER_NEAREST);
        src = chain.convertedVK;
        barrier(src, write, read, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    readImage(src, sub, extent);
    barrier(original, read, color, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

template<typename Frame>
static bool submitVulkan(Frame& frame) {
    struct Layer { rt::Swapchain* chain; uint32_t slice, pitch; size_t offset; };
    Layer layers[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS];
    size_t bytes = 0, count = 0;
    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        auto& chain = *source.chain;
        const uint32_t texel = !chain.convertedVK && chain.vkFormat == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        if (!chain.width || !chain.height || chain.width > UINT32_MAX / texel) return false;
        const uint32_t pitch = chain.width * texel;
        for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
            if (!(source.layers & (1u << layer))) continue;
            // VkBufferImageCopy offsets must align to the source texel block,
            // including when an odd-sized RGBA8 panel precedes a raw FP16 eye.
            const size_t pad = (texel - bytes % texel) % texel;
            if (count == std::size(layers) || pad > SIZE_MAX - bytes ||
                chain.height > (SIZE_MAX - bytes - pad) / pitch) return false;
            bytes += pad;
            layers[count++] = {&chain, layer, pitch, bytes};
            bytes += size_t(pitch) * chain.height;
        }
    }
    auto& s = rt::g_session;
    // A timed-out copy still owns the command buffer and mapped memory.
    // Poll on subsequent frames instead of stalling for another full timeout.
    if (s.vkUploadPending && vkGetFenceStatus(s.vkDevice, s.vkUploadFence) != VK_SUCCESS) return false;
    s.vkUploadPending = false;
    lateReadback.reset();
    if (!count) return present(frame.packet); // Cached static layers only
    DWORD timeout = s.vkUpload.capacity < bytes ? FirstTransferTimeoutMs : FrameTimeoutMs;
    if (!ensureVulkanBuffer(s, bytes)) return false;
    if (!s.vkUploadCmd) {
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                          s.vkCmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(s.vkDevice, &alloc, &s.vkUploadCmd) != VK_SUCCESS) return false;
    }
    if (!s.vkUploadFence) {
        VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence;
        if (vkCreateFence(s.vkDevice, &info, nullptr, &fence) != VK_SUCCESS) return false;
        s.vkUploadFence = fence;
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkBeginCommandBuffer(s.vkUploadCmd, &begin) != VK_SUCCESS) return false;
    for (size_t i = 0; i < count; ++i) {
        const auto& layer = layers[i];
        readVulkanLayer(s.vkUploadCmd, *layer.chain, layer.slice, true,
            [&](VkImage src, VkImageSubresourceLayers sub, VkExtent3D extent) {
                VkBufferImageCopy copy{layer.offset, 0, 0, sub, {}, extent};
                vkCmdCopyImageToBuffer(s.vkUploadCmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.vkUpload.handle, 1, &copy);
            });
    }
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(s.vkUploadCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &host, 0, nullptr, 0, nullptr);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &s.vkUploadCmd;
    if (vkEndCommandBuffer(s.vkUploadCmd) != VK_SUCCESS ||
        vkResetFences(s.vkDevice, 1, &s.vkUploadFence) != VK_SUCCESS ||
        vkQueueSubmit(s.vkQueue, 1, &submit, s.vkUploadFence) != VK_SUCCESS) return false;
    s.vkUploadPending = true;
    for (size_t i = 0; i < count; ++i) {
        auto& chain = *layers[i].chain;
        if (!chain.vkTransferStarted && (chain.convertedVK || chain.resolvedVK))
            timeout = FirstTransferTimeoutMs;
        chain.vkTransferStarted = true;
    }
    if (waitVulkan(s, uint64_t(timeout) * 1000000) != VK_SUCCESS) {
        lateReadback = frame.packet;
        return false;
    }
    if (!s.vkUpload.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, s.vkUpload.memory, 0, VK_WHOLE_SIZE};
        if (vkInvalidateMappedMemoryRanges(s.vkDevice, 1, &range) != VK_SUCCESS) return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& layer = layers[i];
        auto& chain = *layer.chain;
        if (!upload(chain.bridgeIds[chain.lastReleased], layer.slice, s.vkUpload.pixels + layer.offset,
                    layer.pitch)) return false;
        chain.uploaded |= 1u << layer.slice;
    }
    return present(frame.packet);
}
