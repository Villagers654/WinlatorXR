// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Some virtual X displays report a refresh rate of zero. DXVK 2.6.2 divides
// by that rate while updating statistics even on Present(0). Only on these
// displays, paint the completed preview with GDI. Direct bypasses both paths.
static bool needsBitmapPreview(HWND hwnd) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    return GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &monitor) &&
           EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && !mode.dmDisplayFrequency;
}

static HRESULT paintPreview(rt::Session& s, const void* pixels, UINT pitch) {
    RECT rect{};
    if (!GetClientRect(s.hwnd, &rect)) return E_FAIL;
    HDC dc = GetDC(s.hwnd);
    if (!dc) return E_FAIL;
    BITMAPV4HEADER bitmap{};
    bitmap.bV4Size = sizeof(bitmap);
    bitmap.bV4Width = pitch / 4;
    bitmap.bV4Height = -static_cast<LONG>(s.previewHeight);
    bitmap.bV4Planes = 1;
    bitmap.bV4BitCount = 32;
    bitmap.bV4V4Compression = BI_BITFIELDS;
    bitmap.bV4RedMask = 0xff;
    bitmap.bV4GreenMask = 0xff00;
    bitmap.bV4BlueMask = 0xff0000;
    int rows = StretchDIBits(dc, 0, 0, rect.right, rect.bottom, 0, 0, s.previewWidth, s.previewHeight,
                             pixels, reinterpret_cast<BITMAPINFO*>(&bitmap), DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(s.hwnd, dc);
    return rows > 0 ? S_OK : E_FAIL;
}

static HRESULT presentPreview11(rt::Session& s) {
    // The marker belongs on the RGBA preview, never on the game image.
    uint32_t marker[100];
    std::fill_n(marker, 100, 0xff000000u | (OpenXRFrameID & 255));
    D3D11_BOX box{0, 0, 0, std::min(s.previewWidth, 10u), std::min(s.previewHeight, 10u), 1};
    s.d3d11Context->OMSetRenderTargets(0, nullptr, nullptr);
    s.d3d11Context->UpdateSubresource(s.previewTarget.Get(), 0, &box, marker, 10 * sizeof(uint32_t), 0);

    if (!s.bitmapPreview) return s.previewSwapchain->Present(0, 0);
    auto& backbuffer = s.previewTarget;
    if (!s.previewReadback) {
        D3D11_TEXTURE2D_DESC desc;
        backbuffer->GetDesc(&desc);
        desc.BindFlags = desc.MiscFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(s.d3d11Device->CreateTexture2D(&desc, nullptr, &s.previewReadback))) return E_FAIL;
    }
    s.d3d11Context->CopyResource(s.previewReadback.Get(), backbuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(s.d3d11Context->Map(s.previewReadback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return E_FAIL;
    HRESULT result = paintPreview(s, mapped.pData, mapped.RowPitch);
    s.d3d11Context->Unmap(s.previewReadback.Get(), 0);
    return result;
}

static void presentPreview12(rt::Session& s) {
    if (!s.bitmapPreview) {
        s.previewSwapchain12->Present(0, 0);
        return;
    }
    const DWORD timeout = s.previewFenceValue == 2 ? direct::FirstTransferTimeoutMs : direct::FrameTimeoutMs;
    if (!s.previewCopy12 || !s.previewReadback12 || !s.previewFenceValue ||
        !direct::waitForFence(s.previewFence.Get(), s.previewFenceValue - 1, s.previewFenceEvent, timeout)) return;
    auto& copy = *s.previewCopy12;
    void* pixels;
    if (SUCCEEDED(s.previewReadback12->Map(0, nullptr, &pixels))) {
        paintPreview(s, pixels, copy.footprint[0].Footprint.RowPitch);
        D3D12_RANGE noWrites{};
        s.previewReadback12->Unmap(0, &noWrites);
    }
}

static bool setupPreview12(rt::Session& s, UINT buffers);

static rt::BlitConstants previewUV(XrRect2Di r, UINT width, UINT height) {
    if (!r.extent.width || !r.extent.height) return {0, 0, 1, 1};
    auto bounds = [](int32_t start, int32_t extent, UINT size, float& a, float& b) {
        // Inverted bounds can be expressed as (height,-height) or (0,-height).
        auto delta = std::clamp<int64_t>(extent, -int64_t(size), size);
        auto origin = std::clamp<int64_t>(start, std::max<int64_t>(0, -delta),
                                          size - std::max<int64_t>(0, delta));
        a = float(origin) / size;
        b = float(origin + delta) / size;
    };
    rt::BlitConstants uv;
    bounds(r.offset.x, r.extent.width, width, uv.uvMinX, uv.uvMaxX);
    bounds(r.offset.y, r.extent.height, height, uv.uvMinY, uv.uvMaxY);
    return uv;
}
