#pragma once
static ComPtr<ID3D11Device> d11;
static ComPtr<ID3D11DeviceContext> context;
static ComPtr<ID3D12Device> d12;
static ComPtr<ID3D12CommandQueue> queue;
static ComPtr<ID3D12DescriptorHeap> heap;
static ComPtr<ID3D12CommandAllocator> allocator;
static ComPtr<ID3D12GraphicsCommandList> commands;
static ComPtr<ID3D12Fence> fence;
static UINT64 serial;
static XrGraphicsBindingD3D11KHR binding11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
static XrGraphicsBindingD3D12KHR binding12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
static const void* startD3D(int api) {
    if (api == 11) {
        XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        OK(xrGetD3D11GraphicsRequirementsKHR(instance, systemId, &req));
        WIN(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &d11, nullptr, &context));
        binding11.device = d11.Get();
        return &binding11;
    }
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    OK(xrGetD3D12GraphicsRequirementsKHR(instance, systemId, &req));
    WIN(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)));
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    WIN(d12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 2;
    WIN(d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    WIN(d12->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator)));
    WIN(d12->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&commands)));
    WIN(commands->Close());
    WIN(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    binding12.device = d12.Get();
    binding12.queue = queue.Get();
    return &binding12;
}

template<typename T>
static T imageOf(XrSwapchain sc, uint32_t idx, XrStructureType type) {
    uint32_t n = 0;
    OK(xrEnumerateSwapchainImages(sc, 0, &n, nullptr));
    check(n > idx && n <= 16, "image count");
    std::vector<T> images(n, T{type});
    OK(xrEnumerateSwapchainImages(sc, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())));
    return images.at(idx);
}
static void channels(uint32_t color, float* c) {
    for (unsigned i = 0; i < 4; ++i) c[i] = float((color >> (8*i)) & 255) / 255.f;
}
static void paintD3D(XrSwapchain sc, uint32_t idx, const XrSwapchainCreateInfo& ci, uint32_t left, uint32_t right) {
    DXGI_FORMAT format = static_cast<DXGI_FORMAT>(ci.format);
    if (d11) {
        auto* texture = imageOf<XrSwapchainImageD3D11KHR>(sc, idx, XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR).texture;
        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);
        check(desc.ArraySize == ci.arraySize && desc.SampleDesc.Count == ci.sampleCount && desc.MipLevels == ci.mipCount, "D3D11 geometry");
        for (unsigned layer = 0; layer < ci.arraySize; ++layer) {
            D3D11_RENDER_TARGET_VIEW_DESC view{};
            view.Format = format;
            if (ci.sampleCount > 1) {
                view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                view.Texture2DMSArray.FirstArraySlice = layer;
                view.Texture2DMSArray.ArraySize = 1;
            } else {
                view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                view.Texture2DArray.FirstArraySlice = layer;
                view.Texture2DArray.ArraySize = 1;
            }
            ComPtr<ID3D11RenderTargetView> rtv;
            WIN(d11->CreateRenderTargetView(texture, &view, &rtv));
            float color[4];
            channels(layer ? right : left, color);
            context->ClearRenderTargetView(rtv.Get(), color);
        }
        return;
    }
    auto* texture = imageOf<XrSwapchainImageD3D12KHR>(sc, idx, XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR).texture;
    auto desc = texture->GetDesc();
    check(desc.DepthOrArraySize == ci.arraySize && desc.SampleDesc.Count == ci.sampleCount && desc.MipLevels == ci.mipCount, "D3D12 geometry");
    WIN(allocator->Reset());
    WIN(commands->Reset(allocator.Get(), nullptr));
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    for (unsigned layer = 0; layer < ci.arraySize; ++layer) {
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = format;
        if (ci.sampleCount > 1) {
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            view.Texture2DMSArray.FirstArraySlice = layer;
            view.Texture2DMSArray.ArraySize = 1;
        } else {
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray.FirstArraySlice = layer;
            view.Texture2DArray.ArraySize = 1;
        }
        d12->CreateRenderTargetView(texture, &view, handle);
        float color[4];
        channels(layer ? right : left, color);
        commands->ClearRenderTargetView(handle, color, 0, nullptr);
        handle.ptr += d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    WIN(commands->Close());
    ID3D12CommandList* lists[] = {commands.Get()};
    queue->ExecuteCommandLists(1, lists);
    WIN(queue->Signal(fence.Get(), ++serial));
    WIN(fence->SetEventOnCompletion(serial, nullptr));
}
