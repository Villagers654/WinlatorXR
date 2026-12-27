#pragma once

// Included inside direct. The game owns the queue. Record one transfer per
// frame and reuse both the command buffer and mapped readback allocation.
static bool waitVulkan(rt::Session& s, bool teardown = false) {
    if (!s.vkUploadPending) return true;
    const VkResult status = vkWaitForFences(s.vkDevice, 1, &s.vkUploadFence, VK_TRUE,
                                            teardown ? UINT64_MAX : 100000000ull);
    if (status != VK_SUCCESS) {
        if (status != VK_TIMEOUT) Logf("[SimXR] Vulkan upload wait failed: %d", (int)status);
        if (!teardown) return false;
        if (status != VK_ERROR_DEVICE_LOST) vkQueueWaitIdle(s.vkQueue);
    }
    s.vkUploadPending = false;
    return status == VK_SUCCESS;
}

static void destroyVulkan(rt::Swapchain& chain) {
    auto& s = rt::g_session;
    waitVulkan(s, true);
    for (VkImage image : chain.imagesVK)
        if (image) vkDestroyImage(s.vkDevice, image, nullptr);
    if (chain.resolvedVK) vkDestroyImage(s.vkDevice, chain.resolvedVK, nullptr);
    if (chain.convertedVK) vkDestroyImage(s.vkDevice, chain.convertedVK, nullptr);
    for (VkDeviceMemory memory : chain.imageMemoriesVK)
        vkFreeMemory(s.vkDevice, memory, nullptr);
}

static VkResult allocateImage(rt::Swapchain& chain, const VkImageCreateInfo& info, VkImage& out) {
    auto& s = rt::g_session;
    VkImage image;
    VkResult status = vkCreateImage(s.vkDevice, &info, nullptr, &image);
    if (status != VK_SUCCESS) return status;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(s.vkDevice, image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX)
        alloc.memoryTypeIndex = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, 0);

    VkDeviceMemory memory;
    status = alloc.memoryTypeIndex == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT :
        vkAllocateMemory(s.vkDevice, &alloc, nullptr, &memory);
    if (status == VK_SUCCESS) {
        status = vkBindImageMemory(s.vkDevice, image, memory, 0);
        if (status == VK_SUCCESS) {
            chain.imageMemoriesVK.push_back(memory);
            out = image;
            return status;
        }
        vkFreeMemory(s.vkDevice, memory, nullptr);
    }
    vkDestroyImage(s.vkDevice, image, nullptr);
    return status;
}

