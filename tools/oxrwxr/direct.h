/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

// Included after the runtime's session and swapchain types. Keep all per-device
// objects on the session, since games often replace the device during startup.
#pragma once

namespace direct {

using Call = LONG (WINAPI*)(unsigned int, void*);
static HMODULE module;
static Call call;
static uint32_t capabilities;
static bool tried, legacy;
static std::timed_mutex bridgeMutex;

static bool init() {
    std::lock_guard lock(bridgeMutex);
    if (tried) return call != nullptr;
    tried = true;
    module = LoadLibraryA("wxr_bridge.dll");
    auto entry = module ? reinterpret_cast<Call>(GetProcAddress(module, "WxrBridgeCall")) : nullptr;
    if (!entry) {
        Logf("[Direct] wxr_bridge.dll unavailable (%lu)", GetLastError());
        return false;
    }
    wxr_bridge_init_args args{};
    args.abi = WXR_BRIDGE_ABI;
    wchar_t mode[16]{};
    const bool uploadOnly = GetEnvironmentVariableW(L"RIFTLIFT_WINLATOR_DIRECT", mode, 16) == 6 &&
                            wcscmp(mode, L"upload") == 0;
    if (uploadOnly) args.capabilities = WXR_BRIDGE_CAP_UPLOAD;
    LONG status = entry(WXR_BRIDGE_INIT, &args);
    if (uploadOnly) args.capabilities &= WXR_BRIDGE_CAP_UPLOAD;
    if (!status && args.result && !uploadOnly) {
        // Old Proton packages understand only shared NT handles.
        args = {};
        args.abi = WXR_BRIDGE_ABI_LEGACY;
        status = entry(WXR_BRIDGE_INIT, &args);
        legacy = true;
        args.capabilities = WXR_BRIDGE_CAP_GPU;
    }
    if (status || args.result || !args.capabilities) {
        Logf("[Direct] Init failed (%ld, %d): %s", status, args.result, args.message);
        return false;
    }
    capabilities = args.capabilities;
    call = entry;
    Logf("[Direct] %s (capabilities %#x)", args.message, capabilities);
    return true;
}

static void shutdown() {
    std::lock_guard lock(bridgeMutex);
    call = nullptr;
    if (module) FreeLibrary(module);
    module = nullptr;
    capabilities = 0;
    tried = legacy = false;
}

// Use the requested format for conversion. A typeless backing texture
// by itself cannot distinguish normalized, float and integer pixels.
static DXGI_FORMAT typedColor(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return format;
    }
}

static uint32_t vkFormat(DXGI_FORMAT format) {
    switch (typedColor(format)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default: return 0;
    }
}

// First method of DXVK's IDXGIVkInteropDevice, shared with its v1 extension.
// In WoW64, even asking for a shared texture can fail inside the driver before
// CreateTexture2D returns. Check DXVK's *actual* device before using NT handles.
struct InteropDevice : IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance*, VkPhysicalDevice*, VkDevice*) = 0;
};

