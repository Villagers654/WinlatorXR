// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside namespace direct. The game's direct queue orders these
// copies after its final draw. One submission and fence cover all layers.
#pragma once

// Direct and preview each own one allocator. Never reset either before its
// last GPU submission retires, even after a timeout or failed queue signal.
struct Queue12 {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    UINT64 value = 0;
    bool pending = false, signaled = false, registered = false;
    bool retiring = false;

    bool begin(rt::Session& s) {
        auto* device = s.d3d12Device.Get();
        if (pending || !device || !s.d3d12Queue) return false;
        if (!queue) {
            if (s.d3d12Queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
            queue = s.d3d12Queue;
        }
        if (queue.Get() != s.d3d12Queue.Get()) return false;
        if (!event) event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (!fence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        if (!allocator && FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                IID_PPV_ARGS(&allocator)))) return false;
        if (FAILED(allocator->Reset())) return false;
        if (cmd) return SUCCEEDED(cmd->Reset(allocator.Get(), nullptr));
        return SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                    IID_PPV_ARGS(&cmd)));
    }

    void transition(ID3D12Resource* resource, UINT subresource,
                    D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from == to) return;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, subresource, from, to};
        cmd->ResourceBarrier(1, &barrier);
    }

    bool execute() {
        if (FAILED(cmd->Close())) {
            cmd.Reset();
            return false;
        }
        ID3D12CommandList* lists[] = {cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        ++value;
        pending = true;
        registered = false;
        signaled = SUCCEEDED(queue->Signal(fence.Get(), value));
        return signaled;
    }

    bool wait(DWORD timeout) {
        if (!pending) return true;
        UINT64 completed = fence->GetCompletedValue();
        if (completed < value && !signaled) {
            if (FAILED(queue->Signal(fence.Get(), value))) return false;
            signaled = true;
        }
        if (completed < value && timeout) {
            const ULONGLONG deadline = GetTickCount64() + timeout;
            if (!registered && event) {
                ResetEvent(event);
                registered = SUCCEEDED(fence->SetEventOnCompletion(value, event));
            }
            // A signal for a previous, timed-out value may still wake us.
            // Only the fence value authorizes mapping or command-list reuse.
            do {
                const auto now = GetTickCount64();
                if (now >= deadline) break;
                if (!registered) Sleep(1);
                else if (WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) == WAIT_FAILED) return false;
                completed = fence->GetCompletedValue();
            } while (completed < value);
        }
        if (completed < value) return false;
        pending = false;
        return completed != UINT64_MAX; // device lost
    }

    // Retain a stalled submission until it can be polled by the next
    // session. Its command buffers and referenced textures must stay alive.
    bool drain() {
        if (!wait(retiring ? 0 : 2000) && pending) {
            retiring = true;
            return false;
        }
        if (event) CloseHandle(event);
        event = nullptr;
        return true;
    }
};

static bool makeReadback12(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
                           D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, ComPtr<ID3D12Resource>& readback) {
    D3D12_HEAP_PROPERTIES heap{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, desc.DepthOrArraySize, 0, layouts, nullptr, nullptr, &bytes);
    if (!bytes || bytes > SIZE_MAX || bytes == UINT64_MAX) return false;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
              D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
}

struct Readback12 {
    ComPtr<ID3D12Resource> image, resolved, buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout[WXR_BRIDGE_MAX_VIEWS]{};
    UINT arraySize = 0;
    UINT layers = 0;
};

static struct Direct12 {
    Queue12 work;
    Readback12 copies[WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS]{};
    bool usedResolve = false;
} d12;

static bool wait12(bool teardown = false) {
    if (!d12.work.wait(teardown ? 2000 : 0)) return false;
    for (auto& copy : d12.copies) copy.image.Reset();
    return true;
}

static void reset12() {
    if (d12.work.drain()) d12 = {};
}

