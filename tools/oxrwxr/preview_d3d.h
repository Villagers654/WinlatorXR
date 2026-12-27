// SPDX-License-Identifier: GPL-3.0-or-later
// Fallback for hosts without the Direct receiver. Keep the two Direct3D
// backends on the same crop, eye visibility and panel ordering rules.
#pragma once
namespace preview {

struct Draw {
    rt::Swapchain* chain;
    uint32_t slice, blend;
    float x, y, width, height;
    float uv[4];
};

static bool shaders(ID3DBlob** vs, ID3DBlob** ps) {
    static const char program[] = R"(
        Texture2D image : register(t0);
        SamplerState linearSampler : register(s0);
        cbuffer Crop : register(b0) { float4 bounds; }
        struct Vertex { float4 position : SV_POSITION; float2 uv : TEXCOORD; };
        Vertex vertex(uint id : SV_VertexID) {
            Vertex v;
            v.uv = float2((id << 1) & 2, id & 2);
            v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
            return v;
        }
        float4 pixel(Vertex v) : SV_TARGET {
            return image.Sample(linearSampler, lerp(bounds.xy, bounds.zw, v.uv));
        }
    )";
    auto compile = [](const char* main, const char* profile, ID3DBlob** blob) {
        ComPtr<ID3DBlob> errors;
        HRESULT hr = D3DCompile(program, sizeof(program) - 1, nullptr, nullptr, nullptr, main,
                               profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob, &errors);
        if (FAILED(hr) && errors) Log(static_cast<const char*>(errors->GetBufferPointer()));
        return SUCCEEDED(hr);
    };
    return compile("vertex", "vs_5_0", vs) && compile("pixel", "ps_5_0", ps);
}

static uint32_t marker() {
    return 0xff000000u | (static_cast<uint32_t>(OpenXRFrameID.load()) & 255u);
}

// On some virtual displays the monitor mode has a zero refresh numerator.
// A DXGI Present in this mode can fault inside DXVK. Use the same compositor
// and deliver only its final RGBA8 target to the window through GDI.
static bool showPixels(rt::Session& s, const void* rgba, uint32_t pitch) {
    RECT client{};
    if (!rgba || pitch % 4 || pitch / 4 < s.previewWidth || !GetClientRect(s.hwnd, &client))
        return false;
    HDC dc = GetDC(s.hwnd);
    if (!dc) return false;
    struct { BITMAPINFOHEADER header; DWORD red, green, blue; } bits{};
    bits.header.biSize = sizeof(bits.header);
    bits.header.biWidth = static_cast<LONG>(pitch / 4);
    bits.header.biHeight = -static_cast<LONG>(s.previewHeight);
    bits.header.biPlanes = 1;
    bits.header.biBitCount = 32;
    bits.header.biCompression = BI_BITFIELDS;
    bits.red = 0xff;
    bits.green = 0xff00;
    bits.blue = 0xff0000;
    const int lines = StretchDIBits(dc, 0, 0, client.right, client.bottom, 0, 0,
                                    s.previewWidth, s.previewHeight, rgba,
                                    reinterpret_cast<const BITMAPINFO*>(&bits), DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(s.hwnd, dc);
    return lines > 0;
}

#include "preview_d3d11.h"
#include "preview_d3d12.h"

static bool source(const XrSwapchainSubImage& image, Draw& draw) {
    auto it = rt::g_swapchains.find(image.swapchain);
    if (it == rt::g_swapchains.end()) return false;
    auto& chain = it->second;
    if (chain.lastReleased >= chain.imageCount || image.imageArrayIndex >= chain.arraySize) return false;
    const auto& rect = image.imageRect;
    int x = rect.offset.x, y = rect.offset.y;
    int64_t width = std::abs(static_cast<int64_t>(rect.extent.width));
    int64_t height = std::abs(static_cast<int64_t>(rect.extent.height));
    if (!width || !height) {
        x = y = 0;
        width = chain.width;
        height = chain.height;
    }
    if (x < 0 || y < 0 || x + width > chain.width || y + height > chain.height) return false;
    draw = {&chain, image.imageArrayIndex, 0, 0, 0, float(width), float(height),
            {float(x) / chain.width, float(y) / chain.height,
             float(x + width) / chain.width, float(y + height) / chain.height}};
    if (rect.extent.width < 0) std::swap(draw.uv[0], draw.uv[2]);
    if (rect.extent.height < 0) std::swap(draw.uv[1], draw.uv[3]);
    return true;
}

static bool render(rt::Session& s, const XrFrameEndInfo& info) {
    std::vector<Draw> draws;
    const uint32_t eyes = monoRendering ? 1u : 2u;
    float width = 0, height = 0;
    for (uint32_t i = 0; i < info.layerCount; ++i) {
        const auto* base = info.layers[i];
        if (!base || base->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
        if (!p.views || !p.viewCount) return false;
        for (uint32_t eye = 0; eye < eyes; ++eye) {
            if (eye && disableRightEye) break;
            Draw draw{};
            if (!source(p.views[std::min(eye, p.viewCount - 1)].subImage, draw)) return false;
            if (!width) {
                width = draw.width;
                height = draw.height;
            }
            draw.x = width * eye;
            draw.width = width;
            draw.height = height;
            draws.push_back(draw);
        }
    }

    for (uint32_t i = 0; !disable2DLayer && i < info.layerCount; ++i) {
        const auto* base = info.layers[i];
        if (!base) continue;
        Draw d{};
        float aspect;
        XrEyeVisibility visible;
        if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto& q = *reinterpret_cast<const XrCompositionLayerQuad*>(base);
            if (!source(q.subImage, d)) continue;
            aspect = q.size.height > 0 ? q.size.width / q.size.height : 0;
            visible = q.eyeVisibility;
        } else if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            const auto& c = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
            if (!source(c.subImage, d)) continue;
            aspect = c.aspectRatio;
            visible = c.eyeVisibility;
        } else continue;
        if (!(aspect > 0) || !std::isfinite(aspect)) aspect = d.width / d.height;
        if (!width) {
            width = d.width;
            height = d.height;
        }
        d.blend = !(base->layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0 :
                  (base->layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) ? 2 : 1;
        d.width = std::min(width * 0.5f, height * aspect);
        d.height = d.width / aspect;
        d.y = (height - d.height) * 0.5f;
        for (uint32_t eye = 0; eye < eyes; ++eye) {
            if ((!eye && visible == XR_EYE_VISIBILITY_RIGHT) ||
                (eye && (visible == XR_EYE_VISIBILITY_LEFT || disableRightEye))) continue;
            d.x = eye * width + (width - d.width) * 0.5f;
            draws.push_back(d);
        }
    }
    if (draws.empty()) return false;
    ensurePreviewSized(s, UINT(width) * eyes, UINT(height), DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!s.hwnd) return false;
    MSG message;
    while (PeekMessageW(&message, s.hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return s.usesD3D12 ? draw12(s, draws, s.previewGdi) : draw11(s, draws, s.previewGdi);
}

} // namespace preview