static bool supportsSharing(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
                            VkFormat format, bool typeless) {
    if (!(capabilities & WXR_BRIDGE_CAP_GPU)) return false;
    const GUID iid{0xe2ef5fa5, 0xdc21, 0x4af7, {0x90,0xc4,0xf6,0x7e,0xf6,0xa0,0x93,0x23}};
    ComPtr<InteropDevice> dxvk;
    if (FAILED(device->QueryInterface(iid, reinterpret_cast<void**>(dxvk.GetAddressOf()))))
        return false;
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice logical{};
    dxvk->GetVulkanHandles(&instance, &physical, &logical);
    if (!instance || !logical || !physical || !vkGetDeviceProcAddr(logical, "vkGetMemoryWin32HandleKHR")) return false;
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> extensions(count);
    if (vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data()) != VK_SUCCESS) return false;
    if (std::none_of(extensions.begin(), extensions.end(), [](const auto& ext) {
            return !strcmp(ext.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        })) return false;

    // Advertising an extension does not mean this image can be exported.
    // DXVK uses OPAQUE_WIN32 for SHARED_NTHANDLE textures.
    auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    if (!query) return false;
    VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    info.pNext = &external;
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (typeless) info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkExternalImageFormatProperties features{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    properties.pNext = &features;
    return query(physical, &info, &properties) == VK_SUCCESS &&
           (features.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
           properties.imageFormatProperties.maxExtent.width >= desc.Width &&
           properties.imageFormatProperties.maxExtent.height >= desc.Height &&
           properties.imageFormatProperties.maxArrayLayers >= desc.ArraySize;
}

static void release(rt::Swapchain& chain) {
    if (chain.bridgeIds.empty()) return;
    std::lock_guard lock(bridgeMutex);
    if (!legacy) {
        for (uint32_t id : chain.bridgeIds) {
            wxr_bridge_release_args args{id, -1};
            if (call(WXR_BRIDGE_RELEASE, &args) || args.result)
                Logf("[Direct] Could not release slot %u (%d)", id, args.result);
        }
    }
    chain.bridgeIds.clear();
}

static bool importImage(rt::Swapchain& chain, uint32_t format, ID3D11Texture2D* texture, uint32_t flags) {
    HANDLE shared = nullptr;
    if (texture) {
        ComPtr<IDXGIResource1> resource;
        if (FAILED(texture->QueryInterface(IID_PPV_ARGS(&resource))) ||
            FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                               nullptr, &shared)) || !shared) return false;
    }
    wxr_bridge_import_args args{};
    args.nt_handle = reinterpret_cast<uintptr_t>(shared);
    args.width = chain.width;
    args.height = chain.height;
    args.layers = chain.arraySize;
    args.vk_format = format;
    args.flags = flags;
    args.id = UINT32_MAX;
    LONG status;
    {
        std::lock_guard lock(bridgeMutex);
        status = call(WXR_BRIDGE_IMPORT, &args);
    }
    if (shared) CloseHandle(shared);
    if (status || args.result || args.id == UINT32_MAX) {
        Logf("[Direct] %s import failed (%ld, %d): %s", texture ? "GPU" : "Upload", status, args.result, args.message);
        return false;
    }
    chain.bridgeIds.push_back(args.id);
    return true;
}

static bool attach(rt::Swapchain& chain, uint32_t format, bool shared, uint32_t flags = 0) {
    if (!shared && !(capabilities & WXR_BRIDGE_CAP_UPLOAD)) return false;
    for (uint32_t i = 0; i < chain.imageCount; ++i) {
        if (!importImage(chain, format, shared ? chain.images[i].Get() : nullptr, flags)) {
            release(chain);
            return false;
        }
    }
    chain.upload = !shared;
    Logf("[Direct] %s %ux%u, %u layers, %u images", shared ? "Shared" : "Upload",
         chain.width, chain.height, chain.arraySize, chain.imageCount);
    return true;
}

// Slot pressure or a transient gralloc failure must not poison the
// swapchain. Keep usable game textures and retry when a slot becomes free.
static void attachUpload(rt::Swapchain& chain, uint32_t format) {
    if (attach(chain, format, false)) {
        chain.retryFormat = 0;
        chain.uploaded = 0;
    } else {
        chain.retryFormat = format;
        chain.retryAfter = GetTickCount64() + 500;
    }
}

static bool createTextures(rt::Swapchain& chain, D3D11_TEXTURE2D_DESC desc, bool shared) {
    if (shared) desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (uint32_t i = 0; i < chain.imageCount; ++i) {
        ComPtr<ID3D11Texture2D> texture;
        HRESULT hr = rt::g_session.d3d11Device->CreateTexture2D(&desc, nullptr, &texture);
        if (FAILED(hr)) {
            Logf("[Direct] CreateTexture2D[%u] failed (%#x, shared=%d)", i, (unsigned)hr, shared);
            return false;
        }
        chain.images.push_back(std::move(texture));
    }
    return true;
}

// The first transfer may commit the staging buffer's pages or compile a
// resolve shader. Give it a separate budget without slowing later timeouts.
static constexpr DWORD FrameTimeoutMs = 100;
static constexpr DWORD FirstTransferTimeoutMs = 2000;

