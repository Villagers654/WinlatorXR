// In-process endpoint for the Linux/Wine runs. Validates the PE ABI and every
// submitted texel. Real Android buffers are covered by the native probe.
#pragma once
struct Target { uint32_t width, height, format, layers, colors[2]; };
static std::map<uint32_t, Target> slots;
static wxr_bridge_present_args last;
static unsigned nextId, uploads, frames, inspected, checks;
static uint64_t pixels;
static bool connected = true, refuseGpu;
constexpr uint32_t RED = 0xff0000ff, GREEN = 0xff00ff00, BLUE = 0xffff0000, YELLOW = 0xff00ffff;
extern "C" __declspec(dllexport) LONG WINAPI ReceiveTestFrame(unsigned code, void* data) {
    switch (code) {
    case WXR_BRIDGE_INIT: {
        auto& a = *static_cast<wxr_bridge_init_args*>(data);
        check(a.abi == WXR_BRIDGE_ABI, "bridge ABI");
        a.result = 0;
        a.capabilities = WXR_BRIDGE_CAP_UPLOAD;
        if (refuseGpu) a.capabilities |= WXR_BRIDGE_CAP_GPU | WXR_BRIDGE_CAP_WAIT;
        return 0;
    }
    case WXR_BRIDGE_IMPORT: {
        auto& a = *static_cast<wxr_bridge_import_args*>(data);
        if (a.nt_handle) {
            check(refuseGpu, "unexpected shared texture");
            puts("GPU handle refused by test receiver");
            a.result = -1;
            return 0;
        }
        check(a.layers > 0 && a.layers <= 2 && a.width && a.height && slots.size() < 64, "valid import");
        a.id = nextId++;
        slots[a.id] = {a.width, a.height, a.vk_format, a.layers};
        a.result = 0;
        return 0;
    }
    case WXR_BRIDGE_RELEASE: {
        auto& a = *static_cast<wxr_bridge_release_args*>(data);
        check(slots.erase(a.id) == 1, "release exactly once");
        a.result = 0;
        return 0;
    }
    case WXR_BRIDGE_UPLOAD: {
        auto& a = *static_cast<wxr_bridge_upload_args*>(data);
        auto it = slots.find(a.id);
        check(it != slots.end() && it->second.layers > a.layer, "upload slot");
        auto& t = it->second;
        check(a.pixels && a.pixels <= UINTPTR_MAX && a.pitch >= t.width*4, "pointer and pitch");
        uint32_t first = 0;
        for (unsigned y = 0; y < t.height; ++y) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(uintptr_t(a.pixels) + size_t(y)*a.pitch);
            for (unsigned x = 0; x < t.width; ++x) {
                uint32_t c = row[x];
                if (t.format == VK_FORMAT_B8G8R8A8_UNORM)
                    c = (c & 0xff00ff00) | ((c >> 16) & 255) | ((c & 255) << 16);
                else if (t.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                    check(a.pitch >= t.width*8, "FP16 pitch");
                    auto* half = reinterpret_cast<const uint16_t*>(row) + x*4;
                    c = 0;
                    for (unsigned i = 0; i < 4; ++i) {
                        check(half[i] == 0 || half[i] == 0x3c00, "expected FP16 clear value");
                        if (half[i]) c |= 255u << (8*i);
                    }
                } else if (t.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
                    c = ((c & 1023) * 255 / 1023) | ((((c >> 10) & 1023)*255/1023) << 8) |
                        ((((c >> 20) & 1023)*255/1023) << 16) | ((c >> 30) * 85 << 24);
                } else check(t.format == VK_FORMAT_R8G8B8A8_SRGB || t.format == VK_FORMAT_R8G8B8A8_UNORM, "transfer format");
                if (!x && !y) first = c;
                if (c != first) fprintf(stderr, "Texel %u,%u (format %u) %08x first %08x\n", x, y, t.format, c, first);
                check(c == first, "torn frame or bad row stride");
            }
        }
        t.colors[a.layer] = first;
        ++uploads;
        pixels += uint64_t(t.width) * t.height;
        a.result = 0;
        return 0;
    }
    case WXR_BRIDGE_PRESENT: {
        auto& a = *static_cast<wxr_bridge_present_args*>(data);
        check(a.quad_count <= 4 && (a.view_count == 2 || (!a.view_count && a.quad_count)), "complete packet");
        check(a.display_time > 0 && a.frame > last.frame, "monotonic frame sequence");
        a.result = 0;
        a.sent = connected;
        last = a;
        ++frames;
        return 0;
    }
    default: check(false, "unexpected bridge operation"); return -1;
    }
}

static uint32_t received(uint32_t id, uint32_t slice) {
    check(slots.count(id) && slice < slots.at(id).layers, "referenced buffer");
    return slots.at(id).colors[slice];
}
static void expectFrame(uint32_t left, uint32_t right, unsigned quads = 0) {
    check(frames == ++inspected, "one submission per frame");
    check(last.view_count == (left ? 2u : 0u) && last.quad_count == quads, "view and quad count");
    for (unsigned eye = 0; eye < last.view_count; ++eye) {
        const auto& v = last.views[eye];
        uint32_t c = received(v.id, v.layer);
        if (c != (eye ? right : left)) fprintf(stderr, "eye %u got %08x\n", eye, c);
        check(c == (eye ? right : left), "wrong stereo image");
    }
    ++checks;
}
