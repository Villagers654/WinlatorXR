#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build both Windows OpenXR DLLs. Only the Android NDK headers are used
# for Vulkan. The actual loader is Wine's vulkan-1.dll at runtime.
set -eu
: "${LLVM_MINGW:?set LLVM_MINGW}"
: "${ANDROID_NDK:?set ANDROID_NDK}"
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?pass an output directory}
sdk="$here/../../app/src/main/cpp/OpenXR-SDK"
bin="$LLVM_MINGW/bin"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
for include in "$ANDROID_NDK"/toolchains/llvm/prebuilt/*/sysroot/usr/include; do
    if [ -f "$include/vulkan/vulkan.h" ]; then
        ln -s "$include/vulkan" "$include/vk_video" "$tmp/"
        break
    fi
done
test -f "$tmp/vulkan/vulkan.h" || { echo "Vulkan headers missing from NDK" >&2; exit 1; }

build() {
    target=$1
    compiler="$bin/$target-w64-mingw32-clang++"
    for source in runtime WinXrApiUDP; do
        "$compiler" -std=c++17 -O2 -ffunction-sections -fdata-sections \
            -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS \
            -I"$tmp" -I"$sdk/include" -I"$sdk/src/common" -I"$here/../wxr_bridge" \
            -c "$here/$source.cpp" -o "$tmp/$source.o"
    done
    # Generate imports for the Vulkan functions used by this build. On i386
    # the linker expects stdcall suffixes but the loader exports plain names.
    "$bin/llvm-nm" --undefined-only "$tmp/runtime.o" > "$tmp/symbols"
    {
        printf 'LIBRARY vulkan-1.dll\nEXPORTS\n'
        sed -nE 's/^.* U _?(vk[A-Z][[:alnum:]_]*(@[[:digit:]]+)?)$/\1/p' "$tmp/symbols"
    } > "$tmp/vulkan.def"
    "$bin/$target-w64-mingw32-dlltool" -k -d "$tmp/vulkan.def" -l "$tmp/vulkan.a"
    "$compiler" -shared -static -Wl,--kill-at,--no-insert-timestamp,--gc-sections,-s \
        -o "$out/$2" "$tmp/runtime.o" "$tmp/WinXrApiUDP.o" "$tmp/vulkan.a" \
        -ld3d11 -ld3d12 -ldxgi -ldxguid -ld3dcompiler -ldwmapi -lws2_32 -lopengl32 -lgdi32 -luuid -luser32 -lole32
}
build i686 openxr_wxr32.dll
build x86_64 openxr_wxr.dll
