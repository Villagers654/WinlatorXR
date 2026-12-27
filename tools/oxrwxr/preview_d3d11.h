// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside namespace preview after Draw and the shared shader helpers.
#pragma once

struct Pipeline11 {
    ID3D11Device* device = nullptr; // Held by the deferred context.
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> uv;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend[3];
    ComPtr<ID3D11Texture2D> flat, offscreen, readback;
};

static Pipeline11 pipeline11;

static void reset11() {
    pipeline11 = Pipeline11{};
}

static bool init11(ID3D11Device* device) {
    auto& p = pipeline11;
    if (p.device == device) return true;
    reset11();
    ComPtr<ID3DBlob> vs, ps;
    if (FAILED(device->CreateDeferredContext(0, p.context.GetAddressOf())) ||
        !shaders(vs.GetAddressOf(), ps.GetAddressOf()) || !vs || !ps ||
        FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, p.vs.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, p.ps.GetAddressOf())))
        return false;

    D3D11_BUFFER_DESC constants{};
    constants.ByteWidth = sizeof(float) * 4;
    constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    if (FAILED(device->CreateBuffer(&constants, nullptr, p.uv.GetAddressOf())) ||
        FAILED(device->CreateSamplerState(&sampler, p.sampler.GetAddressOf())) ||
        FAILED(device->CreateRasterizerState(&raster, p.raster.GetAddressOf()))) return false;

    for (unsigned i = 0; i < 3; ++i) {
        D3D11_BLEND_DESC desc{};
        auto& target = desc.RenderTarget[0];
        target.BlendEnable = i != 0;
        target.SrcBlend = i == 2 ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_ONE;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ONE;
        target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        // The desktop image stays opaque even when a projection ignores its source alpha.
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                       D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(device->CreateBlendState(&desc, p.blend[i].GetAddressOf()))) return false;
    }
    p.device = device;
    return true;
}

// Each slot has one purpose. Reuse its storage until the image shape changes.
static bool texture11(ComPtr<ID3D11Texture2D>& texture, UINT width, UINT height,
                      DXGI_FORMAT format, UINT bind) {
    D3D11_TEXTURE2D_DESC desc{};
    if (texture) {
        texture->GetDesc(&desc);
        if (desc.Width == width && desc.Height == height && desc.Format == format) return true;
        texture.Reset();
    }
    desc.Width = width;
    desc.Height = height;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = format;
    desc.BindFlags = bind;
    desc.Usage = bind ? D3D11_USAGE_DEFAULT : D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = bind ? 0 : D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(pipeline11.device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()));
}

