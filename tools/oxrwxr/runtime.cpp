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

#include "WinXrApiUDP.h"
#include "wxr_bridge.h"

// WinlatorXR OpenXR runtime. The embedded host receives whole stereo
// frames and game layers over Direct. Desktop preview remains available.

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_OPENGL
#define XR_USE_GRAPHICS_API_VULKAN
#define VK_USE_PLATFORM_WIN32_KHR

#include <windows.h>
#include <winuser.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_6.h>

#include <winsock2.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <io.h>
#include <iostream>
#include <locale>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <ws2tcpip.h>
#include <xr_linear.h>
// New defines
#define D3DX12_COLOR_F(r, g, b, a) { (FLOAT)(r), (FLOAT)(g), (FLOAT)(b), (FLOAT)(a) }
#define D3D11_COLOR_ARGB(a, r, g, b) ((UINT)(((a) << 24) | ((r) << 16) | ((g) << 8) | (b)))


// OpenGL headers - minimal definitions for what we need
#include <GL/gl.h>

// OpenGL extension constants and types (from glext.h / wglext.h)
// We define these inline since Windows doesn't ship with glext.h
#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB8_ALPHA8                   0x8C43
#endif
#ifndef GL_RGBA8
#define GL_RGBA8                          0x8058
#endif
#ifndef GL_BGRA
#define GL_BGRA                           0x80E1
#endif
#ifndef GL_RGBA16F
#define GL_RGBA16F                        0x881A
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F                        0x8814
#endif
#ifndef GL_RGB10_A2
#define GL_RGB10_A2                       0x8059
#endif
#ifndef GL_DEPTH_COMPONENT32F
#define GL_DEPTH_COMPONENT32F             0x8CAC
#endif
#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8               0x88F0
#endif
#ifndef GL_DEPTH_COMPONENT16
#define GL_DEPTH_COMPONENT16              0x81A5
#endif
#ifndef GL_DEPTH_STENCIL
#define GL_DEPTH_STENCIL                  0x84F9
#endif
#ifndef GL_UNSIGNED_INT_24_8
#define GL_UNSIGNED_INT_24_8              0x84FA
#endif
#ifndef GL_TEXTURE_2D_ARRAY
#define GL_TEXTURE_2D_ARRAY               0x8C1A
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                    0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0              0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE           0x8CD5
#endif

// Function pointer types for GL extension functions
typedef void (APIENTRY *PFNGLTEXIMAGE3DPROC)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const void* pixels);
typedef void (APIENTRY *PFNGLGENFRAMEBUFFERSPROC)(GLsizei n, GLuint* framebuffers);
typedef void (APIENTRY *PFNGLDELETEFRAMEBUFFERSPROC)(GLsizei n, const GLuint* framebuffers);
typedef void (APIENTRY *PFNGLBINDFRAMEBUFFERPROC)(GLenum target, GLuint framebuffer);
typedef void (APIENTRY *PFNGLFRAMEBUFFERTEXTURE2DPROC)(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
typedef GLenum (APIENTRY *PFNGLCHECKFRAMEBUFFERSTATUSPROC)(GLenum target);
typedef void (APIENTRY *PFNGLREADPIXELSPROC)(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void* pixels);
typedef void (APIENTRY *PFNGLGETTEXTURESUBIMAGEPROC)(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, GLsizei bufSize, void* pixels);

// GL function pointers (loaded at runtime)
static PFNGLTEXIMAGE3DPROC g_glTexImage3D = nullptr;
static PFNGLGENFRAMEBUFFERSPROC g_glGenFramebuffers = nullptr;
static PFNGLDELETEFRAMEBUFFERSPROC g_glDeleteFramebuffers = nullptr;
static PFNGLBINDFRAMEBUFFERPROC g_glBindFramebuffer = nullptr;
static PFNGLFRAMEBUFFERTEXTURE2DPROC g_glFramebufferTexture2D = nullptr;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC g_glCheckFramebufferStatus = nullptr;
static PFNGLGETTEXTURESUBIMAGEPROC g_glGetTextureSubImage = nullptr;
static bool g_glGetTextureSubImageLoaded = false;

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_reflection.h>
#include <openxr/openxr_loader_negotiation.h>

using Microsoft::WRL::ComPtr;

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "opengl32.lib")

// Logging is optional. A read-only or unmapped D: must not prevent a game
// from creating a runtime. Open once and serialize writes from the sender.
static void Log(const char* msg) {
    static std::mutex mutex;
    static std::unique_ptr<FILE, decltype(&fclose)> log([]() -> FILE* {
        std::error_code error;
        std::filesystem::create_directories(R"(D:\Winlator\oxrwxr\logs)", error);
        return error ? nullptr : fopen(R"(D:\Winlator\oxrwxr\logs\openxr_wxr.log)", "w");
    }(), fclose);
    if (IsDebuggerPresent()) OutputDebugStringA(msg);
    if (log) {
        std::lock_guard<std::mutex> lock(mutex);
        fputs(msg, log.get());
        if (*msg && msg[strlen(msg) - 1] != '\n') fputc('\n', log.get());
        fflush(log.get());
    }
}
static void Log(const std::string& msg) { Log(msg.c_str()); }
__attribute__((format(printf, 1, 2)))
static void Logf(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Log(buf);
}

// Helper to load glTexImage3D (OpenGL 1.2+ function not in Windows GL headers)
static bool EnsureGLTexImage3D() {
    if (g_glTexImage3D) return true;
    g_glTexImage3D = (PFNGLTEXIMAGE3DPROC)wglGetProcAddress("glTexImage3D");
    if (!g_glTexImage3D) {
        Log("[SimXR] Failed to load glTexImage3D");
        return false;
    }
    return true;
}

static bool EnsureGLFramebufferFuncs() {
    if (g_glGenFramebuffers) return true;
    g_glGenFramebuffers = (PFNGLGENFRAMEBUFFERSPROC)wglGetProcAddress("glGenFramebuffers");
    g_glDeleteFramebuffers = (PFNGLDELETEFRAMEBUFFERSPROC)wglGetProcAddress("glDeleteFramebuffers");
    g_glBindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)wglGetProcAddress("glBindFramebuffer");
    g_glFramebufferTexture2D = (PFNGLFRAMEBUFFERTEXTURE2DPROC)wglGetProcAddress("glFramebufferTexture2D");
    g_glCheckFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)wglGetProcAddress("glCheckFramebufferStatus");
    if (!g_glGenFramebuffers || !g_glDeleteFramebuffers || !g_glBindFramebuffer ||
        !g_glFramebufferTexture2D || !g_glCheckFramebufferStatus) {
        Log("[SimXR] Failed to load GL framebuffer functions");
        return false;
    }
    return true;
}

// Helper function to convert a typed format to typeless
static DXGI_FORMAT ToTypeless(DXGI_FORMAT format) {
    switch (format) {
        // R8G8B8A8 family
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;

        // B8G8R8A8 family
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;

        // R16G16B16A16 family
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;

        // R32G32B32A32 family
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return DXGI_FORMAT_R32G32B32A32_TYPELESS;

        // R10G10B10A2 family
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;

        // Sampled depth resources use separate typed depth and shader views.
        case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_TYPELESS;
        default:
            return format;
    }
}

static XrResult write_str(const char *str, uint32_t cap, uint32_t *count, char *buf)
{
    if (!count || (cap && !buf)) return XR_ERROR_VALIDATION_FAILURE;
    uint32_t n = (uint32_t)strlen(str) + 1;
    *count = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buf, str, n);
    return XR_SUCCESS;
}

//----------------
//OXRWXR CHANGE:
//----------------
// Create global variables
static bool disable2DLayer = false;
static bool disableRightEye = false;
static bool disableWindow = false;
static bool legacyInputMatching = false;
static bool monoRendering = false;
static bool verboseLogging = false;
static bool directTransport = false;
// Profile picked over the ranking when the app suggested it, e.g. "/oculus/touch_controller"
static std::string preferredProfile;
static bool sendHaptics = true;

static WinXrApiUDP* udpReader;
static std::atomic<uintptr_t> nextSpace{100}; // Reference and action spaces share one host namespace.

static std::string hmdMake;
static std::string hmdModel;

static bool isVR = false;
static float toRadians = 3.14159265f / 180.0f;

static float IPDVal;
static float FOVH = -1;
static float FOVV = -1;

static int OpenXRFrameID = 0;
static int ViewportWidth = 1280;
static int ViewportHeight = 720;
static int DirectEyeWidth = 0;   // Per-eye size for direct transport from the host (headset x render scale), 0 if none
static int DirectEyeHeight = 0;
static bool BridgeReady();

static XrVector2f makeXrVector2f(float x, float y) {
    XrVector2f vec;
    vec.x = x;
    vec.y = y;
    return vec;
}

static bool parseBool(const std::string str) {
    size_t pos = str.find('=');
    if (pos == std::string::npos) return false;

    std::string value = str.substr(pos + 1);
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
    return value == "true" || value == "1" || value == "yes" || value == "t";
}

static bool compareValue(const std::string str, const std::string compareTo) {
    size_t pos = str.find('=');
    if (pos == std::string::npos) return false;

    std::string value = str.substr(pos + 1);
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
    std::string compareToLower = compareTo;
    std::transform(compareToLower.begin(), compareToLower.end(), compareToLower.begin(), [](unsigned char c) { return std::tolower(c); });
    return value == compareToLower;
}

static bool compareKey(const std::string str, const std::string compareTo) {
    size_t pos = str.find('=');
    if (pos == std::string::npos) return false;

    std::string key = str.substr(0, pos);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
    std::string compareToLower = compareTo;
    std::transform(compareToLower.begin(), compareToLower.end(), compareToLower.begin(), [](unsigned char c) { return std::tolower(c); });
    return key == compareToLower;
}

static XrTime ClockNow();

