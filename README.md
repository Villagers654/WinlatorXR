# WinlatorXR embedded runtime

The `runtime` branch adapts [WinlatorXR dawn-42](https://github.com/WinlatorXR/WinlatorXR/commit/39b270c6401a69e7c28ea6ffd61de3dbac9e9b1e)
for use inside an Android headset launcher. It builds an ARM64 PC VR runtime
without the standalone launcher, stores or installer UI. The upstream application
is available on `cmod_bionic`.

## Host integration

The host and runtime form one Android application. The host supplies the only
launcher activity. The OpenXR activity runs in its own task and private
`:vr_process` process so that closing Wine leaves the launcher running. Both
processes have the same Android UID. Only launch trusted games.

1. Check out the pinned OpenXR-SDK, SDL and XZ Embedded submodules. Build `app/src/main/cpp`
   with Android NDK r30, CMake and Ninja, targeting `arm64-v8a` and API 29.
   Install the `Runtime` CMake component into a staging folder. SDL supplies
   headers only. The game environment supplies its own SDL shared library.
2. With JDK 21, Android SDK 36 and build tools 37.0.0, run
   `./gradlew --no-configuration-cache :app:assembleRelease` with project
   properties `hostId`, `hostVersion`, `hostVersionCode` and `hostDir`.
   The absolute host directory contains `AndroidManifest.xml`, `java/`,
   `res/` and `host.pro`. Use fully qualified host component names.
   The unsigned base APK is written under `hostDir/gradle-build/outputs/apk/release`.
3. Before alignment and signing, the host adds its native libraries, the CMake
   install tree under `lib/` and the curated game assets under `assets/`.
   The runtime targets SDK 36. Install the Proton 11 ARM64EC programs
   `bin/wineserver` and `lib/wine/aarch64-unix/wine-preloader` under
   `lib/arm64-v8a/` as `libwineserver.so` and `libwine_preloader.so`.
   The CMake install already includes the host-aware `libwine_loader.so`.
   The API 29 build also installs `libandroid10.so`. Wine loads it only on
   Android 10 so the bundled GStreamer and FFmpeg libraries can use file
   metadata and the NDK unwinder. Newer versions use Bionic directly.
   Keep native library extraction enabled and preserve the rest of the
   Proton tree, including both Windows architectures and the NLS tables.
4. Call `EmbeddedRuntime.prepare(context, progress, dxvk)` on a worker thread.
   Pass `auto` for the headset default or `dxvk` or `sarek` for a game override.
   The callback receives the percentage of
   the bundled archives read and returns false to cancel. Provide each tar archive as a single XZ stream with CRC64 and a dictionary up to 64 MiB.
   The decoder supports the ARM64 and x86 BCJ filters. The two content
   packages retain their `.wcp` names. Package the signed
   `runtime/imagefs.txz` and the two `runtime/contents/` archives for
   Proton 11 ARM64EC and OpenComposite without ZIP recompression.
   Build the [Windows runtime and Wine bridge](tools/oxrwxr) from this checkout
   and supply them as `runtime/oxrwxr.txz` in the same format. Supply the prefix as
   `runtime/prefix.txz` with only the C drive mapping. The initial setup
   shares unchanged Wine libraries through relative symbolic links, with
   a copy fallback on filesystems that cannot create them. Also store the
   Windows launch helpers (`container_pattern_common.txz`), PulseAudio,
   FEXCore, Vulkan wrapper, graphics libraries, DXVK and VKD3D archives
   without ZIP recompression. Setup installs and checks these before it
   returns the private C drive. Interrupted setup can be retried.
   The private D drive holds OXRWXR settings.
   Z maps only to a private exchange drive. Both clients use `Z:/tmp/xr`
   for display and tracking negotiation and IPv4 loopback for input.
5. Attach the game and call `EmbeddedRuntime.launch` with a stable game ID,
   a Windows executable path, arguments and the direct transport setting.
   Launch its explicit intent from the foreground host. The result receiver
   gets a binder that reports VR process death and a control receiver for
   requesting shutdown. Launch parameters stay in the private intent.
   Changes to the in-session XR settings persist per game.
6. To track presentation, handle `EmbeddedRuntime.SUBMITTED` in that receiver.
   The `FRAME_CONTENT` mask reports the first successful OpenXR submission
   for each of `DIRECT_STEREO`, `DIRECT_PANEL` and `STEREO_PREVIEW`. Multiple
   layers can arrive together. Frames with rendering suppressed do not count.

This branch uses the upstream GPL license. Third-party components, guest
profiles and their distribution terms remain separate. See [LICENSE](LICENSE).