static XrResult createVulkan(rt::Swapchain& chain, const XrSwapchainCreateInfo& ci) {
    auto& s = rt::g_session;
    chain.backend = rt::Swapchain::Backend::Vulkan;
    chain.vkFormat = (VkFormat)ci.format;
    VkFormat target = VK_FORMAT_UNDEFINED;
    bool convert = false;
    switch (chain.vkFormat) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            target = VK_FORMAT_R8G8B8A8_UNORM;
            break;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            target = VK_FORMAT_B8G8R8A8_UNORM;
            break;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            target = VK_FORMAT_R8G8B8A8_UNORM;
            convert = true;
            break;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            break;
        default: return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    }

    const uint32_t samples = ci.sampleCount ? ci.sampleCount : 1;
    if (ci.faceCount > 1 || samples > 64 || (samples & (samples - 1)) || (samples > 1 && chain.mipCount != 1))
        return XR_ERROR_FEATURE_UNSUPPORTED;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = chain.vkFormat;
    image.extent = {chain.width, chain.height, 1};
    image.mipLevels = chain.mipCount;
    image.arrayLayers = chain.arraySize;
    image.samples = (VkSampleCountFlagBits)samples;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT :
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) image.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) image.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) image.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) image.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_INPUT_ATTACHMENT_BIT_KHR) image.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if (ci.usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT) image.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

    VkImageFormatProperties limits;
    const auto supported = vkGetPhysicalDeviceImageFormatProperties(s.vkPhysicalDevice, image.format,
        image.imageType, image.tiling, image.usage, image.flags, &limits);
    if (supported != VK_SUCCESS || !(limits.sampleCounts & image.samples) ||
        !chain.width || !chain.height || !chain.arraySize || !chain.mipCount ||
        chain.width > limits.maxExtent.width || chain.height > limits.maxExtent.height ||
        chain.arraySize > limits.maxArrayLayers || chain.mipCount > limits.maxMipLevels)
        return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;

    chain.imagesVK.resize(chain.imageCount);
    for (auto& handle : chain.imagesVK)
        if (allocateImage(chain, image, handle) != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;
    if (!target) return XR_SUCCESS;

    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(s.vkPhysicalDevice, chain.vkFormat, &properties);
    chain.vkFeatures = properties.optimalTilingFeatures;
    image.flags = 0;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.mipLevels = 1;
    // Both the preview and Direct need a single-sample source for each eye.
    if (samples > 1 && allocateImage(chain, image, chain.resolvedVK) != VK_SUCCESS)
        return XR_ERROR_RUNTIME_FAILURE;

    if (!directTransport || chain.arraySize > WXR_BRIDGE_MAX_VIEWS || !init() ||
        !(capabilities & WXR_BRIDGE_CAP_UPLOAD)) return XR_SUCCESS;

    if (convert) {
        // Prefer four bytes per texel on the wire. If a format cannot be
        // blitted, transfer its original pixels and let the host sample it.
        vkGetPhysicalDeviceFormatProperties(s.vkPhysicalDevice, target, &properties);
        if ((chain.vkFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
            (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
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

static bool ensureVulkanBuffer(rt::Session& s, VkDeviceSize bytes) {
    auto& buffer = s.vkUpload;
    if (bytes <= buffer.capacity) return true;
    freeVulkanBuffer(s);
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer handle;
    if (vkCreateBuffer(s.vkDevice, &info, nullptr, &handle) != VK_SUCCESS) return false;
    buffer.handle = handle;

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s.vkDevice, handle, &req);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(s.vkPhysicalDevice, &props);
    // A 32-bit guest may have room for the pixels but not the allocation
    // rounded up to device alignment. Never truncate the mapped size.
    if (req.size <= SIZE_MAX) {
        for (bool cached : {true, false}) {
            for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
                auto flags = props.memoryTypes[i].propertyFlags;
                if (!(req.memoryTypeBits & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ||
                    bool(flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != cached) continue;

                VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                alloc.allocationSize = req.size;
                alloc.memoryTypeIndex = i;
                VkDeviceMemory memory;
                if (vkAllocateMemory(s.vkDevice, &alloc, nullptr, &memory) != VK_SUCCESS) continue;
                void* mapped;
                if (vkMapMemory(s.vkDevice, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
                    if (vkBindBufferMemory(s.vkDevice, handle, memory, 0) == VK_SUCCESS) {
                        buffer.memory = memory;
                        buffer.pixels = static_cast<uint8_t*>(mapped);
                        buffer.capacity = bytes;
                        buffer.coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
                        return true;
                    }
                    vkUnmapMemory(s.vkDevice, memory);
                }
                vkFreeMemory(s.vkDevice, memory, nullptr);
            }
        }
    }
    freeVulkanBuffer(s);
    return false;
}

// The runtime owns only the released layer and mip zero. Restore the layout
// required by the OpenXR Vulkan binding before the app uses that image again.
template<class Read>
static void readVulkanLayer(VkCommandBuffer cmd, const rt::Swapchain& chain,
                            uint32_t layer, bool convert, Read readImage) {
    const VkImage original = chain.imagesVK[chain.lastReleased];
    const VkImageSubresourceLayers sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    const VkExtent3D extent{chain.width, chain.height, 1};
    auto barrier = [&](VkImage image, VkImageLayout oldLayout, VkImageLayout layout,
                       VkAccessFlags from, VkAccessFlags to) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = from;
        b.dstAccessMask = to;
        b.oldLayout = oldLayout;
        b.newLayout = layout;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        const auto dest = layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ?
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dest, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    constexpr auto srcLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    constexpr auto dstLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkImage source = original;
    barrier(original, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, srcLayout,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (chain.resolvedVK) {
        barrier(chain.resolvedVK, VK_IMAGE_LAYOUT_UNDEFINED, dstLayout, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageResolve region{sub, {}, sub, {}, extent};
        vkCmdResolveImage(cmd, source, srcLayout, chain.resolvedVK, dstLayout, 1, &region);
        source = chain.resolvedVK;
        barrier(source, dstLayout, srcLayout, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (convert && chain.convertedVK) {
        barrier(chain.convertedVK, VK_IMAGE_LAYOUT_UNDEFINED, dstLayout, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit region{};
        region.srcSubresource = region.dstSubresource = sub;
        region.srcOffsets[1] = region.dstOffsets[1] = {(int32_t)chain.width, (int32_t)chain.height, 1};
        vkCmdBlitImage(cmd, source, srcLayout, chain.convertedVK, dstLayout, 1, &region, VK_FILTER_NEAREST);
        source = chain.convertedVK;
        barrier(source, dstLayout, srcLayout, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    readImage(source, sub, extent);
    barrier(original, srcLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

template<class Frame>
static bool submitVulkan(Frame& frame) {
    struct Layer {
        rt::Swapchain* chain;
        uint32_t slice, pitch;
        size_t offset;
    } layers[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS];
    size_t bytes = 0, count = 0;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const auto& source = frame.sources[i];
        auto& chain = *source.chain;
        const uint32_t texel = !chain.convertedVK && chain.vkFormat == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        if (!chain.width || !chain.height || chain.width > UINT32_MAX / texel ||
            chain.lastReleased >= chain.imagesVK.size() || chain.lastReleased >= chain.bridgeIds.size() ||
            chain.arraySize > 32) return false;
        const uint32_t pitch = chain.width * texel;
        for (uint32_t slice = 0; slice < chain.arraySize; ++slice) {
            if (!(source.layers & (1u << slice))) continue;
            // Offsets must be aligned to the copied format's texel block.
            const size_t pad = (texel - bytes % texel) % texel;
            if (count == std::size(layers) || pad > SIZE_MAX - bytes ||
                chain.height > (SIZE_MAX - bytes - pad) / pitch) return false;
            bytes += pad;
            layers[count++] = {&chain, slice, pitch, bytes};
            bytes += size_t(pitch) * chain.height;
        }
    }

    auto& s = rt::g_session;
    // A timed-out transfer still owns the command buffer and mapped memory.
    if (s.vkUploadPending && vkGetFenceStatus(s.vkDevice, s.vkUploadFence) != VK_SUCCESS)
        return false;
    s.vkUploadPending = false;
    if (!count) return present(frame.packet);
    if (!ensureVulkanBuffer(s, bytes)) return false;
    if (!s.vkUploadCmd) {
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = s.vkCmdPool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        VkCommandBuffer cmd;
        if (vkAllocateCommandBuffers(s.vkDevice, &alloc, &cmd) != VK_SUCCESS) return false;
        s.vkUploadCmd = cmd;
    }
    if (!s.vkUploadFence) {
        VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence;
        if (vkCreateFence(s.vkDevice, &info, nullptr, &fence) != VK_SUCCESS) return false;
        s.vkUploadFence = fence;
    }

    const auto cmd = s.vkUploadCmd;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return false;
    for (size_t i = 0; i < count; ++i) {
        const auto& layer = layers[i];
        readVulkanLayer(cmd, *layer.chain, layer.slice, true,
            [&](VkImage source, VkImageSubresourceLayers sub, VkExtent3D extent) {
                VkBufferImageCopy copy{layer.offset, 0, 0, sub, {}, extent};
                vkCmdCopyImageToBuffer(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.vkUpload.handle, 1, &copy);
            });
    }
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &barrier, 0, nullptr, 0, nullptr);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS ||
        vkResetFences(s.vkDevice, 1, &s.vkUploadFence) != VK_SUCCESS) return false;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    if (vkQueueSubmit(s.vkQueue, 1, &submit, s.vkUploadFence) != VK_SUCCESS) return false;
    s.vkUploadPending = true;
    if (!waitVulkan(s)) return false;

    if (!s.vkUpload.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = s.vkUpload.memory;
        range.size = VK_WHOLE_SIZE;
        if (vkInvalidateMappedMemoryRanges(s.vkDevice, 1, &range) != VK_SUCCESS) return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& layer = layers[i];
        auto& chain = *layer.chain;
        if (!upload(chain.bridgeIds[chain.lastReleased], layer.slice, s.vkUpload.pixels + layer.offset, layer.pitch))
            return false;
        chain.uploaded |= 1u << layer.slice;
    }
    return present(frame.packet);
}
