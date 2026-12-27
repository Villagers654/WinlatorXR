#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the two Windows DLLs Wine loads into the game.
set -eu
: "${LLVM_MINGW:?set LLVM_MINGW to llvm-mingw}"
: "${ANDROID_NDK:?set ANDROID_NDK to the Android NDK root}"
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/build"}
sdk="$here/../../app/src/main/cpp/OpenXR-SDK"
includes="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
[ -f "$sdk/src/common/xr_linear.h" ] || { echo "Missing OpenXR-SDK checkout" >&2; exit 1; }
[ -f "$includes/vulkan/vulkan.h" ] || { echo "Missing NDK Vulkan headers" >&2; exit 1; }
bin="$LLVM_MINGW/bin"
mkdir -p "$out"
work=$(mktemp -d "$out/guest.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
# Only the portable Vulkan headers belong on the Windows include path.
ln -s "$includes/vulkan" "$work/vulkan"
ln -s "$includes/vk_video" "$work/vk_video"

build_guest() {
    arch=$1
    dll=$2
    machine=$3
    compiler="$bin/$arch-w64-mingw32-clang++"
    for unit in runtime WinXrApiUDP; do
        "$compiler" -std=c++17 -O2 -DNDEBUG -DWIN32_LEAN_AND_MEAN -DNOMINMAX \
            -D_WIN32_WINNT=0x0a00 -D_CRT_SECURE_NO_WARNINGS -ffile-prefix-map="$here"=. \
            -I"$here/../wxr_bridge" -I"$sdk/include" -I"$sdk/src/common" -I"$work" \
            -ffunction-sections -fdata-sections -c "$here/$unit.cpp" -o "$work/$unit.o"
    done
    # Derive stdcall suffixes from the object. Wine exports the undecorated
    # names even on i686. An import library also avoids shipping a loader DLL.
    "$bin/llvm-nm" --undefined-only "$work/runtime.o" > "$work/imports"
    {
        printf 'LIBRARY vulkan-1.dll\nEXPORTS\n'
        sed -En 's/^.*[[:space:]](__imp_)?_?(vk[A-Z][A-Za-z0-9_]*(@[0-9]+)?)$/\2/p' "$work/imports" | LC_ALL=C sort -u
    } > "$work/vulkan.def"
    "$bin/llvm-dlltool" -m "$machine" -k -d "$work/vulkan.def" -l "$work/vulkan.a"
    "$compiler" -shared -static -s -Wl,--no-insert-timestamp,--gc-sections,--kill-at \
        -o "$out/$dll" "$work/runtime.o" "$work/WinXrApiUDP.o" "$work/vulkan.a" \
        -ld3d11 -ld3d12 -ldxgi -ldxguid -ld3dcompiler -lopengl32 -ldwmapi -lws2_32 -lgdi32 -luser32 -lole32 -luuid
}

build_guest i686 openxr_wxr32.dll i386
build_guest x86_64 openxr_wxr.dll i386:x86-64
