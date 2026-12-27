// SPDX-License-Identifier: GPL-3.0-or-later
// Included by runtime.cpp after the session and swapchain definitions.
#pragma once
namespace direct {

static std::recursive_mutex mutex;
static LONG (WINAPI *call)(unsigned int, void*);
static uint32_t capabilities;
static ULONGLONG retryInit;
static bool relayFailed;
static bool previewActive;
static ULONGLONG missingSince;
static unsigned consecutive;
static ComPtr<ID3D11Fence> fence;
static ComPtr<ID3D11DeviceContext4> context4;
static ComPtr<ID3D11Query> query;
static uint64_t sequence;

// The WoW64 thunk passes an address, never an ID3D11Texture2D pointer.
// Keep the layout identical for a 32-bit caller and the 64-bit Unix library.
static_assert(sizeof(wxr_bridge_upload_args) == 24);
static_assert(sizeof(wxr_bridge_wait_args) == 16);
static_assert(sizeof(wxr_bridge_present_quad) == 80);
static_assert(sizeof(wxr_bridge_present_view) == 68);

static bool init() {
    if (capabilities) return true;
    if (!directTransport || GetTickCount64() < retryInit) return false;
    retryInit = GetTickCount64() + 1000;
    if (!call) {
        static HMODULE dll = LoadLibraryW(L"wxr_bridge.dll");
        if (!dll) return false;
        call = reinterpret_cast<decltype(call)>(GetProcAddress(dll, "WxrBridgeCall"));
        if (!call) return false;
    }
    wxr_bridge_init_args args{};
    args.abi = WXR_BRIDGE_ABI;
    char mode[16]{};
    if (GetEnvironmentVariableA("RIFTLIFT_WINLATOR_DIRECT", mode, sizeof(mode)) == 6 &&
        !strcmp(mode, "upload"))
        args.capabilities = WXR_BRIDGE_CAP_UPLOAD;
    if (call(WXR_BRIDGE_INIT, &args) || args.result || !(args.capabilities & WXR_BRIDGE_CAP_UPLOAD)) {
        Logf("[WXR] Direct unavailable: %s", args.message);
        return false;
    }
    capabilities = args.capabilities;
    Logf("[WXR] Direct capabilities %#x: %s", capabilities, args.message);
    return true;
}

static DXGI_FORMAT typed(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return format;
    }
}

static VkFormat pixels(DXGI_FORMAT format) {
    switch (typed(format)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

static void detach(rt::Swapchain& chain) {
    for (auto id : chain.bridgeIds) {
        wxr_bridge_release_args args{id};
        call(WXR_BRIDGE_RELEASE, &args);
    }
    chain.bridgeIds.clear();
    chain.uploaded = 0;
    chain.shared = false;
}

static bool attach(rt::Swapchain& chain, uint32_t format, uint32_t flags, bool shared) {
    for (uint32_t i = 0; i != chain.imageCount; ++i) {
        wxr_bridge_import_args a{};
        HANDLE handle = nullptr;
        if (shared) {
            ComPtr<IDXGIResource1> dxgi;
            if (FAILED(chain.images[i].As(&dxgi)) ||
                FAILED(dxgi->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                 nullptr, &handle)) || !handle || handle == INVALID_HANDLE_VALUE) {
                detach(chain);
                return false;
            }
            a.nt_handle = reinterpret_cast<uintptr_t>(handle);
        }
        a.width = chain.width;
        a.height = chain.height;
        a.layers = chain.arraySize;
        a.vk_format = format;
        a.flags = flags;
        LONG status = call(WXR_BRIDGE_IMPORT, &a);
        if (handle) CloseHandle(handle);
        if (status || a.result || a.id == UINT32_MAX) {
            Logf("[WXR] Direct %s slot failed: %s", shared ? "shared" : "upload", a.message);
            detach(chain);
            return false;
        }
        chain.bridgeIds.push_back(a.id);
    }
    chain.shared = shared;
    return true;
}

static bool attachUpload(rt::Swapchain& chain, uint32_t format) {
    if (!format || !directTransport || chain.arraySize > WXR_BRIDGE_MAX_VIEWS) return false;
    chain.uploadFormat = format;
    if (!chain.bridgeIds.empty()) return true;
    if (GetTickCount64() < chain.retryAt || !init()) return false;
    chain.retryAt = GetTickCount64() + 500;
    return attach(chain, format, 0, false);
}

// IDXGIVkInteropDevice is the documented DXVK interop interface. Only its
// first method is needed here. Do not risk a shared CreateTexture2D just
// to test sharing: some Wine/DXVK pairs call an unavailable Vulkan entry
// point from that code path before they can return an HRESULT.
struct Interop : IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance*, VkPhysicalDevice*, VkDevice*) = 0;
};