static bool sample11(const Draw& draw, DXGI_FORMAT format, ID3D11ShaderResourceView** view) {
    auto& p = pipeline11;
    const auto& chain = *draw.chain;
    if (chain.lastReleased >= chain.images.size() || !chain.images[chain.lastReleased]) return false;
    ID3D11Texture2D* source = chain.images[chain.lastReleased].Get();
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (draw.slice >= desc.ArraySize) return false;

    // The shader reads Texture2D. A view of a single slice of a Texture2DArray
    // is still a Texture2DArray, so flatten that subresource on the GPU first.
    if (desc.ArraySize != 1 || desc.SampleDesc.Count > 1 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (!texture11(p.flat, desc.Width, desc.Height, format, D3D11_BIND_SHADER_RESOURCE)) return false;
        UINT sub = D3D11CalcSubresource(0, draw.slice, desc.MipLevels);
        if (desc.SampleDesc.Count > 1)
            p.context->ResolveSubresource(p.flat.Get(), 0, source, sub, format);
        else
            p.context->CopySubresourceRegion(p.flat.Get(), 0, 0, 0, 0, source, sub, nullptr);
        source = p.flat.Get();
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    return SUCCEEDED(p.device->CreateShaderResourceView(source, &srv, view));
}

static bool compose11(const std::vector<Draw>& draws, ID3D11Texture2D* target, UINT width, UINT height) {
    auto& p = pipeline11;
    auto* ctx = p.context.Get();
    ComPtr<ID3D11RenderTargetView> views[2];
    D3D11_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(p.device->CreateRenderTargetView(target, &rtv, views[0].GetAddressOf()))) return false;
    const float black[] = {0, 0, 0, 1};
    ctx->ClearRenderTargetView(views[0].Get(), black);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(p.raster.Get());
    ctx->VSSetShader(p.vs.Get(), nullptr, 0);
    ctx->PSSetShader(p.ps.Get(), nullptr, 0);
    ctx->PSSetSamplers(0, 1, p.sampler.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, p.uv.GetAddressOf());

    for (const Draw& d : draws) {
        if (!d.chain || d.blend >= 3) return false;
        // Clip the destination, retaining the sign of both UV spans (flipped images).
        float left = (std::max)(d.x, 0.0f), top = (std::max)(d.y, 0.0f);
        float right = (std::min)(d.x + d.width, float(width));
        float bottom = (std::min)(d.y + d.height, float(height));
        if (!(right > left && bottom > top)) continue;
        float du = (d.uv[2] - d.uv[0]) / d.width;
        float dv = (d.uv[3] - d.uv[1]) / d.height;
        float uv[] = {d.uv[0] + du * (left - d.x), d.uv[1] + dv * (top - d.y),
                      d.uv[0] + du * (right - d.x), d.uv[1] + dv * (bottom - d.y)};
        D3D11_VIEWPORT viewport{left, top, right - left, bottom - top, 0, 1};
        DXGI_FORMAT format = direct::typed(d.chain->format);
        ComPtr<ID3D11ShaderResourceView> source;
        if (!sample11(d, format, source.GetAddressOf())) return false;

        // SRGB samples and floating-point colors are in linear light. Encode
        // those on output while leaving ordinary UNORM bytes unchanged.
        bool srgb = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                    format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                    format == DXGI_FORMAT_R32G32B32A32_FLOAT;
        if (srgb && !views[1]) {
            rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (FAILED(p.device->CreateRenderTargetView(target, &rtv, views[1].GetAddressOf()))) return false;
        }
        ctx->OMSetRenderTargets(1, views[srgb].GetAddressOf(), nullptr);
        ctx->OMSetBlendState(p.blend[d.blend].Get(), nullptr, 0xffffffff);
        ctx->RSSetViewports(1, &viewport);
        ctx->UpdateSubresource(p.uv.Get(), 0, nullptr, uv, 0, 0);
        ctx->PSSetShaderResources(0, 1, source.GetAddressOf());
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* unbound = nullptr;
        ctx->PSSetShaderResources(0, 1, &unbound);
    }
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    uint32_t sync = marker();
    if (sync && width >= 2 && height >= 2) {
        const uint32_t pixels[] = {sync, sync, sync, sync};
        D3D11_BOX box{0, 0, 0, 2, 2, 1};
        ctx->UpdateSubresource(target, 0, &box, pixels, 2 * sizeof(sync), 0);
    }
    return true;
}

static bool draw11(rt::Session& s, const std::vector<Draw>& draws, bool gdi) {
    if (!s.d3d11Device || !s.d3d11Context || !s.previewWidth || !s.previewHeight ||
        (!gdi && !s.previewSwapchain) || !init11(s.d3d11Device.Get())) return false;
    auto& p = pipeline11;
    ComPtr<ID3D11Texture2D> target;
    if (gdi) {
        // Zero-Hz Wine displays must avoid DXGI presentation entirely.
        if (!texture11(p.offscreen, s.previewWidth, s.previewHeight, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET) ||
            !texture11(p.readback, s.previewWidth, s.previewHeight, DXGI_FORMAT_R8G8B8A8_UNORM, 0)) return false;
        target = p.offscreen;
    } else if (FAILED(s.previewSwapchain->GetBuffer(0, IID_PPV_ARGS(target.GetAddressOf())))) {
        return false;
    }

    // Record without disturbing the game, including on errors. Finishing the
    // list also drops all deferred bindings before a resize or the next frame.
    bool ok = compose11(draws, target.Get(), s.previewWidth, s.previewHeight);
    if (ok && gdi) p.context->CopyResource(p.readback.Get(), target.Get());
    ComPtr<ID3D11CommandList> commands;
    if (FAILED(p.context->FinishCommandList(FALSE, commands.GetAddressOf()))) {
        reset11();
        return false;
    }
    if (!ok) return false;
    s.d3d11Context->ExecuteCommandList(commands.Get(), TRUE);
    if (!gdi) return SUCCEEDED(s.previewSwapchain->Present(0, 0));

    D3D11_MAPPED_SUBRESOURCE pixels{};
    if (FAILED(s.d3d11Context->Map(p.readback.Get(), 0, D3D11_MAP_READ, 0, &pixels))) return false;
    bool shown = showPixels(s, pixels.pData, pixels.RowPitch);
    s.d3d11Context->Unmap(p.readback.Get(), 0);
    return shown;
}
