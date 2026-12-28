// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Draw typed views of the submitted rectangles. A texture copy alone cannot
// convert FP16/BGRA, scale mismatched views or composite a menu.
static bool setupPreview12(rt::Session& s, UINT buffers) {
    auto* device = s.d3d12Device.Get();
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = buffers * 2; // sRGB image and raw frame marker
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&s.previewRTVHeap)))) return false;
    s.previewRTVDescriptorSize = device->GetDescriptorHandleIncrementSize(heap.Type);
    auto handle = s.previewRTVHeap->GetCPUDescriptorHandleForHeapStart();
    s.previewBackbuffers.resize(buffers);
    D3D12_RENDER_TARGET_VIEW_DESC desc{};
    desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    for (UINT i = 0; i < buffers; ++i) {
        auto& image = s.previewBackbuffers[i];
        if (s.bitmapPreview) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC target{};
            target.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            target.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
            target.Width = s.previewWidth;
            target.Height = s.previewHeight;
            target.MipLevels = target.DepthOrArraySize = target.SampleDesc.Count = 1;
            target.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &target,
                    D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&image)))) return false;
        } else if (FAILED(s.previewSwapchain12->GetBuffer(i, IID_PPV_ARGS(&image)))) return false;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        device->CreateRenderTargetView(image.Get(), &desc, handle);
        handle.ptr += s.previewRTVDescriptorSize;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateRenderTargetView(image.Get(), &desc, handle);
        handle.ptr += s.previewRTVDescriptorSize;
    }

    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&s.previewSRVHeap)))) return false;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 4};
    params[0].ShaderVisibility = params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    // Keep D3D12 optional for games using only D3D11.
    auto serialize = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    if (!serialize || FAILED(serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                           IID_PPV_ARGS(&s.previewRoot)))) return false;

    ComPtr<ID3DBlob> vs, ps;
    D3D_SHADER_MACRO defines[] = {{"D3D12_PREVIEW", "1"}, {nullptr, nullptr}};
    auto compile = [&](const char* entry, const char* model, ID3DBlob** output) {
        return SUCCEEDED(D3DCompile(rt::shaderSource, sizeof(rt::shaderSource)-1, "Preview", defines,
                                    nullptr, entry, model, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, output, nullptr));
    };
    if (!compile("VSMain", "vs_5_0", &vs) || !compile("PSMain", "ps_5_0", &ps)) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = s.previewRoot.Get();
    pipeline.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pipeline.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.SampleMask = UINT_MAX;
    pipeline.SampleDesc.Count = 1;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = desc.Format;
    auto& blend = pipeline.BlendState.RenderTarget[0];
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    for (int i = 0; i < 3; ++i) {
        blend.BlendEnable = i != 0;
        blend.SrcBlend = i == 2 ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE;
        if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&s.previewPipelines[i])))) return false;
    }

    s.previewFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    s.previewFenceValue = 1;
    return s.previewFenceEvent &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.previewCmdAlloc))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.previewCmdAlloc.Get(),
                                           nullptr, IID_PPV_ARGS(&s.previewCmdList))) &&
        SUCCEEDED(s.previewCmdList->Close()) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.previewFence)));
}

// Both APIs share the same eye selection, ordering, placement and blend
// modes. The preview is a flat side-by-side fallback. Spatial placement
// and independent layers are preserved by Direct.
struct PreviewDraw {
    rt::Swapchain* chain;
    XrSwapchainSubImage image;
    XrEyeVisibility eyes;
    UINT blend;
    float aspect;
    D3D11_VIEWPORT viewport{};
};