// Runtime state
namespace rt {

struct Swapchain;

// Forward declarations
static std::mutex g_eventMutex;
static std::deque<XrEventDataBuffer> g_eventQueue;

template<typename Event>
static void enqueue(const Event& event) {
    static_assert(sizeof(Event) <= sizeof(XrEventDataBuffer));
    std::lock_guard<std::mutex> lock(g_eventMutex);
    auto& buf = g_eventQueue.emplace_back();
    std::memcpy(&buf, &event, sizeof(event));
}

static void PushState(XrSession session, XrSessionState state) {
    XrEventDataSessionStateChanged event{XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
    event.session = session;
    event.state = state;
    event.time = ClockNow();
    enqueue(event);
}

// Global adapter LUID that we'll use consistently
static LUID g_adapterLuid = {};
static bool g_adapterLuidSet = false;

// Global persistent window that survives session creation/destruction
static HWND g_persistentWindow = nullptr;
static std::mutex g_windowMutex;
static bool g_windowClassRegistered = false;
static std::map<XrSpace, XrPosef> g_referenceSpacePose;
static std::map<XrSpace, XrReferenceSpaceType> g_referenceSpaceType;
struct LocatedSpace {
    XrSpaceLocationFlags flags{};
    XrPosef pose{{0, 0, 0, 1}, {}};
    XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
};
static std::map<std::pair<XrSpace, XrSpace>, LocatedSpace> g_locateSpaces;
static std::atomic<bool> g_spacesChanged{false};
enum class LocationStream { Idle, Requested, Started };
static LocationStream g_locationStream = LocationStream::Idle;

static PFN_vkGetInstanceProcAddr g_app_vk_gipa = nullptr;
static VkInstance g_app_vk_instance = VK_NULL_HANDLE;
static XrCompositionLayerProjection g_last_proj;

struct Instance {
    XrInstance handle{(XrInstance)1};
    std::vector<std::string> enabledExtensions;
    XrVersion apiVersion{XR_API_VERSION_1_0};
};

struct Direct12 {
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    UINT64 value = 0;
};

struct Session {
    XrSession handle{XR_NULL_HANDLE};

    // Vulkan support
    VkInstance vkInstance{VK_NULL_HANDLE};
    VkPhysicalDevice vkPhysicalDevice{VK_NULL_HANDLE};
    VkDevice vkDevice{VK_NULL_HANDLE};
    uint32_t vkQueueFamilyIndex{0};
    uint32_t vkQueueIndex{0};
    VkQueue vkQueue{VK_NULL_HANDLE};
    VkCommandPool vkCmdPool{VK_NULL_HANDLE};
    VkFence vkAcquireFence{};
    VkCommandBuffer vkUploadCmd{};
    VkFence vkUploadFence{};
    bool vkUploadPending{};
    struct {
        VkBuffer handle{};
        VkDeviceMemory memory{};
        uint8_t* pixels{};
        VkDeviceSize capacity{};
        bool coherent{};
    } vkUpload;
    bool usesVulkan{false};

    // OpenGL support
    HDC glDC{nullptr};
    HGLRC glRC{nullptr};
    bool usesOpenGL{false};

    // DX11 support
    ComPtr<ID3D11Device> d3d11Device;
    ComPtr<ID3D11DeviceContext> d3d11Context;
    bool sharingFailed = false;
    ComPtr<ID3D11Fence> directFence;
    ComPtr<ID3D11DeviceContext4> directContext;
    ComPtr<ID3D11Query> directQuery;
    UINT64 directValue{0};
    // DX12 support
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D12CommandQueue> d3d12Queue;
    bool usesD3D12{false};
    Direct12 direct12;

    // DX12 preview resources
    ComPtr<IDXGISwapChain3> previewSwapchain12;
    ComPtr<ID3D12DescriptorHeap> previewRTVHeap;
    std::vector<ComPtr<ID3D12Resource>> previewBackbuffers;
    UINT previewRTVDescriptorSize{0};
    ComPtr<ID3D12DescriptorHeap> previewSRVHeap;
    ComPtr<ID3D12RootSignature> previewRoot;
    ComPtr<ID3D12PipelineState> previewPipelines[3];
    ComPtr<ID3D12CommandAllocator> previewCmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> previewCmdList;
    ComPtr<ID3D12Fence> previewFence;
    HANDLE previewFenceEvent{nullptr};
    UINT64 previewFenceValue{0};

    // Vulkan preview resources
    VkSurfaceKHR vkPreviewSurface{};
    VkSwapchainKHR vkPreviewSwapchain{};
    VkExtent2D vkPreviewExtent{};
    VkFormat vkPreviewFormat{};
    VkBuffer vkSyncBuffer = VK_NULL_HANDLE;
    VkDeviceMemory vkSyncBufferMemory = VK_NULL_HANDLE;
    // Per preview image, so the blit can be handed to the present instead of waited on: the
    // semaphore orders blit before present on the GPU, the fence says when the command buffer of
    // that image is free to record into again, and both are created once with the swapchain.
    std::vector<VkImage> vkPreviewImages;
    std::vector<VkCommandBuffer> vkBlitCmds;
    std::vector<VkSemaphore> vkBlitDone;
    std::vector<VkFence> vkBlitFences;
    std::vector<bool> vkBlitSubmitted;

    // Blit resources
    ComPtr<ID3D11VertexShader> blitVS;
    ComPtr<ID3D11PixelShader> blitPS;
    ComPtr<ID3D11Buffer> blitConstantBuffer;
    ComPtr<ID3D11SamplerState> samplerState;
    ComPtr<ID3D11RasterizerState> noCullRS;  // Rasterizer state with culling disabled
    ComPtr<ID3D11BlendState> quadBlend[3];   // Quad layers: opaque, premultiplied, unpremultiplied alpha
    ComPtr<ID3D11Buffer> blitVertices;
    ComPtr<ID3D11InputLayout> blitLayout;

    // Desktop preview window (no thread - handled on main thread)
    HWND hwnd{nullptr};
    std::atomic<bool> isFocused{false};
    ComPtr<IDXGISwapChain1> previewSwapchain;
    bool bitmapPreview{false};
    ComPtr<ID3D11Texture2D> previewTarget, previewReadback;
    std::unique_ptr<Swapchain> previewCopy12;
    ComPtr<ID3D12Resource> previewReadback12;
    UINT previewWidth{(UINT)ViewportWidth};
    UINT previewHeight{(UINT)ViewportHeight};
    int previewFormat = (int)DXGI_FORMAT_UNKNOWN;  // Track format for matching
    std::mutex previewMutex;
};

struct BlitConstants {
    float uvMinX;
    float uvMinY;
    float uvMaxX;
    float uvMaxY;
};

struct Swapchain {
    XrSwapchain handle{(XrSwapchain)1};
    DXGI_FORMAT format{DXGI_FORMAT_R8G8B8A8_UNORM};
    uint32_t width{0}, height{0}, arraySize{2};
    uint32_t mipCount{1};
    // Backend type and images
    enum class Backend { D3D11, D3D12, OpenGL, Vulkan } backend{Backend::D3D11};
    std::vector<ComPtr<ID3D11Texture2D>> images;      // D3D11 path
    ComPtr<ID3D12Heap> imageHeap12;
    std::vector<ComPtr<ID3D12Resource>> images12;     // D3D12 path
    D3D12_RESOURCE_STATES imageState12 = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ComPtr<ID3D12Resource> resolved12;
    UINT64 readbackSize = 0, readbackOffset = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint[WXR_BRIDGE_MAX_VIEWS]{};
    std::vector<GLuint> imagesGL;                     // OpenGL path
    GLenum glInternalFormat{GL_RGBA8};                // OpenGL internal format
    std::vector<VkImage> imagesVK;                    // Vulkan path
    VkImage resolvedVK{}, convertedVK{};
    bool vkTransferStarted{};
    std::vector<VkDeviceMemory> imageMemoriesVK;      // Vulkan path
    VkFormat vkFormat{VK_FORMAT_R8G8B8A8_UNORM};      // Vulkan format
    VkFormatFeatureFlags vkFeatures{};
    uint32_t nextIndex{0};
    uint32_t lastAcquired{UINT32_MAX};  // Initialize to invalid
    uint32_t lastReleased{UINT32_MAX};  // Initialize to invalid
    uint32_t imageCount{3};
    uint32_t acquired{0};
    bool waited{false}, staticImage{false};
    std::vector<uint32_t> bridgeIds;
    bool upload{false};
    uint32_t uploaded{0};
    uint32_t retryFormat{0};
    ULONGLONG retryAfter{0};
    ComPtr<ID3D11Texture2D> staging, resolved, previewSlice;
};

static Instance g_instance{};
static Session g_session{};
static std::unordered_map<XrSwapchain, Swapchain> g_swapchains;
uintptr_t g_nextSwapchainHandle = 1;

// Controller tracking state for motion controller emulation
// Positions are relative to head position, orientation follows head by default
struct ControllerState {
    // Input state for button/trigger emulation
    bool triggerPressed;   // Primary trigger (fire)
    bool gripPressed;      // Grip button
    bool menuPressed;      // Menu button
    bool primaryPressed;   // Primary button (A/X)
    bool secondaryPressed; // Secondary button (B/Y)
    bool thumbstickPressed;// Thumbstick click
    float triggerValue;    // 0.0-1.0 trigger analog value
    float gripValue;       // 0.0-1.0 grip analog value
    XrVector2f thumbstick; // -1.0 to 1.0 thumbstick position

    // Velocity tracking for motion detection
    XrVector3f linearVelocity;  // m/s in world space
    XrVector3f angularVelocity; // rad/s
};
static ControllerState g_leftController = {};
static ControllerState g_rightController = {};

// Map XrSpace handles to controller type
static std::unordered_map<XrAction, XrPath> g_actionPaths;
// A suggested binding, kept with the profile it was suggested under
struct ActionBinding {
    XrPath profile;
    XrPath binding;
};
// Every suggested binding for an action, not just the last one. An action is
// routinely suggested on both hands (and on several interaction profiles), so
// g_actionPaths alone cannot tell us which hand a query refers to.
static std::unordered_map<XrAction, std::vector<ActionBinding>> g_actionBindings;
static std::unordered_map<XrSpace, bool> g_controllerGrips;
static std::unordered_map<XrSpace, XrPosef> g_controllerPoses;
static std::unordered_map<XrSpace, int> g_controllerSpaces;
static std::unordered_map<XrPath, bool> g_interactionProfiles;
// Profiles in the order they were suggested, so a tie between equally ranked
// profiles resolves the same way on every run
static std::vector<XrPath> g_profileOrder;
// The profile the bindings were frozen to at xrAttachSessionActionSets
static XrPath g_activeProfile = XR_NULL_PATH;

// Cache for controllers to be created
static std::unordered_map<XrSpace, XrActionSpaceCreateInfo> g_controllerInfo;
// The game and render threads can register, locate or release spaces while xrWaitFrame updates poses.
static std::mutex g_trackingMutex;

// Recentring creates a new offset in an existing reference system. Keep
// asking the host for the oldest live space of that type, so the current
// sample and the frame composed from it survive the change of origin.
// An action space is independent and never aliases a reference space.
struct HostSpace {
    XrSpace handle;
    XrPosef offset{{0, 0, 0, 1}, {}}; // guest base expressed in the host space

    XrPosef toHost(const XrPosef& pose) const {
        XrPosef result;
        XrPosef_Multiply(&result, &offset, &pose);
        return result;
    }
};

// Caller holds g_trackingMutex. Space IDs increase in creation order.
static HostSpace hostSpace(XrSpace space) {
    const auto ref = g_referenceSpaceType.find(space);
    if (ref != g_referenceSpaceType.end()) {
        for (auto it = g_referenceSpaceType.begin(); it != ref; ++it) {
            if (it->second != ref->second) continue;
            HostSpace host{it->first};
            XrPosef inverse;
            XrPosef_Invert(&inverse, &g_referenceSpacePose.at(host.handle));
            XrPosef_Multiply(&host.offset, &inverse, &g_referenceSpacePose.at(space));
            return host;
        }
    }
    return {space};
}

// Whether this session has ever submitted a projection layer
static bool g_sessionWasVR = false;
static bool g_stereoPreview = false;

// Map XrPath to path string for controller detection
static std::unordered_map<XrPath, std::string> g_pathStrings;

// Map XrAction to action name for input mapping
static std::unordered_map<XrAction, std::string> g_actionNames;

// OpenXR on Android and QPC under Wine can have different epochs. Use
// the headset's lead to anchor the first prediction in QPC nanoseconds,
// then carry native inter-frame deltas across normal delivery jitter.
struct FrameClock {
    XrTime nativeTime = 0;
    XrTime predicted = 0;
    XrDuration period = 1000000000 / 90;

    void publish(const WxrDisplay& frame, float hz, XrTime now, XrFrameState& out) {
        const bool timed = frame.timed();
        if (timed) period = frame.period;
        else if (hz >= 30 && hz <= 240) period = (XrDuration)(1e9 / hz);

        XrTime target = now + period;
        if (!timed && !nativeTime && predicted && now >= predicted && now - predicted < period)
            target = predicted + period; // Keep the phase when local sleeps overshoot.
        if (timed) {
            if ((frame.flags & WxrDisplay::Lead) && frame.lead >= -period && frame.lead <= 8 * period)
                target = now + frame.lead;
            if (nativeTime && frame.displayTime > nativeTime) {
                const auto delta = frame.displayTime - nativeTime;
                // Re-anchor after a clock discontinuity, a pause or a missed deadline.
                if (delta < INT64_MAX - predicted && std::abs(predicted + delta - target) < period)
                    target = predicted + delta;
            }
            if (target <= now) target += (1 + (now - target) / period) * period;
        }
        out.type = XR_TYPE_FRAME_STATE;
        out.shouldRender = !frame.extended() || ((frame.flags & WxrDisplay::Render) &&
            (!timed || frame.displayTime != nativeTime));
        out.predictedDisplayTime = predicted = std::max(target, predicted + 1);
        out.predictedDisplayPeriod = period;
        nativeTime = timed ? frame.displayTime : 0;
    }
};
static FrameClock g_frameClock;
static WxrDisplay g_display;

// Called under g_trackingMutex. Keep the view data paired with the same
// packet as the head. Tracking loss does not change the headset's optics.
static void updateDisplay(const WxrHostState& host) {
    IPDVal = host.floats[8];
    FOVH = host.floats[9] * toRadians;
    FOVV = host.floats[10] * toRadians;
    WxrDisplay next = host.display;
    if (next.extended() && !(next.flags & WxrDisplay::Eyes) && (g_display.flags & WxrDisplay::Eyes)) {
        memcpy(next.eyes, g_display.eyes, sizeof(next.eyes));
        next.flags |= WxrDisplay::Eyes;
    }
    if ((next.flags ^ g_display.flags) & WxrDisplay::Eyes) g_spacesChanged = true;
    g_display = next;
}
static int g_lastRecenterID = 0;

// Returns whether the space was registered; an unresolved one is kept pending, since the
// suggested bindings it is resolved through may not have been made yet
static bool AddController(XrSpace* space, XrActionSpaceCreateInfo* info) {

    // Detect controller subaction paths and register the space
    bool controllerGrip = false;
    bool controllerPalm = false;
    int controllerType = 0;  // 0=none, 1=left, 2=right
    if (info->action != XR_NULL_PATH) {
        if (rt::g_actionPaths.find(info->action) != rt::g_actionPaths.end()) {
            auto it = rt::g_pathStrings.find(rt::g_actionPaths[info->action]);
            if (it != rt::g_pathStrings.end()) {
                const std::string& pathStr = it->second;
		if (pathStr.find("/grip/") != std::string::npos) {
                    controllerGrip = true;
                }
                // The host only knows grip and aim, so the palm is a grip with a fixed offset
                if (pathStr.find("/palm_ext/") != std::string::npos || pathStr.find("/grip_surface/") != std::string::npos) {
                    controllerGrip = true;
                    controllerPalm = true;
                }
            }
            if (info->subactionPath != XR_NULL_PATH) {
                it = rt::g_pathStrings.find(info->subactionPath);
            }

            if (it != rt::g_pathStrings.end()) {
                const std::string& pathStr = it->second;
                if (pathStr.find("/user/hand/left") != std::string::npos) {
                    controllerType = 1;  // Left controller
                } else if (pathStr.find("/user/hand/right") != std::string::npos) {
                    controllerType = 2;  // Right controller
                }
                Logf("[SimXR] AddController: space=%llu, type=%d, grip=%d", (unsigned long long)*space, controllerType, (int)controllerGrip);
            }
        }
    } else {
        Log("[SimXR] AddController: subactionPath is XR_NULL_PATH");
    }

    if (controllerType > 0) {
        rt::g_controllerGrips[*space] = controllerGrip;
        rt::g_controllerPoses[*space] = info->poseInActionSpace;
        if (controllerPalm) {
            // Where the Touch controller's palm pose sits from its grip pose: tilted 70 degrees about X
            // and moved to the palm's surface. The right hand is the mirror image.
            XrPosef palmInGrip = {{-0.5735764f, 0.0f, 0.0f, 0.8191520f},
                                  {controllerType == 1 ? -0.01f : 0.01f, 0.013f, 0.0075f}};
            XrPosef_Multiply(&rt::g_controllerPoses[*space], &palmInGrip, &info->poseInActionSpace);
        }
        rt::g_controllerSpaces[*space] = controllerType;
        rt::g_spacesChanged = true;
    }
    return controllerType > 0;
}

// xrSyncActions is the usual moment to register action spaces, but a game that reads the legacy
// controller state through OpenComposite never calls it (Maquette), and its controllers would
// then never be reported to the host and never get a pose. So xrLocateSpace drains these too.
static void DrainPendingControllers() {
    std::lock_guard<std::mutex> lock(g_trackingMutex);
    for (auto it = g_controllerInfo.begin(); it != g_controllerInfo.end();) {
        XrSpace space = it->first;
        it = AddController(&space, &it->second) ? g_controllerInfo.erase(it) : std::next(it);
    }
}

static constexpr char shaderSource[] = R"(
#ifdef D3D12_PREVIEW
        Texture2DArray txDiffuse : register(t0);
#else
        Texture2D txDiffuse : register(t0);
#endif
        SamplerState samLinear : register(s0);

        cbuffer Constants : register(b0)
        {
            float uvMinX;
            float uvMinY;
            float uvMaxX;
            float uvMaxY;
        };

        struct VS_OUTPUT {
            float4 Pos : SV_POSITION;
            float2 Tex : TEXCOORD;
        };

#ifdef D3D12_PREVIEW
        VS_OUTPUT VSMain(uint vertexId : SV_VertexID) {
            float2 uv = float2(vertexId & 1, (vertexId >> 1) & 1);
#else
        VS_OUTPUT VSMain(float2 uv : TEXCOORD0) {
#endif
            VS_OUTPUT output;
            output.Pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
            output.Tex = uv;
            return output;
        }

        // Pixel Shader - GPU handles sRGB conversion automatically with proper formats
        float4 PSMain(VS_OUTPUT input) : SV_TARGET {
            float2 uv;

            // Map fullscreen UVs to the requested source rectangle
            uv.x = lerp(uvMinX, uvMaxX, input.Tex.x);
            uv.y = lerp(uvMinY, uvMaxY, input.Tex.y);

#ifdef D3D12_PREVIEW
            return txDiffuse.Sample(samLinear, float3(uv, 0));
#else
            return txDiffuse.Sample(samLinear, uv);
#endif
        }
    )";

static void ResetBlitResources(Session& s) {
    s.blitVS.Reset();
    s.blitPS.Reset();
    s.blitVertices.Reset();
    s.blitLayout.Reset();
    s.blitConstantBuffer.Reset();
    s.samplerState.Reset();
    s.noCullRS.Reset();
    for (auto& blend : s.quadBlend) blend.Reset();
}

static void BindBlitGeometry(Session& s) {
    const UINT stride = 2 * sizeof(float), offset = 0;
    s.d3d11Context->IASetInputLayout(s.blitLayout.Get());
    s.d3d11Context->IASetVertexBuffers(0, 1, s.blitVertices.GetAddressOf(), &stride, &offset);
    s.d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
}

static bool InitBlitResources(Session& s) {
    if (s.quadBlend[2]) return true; // Created last, after all other resources.
    ResetBlitResources(s); // Drop any incomplete set before retrying.

    ComPtr<ID3DBlob> vsBlob, psBlob, errorBlob;
    HRESULT hr;
    UINT compileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(BlitConstants);
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = s.d3d11Device->CreateBuffer(&cbDesc, nullptr, s.blitConstantBuffer.GetAddressOf());
    if (FAILED(hr)) {
        Logf("[SimXR] Failed to create blit constant buffer: 0x%08lX", hr);
        return false;
    }

    // Compile VS
    hr = D3DCompile(shaderSource, strlen(shaderSource), "BlitShader", nullptr, nullptr,
                    "VSMain", "vs_5_0", compileFlags, 0, vsBlob.GetAddressOf(), errorBlob.GetAddressOf());
    if (FAILED(hr)) {
        Logf("[SimXR] Failed to compile VS: %s", errorBlob ? (char*)errorBlob->GetBufferPointer() : "Unknown error");
        return false;
    }
    hr = s.d3d11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                           nullptr, s.blitVS.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create VS: 0x%08lX", hr); return false; }

    // On older Vulkan drivers DXVK can translate SV_VertexID to an unsupported
    // BaseVertex read. Supply the four UVs explicitly, once per device.
    const D3D11_INPUT_ELEMENT_DESC uv{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
                                      D3D11_INPUT_PER_VERTEX_DATA, 0};
    hr = s.d3d11Device->CreateInputLayout(&uv, 1, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                         s.blitLayout.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create blit input layout: 0x%08lX", hr); return false; }

    constexpr float vertices[][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = sizeof(vertices);
    vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA data{vertices, 0, 0};
    hr = s.d3d11Device->CreateBuffer(&vbDesc, &data, s.blitVertices.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create blit vertices: 0x%08lX", hr); return false; }

    // Compile PS
    hr = D3DCompile(shaderSource, strlen(shaderSource), "BlitShader", nullptr, nullptr,
                    "PSMain", "ps_5_0", compileFlags, 0, psBlob.GetAddressOf(), errorBlob.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        Logf("[SimXR] Failed to compile PS: %s", errorBlob ? (char*)errorBlob->GetBufferPointer() : "Unknown error");
        return false;
    }
    hr = s.d3d11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                                          nullptr, s.blitPS.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create PS: 0x%08lX", hr); return false; }

    // Create Sampler State
    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = s.d3d11Device->CreateSamplerState(&sampDesc, s.samplerState.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create SamplerState: 0x%08lX", hr); return false; }

    // Create Rasterizer State with culling disabled
    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;  // Disable culling to prevent triangles from being discarded
    rsDesc.FrontCounterClockwise = FALSE;
    rsDesc.DepthClipEnable = TRUE;
    rsDesc.ScissorEnable = FALSE;
    rsDesc.MultisampleEnable = FALSE;
    rsDesc.AntialiasedLineEnable = FALSE;
    hr = s.d3d11Device->CreateRasterizerState(&rsDesc, s.noCullRS.GetAddressOf());
    if (FAILED(hr)) { Logf("[SimXR] Failed to create RasterizerState: 0x%08lX", hr); return false; }

    // Quad layers composite over the eyes as OpenXR defines: without the blend bit the quad is opaque
    // and its alpha ignored, so the eyes' alpha is kept; with it, colour is premultiplied unless flagged
    for (int i = 0; i < 3; i++) {
        D3D11_BLEND_DESC blendDesc{};
        D3D11_RENDER_TARGET_BLEND_DESC& rt = blendDesc.RenderTarget[0];
        rt.BlendEnable = i > 0;
        rt.SrcBlend = i == 2 ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_ONE;
        rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = i == 0
            ? D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE
            : D3D11_COLOR_WRITE_ENABLE_ALL;
        hr = s.d3d11Device->CreateBlendState(&blendDesc, s.quadBlend[i].GetAddressOf());
        if (FAILED(hr)) { Logf("[SimXR] Failed to create quad BlendState: 0x%08lX", hr); return false; }
    }

    if (verboseLogging) Log("[SimXR] Blit resources initialized successfully.");
    return true;
}

static void ResetD3D12PreviewResources(rt::Session& s) {
    if (s.previewFence && s.previewFenceValue > 1)
        s.previewFence->SetEventOnCompletion(s.previewFenceValue - 1, nullptr);
    s.previewCopy12.reset();
    s.previewReadback12.Reset();
    s.previewSwapchain12.Reset();
    s.previewRTVHeap.Reset();
    s.previewBackbuffers.clear();
    s.previewSRVHeap.Reset();
    s.previewRoot.Reset();
    for (auto& pipeline : s.previewPipelines) pipeline.Reset();
    s.previewRTVDescriptorSize = 0;
    s.previewCmdAlloc.Reset();
    s.previewCmdList.Reset();
    s.previewFence.Reset();
    s.previewFenceValue = 0;
    if (s.previewFenceEvent) {
        CloseHandle(s.previewFenceEvent);
        s.previewFenceEvent = nullptr;
    }
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CLOSE:
            if (rt::g_session.handle != XR_NULL_HANDLE) {
                rt::PushState(rt::g_session.handle, XR_SESSION_STATE_EXITING);
            }
            Log("[SimXR] WndProc: WM_CLOSE received");
            DestroyWindow(hWnd);
            return 0;
        case WM_DESTROY:
            // DON'T call PostQuitMessage - we're a DLL, not the main app!
            // PostQuitMessage would tell the host application to exit.
            Log("[SimXR] WndProc: WM_DESTROY received");
            return 0;
        case WM_ACTIVATE:
            rt::g_session.isFocused = true;
            if (verboseLogging) Log("[SimXR] WndProc: WM_ACTIVATE -> focused");
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_MOUSEMOVE:
            return 0;
        default:
            break;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

} // namespace rt

// ----------------- OpenXR runtime exports -----------------

static XrResult XRAPI_PTR xrGetInstanceProcAddr_runtime(XrInstance, const char* name, PFN_xrVoidFunction* fn);

#ifndef _WIN64
// The loader looks up the undecorated name; x86 stdcall exports it as _name@8
#pragma comment(linker, "/EXPORT:xrNegotiateLoaderRuntimeInterface=_xrNegotiateLoaderRuntimeInterface@8")
#endif
extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                            XrNegotiateRuntimeRequest* runtimeRequest) {
    try {
        Log("\n[SimXR] ========== OpenXR Simulator Runtime Starting ==========\n");
        if (!loaderInfo || !runtimeRequest) {
            Log("[SimXR] xrNegotiateLoaderRuntimeInterface: ERROR - null parameters");
            return XR_ERROR_INITIALIZATION_FAILED;
        }

        Logf("[SimXR] xrNegotiateLoaderRuntimeInterface: loaderInfo=%p, runtimeRequest=%p", loaderInfo, runtimeRequest);
        Logf("[SimXR]   Loader minInterfaceVersion=%u, maxInterfaceVersion=%u, minApiVersion=0x%llX, maxApiVersion=0x%llX",
             loaderInfo->minInterfaceVersion, loaderInfo->maxInterfaceVersion,
             loaderInfo->minApiVersion, loaderInfo->maxApiVersion);

        runtimeRequest->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
        runtimeRequest->getInstanceProcAddr = xrGetInstanceProcAddr_runtime;
        runtimeRequest->runtimeApiVersion = XR_CURRENT_API_VERSION;

        Logf("[SimXR] xrNegotiateLoaderRuntimeInterface: SUCCESS - runtimeApiVersion=0x%llX",
             runtimeRequest->runtimeApiVersion);
        return XR_SUCCESS;
    } catch (...) {
        Log("[SimXR] xrNegotiateLoaderRuntimeInterface: EXCEPTION caught!");
        return XR_ERROR_INITIALIZATION_FAILED;
    }
}

// xrGetD3D12GraphicsRequirementsKHR (XR_KHR_D3D12_enable)
static XrResult XRAPI_PTR xrGetD3D12GraphicsRequirementsKHR_runtime(
    XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsD3D12KHR* req) {
    Logf("[SimXR] xrGetD3D12GraphicsRequirementsKHR called: instance=%llu, systemId=%llu, req=%p",
         (unsigned long long)instance, (unsigned long long)systemId, req);
    if (!req) return XR_ERROR_VALIDATION_FAILURE;

    memset(req, 0, sizeof(*req));
    req->type = XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR;
    req->next = nullptr;

    Microsoft::WRL::ComPtr<IDXGIFactory1> f;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(f.GetAddressOf()));
    if (FAILED(hr)) return XR_ERROR_RUNTIME_FAILURE;

    for (UINT i = 0;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
        if (f->EnumAdapters1(i, a.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{}; a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        req->adapterLuid = d.AdapterLuid;
        break;
    }
    req->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    Log("[SimXR] xrGetD3D12GraphicsRequirementsKHR: SUCCESS");
    return XR_SUCCESS;
}
// xrGetD3D11GraphicsRequirementsKHR (XR_KHR_D3D11_enable)
static XrResult XRAPI_PTR xrGetD3D11GraphicsRequirementsKHR_runtime(
    XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsD3D11KHR* req) {
    Logf("[SimXR] xrGetD3D11GraphicsRequirementsKHR called: instance=%llu, systemId=%llu, req=%p",
         (unsigned long long)instance, (unsigned long long)systemId, req);
    if (!req) {
        Log("[SimXR] xrGetD3D11GraphicsRequirementsKHR: ERROR - null req");
        return XR_ERROR_VALIDATION_FAILURE;
    }

    Logf("[SimXR] xrGetD3D11GraphicsRequirementsKHR: req struct size = %zu, expected = %zu",
         sizeof(*req), sizeof(XrGraphicsRequirementsD3D11KHR));

    // Check if the struct type is already set (Unity might pre-fill it)
    if (req->type != 0) {
        Logf("[SimXR] xrGetD3D11GraphicsRequirementsKHR: req->type already set to %d", req->type);
    }

    // Zero initialize the entire structure first
    memset(req, 0, sizeof(XrGraphicsRequirementsD3D11KHR));
    req->type = XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR;
    req->next = nullptr;

    Microsoft::WRL::ComPtr<IDXGIFactory1> f;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(f.GetAddressOf()));
    if (FAILED(hr)) {
        Logf("[SimXR] CreateDXGIFactory1 failed: 0x%08lX", hr);
        return XR_ERROR_RUNTIME_FAILURE;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> bestAdapter;
    DXGI_ADAPTER_DESC1 bestDesc{};
    bool foundHardware = false;

    // Find the best hardware adapter
    for (UINT i = 0; ; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapt;
        if (f->EnumAdapters1(i, adapt.GetAddressOf()) == DXGI_ERROR_NOT_FOUND)
            break;

        DXGI_ADAPTER_DESC1 d{};
        adapt->GetDesc1(&d);

        // Skip software adapters
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;

        // Use the first hardware adapter we find
        if (!foundHardware) {
            bestAdapter = adapt;
            bestDesc = d;
            foundHardware = true;

            wchar_t* descStr = d.Description;
            char descAscii[128];
            wcstombs(descAscii, descStr, sizeof(descAscii));
            descAscii[sizeof(descAscii)-1] = '\0';
            Logf("[SimXR] Found hardware adapter: %s", descAscii);
            Logf("[SimXR]   LUID: High=%ld, Low=%lu",
                 (long)d.AdapterLuid.HighPart,
                 (unsigned long)d.AdapterLuid.LowPart);
            Logf("[SimXR]   Dedicated Video Memory: %llu MB",
                 (unsigned long long)(d.DedicatedVideoMemory / (1024*1024)));
        }
    }

    if (foundHardware) {
        req->adapterLuid = bestDesc.AdapterLuid;
        req->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;

        // Save this LUID for later validation
        rt::g_adapterLuid = bestDesc.AdapterLuid;
        rt::g_adapterLuidSet = true;

        Logf("[SimXR] xrGetD3D11GraphicsRequirementsKHR: Returning:");
        Logf("[SimXR]   type = %d (expected %d)", req->type, XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR);
        Logf("[SimXR]   next = %p", req->next);
        Logf("[SimXR]   adapterLuid.HighPart = %ld (0x%08X)",
             (long)req->adapterLuid.HighPart, (unsigned)req->adapterLuid.HighPart);
        Logf("[SimXR]   adapterLuid.LowPart = %lu (0x%08X)",
             (unsigned long)req->adapterLuid.LowPart, (unsigned)req->adapterLuid.LowPart);
        Logf("[SimXR]   minFeatureLevel = 0x%X (D3D_FEATURE_LEVEL_11_0 = 0x%X)",
             req->minFeatureLevel, D3D_FEATURE_LEVEL_11_0);

        Log("[SimXR] xrGetD3D11GraphicsRequirementsKHR: SUCCESS - Returning XR_SUCCESS");
        return XR_SUCCESS;
    }

    // No hardware adapter found, this is an error for VR
    Log("[SimXR] xrGetD3D11GraphicsRequirementsKHR: ERROR - No hardware graphics adapter found");
    return XR_ERROR_SYSTEM_INVALID;
}

// xrGetOpenGLGraphicsRequirementsKHR (XR_KHR_opengl_enable)
static XrResult XRAPI_PTR xrGetOpenGLGraphicsRequirementsKHR_runtime(
    XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsOpenGLKHR* req) {
    Logf("[SimXR] xrGetOpenGLGraphicsRequirementsKHR called: instance=%llu, systemId=%llu, req=%p",
         (unsigned long long)instance, (unsigned long long)systemId, req);
    if (!req) {
        Log("[SimXR] xrGetOpenGLGraphicsRequirementsKHR: ERROR - null req");
        return XR_ERROR_VALIDATION_FAILURE;
    }

    // Zero initialize the structure
    memset(req, 0, sizeof(XrGraphicsRequirementsOpenGLKHR));
    req->type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR;
    req->next = nullptr;

    // Minimum OpenGL version: 4.0.0 (good compatibility)
    // Maximum: 4.6.0 (latest)
    req->minApiVersionSupported = XR_MAKE_VERSION(4, 0, 0);
    req->maxApiVersionSupported = XR_MAKE_VERSION(4, 6, 0);

    Logf("[SimXR] xrGetOpenGLGraphicsRequirementsKHR: min=%d.%d.%d, max=%d.%d.%d",
         XR_VERSION_MAJOR(req->minApiVersionSupported),
         XR_VERSION_MINOR(req->minApiVersionSupported),
         XR_VERSION_PATCH(req->minApiVersionSupported),
         XR_VERSION_MAJOR(req->maxApiVersionSupported),
         XR_VERSION_MINOR(req->maxApiVersionSupported),
         XR_VERSION_PATCH(req->maxApiVersionSupported));

    Log("[SimXR] xrGetOpenGLGraphicsRequirementsKHR: SUCCESS");
    return XR_SUCCESS;
}

// --- Minimal implementations ---

static const char* kSupportedExtensions[] = {
    XR_KHR_D3D11_ENABLE_EXTENSION_NAME,
    XR_KHR_D3D12_ENABLE_EXTENSION_NAME,
    XR_KHR_OPENGL_ENABLE_EXTENSION_NAME,  // OpenGL support
    XR_KHR_VULKAN_ENABLE_EXTENSION_NAME,  // Vulkan support
    XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, // Vulkan enable2
    XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME,
    XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME,  // UEVR uses this for UI layers
    XR_KHR_VISIBILITY_MASK_EXTENSION_NAME,
    XR_EXT_PALM_POSE_EXTENSION_NAME,
    "XR_KHR_win32_convert_performance_counter_time"    // Unity often requires this
};

static XrResult XRAPI_PTR xrEnumerateApiLayerProperties_runtime(uint32_t propertyCapacityInput,
                                                                uint32_t* propertyCountOutput,
                                                                XrApiLayerProperties* properties) {
    Log("[SimXR] xrEnumerateApiLayerProperties called");
    // Runtime doesn't provide API layers, only extensions
    if (propertyCountOutput) *propertyCountOutput = 0;
    return XR_SUCCESS;
}
static XrResult XRAPI_PTR xrEnumerateInstanceExtensionProperties_runtime(const char* layerName, uint32_t propertyCapacityInput,
                                                                         uint32_t* propertyCountOutput,
                                                                         XrExtensionProperties* properties) {
    if (layerName && layerName[0] != '\0') return XR_ERROR_LAYER_INVALID;
    const uint32_t count = (uint32_t)(sizeof(kSupportedExtensions)/sizeof(kSupportedExtensions[0]));
    if (propertyCountOutput) *propertyCountOutput = count;
    if (properties && propertyCapacityInput) {
        for (uint32_t i = 0; i < propertyCapacityInput && i < count; ++i) {
            properties[i].type = XR_TYPE_EXTENSION_PROPERTIES;
            properties[i].next = nullptr;
            std::strncpy(properties[i].extensionName, kSupportedExtensions[i], XR_MAX_EXTENSION_NAME_SIZE - 1);
            properties[i].extensionName[XR_MAX_EXTENSION_NAME_SIZE - 1] = '\0';
            properties[i].extensionVersion = 1;
            Logf("[SimXR] ext[%u]=%s", i, properties[i].extensionName);
        }
    }
    return XR_SUCCESS;
}

// ---- Vulkan extension functions ----

static XrResult XRAPI_PTR xrGetVulkanGraphicsRequirementsKHR_runtime(
    XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsVulkanKHR* req) {
    Logf("[SimXR] xrGetVulkanGraphicsRequirementsKHR called: instance=%llu, systemId=%llu",
         (unsigned long long)instance, (unsigned long long)systemId);
    if (!req) return XR_ERROR_VALIDATION_FAILURE;
    memset(req, 0, sizeof(*req));
    req->type = XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR;
    req->minApiVersionSupported = XR_MAKE_VERSION(1, 0, 0);
    req->maxApiVersionSupported = XR_MAKE_VERSION(1, 3, 0);
    Log("[SimXR] xrGetVulkanGraphicsRequirementsKHR: SUCCESS");
    return XR_SUCCESS;
}

// enable2 alias — identical requirements
static XrResult XRAPI_PTR xrGetVulkanGraphicsRequirements2KHR_runtime(
    XrInstance instance, XrSystemId systemId, XrGraphicsRequirementsVulkanKHR* req) {
    return xrGetVulkanGraphicsRequirementsKHR_runtime(instance, systemId, req);
}

static XrResult XRAPI_PTR xrGetVulkanInstanceExtensionsKHR_runtime(
    XrInstance h, XrSystemId id, uint32_t cap, uint32_t *count, char *buf) {
    return write_str("VK_KHR_get_physical_device_properties2", cap, count, buf);
}

static XrResult XRAPI_PTR xrGetVulkanDeviceExtensionsKHR_runtime(
    XrInstance h, XrSystemId id, uint32_t cap, uint32_t *count, char *buf) {
    return write_str("", cap, count, buf);
}

static XrResult XRAPI_PTR xrGetVulkanGraphicsDeviceKHR_runtime(
    XrInstance h, XrSystemId id, VkInstance vkInstance, VkPhysicalDevice *out) {

    if (!out || !vkInstance) return XR_ERROR_VALIDATION_FAILURE;
    auto gipa = rt::g_app_vk_gipa ? rt::g_app_vk_gipa : vkGetInstanceProcAddr;
    PFN_vkEnumeratePhysicalDevices epd =
        (PFN_vkEnumeratePhysicalDevices)gipa(vkInstance, "vkEnumeratePhysicalDevices");
    if (!epd) return XR_ERROR_RUNTIME_FAILURE;
    uint32_t n = 1;
    VkPhysicalDevice dev = VK_NULL_HANDLE;
    VkResult result = epd(vkInstance, &n, &dev);
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || !n || !dev) return XR_ERROR_RUNTIME_FAILURE;
    rt::g_app_vk_instance = vkInstance;
    *out = dev;
    return XR_SUCCESS;
}

// enable2: xrCreateVulkanInstanceKHR — call vkCreateInstance via app's proc addr
static XrResult XRAPI_PTR xrCreateVulkanInstanceKHR_runtime(
    XrInstance xrInstance, const XrVulkanInstanceCreateInfoKHR* createInfo,
    VkInstance* vulkanInstance, VkResult* vulkanResult) {
    if (!createInfo || !createInfo->pfnGetInstanceProcAddr || !createInfo->vulkanCreateInfo ||
        !vulkanInstance || !vulkanResult) return XR_ERROR_VALIDATION_FAILURE;
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        createInfo->pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!pfnCreateInstance) return XR_ERROR_RUNTIME_FAILURE;
    *vulkanResult = pfnCreateInstance(createInfo->vulkanCreateInfo, createInfo->vulkanAllocator, vulkanInstance);
    if (*vulkanResult == VK_SUCCESS) {
        rt::g_app_vk_gipa = createInfo->pfnGetInstanceProcAddr;
        rt::g_app_vk_instance = *vulkanInstance;
    }
    Logf("[SimXR] xrCreateVulkanInstanceKHR: vkResult=%d", (int)*vulkanResult);
    return XR_SUCCESS;
}

// enable2: xrCreateVulkanDeviceKHR — call vkCreateDevice via app's proc addr
static XrResult XRAPI_PTR xrCreateVulkanDeviceKHR_runtime(
    XrInstance xrInstance, const XrVulkanDeviceCreateInfoKHR* createInfo,
    VkDevice* vulkanDevice, VkResult* vulkanResult) {
    if (!createInfo || !createInfo->pfnGetInstanceProcAddr || !createInfo->vulkanPhysicalDevice ||
        !createInfo->vulkanCreateInfo || !vulkanDevice || !vulkanResult) return XR_ERROR_VALIDATION_FAILURE;
    // vkCreateDevice is an instance command. A null instance only exposes global commands.
    if (!rt::g_app_vk_instance) return XR_ERROR_CALL_ORDER_INVALID;
    auto pfnCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(
        createInfo->pfnGetInstanceProcAddr(rt::g_app_vk_instance, "vkCreateDevice"));
    if (!pfnCreateDevice) return XR_ERROR_RUNTIME_FAILURE;
    *vulkanResult = pfnCreateDevice(createInfo->vulkanPhysicalDevice, createInfo->vulkanCreateInfo,
                                    createInfo->vulkanAllocator, vulkanDevice);

    Logf("[SimXR] xrCreateVulkanDeviceKHR: vkResult=%d", (int)*vulkanResult);
    return XR_SUCCESS;
}

// enable2: xrGetVulkanGraphicsDevice2KHR — enumerate and pick best physical device
static XrResult XRAPI_PTR xrGetVulkanGraphicsDevice2KHR_runtime(
    XrInstance xrInstance, const XrVulkanGraphicsDeviceGetInfoKHR* getInfo, VkPhysicalDevice* physDevice) {
    if (!getInfo || !physDevice) return XR_ERROR_VALIDATION_FAILURE;
    return xrGetVulkanGraphicsDeviceKHR_runtime(xrInstance, getInfo->systemId, getInfo->vulkanInstance, physDevice);
}

// ---- End Vulkan extension functions ----

static XrResult XRAPI_PTR xrCreateInstance_runtime(const XrInstanceCreateInfo* createInfo, XrInstance* instance) {
    if (!createInfo || !instance) return XR_ERROR_VALIDATION_FAILURE;
    if (udpReader) return XR_ERROR_LIMIT_REACHED;
    //----------------
    //OXRWXR CHANGE:
    //----------------
    // Do first time setup for this instance
    SetCursorPos(0, 0);
    ShowCursor(FALSE);

    Logf("[WinXrApi] Starting Up");

    std::filesystem::path tmpPath = "Z:/";
    std::filesystem::path dirPath = "Z:/tmp/xr";
    std::filesystem::path confPath = "D:/Winlator/oxrwxr";
    std::filesystem::path confFile = confPath / "conf.txt";
    std::filesystem::path fallbackDir = "D:/xrtemp";
    std::filesystem::path filePath = dirPath / "vr";
    std::filesystem::path fallbackFile = fallbackDir / "vr";

    std::filesystem::path versionPath = dirPath / "version";
    std::filesystem::path fallbackVersion = fallbackDir / "version";

    if (std::filesystem::exists(tmpPath) && std::filesystem::is_directory(tmpPath))
    {
        if (std::filesystem::exists(dirPath) && std::filesystem::is_directory(dirPath))
        {
            // Nothing to do
        }
        else
        {
            // Try to create the folder
            try
            {
                std::filesystem::create_directories(dirPath);
            }
            catch (const std::exception& e)
            {
                Logf("[WinXrApi] Error creating tmp/xr directory: %s", e.what());
            }
        }

        try
        {
            // A host that can send the binary tracking packet says so on the seventh line of its
            // system file; an older one is asked for the text packet as before
            bool hostSendsBinary = false;
            {
                std::ifstream systemFile(dirPath / "system");
                std::string line;
                int lines = 0;
                while (lines < 7 && std::getline(systemFile, line)) lines++;
                hostSendsBinary = lines == 7 && line == "BINARY_UDP";
            }
            Logf("[WinXrApi] Asking the host for the %s tracking packet", hostSendsBinary ? "binary" : "text");

            std::ofstream verFile(versionPath);
            if (verFile.is_open())
            {
                verFile << (hostSendsBinary ? "0.7" : "0.6");
                verFile.close();
            }
        }
        catch (const std::exception& e)
        {
            Logf("[WinXrApi] Error writing VERSION file: %s", e.what());
        }

        try
        {
            std::ofstream file(filePath);
            if (file.is_open())
            {
                file << "VR";
                file.close();
            }
            else
            {
            }
        }
        catch (const std::exception& e)
        {
            Logf("[WinXrApi] Error writing VR file: %s", e.what());
        }
    }
    else
    {
        try
        {
            std::ofstream verFile(fallbackVersion);
            if (verFile.is_open())
            {
                verFile << "0.5";
                verFile.close();
            }
        }
        catch (const std::exception& e)
        {
            Logf("[WinXrApi] Error writing test VERSION file: %s", e.what());
        }

        try
        {
            std::ofstream file(fallbackFile);
            if (file.is_open())
            {
                file << "VR";
                file.close();
            }
            else
            {
            }
        }
        catch (const std::exception& e)
        {
            Logf("[WinXrApi] Error writing test VR file: %s", e.what());
        }

        dirPath = fallbackDir;
    }

    std::filesystem::path sysinfoPath = dirPath / "system";

    if (std::filesystem::exists(dirPath) && std::filesystem::is_directory(dirPath)) {
        if (std::filesystem::exists(sysinfoPath) && std::filesystem::is_regular_file(sysinfoPath)) {
            try {
                std::ifstream sysInfoFile(sysinfoPath);

                std::string hmdMakeStr;
                std::string hmdModelStr;
                std::string temp;

                if (sysInfoFile.is_open()) {
                    std::getline(sysInfoFile, hmdMakeStr);
                    std::getline(sysInfoFile, hmdModelStr);
                    std::getline(sysInfoFile, temp); //OS version
                    std::getline(sysInfoFile, temp); //Security patch
                    std::getline(sysInfoFile, temp); //Resolution
                    sscanf(temp.c_str(), "%dx%d", &ViewportWidth, &ViewportHeight);
                    if (std::getline(sysInfoFile, temp)) //Direct transport eye size, absent on older hosts
                        sscanf(temp.c_str(), "%dx%d", &DirectEyeWidth, &DirectEyeHeight);
                    sysInfoFile.close();
                }

                hmdMake = hmdMakeStr;
                hmdModel = hmdModelStr;
            }
            catch (const std::filesystem::filesystem_error& e) {

            }
            catch (const std::exception& e) {

            }
        }
    }

    if (hmdMake.empty()) {
        hmdMake = "META";
    }
    else if (hmdMake == "OCULUS") {
        hmdMake = "META";
    }

    if (hmdModel.empty()) {
        hmdModel = "QUEST 3";
    }
    else if (hmdModel == "EUREKA" || hmdModel == "PANTHER") {
        hmdModel = "QUEST 3";
    }
    else if (hmdMake == "META") {
        //SEACLIFF - Quest Pro - Untested, assuming hands upside down
        //HOLLYWOOD - Quest 2 - Works! Hands upside down, performance is OK (much better with Turnip driver)
        //MONTEREY - Quest 1 - Untested, unsupported
        hmdModel = "QUEST 2";
    }

    //Look for the flag to force hand fix ON always:
    std::filesystem::path handFixFile = confPath / "handsfix.txt";

    if (std::filesystem::exists(handFixFile) && std::filesystem::is_regular_file(handFixFile)) {
        hmdMake = "FORCE FIX HANDS";
    }

    //Load the config for the SimXR runtime
    if (std::filesystem::exists(confPath) && std::filesystem::is_directory(confPath)) {
        if (std::filesystem::exists(confFile) && std::filesystem::is_regular_file(confFile)) {
            try {
                std::ifstream confFileOpen(confFile);

                std::string line;
                while (std::getline(confFileOpen, line)) {
                    if (compareKey(line, "disable_haptics")) {
                        sendHaptics = !parseBool(line);
                    }
                    if (compareKey(line, "disable_2d_layer")) {
                        disable2DLayer = parseBool(line);
                    }
                    if (compareKey(line, "disable_right_eye")) {
                        disableRightEye = parseBool(line);
                    }
                    if (compareKey(line, "disable_window")) {
                        disableWindow = parseBool(line);
                    }
                    if (compareKey(line, "legacy_input_matching")) {
                        legacyInputMatching = parseBool(line);
                    }
                    if (compareKey(line, "mono_rendering")) {
                        monoRendering = parseBool(line);
                    }
                    if (compareKey(line, "verbose_logging")) {
                        verboseLogging = parseBool(line);
                    }
                    if (compareKey(line, "direct_transport")) {
                        directTransport = parseBool(line);
                    }
                    if (compareKey(line, "controller_profile")) {
                        preferredProfile = line.substr(line.find('=') + 1);
                    }
                }

                confFileOpen.close();
            }
            catch (const std::filesystem::filesystem_error& e) {

            }
            catch (const std::exception& e) {

            }
        }
    }

    // applicationName may not be null-terminated
    char appName[XR_MAX_APPLICATION_NAME_SIZE + 1] = {0};
    memcpy(appName, createInfo->applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE);
    Logf("[SimXR] xrCreateInstance: app=%s version=%u",
         appName,
         createInfo->applicationInfo.applicationVersion);
    rt::g_instance = {};
    rt::g_instance.enabledExtensions.clear();

    XrVersion apiVersion = createInfo->applicationInfo.apiVersion;
    if (XR_VERSION_MAJOR(apiVersion) > 1 || (XR_VERSION_MAJOR(apiVersion) == 1 && XR_VERSION_MINOR(apiVersion) > 1)) {
        Logf("[SimXR] xrCreateInstance: ERROR - Unsupported OpenXR version %u.%u",
             (unsigned)XR_VERSION_MAJOR(apiVersion), (unsigned)XR_VERSION_MINOR(apiVersion));
        return XR_ERROR_API_VERSION_UNSUPPORTED;
    }
    rt::g_instance.apiVersion = apiVersion;

    // Validate that all requested extensions are supported
    const uint32_t supportedCount = (uint32_t)(sizeof(kSupportedExtensions)/sizeof(kSupportedExtensions[0]));
    for (uint32_t i = 0; i < createInfo->enabledExtensionCount; ++i) {
        bool supported = false;
        for (uint32_t j = 0; j < supportedCount; ++j) {
            if (strcmp(createInfo->enabledExtensionNames[i], kSupportedExtensions[j]) == 0) {
                supported = true;
                break;
            }
        }
        if (!supported) {
            Logf("[SimXR] xrCreateInstance: ERROR - Unsupported extension %s", createInfo->enabledExtensionNames[i]);
            return XR_ERROR_EXTENSION_NOT_PRESENT;
        }
        rt::g_instance.enabledExtensions.emplace_back(createInfo->enabledExtensionNames[i]);
        Logf("[SimXR]   enabledExt[%u]=%s", i, createInfo->enabledExtensionNames[i]);
    }
    Logf("[WinXrUDP] Starting UDP");
    udpReader = new WinXrApiUDP();
    if (!udpReader->HasSocket()) Log("[WinXrUDP] ERROR - could not bind the UDP port, is another VR process already running? No tracking data will arrive");
    udpReader->SendData("0 0 2 0");

    rt::g_instance.handle = (XrInstance)1;  // Set a valid handle
    *instance = rt::g_instance.handle;
    Log("[SimXR] xrCreateInstance: SUCCESS");
    return XR_SUCCESS;
}

static uint32_t findMemoryType(VkPhysicalDevice physicalDevice, uint32_t typeFilter, VkMemoryPropertyFlags properties)
{
    VkPhysicalDeviceMemoryProperties memProperties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProperties);

    for (uint32_t i = 0; i < memProperties.memoryTypeCount; ++i) {
        if ((typeFilter & (1u << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties) return i;
    }

    return UINT32_MAX;
}

#include "direct.h"

static XrResult XRAPI_PTR xrDestroySwapchain_runtime(XrSwapchain);
static XrResult XRAPI_PTR xrDestroySession_runtime(XrSession);

static XrResult XRAPI_PTR xrDestroyInstance_runtime(XrInstance instance) {
    if (!instance || instance != rt::g_instance.handle) return XR_ERROR_HANDLE_INVALID;
    if (rt::g_session.handle) xrDestroySession_runtime(rt::g_session.handle);
    direct::shutdown();

    Logf("[SimXR] xrDestroyInstance called: instance=%llu", (unsigned long long)instance);

    // Clear the global instance
    if (instance == rt::g_instance.handle) {
        rt::g_app_vk_gipa = nullptr;
        rt::g_app_vk_instance = VK_NULL_HANDLE;
        delete udpReader;
        udpReader = nullptr;
        Log("[SimXR] xrDestroyInstance: Clearing global instance");
        rt::g_instance = {};

        // MUST destroy the window before DLL unloads!
        // The OpenXR loader may unload our DLL after this call.
        // If the window stays alive, its WndProc points to unloaded code = crash.
        {
            std::lock_guard<std::mutex> lock(rt::g_windowMutex);
            if (rt::g_persistentWindow) {
                Log("[SimXR] xrDestroyInstance: Destroying preview window");
                DestroyWindow(rt::g_persistentWindow);
                rt::g_persistentWindow = nullptr;
            }
        }
        // Also clear session window reference
        if (rt::g_session.hwnd) {
            rt::g_session.hwnd = nullptr;
        }

        // Unregister window class so it doesn't have dangling WndProc
        if (rt::g_windowClassRegistered) {
            UnregisterClassW(L"OpenXR Simulator", GetModuleHandleW(nullptr));
            rt::g_windowClassRegistered = false;
            Log("[SimXR] xrDestroyInstance: Window class unregistered");
        }
        Log("[SimXR] xrDestroyInstance: Window destroyed for safe DLL unload");
    }

    Log("[SimXR] xrDestroyInstance: SUCCESS - Returning XR_SUCCESS");
    Log("[SimXR] ========== Instance Destroyed - Waiting for new instance ==========");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetInstanceProperties_runtime(XrInstance, XrInstanceProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->type = XR_TYPE_INSTANCE_PROPERTIES;
    props->next = nullptr;
    props->runtimeVersion = XR_MAKE_VERSION(1, 0, 27);
    strncpy(props->runtimeName, "OpenXR Simulator Runtime", XR_MAX_RUNTIME_NAME_SIZE - 1);
    props->runtimeName[XR_MAX_RUNTIME_NAME_SIZE - 1] = '\0';
    Log("[SimXR] xrGetInstanceProperties: returning OpenXR Simulator Runtime");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetSystem_runtime(XrInstance, const XrSystemGetInfo* info, XrSystemId* systemId) {
    if (!info || !systemId) return XR_ERROR_VALIDATION_FAILURE;
    Logf("[SimXR] xrGetSystem: formFactor=%d", info->formFactor);
    if (info->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) {
        Log("[SimXR] xrGetSystem: ERROR - form factor not HMD");
        return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    }
    *systemId = (XrSystemId)1;
    Log("[SimXR] xrGetSystem: SUCCESS -> systemId=1");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetSystemProperties_runtime(XrInstance, XrSystemId, XrSystemProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->type = XR_TYPE_SYSTEM_PROPERTIES;
    props->next = nullptr;
    strncpy(props->systemName, "OpenXR Simulator", XR_MAX_SYSTEM_NAME_SIZE - 1);
    props->systemName[XR_MAX_SYSTEM_NAME_SIZE - 1] = '\0';
    props->systemId = 1;
    props->vendorId = 0;  // 0 = unknown vendor (more standard than 0xFFFF)
    props->graphicsProperties.maxSwapchainImageWidth = 4096;
    props->graphicsProperties.maxSwapchainImageHeight = 4096;
    props->graphicsProperties.maxLayerCount = 16;
    props->trackingProperties.positionTracking = XR_TRUE;
    props->trackingProperties.orientationTracking = XR_TRUE;
    Log("[SimXR] xrGetSystemProperties: returning OpenXR Simulator");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateViewConfigurations_runtime(XrInstance, XrSystemId, uint32_t capacity, uint32_t* count, XrViewConfigurationType* types) {
    Logf("[SimXR] xrEnumerateViewConfigurations called: capacity=%u", capacity);
    if (count) *count = 1;
    if (capacity >= 1 && types) {
        types[0] = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        Log("[SimXR] xrEnumerateViewConfigurations: Returning PRIMARY_STEREO");
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateViewConfigurationViews_runtime(XrInstance, XrSystemId, XrViewConfigurationType viewType, uint32_t capacity, uint32_t* count, XrViewConfigurationView* views) {
    if (verboseLogging) Logf("[SimXR] xrEnumerateViewConfigurationViews called: viewType=%d, capacity=%u", (int)viewType, capacity);
    if (count) *count = 2;
    if (capacity >= 2 && views) {
        // Direct frames skip the preview window, so they can be the headset's own size instead of half the screen
        bool direct = directTransport && DirectEyeWidth > 0 && DirectEyeHeight > 0 && BridgeReady();
        static bool logged = false;
        if (!logged) {
            Logf("[SimXR] Recommended eye size %dx%d (%s)", direct ? DirectEyeWidth : ViewportWidth / 2,
                 direct ? DirectEyeHeight : ViewportHeight, direct ? "direct transport" : "half the screen");
            logged = true;
        }
        for (uint32_t i = 0; i < 2; ++i) {
            views[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
            views[i].next = nullptr;
            views[i].recommendedImageRectWidth = direct ? DirectEyeWidth : monoRendering ? ViewportWidth : ViewportWidth / 2;
            views[i].recommendedImageRectHeight = direct ? DirectEyeHeight : ViewportHeight;
            views[i].recommendedSwapchainSampleCount = 1;
            views[i].maxImageRectWidth = 4096; views[i].maxImageRectHeight = 4096; views[i].maxSwapchainSampleCount = 1;
        }
        if (verboseLogging) Log("[SimXR] xrEnumerateViewConfigurationViews: Returned 2 views");
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateEnvironmentBlendModes_runtime(
    XrInstance, XrSystemId, XrViewConfigurationType, uint32_t capacity, uint32_t* count, XrEnvironmentBlendMode* modes) {
    if (count) *count = 1;
    if (capacity >= 1 && modes) modes[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrCreateSession_runtime(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    static int sessionCount = 0;
    sessionCount++;
    Log("[SimXR] ============================================");
    Logf("[SimXR] xrCreateSession called (call #%d, instance=%llu)", sessionCount, (unsigned long long)instance);
    Log("[SimXR] ============================================");
    if (!info || !session) return XR_ERROR_VALIDATION_FAILURE;

    // Some games probe a second device without destroying their first session.
    if (rt::g_session.handle) xrDestroySession_runtime(rt::g_session.handle);
    // Accept D3D11 and D3D12
    const XrBaseInStructure* entry = reinterpret_cast<const XrBaseInStructure*>(info->next);
    while (entry) {
        if (entry->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            const auto* b = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(entry);

            if (!b->device) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            // Log the device details
            ComPtr<IDXGIDevice> dxgiDevice;
            if (SUCCEEDED(b->device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
                ComPtr<IDXGIAdapter> adapter;
                if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                    DXGI_ADAPTER_DESC desc;
                    adapter->GetDesc(&desc);
                    Logf("[SimXR] xrCreateSession: App D3D11 device LUID=%llu/%llu",
                         (unsigned long long)desc.AdapterLuid.HighPart,
                         (unsigned long long)desc.AdapterLuid.LowPart);
                }
            }

            // Use sessionCount to generate unique handles
            rt::g_session.handle = (XrSession)(uintptr_t)(0x1000 + sessionCount);
            rt::g_session.d3d11Device = b->device;
            rt::g_session.usesD3D12 = false;
            rt::g_session.d3d12Device.Reset();
            rt::g_session.d3d12Queue.Reset();
            rt::ResetD3D12PreviewResources(rt::g_session);
            b->device->GetImmediateContext(rt::g_session.d3d11Context.GetAddressOf());
            // Window will be created lazily on first frame
            *session = rt::g_session.handle;
            Logf("[SimXR] xrCreateSession: SUCCESS (D3D11, handle=%llu)", (unsigned long long)rt::g_session.handle);
            // Push READY event into queue
            rt::PushState(rt::g_session.handle, XR_SESSION_STATE_READY);
            return XR_SUCCESS;
        } else if (entry->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) {
            const auto* b12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(entry);
            if (!b12->device || !b12->queue || b12->queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
                return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            rt::g_session.usesD3D12 = true;
            rt::g_session.d3d12Device = b12->device;
            rt::g_session.d3d12Queue = b12->queue;
            rt::g_session.d3d11Device.Reset();
            rt::g_session.d3d11Context.Reset();
            rt::g_session.previewSwapchain.Reset();
            rt::g_session.handle = (XrSession)(uintptr_t)(0x1000 + sessionCount);
            *session = rt::g_session.handle;
            Logf("[SimXR] xrCreateSession: SUCCESS (D3D12, handle=%llu)", (unsigned long long)rt::g_session.handle);
            rt::PushState(rt::g_session.handle, XR_SESSION_STATE_READY);
            return XR_SUCCESS;
        } else if (entry->type == XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR) {
            const auto* bGL = reinterpret_cast<const XrGraphicsBindingOpenGLWin32KHR*>(entry);
            rt::g_session.usesOpenGL = true;
            rt::g_session.usesD3D12 = false;
            rt::g_session.glDC = bGL->hDC;
            rt::g_session.glRC = bGL->hGLRC;
            rt::g_session.d3d11Device.Reset();
            rt::g_session.d3d11Context.Reset();
            rt::g_session.d3d12Device.Reset();
            rt::g_session.d3d12Queue.Reset();
            rt::g_session.previewSwapchain.Reset();
            rt::g_session.handle = (XrSession)(uintptr_t)(0x1000 + sessionCount);
            *session = rt::g_session.handle;
            Logf("[SimXR] xrCreateSession: SUCCESS (OpenGL, handle=%llu, hDC=%p, hGLRC=%p)",
                 (unsigned long long)rt::g_session.handle, bGL->hDC, bGL->hGLRC);
            rt::PushState(rt::g_session.handle, XR_SESSION_STATE_READY);
            return XR_SUCCESS;
        } else if (entry->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
            const auto* bVK = reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(entry);
            if (!bVK->instance || !bVK->physicalDevice || !bVK->device) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(bVK->physicalDevice, &families, nullptr);
            if (bVK->queueFamilyIndex >= families) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            std::vector<VkQueueFamilyProperties> queues(families);
            vkGetPhysicalDeviceQueueFamilyProperties(bVK->physicalDevice, &families, queues.data());
            const auto& family = queues[bVK->queueFamilyIndex];
            if (!(family.queueFlags & VK_QUEUE_GRAPHICS_BIT) || bVK->queueIndex >= family.queueCount)
                return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            VkQueue queue = VK_NULL_HANDLE;
            vkGetDeviceQueue(bVK->device, bVK->queueFamilyIndex, bVK->queueIndex, &queue);
            if (!queue) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.queueFamilyIndex = bVK->queueFamilyIndex;
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            VkCommandPool pool;
            if (vkCreateCommandPool(bVK->device, &poolInfo, nullptr, &pool) != VK_SUCCESS)
                return XR_ERROR_GRAPHICS_DEVICE_INVALID;
            rt::g_session.vkQueue = queue;
            rt::g_session.vkCmdPool = pool;
            rt::g_session.usesVulkan = true;
            rt::g_session.usesD3D12 = false;
            rt::g_session.usesOpenGL = false;
            rt::g_session.vkInstance = bVK->instance;
            rt::g_session.vkPhysicalDevice = bVK->physicalDevice;
            rt::g_session.vkDevice = bVK->device;
            rt::g_session.vkQueueFamilyIndex = bVK->queueFamilyIndex;
            rt::g_session.vkQueueIndex = bVK->queueIndex;
            rt::g_session.d3d11Device.Reset();
            rt::g_session.d3d11Context.Reset();
            rt::g_session.d3d12Device.Reset();
            rt::g_session.d3d12Queue.Reset();
            rt::g_session.previewSwapchain.Reset();
            rt::g_session.handle = (XrSession)(uintptr_t)(0x1000 + sessionCount);
            *session = rt::g_session.handle;
            Logf("[SimXR] xrCreateSession: SUCCESS (Vulkan, handle=%llu)", (unsigned long long)rt::g_session.handle);
            rt::PushState(rt::g_session.handle, XR_SESSION_STATE_READY);
            return XR_SUCCESS;
        }
        entry = entry->next;
    }
    Log("[SimXR] xrCreateSession: ERROR - No supported graphics binding found (D3D11/D3D12/OpenGL)");
    return XR_ERROR_GRAPHICS_DEVICE_INVALID;
}


static void releaseVulkanPreview(rt::Session& s) {
    if (s.vkPreviewSwapchain) {
        vkQueueWaitIdle(s.vkQueue);
        if (!s.vkBlitCmds.empty())
            vkFreeCommandBuffers(s.vkDevice, s.vkCmdPool, (uint32_t)s.vkBlitCmds.size(), s.vkBlitCmds.data());
        for (auto semaphore : s.vkBlitDone) vkDestroySemaphore(s.vkDevice, semaphore, nullptr);
        for (auto fence : s.vkBlitFences) vkDestroyFence(s.vkDevice, fence, nullptr);
        s.vkPreviewImages.clear();
        s.vkBlitCmds.clear();
        s.vkBlitDone.clear();
        s.vkBlitFences.clear();
        s.vkBlitSubmitted.clear();
        vkDestroySwapchainKHR(s.vkDevice, s.vkPreviewSwapchain, nullptr);
        s.vkPreviewSwapchain = VK_NULL_HANDLE;
        s.vkPreviewExtent = {};
        s.vkPreviewFormat = VK_FORMAT_UNDEFINED;
    }
    if (s.vkPreviewSurface) {
        vkDestroySurfaceKHR(s.vkInstance, s.vkPreviewSurface, nullptr);
        s.vkPreviewSurface = VK_NULL_HANDLE;
    }
}

static XrResult XRAPI_PTR xrDestroySession_runtime(XrSession s) {
    Logf("[SimXR] xrDestroySession called (handle=%llu)", (unsigned long long)s);
    if (s != rt::g_session.handle) {
        Logf("[SimXR] xrDestroySession: ERROR - Invalid handle (expected %llu)",
             (unsigned long long)rt::g_session.handle);
        return XR_ERROR_HANDLE_INVALID;
    }

    direct::sender.stop();
    direct::delivery = {};
    direct::lateReadback.reset();
    if (rt::g_session.usesVulkan) releaseVulkanPreview(rt::g_session);
    while (!rt::g_swapchains.empty()) xrDestroySwapchain_runtime(rt::g_swapchains.begin()->first);
    rt::g_session.sharingFailed = false;
    rt::g_session.directContext.Reset();
    rt::g_session.directFence.Reset();
    rt::g_session.directQuery.Reset();
    rt::g_session.directValue = 0;
    if (rt::g_session.direct12.event) CloseHandle(rt::g_session.direct12.event);
    rt::g_session.direct12 = {};
    // The window may survive a Unity compatibility probe. Its swapchain
    // and all rendering resources belong to the device of this session.
    auto& preview = rt::g_session;
    preview.previewReadback.Reset();
    preview.previewTarget.Reset();
    preview.previewSwapchain.Reset();
    rt::ResetBlitResources(preview);

    // Reset session but don't destroy the window
    rt::g_session.handle = XR_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(rt::g_eventMutex);
        rt::g_eventQueue.clear();
    }
    rt::g_session.d3d11Device.Reset();
    rt::g_session.d3d11Context.Reset();
    rt::g_session.usesD3D12 = false;
    rt::g_session.d3d12Device.Reset();
    rt::g_session.d3d12Queue.Reset();
    rt::ResetD3D12PreviewResources(rt::g_session);
    // Reset OpenGL state
    rt::g_session.usesOpenGL = false;
    rt::g_session.glDC = nullptr;
    rt::g_session.glRC = nullptr;
    // Reset Vulkan state
    if (rt::g_session.usesVulkan) {
        auto& vk = rt::g_session;
        direct::waitVulkan(vk, UINT64_MAX);
        direct::freeVulkanBuffer(vk);
        if (vk.vkUploadFence) vkDestroyFence(vk.vkDevice, vk.vkUploadFence, nullptr);
        if (vk.vkAcquireFence) vkDestroyFence(vk.vkDevice, vk.vkAcquireFence, nullptr);
        if (vk.vkSyncBuffer) vkDestroyBuffer(vk.vkDevice, vk.vkSyncBuffer, nullptr);
        if (vk.vkSyncBufferMemory) vkFreeMemory(vk.vkDevice, vk.vkSyncBufferMemory, nullptr);
        vk.vkUploadCmd = VK_NULL_HANDLE;
        vk.vkUploadFence = vk.vkAcquireFence = VK_NULL_HANDLE;
        vk.vkSyncBuffer = VK_NULL_HANDLE;
        vk.vkSyncBufferMemory = VK_NULL_HANDLE;
        if (rt::g_session.vkCmdPool != VK_NULL_HANDLE && rt::g_session.vkDevice != VK_NULL_HANDLE) {
            vkDestroyCommandPool(rt::g_session.vkDevice, rt::g_session.vkCmdPool, nullptr);
        }
        rt::g_session.vkCmdPool = VK_NULL_HANDLE;
        rt::g_session.vkQueue = VK_NULL_HANDLE;
        rt::g_session.vkDevice = VK_NULL_HANDLE;
        rt::g_session.vkPhysicalDevice = VK_NULL_HANDLE;
        rt::g_session.vkInstance = VK_NULL_HANDLE;
        rt::g_session.vkQueueFamilyIndex = 0;
        rt::g_session.vkQueueIndex = 0;
        rt::g_session.usesVulkan = false;
    }
    rt::g_session.hwnd = nullptr;  // Clear from session but window still exists
    rt::g_session.previewWidth = ViewportWidth;
    rt::g_session.previewHeight = ViewportHeight;
    rt::g_session.isFocused = false;
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    rt::g_referenceSpacePose.clear();
    rt::g_referenceSpaceType.clear();
    rt::g_controllerSpaces.clear();
    rt::g_controllerGrips.clear();
    rt::g_controllerPoses.clear();
    rt::g_controllerInfo.clear();
    rt::g_locateSpaces.clear();
    rt::g_locationStream = rt::LocationStream::Idle;
    rt::g_frameClock = {};
    rt::g_display = {};
    FOVH = FOVV = -1.0f;
    rt::g_spacesChanged = true;
    rt::g_lastRecenterID = 0;
    rt::g_leftController = rt::g_rightController = {};
    IPDVal = 0;
    OpenXRFrameID = 0;
    rt::g_sessionWasVR = false;
    rt::g_stereoPreview = false;
    isVR = false;
    Log("[SimXR] xrDestroySession: SUCCESS");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateSwapchainFormats_runtime(XrSession, uint32_t capacity, uint32_t* count, int64_t* formats) {
    // OpenGL path - return GL internal formats
    if (rt::g_session.usesOpenGL) {
        const int64_t supportedFormats[] = {
            GL_SRGB8_ALPHA8,          // sRGB
            GL_RGBA8,                 // Standard RGBA
            GL_RGBA16F,               // HDR format
            GL_RGBA32F,               // High precision
            GL_RGB10_A2,              // HDR10 format
            GL_DEPTH_COMPONENT32F,    // Depth buffer
            GL_DEPTH24_STENCIL8,      // Depth + stencil
            GL_DEPTH_COMPONENT16      // 16-bit depth
        };
        const uint32_t formatCount = sizeof(supportedFormats) / sizeof(supportedFormats[0]);

        if (count) *count = formatCount;
        if (capacity > 0 && formats) {
            uint32_t copyCount = (capacity < formatCount) ? capacity : formatCount;
            for (uint32_t i = 0; i < copyCount; ++i) {
                formats[i] = supportedFormats[i];
            }
            Logf("[SimXR] xrEnumerateSwapchainFormats(OpenGL): Returned %u formats (first: 0x%X)", copyCount, (int)formats[0]);
        }
        return XR_SUCCESS;
    }

    // Vulkan path - return VkFormat values
    if (rt::g_session.usesVulkan) {
        const int64_t supportedFormats[] = {
            VK_FORMAT_R8G8B8A8_UNORM,
            VK_FORMAT_R8G8B8A8_SRGB,
            VK_FORMAT_B8G8R8A8_UNORM,
            VK_FORMAT_B8G8R8A8_SRGB,
            VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_FORMAT_A2B10G10R10_UNORM_PACK32,
            VK_FORMAT_D32_SFLOAT,
            VK_FORMAT_D24_UNORM_S8_UINT,
            VK_FORMAT_D16_UNORM,
        };
        const uint32_t formatCount = sizeof(supportedFormats) / sizeof(supportedFormats[0]);
        if (count) *count = formatCount;
        if (capacity > 0 && formats) {
            uint32_t copyCount = (capacity < formatCount) ? capacity : formatCount;
            for (uint32_t i = 0; i < copyCount; ++i) formats[i] = supportedFormats[i];
            Logf("[SimXR] xrEnumerateSwapchainFormats(Vulkan): Returned %u formats", copyCount);
        }
        return XR_SUCCESS;
    }

    // D3D11/D3D12 path - return DXGI formats
    const int64_t supportedFormats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,  // Unity often prefers sRGB
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,  // UEVR uses this
        DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT,   // HDR format
        DXGI_FORMAT_R32G32B32A32_FLOAT,   // High precision
        DXGI_FORMAT_R10G10B10A2_UNORM,    // HDR10 format
        DXGI_FORMAT_D32_FLOAT_S8X24_UINT, // UEVR's preferred depth format
        DXGI_FORMAT_D32_FLOAT,            // Depth buffer
        DXGI_FORMAT_D24_UNORM_S8_UINT,    // Depth + stencil
        DXGI_FORMAT_D16_UNORM             // 16-bit depth
    };
    const uint32_t formatCount = sizeof(supportedFormats) / sizeof(supportedFormats[0]);

    if (count) *count = formatCount;
    if (capacity > 0 && formats) {
        uint32_t copyCount = (capacity < formatCount) ? capacity : formatCount;
        for (uint32_t i = 0; i < copyCount; ++i) {
            formats[i] = supportedFormats[i];
        }
        Logf("[SimXR] xrEnumerateSwapchainFormats: Returned %u formats (first: %d)", copyCount, (int)formats[0]);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrCreateSwapchain_runtime(XrSession session, const XrSwapchainCreateInfo* ci, XrSwapchain* sc) {
    if (!session || session != rt::g_session.handle) return XR_ERROR_HANDLE_INVALID;
    if (!ci || !sc || !ci->width || !ci->height || ci->arraySize > UINT16_MAX || ci->mipCount > UINT16_MAX)
        return XR_ERROR_VALIDATION_FAILURE;
    if (ci->createFlags & XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT)
        return XR_ERROR_FEATURE_UNSUPPORTED;
    if (verboseLogging) {
        Logf("[SimXR] xrCreateSwapchain: format=%lld, size=%ux%u, arraySize=%u, mipCount=%u, sampleCount=%u, usageFlags=0x%llX",
             ci->format, ci->width, ci->height, ci->arraySize, ci->mipCount, ci->sampleCount, ci->usageFlags);
    }
    rt::Swapchain chain{};
    chain.handle = (XrSwapchain)(rt::g_nextSwapchainHandle++);
    chain.format = (DXGI_FORMAT)ci->format;  // Store the original requested format
    chain.width = ci->width;
    chain.height = ci->height;
    chain.arraySize = ci->arraySize ? ci->arraySize : 1;
    chain.staticImage = (ci->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) != 0;
    chain.imageCount = chain.staticImage ? 1 : 3;
    chain.mipCount = ci->mipCount ? ci->mipCount : 1;
    const bool depth = chain.format == DXGI_FORMAT_D32_FLOAT || chain.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                       chain.format == DXGI_FORMAT_D16_UNORM || chain.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const bool sampledDepth = depth && (ci->usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT);
    const bool mutableFormat = sampledDepth || (ci->usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT);
    if (rt::g_session.usesD3D12) {
        chain.backend = rt::Swapchain::Backend::D3D12;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = chain.width;
        rd.Height = chain.height;
        rd.DepthOrArraySize = (UINT16)chain.arraySize;
        rd.MipLevels = (UINT16)chain.mipCount;
        rd.Format = mutableFormat ? ToTypeless(chain.format) : chain.format;
        rd.SampleDesc.Count = ci->sampleCount ? ci->sampleCount : 1;
        rd.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (!depth && (ci->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT))
            rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (depth) chain.imageState12 = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        HRESULT hr = direct::createImages12(chain, rd);
        if (FAILED(hr)) {
            Logf("[SimXR] Failed to create D3D12 swapchain images: 0x%08X", (unsigned)hr);
            return hr == E_OUTOFMEMORY ? XR_ERROR_OUT_OF_MEMORY : XR_ERROR_RUNTIME_FAILURE;
        }
        uint32_t format = direct::vkFormat(chain.format);
        if (directTransport && format && chain.arraySize <= WXR_BRIDGE_MAX_VIEWS && BridgeReady() &&
            (direct::capabilities & WXR_BRIDGE_CAP_UPLOAD))
            direct::attachUpload(chain, format);
        rt::g_swapchains.emplace(chain.handle, std::move(chain));
        *sc = chain.handle;
        Logf("[SimXR] xrCreateSwapchain(D3D12): sc=%llu fmt=%d %ux%u array=%u samples=%u", (unsigned long long)*sc, (int)ci->format, ci->width, ci->height, ci->arraySize, ci->sampleCount);
        return XR_SUCCESS;
    }
    // Vulkan path
    if (rt::g_session.usesVulkan) {
        XrResult result = direct::createVulkan(chain, *ci);
        if (XR_FAILED(result)) {
            direct::destroyVulkan(chain);
            return result;
        }
        rt::g_swapchains.emplace(chain.handle, std::move(chain));
        *sc = chain.handle;
        Logf("[SimXR] xrCreateSwapchain(Vulkan): sc=%llu fmt=%d %ux%u array=%u",
             (unsigned long long)*sc, (int)ci->format, ci->width, ci->height, ci->arraySize);
        return XR_SUCCESS;
    }
    // OpenGL path
    if (rt::g_session.usesOpenGL) {
        chain.backend = rt::Swapchain::Backend::OpenGL;

        // Check the current GL context state
        HGLRC currentRC = wglGetCurrentContext();
        HDC currentDC = wglGetCurrentDC();
        Logf("[SimXR] OpenGL swapchain: currentRC=%p, currentDC=%p, sessionRC=%p, sessionDC=%p",
             currentRC, currentDC, rt::g_session.glRC, rt::g_session.glDC);

        // If the app's context is already current, use it directly
        // Otherwise, switch to the app's context
        HGLRC prevRC = currentRC;
        HDC prevDC = currentDC;
        bool contextSwitched = false;

        if (currentRC != rt::g_session.glRC) {
            Log("[SimXR] Context mismatch - switching to app's context");
            if (!wglMakeCurrent(rt::g_session.glDC, rt::g_session.glRC)) {
                Logf("[SimXR] xrCreateSwapchain(OpenGL): wglMakeCurrent failed (error=%lu)", GetLastError());
                return XR_ERROR_RUNTIME_FAILURE;
            }
            contextSwitched = true;
        } else {
            Log("[SimXR] App's GL context is already current - good!");
        }

        // Log the GL version and renderer for debugging
        const char* glVersion = (const char*)glGetString(GL_VERSION);
        const char* glRenderer = (const char*)glGetString(GL_RENDERER);
        Logf("[SimXR] GL context: version=%s, renderer=%s",
             glVersion ? glVersion : "(null)", glRenderer ? glRenderer : "(null)");

        // Map format to OpenGL internal format and pixel format
        // The format from createInfo is a GL internal format (e.g. GL_RGBA8) when using OpenGL path
        auto GLFormatToPixelFormat = [](GLenum internalFmt) -> GLenum {
            switch (internalFmt) {
                case GL_SRGB8_ALPHA8:
                case GL_RGBA8:
                    return GL_RGBA;
                case GL_RGBA16F:
                case GL_RGBA32F:
                    return GL_RGBA;
                case GL_RGB10_A2:
                    return GL_RGBA;
                case GL_DEPTH_COMPONENT32F:
                case GL_DEPTH_COMPONENT16:
                    return GL_DEPTH_COMPONENT;
                case GL_DEPTH24_STENCIL8:
                    return GL_DEPTH_STENCIL;
                default:
                    return GL_RGBA;  // Default fallback
            }
        };

        // ci->format already contains the GL internal format
        GLenum glInternalFormat = (GLenum)ci->format;
        GLenum glFormat = GLFormatToPixelFormat(glInternalFormat);
        chain.glInternalFormat = glInternalFormat;

        bool isDepthFormat = (glInternalFormat == GL_DEPTH_COMPONENT32F ||
                              glInternalFormat == GL_DEPTH24_STENCIL8 ||
                              glInternalFormat == GL_DEPTH_COMPONENT16);

        // Load glTexImage3D if needed for array textures
        if (chain.arraySize > 1 && !EnsureGLTexImage3D()) {
            wglMakeCurrent(prevDC, prevRC);
            return XR_ERROR_RUNTIME_FAILURE;
        }

        // Create OpenGL textures
        for (uint32_t i = 0; i < chain.imageCount; ++i) {
            GLuint tex;
            glGenTextures(1, &tex);

            if (chain.arraySize > 1) {
                // Use texture array
                glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
                g_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, glInternalFormat,
                               chain.width, chain.height, chain.arraySize,
                               0, glFormat, GL_UNSIGNED_BYTE, nullptr);
                glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
            } else {
                // Use regular 2D texture
                glBindTexture(GL_TEXTURE_2D, tex);
                if (isDepthFormat) {
                    GLenum type = (glInternalFormat == GL_DEPTH24_STENCIL8) ? GL_UNSIGNED_INT_24_8 : GL_FLOAT;
                    glTexImage2D(GL_TEXTURE_2D, 0, glInternalFormat,
                                 chain.width, chain.height, 0,
                                 glFormat, type, nullptr);
                } else {
                    // DEBUG: Initialize with bright green to verify texture pipeline
                    std::vector<uint8_t> initData(chain.width * chain.height * 4);
                    for (size_t p = 0; p < initData.size(); p += 4) {
                        initData[p + 0] = 0;    // R
                        initData[p + 1] = 255;  // G - bright green
                        initData[p + 2] = 0;    // B
                        initData[p + 3] = 255;  // A
                    }
                    glTexImage2D(GL_TEXTURE_2D, 0, glInternalFormat,
                                 chain.width, chain.height, 0,
                                 GL_RGBA, GL_UNSIGNED_BYTE, initData.data());
                    Logf("[SimXR] Initialized tex %u with GREEN data", tex);
                }
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glBindTexture(GL_TEXTURE_2D, 0);
            }

            GLenum err = glGetError();
            if (err != GL_NO_ERROR) {
                Logf("[SimXR] OpenGL texture creation error[%u]: 0x%X", i, err);
                if (contextSwitched) wglMakeCurrent(prevDC, prevRC);
                return XR_ERROR_RUNTIME_FAILURE;
            }

            // Verify the texture is valid
            GLboolean isValid = glIsTexture(tex);
            chain.imagesGL.push_back(tex);
            Logf("[SimXR] Created GL texture[%u]: %u (format=0x%X, valid=%d)", i, tex, glInternalFormat, isValid);
        }

        // Restore previous context only if we switched
        if (contextSwitched) {
            Log("[SimXR] Restoring previous GL context");
            wglMakeCurrent(prevDC, prevRC);
        }

        rt::g_swapchains.emplace(chain.handle, std::move(chain));
        *sc = chain.handle;
        Logf("[SimXR] xrCreateSwapchain(OpenGL): sc=%llu fmt=%d %ux%u array=%u imageCount=%u",
             (unsigned long long)*sc, (int)ci->format, ci->width, ci->height, ci->arraySize, chain.imageCount);
        return XR_SUCCESS;
    }
    // D3D11 path
    D3D11_TEXTURE2D_DESC td{};

    // A default D3D11 view inherits the resource format. Preserve it unless
    // the client needs alternate views (including shader-readable depth).
    td.Format = mutableFormat ? ToTypeless(chain.format) : chain.format;
    td.Width = chain.width;
    td.Height = chain.height;
    td.ArraySize = chain.arraySize;
    td.MipLevels = chain.mipCount;
    chain.mipCount = td.MipLevels;
    td.SampleDesc.Count = ci->sampleCount ? ci->sampleCount : 1;
    td.SampleDesc.Quality = 0;  // Must be 0 for non-MSAA
    // Set bind flags based on format type

    if (depth) {
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        // Typeless depth formats can also be shader resources
        if (sampledDepth) {
            td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        }
    } else {
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

        // Add unordered access if requested
        if (ci->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) {
            td.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        }
    }

    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;

    // Set MiscFlags based on what Unity might need
    td.MiscFlags = 0;

    if (!direct::createD3D11(chain, td, !depth))
        return XR_ERROR_RUNTIME_FAILURE;
    rt::g_swapchains.emplace(chain.handle, std::move(chain));
    *sc = chain.handle;
    Logf("[SimXR] xrCreateSwapchain: sc=%llu fmt=%d %ux%u array=%u samples=%u", (unsigned long long)*sc, (int)ci->format, ci->width, ci->height, ci->arraySize, ci->sampleCount);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateSwapchainImages_runtime(XrSwapchain sc, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images) {
    auto it = rt::g_swapchains.find(sc); if (it == rt::g_swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (it->second.backend == rt::Swapchain::Backend::D3D12) {
        const uint32_t n = (uint32_t)it->second.images12.size();
        if (count) *count = n;
        if (capacity >= n && images) {
            auto* arr = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
            for (uint32_t i = 0; i < n; ++i) { arr[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR; arr[i].texture = it->second.images12[i].Get(); }
        }
        if (verboseLogging) Logf("[SimXR] xrEnumerateSwapchainImages(D3D12): sc=%llu count=%u", (unsigned long long)sc, n);
        return XR_SUCCESS;
    } else if (it->second.backend == rt::Swapchain::Backend::OpenGL) {
        const uint32_t n = (uint32_t)it->second.imagesGL.size();
        if (count) *count = n;
        if (capacity >= n && images) {
            auto* arr = reinterpret_cast<XrSwapchainImageOpenGLKHR*>(images);
            for (uint32_t i = 0; i < n; ++i) {
                arr[i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
                arr[i].image = it->second.imagesGL[i];
            }
        } else {
            if (verboseLogging) Logf("[SimXR] xrEnumerateSwapchainImages(OpenGL): sc=%llu count=%u (query only)", (unsigned long long)sc, n);
        }
        return XR_SUCCESS;
    } else if (it->second.backend == rt::Swapchain::Backend::Vulkan) {
        const uint32_t n = (uint32_t)it->second.imagesVK.size();
        if (count) *count = n;
        if (capacity >= n && images) {
            auto* arr = reinterpret_cast<XrSwapchainImageVulkanKHR*>(images);
            for (uint32_t i = 0; i < n; ++i) {
                arr[i].type  = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
                arr[i].next  = nullptr;
                arr[i].image = it->second.imagesVK[i];
            }
        }
        if (verboseLogging) Logf("[SimXR] xrEnumerateSwapchainImages(Vulkan): sc=%llu count=%u", (unsigned long long)sc, n);
        return XR_SUCCESS;
    } else {
        const uint32_t n = (uint32_t)it->second.images.size();
        if (count) *count = n;
        if (capacity >= n && images) {
            auto* arr = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
            for (uint32_t i = 0; i < n; ++i) { arr[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR; arr[i].texture = it->second.images[i].Get(); }
        }
        if (verboseLogging) Logf("[SimXR] xrEnumerateSwapchainImages(D3D11): sc=%llu count=%u", (unsigned long long)sc, n);
        return XR_SUCCESS;
    }
}

static XrResult XRAPI_PTR xrAcquireSwapchainImage_runtime(XrSwapchain sc, const XrSwapchainImageAcquireInfo*, uint32_t* index) {
    auto it = rt::g_swapchains.find(sc); if (it == rt::g_swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    auto& ch = it->second;
    if (!index) return XR_ERROR_VALIDATION_FAILURE;
    if (ch.acquired == ch.imageCount || (ch.staticImage && ch.lastAcquired != UINT32_MAX))
        return XR_ERROR_CALL_ORDER_INVALID;
    uint32_t i = ch.nextIndex;
    ch.nextIndex = (ch.nextIndex + 1) % ch.imageCount;
    ++ch.acquired;
    *index = ch.lastAcquired = i;

    static int acquireCount = 0;
    if ((++acquireCount % 60 == 1) && verboseLogging) {  // Log every 60 calls
        Logf("[SimXR] xrAcquireSwapchainImage: sc=%llu idx=%u (format=%d, %ux%u)",
             (unsigned long long)sc, i, (int)ch.format, ch.width, ch.height);
    }
    return XR_SUCCESS;
}
static uint32_t oldestAcquired(const rt::Swapchain& chain) {
    return (chain.nextIndex + chain.imageCount - chain.acquired) % chain.imageCount;
}

static XrResult XRAPI_PTR xrWaitSwapchainImage_runtime(XrSwapchain sc, const XrSwapchainImageWaitInfo* info) {
    auto it = rt::g_swapchains.find(sc);
    if (it == rt::g_swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!info || info->timeout < 0) return XR_ERROR_VALIDATION_FAILURE;
    auto& ch = it->second;
    if (!ch.acquired || ch.waited) return XR_ERROR_CALL_ORDER_INVALID;
    if (!ch.bridgeIds.empty()) {
        const uint32_t id = ch.bridgeIds[oldestAcquired(ch)];
        XrResult result = ch.upload ? direct::waitReadback(id, info->timeout)
                                    : direct::waitShared(id, info->timeout);
        if (result != XR_SUCCESS) return result;
    }
    ch.waited = true;
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrReleaseSwapchainImage_runtime(XrSwapchain sc, const XrSwapchainImageReleaseInfo*) {
    auto it = rt::g_swapchains.find(sc);
    if (it == rt::g_swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    auto& ch = it->second;
    if (!ch.waited) return XR_ERROR_CALL_ORDER_INVALID;
    ch.lastReleased = oldestAcquired(ch);
    --ch.acquired;
    ch.waited = false;
    ch.uploaded = 0;

    static int releaseCount = 0;
    bool shouldLog = (++releaseCount <= 10);
    if ((shouldLog || releaseCount % 60 == 1) && verboseLogging) {
        Logf("[SimXR] xrReleaseSwapchainImage: sc=%llu released=%u", (unsigned long long)sc, ch.lastReleased);
    }
    return XR_SUCCESS;
}

// Helper struct to save and restore D3D11 context state using RAII
struct D3D11StateBackup {
    D3D11StateBackup(ID3D11DeviceContext* ctx) : ctx_(ctx) {
        // IA
        ctx_->IAGetInputLayout(&ia_input_layout);
        ctx_->IAGetVertexBuffers(0, 1, ia_vertex_buffer.GetAddressOf(), &ia_stride, &ia_offset);
        ctx_->IAGetPrimitiveTopology(&ia_primitive_topology);
        // RS
        rs_num_viewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx_->RSGetViewports(&rs_num_viewports, rs_viewports);
        rs_num_scissor_rects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx_->RSGetScissorRects(&rs_num_scissor_rects, rs_scissor_rects);
        ctx_->RSGetState(&rs_state);
        // OM
        ctx_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, om_rtvs, &om_dsv);
        ctx_->OMGetBlendState(&om_blend_state, om_blend_factor, &om_sample_mask);
        ctx_->OMGetDepthStencilState(&om_depth_stencil_state, &om_stencil_ref);
        // A game's geometry or tessellation stage can discard the preview triangles.
        ctx_->VSGetShader(vs.shader.GetAddressOf(), vs.classes, &vs.count);
        ctx_->HSGetShader(hs.shader.GetAddressOf(), hs.classes, &hs.count);
        ctx_->DSGetShader(ds.shader.GetAddressOf(), ds.classes, &ds.count);
        ctx_->GSGetShader(gs.shader.GetAddressOf(), gs.classes, &gs.count);
        ctx_->PSGetShader(ps.shader.GetAddressOf(), ps.classes, &ps.count);
        if (hs.shader) ctx_->HSSetShader(nullptr, nullptr, 0);
        if (ds.shader) ctx_->DSSetShader(nullptr, nullptr, 0);
        if (gs.shader) ctx_->GSSetShader(nullptr, nullptr, 0);
        // blitViewToHalf binds slot 0 of each of these, so slot 0 is all that has to survive it.
        // Saving every slot cost ~145 Get calls plus an AddRef and a Release on each bound object,
        // every frame, on the thread whose job is getting the frame out.
        ctx_->PSGetSamplers(0, 1, ps_samplers);
        ctx_->PSGetShaderResources(0, 1, ps_srvs);
        // The blit binds its own PS constant buffer in slot 0 and nothing restored the game's
        ctx_->PSGetConstantBuffers(0, 1, ps_constant_buffers);
    }

    ~D3D11StateBackup() {
        // Restore state
        ctx_->IASetInputLayout(ia_input_layout);
        ctx_->IASetVertexBuffers(0, 1, ia_vertex_buffer.GetAddressOf(), &ia_stride, &ia_offset);
        ctx_->IASetPrimitiveTopology(ia_primitive_topology);
        ctx_->RSSetViewports(rs_num_viewports, rs_viewports);
        ctx_->RSSetScissorRects(rs_num_scissor_rects, rs_scissor_rects);
        ctx_->RSSetState(rs_state);
        ctx_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, om_rtvs, om_dsv);
        ctx_->OMSetBlendState(om_blend_state, om_blend_factor, om_sample_mask);
        ctx_->OMSetDepthStencilState(om_depth_stencil_state, om_stencil_ref);
        ctx_->VSSetShader(vs.shader.Get(), vs.classes, vs.count);
        if (hs.shader) ctx_->HSSetShader(hs.shader.Get(), hs.classes, hs.count);
        if (ds.shader) ctx_->DSSetShader(ds.shader.Get(), ds.classes, ds.count);
        if (gs.shader) ctx_->GSSetShader(gs.shader.Get(), gs.classes, gs.count);
        ctx_->PSSetShader(ps.shader.Get(), ps.classes, ps.count);
        ctx_->PSSetSamplers(0, 1, ps_samplers);
        ctx_->PSSetShaderResources(0, 1, ps_srvs);
        ctx_->PSSetConstantBuffers(0, 1, ps_constant_buffers);

        // Release COM references
        if (ia_input_layout) ia_input_layout->Release();
        if (rs_state) rs_state->Release();
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) if (om_rtvs[i]) om_rtvs[i]->Release();
        if (om_dsv) om_dsv->Release();
        if (om_blend_state) om_blend_state->Release();
        if (om_depth_stencil_state) om_depth_stencil_state->Release();
        if (ps_samplers[0]) ps_samplers[0]->Release();
        if (ps_srvs[0]) ps_srvs[0]->Release();
        if (ps_constant_buffers[0]) ps_constant_buffers[0]->Release();
    }

private:
    ID3D11DeviceContext* ctx_;
    // IA State
    ID3D11InputLayout* ia_input_layout = nullptr;
    ComPtr<ID3D11Buffer> ia_vertex_buffer;
    UINT ia_stride = 0, ia_offset = 0;
    D3D11_PRIMITIVE_TOPOLOGY ia_primitive_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    // RS State
    UINT rs_num_viewports = 0, rs_num_scissor_rects = 0;
    D3D11_VIEWPORT rs_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    D3D11_RECT rs_scissor_rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    ID3D11RasterizerState* rs_state = nullptr;
    // OM State
    ID3D11RenderTargetView* om_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = { nullptr };
    ID3D11DepthStencilView* om_dsv = nullptr;
    ID3D11BlendState* om_blend_state = nullptr;
    FLOAT om_blend_factor[4] = { 0.0f };
    UINT om_sample_mask = 0;
    ID3D11DepthStencilState* om_depth_stencil_state = nullptr;
    UINT om_stencil_ref = 0;
    // GetShader takes the class array capacity and returns owning references.
    template<class T> struct SavedShader {
        ComPtr<T> shader;
        ID3D11ClassInstance* classes[D3D11_SHADER_MAX_INTERFACES]{};
        UINT count = UINT(std::size(classes));
        ~SavedShader() {
            for (UINT i = 0; i < count; ++i) if (classes[i]) classes[i]->Release();
        }
    };
    SavedShader<ID3D11VertexShader> vs;
    SavedShader<ID3D11HullShader> hs;
    SavedShader<ID3D11DomainShader> ds;
    SavedShader<ID3D11GeometryShader> gs;
    SavedShader<ID3D11PixelShader> ps;
    ID3D11SamplerState* ps_samplers[1] = { nullptr };
    ID3D11ShaderResourceView* ps_srvs[1] = { nullptr };
    ID3D11Buffer* ps_constant_buffers[1] = { nullptr };
};

static XrResult XRAPI_PTR xrPollEvent_runtime(XrInstance, XrEventDataBuffer* event) {
    if (!event) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard<std::mutex> lock(rt::g_eventMutex);
    if (rt::g_eventQueue.empty()) return XR_EVENT_UNAVAILABLE;
    *event = rt::g_eventQueue.front();
    rt::g_eventQueue.pop_front();
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrBeginSession_runtime(XrSession s, const XrSessionBeginInfo*) {
    Log("[SimXR] ============================================");
    Logf("[SimXR] xrBeginSession called (session=%llu)", (unsigned long long)s);
    Log("[SimXR] Session started - moving to SYNCHRONIZED/VISIBLE states");
    Log("[SimXR] ============================================");
    rt::PushState(s, XR_SESSION_STATE_SYNCHRONIZED);
    rt::PushState(s, XR_SESSION_STATE_VISIBLE);
    rt::PushState(s, XR_SESSION_STATE_FOCUSED);
    return XR_SUCCESS;
}
static XrResult XRAPI_PTR xrEndSession_runtime(XrSession s) { Log("[SimXR] xrEndSession"); rt::PushState(s, XR_SESSION_STATE_STOPPING); rt::PushState(s, XR_SESSION_STATE_IDLE); return XR_SUCCESS; }
static XrResult XRAPI_PTR xrRequestExitSession_runtime(XrSession s) { rt::PushState(s, XR_SESSION_STATE_EXITING); return XR_SUCCESS; }
// Splitting whole seconds from the fractional ticks avoids the overflow
// of counter * 1e9 after about fifteen minutes at Wine's 10 MHz frequency.
static int64_t ClockFrequency() {
    static const int64_t frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return frequency;
}

static int64_t ScaleTime(int64_t value, int64_t from, int64_t to) {
    if (value < 0 || from <= 0 || to <= 0 || value / from > INT64_MAX / to) return -1;
    const int64_t seconds = value / from * to;
    const int64_t remainder = value % from;
    if (remainder > (INT64_MAX - from / 2) / to) return -1;
    const int64_t fraction = (remainder * to + from / 2) / from;
    return seconds <= INT64_MAX - fraction ? seconds + fraction : -1;
}

static XrTime ClockNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return ScaleTime(now.QuadPart, ClockFrequency(), 1000000000);
}

// Caller holds g_trackingMutex.
static void updateLocations(const WxrHostState& host) {
    // Each snapshot supersedes the previous one. Ignore a late reply for
    // a destroyed space and clear pairs absent from this frame.
    for (auto& entry : rt::g_locateSpaces) entry.second = {};
    constexpr XrSpaceLocationFlags all = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                                         XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    for (size_t i = 0; i < host.poses.size(); ++i) {
        const auto& in = host.poses[i];
        auto it = rt::g_locateSpaces.find({(XrSpace)(intptr_t)in.space, (XrSpace)(intptr_t)in.baseSpace});
        if (it == rt::g_locateSpaces.end()) continue;
        rt::g_locationStream = rt::LocationStream::Started;
        const auto& p = in.pose;
        if (p[3] == 0 && p[4] == 0 && p[5] == 0 && p[6] == 0) continue;
        auto& sample = it->second;
        sample.flags = host.locations.empty() ? all : host.locations[i] & all;
        if (sample.flags & XR_SPACE_LOCATION_POSITION_VALID_BIT) sample.pose.position = {p[0], p[1], p[2]};
        if (sample.flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) sample.pose.orientation = {p[3], p[4], p[5], p[6]};
        const auto& v = in.velocity;
        sample.velocity.velocityFlags = (XrSpaceVelocityFlags)v[0];
        sample.velocity.linearVelocity = {v[1], v[2], v[3]};
        sample.velocity.angularVelocity = {v[4], v[5], v[6]};
    }
}

static XrResult XRAPI_PTR xrWaitFrame_runtime(XrSession, const XrFrameWaitInfo*, XrFrameState* s) {
    if (!s) return XR_ERROR_VALIDATION_FAILURE;
    MSG msg; while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }

    auto& clock = rt::g_frameClock;
    // Old hosts do not advertise native frame boundaries. Only those
    // hosts use local pacing, before reading the latest head/hand poses.
    if (!clock.nativeTime) {
        while (true) {
            const XrDuration remaining = clock.predicted - ClockNow();
            if (remaining <= 0 || remaining > clock.period) break;
            Sleep(static_cast<DWORD>(remaining / 1000000));
        }
    }
    static WxrHostState host;
    if (!udpReader || !udpReader->GetState(host, clock.nativeTime)) {
        Log("[SimXR] xrWaitFrame: No host tracking stream");
        return XR_ERROR_RUNTIME_FAILURE;
    }
    clock.publish(host.display, host.floats[11], ClockNow(), *s);

    const float* floats = host.floats;
    const bool* buttonBools = host.buttons;
    int openXRFrameID = host.frameId;
    int recenterID = host.recenterId;

    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    updateLocations(host);

    OpenXRFrameID = openXRFrameID;

    // Check if recenter should be called
    if (rt::g_lastRecenterID != recenterID) {
        XrEventDataReferenceSpaceChangePending e{XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING};
        e.session = rt::g_session.handle;
        e.changeTime = s->predictedDisplayTime;
        e.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        rt::enqueue(e);
        rt::g_lastRecenterID = recenterID;
    }

    rt::updateDisplay(host);

    rt::g_leftController.gripPressed = buttonBools[0];
    rt::g_leftController.menuPressed = buttonBools[1];
    rt::g_leftController.thumbstickPressed = buttonBools[2];
    rt::g_leftController.triggerPressed = buttonBools[7];
    rt::g_leftController.primaryPressed = buttonBools[8];
    rt::g_leftController.secondaryPressed = buttonBools[9];
    rt::g_rightController.primaryPressed = buttonBools[10];
    rt::g_rightController.secondaryPressed = buttonBools[11];
    rt::g_rightController.gripPressed = buttonBools[12];
    rt::g_rightController.thumbstickPressed = buttonBools[13];
    rt::g_rightController.triggerPressed = buttonBools[18];
    rt::g_rightController.menuPressed = (buttonBools[12] && buttonBools[1]); //Right grip + L Menu to trigger the OpenXR menu

    rt::g_leftController.thumbstick = makeXrVector2f(floats[0], floats[1]);
    rt::g_rightController.thumbstick = makeXrVector2f(floats[2], floats[3]);
    rt::g_leftController.triggerValue = floats[4];
    rt::g_leftController.gripValue = floats[5];
    rt::g_rightController.triggerValue = floats[6];
    rt::g_rightController.gripValue = floats[7];

    return XR_SUCCESS;
}

static std::string PoseToString(const XrPosef& pose) {
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::setprecision(std::numeric_limits<float>::max_digits10);
    ss << pose.position.x << " "
       << pose.position.y << " "
       << pose.position.z << " "
       << pose.orientation.x << " "
       << pose.orientation.y << " "
       << pose.orientation.z << " "
       << pose.orientation.w;
    return ss.str();
}

// Caller holds g_trackingMutex.
static void sendUdpData() {
    // XrAPI v0.5 data
    std::string msg = "";
    msg += "0 0 ";                                //haptics
    msg += isVR ? "1 " : "2 ";                    //VR
    msg += monoRendering || !isVR ? "-1 " : "1 "; //3D

    // Custom FOV
    msg += std::to_string(FOVH / toRadians) + " ";
    msg += std::to_string(FOVV / toRadians) + " ";

    // XrAPI v0.6 reference spaces
    msg += std::to_string(rt::g_referenceSpaceType.size()) + " ";
    for (const auto& [space, referenceSpaceType] : rt::g_referenceSpaceType) {
        msg += std::to_string((uintptr_t)space) + " ";
        // The host has no LOCAL_FLOOR; its STAGE is on the floor and follows the recenter, which is the same thing
        msg += std::to_string(referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR ? XR_REFERENCE_SPACE_TYPE_STAGE : referenceSpaceType) + " ";
        msg += PoseToString(rt::g_referenceSpacePose[space]) + " ";
    }

    // XrAPI v0.6 action spaces
    msg += std::to_string(rt::g_controllerSpaces.size()) + " ";
    for (const auto& [space, controllerType] : rt::g_controllerSpaces) {
        msg += std::to_string((uintptr_t)space) + " ";
        msg += std::to_string(controllerType) + " ";
        msg += rt::g_controllerGrips[space] ? "1 " : "0 ";
        msg += PoseToString(rt::g_controllerPoses[space]) + " ";
    }

    // XrAPI v0.6 locate spaces
    msg += std::to_string(rt::g_locateSpaces.size()) + " ";
    for (auto it = rt::g_locateSpaces.begin(); it != rt::g_locateSpaces.end(); it++) {
        const auto& [spaceA, spaceB] = it->first;
        msg += std::to_string((uintptr_t)spaceA) + " ";
        msg += std::to_string((uintptr_t)spaceB) + " ";
    }

    // Legacy readers parse exactly the declared number of space pairs.
    // A matched host can also project preview frames using the native optics.
    if (rt::g_stereoPreview && (rt::g_display.flags & WxrDisplay::Eyes)) msg += "WXR8";
    udpReader->SendData(msg);
    if (rt::g_locationStream == rt::LocationStream::Idle && !rt::g_locateSpaces.empty() && rt::g_display.timed())
        rt::g_locationStream = rt::LocationStream::Requested;
}

static XrResult XRAPI_PTR xrBeginFrame_runtime(XrSession, const XrFrameBeginInfo*) { return XR_SUCCESS; }

#include "preview.h"

static bool createVulkanPreview(rt::Session& s, uint32_t width, uint32_t height) {
    // Apps using only Direct are not required to enable Win32 presentation.
    if (!vkGetInstanceProcAddr(s.vkInstance, "vkCreateWin32SurfaceKHR") ||
        !vkGetDeviceProcAddr(s.vkDevice, "vkCreateSwapchainKHR")) return false;
    VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    info.hinstance = GetModuleHandle(nullptr);
    info.hwnd = s.hwnd;
    VkSurfaceKHR surface;
    if (vkCreateWin32SurfaceKHR(s.vkInstance, &info, nullptr, &surface) != VK_SUCCESS) return false;
    s.vkPreviewSurface = surface;

    VkPhysicalDevice gpu = s.vkPhysicalDevice;
    VkBool32 supported = VK_FALSE;
    VkSurfaceCapabilitiesKHR caps;
    uint32_t count = 0;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(gpu, s.vkQueueFamilyIndex, surface, &supported) != VK_SUCCESS || !supported ||
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &count, nullptr) != VK_SUCCESS || !count) return false;
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &count, formats.data()) != VK_SUCCESS) return false;
    VkSwapchainCreateInfoKHR create{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    for (auto format : formats) {
        if (format.format == VK_FORMAT_UNDEFINED) format.format = VK_FORMAT_B8G8R8A8_UNORM;
        if (format.format != VK_FORMAT_B8G8R8A8_UNORM && format.format != VK_FORMAT_R8G8B8A8_UNORM &&
            format.format != VK_FORMAT_B8G8R8A8_SRGB && format.format != VK_FORMAT_R8G8B8A8_SRGB) continue;
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(gpu, format.format, &props);
        if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
        create.imageFormat = format.format;
        create.imageColorSpace = format.colorSpace;
        if (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM) break;
    }
    if (!create.imageFormat) return false;
    create.surface = surface;
    create.minImageCount = std::max(2u, caps.minImageCount);
    if (caps.maxImageCount) create.minImageCount = std::min(create.minImageCount, caps.maxImageCount);
    create.imageExtent = caps.currentExtent;
    if (caps.currentExtent.width == UINT32_MAX) {
        create.imageExtent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        create.imageExtent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (create.imageExtent.width < 2 || !create.imageExtent.height) return false;
    create.imageArrayLayers = 1;
    create.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    create.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    create.preTransform = caps.currentTransform;
    create.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    create.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    create.clipped = VK_TRUE;
    VkSwapchainKHR swapchain;
    if (vkCreateSwapchainKHR(s.vkDevice, &create, nullptr, &swapchain) != VK_SUCCESS) return false;
    s.vkPreviewSwapchain = swapchain;
    s.vkPreviewExtent = create.imageExtent;
    s.vkPreviewFormat = create.imageFormat;
    return true;
}

static void ensurePreviewSized(rt::Session& s, UINT width, UINT height, int format) {
    if (s.usesVulkan) {
        if (s.vkPreviewSwapchain && s.previewWidth == width && s.previewHeight == height && s.previewFormat == format) return;
    } else if (!s.usesD3D12) {
        if (s.previewTarget && s.previewWidth == width && s.previewHeight == height && s.previewFormat == format) return;
    } else {
        if (!s.previewBackbuffers.empty() && s.previewWidth == width && s.previewHeight == height && s.previewFormat == format) return;
    }

    s.previewReadback.Reset();
    s.previewTarget.Reset();
    s.previewSwapchain.Reset();
    rt::ResetD3D12PreviewResources(s);
    s.previewWidth = width;
    s.previewHeight = height;
    s.previewFormat = format;

    // Register window class if not done (use global flag)
    if (!rt::g_windowClassRegistered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = rt::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"OpenXR Simulator";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RegisterClassW(&wc);
        rt::g_windowClassRegistered = true;
    }

    if (!s.hwnd) {
        // Check if we have a persistent window from a previous session
        {
            std::lock_guard<std::mutex> lock(rt::g_windowMutex);
            if (rt::g_persistentWindow && IsWindow(rt::g_persistentWindow)) {
                s.hwnd = rt::g_persistentWindow;
                // DON'T clear g_persistentWindow - keep it for reference

                // CRITICAL: Update WndProc to point to this DLL's function
                // After DLL reload, the old WndProc pointer is invalid!
                SetWindowLongPtrW(s.hwnd, GWLP_WNDPROC, (LONG_PTR)rt::WndProc);
                Log("[SimXR] Updated window WndProc to new DLL address");

                if (!disableWindow) {
                    // Keep it fullscreen and let the swapchain scale: side-by-side eye buffers can be wider than the screen
                    SetWindowPos(s.hwnd, nullptr, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);

                    // Make sure it's visible
                    ShowWindow(s.hwnd, SW_SHOWNA);
                    UpdateWindow(s.hwnd);
                }
            }
        }

        // Create new window if we don't have one
        if (!s.hwnd) {
            RECT rc = { 0, 0, (LONG)width, (LONG)height };
            AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
            s.hwnd = CreateWindowExW(WS_EX_NOACTIVATE, L"OpenXR Simulator", L"OpenXR Simulator (Mouse Look + WASD)", WS_OVERLAPPEDWINDOW,
                                     100, 100, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!s.hwnd) {
                Log("[SimXR] Failed to create preview window!");
                return;
            }

            if (!disableWindow) {
                ShowWindow(s.hwnd, SW_SHOWNA);
                UpdateWindow(s.hwnd);
                SetWindowPos(s.hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

                if (verboseLogging) Logf("[SimXR] Created new preview window: hwnd=%p size=%ux%u", s.hwnd, width, height);

                //----------------
                //OXRWXR CHANGE:
                //----------------
                //  Make the window fullscreen borderless
                RECT rc2;
                GetWindowRect(s.hwnd, &rc2);

                bool fullScreenDisplay = true;
                if (fullScreenDisplay) {
                    rc2.left = 0;
                    rc2.top = 0;
                    rc2.right = GetSystemMetrics(SM_CXSCREEN);
                    rc2.bottom = GetSystemMetrics(SM_CYSCREEN);
                }

                // Modify window style
                LONG_PTR style = GetWindowLongPtr(s.hwnd, GWL_STYLE);
                style &= ~(WS_THICKFRAME | WS_BORDER | WS_CAPTION);
                SetWindowLongPtr(s.hwnd, GWL_STYLE, style);

                // Update window position and size
                SetWindowPos(s.hwnd, HWND_TOP,
                    rc2.left, rc2.top,
                    rc2.right - rc2.left, rc2.bottom - rc2.top,
                    SWP_FRAMECHANGED | SWP_NOACTIVATE);

                ShowCursor(FALSE);
            }

            // Also save to persistent storage right away
            {
                std::lock_guard<std::mutex> lock(rt::g_windowMutex);
                rt::g_persistentWindow = s.hwnd;
                if (verboseLogging) Log("[SimXR] Saved new window to persistent storage");
            }
        }
    } else if (!disableWindow) {
        // Keep it fullscreen and let the swapchain scale: side-by-side eye buffers can be wider than the screen
        SetWindowPos(s.hwnd, nullptr, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        Logf("[SimXR] Resized preview window: hwnd=%p size=%ux%u", s.hwnd, width, height);
    }

    // The fullscreen resize invalidates the new client area. Let Wine erase
    // the background now, before it can paint over the first presented image.
    if (!disableWindow) UpdateWindow(s.hwnd);
    if (s.usesVulkan) {
        releaseVulkanPreview(s);
        if (!createVulkanPreview(s, width, height)) releaseVulkanPreview(s);
        return;
    }

    // Some virtual displays have no refresh mode. Some DXGI builds also
    // cannot create swapchains on a VKD3D queue. Render the same stereo
    // scene offscreen in either case and paint its pixels with GDI.
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = static_cast<DXGI_FORMAT>(format);
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    s.bitmapPreview = needsBitmapPreview(s.hwnd);
    if (!s.bitmapPreview) {
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> swapchain;
        IUnknown* device = s.usesD3D12 ? static_cast<IUnknown*>(s.d3d12Queue.Get()) : s.d3d11Device.Get();
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
            FAILED(factory->CreateSwapChainForHwnd(device, s.hwnd, &desc, nullptr, nullptr, &swapchain)) ||
            (s.usesD3D12 && FAILED(swapchain.As(&s.previewSwapchain12)))) {
            s.bitmapPreview = true;
        } else if (!s.usesD3D12) {
            s.previewSwapchain = std::move(swapchain);
        }
    }
    if (s.bitmapPreview) Log("[Preview] Using bitmap presentation");
    if (s.usesD3D12) {
        if (!setupPreview12(s, s.bitmapPreview ? 1 : desc.BufferCount)) {
            Log("[Preview] Cannot create D3D12 preview resources");
            rt::ResetD3D12PreviewResources(s);
        }
    } else if (s.previewSwapchain) {
        if (FAILED(s.previewSwapchain->GetBuffer(0, IID_PPV_ARGS(&s.previewTarget))))
            s.previewSwapchain.Reset();
    } else {
        D3D11_TEXTURE2D_DESC target{};
        target.Width = width;
        target.Height = height;
        target.Format = s.usesOpenGL ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_TYPELESS;
        target.MipLevels = target.ArraySize = target.SampleDesc.Count = 1;
        target.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(s.d3d11Device->CreateTexture2D(&target, nullptr, &s.previewTarget)))
            Log("[Preview] Cannot create D3D11 preview target");
    }
}

static void blitViewToHalf(rt::Session& s, rt::Swapchain& chain, uint32_t srcIndex, uint32_t arraySlice,
                           const XrRect2Di& rect, ID3D11RenderTargetView* rtv,
                           const D3D11_VIEWPORT& vp, UINT blend) {
    if (!rtv) {
        Log("[SimXR] blitViewToHalf: rtv is null!");
        return;
    }

    if (!rt::InitBlitResources(s)) {
        Log("[SimXR] Cannot blit, blit resources failed to initialize.");
        return;
    }

    // Check if we have a valid image
    if (srcIndex >= chain.images.size()) {
        Logf("[SimXR] blitViewToHalf: srcIndex %u >= images.size() %zu", srcIndex, chain.images.size());
        return;
    }
    if (!chain.images[srcIndex]) {
        Logf("[SimXR] blitViewToHalf: images[%u] is null", srcIndex);
        return;
    }

    // Prepare source texture
    ComPtr<ID3D11Texture2D> sourceTexture = chain.images[srcIndex];
    D3D11_TEXTURE2D_DESC srcDesc;
    sourceTexture->GetDesc(&srcDesc);

    // Skip depth formats - they can't be rendered to the preview window
    bool isDepthFormat = (srcDesc.Format == DXGI_FORMAT_D32_FLOAT ||
                          srcDesc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                          srcDesc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                          srcDesc.Format == DXGI_FORMAT_D16_UNORM ||
                          srcDesc.Format == DXGI_FORMAT_R32_TYPELESS ||
                          srcDesc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                          srcDesc.Format == DXGI_FORMAT_R24G8_TYPELESS ||
                          srcDesc.Format == DXGI_FORMAT_R16_TYPELESS);
    if (isDepthFormat) {
        // Depth swapchains are for depth testing, not preview rendering
        static int depthSkipCount = 0;
        if (++depthSkipCount % 60 == 1 && verboseLogging) {
            Logf("[SimXR] blitViewToHalf: Skipping depth format %d", srcDesc.Format);
        }
        return;
    }

    // The blit shader samples a single Texture2D. Extract the requested
    // array slice or resolve MSAA without modifying the game's texture.
    const auto typedFormat = direct::typedColor(chain.format);
    if (arraySlice >= srcDesc.ArraySize) return;
    if (srcDesc.ArraySize > 1 || srcDesc.SampleDesc.Count > 1) {
        if (!chain.previewSlice) {
            auto desc = srcDesc;
            desc.Format = typedFormat;
            desc.ArraySize = desc.MipLevels = 1;
            desc.SampleDesc = {1, 0};
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            if (FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &chain.previewSlice))) return;
        }
        const UINT src = D3D11CalcSubresource(0, arraySlice, srcDesc.MipLevels);
        if (srcDesc.SampleDesc.Count > 1)
            s.d3d11Context->ResolveSubresource(chain.previewSlice.Get(), 0, sourceTexture.Get(), src, typedFormat);
        else
            s.d3d11Context->CopySubresourceRegion(chain.previewSlice.Get(), 0, 0, 0, 0, sourceTexture.Get(), src, nullptr);
        sourceTexture = chain.previewSlice;
    }

    // Create Shader Resource View
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = typedFormat; // Use the proper typed format
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    ComPtr<ID3D11ShaderResourceView> srv;
    HRESULT hr = s.d3d11Device->CreateShaderResourceView(sourceTexture.Get(), &srvDesc, srv.GetAddressOf());
    if (FAILED(hr)) {
        Logf("[SimXR] Failed to create SRV: 0x%08lX", hr);
        return;
    }

    s.d3d11Context->RSSetViewports(1, &vp);

    // Set shaders and resources
    s.d3d11Context->VSSetShader(s.blitVS.Get(), nullptr, 0);
    s.d3d11Context->PSSetShader(s.blitPS.Get(), nullptr, 0);

    // Update blit constants
    auto blitConstants = previewUV(rect, srcDesc.Width, srcDesc.Height);
    s.d3d11Context->UpdateSubresource(s.blitConstantBuffer.Get(), 0, nullptr, &blitConstants, 0, 0);
    ID3D11Buffer* constantBuffers[] = { s.blitConstantBuffer.Get() };
    s.d3d11Context->PSSetConstantBuffers(0, 1, constantBuffers);

    ID3D11ShaderResourceView* srvs[] = { srv.Get() };
    s.d3d11Context->PSSetShaderResources(0, 1, srvs);
    ID3D11SamplerState* samplers[] = { s.samplerState.Get() };
    s.d3d11Context->PSSetSamplers(0, 1, samplers);

    // Set pipeline state
    rt::BindBlitGeometry(s);
    s.d3d11Context->OMSetBlendState(s.quadBlend[blend].Get(), nullptr, 0xFFFFFFFF);
    s.d3d11Context->OMSetDepthStencilState(nullptr, 0);
    s.d3d11Context->RSSetState(s.noCullRS.Get());  // Use no-cull rasterizer state to prevent triangle culling

    // Bind render target
    ID3D11RenderTargetView* rtvs[1] = { rtv };
    s.d3d11Context->OMSetRenderTargets(1, rtvs, nullptr);

    // Draw fullscreen quad
    s.d3d11Context->Draw(4, 0);

    // Unbind SRV to avoid conflicts with future RTV usage
    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
    s.d3d11Context->PSSetShaderResources(0, 1, nullSRV);

    static int debugCount = 0;
    if (verboseLogging && ++debugCount % 120 == 1) {
        Logf("[SimXR] blitViewToHalf: srcIdx=%u slice=%u typedFmt=%d srcFmt=%d",
             srcIndex, arraySlice, typedFormat, srcDesc.Format);
        Logf("[SimXR]   viewport: x=%.0f y=%.0f w=%.0f h=%.0f", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
        Logf("[SimXR]   viewrect: x1=%.2f y1=%.2f x2=%.2f y2=%.2f", blitConstants.uvMinX, blitConstants.uvMinY, blitConstants.uvMaxX, blitConstants.uvMaxY);
    }
}

#include "preview_d3d.h"

// Flag to track if Present should be called (deferred until all layers rendered)
static bool g_presentPending = false;

static bool initVulkanSyncBuffer(rt::Session& s) {
    if (s.vkSyncBuffer) return true;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = 10 * 10 * 4;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer;
    if (vkCreateBuffer(s.vkDevice, &info, nullptr, &buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s.vkDevice, buffer, &req);
    auto type = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) type = findMemoryType(s.vkPhysicalDevice, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    VkDeviceMemory memory;
    if (type != UINT32_MAX && vkAllocateMemory(s.vkDevice, &alloc, nullptr, &memory) == VK_SUCCESS) {
        if (vkBindBufferMemory(s.vkDevice, buffer, memory, 0) == VK_SUCCESS) {
            s.vkSyncBuffer = buffer;
            s.vkSyncBufferMemory = memory;
            return true;
        }
        vkFreeMemory(s.vkDevice, memory, nullptr);
    }
    vkDestroyBuffer(s.vkDevice, buffer, nullptr);
    return false;
}

struct VulkanPreviewEye {
    const rt::Swapchain* chain;
    uint32_t slice;
    VkOffset3D start, end;
};

static bool getVulkanPreviewEye(const XrSwapchainSubImage& sub, VulkanPreviewEye& eye) {
    auto it = rt::g_swapchains.find(sub.swapchain);
    if (it == rt::g_swapchains.end()) return false;
    const auto& chain = it->second;
    if (chain.lastReleased >= chain.imagesVK.size() || sub.imageArrayIndex >= chain.arraySize ||
        !(chain.vkFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return false;

    auto rect = sub.imageRect;
    if (!rect.extent.width || !rect.extent.height)
        rect = {{0, 0}, {int32_t(chain.width), int32_t(chain.height)}};
    const int64_t x = rect.offset.x + std::abs(int64_t(rect.extent.width));
    const int64_t y = rect.offset.y + std::abs(int64_t(rect.extent.height));
    if (rect.offset.x < 0 || rect.offset.y < 0 || x > chain.width || y > chain.height) return false;
    eye = {&chain, sub.imageArrayIndex, {rect.offset.x, rect.offset.y, 0}, {int32_t(x), int32_t(y), 1}};
    if (rect.extent.width < 0) std::swap(eye.start.x, eye.end.x);
    if (rect.extent.height < 0) std::swap(eye.start.y, eye.end.y);
    return true;
}

static void recordVulkanPreview(rt::Session& s, VkCommandBuffer cmd, VkImage image,
                                const VulkanPreviewEye* eyes, uint32_t count) {
    VkImageMemoryBarrier target{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    target.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    target.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    target.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    target.srcQueueFamilyIndex = target.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    target.image = image;
    target.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // Order the shared stamp buffer's next fill after the previous frame's copy.
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &target);

    const auto size = s.vkPreviewExtent;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& eye = eyes[i];
        direct::readVulkanLayer(cmd, *eye.chain, eye.slice, false,
            [&](VkImage src, VkImageSubresourceLayers sub, VkExtent3D) {
                VkImageBlit blit{};
                blit.srcSubresource = sub;
                blit.srcOffsets[0] = eye.start;
                blit.srcOffsets[1] = eye.end;
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.dstOffsets[0] = {int32_t(i ? size.width / 2 : 0), 0, 0};
                blit.dstOffsets[1] = {int32_t(i + 1 == count ? size.width : size.width / 2), int32_t(size.height), 1};
                VkFilter filter = (eye.chain->vkFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
                                ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, filter);
            });
    }

    // The headset reads the frame ID from red. Stamp the preview itself,
    // never the game's image, which can be cached or sent over Direct again.
    const bool bgra = s.vkPreviewFormat == VK_FORMAT_B8G8R8A8_UNORM || s.vkPreviewFormat == VK_FORMAT_B8G8R8A8_SRGB;
    const uint32_t red = (uint32_t(OpenXRFrameID) & 0xffu) << (bgra ? 16 : 0);
    vkCmdFillBuffer(cmd, s.vkSyncBuffer, 0, VK_WHOLE_SIZE, 0xff000000u | red);
    VkMemoryBarrier stamp{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 1, &stamp, 0, nullptr, 0, nullptr);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {std::min(10u, size.width / count), std::min(10u, size.height), 1};
    vkCmdCopyBufferToImage(cmd, s.vkSyncBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

    target.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    target.dstAccessMask = 0;
    target.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    target.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &target);
}

static void presentVulkanSwapchain(rt::Session& s, const XrCompositionLayerProjection& proj) {
    if (!s.vkDevice || !s.vkQueue || !s.vkCmdPool || !proj.views || !proj.viewCount) return;
    VulkanPreviewEye eyes[2];
    const uint32_t count = monoRendering || proj.viewCount == 1 ? 1 : 2;
    for (uint32_t i = 0; i < count; ++i) {
        if (!getVulkanPreviewEye(proj.views[i].subImage, eyes[i])) return;
    }
    const uint32_t width = std::abs(eyes[0].end.x - eyes[0].start.x);
    const uint32_t height = std::abs(eyes[0].end.y - eyes[0].start.y);
    ensurePreviewSized(s, width * count, height, VK_FORMAT_B8G8R8A8_UNORM);
    if (!s.vkPreviewSwapchain || !initVulkanSyncBuffer(s)) return;

    if (s.vkAcquireFence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (VK_SUCCESS != vkCreateFence(s.vkDevice, &fenceInfo, nullptr, &s.vkAcquireFence)) {
            Logf("[SimXR] Failed to call vkCreateFence");
            s.vkAcquireFence = VK_NULL_HANDLE;
            return;
        }
    }

    // Get preview swapchain images. Enumerated once per swapchain rather than per frame, and the
    // per-image command buffer, semaphore and fence are created alongside them.
    VkResult result;
    if (s.vkPreviewImages.empty()) {
        uint32_t imageCount = 0;
        result = vkGetSwapchainImagesKHR(s.vkDevice, s.vkPreviewSwapchain, &imageCount, nullptr);
        if (result != VK_SUCCESS || imageCount == 0) {
            Logf("[SimXR] vkGetSwapchainImagesKHR failed: %d", (int)result);
            return;
        }

        std::vector<VkImage> previewImages(imageCount);
        result = vkGetSwapchainImagesKHR(s.vkDevice, s.vkPreviewSwapchain, &imageCount, previewImages.data());
        if (result != VK_SUCCESS) {
            Logf("[SimXR] vkGetSwapchainImagesKHR failed: %d", (int)result);
            return;
        }

        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.commandPool = s.vkCmdPool;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = imageCount;

        std::vector<VkCommandBuffer> cmds(imageCount, VK_NULL_HANDLE);
        result = vkAllocateCommandBuffers(s.vkDevice, &cmdAlloc, cmds.data());
        if (result != VK_SUCCESS) {
            Logf("[SimXR] vkAllocateCommandBuffers failed: %d", (int)result);
            return;
        }

        previewImages.resize(imageCount);
        std::vector<VkSemaphore> semaphores(imageCount, VK_NULL_HANDLE);
        std::vector<VkFence> fences(imageCount, VK_NULL_HANDLE);
        for (uint32_t i = 0; i < imageCount; ++i) {
            VkSemaphoreCreateInfo semInfo{};
            semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            VkFenceCreateInfo fenceInfo{};
            fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            VkSemaphore semaphore;
            VkFence fence;
            result = vkCreateSemaphore(s.vkDevice, &semInfo, nullptr, &semaphore);
            if (result == VK_SUCCESS) {
                semaphores[i] = semaphore;
                result = vkCreateFence(s.vkDevice, &fenceInfo, nullptr, &fence);
                if (result == VK_SUCCESS) fences[i] = fence;
            }
            if (result != VK_SUCCESS) {
                Logf("[SimXR] Failed to create preview blit sync objects");
                for (uint32_t j = 0; j <= i; ++j) {
                    if (semaphores[j] != VK_NULL_HANDLE) vkDestroySemaphore(s.vkDevice, semaphores[j], nullptr);
                    if (fences[j] != VK_NULL_HANDLE) vkDestroyFence(s.vkDevice, fences[j], nullptr);
                }
                vkFreeCommandBuffers(s.vkDevice, s.vkCmdPool, imageCount, cmds.data());
                return;
            }
        }

        s.vkPreviewImages = std::move(previewImages);
        s.vkBlitCmds = std::move(cmds);
        s.vkBlitDone = std::move(semaphores);
        s.vkBlitFences = std::move(fences);
        s.vkBlitSubmitted.assign(imageCount, false);
    }
    const std::vector<VkImage>& previewImages = s.vkPreviewImages;

    // Acquire preview swapchain image
    result = vkResetFences(s.vkDevice, 1, &s.vkAcquireFence);
    if (result != VK_SUCCESS) {
        Logf("[SimXR] vkResetFences failed: %d", (int)result);
        return;
    }

    uint32_t imageIndex = 0;
    result = vkAcquireNextImageKHR(s.vkDevice, s.vkPreviewSwapchain, 100000000ull,
                                   VK_NULL_HANDLE, s.vkAcquireFence, &imageIndex);
    if (result == VK_TIMEOUT || result == VK_NOT_READY) return;
    // A failed submit leaves an acquired image. Retire this swapchain
    // before the next frame instead of eventually exhausting its images.
    auto failed = [&](const char* operation, VkResult status) {
        Logf("[SimXR] Vulkan preview %s failed: %d", operation, int(status));
        releaseVulkanPreview(s);
    };
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return failed("acquire", result);
    result = vkWaitForFences(s.vkDevice, 1, &s.vkAcquireFence, VK_TRUE, UINT64_MAX);
    if (result != VK_SUCCESS || imageIndex >= previewImages.size()) return failed("acquire fence", result);
    VkImage previewImage = previewImages[imageIndex];
    VkCommandBuffer cmd = s.vkBlitCmds[imageIndex];
    if (s.vkBlitSubmitted[imageIndex]) {
        result = vkWaitForFences(s.vkDevice, 1, &s.vkBlitFences[imageIndex], VK_TRUE, UINT64_MAX);
        if (result != VK_SUCCESS) return failed("blit fence", result);
    }
    result = vkResetFences(s.vkDevice, 1, &s.vkBlitFences[imageIndex]);
    if (result != VK_SUCCESS) return failed("reset fence", result);
    s.vkBlitSubmitted[imageIndex] = false;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    result = vkBeginCommandBuffer(cmd, &begin);
    if (result != VK_SUCCESS) return failed("begin", result);
    recordVulkanPreview(s, cmd, previewImage, eyes, count);
    result = vkEndCommandBuffer(cmd);
    if (result != VK_SUCCESS) return failed("end", result);

    // Submit blit, signalling the semaphore the present waits on and the fence that says this
    // image's command buffer can be recorded into again.
    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &s.vkBlitDone[imageIndex];

    result = vkQueueSubmit(s.vkQueue, 1, &submitInfo, s.vkBlitFences[imageIndex]);
    if (result != VK_SUCCESS) return failed("submit", result);
    s.vkBlitSubmitted[imageIndex] = true;

    // No vkQueueWaitIdle here: the blit is ordered before the present by the semaphore, so the CPU
    // does not have to stall on the whole queue (which also drains the game's own work) each frame.

    // Present the same image that we just blitted.
    VkPresentInfoKHR presentInfo{};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &s.vkBlitDone[imageIndex];
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &s.vkPreviewSwapchain;
    presentInfo.pImageIndices = &imageIndex;
    presentInfo.pResults = nullptr;

    result = vkQueuePresentKHR(s.vkQueue, &presentInfo);
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) failed("present", result);
}
// ---- End Vulkan preview ----

static void presentProjection(rt::Session& s, const XrCompositionLayerProjection& proj, bool skipPresent = false) {
    ShowCursor(FALSE);

    if (verboseLogging) Log("[SimXR] ============================================");
    if (verboseLogging) Logf("[SimXR] presentProjection called: viewCount=%u, skipPresent=%d", proj.viewCount, (int)skipPresent);
    if (verboseLogging) Log("[SimXR] RENDERING FRAME TO PREVIEW WINDOW");
    if (verboseLogging) Log("[SimXR] ============================================");
    if (!proj.views || !proj.viewCount) {
        Log("[SimXR] presentProjection: No views, returning");
        return;
    }
    const auto& vL = proj.views[0];
    auto itL = rt::g_swapchains.find(vL.subImage.swapchain);
    if (itL == rt::g_swapchains.end()) {
        Log("[SimXR] presentProjection: Left swapchain not found");
        return;
    }
    auto& chL = itL->second;
    uint32_t width = chL.width, height = chL.height;
    rt::Swapchain* chRPtr = &chL;
    const auto& vR = proj.views[proj.viewCount > 1 ? 1 : 0];
    auto itR = rt::g_swapchains.find(vR.subImage.swapchain);
    if (itR != rt::g_swapchains.end()) {
        chRPtr = &itR->second;
        if (itR->second.width > width) width = itR->second.width;
        if (itR->second.height > height) height = itR->second.height;
    }
    // Single-pass stereo submits one double-wide image per view, so the eye is the view's
    // imageRect: sizing the preview from the whole image gives twice the screen width
    uint32_t eyeWidth = width, eyeHeight = height;
    if (vL.subImage.imageRect.extent.width > 0 && (uint32_t)vL.subImage.imageRect.extent.width < eyeWidth)
        eyeWidth = vL.subImage.imageRect.extent.width;
    if (vL.subImage.imageRect.extent.height > 0 && (uint32_t)vL.subImage.imageRect.extent.height < eyeHeight)
        eyeHeight = vL.subImage.imageRect.extent.height;
    {
        std::lock_guard<std::mutex> lock(s.previewMutex);

        // Vulkan preview path
        if (s.usesVulkan) {
            static int vkFrameCount = 0;
            vkFrameCount++;

            if (!skipPresent) {
                MSG msg; while (PeekMessageW(&msg, s.hwnd, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
                presentVulkanSwapchain(s, proj);
            } else {
                rt::g_last_proj = proj;
                g_presentPending = true;
            }
            return;
        }

        // OpenGL preview path - read pixels from GL textures and display via D3D11
        if (s.usesOpenGL) {
            static int glFrameCount = 0;
            glFrameCount++;

            if (glFrameCount % 60 == 1) {
                Logf("[SimXR] GL PREVIEW: frame=%d, width=%u, height=%u", glFrameCount, width, height);
            }

            // Make the app's GL context current
            HGLRC savedRC = wglGetCurrentContext();
            HDC savedDC = wglGetCurrentDC();

            if (glFrameCount % 60 == 1) {
                Logf("[SimXR] GL PREVIEW: savedRC=%p, savedDC=%p, s.glRC=%p, s.glDC=%p",
                     savedRC, savedDC, s.glRC, s.glDC);
            }

            if (s.glRC && s.glDC) {
                BOOL result = wglMakeCurrent(s.glDC, s.glRC);
                if (glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: wglMakeCurrent result=%d", result);
                }
            } else {
                if (glFrameCount % 60 == 1) {
                    Log("[SimXR] GL PREVIEW: WARNING - s.glRC or s.glDC is null!");
                }
            }

            // Only the rows the eye rects cover are read back: each readback stalls on the GPU and copies through
            // the CPU, and a game may keep other things in the image (swingmania has a 1080-row desktop mirror under
            // its eyes). Rows are GL rows (bottom-up); rect.offset.y counts from the top, see blitTexture.
            if (!g_glGetTextureSubImageLoaded) {
                g_glGetTextureSubImage = (PFNGLGETTEXTURESUBIMAGEPROC)wglGetProcAddress("glGetTextureSubImage");
                g_glGetTextureSubImageLoaded = true;
                Logf("[SimXR] GL PREVIEW: glGetTextureSubImage %s", g_glGetTextureSubImage ? "available" : "missing, reading whole images");
            }
            int bandLo = 0, bandHi = (int)height;
            if (g_glGetTextureSubImage && vL.subImage.imageRect.extent.height != 0 && vR.subImage.imageRect.extent.height != 0) {
                int lo = INT_MAX, hi = INT_MIN;
                for (const XrRect2Di* r : { &vL.subImage.imageRect, &vR.subImage.imageRect }) {
                    int top = (int)height - r->offset.y, bottom = top - r->extent.height;
                    lo = std::min(lo, std::min(top, bottom));
                    hi = std::max(hi, std::max(top, bottom));
                }
                lo = std::max(lo, 0);
                hi = std::min(hi, (int)height);
                if (lo < hi) { bandLo = lo; bandHi = hi; }
            }
            uint32_t bandHeight = (uint32_t)(bandHi - bandLo);
            auto readRows = [&](GLuint tex, std::vector<uint8_t>& pixels) {
                pixels.resize((size_t)width * bandHeight * 4);
                if (bandHeight < height) {
                    g_glGetTextureSubImage(tex, 0, 0, bandLo, 0, (GLsizei)width, (GLsizei)bandHeight, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                           (GLsizei)pixels.size(), pixels.data());
                } else {
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                }
            };
            LARGE_INTEGER qpcFreq, qpcStart, qpcRead, qpcUpload;
            QueryPerformanceFrequency(&qpcFreq);
            QueryPerformanceCounter(&qpcStart);

            // Read pixel data from GL textures into CPU buffers
            std::vector<uint8_t> leftPixels((size_t)width * bandHeight * 4);
            std::vector<uint8_t> rightPixels;

            // Get left eye texture
            GLuint leftTex = 0;
            if (chL.imagesGL.size() > 0) {
                uint32_t idx = chL.lastReleased;
                if (idx == UINT32_MAX || idx >= chL.imageCount) idx = chL.lastAcquired;
                if (idx != UINT32_MAX && idx < chL.imagesGL.size()) {
                    leftTex = chL.imagesGL[idx];
                }
            }

            // Get right eye texture
            GLuint rightTex = 0;
            if (chRPtr && chRPtr->imagesGL.size() > 0) {
                uint32_t idx = chRPtr->lastReleased;
                if (idx == UINT32_MAX || idx >= chRPtr->imageCount) idx = chRPtr->lastAcquired;
                if (idx != UINT32_MAX && idx < chRPtr->imagesGL.size()) {
                    rightTex = chRPtr->imagesGL[idx];
                }
            }

            bool sharedTex = rightTex != 0 && rightTex == leftTex;

            // Read left eye pixels
            if (leftTex != 0) {
                readRows(leftTex, leftPixels);
            }

            // Read right eye pixels; when both views share one image (side by side) the left readback serves both,
            // since each readback is a full-image CPU copy
            if (rightTex != 0 && !sharedTex) {
                readRows(rightTex, rightPixels);
            }
            QueryPerformanceCounter(&qpcRead);

            // Restore original GL context
            if (savedRC) {
                wglMakeCurrent(savedDC, savedRC);
            }

            // Now create/use D3D11 preview if we don't have one yet
            if (!s.d3d11Device) {
                // Create D3D11 device for preview window
                D3D_FEATURE_LEVEL featureLevel;
                UINT flags = 0;
                #ifdef _DEBUG
                flags |= D3D11_CREATE_DEVICE_DEBUG;
                #endif
                HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                               nullptr, 0, D3D11_SDK_VERSION,
                                               &s.d3d11Device, &featureLevel, &s.d3d11Context);
                if (FAILED(hr)) {
                    Logf("[SimXR] Failed to create D3D11 device for GL preview: 0x%08lX", hr);
                    return;
                }
                Log("[SimXR] Created D3D11 device for OpenGL preview");

                rt::ResetBlitResources(s);
            }

            // Use the standard preview path now that we have a D3D11 device
            DXGI_FORMAT displayFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            int targetWidth = (int)eyeWidth * 2;
            int targetHeight = (int)eyeHeight;

            if (glFrameCount % 60 == 1 && verboseLogging) {
                Logf("[SimXR] GL PREVIEW: targetSize=%dx%d, calling ensurePreviewSized", targetWidth, targetHeight);
            }

            ensurePreviewSized(s, (UINT)targetWidth, (UINT)targetHeight, displayFormat);

            auto& bb = s.previewTarget;
            if (!bb) return;

            // Create staging textures to upload GL pixel data
            D3D11_TEXTURE2D_DESC texDesc = {};
            texDesc.Width = width;
            texDesc.Height = bandHeight;
            texDesc.MipLevels = 1;
            texDesc.ArraySize = 1;
            texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            texDesc.SampleDesc.Count = 1;
            texDesc.Usage = D3D11_USAGE_DEFAULT;
            texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            D3D11_SUBRESOURCE_DATA initData = {};
            initData.pSysMem = leftPixels.data();
            initData.SysMemPitch = width * 4;

            ComPtr<ID3D11Texture2D> leftTex2D;
            s.d3d11Device->CreateTexture2D(&texDesc, &initData, &leftTex2D);

            ComPtr<ID3D11Texture2D> rightTex2D;
            if (sharedTex) {
                rightTex2D = leftTex2D;
            } else {
                rightPixels.resize((size_t)width * bandHeight * 4);
                initData.pSysMem = rightPixels.data();
                s.d3d11Device->CreateTexture2D(&texDesc, &initData, &rightTex2D);
            }
            QueryPerformanceCounter(&qpcUpload);
            if (glFrameCount % 60 == 1) {
                Logf("[SimXR] GL PREVIEW: read rows %d-%d of %u (%s) %.1f ms, upload %.1f ms", bandLo, bandHi, height,
                     sharedTex ? "one image" : "two images",
                     (qpcRead.QuadPart - qpcStart.QuadPart) * 1000.0 / qpcFreq.QuadPart,
                     (qpcUpload.QuadPart - qpcRead.QuadPart) * 1000.0 / qpcFreq.QuadPart);
            }

            // Initialize blit resources if not already done
            if (!rt::InitBlitResources(s)) {
                Log("[SimXR] OpenGL preview: Failed to init blit resources");
                return;
            }

            // Create render target view for the backbuffer
            ComPtr<ID3D11RenderTargetView> rtv;
            if (FAILED(s.d3d11Device->CreateRenderTargetView(bb.Get(), nullptr, rtv.GetAddressOf()))) {
                Log("[SimXR] OpenGL preview: Failed to create RTV");
                return;
            }

            // Create SRVs for the uploaded textures
            ComPtr<ID3D11ShaderResourceView> leftSRV, rightSRV;
            if (leftTex2D) {
                HRESULT hr = s.d3d11Device->CreateShaderResourceView(leftTex2D.Get(), nullptr, leftSRV.GetAddressOf());
                if (FAILED(hr) && glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: CreateSRV for left failed: 0x%08lX", hr);
                }
            }
            if (rightTex2D) {
                HRESULT hr = s.d3d11Device->CreateShaderResourceView(rightTex2D.Get(), nullptr, rightSRV.GetAddressOf());
                if (FAILED(hr) && glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: CreateSRV for right failed: 0x%08lX", hr);
                }
            }

            if (glFrameCount % 60 == 1) {
                Logf("[SimXR] GL PREVIEW: leftTex2D=%p rightTex2D=%p leftSRV=%p rightSRV=%p",
                     leftTex2D.Get(), rightTex2D.Get(), leftSRV.Get(), rightSRV.Get());
            }

            // Clear the render target
            ID3D11RenderTargetView* rtvs[1] = { rtv.Get() };
            s.d3d11Context->OMSetRenderTargets(1, rtvs, nullptr);
            const float clearColor[4] = {0.1f, 0.1f, 0.2f, 1.0f};  // Dark blue
            s.d3d11Context->ClearRenderTargetView(rtv.Get(), clearColor);

            // Setup viewports for left and right eyes
            D3D11_VIEWPORT fullVp = {};
            fullVp.TopLeftX = 0.0f;
            fullVp.TopLeftY = 0.0f;
            fullVp.Width = (float)s.previewWidth;
            fullVp.Height = (float)s.previewHeight;
            fullVp.MinDepth = 0.0f;
            fullVp.MaxDepth = 1.0f;

            D3D11_VIEWPORT leftVp = fullVp;
            D3D11_VIEWPORT rightVp = fullVp;
            float half = monoRendering ? 1.0f : 2.0f;
            leftVp.Width = (float)s.previewWidth / half;
            rightVp.Width = (float)s.previewWidth / half;
            rightVp.TopLeftX = (float)s.previewWidth / half;

            // Helper lambda to blit a texture to a viewport
            auto blitTexture = [&](ID3D11ShaderResourceView* srv, const D3D11_VIEWPORT& vp, const XrRect2Di& rect) {
                if (!srv) {
                    if (glFrameCount % 60 == 1) Log("[SimXR] GL PREVIEW: blitTexture - SRV is null!");
                    return;
                }

                if (glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: blitTexture - vp=(%.0f,%.0f,%.0f,%.0f) srv=%p",
                         vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, srv);
                }

                // Ensure render target is bound
                ID3D11RenderTargetView* currentRTVs[1] = { rtv.Get() };
                s.d3d11Context->OMSetRenderTargets(1, currentRTVs, nullptr);

                s.d3d11Context->RSSetViewports(1, &vp);
                s.d3d11Context->VSSetShader(s.blitVS.Get(), nullptr, 0);
                s.d3d11Context->PSSetShader(s.blitPS.Get(), nullptr, 0);

                // Update blit constants
                rt::BlitConstants blitConstants = {};
                // The rect is a window onto the source texture, so it scales by that texture's size and not
                // by the viewport it is drawn into -- a game submitting one double-wide image per view has
                // an eye rect half the texture's width, which the viewport's own width would read as all of it.
                // The readback rows are bottom-up GL rows, but games measure rect.offset.y from the top of the image
                // as SteamVR does (swingmania puts its eyes in the top 960 rows and a desktop mirror below, at y=0).
                // A full-height rect maps the same either way. Only rows bandLo..bandHi were uploaded.
                blitConstants.uvMinX = static_cast<float>(rect.offset.x) / static_cast<float>(width);
                blitConstants.uvMinY = static_cast<float>((int)height - rect.offset.y - bandLo) / static_cast<float>(bandHeight);
                blitConstants.uvMaxX = static_cast<float>(rect.offset.x + rect.extent.width) / static_cast<float>(width);
                blitConstants.uvMaxY = static_cast<float>((int)height - rect.offset.y - rect.extent.height - bandLo) / static_cast<float>(bandHeight);
                while (std::min(blitConstants.uvMinY, blitConstants.uvMaxY) < 0) { blitConstants.uvMaxY += 1.0f; blitConstants.uvMinY += 1.0f; }
                while (std::max(blitConstants.uvMinY, blitConstants.uvMaxY) > 1) { blitConstants.uvMaxY -= 1.0f; blitConstants.uvMinY -= 1.0f; }

                s.d3d11Context->UpdateSubresource(s.blitConstantBuffer.Get(), 0, nullptr, &blitConstants, 0, 0);
                ID3D11Buffer* constantBuffers[] = { s.blitConstantBuffer.Get() };
                s.d3d11Context->PSSetConstantBuffers(0, 1, constantBuffers);

                ID3D11ShaderResourceView* srvs[] = { srv };
                s.d3d11Context->PSSetShaderResources(0, 1, srvs);
                ID3D11SamplerState* samplers[] = { s.samplerState.Get() };
                s.d3d11Context->PSSetSamplers(0, 1, samplers);

                rt::BindBlitGeometry(s);
                s.d3d11Context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
                s.d3d11Context->OMSetDepthStencilState(nullptr, 0);
                s.d3d11Context->RSSetState(s.noCullRS.Get());

                s.d3d11Context->Draw(4, 0);

                // Unbind SRV
                ID3D11ShaderResourceView* nullSRV[] = { nullptr };
                s.d3d11Context->PSSetShaderResources(0, 1, nullSRV);
            };

            // Render the eyes
            if (leftSRV) {
                blitTexture(leftSRV.Get(), leftVp, vL.subImage.imageRect);
            }
            if (rightSRV && !monoRendering) {
                blitTexture(rightSRV.Get(), rightVp, vR.subImage.imageRect);
            }

            // Present (may be deferred if overlays are pending)
            if (!skipPresent) {
                MSG msg;
                while (PeekMessageW(&msg, s.hwnd, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

                if (glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: About to Present - hwnd=%p, swapchain=%p", s.hwnd, s.previewSwapchain.Get());
                }

                HRESULT presentHr = presentPreview11(s);
                if (FAILED(presentHr) && glFrameCount % 60 == 1) {
                    Logf("[SimXR] GL PREVIEW: Present FAILED with hr=0x%08lX", presentHr);
                }
            } else {
                g_presentPending = true;
            }

            return;
        }


    }
}

// OpenGL preview uploads its overlays to the preview device.
static void renderGlQuad(rt::Session& s, const XrCompositionLayerQuad* quad) {
    if (!quad || !s.usesOpenGL || !s.previewTarget || disable2DLayer) return;

    auto it = rt::g_swapchains.find(quad->subImage.swapchain);
    if (it == rt::g_swapchains.end()) return;

    auto& chain = it->second;

    // Get texture dimensions from the quad subImage
    uint32_t texWidth = quad->subImage.imageRect.extent.width;
    uint32_t texHeight = quad->subImage.imageRect.extent.height;
    if (texWidth == 0) texWidth = chain.width;
    if (texHeight == 0) texHeight = chain.height;

    // Get texture index
    uint32_t texIdx = (chain.lastReleased != UINT32_MAX) ? chain.lastReleased :
                      (chain.lastAcquired != UINT32_MAX) ? chain.lastAcquired : 0;

    static int quadLogCount = 0;
    bool shouldLog = (++quadLogCount % 60 == 1);

    if (shouldLog && verboseLogging) {
        Logf("[SimXR] Quad swapchain: handle=%llu, lastReleased=%u, lastAcquired=%u, texIdx=%u, imageCount=%u",
             (unsigned long long)quad->subImage.swapchain, chain.lastReleased, chain.lastAcquired,
             texIdx, chain.imageCount);
    }

    ComPtr<ID3D11Texture2D> quadTex;

    // Check if using OpenGL
    if (chain.backend == rt::Swapchain::Backend::OpenGL && !chain.imagesGL.empty()) {
        if (texIdx >= chain.imagesGL.size()) return;
        GLuint glTex = chain.imagesGL[texIdx];
        if (glTex == 0) return;

        // Save and switch to app's GL context
        HGLRC savedRC = wglGetCurrentContext();
        HDC savedDC = wglGetCurrentDC();

        // DEBUG: Log current context BEFORE switch
        if (shouldLog && verboseLogging) {
            Logf("[SimXR] Quad GL context: current={RC=%p,DC=%p}, stored={RC=%p,DC=%p}",
                 savedRC, savedDC, s.glRC, s.glDC);
        }

        if (s.glRC && s.glDC) {
            BOOL switchResult = wglMakeCurrent(s.glDC, s.glRC);
            if (shouldLog && verboseLogging) {
                HGLRC afterRC = wglGetCurrentContext();
                Logf("[SimXR] Quad GL context switch: result=%d, afterRC=%p (expected %p)",
                     switchResult, afterRC, s.glRC);
            }
        }

        // Ensure all GL commands are finished before reading
        glFinish();

        // DEBUG: Verify texture exists and is valid
        if (shouldLog && verboseLogging) {
            GLboolean isValid = glIsTexture(glTex);
            Logf("[SimXR] Quad texture check: glTex=%u, glIsTexture=%d", glTex, isValid);
        }

        // Read pixels from GL texture using FBO (more reliable than glGetTexImage)
        std::vector<uint8_t> pixels(texWidth * texHeight * 4);

        // Try FBO method first if available
        bool usedFBO = false;
        if (EnsureGLFramebufferFuncs()) {
            // Create a temporary FBO to read the texture
            GLuint readFBO = 0;
            g_glGenFramebuffers(1, &readFBO);
            g_glBindFramebuffer(GL_FRAMEBUFFER, readFBO);
            g_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glTex, 0);

            GLenum fboStatus = g_glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (fboStatus == GL_FRAMEBUFFER_COMPLETE) {
                glReadPixels(0, 0, texWidth, texHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                usedFBO = true;
            } else {
                if (shouldLog) {
                    Logf("[SimXR] Quad FBO not complete: status=0x%X, falling back to glGetTexImage", fboStatus);
                }
            }

            // Cleanup FBO
            g_glBindFramebuffer(GL_FRAMEBUFFER, 0);
            g_glDeleteFramebuffers(1, &readFBO);
        }

        // Fallback to glGetTexImage
        if (!usedFBO) {
            glBindTexture(GL_TEXTURE_2D, glTex);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        }

        // Flip vertically (OpenGL has Y=0 at bottom)
        const uint32_t rowSize = texWidth * 4;
        std::vector<uint8_t> tempRow(rowSize);
        for (uint32_t y = 0; y < texHeight / 2; y++) {
            uint8_t* topRow = pixels.data() + y * rowSize;
            uint8_t* bottomRow = pixels.data() + (texHeight - 1 - y) * rowSize;
            memcpy(tempRow.data(), topRow, rowSize);
            memcpy(topRow, bottomRow, rowSize);
            memcpy(bottomRow, tempRow.data(), rowSize);
        }

        // Restore GL context
        if (savedRC) wglMakeCurrent(savedDC, savedRC);

        // Create D3D11 texture from pixel data
        D3D11_TEXTURE2D_DESC texDesc = {};
        texDesc.Width = texWidth;
        texDesc.Height = texHeight;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA initData = {};
        initData.pSysMem = pixels.data();
        initData.SysMemPitch = texWidth * 4;

        if (FAILED(s.d3d11Device->CreateTexture2D(&texDesc, &initData, quadTex.GetAddressOf()))) {
            if (shouldLog) Log("[SimXR] renderQuadLayer: Failed to create D3D11 texture from GL pixels");
            return;
        }

        if (shouldLog && verboseLogging) {
            Logf("[SimXR] Rendering quad layer (OpenGL): size=%.2fx%.2f, texSize=%ux%u, glTex=%u",
                 quad->size.width, quad->size.height, texWidth, texHeight, glTex);
        }
    } else return;

    // Get backbuffer
    auto& bb = s.previewTarget;

    // Create RTV
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(s.d3d11Device->CreateRenderTargetView(bb.Get(), nullptr, rtv.GetAddressOf()))) return;

    // Create SRV
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(s.d3d11Device->CreateShaderResourceView(quadTex.Get(), nullptr, srv.GetAddressOf()))) return;

    // Calculate viewport for quad
    float quadAspect = quad->size.width / quad->size.height;
    float fullEyeW = monoRendering ? (float)s.previewWidth : (float)s.previewWidth / 2.0f;
    float fullEyeH = (float)s.previewHeight;
    float eyeW = fullEyeW * 0.5f;
    float eyeH = eyeW / quadAspect;
    float topY = (fullEyeH - eyeH) * 0.5f;
    float leftX = (fullEyeW - eyeW) * 0.5f;
    D3D11_VIEWPORT leftVp = {leftX, topY, eyeW, eyeH, 0.0f, 1.0f};
    D3D11_VIEWPORT rightVp = {fullEyeW + leftX, topY, eyeW, eyeH, 0.0f, 1.0f};

    // Render the quad
    s.d3d11Context->RSSetViewports(1, &leftVp);
    s.d3d11Context->VSSetShader(s.blitVS.Get(), nullptr, 0);
    s.d3d11Context->PSSetShader(s.blitPS.Get(), nullptr, 0);

    // The blit shader samples through the UV constants, which otherwise still hold the last eye
    // blit's rect. The quad's image sits at the top left of quadTex (all of it on the GL path),
    // and a negative extent is a flip
    if (s.blitConstantBuffer) {
        D3D11_TEXTURE2D_DESC quadDesc;
        quadTex->GetDesc(&quadDesc);
        const auto& extent = quad->subImage.imageRect.extent;
        rt::BlitConstants blitConstants = {};
        blitConstants.uvMaxX = extent.width ? std::min(1.0f, (float)abs(extent.width) / (float)quadDesc.Width) : 1.0f;
        blitConstants.uvMaxY = extent.height ? std::min(1.0f, (float)abs(extent.height) / (float)quadDesc.Height) : 1.0f;
        if (extent.width < 0) std::swap(blitConstants.uvMinX, blitConstants.uvMaxX);
        if (extent.height < 0) std::swap(blitConstants.uvMinY, blitConstants.uvMaxY);
        s.d3d11Context->UpdateSubresource(s.blitConstantBuffer.Get(), 0, nullptr, &blitConstants, 0, 0);
        ID3D11Buffer* constantBuffers[] = { s.blitConstantBuffer.Get() };
        s.d3d11Context->PSSetConstantBuffers(0, 1, constantBuffers);
    }

    ID3D11ShaderResourceView* srvs[] = { srv.Get() };
    s.d3d11Context->PSSetShaderResources(0, 1, srvs);
    ID3D11SamplerState* samplers[] = { s.samplerState.Get() };
    s.d3d11Context->PSSetSamplers(0, 1, samplers);

    rt::BindBlitGeometry(s);

    // Use alpha blending for overlay. Writing the quad unblended punched its transparent parts, alpha
    // and all, into the eyes - a hidden pause menu left a black rectangle (FlatOut 4 VR)
    int blendMode = !(quad->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0
                  : (quad->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) ? 2 : 1;
    s.d3d11Context->OMSetBlendState(s.quadBlend[blendMode].Get(), nullptr, 0xFFFFFFFF);
    s.d3d11Context->OMSetDepthStencilState(nullptr, 0);
    s.d3d11Context->RSSetState(s.noCullRS.Get());

    ID3D11RenderTargetView* rtvs[1] = { rtv.Get() };
    s.d3d11Context->OMSetRenderTargets(1, rtvs, nullptr);

    s.d3d11Context->Draw(4, 0);

    if (!monoRendering) {
        s.d3d11Context->RSSetViewports(1, &rightVp);
        s.d3d11Context->Draw(4, 0);
    }

    // Cleanup
    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
    s.d3d11Context->PSSetShaderResources(0, 1, nullSRV);
}

static rt::HostSpace BridgeSpace(XrSpace space) {
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    return rt::hostSpace(space);
}

static bool BridgeQuad(direct::Frame& frame, XrSpace space, const XrSwapchainSubImage& subImage,
                       const XrPosef& pose, float width, float height, XrEyeVisibility eyes, XrCompositionLayerFlags flags) {
    auto& present = frame.packet;
    // A fifth panel cannot fit in this transport version. Keep the whole
    // stereo pair and all panels that did fit in the submitted order.
    if (present.quad_count >= WXR_BRIDGE_MAX_QUADS) {
        static bool warned = false;
        if (!warned) Logf("[Direct] Only the first %u game panels fit this frame", unsigned(WXR_BRIDGE_MAX_QUADS));
        warned = true;
        return true;
    }
    wxr_bridge_present_quad& out = present.quads[present.quad_count];
    if (!frame.slot(subImage, out.id)) return false;
    const auto host = BridgeSpace(space);
    const auto panel = host.toHost(pose);
    out.space = (uint64_t)(uintptr_t)host.handle;
    out.layer = subImage.imageArrayIndex;
    out.rect[0] = subImage.imageRect.offset.x;
    out.rect[1] = subImage.imageRect.offset.y;
    out.rect[2] = subImage.imageRect.extent.width;
    out.rect[3] = subImage.imageRect.extent.height;
    memcpy(out.orientation, &panel.orientation, sizeof(out.orientation));
    memcpy(out.position, &panel.position, sizeof(out.position));
    out.size[0] = width;
    out.size[1] = height;
    out.eye_visibility = (uint32_t)eyes;
    out.flags = (uint32_t)flags;
    present.quad_count++;
    return true;
}

static bool SubmitProjectionToBridge(const XrFrameEndInfo* info, int frameCount) {
    if (!direct::call || (!rt::g_session.d3d11Context && !rt::g_session.usesD3D12 && !rt::g_session.usesVulkan)) return false;
    direct::sender.wait();
    direct::Frame frame;
    auto& present = frame.packet;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* base = info->layers[i];
        if (!base) continue;
        if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(base);
            if (!BridgeQuad(frame, quad->space, quad->subImage, quad->pose, quad->size.width,
                                       quad->size.height, quad->eyeVisibility, quad->layerFlags)) return false;
            continue;
        }
        if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            // Sent flat, as the preview draws it
            const auto* cylinder = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
            float width = cylinder->radius * cylinder->centralAngle;
            float height = cylinder->aspectRatio > 0.0f ? width / cylinder->aspectRatio : 1.0f;
            if (!BridgeQuad(frame, cylinder->space, cylinder->subImage, cylinder->pose, width, height,
                                       cylinder->eyeVisibility, cylinder->layerFlags)) return false;
            continue;
        }
        if (base->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION || present.view_count) continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(base);
        if (!proj->views || proj->viewCount != WXR_BRIDGE_MAX_VIEWS) return false;
        const auto host = BridgeSpace(proj->space);
        present.space = (uint64_t)(uintptr_t)host.handle;
        for (uint32_t v = 0; v < proj->viewCount && v < WXR_BRIDGE_MAX_VIEWS; ++v) {
            const XrCompositionLayerProjectionView& view = proj->views[v];
            uint32_t id;
            if (!frame.slot(view.subImage, id)) return false;
            wxr_bridge_present_view& out = present.views[present.view_count++];
            out.id = id;
            out.layer = view.subImage.imageArrayIndex;
            out.rect[0] = view.subImage.imageRect.offset.x;
            out.rect[1] = view.subImage.imageRect.offset.y;
            out.rect[2] = view.subImage.imageRect.extent.width;
            out.rect[3] = view.subImage.imageRect.extent.height;
            // Same zero-sized rect the preview guards against (Maquette): the host sizes its eye
            // swapchains from this, so send the whole image rather than an empty rect. A negative
            // extent is a flip (OpenComposite's inverted texture bounds, Distance) and goes as is
            if (out.rect[2] == 0 || out.rect[3] == 0) {
                auto chainIt = rt::g_swapchains.find(view.subImage.swapchain);
                if (chainIt == rt::g_swapchains.end()) { present.view_count = 0; break; }
                out.rect[0] = out.rect[1] = 0;
                out.rect[2] = (int32_t)chainIt->second.width;
                out.rect[3] = (int32_t)chainIt->second.height;
            }
            const auto eye = host.toHost(view.pose);
            memcpy(out.orientation, &eye.orientation, sizeof(out.orientation));
            memcpy(out.position, &eye.position, sizeof(out.position));
            memcpy(out.fov, &view.fov, sizeof(out.fov));
        }
        if (present.view_count != WXR_BRIDGE_MAX_VIEWS || present.view_count != proj->viewCount) return false;
    }
    if (!present.view_count && !present.quad_count) return false;
    present.frame = (uint64_t)frameCount;
    present.display_time = info->displayTime;

    // Use the previous delivery result. The shared-texture worker can start
    // recording this frame's result as soon as submit returns.
    const bool preview = direct::delivery.preview;
    if (!frame.submit()) {
        direct::delivery.record(false);
        if (verboseLogging || frameCount <= 10 || frameCount % 300 == 0)
            Logf("[Direct] Dropped incomplete frame %d", frameCount);
    }
    return !preview;
}

static XrResult XRAPI_PTR xrEndFrame_runtime(XrSession, const XrFrameEndInfo* info) {
    static int frameCount = 0;
    frameCount++;

    // The preview window dies with the thread that created it (UE4 restarts its render thread after loading), so make a new one on this thread
    if (rt::g_session.hwnd && !IsWindow(rt::g_session.hwnd)) {
        Log("[SimXR] Preview window was destroyed with its thread, recreating it");
        rt::g_session.hwnd = nullptr;
        rt::g_session.previewTarget.Reset();
        rt::g_session.previewSwapchain.Reset();
        rt::ResetD3D12PreviewResources(rt::g_session);
        if (rt::g_session.usesVulkan) releaseVulkanPreview(rt::g_session);
    }

    // Log every frame for first 10 frames, then every 60 frames
    bool shouldLog = (frameCount <= 10) || (frameCount % 60 == 1);

    if (shouldLog && verboseLogging) {
        Logf("[SimXR] xrEndFrame called (frame #%d)", frameCount);
    }

    if (!info || (info->layerCount && !info->layers)) {
        Log("[SimXR] xrEndFrame: Missing frame or layers");
        return XR_ERROR_VALIDATION_FAILURE;
    }

    if (shouldLog && verboseLogging) {
        Logf("[SimXR] xrEndFrame: layers=%u", info->layerCount);
    }

    // First pass: count layer types to know if we need to defer Present
    int projectionCount = 0, quadCount = 0, cylinderCount = 0, otherCount = 0;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* base = info->layers[i];
        if (!base) continue;
        switch (base->type) {
            case XR_TYPE_COMPOSITION_LAYER_PROJECTION: projectionCount++; break;
            case XR_TYPE_COMPOSITION_LAYER_QUAD: quadCount++; break;
            case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: cylinderCount++; break;
            default: otherCount++; break;
        }
    }

    const bool preview = !SubmitProjectionToBridge(info, frameCount);
    bool skipPreview = !preview;
    if (!skipPreview && !rt::g_session.usesVulkan && !rt::g_session.usesOpenGL) {
        renderD3DPreview(rt::g_session, *info);
        skipPreview = true;
    }

    // Determine if we need to defer Present for overlay layers
    bool hasOverlays = (quadCount > 0 || cylinderCount > 0);
    g_presentPending = false;

    if (skipPreview && rt::g_session.hwnd) {
        MSG msg;
        while (PeekMessageW(&msg, rt::g_session.hwnd, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }

    // Second pass: render projection layers (background)
    // If there are overlays, skip Present until after they're rendered
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* base = info->layers[i];
        if (!base) continue;

        if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && !skipPreview) {
            const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(base);
            presentProjection(rt::g_session, *proj, hasOverlays);  // skipPresent if overlays pending
        }
    }

    // Third pass: render overlay layers (quad, cylinder) on top of the projection
    for (uint32_t i = 0; i < info->layerCount && !skipPreview; ++i) {
        const XrCompositionLayerBaseHeader* base = info->layers[i];
        if (!base) continue;

        switch (base->type) {
            case XR_TYPE_COMPOSITION_LAYER_QUAD: {
                const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(base);
                renderGlQuad(rt::g_session, quad);
                break;
            }
            case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: {
                const auto* cylinder = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
                // Render quad instead of cylinder
                XrCompositionLayerQuad quad{};
                quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                quad.layerFlags = cylinder->layerFlags;
                quad.space      = cylinder->space;
                quad.eyeVisibility = cylinder->eyeVisibility;
                quad.pose       = cylinder->pose;
                quad.subImage = cylinder->subImage;
                quad.size.width  = cylinder->radius * cylinder->centralAngle;
                quad.size.height = cylinder->aspectRatio > 0.0f ? quad.size.width / cylinder->aspectRatio : 1.0f;
                renderGlQuad(rt::g_session, &quad);
                break;
            }
            default:
                break;
        }
    }

    // Now Present after all layers are rendered
    if (g_presentPending) {
        auto& s = rt::g_session;
        MSG msg;
        while (PeekMessageW(&msg, s.hwnd, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

        if (s.usesVulkan) {
            presentVulkanSwapchain(s, rt::g_last_proj);
        } else if (s.previewTarget) {
            presentPreview11(s);
        }
        g_presentPending = false;
    }

    if (shouldLog && (quadCount > 0 || cylinderCount > 0) && verboseLogging) {
        Logf("[SimXR] xrEndFrame: proj=%d quad=%d cyl=%d other=%d",
             projectionCount, quadCount, cylinderCount, otherCount);
    }

    // Once a session has drawn in stereo it stays VR until it ends. While a game loads,
    // OpenComposite submits the skybox override as a quad layer, or no layer at all when its
    // texture cannot be used, and leaving VR mode for those frames breaks the view (Maquette).
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    if (projectionCount > 0) rt::g_sessionWasVR = true;
    const bool vr = rt::g_sessionWasVR || quadCount > 0 || cylinderCount > 0;
    // Empty frames keep the previous image. Only advertise side-by-side
    // content when the game is actually using the preview window.
    const bool changed = vr != isVR || (info->layerCount && preview != rt::g_stereoPreview);
    isVR = vr;
    if (info->layerCount) rt::g_stereoPreview = preview;
    static ULONGLONG lastSendMs = 0;
    if (rt::g_spacesChanged.exchange(false) || changed || GetTickCount64() - lastSendMs >= WinXrApiUDP::HeartbeatMs) {
        sendUdpData();
        lastSendMs = GetTickCount64();
    }

    return XR_SUCCESS;
}

// Add missing space/action functions for compatibility
static XrResult XRAPI_PTR xrCreateReferenceSpace_runtime(XrSession, const XrReferenceSpaceCreateInfo* info, XrSpace* space) {
    if (!info || !space) return XR_ERROR_VALIDATION_FAILURE;
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    *space = (XrSpace)(nextSpace++);
    rt::g_referenceSpacePose[*space] = info->poseInReferenceSpace;
    rt::g_referenceSpaceType[*space] = info->referenceSpaceType;
    rt::g_spacesChanged = true;
    Logf("[SimXR] xrCreateReferenceSpace: type=%d space=%llu", info->referenceSpaceType, (unsigned long long)*space);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrDestroySpace_runtime(XrSpace space) {
    Logf("[SimXR] xrDestroySpace: space=%llu", (unsigned long long)space);
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    rt::g_referenceSpacePose.erase(space);
    rt::g_referenceSpaceType.erase(space);
    rt::g_controllerSpaces.erase(space);
    rt::g_controllerGrips.erase(space);
    rt::g_controllerPoses.erase(space);
    rt::g_controllerInfo.erase(space);
    for (auto it = rt::g_locateSpaces.begin(); it != rt::g_locateSpaces.end(); ) {
        const auto& [spaceA, spaceB] = it->first;
        if (spaceA == space || spaceB == space) {
            it = rt::g_locateSpaces.erase(it);
        } else
            ++it;
    }
    rt::g_spacesChanged = true;
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrLocateSpace_runtime(XrSpace space, XrSpace baseSpace, XrTime time, XrSpaceLocation* location) {
    if (!location) return XR_ERROR_VALIDATION_FAILURE;
    location->type = XR_TYPE_SPACE_LOCATION;

    rt::DrainPendingControllers();

    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    const auto host = rt::hostSpace(baseSpace);
    auto [it, inserted] = rt::g_locateSpaces.try_emplace(std::make_pair(space, host.handle));
    if (inserted) rt::g_spacesChanged = true;
    // Android installs the requested spaces on its render thread. Several
    // display packets can arrive before that happens. Wait once for a reply
    // containing a requested pair, even if its tracking flags are zero.
    // A later tracking loss must never restart this wait.
    else if (rt::g_locationStream == rt::LocationStream::Requested) {
        WxrHostState initial;
        auto last = rt::g_display.displayTime;
        const auto start = GetTickCount64();
        while (udpReader->GetState(initial, last)) {
            updateLocations(initial);
            if (rt::g_locationStream == rt::LocationStream::Started) {
                rt::updateDisplay(initial);
                break;
            }
            if (!initial.display.timed() || GetTickCount64() - start >= WinXrApiUDP::HeartbeatMs) break;
            last = initial.display.displayTime;
        }
        rt::g_locationStream = rt::LocationStream::Started;
    }
    const auto& source = it->second;
    auto sample = source;
    if (source.flags && host.handle != baseSpace) {
        XrPosef inverse, pose;
        XrPosef_Invert(&inverse, &host.offset);
        XrPosef_Multiply(&pose, &inverse, &source.pose);
        if (source.flags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) sample.pose.orientation = pose.orientation;
        if (source.flags & XR_SPACE_LOCATION_POSITION_VALID_BIT) sample.pose.position = pose.position;
        // Velocities rotate with the base; a fixed translation has no velocity.
        XrQuaternionf_RotateVector3f(&sample.velocity.linearVelocity, &inverse.orientation, &source.velocity.linearVelocity);
        XrQuaternionf_RotateVector3f(&sample.velocity.angularVelocity, &inverse.orientation, &source.velocity.angularVelocity);
    }
    location->locationFlags = sample.flags;
    location->pose = sample.pose;
    for (auto* next = reinterpret_cast<XrBaseOutStructure*>(location->next); next; next = next->next) {
        if (next->type == XR_TYPE_SPACE_VELOCITY) {
            auto* velocity = reinterpret_cast<XrSpaceVelocity*>(next);
            velocity->velocityFlags = sample.flags ? sample.velocity.velocityFlags : 0;
            velocity->linearVelocity = sample.velocity.linearVelocity;
            velocity->angularVelocity = sample.velocity.angularVelocity;
        }
    }

    return XR_SUCCESS;
}

// OpenXR 1.1: xrLocateSpace for several spaces in one call
static XrResult XRAPI_PTR xrLocateSpaces_runtime(XrSession, const XrSpacesLocateInfo* locateInfo, XrSpaceLocations* spaceLocations) {
    if (!locateInfo || !spaceLocations) return XR_ERROR_VALIDATION_FAILURE;
    if (locateInfo->spaceCount == 0 || spaceLocations->locationCount != locateInfo->spaceCount ||
        !locateInfo->spaces || !spaceLocations->locations) return XR_ERROR_VALIDATION_FAILURE;

    XrSpaceVelocities* velocities = nullptr;
    for (auto* next = reinterpret_cast<XrBaseOutStructure*>(spaceLocations->next); next; next = next->next) {
        if (next->type == XR_TYPE_SPACE_VELOCITIES) velocities = reinterpret_cast<XrSpaceVelocities*>(next);
    }
    if (velocities && (velocities->velocityCount != locateInfo->spaceCount || !velocities->velocities)) return XR_ERROR_VALIDATION_FAILURE;

    for (uint32_t i = 0; i < locateInfo->spaceCount; ++i) {
        XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        location.next = velocities ? &velocity : nullptr;
        XrResult result = xrLocateSpace_runtime(locateInfo->spaces[i], locateInfo->baseSpace, locateInfo->time, &location);
        if (XR_FAILED(result)) return result;
        spaceLocations->locations[i].locationFlags = location.locationFlags;
        spaceLocations->locations[i].pose = location.pose;
        if (velocities) {
            velocities->velocities[i].velocityFlags = velocity.velocityFlags;
            velocities->velocities[i].linearVelocity = velocity.linearVelocity;
            velocities->velocities[i].angularVelocity = velocity.angularVelocity;
        }
    }
    return XR_SUCCESS;
}

// The part of each eye's image the lenses hide. Only the headset knows its shape, so the host asks its own
// runtime and leaves the answer in a file: one record per eye and mask type, "eye type vertexCount indexCount"
// followed by the vertices (x y pairs in view space at z=-1) and the indices. No file means no mask.
static XrResult XRAPI_PTR xrGetVisibilityMaskKHR_runtime(XrSession, XrViewConfigurationType, uint32_t viewIndex,
                                                         XrVisibilityMaskTypeKHR visibilityMaskType, XrVisibilityMaskKHR* visibilityMask) {
    if (!visibilityMask || viewIndex > 1) return XR_ERROR_VALIDATION_FAILURE;

    std::vector<XrVector2f> vertices;
    std::vector<uint32_t> indices;
    // One image is shown to both eyes then, and each eye's lens hides a different part of it
    if (!monoRendering && !disableRightEye) {
        std::ifstream maskFile("Z:/tmp/xr/mask");
        maskFile.imbue(std::locale::classic());
        uint32_t eye, type, vertexCount, indexCount;
        while (maskFile >> eye >> type >> vertexCount >> indexCount) {
            if (vertexCount > 65536 || indexCount > 65536) break;
            std::vector<XrVector2f> v(vertexCount);
            std::vector<uint32_t> idx(indexCount);
            for (auto& vertex : v) maskFile >> vertex.x >> vertex.y;
            for (auto& index : idx) maskFile >> index;
            if (!maskFile) break;
            if (eye == viewIndex && type == (uint32_t)visibilityMaskType) {
                vertices = std::move(v);
                indices = std::move(idx);
                break;
            }
        }
    }

    static bool logged = false;
    if (!logged) Logf("[SimXR] xrGetVisibilityMaskKHR: eye=%u type=%d -> %zu vertices, %zu indices",
                      viewIndex, (int)visibilityMaskType, vertices.size(), indices.size());
    logged = true;

    visibilityMask->vertexCountOutput = (uint32_t)vertices.size();
    visibilityMask->indexCountOutput = (uint32_t)indices.size();
    if (visibilityMask->vertexCapacityInput == 0 && visibilityMask->indexCapacityInput == 0) return XR_SUCCESS;
    if (visibilityMask->vertexCapacityInput < vertices.size() || visibilityMask->indexCapacityInput < indices.size()) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    if (!vertices.empty() && visibilityMask->vertices) std::memcpy(visibilityMask->vertices, vertices.data(), vertices.size() * sizeof(XrVector2f));
    if (!indices.empty() && visibilityMask->indices) std::memcpy(visibilityMask->indices, indices.data(), indices.size() * sizeof(uint32_t));
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrLocateViews_runtime(XrSession, const XrViewLocateInfo* li, XrViewState* vs, uint32_t cap, uint32_t* outCount, XrView* views) {
    if (!li || !outCount) return XR_ERROR_VALIDATION_FAILURE;
    *outCount = 2;
    if (cap == 0) return XR_SUCCESS;
    if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    if (!views || !vs || !udpReader) return XR_ERROR_VALIDATION_FAILURE;

    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    {
        std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
        auto base = rt::g_referenceSpaceType.find(li->space);
        if (base != rt::g_referenceSpaceType.end() && base->second == XR_REFERENCE_SPACE_TYPE_VIEW) {
            // Rift clients read eye offsets in VIEW before the first frame. Its
            // transform relative to the natural head is already known locally.
            XrPosef_Invert(&head.pose, &rt::g_referenceSpacePose.at(li->space));
            head.locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                 XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        }
    }
    if (!head.locationFlags) xrLocateSpace_runtime(XR_NULL_HANDLE, li->space, li->displayTime, &head);
    std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
    if (rt::g_spacesChanged.exchange(false)) sendUdpData();
    if (FOVH < 0 || FOVV < 0) {
        WxrHostState host;
        if (!udpReader->GetState(host)) return XR_ERROR_RUNTIME_FAILURE;
        // LibOVR caches this sample for the entire session. Give the host
        // two more display periods if it is still acquiring eye geometry.
        for (int i = 0; i < 2 && host.display.timed() && !(host.display.flags & WxrDisplay::Eyes); ++i) {
            if (!udpReader->GetState(host, host.display.displayTime)) break;
        }
        rt::updateDisplay(host);
    }

    const auto& display = rt::g_display;
    vs->type = XR_TYPE_VIEW_STATE;
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    if (display.extended()) vs->viewStateFlags &= (display.flags >> 16) & head.locationFlags;
    for (uint32_t i = 0; i < 2; ++i) {
        views[i].type = XR_TYPE_VIEW;
        XrPosef eye{{0, 0, 0, 1}, {(i ? .5f : -.5f) * IPDVal, 0, 0}};
        if (display.flags & WxrDisplay::Eyes) {
            const auto& natural = display.eyes[i];
            memcpy(&eye.position, natural.position, sizeof(eye.position));
            memcpy(&eye.orientation, natural.orientation, sizeof(eye.orientation));
            memcpy(&views[i].fov, natural.fov, sizeof(views[i].fov));
        } else {
            views[i].fov = {-FOVH / 2, FOVH / 2, FOVV / 2, -FOVV / 2};
        }
        if (disableRightEye) eye.position.x = i ? 1e9f : 0;
        XrPosef_Multiply(&views[i].pose, &head.pose, &eye);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateReferenceSpaces_runtime(XrSession, uint32_t capacity, uint32_t* count, XrReferenceSpaceType* spaces) {
    // LOCAL_FLOOR is part of OpenXR 1.1, so only an app that asked for 1.1 is told about it
    const uint32_t spaceCount = XR_VERSION_MINOR(rt::g_instance.apiVersion) >= 1 ? 4 : 3;
    if (count) *count = spaceCount;
    if (capacity >= spaceCount && spaces) {
        spaces[0] = XR_REFERENCE_SPACE_TYPE_VIEW;
        spaces[1] = XR_REFERENCE_SPACE_TYPE_LOCAL;
        spaces[2] = XR_REFERENCE_SPACE_TYPE_STAGE;
        if (spaceCount > 3) spaces[3] = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR;
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrCreateActionSpace_runtime(XrSession, const XrActionSpaceCreateInfo* info, XrSpace* space) {
    if (!info || !space) return XR_ERROR_VALIDATION_FAILURE;
    *space = (XrSpace)(nextSpace++);

    {
        std::lock_guard<std::mutex> lock(rt::g_trackingMutex);
        rt::g_controllerInfo[*space] = XrActionSpaceCreateInfo();
        memcpy(&rt::g_controllerInfo[*space], info, sizeof(XrActionSpaceCreateInfo));
    }

    Logf("[SimXR] xrCreateActionSpace: space=%llu", (unsigned long long) * space);

    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrCreateActionSet_runtime(XrInstance, const XrActionSetCreateInfo* info, XrActionSet* set) {
    if (!info || !set) return XR_ERROR_VALIDATION_FAILURE;
    static uintptr_t nextSet = 300;
    *set = (XrActionSet)(nextSet++);
    // actionSetName may not be null-terminated
    char setName[XR_MAX_ACTION_SET_NAME_SIZE + 1] = {0};
    memcpy(setName, info->actionSetName, XR_MAX_ACTION_SET_NAME_SIZE);
    Logf("[SimXR] xrCreateActionSet: name=%s", setName);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrDestroyActionSet_runtime(XrActionSet set) {
    Log("[SimXR] xrDestroyActionSet");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrCreateAction_runtime(XrActionSet, const XrActionCreateInfo* info, XrAction* action) {
    if (!info || !action) return XR_ERROR_VALIDATION_FAILURE;
    static uintptr_t nextAction = 400;
    *action = (XrAction)(nextAction++);
    // actionName may not be null-terminated
    char actName[XR_MAX_ACTION_NAME_SIZE + 1] = {0};
    memcpy(actName, info->actionName, XR_MAX_ACTION_NAME_SIZE);

    // Store action name for input mapping
    rt::g_actionNames[*action] = actName;

    Logf("[SimXR] xrCreateAction: name=%s, type=%d", actName, info->actionType);

    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrDestroyAction_runtime(XrAction action) {
    Log("[SimXR] xrDestroyAction");
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrSuggestInteractionProfileBindings_runtime(XrInstance, const XrInteractionProfileSuggestedBinding* bindings) {
    if (!bindings) return XR_ERROR_VALIDATION_FAILURE;

    for (int i = 0; i < bindings->countSuggestedBindings; i++) {
        auto& binding = bindings->suggestedBindings[i];
        if (rt::g_actionNames.find(binding.action) == rt::g_actionNames.end()) {
            Logf("[SimXR] xrSuggestInteractionProfileBindings: unknown action %llu", (unsigned long long)binding.action);
            continue;
        }
        if (rt::g_pathStrings.find(binding.binding) == rt::g_pathStrings.end()) {
            Logf("[SimXR] xrSuggestInteractionProfileBindings: unknown binding %llu", (unsigned long long)binding.binding);
            continue;
        }
        Logf("[SimXR] xrSuggestInteractionProfileBindings: action=%s, binding=%s",
             rt::g_actionNames[binding.action].c_str(), rt::g_pathStrings[binding.binding].c_str());
        rt::g_actionPaths[binding.action] = binding.binding;
        auto& bindingList = rt::g_actionBindings[binding.action];
        auto sameBinding = [&](const rt::ActionBinding& b) {
            return b.profile == bindings->interactionProfile && b.binding == binding.binding;
        };
        if (std::find_if(bindingList.begin(), bindingList.end(), sameBinding) == bindingList.end()) {
            bindingList.push_back({bindings->interactionProfile, binding.binding});
        }
    }
    if (!rt::g_interactionProfiles[bindings->interactionProfile]) {
        rt::g_interactionProfiles[bindings->interactionProfile] = true;
        rt::g_profileOrder.push_back(bindings->interactionProfile);
    }
    return XR_SUCCESS;
}

// How well a profile maps onto the emulated controller, which has a thumbstick, two face
// buttons, a trigger, a grip and a menu button. A trackpad-only wand does not, so it is
// only picked when the app suggested nothing better. Lower is better.
static const int kProfileRankUnknown = 5;

static int InteractionProfileRank(const std::string& profile) {
    if (!preferredProfile.empty() && profile.find(preferredProfile) != std::string::npos) return -1;
    if (profile.find("/valve/index_controller") != std::string::npos) return 0;
    if (profile.find("/oculus/touch_controller") != std::string::npos) return 1;
    if (profile.find("/microsoft/motion_controller") != std::string::npos) return 2;
    if (profile.find("/khr/simple_controller") != std::string::npos) return 3;
    if (profile.find("/htc/vive_controller") != std::string::npos) return 4;
    return kProfileRankUnknown;
}

// The profile the app's bindings are read through. Index ranks first, so this picks the
// same profile xrGetCurrentInteractionProfile used to report.
static XrPath SelectInteractionProfile() {
    XrPath best = XR_NULL_PATH;
    int bestRank = kProfileRankUnknown + 1;
    for (XrPath profile : rt::g_profileOrder) {
        auto pathIt = rt::g_pathStrings.find(profile);
        if (pathIt == rt::g_pathStrings.end()) continue;
        int rank = InteractionProfileRank(pathIt->second);
        if (rank < bestRank) {
            bestRank = rank;
            best = profile;
        }
    }
    return best;
}

static XrResult XRAPI_PTR xrAttachSessionActionSets_runtime(XrSession, const XrSessionActionSetsAttachInfo* info) {
    if (!info) return XR_ERROR_VALIDATION_FAILURE;
    Logf("[SimXR] xrAttachSessionActionSets: count=%u", info->countActionSets);

    // Attaching freezes the bindings, so this is where the profile is chosen
    rt::g_activeProfile = SelectInteractionProfile();
    auto profileIt = rt::g_pathStrings.find(rt::g_activeProfile);
    Logf("[SimXR] xrAttachSessionActionSets: active interaction profile=%s",
         profileIt != rt::g_pathStrings.end() ? profileIt->second.c_str() : "none");

    XrEventDataInteractionProfileChanged event{XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED};
    event.session = rt::g_session.handle;
    rt::enqueue(event);
    return XR_SUCCESS;
}

static std::string GetActionName(XrAction action);

// Hand bitmask: 0 = unknown, HAND_LEFT = left, HAND_RIGHT = right, both bits = either hand
enum { HAND_NONE = 0, HAND_LEFT = 1, HAND_RIGHT = 2 };

static int HandFromPathString(const std::string& path) {
    if (path.find("left") != std::string::npos) return HAND_LEFT;
    if (path.find("right") != std::string::npos) return HAND_RIGHT;
    return HAND_NONE;
}

// Which hand(s) an action query refers to. Returns HAND_LEFT or HAND_RIGHT when the
// answer is unambiguous, otherwise HAND_NONE - meaning the action covers both hands
// (or has no usable binding) and the caller has to combine them rather than guess.
static int ResolveActionHand(XrAction action, XrPath subactionPath) {
    // A subaction path is authoritative per the OpenXR spec: the app is explicitly asking
    // for one hand, so honour it regardless of what the suggested bindings look like.
    if (subactionPath != XR_NULL_PATH) {
        auto pathIt = rt::g_pathStrings.find(subactionPath);
        if (pathIt != rt::g_pathStrings.end()) {
            int hand = HandFromPathString(pathIt->second);
            if (hand != HAND_NONE) {
                if (verboseLogging) Logf("[SimXR] ResolveActionHand: subactionPath='%s' -> %s",
                    pathIt->second.c_str(), hand == HAND_LEFT ? "LEFT" : "RIGHT");
                return hand;
            }
        }
    }

    // Otherwise fall back to the suggested bindings. Look at all of them: an action
    // suggested on both hands used to keep only whichever binding arrived last.
    int hands = HAND_NONE;
    auto bindIt = rt::g_actionBindings.find(action);
    if (bindIt != rt::g_actionBindings.end()) {
        for (const rt::ActionBinding& bound : bindIt->second) {
            auto pathIt = rt::g_pathStrings.find(bound.binding);
            if (pathIt == rt::g_pathStrings.end()) continue;
            hands |= HandFromPathString(pathIt->second);
        }
    }
    if (hands == HAND_LEFT || hands == HAND_RIGHT) {
        if (verboseLogging) Logf("[SimXR] ResolveActionHand: action-bound -> %s",
            hands == HAND_LEFT ? "LEFT" : "RIGHT");
        return hands;
    }

    if (verboseLogging) {
        std::string actionName = GetActionName(action);
        Logf("[SimXR] ResolveActionHand: AMBIGUOUS for action='%s' (subactionPath valid=%d, bound hands=%d) - combining both",
            actionName.c_str(), subactionPath != XR_NULL_PATH, hands);
    }
    return HAND_NONE;
}

static rt::ControllerState* ControllerForHand(int hand) {
    return hand == HAND_LEFT ? &rt::g_leftController : &rt::g_rightController;
}

// The controller component a binding points at. COMP_NONE means the action has no source on
// the queried hand; COMP_LEGACY means it has no suggested binding at all, so the name matching
// below still answers it.
enum ActionComponent {
    COMP_NONE = 0, COMP_TRIGGER, COMP_TRIGGER_TOUCH, COMP_SQUEEZE, COMP_MENU, COMP_SYSTEM,
    COMP_BUTTON_A, COMP_BUTTON_B, COMP_THUMBREST,
    COMP_THUMBSTICK, COMP_THUMBSTICK_X, COMP_THUMBSTICK_Y, COMP_THUMBSTICK_CLICK, COMP_THUMBSTICK_TOUCH,
    COMP_TRACKPAD, COMP_TRACKPAD_X, COMP_TRACKPAD_Y, COMP_TRACKPAD_CLICK, COMP_TRACKPAD_TOUCH, COMP_TRACKPAD_FORCE,
    COMP_POSE, COMP_HAPTIC, COMP_LEGACY
};

// Splits a binding path such as /user/hand/left/input/thumbstick/x into its component, rather
// than searching the whole path for a substring that may belong to another part of it
static ActionComponent ComponentFromPathString(const std::string& path) {
    size_t inputPos = path.find("/input/");
    if (inputPos == std::string::npos) {
        return path.find("/output/haptic") != std::string::npos ? COMP_HAPTIC : COMP_NONE;
    }
    std::string tail = path.substr(inputPos + 7);
    std::string component = tail, sub;
    if (size_t slash = tail.find('/'); slash != std::string::npos) {
        component = tail.substr(0, slash);
        sub = tail.substr(slash + 1);
    }
    // The simple controller's only button is select, which every profile above maps to the trigger
    if (component == "trigger" || component == "select") return sub == "touch" ? COMP_TRIGGER_TOUCH : COMP_TRIGGER;
    if (component == "squeeze") return COMP_SQUEEZE;
    if (component == "menu" || component == "back") return COMP_MENU;
    if (component == "system") return COMP_SYSTEM;
    if (component == "a" || component == "x") return COMP_BUTTON_A;
    if (component == "b" || component == "y") return COMP_BUTTON_B;
    if (component == "thumbrest") return COMP_THUMBREST;
    if (component == "thumbstick" || component == "joystick") {
        if (sub == "x") return COMP_THUMBSTICK_X;
        if (sub == "y") return COMP_THUMBSTICK_Y;
        if (sub == "click") return COMP_THUMBSTICK_CLICK;
        if (sub == "touch") return COMP_THUMBSTICK_TOUCH;
        return COMP_THUMBSTICK;
    }
    if (component == "trackpad") {
        if (sub == "x") return COMP_TRACKPAD_X;
        if (sub == "y") return COMP_TRACKPAD_Y;
        if (sub == "click") return COMP_TRACKPAD_CLICK;
        if (sub == "touch") return COMP_TRACKPAD_TOUCH;
        if (sub == "force") return COMP_TRACKPAD_FORCE;
        return COMP_TRACKPAD;
    }
    // grip and aim are poses, not the squeeze button the old name matching read them as
    if (component == "grip" || component == "aim" || component == "palm_ext" || component == "grip_surface") return COMP_POSE;
    return COMP_NONE;
}

static bool IsEmulatedTrackpad(ActionComponent component) {
    return component == COMP_TRACKPAD || component == COMP_TRACKPAD_X || component == COMP_TRACKPAD_Y ||
           component == COMP_TRACKPAD_CLICK || component == COMP_TRACKPAD_TOUCH || component == COMP_TRACKPAD_FORCE;
}

// What the action reads on a hand. A component the controller really has beats the trackpad
// emulated from its thumbstick, and within each of those the profile the session was attached
// with wins - an action is routinely suggested on several profiles and on both hands.
static ActionComponent ResolveComponentForHand(XrAction action, int hand) {
    auto bindIt = rt::g_actionBindings.find(action);
    if (bindIt == rt::g_actionBindings.end() || bindIt->second.empty()) return COMP_LEGACY;

    // An action bound on the attached profile is fully described by it, so a binding from another
    // profile must not make the other hand look bound too - Aircar puts its right-stick action on
    // the Vive left trackpad, which would otherwise answer on the left hand as well
    bool boundOnActiveProfile = false;
    for (const rt::ActionBinding& bound : bindIt->second)
        if (bound.profile == rt::g_activeProfile) { boundOnActiveProfile = true; break; }

    ActionComponent real = COMP_NONE, realOther = COMP_NONE;
    ActionComponent trackpad = COMP_NONE, trackpadOther = COMP_NONE;
    for (const rt::ActionBinding& bound : bindIt->second) {
        if (boundOnActiveProfile && bound.profile != rt::g_activeProfile) continue;
        auto pathIt = rt::g_pathStrings.find(bound.binding);
        if (pathIt == rt::g_pathStrings.end()) continue;
        if (hand != HAND_NONE && HandFromPathString(pathIt->second) != hand) continue;
        ActionComponent component = ComponentFromPathString(pathIt->second);
        if (component == COMP_NONE) continue;
        bool onActiveProfile = bound.profile == rt::g_activeProfile;
        ActionComponent& slot = IsEmulatedTrackpad(component)
            ? (onActiveProfile ? trackpad : trackpadOther)
            : (onActiveProfile ? real : realOther);
        if (slot == COMP_NONE) slot = component;
    }
    if (real != COMP_NONE) return real;
    if (realOther != COMP_NONE) return realOther;
    return trackpad != COMP_NONE ? trackpad : trackpadOther;
}

static bool EvalComponentBoolean(ActionComponent component, rt::ControllerState* ctrl) {
    switch (component) {
        case COMP_TRIGGER: return ctrl->triggerPressed;
        case COMP_SQUEEZE: return ctrl->gripPressed;
        case COMP_MENU: return ctrl->menuPressed;
        case COMP_BUTTON_A: return ctrl->primaryPressed;
        case COMP_BUTTON_B: return ctrl->secondaryPressed;
        case COMP_THUMBSTICK: case COMP_THUMBSTICK_X: case COMP_THUMBSTICK_Y: case COMP_THUMBSTICK_CLICK:
            return ctrl->thumbstickPressed;
        case COMP_THUMBSTICK_TOUCH:
            return ctrl->thumbstickPressed || XrVector2f_Length(&ctrl->thumbstick) > 0.1f;
        case COMP_TRACKPAD_FORCE: return XrVector2f_Length(&ctrl->thumbstick) > 0.5f;
        // A trackpad click or touch never follows the thumbstick (walking would fire teleport); the menu
        // button presses it instead, which only reaches actions bound to nothing else (Batman Arkham VR pause)
        case COMP_TRACKPAD_CLICK: case COMP_TRACKPAD_TOUCH: return ctrl->menuPressed;
        default: return false;
    }
}

static float EvalComponentFloat(ActionComponent component, rt::ControllerState* ctrl) {
    switch (component) {
        case COMP_TRIGGER: return ctrl->triggerValue;
        case COMP_SQUEEZE: return ctrl->gripValue;
        case COMP_THUMBSTICK_X: case COMP_TRACKPAD_X: return ctrl->thumbstick.x;
        case COMP_THUMBSTICK_Y: case COMP_TRACKPAD_Y: return ctrl->thumbstick.y;
        // Read as an axis a trackpad still deflects, which is how games drive analog movement
        case COMP_TRACKPAD_CLICK: case COMP_TRACKPAD_FORCE: return XrVector2f_Length(&ctrl->thumbstick);
        // A boolean source read as a float is 0 or 1
        default: return EvalComponentBoolean(component, ctrl) ? 1.0f : 0.0f;
    }
}

static XrVector2f EvalComponentVector2f(ActionComponent component, rt::ControllerState* ctrl) {
    switch (component) {
        case COMP_THUMBSTICK: case COMP_THUMBSTICK_X: case COMP_THUMBSTICK_Y:
        case COMP_TRACKPAD: case COMP_TRACKPAD_X: case COMP_TRACKPAD_Y:
            return ctrl->thumbstick;
        default: return {0.0f, 0.0f};
    }
}

// Answers a query from the suggested bindings. Returns false when the action has none, or when
// legacy_input_matching is set, and the name matching below answers it instead.
static bool TryTypedBoolean(const XrActionStateGetInfo* info, XrActionStateBoolean* state) {
    if (legacyInputMatching) return false;
    int hand = ResolveActionHand(info->action, info->subactionPath);
    if (hand != HAND_NONE) {
        ActionComponent component = ResolveComponentForHand(info->action, hand);
        if (component == COMP_LEGACY) return false;
        state->currentState = EvalComponentBoolean(component, ControllerForHand(hand)) ? XR_TRUE : XR_FALSE;
        state->isActive = component != COMP_NONE ? XR_TRUE : XR_FALSE;
        return true;
    }
    // Bound on both hands: either hand can press it
    ActionComponent left = ResolveComponentForHand(info->action, HAND_LEFT);
    ActionComponent right = ResolveComponentForHand(info->action, HAND_RIGHT);
    if (left == COMP_LEGACY || right == COMP_LEGACY) return false;
    bool pressed = EvalComponentBoolean(left, &rt::g_leftController) ||
                   EvalComponentBoolean(right, &rt::g_rightController);
    state->currentState = pressed ? XR_TRUE : XR_FALSE;
    state->isActive = (left != COMP_NONE || right != COMP_NONE) ? XR_TRUE : XR_FALSE;
    return true;
}

static bool TryTypedFloat(const XrActionStateGetInfo* info, XrActionStateFloat* state) {
    if (legacyInputMatching) return false;
    int hand = ResolveActionHand(info->action, info->subactionPath);
    if (hand != HAND_NONE) {
        ActionComponent component = ResolveComponentForHand(info->action, hand);
        if (component == COMP_LEGACY) return false;
        state->currentState = EvalComponentFloat(component, ControllerForHand(hand));
        state->isActive = component != COMP_NONE ? XR_TRUE : XR_FALSE;
        return true;
    }
    ActionComponent left = ResolveComponentForHand(info->action, HAND_LEFT);
    ActionComponent right = ResolveComponentForHand(info->action, HAND_RIGHT);
    if (left == COMP_LEGACY || right == COMP_LEGACY) return false;
    // Take the hand pushed further, so a two-hand binding follows the one being used
    float leftValue = EvalComponentFloat(left, &rt::g_leftController);
    float rightValue = EvalComponentFloat(right, &rt::g_rightController);
    state->currentState = fabsf(leftValue) >= fabsf(rightValue) ? leftValue : rightValue;
    state->isActive = (left != COMP_NONE || right != COMP_NONE) ? XR_TRUE : XR_FALSE;
    return true;
}

static bool TryTypedVector2f(const XrActionStateGetInfo* info, XrActionStateVector2f* state) {
    if (legacyInputMatching) return false;
    int hand = ResolveActionHand(info->action, info->subactionPath);
    if (hand != HAND_NONE) {
        ActionComponent component = ResolveComponentForHand(info->action, hand);
        if (component == COMP_LEGACY) return false;
        state->currentState = EvalComponentVector2f(component, ControllerForHand(hand));
        state->isActive = component != COMP_NONE ? XR_TRUE : XR_FALSE;
        return true;
    }
    ActionComponent left = ResolveComponentForHand(info->action, HAND_LEFT);
    ActionComponent right = ResolveComponentForHand(info->action, HAND_RIGHT);
    if (left == COMP_LEGACY || right == COMP_LEGACY) return false;
    XrVector2f leftValue = EvalComponentVector2f(left, &rt::g_leftController);
    XrVector2f rightValue = EvalComponentVector2f(right, &rt::g_rightController);
    state->currentState = XrVector2f_Length(&leftValue) >= XrVector2f_Length(&rightValue) ? leftValue : rightValue;
    state->isActive = (left != COMP_NONE || right != COMP_NONE) ? XR_TRUE : XR_FALSE;
    return true;
}

// Helper to check if action name matches input type (case-insensitive substring match)
static bool ActionNameMatches(const std::string& name, const char* pattern) {
    std::string lower = name;
    for (auto& c : lower) c = (char)tolower(c);
    std::string patLower = pattern;
    for (auto& c : patLower) c = (char)tolower(c);
    return lower.find(patLower) != std::string::npos;
}

// The binding path drives the input-type dispatch below, so it has to come from the
// same hand the state is read from - otherwise a two-hand action can be answered with
// one hand's controller and the other hand's component path.
static std::string GetActionNameForHand(XrAction action, int hand) {
    if (auto bindIt = rt::g_actionBindings.find(action); bindIt != rt::g_actionBindings.end()) {
        std::string fallback, trackpad;
        for (const rt::ActionBinding& bound : bindIt->second) {
            auto pathIt = rt::g_pathStrings.find(bound.binding);
            if (pathIt == rt::g_pathStrings.end()) continue;
            if (hand != HAND_NONE && HandFromPathString(pathIt->second) == hand) {
                // Trackpads are emulated from the thumbstick, so a real input on the same hand wins
                if (pathIt->second.find("/trackpad") == std::string::npos) return pathIt->second;
                if (trackpad.empty()) trackpad = pathIt->second;
            }
            if (fallback.empty()) fallback = pathIt->second;
        }
        if (!trackpad.empty()) return trackpad;
        // A hand the action isn't bound on reads nothing, not its own controller through the other hand's path
        if (!fallback.empty()) return hand == HAND_NONE ? fallback : "unbound";
    }
    if (auto actionIt = rt::g_actionPaths.find(action); actionIt != rt::g_actionPaths.end()) {
        if (auto pathIt = rt::g_pathStrings.find(actionIt->second); pathIt != rt::g_pathStrings.end()) {
            return pathIt->second;
        }
    }
    auto nameIt = rt::g_actionNames.find(action);
    if (nameIt != rt::g_actionNames.end()) {
        return "invalid_" + nameIt->second;
    }
    return "unknown";
}

static std::string GetActionName(XrAction action) {
    return GetActionNameForHand(action, HAND_NONE);
}

static bool EvalActionBoolean(const std::string& name, rt::ControllerState* ctrl, bool& recognized) {
    recognized = true;
    if (ActionNameMatches(name, "thumbstick/touch")) {
        return ctrl->thumbstickPressed || XrVector2f_Length(&ctrl->thumbstick) > 0.1f;
    } else if (ActionNameMatches(name, "/touch")) {
        return false;
    } else if (ActionNameMatches(name, "trigger") || ActionNameMatches(name, "select") || ActionNameMatches(name, "fire")) {
        return ctrl->triggerPressed;
    } else if (ActionNameMatches(name, "grip") || ActionNameMatches(name, "squeeze") || ActionNameMatches(name, "grab")) {
        return ctrl->gripPressed;
    } else if (ActionNameMatches(name, "menu")) {
        return ctrl->menuPressed;
    } else if (ActionNameMatches(name, "primary") || ActionNameMatches(name, "/a/") || ActionNameMatches(name, "/x/")) {
        return ctrl->primaryPressed;
    } else if (ActionNameMatches(name, "secondary") || ActionNameMatches(name, "/b/") || ActionNameMatches(name, "/y/")) {
        return ctrl->secondaryPressed;
    } else if (ActionNameMatches(name, "thumbstick") || ActionNameMatches(name, "joystick")) {
        return ctrl->thumbstickPressed;
    } else if (ActionNameMatches(name, "trackpad/force")) {
        return XrVector2f_Length(&ctrl->thumbstick) > 0.5f;
    }
    recognized = false;
    return false;
}

// Unreal only raises an input event for a state flagged changedSinceLastSync, so each action's
// value is compared with the one it had at the previous xrSyncActions
static uint64_t g_syncCount = 0;
struct SyncedActionState { uint64_t sync = 0; XrVector2f previous{}, current{}; };
static std::map<std::pair<XrAction, XrPath>, SyncedActionState> g_syncedActionStates;

static XrBool32 ChangedSinceLastSync(const XrActionStateGetInfo* info, float x, float y = 0.0f) {
    SyncedActionState& s = g_syncedActionStates[{info->action, info->subactionPath}];
    if (s.sync != g_syncCount) {
        s.previous = s.current;
        s.current = {x, y};
        s.sync = g_syncCount;
    }
    return (s.current.x != s.previous.x || s.current.y != s.previous.y) ? XR_TRUE : XR_FALSE;
}

static XrResult XRAPI_PTR xrGetActionStateBoolean_runtime(XrSession, const XrActionStateGetInfo* info, XrActionStateBoolean* state) {
    if (!info || !state) return XR_ERROR_VALIDATION_FAILURE;
    state->type = XR_TYPE_ACTION_STATE_BOOLEAN;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;

    if (TryTypedBoolean(info, state)) {
        state->changedSinceLastSync = ChangedSinceLastSync(info, state->currentState ? 1.0f : 0.0f);
        return XR_SUCCESS;
    }

    int hand = ResolveActionHand(info->action, info->subactionPath);
    bool buttonState = false;
    bool recognized = false;
    std::string name;

    if (hand == HAND_NONE) {
        // Action covers both hands (or has no usable binding): OR them together
        // instead of silently answering from one hand.
        bool recLeft = false, recRight = false;
        std::string nameLeft = GetActionNameForHand(info->action, HAND_LEFT);
        std::string nameRight = GetActionNameForHand(info->action, HAND_RIGHT);
        bool left = EvalActionBoolean(nameLeft, &rt::g_leftController, recLeft);
        bool right = EvalActionBoolean(nameRight, &rt::g_rightController, recRight);
        buttonState = left || right;
        recognized = recLeft || recRight;
        name = left ? nameLeft : nameRight;
    } else {
        name = GetActionNameForHand(info->action, hand);
        buttonState = EvalActionBoolean(name, ControllerForHand(hand), recognized);
    }

    if (!recognized && verboseLogging) Logf("[SimXR] xrGetActionStateBoolean Unknown action: %s", name.c_str());
    if (verboseLogging && buttonState) Logf("[SimXR] xrGetActionStateBoolean Button pressed: %s", name.c_str());
    state->currentState = buttonState ? XR_TRUE : XR_FALSE;
    state->changedSinceLastSync = ChangedSinceLastSync(info, buttonState ? 1.0f : 0.0f);
    state->isActive = name == "unbound" ? XR_FALSE : XR_TRUE; // No source on the queried hand
    return XR_SUCCESS;
}

static float EvalActionFloat(const std::string& name, rt::ControllerState* ctrl, bool& recognized) {
    recognized = true;
    float floatState = 0.0f;

    if (ActionNameMatches(name, "thumbstick/touch")) {
        floatState = (ctrl->thumbstickPressed || XrVector2f_Length(&ctrl->thumbstick) > 0.1f) ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "/touch")) {
        floatState = 0.0f;
    } else if (ActionNameMatches(name, "trigger") || ActionNameMatches(name, "select") || ActionNameMatches(name, "fire")) {
        floatState = ctrl->triggerValue;
    } else if (ActionNameMatches(name, "grip") || ActionNameMatches(name, "squeeze") || ActionNameMatches(name, "grab") || ActionNameMatches(name, "invalid_shiftdashjump")) {
        floatState = ctrl->gripValue;
    } else if (ActionNameMatches(name, "menu")) {
        floatState = rt::g_leftController.menuPressed ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "primary") || ActionNameMatches(name, "/a/") || ActionNameMatches(name, "/x/")) {
        floatState = ctrl->primaryPressed ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "secondary") || ActionNameMatches(name, "/b/") || ActionNameMatches(name, "/y/")) {
        floatState = ctrl->secondaryPressed ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "thumbstick/click")) {
        floatState = ctrl->thumbstickPressed ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "invalid_snapturnleft")) {
        floatState = ctrl->thumbstick.x < -0.5f ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "invalid_snapturnright")) {
        floatState = ctrl->thumbstick.x > 0.5f ? 1.0f : 0.0f;
    } else if (ActionNameMatches(name, "thumbstick/x") || ActionNameMatches(name, "invalid_turnright")) {
        floatState = ctrl->thumbstick.x;
    } else if (ActionNameMatches(name, "thumbstick/y") || ActionNameMatches(name, "invalid_teleport") || ActionNameMatches(name, "invalid_walkmantle")) {
        floatState = ctrl->thumbstick.y;
    } else if (ActionNameMatches(name, "invalid_turnleft")) {
        floatState = -ctrl->thumbstick.x;
    } else if (ActionNameMatches(name, "invalid_moveback")) {
        floatState = -ctrl->thumbstick.y;
    } else if (ActionNameMatches(name, "trackpad/force") || ActionNameMatches(name, "trackpad/click")) {
        floatState = XrVector2f_Length(&ctrl->thumbstick);
    } else {
        recognized = false;
    }

    return floatState;
}

static XrResult XRAPI_PTR xrGetActionStateFloat_runtime(XrSession, const XrActionStateGetInfo* info, XrActionStateFloat* state) {
    if (!info || !state) return XR_ERROR_VALIDATION_FAILURE;
    state->type = XR_TYPE_ACTION_STATE_FLOAT;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;

    if (TryTypedFloat(info, state)) {
        state->changedSinceLastSync = ChangedSinceLastSync(info, state->currentState);
        return XR_SUCCESS;
    }

    int hand = ResolveActionHand(info->action, info->subactionPath);
    float floatState = 0.0f;
    bool recognized = false;
    std::string name;

    if (hand == HAND_NONE) {
        // Action covers both hands: take whichever is deflected further, so a
        // two-hand binding responds to the hand the player is actually using.
        bool recLeft = false, recRight = false;
        std::string nameLeft = GetActionNameForHand(info->action, HAND_LEFT);
        std::string nameRight = GetActionNameForHand(info->action, HAND_RIGHT);
        float left = EvalActionFloat(nameLeft, &rt::g_leftController, recLeft);
        float right = EvalActionFloat(nameRight, &rt::g_rightController, recRight);
        bool useLeft = fabsf(left) >= fabsf(right);
        floatState = useLeft ? left : right;
        recognized = recLeft || recRight;
        name = useLeft ? nameLeft : nameRight;
    } else {
        name = GetActionNameForHand(info->action, hand);
        floatState = EvalActionFloat(name, ControllerForHand(hand), recognized);
    }

    if (!recognized && verboseLogging) Logf("[SimXR] xrGetActionStateFloat Unknown action: %s", name.c_str());
    if (verboseLogging && (floatState > 0.25f)) Logf("[SimXR] xrGetActionStateFloat Button pressed: %s", name.c_str());
    state->currentState = floatState;
    state->changedSinceLastSync = ChangedSinceLastSync(info, floatState);
    state->isActive = name == "unbound" ? XR_FALSE : XR_TRUE; // No source on the queried hand
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetActionStatePose_runtime(XrSession, const XrActionStateGetInfo* info, XrActionStatePose* state) {
    if (!info || !state) return XR_ERROR_VALIDATION_FAILURE;
    state->type = XR_TYPE_ACTION_STATE_POSE;
    // Inactive on a hand no binding covers; an action with no suggested bindings stays active as before
    int hand = ResolveActionHand(info->action, info->subactionPath);
    ActionComponent left = hand == HAND_RIGHT ? COMP_NONE : ResolveComponentForHand(info->action, HAND_LEFT);
    ActionComponent right = hand == HAND_LEFT ? COMP_NONE : ResolveComponentForHand(info->action, HAND_RIGHT);
    state->isActive = (left != COMP_NONE || right != COMP_NONE) ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

static XrVector2f EvalActionVector2f(const std::string& name, rt::ControllerState* ctrl, bool& recognized) {
    recognized = true;
    XrVector2f vec2State = {0.0f, 0.0f};

    if (ActionNameMatches(name, "thumbstick") || ActionNameMatches(name, "trackpad") || ActionNameMatches(name, "invalid_scrolltouchpad")) {
        vec2State = ctrl->thumbstick;
    } else {
        recognized = false;
    }

    return vec2State;
}

static XrResult XRAPI_PTR xrGetActionStateVector2f_runtime(XrSession, const XrActionStateGetInfo* info, XrActionStateVector2f* state) {
    if (!info || !state) return XR_ERROR_VALIDATION_FAILURE;
    state->type = XR_TYPE_ACTION_STATE_VECTOR2F;
    state->changedSinceLastSync = XR_FALSE;
    state->lastChangeTime = 0;

    if (TryTypedVector2f(info, state)) {
        state->changedSinceLastSync = ChangedSinceLastSync(info, state->currentState.x, state->currentState.y);
        return XR_SUCCESS;
    }

    int hand = ResolveActionHand(info->action, info->subactionPath);
    XrVector2f vec2State = {0.0f, 0.0f};
    bool recognized = false;
    std::string name;

    if (hand == HAND_NONE) {
        // Locomotion actions bound on both hands land here: use whichever stick is
        // pushed further rather than always reading the right controller.
        bool recLeft = false, recRight = false;
        std::string nameLeft = GetActionNameForHand(info->action, HAND_LEFT);
        std::string nameRight = GetActionNameForHand(info->action, HAND_RIGHT);
        XrVector2f left = EvalActionVector2f(nameLeft, &rt::g_leftController, recLeft);
        XrVector2f right = EvalActionVector2f(nameRight, &rt::g_rightController, recRight);
        bool useLeft = XrVector2f_Length(&left) >= XrVector2f_Length(&right);
        vec2State = useLeft ? left : right;
        recognized = recLeft || recRight;
        name = useLeft ? nameLeft : nameRight;
    } else {
        name = GetActionNameForHand(info->action, hand);
        vec2State = EvalActionVector2f(name, ControllerForHand(hand), recognized);
    }

    if (!recognized && verboseLogging) Logf("[SimXR] xrGetActionStateVector2f Unknown action: %s", name.c_str());
    state->currentState = vec2State;
    state->changedSinceLastSync = ChangedSinceLastSync(info, vec2State.x, vec2State.y);
    state->isActive = name == "unbound" ? XR_FALSE : XR_TRUE; // No source on the queried hand
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrSyncActions_runtime(XrSession, const XrActionsSyncInfo* info) {
    if (!info) return XR_ERROR_VALIDATION_FAILURE;

    rt::DrainPendingControllers();
    g_syncCount++;

    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrStringToPath_runtime(XrInstance, const char* pathString, XrPath* path) {
    if (!pathString || !path) return XR_ERROR_VALIDATION_FAILURE;
    // Simple hash as path ID
    size_t hash = 5381;
    for (const char* c = pathString; *c; ++c) {
        hash = ((hash << 5) + hash) + *c;
    }
    *path = (XrPath)hash;
    // Store path string for controller detection
    rt::g_pathStrings[*path] = pathString;
    Logf("[SimXR] xrStringToPath: %s -> %llu", pathString, (unsigned long long)*path);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrPathToString_runtime(XrInstance, XrPath path, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer) {
    if (!bufferCountOutput) return XR_ERROR_VALIDATION_FAILURE;
    auto it = rt::g_pathStrings.find(path);
    if (it == rt::g_pathStrings.end()) return XR_ERROR_PATH_INVALID;
    // Two-call idiom: the count includes the terminator, and a zero capacity only asks for it
    *bufferCountOutput = (uint32_t)it->second.size() + 1;
    if (bufferCapacityInput == 0) return XR_SUCCESS;
    if (!buffer || bufferCapacityInput < *bufferCountOutput) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buffer, it->second.c_str(), *bufferCountOutput);

    if (verboseLogging) Logf("[SimXR] xrPathToString: %llu -> %s", (unsigned long long)path, buffer);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetCurrentInteractionProfile_runtime(XrSession, XrPath topLevelUserPath, XrInteractionProfileState* interactionProfile) {
    if (!interactionProfile) return XR_ERROR_VALIDATION_FAILURE;
    interactionProfile->type = XR_TYPE_INTERACTION_PROFILE_STATE;
    // Nothing is frozen until the action sets are attached, so before that rank whatever
    // has been suggested so far rather than reporting an arbitrary one
    interactionProfile->interactionProfile =
        rt::g_activeProfile != XR_NULL_PATH ? rt::g_activeProfile : SelectInteractionProfile();
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrEnumerateBoundSourcesForAction_runtime(XrSession, const XrBoundSourcesForActionEnumerateInfo* info, uint32_t sourceCapacityInput, uint32_t* sourceCountOutput, XrPath* sources) {
    if (!info || !sourceCountOutput) return XR_ERROR_VALIDATION_FAILURE;
    // The attached profile's bindings, or every suggested one when it has none, since the input
    // lookups answer from other profiles too. Hand paths only: OpenComposite cuts each source
    // down to its /user/hand/<side> prefix and would crash on anything else.
    std::vector<XrPath> bound;
    auto bindIt = rt::g_actionBindings.find(info->action);
    for (int pass = 0; bindIt != rt::g_actionBindings.end() && pass < 2 && bound.empty(); ++pass) {
        for (const rt::ActionBinding& b : bindIt->second) {
            if (pass == 0 && b.profile != rt::g_activeProfile) continue;
            auto pathIt = rt::g_pathStrings.find(b.binding);
            if (pathIt == rt::g_pathStrings.end() || pathIt->second.rfind("/user/hand/", 0) != 0) continue;
            if (std::find(bound.begin(), bound.end(), b.binding) == bound.end()) bound.push_back(b.binding);
        }
    }
    *sourceCountOutput = (uint32_t)bound.size();
    if (sourceCapacityInput == 0 || !sources) return XR_SUCCESS;
    // Fill what fits rather than fail: OpenComposite aborts on any error from a fixed 20-entry array
    uint32_t n = std::min(sourceCapacityInput, (uint32_t)bound.size());
    std::copy(bound.begin(), bound.begin() + n, sources);
    *sourceCountOutput = n;
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetInputSourceLocalizedName_runtime(XrSession, const XrInputSourceLocalizedNameGetInfo* info, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer) {
    if (!info || !bufferCountOutput) return XR_ERROR_VALIDATION_FAILURE;
    auto pathIt = rt::g_pathStrings.find(info->sourcePath);
    if (pathIt == rt::g_pathStrings.end()) return XR_ERROR_PATH_INVALID;
    // Built from the source path, e.g. "Left Hand Index Controller Trigger", for games that show button prompts
    const std::string& path = pathIt->second;
    std::string name;
    auto append = [&](const std::string& part) {
        if (!part.empty()) name += (name.empty() ? "" : " ") + part;
    };
    if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT) {
        int hand = HandFromPathString(path);
        append(hand == HAND_LEFT ? "Left Hand" : hand == HAND_RIGHT ? "Right Hand" : "");
    }
    if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_INTERACTION_PROFILE_BIT) {
        auto profileIt = rt::g_pathStrings.find(rt::g_activeProfile);
        const std::string profile = profileIt != rt::g_pathStrings.end() ? profileIt->second : "";
        if (profile.find("/valve/index_controller") != std::string::npos) append("Index Controller");
        else if (profile.find("/oculus/touch_controller") != std::string::npos) append("Touch Controller");
        else if (profile.find("/microsoft/motion_controller") != std::string::npos) append("Mixed Reality Controller");
        else if (profile.find("/htc/vive_controller") != std::string::npos) append("Vive Controller");
        else append("Controller");
    }
    if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT) {
        size_t inputPos = path.find("/input/");
        if (inputPos != std::string::npos) {
            std::string component = path.substr(inputPos + 7);
            component = component.substr(0, component.find('/'));
            for (char& c : component) if (c == '_') c = ' ';
            if (!component.empty()) component[0] = (char)toupper(component[0]);
            append(component);
        }
    }

    // Two-call idiom: the count includes the terminator, and a zero capacity only asks for it
    *bufferCountOutput = (uint32_t)name.size() + 1;
    if (bufferCapacityInput == 0) return XR_SUCCESS;
    if (!buffer || bufferCapacityInput < *bufferCountOutput) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buffer, name.c_str(), *bufferCountOutput);
    if (verboseLogging) Logf("[SimXR] xrGetInputSourceLocalizedName: %s -> %s", path.c_str(), buffer);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrDestroySwapchain_runtime(XrSwapchain sc) {
    auto it = rt::g_swapchains.find(sc);
    if (it == rt::g_swapchains.end()) return XR_ERROR_HANDLE_INVALID;

    if (it->second.backend == rt::Swapchain::Backend::D3D12) {
        auto& s = rt::g_session;
        if (s.previewFence && s.previewFenceValue > 1)
            direct::waitForFence(s.previewFence.Get(), s.previewFenceValue - 1, s.previewFenceEvent, INFINITE);
    }
    if (!it->second.bridgeIds.empty()) {
        direct::sender.wait();
        if (it->second.readbackSize) direct::waitD3D12(rt::g_session.direct12, INFINITE);
        direct::release(it->second);
    }
    // For OpenGL swapchains, delete the textures
    if (it->second.backend == rt::Swapchain::Backend::OpenGL && !it->second.imagesGL.empty()) {
        // Make app's GL context current if available
        HGLRC prevRC = wglGetCurrentContext();
        HDC prevDC = wglGetCurrentDC();
        if (rt::g_session.glDC && rt::g_session.glRC) {
            wglMakeCurrent(rt::g_session.glDC, rt::g_session.glRC);
        }
        for (GLuint tex : it->second.imagesGL) {
            glDeleteTextures(1, &tex);
        }
        if (prevRC) wglMakeCurrent(prevDC, prevRC);
    }
    if (it->second.backend == rt::Swapchain::Backend::Vulkan) {
        if (rt::g_session.vkPreviewSwapchain) vkQueueWaitIdle(rt::g_session.vkQueue);
        direct::destroyVulkan(it->second);
    }

    rt::g_swapchains.erase(it);
    Logf("[SimXR] xrDestroySwapchain: sc=%llu", (unsigned long long)sc);
    return XR_SUCCESS;
}

// Missing functions Unity needs
static XrResult XRAPI_PTR xrResultToString_runtime(XrInstance, XrResult value, char buffer[XR_MAX_RESULT_STRING_SIZE]) {
    // Every code by name, so a game's own log says what failed rather than a bare XR_ERROR
    switch (value) {
#define WXR_ENUM_NAME(name, val) case name: snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, "%s", #name); return XR_SUCCESS;
        XR_LIST_ENUM_XrResult(WXR_ENUM_NAME)
#undef WXR_ENUM_NAME
        default: break;
    }
    snprintf(buffer, XR_MAX_RESULT_STRING_SIZE, value < 0 ? "XR_UNKNOWN_FAILURE_%d" : "XR_UNKNOWN_SUCCESS_%d", (int)value);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrStructureTypeToString_runtime(XrInstance, XrStructureType value, char buffer[XR_MAX_STRUCTURE_NAME_SIZE]) {
    switch (value) {
#define WXR_ENUM_NAME(name, val) case name: snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "%s", #name); return XR_SUCCESS;
        XR_LIST_ENUM_XrStructureType(WXR_ENUM_NAME)
#undef WXR_ENUM_NAME
        default: break;
    }
    snprintf(buffer, XR_MAX_STRUCTURE_NAME_SIZE, "XR_UNKNOWN_STRUCTURE_TYPE_%d", (int)value);
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetReferenceSpaceBoundsRect_runtime(XrSession, XrReferenceSpaceType type, XrExtent2Df* bounds) {
    if (!bounds) return XR_ERROR_VALIDATION_FAILURE;
    *bounds = {};
    if (type != XR_REFERENCE_SPACE_TYPE_STAGE) return XR_SPACE_BOUNDS_UNAVAILABLE;
    if (!udpReader) return XR_ERROR_HANDLE_INVALID;
    const auto display = udpReader->GetDisplay();
    if (!display.extended()) *bounds = {3, 3}; // Compatibility with old hosts without bounds
    else if (display.flags & WxrDisplay::Bounds) *bounds = {display.width, display.height};
    else return XR_SPACE_BOUNDS_UNAVAILABLE;
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrGetViewConfigurationProperties_runtime(XrInstance, XrSystemId, XrViewConfigurationType type,
                                                                   XrViewConfigurationProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->type = XR_TYPE_VIEW_CONFIGURATION_PROPERTIES;
    props->viewConfigurationType = type;
    props->fovMutable = XR_FALSE;
    Log("[SimXR] xrGetViewConfigurationProperties");
    return XR_SUCCESS;
}

static XrResult SendHaptic(const XrHapticActionInfo* info, const XrHapticVibration* pulse) {
    if (!info) return XR_ERROR_VALIDATION_FAILURE;
    if (!udpReader || !sendHaptics) return XR_SUCCESS;
    const auto hand = ResolveActionHand(info->action, info->subactionPath);
    const int mask = hand == HAND_LEFT ? 1 : hand == HAND_RIGHT ? 2 : 3;
    if (pulse && (!std::isfinite(pulse->amplitude) || !std::isfinite(pulse->frequency) ||
                  pulse->frequency < 0 || pulse->duration < XR_MIN_HAPTIC_DURATION))
        return XR_ERROR_VALIDATION_FAILURE;
    const bool stop = !pulse || pulse->duration == 0 || pulse->amplitude <= 0;
    if (udpReader->GetDisplay().extended()) {
        // Integer millionths preserve fractional values independent of the game's locale.
        const int amplitude = stop ? 0 : std::max(1, (int)std::lround(std::min(pulse->amplitude, 1.0f) * 1e6));
        const double hz = stop ? 0 : pulse->frequency * 1e6;
        if (hz >= (double)INT64_MAX) return XR_ERROR_VALIDATION_FAILURE;
        udpReader->SendData("H " + std::to_string(mask) + " " + std::to_string(amplitude) + " " +
            std::to_string(stop ? 0 : pulse->duration) + " " + std::to_string(std::llround(hz)));
    } else if (!stop) {
        udpReader->SendData(mask == 1 ? "1 0" : mask == 2 ? "0 1" : "1 1");
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_PTR xrApplyHapticFeedback_runtime(XrSession, const XrHapticActionInfo* info, const XrHapticBaseHeader* haptic) {
    if (!haptic || haptic->type != XR_TYPE_HAPTIC_VIBRATION) return XR_ERROR_VALIDATION_FAILURE;
    return SendHaptic(info, reinterpret_cast<const XrHapticVibration*>(haptic));
}

static XrResult XRAPI_PTR xrStopHapticFeedback_runtime(XrSession, const XrHapticActionInfo* info) {
    return SendHaptic(info, nullptr);
}

static XrResult XRAPI_PTR xrConvertWin32PerformanceCounterToTimeKHR_runtime(XrInstance,
        const LARGE_INTEGER* performanceCounter, XrTime* time) {
    if (!performanceCounter || !time) return XR_ERROR_VALIDATION_FAILURE;
    *time = ScaleTime(performanceCounter->QuadPart, ClockFrequency(), 1000000000);
    return *time < 0 ? XR_ERROR_TIME_INVALID : XR_SUCCESS;
}

static XrResult XRAPI_PTR xrConvertTimeToWin32PerformanceCounterKHR_runtime(XrInstance,
        XrTime time, LARGE_INTEGER* performanceCounter) {
    if (!performanceCounter) return XR_ERROR_VALIDATION_FAILURE;
    performanceCounter->QuadPart = ScaleTime(time, 1000000000, ClockFrequency());
    return performanceCounter->QuadPart < 0 ? XR_ERROR_TIME_INVALID : XR_SUCCESS;
}

// ----------------------------------------------

struct NameFn { const char* name; PFN_xrVoidFunction fn; };

static const NameFn kFnTable[] = {
    {"xrGetInstanceProcAddr", (PFN_xrVoidFunction)xrGetInstanceProcAddr_runtime},
    {"xrEnumerateApiLayerProperties", (PFN_xrVoidFunction)xrEnumerateApiLayerProperties_runtime},
    {"xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction)xrEnumerateInstanceExtensionProperties_runtime},
    {"xrCreateInstance", (PFN_xrVoidFunction)xrCreateInstance_runtime},
    {"xrDestroyInstance", (PFN_xrVoidFunction)xrDestroyInstance_runtime},
    {"xrGetInstanceProperties", (PFN_xrVoidFunction)xrGetInstanceProperties_runtime},
    {"xrGetSystem", (PFN_xrVoidFunction)xrGetSystem_runtime},
    {"xrGetSystemProperties", (PFN_xrVoidFunction)xrGetSystemProperties_runtime},
    {"xrEnumerateViewConfigurations", (PFN_xrVoidFunction)xrEnumerateViewConfigurations_runtime},
    {"xrEnumerateViewConfigurationViews", (PFN_xrVoidFunction)xrEnumerateViewConfigurationViews_runtime},
    {"xrEnumerateEnvironmentBlendModes", (PFN_xrVoidFunction)xrEnumerateEnvironmentBlendModes_runtime},
    {"xrCreateSession", (PFN_xrVoidFunction)xrCreateSession_runtime},
    {"xrDestroySession", (PFN_xrVoidFunction)xrDestroySession_runtime},
    {"xrEnumerateSwapchainFormats", (PFN_xrVoidFunction)xrEnumerateSwapchainFormats_runtime},
    {"xrCreateSwapchain", (PFN_xrVoidFunction)xrCreateSwapchain_runtime},
    {"xrDestroySwapchain", (PFN_xrVoidFunction)xrDestroySwapchain_runtime},
    {"xrEnumerateSwapchainImages", (PFN_xrVoidFunction)xrEnumerateSwapchainImages_runtime},
    {"xrAcquireSwapchainImage", (PFN_xrVoidFunction)xrAcquireSwapchainImage_runtime},
    {"xrWaitSwapchainImage", (PFN_xrVoidFunction)xrWaitSwapchainImage_runtime},
    {"xrReleaseSwapchainImage", (PFN_xrVoidFunction)xrReleaseSwapchainImage_runtime},
    {"xrBeginSession", (PFN_xrVoidFunction)xrBeginSession_runtime},
    {"xrEndSession", (PFN_xrVoidFunction)xrEndSession_runtime},
    {"xrWaitFrame", (PFN_xrVoidFunction)xrWaitFrame_runtime},
    {"xrBeginFrame", (PFN_xrVoidFunction)xrBeginFrame_runtime},
    {"xrEndFrame", (PFN_xrVoidFunction)xrEndFrame_runtime},
    {"xrPollEvent", (PFN_xrVoidFunction)xrPollEvent_runtime},
    {"xrLocateViews", (PFN_xrVoidFunction)xrLocateViews_runtime},
    {"xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction)xrGetD3D11GraphicsRequirementsKHR_runtime},
    {"xrGetD3D12GraphicsRequirementsKHR", (PFN_xrVoidFunction)xrGetD3D12GraphicsRequirementsKHR_runtime},
    {"xrGetOpenGLGraphicsRequirementsKHR", (PFN_xrVoidFunction)xrGetOpenGLGraphicsRequirementsKHR_runtime},
    {"xrRequestExitSession", (PFN_xrVoidFunction)xrRequestExitSession_runtime},
    // Space functions
    {"xrCreateReferenceSpace", (PFN_xrVoidFunction)xrCreateReferenceSpace_runtime},
    {"xrDestroySpace", (PFN_xrVoidFunction)xrDestroySpace_runtime},
    {"xrLocateSpace", (PFN_xrVoidFunction)xrLocateSpace_runtime},
    {"xrLocateSpaces", (PFN_xrVoidFunction)xrLocateSpaces_runtime},
    {"xrGetVisibilityMaskKHR", (PFN_xrVoidFunction)xrGetVisibilityMaskKHR_runtime},
    {"xrEnumerateReferenceSpaces", (PFN_xrVoidFunction)xrEnumerateReferenceSpaces_runtime},
    {"xrCreateActionSpace", (PFN_xrVoidFunction)xrCreateActionSpace_runtime},
    // Action functions
    {"xrCreateActionSet", (PFN_xrVoidFunction)xrCreateActionSet_runtime},
    {"xrDestroyActionSet", (PFN_xrVoidFunction)xrDestroyActionSet_runtime},
    {"xrCreateAction", (PFN_xrVoidFunction)xrCreateAction_runtime},
    {"xrDestroyAction", (PFN_xrVoidFunction)xrDestroyAction_runtime},
    {"xrSuggestInteractionProfileBindings", (PFN_xrVoidFunction)xrSuggestInteractionProfileBindings_runtime},
    {"xrAttachSessionActionSets", (PFN_xrVoidFunction)xrAttachSessionActionSets_runtime},
    {"xrGetActionStateBoolean", (PFN_xrVoidFunction)xrGetActionStateBoolean_runtime},
    {"xrGetActionStateFloat", (PFN_xrVoidFunction)xrGetActionStateFloat_runtime},
    {"xrGetActionStatePose", (PFN_xrVoidFunction)xrGetActionStatePose_runtime},
    {"xrGetActionStateVector2f", (PFN_xrVoidFunction)xrGetActionStateVector2f_runtime},
    {"xrSyncActions", (PFN_xrVoidFunction)xrSyncActions_runtime},
    // Path functions
    {"xrStringToPath", (PFN_xrVoidFunction)xrStringToPath_runtime},
    {"xrPathToString", (PFN_xrVoidFunction)xrPathToString_runtime},
    // Interaction functions
    {"xrGetCurrentInteractionProfile", (PFN_xrVoidFunction)xrGetCurrentInteractionProfile_runtime},
    {"xrEnumerateBoundSourcesForAction", (PFN_xrVoidFunction)xrEnumerateBoundSourcesForAction_runtime},
    {"xrGetInputSourceLocalizedName", (PFN_xrVoidFunction)xrGetInputSourceLocalizedName_runtime},
    // Utility functions
    {"xrResultToString", (PFN_xrVoidFunction)xrResultToString_runtime},
    {"xrStructureTypeToString", (PFN_xrVoidFunction)xrStructureTypeToString_runtime},
    {"xrGetReferenceSpaceBoundsRect", (PFN_xrVoidFunction)xrGetReferenceSpaceBoundsRect_runtime},
    {"xrGetViewConfigurationProperties", (PFN_xrVoidFunction)xrGetViewConfigurationProperties_runtime},
    // Haptic functions
    {"xrApplyHapticFeedback", (PFN_xrVoidFunction)xrApplyHapticFeedback_runtime},
    {"xrStopHapticFeedback", (PFN_xrVoidFunction)xrStopHapticFeedback_runtime},
    // Time conversion functions
    {"xrConvertWin32PerformanceCounterToTimeKHR", (PFN_xrVoidFunction)xrConvertWin32PerformanceCounterToTimeKHR_runtime},
    {"xrConvertTimeToWin32PerformanceCounterKHR", (PFN_xrVoidFunction)xrConvertTimeToWin32PerformanceCounterKHR_runtime},
    // Vulkan extension functions
    {"xrGetVulkanGraphicsRequirementsKHR",   (PFN_xrVoidFunction)xrGetVulkanGraphicsRequirementsKHR_runtime},
    {"xrGetVulkanGraphicsRequirements2KHR",  (PFN_xrVoidFunction)xrGetVulkanGraphicsRequirements2KHR_runtime},
    {"xrGetVulkanInstanceExtensionsKHR",     (PFN_xrVoidFunction)xrGetVulkanInstanceExtensionsKHR_runtime},
    {"xrGetVulkanDeviceExtensionsKHR",       (PFN_xrVoidFunction)xrGetVulkanDeviceExtensionsKHR_runtime},
    {"xrGetVulkanGraphicsDeviceKHR",         (PFN_xrVoidFunction)xrGetVulkanGraphicsDeviceKHR_runtime},
    {"xrCreateVulkanInstanceKHR",            (PFN_xrVoidFunction)xrCreateVulkanInstanceKHR_runtime},
    {"xrCreateVulkanDeviceKHR",              (PFN_xrVoidFunction)xrCreateVulkanDeviceKHR_runtime},
    {"xrGetVulkanGraphicsDevice2KHR",        (PFN_xrVoidFunction)xrGetVulkanGraphicsDevice2KHR_runtime},
};

static XrResult XRAPI_PTR xrGetInstanceProcAddr_runtime(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
    if (!name || !fn) {
        Logf("[SimXR] xrGetInstanceProcAddr: ERROR - name=%p, fn=%p", name, fn);
        return XR_ERROR_VALIDATION_FAILURE;
    }

    // Reduce logging verbosity for xrGetInstanceProcAddr
    static bool reduceLogging = false;
    static int callCount = 0;
    callCount++;

    for (auto& e : kFnTable) {
        if (strcmp(name, e.name) == 0) {
            *fn = e.fn;
            if (callCount < 100 || strstr(name, "D3D11") || strstr(name, "Create") || strstr(name, "Destroy")) {
                Logf("[SimXR] xrGetInstanceProcAddr: %s -> FOUND", name);
            }
            return XR_SUCCESS;
        }
    }

    if (callCount < 100 || strstr(name, "D3D11")) {
        Logf("[SimXR] xrGetInstanceProcAddr: %s -> NOT FOUND", name);
    }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
