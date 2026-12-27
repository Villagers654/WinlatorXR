set -euo pipefail
bin=$LLVM_MINGW/bin
inc=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include
root=$PWD/build
ln -s "$inc/vulkan" "$root/guest/vulkan"
ln -s "$inc/vk_video" "$root/guest/vk_video"
for arch in i686 x86_64; do
  machine=i386
  [ "$arch" = i686 ] || machine=i386:x86-64
  dest="$root/$arch"
  mkdir "$dest"
  cxx="$bin/$arch-w64-mingw32-clang++"
  "$cxx" -static -shared -Wl,--kill-at check/bridge.cpp -o "$dest/wxr_bridge.dll"
  "$cxx" -std=c++17 -O2 -D_WIN32_WINNT=0x0a00 -D_CRT_SECURE_NO_WARNINGS \
      -Itools/wxr_bridge -Iapp/src/main/cpp/OpenXR-SDK/include -Ibuild/guest \
      -c check/client.cpp -o "$dest/test.o"
  {
    printf 'LIBRARY vulkan-1.dll\nEXPORTS\n'
    "$bin/llvm-nm" --undefined-only "$dest/test.o" |
      sed -En 's/^.*[[:space:]](__imp_)?_?(vk[A-Z][A-Za-z0-9_]*(@[0-9]+)?)$/\2/p' | sort -u
  } > "$dest/vulkan.def"
  "$bin/llvm-dlltool" -m "$machine" -k -d "$dest/vulkan.def" -l "$dest/vulkan.a"
  "$cxx" -static -Wl,--kill-at -o "$dest/client.exe" "$dest/test.o" "$dest/vulkan.a" \
    -ld3d11 -ld3d12 -ldxgi -ldxguid -lgdi32 -luser32 -luuid -lole32
  cp build/guest/*.dll "$dest"
done

sudo apt-get -qq update > "$root/apt.log" 2>&1 || tail -n 12 "$root/apt.log"
sudo apt-get -q -y --no-install-recommends install libvulkan1 mesa-vulkan-drivers xvfb xauth libxcomposite1 libxrandr2 libasound2t64 libfreetype6 fonts-dejavu-core libxinerama1 libxcursor1 libxi6 > "$root/apt.log"
cd "$root"
curl -fsSL --retry 3 -o ge.tar.gz https://github.com/GloriousEggroll/proton-ge-custom/releases/download/GE-Proton11-20/GE-Proton11-20-x86_64.tar.gz
echo '7a5212a5ef8329daebd726afa45db6281f8e9d7d7b1f9da17db3020f8c22bff1  ge.tar.gz' | sha256sum -c -
tar -xzf ge.tar.gz
ge=$(dirname "$(dirname "$(find "$root"/GE* -name wineserver -path '*/files/bin/*' -print -quit)")")
ls -l "$ge/bin"
export DISPLAY=:97 WINEDEBUG=-all,err+all WINEPREFIX="$root/prefix" LP_NUM_THREADS=3 DXVK_LOG_LEVEL=warn VKD3D_DEBUG=warn
export WINEDLLOVERRIDES="winemenubuilder.exe,mscoree,mshtml=d"
export VK_DRIVER_FILES=$(find /usr/share/vulkan/icd.d -name 'lvp_icd*.json' -print -quit)
test -s "$VK_DRIVER_FILES"
Xvfb :97 -screen 0 1024x768x24 -nolisten tcp -ac > "$root/xvfb.log" 2>&1 &
display=$!
python3 -u ../check/host.py > "$root/peer.log" 2>&1 &
peer=$!
export PATH=$ge/bin:$PATH
wine="$ge/bin/wine"
trap 'wineserver -k || true; kill "$display" "$peer" || true; tail -12 "$root/peer.log"' EXIT
mkdir -p "$WINEPREFIX"
cp -a "$ge/share/default_pfx/." "$WINEPREFIX/"
wineserver -p600 || echo "Server started"
ls -d "$WINEPREFIX"/drive_c/windows/{system32,syswow64}
ldd "$ge/lib/wine/x86_64-unix/winevulkan.so" | grep 'not found' || :
timeout 60 "$wine" cmd /c ver || { status=$?; echo "prefix creation exited $status"; test -d "$WINEPREFIX/drive_c"; }
cfg="$root/driveD/Winlator/oxrwxr"
mkdir -p "$cfg/logs" /tmp/xr
ln -sfn "$root/driveD" "$WINEPREFIX/dosdevices/d:"
printf 'PICO\nPICO 4\n13\n2025\n1024x768\n61x59\nBINARY_UDP\n' > /tmp/xr/system
export WINEDLLOVERRIDES="dxgi,d3d11,d3d12,d3d12core=n,b;$WINEDLLOVERRIDES"
failures=0
exercise() {
  local arch=$1 driver=$2 api=$3 mode=$4 flag=true src=syswow64 lib=i386-windows
  echo "TEST $arch $driver $api $mode"
  cd "$root/$arch"
  if [ "$arch" = x86_64 ]; then src=system32; lib=x86_64-windows; fi
  if [ "$mode" = preview ]; then flag=false; fi
  printf 'direct_transport=%s\n' "$flag" > "$cfg/conf.txt"
  : > "$cfg/logs/openxr_wxr.log"
  if [ "$driver" = ge ]; then
    cp "$ge/lib/wine/dxvk/$lib/"{dxgi,d3d11}.dll .
    cp "$ge/lib/wine/vkd3d-proton/$lib/"d3d12*.dll .
  elif [ "$driver" != vk ]; then
    cp "$root/$driver/$src/"{dxgi,d3d11}.dll .
  fi
  local status=0
  timeout -k 3 65 "$wine" ./client.exe "$api" "$mode" > smoke.log 2>&1 || status=$?
  if [ "$status" = 0 ] && grep -q '^PASS ' smoke.log; then
    grep -E '^PASS |^preview |^GPU handle' smoke.log
  else
    failures=$((failures+1))
    echo "Failed $arch $driver $api $mode status=$status"
    head -n 20 smoke.log
    grep -E 'FAIL |returned |err:|[Uu]nhandled |Starting |^format=|^preview ' smoke.log | tail -n 8 || :
    tail -n 14 "$cfg/logs/openxr_wxr.log"
    tail -n 8 "$root/peer.log"
    if [ "$status" = 124 ] || [ "$status" = 137 ]; then wineserver -k || :; fi
    if [ "$failures" -ge 6 ]; then exit 1; fi
  fi
}
exercise i686 sarek 11 probe
exercise x86_64 vk vk upload
exercise i686 dxvk 11 probe
exercise i686 vk vk upload
exercise i686 vk vk2 upload
exercise x86_64 ge 11 probe
exercise x86_64 ge 12 upload
exercise i686 ge 12 upload
exercise x86_64 vk vk2 upload
exercise i686 sarek 11 preview
exercise i686 dxvk 11 outage
exercise x86_64 ge 12 preview
exercise x86_64 vk vk preview
test "$failures" -eq 0