// Reusing an auto-reset event can also wake us for a previous frame
// that missed the deadline. Only the fence value proves completion.
template<typename Fence>
static bool waitForFence(Fence* fence, UINT64 value, HANDLE event, DWORD timeout = FrameTimeoutMs) {
    UINT64 completed = fence->GetCompletedValue();
    if (completed >= value) return completed != UINT64_MAX;
    if (!timeout) return false; // A poll must not register a new event waiter.
    if (timeout == INFINITE)
        return SUCCEEDED(fence->SetEventOnCompletion(value, nullptr)) &&
               fence->GetCompletedValue() != UINT64_MAX;
    if (!event || FAILED(fence->SetEventOnCompletion(value, event))) return false;
    const ULONGLONG deadline = GetTickCount64() + timeout;
    while ((completed = fence->GetCompletedValue()) < value) {
        const auto now = GetTickCount64();
        if (now >= deadline ||
            WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) return false;
    }
    return completed != UINT64_MAX;
}

static bool signalShared(rt::Session& s) {
    if (!s.directFence && !s.directQuery) {
        ComPtr<ID3D11Device5> device;
        if (SUCCEEDED(s.d3d11Device.As(&device)) && SUCCEEDED(s.d3d11Context.As(&s.directContext)))
            device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.directFence));
    }
    if (s.directFence && SUCCEEDED(s.directContext->Signal(s.directFence.Get(), ++s.directValue))) {
        s.d3d11Context->Flush();
        return true;
    }
    return false;
}

static bool waitForContext(rt::Session& s, DWORD timeout) {
    auto& query = s.directQuery;
    D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
    if (!query && FAILED(s.d3d11Device->CreateQuery(&desc, &query))) return false;
    s.d3d11Context->End(query.Get());
    s.d3d11Context->Flush();
    ULONGLONG start = GetTickCount64();
    HRESULT hr;
    while ((hr = s.d3d11Context->GetData(query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
        if (GetTickCount64() - start >= timeout) return false;
        SwitchToThread();
    }
    return hr == S_OK;
}

// A handle can open on a second device yet expose stale or empty storage.
// Drivers can forward CPU updates yet lose GPU renders, so verify a render-
// target clear. Test the actual first texture before giving
// it to the game. No probe frame is sent to the headset.
static bool verifySharing(rt::Session& s, rt::Swapchain& chain) {
    auto* image = chain.images.front().Get();
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    view.Format = typedColor(chain.format);
    view.ViewDimension = chain.arraySize == 1 ? D3D11_RTV_DIMENSION_TEXTURE2D : D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    if (chain.arraySize > 1) view.Texture2DArray.ArraySize = chain.arraySize;
    ComPtr<ID3D11RenderTargetView> target;
    if (FAILED(s.d3d11Device->CreateRenderTargetView(image, &view, &target))) return false;

    constexpr float green[]{0, 1, 0, 1};
    s.d3d11Context->ClearRenderTargetView(target.Get(), green);
    if (signalShared(s)) {
        HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        bool ready = event && waitForFence(s.directFence.Get(), s.directValue, event, FirstTransferTimeoutMs);
        if (event) CloseHandle(event);
        if (!ready) return false;
    } else if (!waitForContext(s, FirstTransferTimeoutMs)) return false;
    wxr_bridge_readback_args probe{};
    probe.id = chain.bridgeIds.front();
    {
        std::lock_guard lock(bridgeMutex);
        if (call(WXR_BRIDGE_VERIFY_CLEAR, &probe) || probe.result || !probe.checked || probe.mismatches) {
            Logf("[Direct] Shared texture check failed (%u/%u mismatches): %s",
                 probe.mismatches, probe.checked, probe.message);
            return false;
        }
    }
    constexpr float blank[4]{};
    s.d3d11Context->ClearRenderTargetView(target.Get(), blank);
    return true;
}

static bool createD3D11(rt::Swapchain& chain, const D3D11_TEXTURE2D_DESC& desc, bool allowDirect) {
    const uint32_t format = allowDirect && chain.arraySize <= WXR_BRIDGE_MAX_VIEWS && directTransport
                          ? vkFormat(chain.format) : 0;
    const bool enabled = format && init();
    const bool typeless = desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    const bool srgb = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool shareable = typeless || (srgb && !legacy) ||
                           desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    // A typed sRGB image needs an exactly matching import. The host copies
    // encoded RGBA directly. BGRA needs channel conversion and uses upload.
    const auto sharedFormat = srgb ? VK_FORMAT_R8G8B8A8_SRGB : static_cast<VkFormat>(format);
    auto& session = rt::g_session;
    if (enabled && shareable && desc.SampleDesc.Count == 1 && desc.MipLevels == 1 &&
        !session.sharingFailed && supportsSharing(session.d3d11Device.Get(), desc, sharedFormat, typeless)) {
        uint32_t flags = (typeless ? WXR_BRIDGE_IMPORT_MUTABLE_FORMAT : 0) |
                         ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) ? WXR_BRIDGE_IMPORT_STORAGE : 0);
        if (createTextures(chain, desc, true) && attach(chain, sharedFormat, true, flags)) {
            if (legacy || verifySharing(session, chain)) return true;
            release(chain);
        }
        // Roll back the whole chain. Mixing shared and private images would
        // drop every frame whose index happened to hit a failed import.
        chain.images.clear();
        session.sharingFailed = true;
    }
    if (!createTextures(chain, desc, false)) return false;
    if (enabled && (capabilities & WXR_BRIDGE_CAP_UPLOAD)) attachUpload(chain, format);
    return true;
}

