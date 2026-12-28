// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside namespace direct. Use the game's direct queue, so the
// readback is ordered after its final draw and its release barriers.
#pragma once

static HRESULT createImages12(rt::Swapchain& chain, const D3D12_RESOURCE_DESC& desc) {
    auto* device = rt::g_session.d3d12Device.Get();
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    UINT64 stride = 0;
    if constexpr (sizeof(void*) == 4) {
        // On WoW64 each committed texture can reserve a whole VKD3D chunk
        // in low address space, even for a tiny static overlay. Allocate
        // exactly one heap for the chain using the driver's layout.
        auto info = device->GetResourceAllocationInfo(0, 1, &desc);
        if (!info.Alignment || !info.SizeInBytes || info.SizeInBytes > SIZE_MAX / chain.imageCount)
            return E_OUTOFMEMORY;
        stride = info.SizeInBytes;
        D3D12_HEAP_DESC heap{};
        heap.SizeInBytes = stride * chain.imageCount;
        heap.Alignment = info.Alignment;
        heap.Properties = props;
        heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        HRESULT hr = device->CreateHeap(&heap, IID_PPV_ARGS(&chain.imageHeap12));
        if (FAILED(hr)) return hr;
    }
    chain.images12.resize(chain.imageCount);
    for (uint32_t i = 0; i < chain.imageCount; ++i) {
        auto& image = chain.images12[i];
        HRESULT hr = chain.imageHeap12
            ? device->CreatePlacedResource(chain.imageHeap12.Get(), i * stride, &desc,
                                           chain.imageState12, nullptr, IID_PPV_ARGS(&image))
            : device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                                              chain.imageState12, nullptr, IID_PPV_ARGS(&image));
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

static D3D12_RESOURCE_DESC resolvedDesc(const rt::Swapchain& chain) {
    auto desc = chain.images12.front()->GetDesc();
    desc.MipLevels = 1;
    desc.SampleDesc = {1, 0};
    desc.Format = typedColor(chain.format);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    return desc;
}

static bool prepareResolve12(rt::Swapchain& chain) {
    if (chain.resolved12 || chain.images12.front()->GetDesc().SampleDesc.Count == 1) return true;
    auto desc = resolvedDesc(chain);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    return SUCCEEDED(rt::g_session.d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&chain.resolved12)));
}

static bool prepareD3D12(rt::Swapchain& chain) {
    if (chain.arraySize > std::size(chain.footprint) || !prepareResolve12(chain)) return false;
    auto* device = rt::g_session.d3d12Device.Get();
    auto desc = resolvedDesc(chain);
    UINT64 size = 0;
    device->GetCopyableFootprints(&desc, 0, chain.arraySize, 0, chain.footprint, nullptr, nullptr, &size);
    constexpr UINT64 mask = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1;
    if (!size || size > SIZE_MAX - mask) return false;
    chain.readbackSize = (size + mask) & ~mask;
    return true;
}

// A new committed readback per swapchain can consume a full VKD3D host
// allocation each time, quickly exhausting an i386 process. Pack all active
// sources into one buffer and reuse it once the queue fence has retired.
static bool reserveReadback12(ComPtr<ID3D12Resource>& resource, UINT64 size) {
    if (resource && resource->GetDesc().Width >= size) return true;
    resource.Reset();
    auto* device = rt::g_session.d3d12Device.Get();
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource)));
}

static void transition12(ID3D12GraphicsCommandList* cmd, ID3D12Resource* image, UINT subresource,
                         D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image, subresource, from, to};
    cmd->ResourceBarrier(1, &barrier);
}

