// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside namespace preview after Draw, shaders, showPixels and marker.
#pragma once

struct Input12 {
    ComPtr<ID3D12Resource> image, texture;
    UINT subresource = 0;
    D3D12_RESOURCE_STATES released{}, destination{};
    DXGI_FORMAT format{};
};

static struct Preview12 {
    direct::Queue12 work;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3DBlob> vs, ps;
    ComPtr<ID3D12PipelineState> blend[3];
    ComPtr<ID3D12DescriptorHeap> rtv, srv;
    UINT capacity = 0, stride = 0;
    std::vector<Input12> inputs;
    ComPtr<ID3D12Resource> target, readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    DWORD waitBudget = 0;
    bool first = true, usedResolve = false;
} p12;

static void reset12() {
    if (p12.work.drain()) p12 = {};
}

static bool init12(ID3D12Device* device) {
    // Only D3D12 sessions need the serializer. Loading the runtime on a
    // D3D11-only installation must not depend on d3d12.dll being available.
    HMODULE module = GetModuleHandleW(L"d3d12.dll");
    if (!module) return false;
    auto serialize = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(module, "D3D12SerializeRootSignature"));
    if (!serialize || !shaders(&p12.vs, &p12.ps)) return false;

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 4}; // b0: signed UV endpoints
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> blob;
    if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = 1;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&p12.rtv)))) return false;
    p12.stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&p12.root)));
}

static bool pipeline12(ID3D12Device* device, UINT blend) {
    if (blend > 2) return false;
    if (p12.blend[blend]) return true;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = p12.root.Get();
    desc.VS = {p12.vs->GetBufferPointer(), p12.vs->GetBufferSize()};
    desc.PS = {p12.ps->GetBufferPointer(), p12.ps->GetBufferSize()};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    auto& rt = desc.BlendState.RenderTarget[0];
    rt.BlendEnable = blend != 0;
    rt.SrcBlend = blend == 2 ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&p12.blend[blend])));
}

static bool target12(rt::Session& s, bool gdi) {
    if (!gdi) {
        p12.readback.Reset();
        p12.target.Reset();
        return s.previewSwapchain12 && SUCCEEDED(s.previewSwapchain12->GetBuffer(
            s.previewSwapchain12->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&p12.target)));
    }

    // A zero-refresh display must not touch DXGI Present. Render to a
    // single RGBA texture and read it back using the device's row pitch.
    if (p12.readback && p12.layout.Footprint.Width == s.previewWidth &&
        p12.layout.Footprint.Height == s.previewHeight) return true;
    p12.readback.Reset();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = s.previewWidth;
    desc.Height = s.previewHeight;
    desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    auto* device = s.d3d12Device.Get();
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&p12.target))) &&
           direct::makeReadback12(device, desc, &p12.layout, p12.readback);
}

static bool input12(ID3D12Device* device, Input12& input, const Draw& draw, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (!draw.chain || !pipeline12(device, draw.blend) || !(draw.width > 0 && draw.height > 0)) return false;
    const auto& chain = *draw.chain;
    const auto index = chain.lastReleased;
    if (index >= chain.images12.size() || !chain.images12[index] || index >= chain.imageStates12.size()) return false;
    input.image = chain.images12[index];
    auto desc = input.image->GetDesc();
    if (draw.slice >= desc.DepthOrArraySize || !desc.MipLevels) return false;
    input.subresource = draw.slice * desc.MipLevels;
    input.released = chain.imageStates12[index];
    input.format = direct::typed(chain.format);

    // The preview target expects encoded bytes. Sample sRGB as UNORM
    // through a compatible typeless texture to avoid a second conversion.
    DXGI_FORMAT view = input.format, storage = input.format;
    if (view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
        view = DXGI_FORMAT_R8G8B8A8_UNORM;
        storage = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    } else if (view == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        view = DXGI_FORMAT_B8G8R8A8_UNORM;
        storage = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    }

    // The shader takes Texture2D. Isolate each array slice or resolve it
    // before sampling. A directly readable single texture needs no copy.
    const bool msaa = desc.SampleDesc.Count > 1;
    if (msaa || desc.DepthOrArraySize != 1 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        (view != input.format && desc.Format == input.format)) {
        const auto destination = msaa ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
        if (input.texture) {
            const auto old = input.texture->GetDesc();
            if (old.Width != desc.Width || old.Height != desc.Height || old.Format != storage ||
                input.destination != destination) input.texture.Reset();
        }
        if (!input.texture) {
            desc.Format = storage;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Alignment = 0;
            desc.SampleDesc = {1, 0};
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, destination,
                                                       nullptr, IID_PPV_ARGS(&input.texture)))) return false;
            input.destination = destination;
        }
    } else input.texture.Reset();

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = view;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(input.texture ? input.texture.Get() : input.image.Get(), &srv, handle);
    return true;
}