// Only the producer of the current frame touches this state. EndFrame
// waits for the previous sender before consulting it. A brief reconnect or
// cold shader must not toggle the preview, and one successful probe after a
// failed Android import does not yet mean that Direct has recovered.
struct Delivery {
    ULONGLONG unavailableSince = 0;
    bool preview = false;
    bool probing = false;

    void record(bool sent) {
        if (sent) {
            if (preview && !probing) { probing = true; return; }
            if (preview) Log("[Direct] Connection restored");
            *this = {};
            return;
        }
        probing = false;
        const ULONGLONG now = GetTickCount64();
        if (!unavailableSince) unavailableSince = now;
        if (!preview && now - unavailableSince >= 2000) {
            Log("[Direct] No delivery for two seconds, using preview while reconnecting");
            preview = true;
        }
    }
};
static Delivery delivery;

static bool present(wxr_bridge_present_args& frame) {
    std::lock_guard lock(bridgeMutex);
    LONG status = call(WXR_BRIDGE_PRESENT, &frame);
    if (frame.frame <= 3 || frame.frame % 300 == 0 || status || frame.result)
        Logf("[Direct] Frame %llu: %u eyes, %u panels, sent=%u, status=%ld, result=%d",
             (unsigned long long)frame.frame, frame.view_count, frame.quad_count, frame.sent, status, frame.result);
    // A disconnect does not mean GPU sharing failed. This same chain
    // will be registered with the next listener on a later submission.
    const bool success = !status && !frame.result;
    delivery.record(success && frame.sent);
    return success;
}

static bool references(const wxr_bridge_present_args& frame, uint32_t id) {
    for (uint32_t i = 0; i < frame.view_count; ++i) if (frame.views[i].id == id) return true;
    for (uint32_t i = 0; i < frame.quad_count; ++i) if (frame.quads[i].id == id) return true;
    return false;
}

// One pending frame at most. A texture may be acquired again before the
// previous sender has read it. xrWaitSwapchainImage must wait in that case.
struct Sender {
    std::mutex mutex;
    std::condition_variable changed;
    HANDLE thread = nullptr;
    bool busy = false, quit = false, failed = false;
    wxr_bridge_present_args frame{};
    ComPtr<ID3D11Fence> fence;
    UINT64 value = 0;

    bool wait(uint32_t id = UINT32_MAX, XrDuration timeout = XR_INFINITE_DURATION) {
        std::unique_lock<std::mutex> lock(mutex);
        auto ready = [&] { return !busy || (id != UINT32_MAX && !references(frame, id)); };
        if (timeout != XR_INFINITE_DURATION)
            return changed.wait_for(lock, std::chrono::nanoseconds(timeout), ready);
        changed.wait(lock, ready);
        return true;
    }

    static DWORD WINAPI run(void* arg) {
        auto& sender = *static_cast<Sender*>(arg);
        HANDLE event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        std::unique_lock<std::mutex> lock(sender.mutex);
        for (;;) {
            sender.changed.wait(lock, [&] { return sender.busy || sender.quit; });
            if (!sender.busy) break;
            auto next = sender.frame;
            auto gate = std::move(sender.fence);
            UINT64 target = sender.value;
            lock.unlock();
            const bool ready = waitForFence(gate.Get(), target, event);
            gate.Reset();
            if (!ready) {
                delivery.record(false);
                Log("[Direct] Fence unavailable or timed out, discarding incomplete frame");
            }
            bool success = ready && present(next);
            lock.lock();
            // A single late fence or VK_TIMEOUT during shader warmup
            // must not permanently disable GPU sharing.
            sender.failed = ready && !success && next.result != VK_TIMEOUT;
            sender.busy = false;
            sender.changed.notify_all();
        }
        lock.unlock();
        if (event) CloseHandle(event);
        return 0;
    }