static void renderPreview11(rt::Session& s, PreviewDraw* draws, UINT count, UINT width) {
    if (!s.previewTarget) return;
    D3D11StateBackup state(s.d3d11Context.Get());
    auto& output = s.previewTarget;
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(s.d3d11Device->CreateRenderTargetView(output.Get(), &desc, &rtv)) &&
        FAILED(s.d3d11Device->CreateRenderTargetView(output.Get(), nullptr, &rtv))) return;
    float black[4]{};
    s.d3d11Context->ClearRenderTargetView(rtv.Get(), black);
    s.d3d11Context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    for (UINT i = 0; i < count; ++i) {
        auto& d = draws[i];
        for (int eye = 0; eye < (monoRendering ? 1 : 2); ++eye) {
            if (d.eyes == (eye ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT)) continue;
            auto vp = d.viewport;
            vp.TopLeftX += width * eye;
            blitViewToHalf(s, *d.chain, d.chain->lastReleased, d.image.imageArrayIndex,
                           d.image.imageRect, rtv.Get(), vp, d.blend);
        }
    }
    presentPreview11(s);
}

static void renderD3DPreview(rt::Session& s, const XrFrameEndInfo& frame) {
    PreviewDraw draws[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS];
    UINT count = 0;
    auto add = [&](const XrSwapchainSubImage& image, XrEyeVisibility eyes, XrCompositionLayerFlags flags, float aspect) {
        if (count == std::size(draws)) return true;
        auto it = rt::g_swapchains.find(image.swapchain);
        if (it == rt::g_swapchains.end()) return false;
        auto& chain = it->second;
        if (chain.lastReleased >= chain.imageCount || image.imageArrayIndex >= chain.arraySize ||
            !direct::vkFormat(chain.format) || (s.usesD3D12 && !direct::prepareResolve12(chain))) return false;
        UINT blend = !(flags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0 :
                     (flags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) ? 2 : 1;
        draws[count++] = {&chain, image, eyes, blend, aspect};
        return true;
    };

    for (uint32_t i = 0; i < frame.layerCount; ++i) {
        auto base = frame.layers[i];
        if (!base || base->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto proj = reinterpret_cast<const XrCompositionLayerProjection*>(base);
        if (!proj->views || !proj->viewCount) return;
        if (!add(proj->views[0].subImage, XR_EYE_VISIBILITY_LEFT, 0, 0)) return;
        if (!monoRendering && !add(proj->views[proj->viewCount > 1 ? 1 : 0].subImage, XR_EYE_VISIBILITY_RIGHT, 0, 0)) return;
        break;
    }
    const bool hasScene = count > 0;
    for (uint32_t i = 0; i < frame.layerCount && !disable2DLayer; ++i) {
        auto base = frame.layers[i];
        if (!base) continue;
        if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            auto q = reinterpret_cast<const XrCompositionLayerQuad*>(base);
            add(q->subImage, q->eyeVisibility, q->layerFlags, q->size.height > 0 ? q->size.width / q->size.height : 1);
        } else if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            auto q = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
            add(q->subImage, q->eyeVisibility, q->layerFlags, q->aspectRatio);
        }
    }
    if (!count) return;

    std::lock_guard lock(s.previewMutex);
    auto size = draws[0].image.imageRect.extent;
    const auto* first = draws[0].chain;
    const UINT width = size.width ? std::min<int64_t>(std::abs(int64_t(size.width)), first->width) : first->width;
    const UINT height = size.height ? std::min<int64_t>(std::abs(int64_t(size.height)), first->height) : first->height;
    ensurePreviewSized(s, width * (monoRendering ? 1 : 2), height, DXGI_FORMAT_R8G8B8A8_UNORM);
    for (UINT i = 0; i < count; ++i) {
        auto& d = draws[i];
        float w = float(width), h = float(height);
        if (d.aspect > 0 && std::isfinite(d.aspect)) {
            w = std::min(w * (hasScene ? 0.5f : 1.0f), h * d.aspect);
            h = w / d.aspect;
        }
        d.viewport = {(width - w) / 2, (height - h) / 2, w, h, 0, 1};
    }
    if (!s.usesD3D12) return renderPreview11(s, draws, count, width);
    if (s.previewBackbuffers.empty() || (s.previewFenceValue > 1 &&
        !direct::waitForFence(s.previewFence.Get(), s.previewFenceValue - 1, s.previewFenceEvent))) return;
    UINT idx = s.bitmapPreview ? 0 : s.previewSwapchain12->GetCurrentBackBufferIndex();
    auto* output = s.previewBackbuffers[idx].Get();
    if (s.bitmapPreview && !s.previewCopy12) {
        auto copy = std::make_unique<rt::Swapchain>();
        copy->images12.push_back(s.previewBackbuffers[idx]);
        copy->lastReleased = 0;
        copy->arraySize = 1;
        if (!direct::prepareD3D12(*copy) || !direct::reserveReadback12(s.previewReadback12, copy->readbackSize)) return;
        s.previewCopy12 = std::move(copy);
    }
    auto cmd = s.previewCmdList.Get();
    if (FAILED(s.previewCmdAlloc->Reset()) || FAILED(cmd->Reset(s.previewCmdAlloc.Get(), nullptr))) return;
    auto rtv = s.previewRTVHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += 2 * idx * s.previewRTVDescriptorSize;
    direct::transition12(cmd, output, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    float black[4]{};
    cmd->ClearRenderTargetView(rtv, black, 0, nullptr);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[] = {s.previewSRVHeap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(s.previewRoot.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    D3D12_RECT rect{0, 0, LONG(s.previewWidth), LONG(s.previewHeight)};
    cmd->RSSetScissorRects(1, &rect);
    UINT step = s.d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = heaps[0]->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heaps[0]->GetGPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i, cpu.ptr += step, gpu.ptr += step) {
        auto& d = draws[i];
        auto& chain = *d.chain;
        direct::readD3D12(cmd, chain, d.image.imageArrayIndex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            [&](ID3D12Resource* image, UINT) {
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = direct::typedColor(chain.format);
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Texture2DArray.MipLevels = srv.Texture2DArray.ArraySize = 1;
                srv.Texture2DArray.FirstArraySlice = d.image.imageArrayIndex;
                s.d3d12Device->CreateShaderResourceView(image, &srv, cpu);
                cmd->SetPipelineState(s.previewPipelines[d.blend].Get());
                cmd->SetGraphicsRootDescriptorTable(0, gpu);
                auto uv = previewUV(d.image.imageRect, chain.width, chain.height);
                cmd->SetGraphicsRoot32BitConstants(1, 4, &uv, 0);
                for (int eye = 0; eye < (monoRendering ? 1 : 2); ++eye) {
                    if (d.eyes == (eye ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT)) continue;
                    D3D12_VIEWPORT vp{d.viewport.TopLeftX + eye * width, d.viewport.TopLeftY,
                                      d.viewport.Width, d.viewport.Height, 0, 1};
                    cmd->RSSetViewports(1, &vp);
                    cmd->DrawInstanced(4, 1, 0, 0);
                }
            });
    }
    // Keep the sync ID byte-exact by clearing through the unorm view.
    rtv.ptr += s.previewRTVDescriptorSize;
    const float marker[4]{(OpenXRFrameID & 255) / 255.0f, 0, 0, 1};
    rect.right = std::min(rect.right, 10L);
    rect.bottom = std::min(rect.bottom, 10L);
    cmd->ClearRenderTargetView(rtv, marker, 1, &rect);
    if (s.bitmapPreview) direct::copyD3D12(cmd, *s.previewCopy12, 1, s.previewReadback12.Get());
    direct::transition12(cmd, output, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(cmd->Close())) return;
    ID3D12CommandList* lists[] = {cmd};
    s.d3d12Queue->ExecuteCommandLists(1, lists);
    if (FAILED(s.d3d12Queue->Signal(s.previewFence.Get(), s.previewFenceValue))) return;
    ++s.previewFenceValue;
    presentPreview12(s);
}