static void record12(const Input12& input, const Draw& draw, D3D12_GPU_DESCRIPTOR_HANDLE srv) {
    auto& work = p12.work;
    auto* cmd = work.cmd.Get();
    auto* image = input.image.Get();
    auto previous = input.released;
    UINT slice = input.subresource;
    if (input.texture) {
        const bool resolve = input.destination == D3D12_RESOURCE_STATE_RESOLVE_DEST;
        const auto state = resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
        work.transition(image, slice, previous, state);
        if (resolve) {
            cmd->ResolveSubresource(input.texture.Get(), 0, image, slice, input.format);
        } else {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            src.Type = dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = image;
            src.SubresourceIndex = slice;
            dst.pResource = input.texture.Get();
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        work.transition(image, slice, state, previous);
        image = input.texture.Get();
        previous = input.destination;
        slice = 0;
    }

    work.transition(image, slice, previous, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_VIEWPORT viewport{draw.x, draw.y, draw.width, draw.height, 0, 1};
    cmd->RSSetViewports(1, &viewport);
    cmd->SetPipelineState(p12.blend[draw.blend].Get());
    cmd->SetGraphicsRootDescriptorTable(0, srv);
    cmd->SetGraphicsRoot32BitConstants(1, 4, draw.uv, 0);
    cmd->DrawInstanced(3, 1, 0, 0);
    work.transition(image, slice, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, previous);
}

static bool draw12(rt::Session& s, const std::vector<Draw>& draws, bool gdi) {
    auto* device = s.d3d12Device.Get();
    if (!device || !s.d3d12Queue || !s.previewWidth || !s.previewHeight || draws.empty()) return false;
    auto& work = p12.work;
    if (work.retiring) reset12();
    if (work.retiring) return false;
    const DWORD previous = p12.waitBudget;
    p12.waitBudget = 0; // poll a late frame on subsequent attempts
    if (!work.wait(previous)) return false;
    if (!p12.root && !init12(device)) return false;
    if (!target12(s, gdi)) return false;

    // Keep every SRV and image alive and unmodified through the fence.
    if (!p12.srv || draws.size() > p12.capacity) {
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heap.NumDescriptors = static_cast<UINT>(draws.size());
        if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&p12.srv)))) return false;
        p12.capacity = heap.NumDescriptors;
    }
    p12.inputs.resize(draws.size());
    bool resolving = false;
    auto cpu = p12.srv->GetCPUDescriptorHandleForHeapStart();
    for (size_t i = 0; i < draws.size(); ++i) {
        if (!input12(device, p12.inputs[i], draws[i], cpu)) return false;
        if (p12.inputs[i].texture && p12.inputs[i].destination == D3D12_RESOURCE_STATE_RESOLVE_DEST)
            resolving = true;
        cpu.ptr += p12.stride;
    }

    if (!work.begin(s)) return false;
    auto* cmd = work.cmd.Get();
    auto* target = p12.target.Get();
    auto rtv = p12.rtv->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, rtv);
    if (!gdi) work.transition(target, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float black[] = {0, 0, 0, 1};
    cmd->ClearRenderTargetView(rtv, black, 0, nullptr);
    D3D12_RECT bounds{0, 0, static_cast<LONG>(s.previewWidth), static_cast<LONG>(s.previewHeight)};
    cmd->RSSetScissorRects(1, &bounds);
    cmd->SetGraphicsRootSignature(p12.root.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12DescriptorHeap* heaps[] = {p12.srv.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    auto gpu = p12.srv->GetGPUDescriptorHandleForHeapStart();
    for (size_t i = 0; i < draws.size(); ++i) {
        record12(p12.inputs[i], draws[i], gpu);
        gpu.ptr += p12.stride;
    }

    if (const uint32_t pixel = marker()) {
        const float color[] = {(pixel & 255) / 255.f, ((pixel >> 8) & 255) / 255.f,
                               ((pixel >> 16) & 255) / 255.f, (pixel >> 24) / 255.f};
        D3D12_RECT patch{0, 0, std::min<LONG>(2, bounds.right), std::min<LONG>(2, bounds.bottom)};
        cmd->ClearRenderTargetView(rtv, color, 1, &patch);
    }

    if (gdi) {
        work.transition(target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = target;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.pResource = p12.readback.Get();
        dst.PlacedFootprint = p12.layout;
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        work.transition(target, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else work.transition(target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);

    if (!work.execute()) return false;
    const DWORD timeout = p12.first || (resolving && !p12.usedResolve) ? 2000 : 100;
    p12.usedResolve |= resolving;
    p12.first = false;
    if (!gdi) {
        p12.waitBudget = timeout;
        return SUCCEEDED(s.previewSwapchain12->Present(0, 0));
    }
    if (!work.wait(timeout)) return false;
    void* pixels = nullptr;
    if (FAILED(p12.readback->Map(0, nullptr, &pixels))) return false;
    const bool shown = pixels && showPixels(s, static_cast<const uint8_t*>(pixels) + p12.layout.Offset,
                                             p12.layout.Footprint.RowPitch);
    D3D12_RANGE noWrites{};
    p12.readback->Unmap(0, &noWrites);
    return shown;
}