    bool submit(const wxr_bridge_present_args& next, ID3D11Fence* gate, UINT64 target) {
        std::unique_lock<std::mutex> lock(mutex);
        if (!thread) thread = CreateThread(nullptr, 0, run, this, 0, nullptr);
        if (!thread || failed || quit || busy) return false;
        frame = next;
        fence = gate;
        value = target;
        busy = true;
        changed.notify_all();
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!thread) { failed = false; return; }
            quit = true;
            changed.notify_all();
        }
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        thread = nullptr;
        quit = failed = false;
    }
};
static Sender sender;

// A successful PRESENT can return a sync FD before Vulkan has finished
// reading the shared source. Give the sender and relay one timeout budget.
static XrResult waitShared(uint32_t id, XrDuration timeout) {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    if (!sender.wait(id, timeout)) return XR_TIMEOUT_EXPIRED;
    if (!(capabilities & WXR_BRIDGE_CAP_WAIT)) return XR_SUCCESS;
    const auto remaining = [&] {
        auto elapsed = duration_cast<nanoseconds>(steady_clock::now() - start).count();
        return std::max<XrDuration>(timeout - elapsed, 0);
    };
    std::unique_lock lock(bridgeMutex, std::defer_lock);
    if (timeout == XR_INFINITE_DURATION) lock.lock();
    else if (!lock.try_lock_for(nanoseconds(remaining()))) return XR_TIMEOUT_EXPIRED;
    wxr_bridge_wait_args args{timeout == XR_INFINITE_DURATION ? UINT64_MAX : uint64_t(remaining()), id, -1};
    if (call(WXR_BRIDGE_WAIT, &args)) return XR_ERROR_RUNTIME_FAILURE;
    if (args.result == VK_TIMEOUT) return XR_TIMEOUT_EXPIRED;
    return args.result == VK_SUCCESS ? XR_SUCCESS : XR_ERROR_RUNTIME_FAILURE;
}

static bool submitShared(rt::Session& s, wxr_bridge_present_args& frame) {
    if (signalShared(s)) {
        if (sender.submit(frame, s.directFence.Get(), s.directValue)) return true;
    }

    // Only the calling thread can poll a query on the immediate context.
    // Never present before completion or leave a pending query on an old device.
    s.directFence.Reset();
    s.directContext.Reset();
    if (!waitForContext(s, FrameTimeoutMs)) return false;
    const bool success = present(frame);
    sender.failed = !success && frame.result != VK_TIMEOUT;
    return success;
}

static bool upload(uint32_t id, uint32_t layer, const void* pixels, uint32_t pitch) {
    wxr_bridge_upload_args args{reinterpret_cast<uintptr_t>(pixels), id, layer, pitch, -1};
    std::lock_guard lock(bridgeMutex);
    return !call(WXR_BRIDGE_UPLOAD, &args) && !args.result;
}

// One readback is in flight at a time. A dropped frame can still be using
// the game's images on the GPU, even after xrEndFrame has returned.
static std::optional<wxr_bridge_present_args> lateReadback;

#include "direct_d3d12.h"
#include "direct_vk.h"