static bool canShare(const D3D11_TEXTURE2D_DESC& desc, VkFormat format, uint32_t flags) {
    if (!directTransport || !format || desc.ArraySize > WXR_BRIDGE_MAX_VIEWS ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || !init() ||
        !(capabilities & WXR_BRIDGE_CAP_GPU) || !(capabilities & WXR_BRIDGE_CAP_WAIT))
        return false;
    // The native bridge mirrors DXVK's resource layout exactly. Keep uncommon
    // formats and view lists on the format-aware upload path.
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && desc.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS &&
        desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
        desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return false;
    static constexpr GUID iid = {0xe2ef5fa5, 0xdc21, 0x4af7, {0x90,0xc4,0xf6,0x7e,0xf6,0xa0,0x93,0x23}};
    ComPtr<Interop> interop;
    if (FAILED(rt::g_session.d3d11Device->QueryInterface(iid, reinterpret_cast<void**>(interop.GetAddressOf()))))
        return false;
    VkInstance instance{};
    VkPhysicalDevice gpu{};
    VkDevice device{};
    interop->GetVulkanHandles(&instance, &gpu, &device);
    if (!instance || !gpu || !device) return false;
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr) || !count) return false;
    std::vector<VkExtensionProperties> extensions(count);
    if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, extensions.data()) ||
        !std::any_of(extensions.begin(), extensions.end(), [](const auto& e) {
            return !strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        }) || !vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR")) return false;
    auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    if (!properties)
        properties = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
            vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceImageFormatProperties2KHR"));
    if (!properties) return false;
    VkPhysicalDeviceExternalImageFormatInfo ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    ext.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ext};
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (flags & WXR_BRIDGE_IMPORT_STORAGE) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (flags & WXR_BRIDGE_IMPORT_MUTABLE_FORMAT) info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkExternalImageFormatProperties external{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 limits{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external};
    return properties(gpu, &info, &limits) == VK_SUCCESS &&
        (external.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
        (external.externalMemoryProperties.compatibleHandleTypes & ext.handleType) &&
        limits.imageFormatProperties.maxArrayLayers >= desc.ArraySize &&
        limits.imageFormatProperties.maxExtent.width >= desc.Width &&
        limits.imageFormatProperties.maxExtent.height >= desc.Height;
}

static XrResult create11(rt::Swapchain& chain, D3D11_TEXTURE2D_DESC desc) {
    uint32_t flags = typed(desc.Format) != desc.Format ? WXR_BRIDGE_IMPORT_MUTABLE_FORMAT : 0;
    if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) flags |= WXR_BRIDGE_IMPORT_STORAGE;
    auto format = pixels(desc.Format);
    auto allocate = [&]() {
        chain.images.clear();
        for (uint32_t i = 0; i < chain.imageCount; ++i) {
            ComPtr<ID3D11Texture2D> tex;
            if (FAILED(rt::g_session.d3d11Device->CreateTexture2D(&desc, nullptr, &tex))) return false;
            chain.images.push_back(std::move(tex));
        }
        return true;
    };
    if (canShare(desc, format, flags)) {
        desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (allocate() && attach(chain, format, flags, true)) {
            chain.uploadFormat = format;
            return XR_SUCCESS;
        }
        desc.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE);
    }
    if (!allocate()) return XR_ERROR_RUNTIME_FAILURE;
    attachUpload(chain, format);
    return XR_SUCCESS;
}

static XrResult wait(const rt::Swapchain& chain, uint32_t image, XrDuration timeout) {
    if (!chain.shared) return XR_SUCCESS;
    wxr_bridge_wait_args args{static_cast<uint64_t>(timeout), chain.bridgeIds[image]};
    if (call(WXR_BRIDGE_WAIT, &args)) return XR_ERROR_RUNTIME_FAILURE;
    if (args.result == VK_TIMEOUT || args.result == VK_NOT_READY) return XR_TIMEOUT_EXPIRED;
    return args.result ? XR_ERROR_RUNTIME_FAILURE : XR_SUCCESS;
}

struct Frame {
    struct Source { rt::Swapchain* chain; uint32_t layers; };
    Source sources[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS]{};
    uint32_t count = 0;
    wxr_bridge_present_args packet{};
    bool shared = false;

