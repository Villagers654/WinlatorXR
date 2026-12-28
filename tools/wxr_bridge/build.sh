#!/bin/sh
#
# Builds both halves of the bridge:
#   build/wxr_bridge.dll  arm64ec PE, stamped as a Wine builtin
#   build/i386/wxr_bridge.dll  i386 PE for 32-bit games, stamped the same
#   build/wxr_bridge.so   aarch64 bionic unixlib
#
#   LLVM_MINGW=/path/to/llvm-mingw \
#   ANDROID_NDK=/path/to/ndk \
#   WINE_SRC=/path/to/proton-wine \     # checkout of proton_11.0-2
#   WINE_LIB=/path/to/lib/wine/aarch64-unix \   # that build's unix libs, for ntdll.so
#   ./build.sh
#
# The unixlib speaks the wineserver protocol directly, so WINE_SRC must be the
# exact branch the installed Proton was built from.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/build"}
mkdir -p "$out"

: "${LLVM_MINGW:?set LLVM_MINGW}"
: "${ANDROID_NDK:?set ANDROID_NDK}"
: "${WINE_SRC:?set WINE_SRC}"
: "${WINE_LIB:?set WINE_LIB}"

"$LLVM_MINGW/bin/arm64ec-w64-mingw32-clang" -O2 -Wall -Wextra -shared -Wl,--no-insert-timestamp,-s \
    -o "$out/wxr_bridge.dll" "$here/wxr_bridge_pe.c"

# ntdll only hands a unixlib to a DLL carrying Wine's builtin signature at
# offset 64 of the DOS header, which is what winebuild --builtin writes. The
# server compares the terminating NUL too.
printf 'Wine builtin DLL\000' | dd of="$out/wxr_bridge.dll" bs=1 seek=64 conv=notrunc 2>/dev/null

# 32-bit games load this one from lib/wine/i386-windows; --kill-at keeps the export undecorated.
mkdir -p "$out/i386"
"$LLVM_MINGW/bin/i686-w64-mingw32-clang" -O2 -Wall -Wextra -shared -Wl,--no-insert-timestamp,-s -Wl,--kill-at \
    -o "$out/i386/wxr_bridge.dll" "$here/wxr_bridge_pe.c"
printf 'Wine builtin DLL\000' | dd of="$out/i386/wxr_bridge.dll" bs=1 seek=64 conv=notrunc 2>/dev/null

cc=""
for candidate in \
    "$ANDROID_NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe" \
    "$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" \
    "$ANDROID_NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/clang"; do
    if [ -f "$candidate" ]; then cc=$candidate; break; fi
done
[ -n "$cc" ] || { echo "no clang under $ANDROID_NDK" >&2; exit 1; }

# Wine regenerates this header at build time. The checked-in one can lag
# server/protocol.def. Generate a private copy without touching the checkout.
WINE_SRC=$(cd "$WINE_SRC" && pwd)
protocol="$out/protocol"
mkdir -p "$protocol/include/wine" "$protocol/server"
cp "$WINE_SRC/include/wine/server_protocol.h" "$protocol/include/wine/"
cp "$WINE_SRC/server/protocol.def" "$protocol/server/"
(cd "$protocol" && perl "$WINE_SRC/tools/make_requests")

# Match the Android API used by Proton 11's own Unix libraries.
"$cc" --target=aarch64-linux-android28 -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -shared \
    -Wno-macro-redefined -Wno-missing-field-initializers -D__WINESRC__ -DWINE_UNIX_LIB \
    -I"$protocol/include" -I"$WINE_SRC/include" -I"$here/../../app/src/main/cpp/xr" \
    -o "$out/wxr_bridge.so" "$here/wxr_bridge_unix.c" \
    "$WINE_LIB/ntdll.so" -lnativewindow -ldl -Wl,-z,defs,-z,max-page-size=16384,-s

echo "  -> $out/wxr_bridge.dll"
echo "  -> $out/i386/wxr_bridge.dll"
echo "  -> $out/wxr_bridge.so"
