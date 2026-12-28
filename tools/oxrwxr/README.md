# Windows OpenXR runtime for the embedded Android host

This is the Wine guest side of WinlatorXR. It derives from
[WinlatorXR/OpenXR-WXR](https://github.com/WinlatorXR/OpenXR-WXR/tree/5f7a5c455050e320578539f9009333a336599659)
by the WinlatorXR contributors under GPL-3.0-or-later. See the [license](../../LICENSE).
The host, guest and [Wine bridge](../wxr_bridge) share the same revision.

## Building

Check out the [OpenXR SDK submodule](../../app/src/main/cpp/OpenXR-SDK).
On Linux, set `LLVM_MINGW` to an llvm-mingw installation with the i686,
x86_64 and arm64ec targets. Set `ANDROID_NDK` to the NDK root. Run these
commands from the root of the fork.

```sh
sh tools/oxrwxr/build.sh build/oxrwxr
WINE_SRC=/path/to/proton-wine WINE_LIB=/path/to/lib/wine/aarch64-unix \
  sh tools/wxr_bridge/build.sh build/wxr_bridge
```

Use the Wine sources and Android `ntdll.so` matching the bundled Proton
build. The bridge build uses Perl to run Wine's `tools/make_requests`
against `server/protocol.def` and regenerate the request IDs and layouts.
The checked-in headers alone can be out of date. The host packs five files into `runtime/oxrwxr.txz`
relative to the Proton installation.

| Build output | Installed path |
| --- | --- |
| `oxrwxr/openxr_wxr32.dll` | `oxrwxr/openxr_wxr32.dll` |
| `oxrwxr/openxr_wxr.dll` | `oxrwxr/openxr_wxr.dll` |
| `wxr_bridge/i386/wxr_bridge.dll` | `lib/wine/i386-windows/wxr_bridge.dll` |
| `wxr_bridge/wxr_bridge.dll` | `lib/wine/aarch64-windows/wxr_bridge.dll` |
| `wxr_bridge/wxr_bridge.so` | `lib/wine/aarch64-unix/wxr_bridge.so` |

Both PE bridge files need Wine's builtin signature. The 32-bit entry point
uses the WoW64 Unix call table. The guest builds use the Vulkan headers from
the NDK and load Wine's Vulkan implementation in the game process.

## Direct and preview

* D3D11 checks the DXVK device, enabled functions and image format before
  requesting a shared NT texture. Before giving the swapchain to a game, it
  checks a render-target clear through the relay to catch handles that open but deliver
  the wrong pixels. All images in a swapchain use the same
  transfer path. If sharing is unavailable, the guest stages the released
  slices and passes the mapped pixels and row pitch to the native bridge.
* D3D12 and Vulkan use the bound queue and a readback buffer. A missed
  fence skips the unfinished copy. Static layers can reuse uploaded pixels.
  The Vulkan path can send raw high-precision pixels if the driver cannot
  blit them. The final hardware buffers are RGBA8.
* The bridge sends one packet for the complete frame, including up to two
  projection views and four independent game panels. A panel can also be
  shown on its own. The guest waits for the relay to finish reading a
  shared image before handing it back to the game. The Android receiver
  must finish reading a hardware buffer before it is reused.
* Android first imports each buffer as an EGL image. If import fails it
  can map the RGBA rows and upload them to an ordinary texture. This
  costs extra memory bandwidth. A sustained transport failure brings back
  the side-by-side preview while Direct reconnects. OpenGL uses preview.
* The host enables Direct with `direct_transport`. Set the Windows game
  variable `RIFTLIFT_WINLATOR_DIRECT=upload` to skip the Vulkan relay
  device probe and require CPU uploads for a problematic driver.

The optional WXR8 tracking data carries individual eye transforms and
fields of view, display prediction, render visibility and play-area bounds.
The host can still answer older requests. New haptic messages preserve
the hand selection, amplitude, duration and frequency, including stop
commands. The controller runtime determines which frequencies it can play.

## Verification

Exercise both Windows architectures with distinct colors and poses per
eye. Check side-by-side crops, array slices, MSAA, standalone loading
panels, multiple overlays in either order, swapchain recreation and
recenter. Repeat with GPU sharing unavailable, with Direct disabled and
across a listener restart. Confirm that a late fence cannot combine eyes
from different submissions. Test suspend and resume, optical alignment,
controller response and sustained frame pacing on the target headset.
