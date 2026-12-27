set -euo pipefail
mkdir -p build/{proton,dxvk,sarek}
curl -fsSL --retry 3 -o build/dawn.apk \
  https://github.com/WinlatorXR/WinlatorXR/releases/download/winlatorxr_dawn42/WinlatorXR-dawn-42.apk
echo '94416eafc629a3a6a8937d0098c577b6020f7a5f9e25f47e3338d5accdf7eedb  build/dawn.apk' | sha256sum -c -
unzip -p build/dawn.apk assets/dxwrapper/dxvk-2.6.2-binsem-gplasync-arm64ec.tzst | tar --zstd -xf - -C build/dxvk
unzip -p build/dawn.apk assets/dxwrapper/dxvk-1.12.-sarek-async-0.tzst | tar --zstd -xf - -C build/sarek
find build/{dxvk,sarek} \( -iname d3d11.dll -o -iname dxgi.dll \) -exec file {} \;
unzip -p build/dawn.apk assets/contents/proton-11.0-2-arm64ec-wxr-vr.wcp | tar --zstd -xf - -C build/proton --wildcards '*aarch64-unix/ntdll.so'
export WINE_LIB=$(dirname "$(find "$PWD/build/proton" -name ntdll.so -print -quit)")
export WINE_SRC=$PWD/proton
sh tools/wxr_bridge/build.sh build/bridge
for f in build/bridge/{,i386/}wxr_bridge.dll; do
  file "$f"
  "$LLVM_MINGW/bin/llvm-readobj" --coff-exports "$f" | grep 'Name: WxrBridgeCall$'
  test "$(dd if="$f" bs=1 skip=64 count=16 status=none)" = "Wine builtin DLL"
done
readelf -d build/bridge/wxr_bridge.so | grep NEEDED
readelf -Ws build/bridge/wxr_bridge.so | grep unix_call
sha256sum build/bridge/{,i386/}*.dll build/bridge/*.so