    bool add(const XrSwapchainSubImage& image, uint32_t& id, uint32_t& layer, int32_t (&rect)[4]) {
        auto it = rt::g_swapchains.find(image.swapchain);
        if (it == rt::g_swapchains.end()) return false;
        auto& chain = it->second;
        layer = image.imageArrayIndex;
        uint32_t index = chain.lastReleased;
        if (layer >= chain.arraySize || index >= chain.imageCount || chain.arraySize > 2) return false;
        if (chain.shared && relayFailed) {
            for (uint32_t i = 0; i < chain.imageCount; ++i)
                if (wait(chain, i, 0) != XR_SUCCESS) return false;
            detach(chain);
        }
        if (!attachUpload(chain, chain.uploadFormat)) return false;
        id = chain.bridgeIds[index];
        rect[0] = image.imageRect.offset.x;
        rect[1] = image.imageRect.offset.y;
        rect[2] = image.imageRect.extent.width;
        rect[3] = image.imageRect.extent.height;
        if (!rect[2] || !rect[3]) {
            rect[0] = rect[1] = 0;
            rect[2] = static_cast<int32_t>(chain.width);
            rect[3] = static_cast<int32_t>(chain.height);
        }
        if (chain.shared) {
            shared = true;
        } else if (!(chain.uploaded & (1u << layer))) {
            // Double-wide stereo and repeated panels can reference the same slice.
            for (uint32_t i = 0; i < count; ++i) {
                if (sources[i].chain == &chain) {
                    sources[i].layers |= 1u << layer;
                    return true;
                }
            }
            sources[count++] = {&chain, 1u << layer};
        }
        return true;
    }

    bool quad(const XrSwapchainSubImage& image, XrSpace space, const XrPosef& pose,
              float width, float height, XrEyeVisibility eyes, XrCompositionLayerFlags flags) {
        if (disable2DLayer || packet.quad_count == WXR_BRIDGE_MAX_QUADS) return true;
        auto& q = packet.quads[packet.quad_count];
        if (!add(image, q.id, q.layer, q.rect)) return false;
        q.space = (uint64_t)(uintptr_t)space;
        memcpy(q.orientation, &pose.orientation, sizeof(q.orientation));
        memcpy(q.position, &pose.position, sizeof(q.position));
        q.size[0] = width;
        q.size[1] = height;
        q.eye_visibility = static_cast<uint32_t>(eyes);
        q.flags = static_cast<uint32_t>(flags);
        ++packet.quad_count;
        return true;
    }

    bool collect(const XrFrameEndInfo& info, uint64_t number) {
        packet.frame = number;
        packet.display_time = info.displayTime;
        for (uint32_t i = 0; i < info.layerCount; ++i) {
            const auto* base = info.layers[i];
            if (!base) continue;
            switch (base->type) {
            case XR_TYPE_COMPOSITION_LAYER_PROJECTION: {
                const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
                if (packet.view_count || p.viewCount != WXR_BRIDGE_MAX_VIEWS || !p.views) return false;
                packet.space = (uint64_t)(uintptr_t)p.space;
                for (uint32_t j = 0; j < p.viewCount; ++j) {
                    const auto& v = p.views[j];
                    auto& out = packet.views[j];
                    if (!add(v.subImage, out.id, out.layer, out.rect)) return false;
                    memcpy(out.orientation, &v.pose.orientation, sizeof(out.orientation));
                    memcpy(out.position, &v.pose.position, sizeof(out.position));
                    memcpy(out.fov, &v.fov, sizeof(out.fov));
                }
                packet.view_count = p.viewCount;
                break;
            }
            case XR_TYPE_COMPOSITION_LAYER_QUAD: {
                const auto& q = *reinterpret_cast<const XrCompositionLayerQuad*>(base);
                if (!quad(q.subImage, q.space, q.pose, q.size.width, q.size.height,
                          q.eyeVisibility, q.layerFlags)) return false;
                break;
            }
            case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: {
                const auto& c = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
                const float w = c.radius * c.centralAngle;
                if (!quad(c.subImage, c.space, c.pose, w, c.aspectRatio > 0 ? w / c.aspectRatio : 1.0f,
                          c.eyeVisibility, c.layerFlags)) return false;
                break;
            }
            default: break;
            }
        }
        return packet.view_count || packet.quad_count;
    }
};

static bool upload(uint32_t id, uint32_t layer, const void* pixels, uint32_t pitch) {
    wxr_bridge_upload_args a{reinterpret_cast<uintptr_t>(pixels), id, layer, pitch};
    return !call(WXR_BRIDGE_UPLOAD, &a) && !a.result;
}

static bool present(const wxr_bridge_present_args& packet) {
    auto a = packet;
    if (call(WXR_BRIDGE_PRESENT, &a) || a.result) {
        if (a.result != VK_TIMEOUT && a.result != VK_NOT_READY) relayFailed = true;
        return false;
    }
    return a.sent != 0;
}

#include "direct_d3d12.h"
#include "direct_vk.h"

