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

1. Check out the pinned OpenXR-SDK and SDL submodules. Build `app/src/main/cpp`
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
   Keep native library extraction enabled. Do not package a second APK.
4. Call `EmbeddedRuntime.prepare` on a worker thread. It streams the signed
   `runtime/imagefs.tzst` and the three `runtime/contents/` archives for
   Proton 11 ARM64EC, OXRWXR and OpenComposite. It returns the private C drive.
   Attach the game, then call `EmbeddedRuntime.launch` to make the explicit
   headset intent. The optional result receiver gets a binder for detecting
   VR process exit. Only the C drive is mapped by default.

This branch uses the upstream GPL license. Third-party components, guest
profiles and their distribution terms remain separate. See [LICENSE](LICENSE).