static XrResult waitReadback(uint32_t id, XrDuration timeout) {
    if (!lateReadback || !references(*lateReadback, id)) return XR_SUCCESS;
    auto& s = rt::g_session;
    if (s.usesVulkan) {
        auto result = waitVulkan(s, timeout == XR_INFINITE_DURATION ? UINT64_MAX : uint64_t(timeout));
        if (result == VK_TIMEOUT) return XR_TIMEOUT_EXPIRED;
        if (result != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;
    } else if (s.usesD3D12) {
        DWORD ms = timeout == XR_INFINITE_DURATION ? INFINITE :
            DWORD(std::min<uint64_t>((uint64_t(timeout) + 999999) / 1000000, INFINITE - 1));
        if (!waitD3D12(s.direct12, ms)) {
            if (s.direct12.fence->GetCompletedValue() == UINT64_MAX || ms == INFINITE)
                return XR_ERROR_RUNTIME_FAILURE;
            return XR_TIMEOUT_EXPIRED;
        }
    }
    lateReadback.reset();
    return XR_SUCCESS;
}

// Stage only the base mip of submitted layers. Queue all copies before the
// first Map so both eyes can be rendered and transferred in parallel.
static bool stageD3D11(rt::Swapchain& chain, uint32_t layers) {
    auto& s = rt::g_session;
    auto* image = chain.images[chain.lastReleased].Get();
    D3D11_TEXTURE2D_DESC desc{};
    image->GetDesc(&desc);
    const bool multisampled = desc.SampleDesc.Count > 1;
    if (!chain.staging) {
        desc.MipLevels = 1;
        desc.SampleDesc = {1, 0};
        desc.MiscFlags = desc.BindFlags = 0;
        if (multisampled && FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &chain.resolved))) return false;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &chain.staging))) return false;
    }
    for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
        if (!(layers & (1u << layer))) continue;
        UINT source = D3D11CalcSubresource(0, layer, chain.mipCount);
        if (multisampled) {
            s.d3d11Context->ResolveSubresource(chain.resolved.Get(), layer, image, source, typedColor(chain.format));
        }
        s.d3d11Context->CopySubresourceRegion(chain.staging.Get(), layer, 0, 0, 0,
                multisampled ? chain.resolved.Get() : image, multisampled ? layer : source, nullptr);
    }
    return true;
}

static bool uploadD3D11(rt::Swapchain& chain, uint32_t layers) {
    auto* ctx = rt::g_session.d3d11Context.Get();
    for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
        if (!(layers & (1u << layer))) continue;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(chain.staging.Get(), layer, D3D11_MAP_READ, 0, &mapped))) return false;
        bool ok = upload(chain.bridgeIds[chain.lastReleased], layer, mapped.pData, mapped.RowPitch);
        ctx->Unmap(chain.staging.Get(), layer);
        if (!ok) return false;
    }
    return true;
}

struct Frame {
    struct Source {
        rt::Swapchain* chain;
        uint32_t layers;
    } sources[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS]{};
    uint32_t count = 0;
    bool shared = false;
    wxr_bridge_present_args packet{};

    bool slot(const XrSwapchainSubImage& image, uint32_t& id) {
        auto it = rt::g_swapchains.find(image.swapchain);
        if (it == rt::g_swapchains.end()) return false;
        auto& chain = it->second;
        if (chain.lastReleased >= chain.imageCount || image.imageArrayIndex >= chain.arraySize)
            return false;
        if (chain.retryFormat && GetTickCount64() >= chain.retryAfter) {
            attachUpload(chain, chain.retryFormat);
        } else if (sender.failed && !chain.upload && !chain.bridgeIds.empty() &&
                   (capabilities & WXR_BRIDGE_CAP_UPLOAD)) {
            rt::g_session.sharingFailed = true;
            release(chain);
            attachUpload(chain, vkFormat(chain.format));
        }
        if (chain.lastReleased >= chain.bridgeIds.size()) return false;
        id = chain.bridgeIds[chain.lastReleased];
        if (!chain.upload) shared = true;
        else {
            uint32_t i = 0;
            while (i < count && sources[i].chain != &chain) ++i;
            if (i == count) {
                if (count == std::size(sources)) return false;
                sources[count++].chain = &chain;
            }
            sources[i].layers |= (1u << image.imageArrayIndex) & ~chain.uploaded;
        }
        return true;
    }

    bool submit() {
        auto& s = rt::g_session;
        if (s.usesD3D12) return submitD3D12(*this);
        if (s.usesVulkan) return submitVulkan(*this);
        for (uint32_t i = 0; i < count; ++i) {
            auto& source = sources[i];
            if (source.layers && !stageD3D11(*source.chain, source.layers)) return false;
        }
        for (uint32_t i = 0; i < count; ++i) {
            auto& source = sources[i];
            if (!source.layers) continue;
            if (!uploadD3D11(*source.chain, source.layers)) return false;
            source.chain->uploaded |= source.layers;
        }
        // Map only synchronizes the source being read. Shared images in
        // the same frame still need an explicit completion signal.
        return shared ? submitShared(s, packet) : present(packet);
    }
};

} // namespace direct

static bool BridgeReady() { return direct::init(); }