static bool stage(rt::Session& s, rt::Swapchain& chain, uint32_t layers) {
    auto* source = chain.images[chain.lastReleased].Get();
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    const bool msaa = desc.SampleDesc.Count != 1;
    if (!chain.staging || (msaa && !chain.resolve)) {
        desc.MipLevels = 1;
        desc.MiscFlags = 0;
        desc.SampleDesc = {1, 0};
        desc.BindFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.Format = typed(chain.format);
        if (FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &chain.staging))) return false;
        if (msaa) {
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.CPUAccessFlags = 0;
            desc.ArraySize = 1;
            if (FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &chain.resolve))) return false;
        }
    }
    auto* ctx = s.d3d11Context.Get();
    for (uint32_t slice = 0; slice < chain.arraySize; ++slice) {
        if (!(layers & (1u << slice))) continue;
        const UINT sub = D3D11CalcSubresource(0, slice, chain.mipCount);
        if (msaa) ctx->ResolveSubresource(chain.resolve.Get(), 0, source, sub, typed(chain.format));
        ctx->CopySubresourceRegion(chain.staging.Get(), slice, 0, 0, 0,
                                  msaa ? chain.resolve.Get() : source, msaa ? 0 : sub, nullptr);
    }
    return true;
}

// One synchronization point covers the game's rendering, every resolve
// and every staging copy. An event query covers older DXVK builds.
static bool finish11(rt::Session& s, DWORD timeout) {
    auto* ctx = s.d3d11Context.Get();
    if (!fence && !query) {
        ComPtr<ID3D11Device5> device;
        if (SUCCEEDED(s.d3d11Device.As(&device)) && SUCCEEDED(s.d3d11Context.As(&context4)))
            device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    }
    if (fence && FAILED(context4->Signal(fence.Get(), ++sequence))) fence.Reset();
    if (!fence) {
        D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
        if (!query && FAILED(s.d3d11Device->CreateQuery(&desc, &query))) return false;
        ctx->End(query.Get());
    }
    ctx->Flush();
    const auto start = GetTickCount64();
    do {
        if (fence) {
            const uint64_t completed = fence->GetCompletedValue();
            if (completed >= sequence) return completed != UINT64_MAX;
        } else {
            const HRESULT hr = ctx->GetData(query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_FALSE) return hr == S_OK;
        }
        if (GetTickCount64() == start) SwitchToThread();
        else Sleep(1);
    } while (GetTickCount64() - start < timeout);
    return false;
}

static bool submit11(Frame& frame) {
    auto& s = rt::g_session;
    bool coldResolve = false;
    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        auto& chain = *source.chain;
        coldResolve |= chain.sampleCount > 1 && !chain.resolve;
        if (!stage(s, chain, source.layers)) return false;
    }
    if ((frame.shared || frame.count) && !finish11(s, coldResolve ? 2000 : 100)) return false;
    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        auto& chain = *source.chain;
        for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
            if (!(source.layers & (1u << layer))) continue;
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(s.d3d11Context->Map(chain.staging.Get(), layer, D3D11_MAP_READ,
                                           D3D11_MAP_FLAG_DO_NOT_WAIT, &map))) return false;
            const bool ok = upload(chain.bridgeIds[chain.lastReleased], layer, map.pData, map.RowPitch);
            s.d3d11Context->Unmap(chain.staging.Get(), layer);
            if (!ok) return false;
            chain.uploaded |= 1u << layer;
        }
    }
    return present(frame.packet);
}

static bool submit(const XrFrameEndInfo& info, uint64_t number) {
    auto& s = rt::g_session;
    if (!directTransport || s.usesOpenGL || !init() || !info.layerCount) return false;
    Frame frame;
    bool sent = false;
    if (frame.collect(info, number)) {
        if (s.usesVulkan) sent = !frame.shared && submitVulkan(frame);
        else if (s.usesD3D12) sent = !frame.shared && submit12(frame);
        else if (s.d3d11Context) sent = submit11(frame);
    }
    if (sent) {
        missingSince = 0;
        if (previewActive && ++consecutive >= 2) {
            previewActive = false;
            Log("[WXR] Direct resumed");
        }
    } else {
        consecutive = 0;
        if (!missingSince) missingSince = GetTickCount64();
        if (!previewActive && GetTickCount64() - missingSince >= 2000) {
            previewActive = true;
            Log("[WXR] Direct unavailable, showing the preview while reconnecting");
        }
    }
    return !previewActive;
}

static void reset() {
    reset12();
    context4.Reset();
    fence.Reset();
    query.Reset();
    sequence = 0;
    relayFailed = false;
    missingSince = 0;
    consecutive = 0;
    previewActive = false;
}

} // namespace direct

static bool BridgeReady() {
    std::lock_guard<std::recursive_mutex> lock(direct::mutex);
    return direct::init();
}