// Direct and preview must restore the same state, including when a
// double-wide texture is read twice or a timed-out frame is retried.
template<class Read>
static void readD3D12(ID3D12GraphicsCommandList* cmd, rt::Swapchain& chain, UINT layer,
                      D3D12_RESOURCE_STATES state, Read read) {
    auto* image = chain.images12[chain.lastReleased].Get();
    auto previous = chain.imageState12;
    UINT sub = layer * chain.mipCount;
    if (chain.resolved12) {
        transition12(cmd, image, sub, previous, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        cmd->ResolveSubresource(chain.resolved12.Get(), layer, image, sub, typedColor(chain.format));
        transition12(cmd, image, sub, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, previous);
        image = chain.resolved12.Get();
        sub = layer;
        previous = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    }
    transition12(cmd, image, sub, previous, state);
    read(image, sub);
    transition12(cmd, image, sub, state, previous);
}

static void copyD3D12(ID3D12GraphicsCommandList* cmd, rt::Swapchain& chain, uint32_t layers,
                      ID3D12Resource* readback) {
    for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
        if (!(layers & (1u << layer))) continue;
        readD3D12(cmd, chain, layer, D3D12_RESOURCE_STATE_COPY_SOURCE, [&](ID3D12Resource* image, UINT sub) {
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.pResource = readback;
            dst.PlacedFootprint = chain.footprint[layer];
            dst.PlacedFootprint.Offset += chain.readbackOffset;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = image;
            src.SubresourceIndex = sub;
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        });
    }
}

static bool waitD3D12(rt::Direct12& d, DWORD timeout) {
    return !d.value || waitForFence(d.fence.Get(), d.value, d.event, timeout);
}

static bool uploadD3D12(rt::Swapchain& chain, uint32_t layers, const uint8_t* pixels) {
    pixels += chain.readbackOffset;
    for (uint32_t layer = 0; layer < chain.arraySize; ++layer) {
        if (!(layers & (1u << layer))) continue;
        const auto& layout = chain.footprint[layer];
        if (!upload(chain.bridgeIds[chain.lastReleased], layer, pixels + layout.Offset, layout.Footprint.RowPitch))
            break;
        chain.uploaded |= 1u << layer;
    }
    return (chain.uploaded & layers) == layers;
}

template<typename Frame>
static bool submitD3D12(Frame& frame) {
    auto& s = rt::g_session;
    auto& d = s.direct12;
    auto* device = s.d3d12Device.Get();
    // A previous timeout leaves the copy in flight. Skip further submissions
    // until it retires, without registering another waiter every frame.
    if (d.value && d.fence->GetCompletedValue() != d.value) return false;
    lateReadback.reset();
    UINT64 bytes = 0;
    DWORD timeout = FrameTimeoutMs;
    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        if (!source.layers) continue;
        auto& chain = *source.chain;
        if (!chain.readbackSize) {
            if (!prepareD3D12(chain)) return false;
            if (chain.resolved12) timeout = FirstTransferTimeoutMs;
        }
        if (chain.readbackSize > SIZE_MAX - bytes) return false;
        chain.readbackOffset = bytes;
        bytes += chain.readbackSize;
    }
    if (!bytes) return present(frame.packet);
    if (!d.readback || d.readback->GetDesc().Width < bytes) timeout = FirstTransferTimeoutMs;
    if (!reserveReadback12(d.readback, bytes)) return false;

    if (!d.event) d.event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!d.event || (!d.fence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence)))) ||
        (!d.allocator && FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                               IID_PPV_ARGS(&d.allocator))))) return false;
    if (FAILED(d.allocator->Reset())) return false;
    if (!d.cmd) {
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d.allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&d.cmd)))) return false;
    } else if (FAILED(d.cmd->Reset(d.allocator.Get(), nullptr))) return false;

    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        if (source.layers) copyD3D12(d.cmd.Get(), *source.chain, source.layers, d.readback.Get());
    }
    if (FAILED(d.cmd->Close())) return false;
    ID3D12CommandList* lists[] = {d.cmd.Get()};
    s.d3d12Queue->ExecuteCommandLists(1, lists);
    if (FAILED(s.d3d12Queue->Signal(d.fence.Get(), d.value + 1))) return false;
    ++d.value;
    if (!waitD3D12(d, timeout)) {
        lateReadback = frame.packet;
        return false;
    }
    uint8_t* pixels = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(d.readback->Map(0, &range, reinterpret_cast<void**>(&pixels)))) return false;
    bool ok = true;
    for (uint32_t i = 0; i < frame.count && ok; ++i) {
        auto& source = frame.sources[i];
        if (source.layers) ok = uploadD3D12(*source.chain, source.layers, pixels);
    }
    D3D12_RANGE noWrites{};
    d.readback->Unmap(0, &noWrites);
    return ok && present(frame.packet);
}
