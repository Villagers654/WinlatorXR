#include "xr.h"
#include "receive.h"
#include "d3d.h"
#include "vk.h"

static XrSession session;
static XrSpace space;
static bool useVk;
static const int w = 61, h = 59;
struct Chain {
    XrSwapchain handle{};
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    Chain(int64_t format, int samples, bool panel = false) {
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = format; ci.sampleCount = samples;
        ci.width = w; ci.height = h;
        ci.faceCount = 1; ci.arraySize = panel ? 1 : 2;
        ci.mipCount = panel ? 2 : 1;
        if (panel) ci.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
        OK(xrCreateSwapchain(session, &ci, &handle));
    }
    void fill(uint32_t left, uint32_t right = 0) {
        uint32_t i;
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        check(xrWaitSwapchainImage(handle, &wait) == XR_ERROR_CALL_ORDER_INVALID, "wait before acquire");
        OK(xrAcquireSwapchainImage(handle, nullptr, &i));
        check(xrReleaseSwapchainImage(handle, nullptr) == XR_ERROR_CALL_ORDER_INVALID, "release before wait");
        OK(xrWaitSwapchainImage(handle, &wait));
        if (useVk) paintVk(handle, i, ci, left, right);
        else paintD3D(handle, i, ci, left, right);
        OK(xrReleaseSwapchainImage(handle, nullptr));
        if (ci.createFlags) check(xrAcquireSwapchainImage(handle, nullptr, &i) == XR_ERROR_CALL_ORDER_INVALID, "static reacquire");
    }
    ~Chain() { OK(xrDestroySwapchain(handle)); }
};
static XrFrameState state{XR_TYPE_FRAME_STATE};
static XrView eyes[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
static void begin() {
    for (int retry = 0; ; ++retry) {
    XrTime prev = state.predictedDisplayTime;
    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameBeginInfo start{XR_TYPE_FRAME_BEGIN_INFO};
    OK(xrWaitFrame(session, &wait, &state));
    if (retry >= 30 || state.predictedDisplayTime <= prev || state.predictedDisplayPeriod != 11111111)
        fprintf(stderr, "time %lld previous %lld period %lld render %u\n", state.predictedDisplayTime, prev, state.predictedDisplayPeriod, state.shouldRender);
    check(retry < 30 && state.predictedDisplayTime > prev && state.predictedDisplayPeriod == 11111111, "90 Hz display timing");
    OK(xrBeginFrame(session, &start));
    if (state.shouldRender) break;
    XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};
    empty.displayTime = state.predictedDisplayTime;
    empty.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    OK(xrEndFrame(session, &empty));
    }
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.displayTime = state.predictedDisplayTime;
    li.space = space;
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    uint32_t count;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    OK(xrLocateViews(session, &li, &vs, 2, &count, eyes));
    check(count == 2 && fabsf(eyes[0].fov.angleLeft + .90f) < .001f && fabsf(eyes[1].fov.angleLeft + .76f) < .001f &&
          fabsf(eyes[1].pose.position.x - eyes[0].pose.position.x - .064f) < .0001f, "asymmetric optics");
    XrExtent2Df bounds;
    OK(xrGetReferenceSpaceBoundsRect(session, XR_REFERENCE_SPACE_TYPE_STAGE, &bounds));
    check(bounds.width == 2.5f && bounds.height == 2, "stage dimensions");
}
static void end(Chain* stereo, Chain* a = nullptr, Chain* b = nullptr, bool swap = false) {
    XrFrameEndInfo fi{XR_TYPE_FRAME_END_INFO};
    fi.displayTime = state.predictedDisplayTime;
    fi.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    const XrCompositionLayerBaseHeader* layers[3];
    fi.layers = layers;
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView views[2]{};
    if (stereo) {
        proj.space = space;
        proj.viewCount = 2;
        proj.views = views;
        for (unsigned i = 0; i < 2; ++i) {
            views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[i].pose = eyes[i].pose;
            views[i].fov = eyes[i].fov;
            views[i].subImage = {stereo->handle, {{0,0},{w,h}}, swap ? 1-i : i};
        }
        layers[fi.layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
    }
    XrCompositionLayerQuad quads[2]{};
    if (a) for (unsigned i = 0; i < (b ? 2u : 1u); ++i) {
        auto& q = quads[i];
        q.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.space = space;
        q.subImage = {(i ? b : a)->handle, {{1,2},{w-2,h-3}},0};
        q.pose.orientation.w = 1;
        q.pose.position.z = -1.5f;
        q.size = {1,1};
        layers[fi.layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
    }
    OK(xrEndFrame(session, &fi));
}
static void inspectPreview() {
    HWND win = FindWindowW(L"OpenXR Simulator", nullptr);
    check(win && IsWindowVisible(win), "visible preview");
    RECT r;
    GetClientRect(win, &r);
    COLORREF left = 0, right = 0;
    for (int i = 0; i < 40; ++i) {
        HDC dc = GetDC(win);
        left = GetPixel(dc, r.right/4, r.bottom/2);
        right = GetPixel(dc, 3*r.right/4, r.bottom/2);
        ReleaseDC(win, dc);
        if (left == RGB(255,0,0) && right == RGB(0,255,0)) break;
        Sleep(25);
    }
    printf("preview %ldx%ld pixels %08lx %08lx\n", r.right, r.bottom, left, right);
    check(left == RGB(255,0,0) && right == RGB(0,255,0), "preview stereo");
}
static void exercise(bool preview, bool outage) {
    int dx[] = {28,29,87,91,10,24};
    int vk[] = {VK_FORMAT_R8G8B8A8_UNORM,VK_FORMAT_R8G8B8A8_SRGB,VK_FORMAT_B8G8R8A8_UNORM,
                VK_FORMAT_B8G8R8A8_SRGB,VK_FORMAT_R16G16B16A16_SFLOAT,VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    auto* formats = useVk ? vk : dx;
    if (preview || outage) {
        Chain stereo(formats[0], 1);
        connected = false;
        for (int i = 0; i < 6; ++i) {
            if (outage && i == 1) Sleep(2050);
            begin(); stereo.fill(RED,GREEN); end(&stereo);
            if (outage) expectFrame(RED,GREEN);
        }
        inspectPreview();
        connected = true;
        if (outage) for (int i = 0; i < 5; ++i) {
            begin(); stereo.fill(GREEN,RED); end(&stereo); expectFrame(GREEN,RED);
        }
        if (preview) check(!frames && !uploads && slots.empty(), "Direct disabled");
        return;
    }
    for (int samples : {1,4}) for (int k = 0; k < 6; ++k) {
        printf("format=%d samples=%d\n", formats[k], samples);
        Chain stereo(formats[k], samples);
        Chain p(formats[0], 1, true), q(formats[0], 1, true);
        p.fill(BLUE); q.fill(YELLOW);
        begin(); end(nullptr, &p, &q); expectFrame(0,0,2);
        unsigned before = uploads;
        for (unsigned i = 0; i < 9; ++i) {
            begin();
            auto l = (i&1) ? RED : GREEN;
            auto r = (i&1) ? GREEN : RED;
            stereo.fill(l,r);
            if (i&2) std::swap(l,r);
            end(&stereo, i&1 ? &p : &q, i&1 ? &q : &p, i&2);
            expectFrame(l,r,2);
            for (int n = 0; n < 2; ++n) {
                const auto& z = last.quads[n];
                check(received(z.id,z.layer) == ((n ^ (i&1)) ? BLUE : YELLOW), "ordered panel pixels");
                check(z.rect[0] == 1 && z.rect[1] == 2 && z.rect[2] == w-2 && z.rect[3] == h-3, "projection crop");
            }
        }
        check(uploads == before+18, "unchanged static layers should not upload again");
    }
    for (int i = 0; i < 80; ++i) {
        Chain t(formats[0], 1, true);
        t.fill(GREEN);
        begin(); end(nullptr,&t); expectFrame(0,0,1);
        check(received(last.quads[0].id,0) == GREEN, "slot reuse");
    }
}
int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    check(argc >= 2, "API argument");
    int api = atoi(argv[1]);
    useVk = !api;
    bool second = !strcmp(argv[1],"vk2");
    bool preview = argc > 2 && !strcmp(argv[2],"preview");
    bool outage = argc > 2 && !strcmp(argv[2],"outage");
    refuseGpu = argc > 2 && !strcmp(argv[2],"probe");
    printf("Starting %u-bit %s %s\n",unsigned(8*sizeof(void*)),argv[1], argc>2?argv[2]:"upload");
    openGuest(sizeof(void*)==4 ? "openxr_wxr32.dll" : "openxr_wxr.dll",
              useVk ? (second ? XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME : XR_KHR_VULKAN_ENABLE_EXTENSION_NAME)
                    : (api == 11 ? XR_KHR_D3D11_ENABLE_EXTENSION_NAME : XR_KHR_D3D12_ENABLE_EXTENSION_NAME));
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.systemId = systemId;
    ci.next = useVk ? startVk(second) : startD3D(api);
    OK(xrCreateSession(instance, &ci, &session));
    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    OK(xrBeginSession(session, &bi));
    XrReferenceSpaceCreateInfo si{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    si.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    si.poseInReferenceSpace.orientation.w = 1;
    OK(xrCreateReferenceSpace(session, &si, &space));
    exercise(preview, outage);
    check(slots.empty(), "no outstanding imports");
    OK(xrDestroySpace(space));
    OK(xrEndSession(session));
    OK(xrDestroySession(session));
    OK(xrDestroyInstance(instance));
    if (useVk) finishVk();
    printf("PASS %u-bit %s frames=%u checked=%u uploads=%u pixels=%llu slots=%u\n",
           unsigned(sizeof(void*)*8),argv[1],frames,checks,uploads,(unsigned long long)pixels,nextId);
    return 0;
}