static bool prepare12(Readback12& copy, const rt::Swapchain& chain, uint32_t layers) {
    const auto index = chain.lastReleased;
    if (index >= chain.images12.size() || !chain.images12[index] ||
        index >= chain.imageStates12.size() || index >= chain.bridgeIds.size() ||
        !chain.arraySize || chain.arraySize > WXR_BRIDGE_MAX_VIEWS || layers >> chain.arraySize)
        return false;

    auto desc = chain.images12[index]->GetDesc();
    if (desc.DepthOrArraySize != chain.arraySize || desc.MipLevels != chain.mipCount) return false;
    const bool msaa = desc.SampleDesc.Count > 1;
    desc.Format = typed(chain.format);
    const auto& prev = copy.layout[0].Footprint;
    if (copy.buffer && prev.Width == desc.Width && prev.Height == desc.Height &&
        prev.Format == desc.Format && copy.arraySize == chain.arraySize && (copy.resolved.Get() != nullptr) == msaa)
        return true;

    copy = {};
    copy.arraySize = chain.arraySize;
    auto* device = rt::g_session.d3d12Device.Get();
    // Only mip zero of each array slice is copied into the packed buffer.
    desc.MipLevels = 1;
    desc.SampleDesc = {1, 0};
    desc.Alignment = 0;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES heap{};
    if (msaa) {
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&copy.resolved)))) return false;
    }
    return makeReadback12(device, desc, copy.layout, copy.buffer);
}

static void record12(Readback12& copy, const rt::Swapchain& chain) {
    auto& work = d12.work;
    auto* cmd = work.cmd.Get();
    copy.image = chain.images12[chain.lastReleased];
    const auto released = chain.imageStates12[chain.lastReleased];
    for (UINT layer = 0; layer < copy.arraySize; ++layer) {
        if (!(copy.layers & (1u << layer))) continue;
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.pResource = copy.buffer.Get();
        dst.PlacedFootprint = copy.layout[layer];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = copy.image.Get();
        src.SubresourceIndex = layer * chain.mipCount;
        auto previous = released;
        if (copy.resolved) {
            work.transition(src.pResource, src.SubresourceIndex, released, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            cmd->ResolveSubresource(copy.resolved.Get(), layer, src.pResource, src.SubresourceIndex, typed(chain.format));
            work.transition(src.pResource, src.SubresourceIndex, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, released);
            src.pResource = copy.resolved.Get();
            src.SubresourceIndex = layer;
            previous = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        }
        work.transition(src.pResource, src.SubresourceIndex, previous, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        work.transition(src.pResource, src.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_SOURCE, previous);
    }
}

static bool upload12(Readback12& copy, rt::Swapchain& chain) {
    void* pixels = nullptr;
    if (FAILED(copy.buffer->Map(0, nullptr, &pixels))) return false;
    for (UINT layer = 0; pixels && layer < copy.arraySize; ++layer) {
        if (!(copy.layers & (1u << layer))) continue;
        const auto& layout = copy.layout[layer];
        if (!upload(chain.bridgeIds[chain.lastReleased], layer, static_cast<const uint8_t*>(pixels) + layout.Offset,
                    layout.Footprint.RowPitch)) break;
        chain.uploaded |= 1u << layer;
    }
    D3D12_RANGE noWrites{};
    copy.buffer->Unmap(0, &noWrites);
    return (chain.uploaded & copy.layers) == copy.layers;
}

static bool submit12(Frame& frame) {
    auto& d = d12;
    auto& s = rt::g_session;
    if (!frame.count) return present(frame.packet);
    if (frame.count > WXR_BRIDGE_MAX_VIEWS + WXR_BRIDGE_MAX_QUADS || !wait12()) return false;
    if (d.work.retiring) reset12();
    if (!s.d3d12Device || !s.d3d12Queue) return false;
    bool pending = false, resolve = false;
    for (uint32_t i = 0; i < frame.count; ++i) {
        auto& source = frame.sources[i];
        auto& copy = d.copies[i];
        if (!source.chain) return false;
        const auto layers = source.layers & ~source.chain->uploaded;
        if (layers) {
            if (!prepare12(copy, *source.chain, layers)) return false;
            pending = true;
            if (copy.resolved) resolve = true;
        }
        copy.layers = layers;
    }
    if (!pending) return present(frame.packet);

    if (!d.work.begin(s)) return false;
    for (uint32_t i = 0; i < frame.count; ++i)
        if (d.copies[i].layers) record12(d.copies[i], *frame.sources[i].chain);
    if (!d.work.execute()) return false;
    DWORD timeout = resolve && !d.usedResolve ? 2000 : 100;
    d.usedResolve |= resolve;
    if (!d.work.wait(timeout)) return false;
    for (auto& copy : d.copies) copy.image.Reset();
    for (uint32_t i = 0; i < frame.count; ++i)
        if (d.copies[i].layers && !upload12(d.copies[i], *frame.sources[i].chain)) return false;
    return present(frame.packet);
}
