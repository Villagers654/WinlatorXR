#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_VULKAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <wrl/client.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <vector>
#include <map>
#include <algorithm>
#include "wxr_bridge.h"
using Microsoft::WRL::ComPtr;

static void check(bool ok, const char* what) {
    if (!ok) { fprintf(stderr, "FAIL %s\n", what); fflush(stderr); ExitProcess(1); }
}
#define FAIL_CALL(expr, cond) do { auto status = (expr); if (!(cond)) { \
    fprintf(stderr, "%s returned %#x at line %d\n", #expr, (unsigned)status, __LINE__); check(false, #expr); } } while (0)
#define OK(expr) FAIL_CALL(expr, status == XR_SUCCESS)
#define WIN(expr) FAIL_CALL(expr, SUCCEEDED(status))

#define API(X) X(DestroyInstance) X(GetSystem) X(EnumerateViewConfigurationViews) \
    X(PollEvent) X(CreateSession) X(BeginSession) X(EndSession) X(DestroySession) \
    X(CreateReferenceSpace) X(GetReferenceSpaceBoundsRect) X(LocateSpace) X(LocateViews) X(DestroySpace) \
    X(WaitFrame) X(BeginFrame) X(EndFrame) X(EnumerateSwapchainFormats) X(CreateSwapchain) \
    X(EnumerateSwapchainImages) X(AcquireSwapchainImage) X(WaitSwapchainImage) \
    X(ReleaseSwapchainImage) X(DestroySwapchain) X(GetD3D11GraphicsRequirementsKHR) \
    X(GetD3D12GraphicsRequirementsKHR) X(CreateActionSet) X(CreateAction) X(StringToPath) \
    X(ApplyHapticFeedback) X(StopHapticFeedback) X(RequestExitSession)
#define DECLARE(name) static PFN_xr##name xr##name;
API(DECLARE)
static PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr;
static XrInstance instance;
static XrSystemId systemId;

static void openGuest(const char* path, const char* extension) {
    HMODULE lib = LoadLibraryA(path);
    if (!lib) fprintf(stderr, "LoadLibrary %s error %lu\n", path, GetLastError());
    check(lib != nullptr, "guest DLL");
    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        GetProcAddress(lib, "xrNegotiateLoaderRuntimeInterface"));
    check(negotiate != nullptr, "OpenXR loader negotiation");
    XrNegotiateLoaderInfo loader{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO,
        XR_LOADER_INFO_STRUCT_VERSION, sizeof(loader), 1, 1, XR_API_VERSION_1_0, XR_CURRENT_API_VERSION};
    XrNegotiateRuntimeRequest request{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST,
        XR_RUNTIME_INFO_STRUCT_VERSION, sizeof(request)};
    OK(negotiate(&loader, &request));
    xrGetInstanceProcAddr = request.getInstanceProcAddr;
    PFN_xrCreateInstance create;
    OK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&create));
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy(ci.applicationInfo.applicationName, "Transport test");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = &extension;
    OK(create(&ci, &instance));
    // Some extensions are only available when selected.
#define LOAD(name) xrGetInstanceProcAddr(instance, "xr" #name, (PFN_xrVoidFunction*)&xr##name);
    API(LOAD)
#undef LOAD
    XrSystemGetInfo sys{XR_TYPE_SYSTEM_GET_INFO};
    sys.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    OK(xrGetSystem(instance, &sys, &systemId));
}
