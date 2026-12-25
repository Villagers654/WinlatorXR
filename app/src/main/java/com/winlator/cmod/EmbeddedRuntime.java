// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod;

import android.content.Context;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.content.res.AssetManager;
import android.os.Binder;
import android.os.Bundle;
import android.os.ResultReceiver;

import com.winlator.cmod.container.Container;
import com.winlator.cmod.container.ContainerManager;
import com.winlator.cmod.contents.ContentsManager;
import com.winlator.cmod.core.AppUtils;
import com.winlator.cmod.core.DefaultVersion;
import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.KeyValueSet;
import com.winlator.cmod.core.TarCompressorUtils;
import com.winlator.cmod.core.WineThemeManager;
import com.winlator.cmod.core.WineUtils;
import com.winlator.cmod.xenvironment.ImageFs;
import com.winlator.cmod.xenvironment.ImageFsInstaller;
import com.winlator.xr.utils.PcvrRuntime;
import com.winlator.xr.utils.XrDevice;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.HashMap;
import java.util.Map;
import java.util.function.BooleanSupplier;
import java.util.function.IntPredicate;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** One private Proton prefix. All executable assets come from the signed application. */
public final class EmbeddedRuntime {
    private static final String PROTON = "Proton-11.0-2-arm64ec-7";
    private static final String IMAGE = "runtime/imagefs.tzst";
    private static final String OXR = "runtime/contents/OXRWXR_v41.wcp";
    private static final String COMPOSITE = "runtime/contents/OpenComposite_v25.wcp";
    private static final String WINE = "runtime/contents/proton-11.0-2-arm64ec-wxr-vr.wcp";
    private static final String PREFIX = "runtime/prefix.tzst";
    private static final String FEX = "fexcore/fexcore-" + DefaultVersion.PROTON11_FEXCORE + ".tzst";
    private static final String COMMON = "container_pattern_common.tzst";
    private static final String AUDIO = "pulseaudio.tzst";
    private static final String WRAPPER = "graphics_driver/" + DefaultVersion.PROTON11_GRAPHICS_DRIVER + ".tzst";
    private static final String GRAPHICS = "graphics_driver/extra_libs.tzst";
    private static final String DXVK = "dxwrapper/dxvk-" + DefaultVersion.PROTON11_DXVK + ".tzst";
    private static final String VKD3D = "dxwrapper/vkd3d-" + DefaultVersion.PROTON11_VKD3D + ".tzst";
    private static final String[] PROFILE = {FEX, COMMON, AUDIO, WRAPPER, GRAPHICS, DXVK, VKD3D};

    /** Optional status text in the language chosen in the host app. */
    public static final String STARTING_TEXT = "com.winlator.xr.STARTING_TEXT";
    public static final String CLOSING_TEXT = "com.winlator.xr.CLOSING_TEXT";
    public static final String SESSION = "com.winlator.xr.SESSION";
    public static final int STARTED = 1;
    public static final int FINISH = 2;
    public static final int START_FAILED = 3;
    public static final int DETACH = 4;
    public static final String OWNER = "com.winlator.xr.OWNER";
    public static final String XR_RESULT = "com.winlator.xr.RESULT";
    public static final String CONTROL = "com.winlator.xr.CONTROL";

    private EmbeddedRuntime() {}

    public static File drive(Context context) {
        return new File(ImageFs.find(context).getRootDir(), "home/xuser-1/.wine/drive_c");
    }

    // The Windows OpenXR runtime looks for Z:/tmp/xr. Give it its own
    // exchange drive, without mapping the system image or Android storage.
    public static File xrDirectory(Context context) {
        return new File(drive(context).getParentFile(), "drive_z/tmp/xr");
    }

    public static Intent launch(Context context, String game, String executable,
                                String arguments, boolean direct, ResultReceiver receiver) {
        Bundle owner = new Bundle();
        if (receiver != null) owner.putBinder(OWNER, new Binder());
        return new Intent(context, XrDevice.getRuntime())
                .putExtras(owner)
                .putExtra("game", game)
                .putExtra("executable", executable)
                .putExtra("arguments", arguments)
                .putExtra("direct", direct)
                .putExtra(SESSION, receiver)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
    }

    /** Run on a worker. Return false from progress (archive percentage) to cancel. */
    public static synchronized File prepare(Context context, IntPredicate progress) throws IOException {
        Context app = context.getApplicationContext();
        Setup setup = new Setup(app.getAssets(), progress);
        try {
            setup.check();
            ImageFs image = ImageFs.find(app);
            installImage(image, setup);
            ContentsManager contents = new ContentsManager(app);
            contents.syncContents();
            File xr = install(app, contents, OXR, "OXRWXR-OXRWXR_v41-41", setup);
            File vr = install(app, contents, COMPOSITE, "OpenComposite-OpenComposite_v25-25", setup);
            File proton = install(app, contents, WINE, PROTON, setup);
            setup.check();
            linkPrograms(app, proton);
            ContainerManager manager = new ContainerManager(app);
            Container container = manager.getContainerById(1);
            if (container == null) {
                JSONObject data = new JSONObject()
                        .put("name", "PC VR").put("wineVersion", PROTON).put("drives", "")
                        .put("emulator", Container.DEFAULT_EMULATOR)
                        .put("wincomponents", Container.DEFAULT_WINCOMPONENTS.replace("=1", "=0"))
                        .put("dxwrapperConfig", Container.defaultDXWrapperConfig(
                                DefaultVersion.PROTON11_DXVK, DefaultVersion.PROTON11_VKD3D))
                        .put("graphicsDriver", DefaultVersion.PROTON11_GRAPHICS_DRIVER)
                        .put("graphicsDriverConfig", Container.defaultGraphicsDriverConfig(DefaultVersion.PROTON11_WRAPPER))
                        .put("fexcoreVersion", DefaultVersion.PROTON11_FEXCORE)
                        .put("envVars", DefaultVersion.PROTON11_ENV_VARS);
                try (InputStream prefix = setup.open(PREFIX)) {
                    container = manager.createContainer(data, proton, prefix, setup);
                }
            }
            File drive = drive(app);
            File expected = new File(app.getFilesDir().getCanonicalFile(), "imagefs/home/xuser-1/.wine/drive_c");
            if (container == null || container.id != 1 || !container.getConfigFile().isFile()
                    || !PROTON.equals(container.getWineVersion()) || !drive.isDirectory()
                    || !drive.getCanonicalFile().equals(expected))
                throw new IOException("Could not prepare drive C. Check free space and retry.");
            setup.check();
            if (ContainerManager.hasSetupLinks(drive)) {
                try (InputStream source = setup.open(WINE)) {
                    ContainerManager.restoreSetupFiles(source, proton, drive);
                }
            }
            mountDrives(drive.toPath().getParent());
            manager.activateContainer(container);
            installProfile(app, setup, container, image.getRootDir(), drive);
            setup.check();
            linkLibraries(xr, new File(drive, "oxrwxr"), "openxr_wxr.dll", "openxr_wxr32.dll");
            linkLibraries(vr, new File(drive, "OpenComposite/Runtime/bin"), "vrclient.dll", "vrclient_x64.dll");
            PcvrRuntime.prepare(app, drive);
            prepareRegistry(app, image, container, setup);
            setup.check();
            return drive;
        } catch (JSONException | RuntimeException | LinkageError failure) {
            throw new IOException("Could not prepare the headset runtime.", failure);
        }
    }

    // Prepare the shared prefix on the host worker, before starting the XR
    // session. Per-game overrides still belong to XServerDisplayActivity.
    private static void prepareRegistry(Context app, ImageFs image, Container container, Setup setup)
            throws IOException {
        String appVersion = String.valueOf(AppUtils.getVersionCode(app));
        String imgVersion = String.valueOf(image.getVersion());
        boolean update = !appVersion.equals(container.getExtra("appVersion"))
                || !imgVersion.equals(container.getExtra("imgVersion"));
        boolean changed = false;
        setup.check();
        if (update) {
            WineUtils.applySystemTweaks(app);
            container.putExtra("graphicsDriver", null);
            container.putExtra("appVersion", appVersion);
            container.putExtra("imgVersion", imgVersion);
            changed = true;
        }

        String components = container.getWinComponents();
        if (!components.equals(container.getExtra("wincomponents"))) {
            File registry = new File(container.getRootDir(), ".wine/system.reg");
            for (String[] component : new KeyValueSet(components)) {
                setup.check();
                // Only built-in Wine components ship in the headset profile.
                WineUtils.overrideWinComponentDlls(app, container, component[0], false);
                WineUtils.setWinComponentRegistryKeys(registry, component[0], false, app);
            }
            container.putExtra("wincomponents", components);
            changed = true;
        }

        String theme = WineThemeManager.DEFAULT_DESKTOP_THEME;
        if (update || !theme.equals(container.getExtra("desktopTheme"))) {
            setup.check();
            WineThemeManager.apply(app);
            container.setDesktopTheme(theme);
            container.putExtra("desktopTheme", theme);
            changed = true;
        }
        if (container.getExtra(WineUtils.SERVICE_PROFILE).isEmpty()) {
            setup.check();
            byte startup = container.getStartupSelection();
            WineUtils.changeServicesStatus(container, startup != Container.STARTUP_SELECTION_NORMAL);
            container.putExtra(WineUtils.SERVICE_PROFILE, String.valueOf(startup));
            changed = true;
        }
        if (changed) container.saveData();
    }

    // Android 10+ restricts execution in writable app data. Link Wine's
    // conventional paths to the programs installed with the APK.
    // An app update can change nativeLibraryDir without touching the prefix.
    private static void linkPrograms(Context app, File proton) throws IOException {
        Path lib = new File(app.getApplicationInfo().nativeLibraryDir).toPath();
        Path unix = proton.toPath().resolve("lib/wine/aarch64-unix");
        linkProgram(unix.resolve("wine"), lib.resolve("libwine_loader.so"));
        linkProgram(unix.resolve("wine-preloader"), lib.resolve("libwine_preloader.so"));
        linkProgram(proton.toPath().resolve("bin/wineserver"), lib.resolve("libwineserver.so"));
    }

    private static void linkProgram(Path link, Path installed) throws IOException {
        if (!Files.isExecutable(installed))
            throw new IOException("Missing installed runtime program " + installed.getFileName());
        link(link, installed);
    }

    private static void link(Path link, Path installed) throws IOException {
        if (Files.isSymbolicLink(link) && Files.readSymbolicLink(link).equals(installed)) return;
        Path replacement = link.resolveSibling(link.getFileName() + ".new");
        Files.deleteIfExists(replacement);
        Files.createSymbolicLink(replacement, installed);
        Files.move(replacement, link, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }

    // Keep a single installed copy of the Windows runtimes, as with Wine's system DLLs.
    private static void linkLibraries(File source, File target, String... names) throws IOException {
        Files.createDirectories(target.toPath());
        for (String name : names) {
            File library = new File(source, name);
            if (!library.isFile() || library.length() == 0) throw new IOException("Missing " + name);
            link(target.toPath().resolve(name), library.toPath());
        }
    }

    // A host can update its assets without changing the Android version code.
    // Read the signed APK's ZIP directory so a repeat launch never decompresses
    // an archive just to decide whether to refresh the installed files.
    private static String profileRevision(Context app) throws IOException {
        StringBuilder revision = new StringBuilder().append(AppUtils.getVersionCode(app));
        try (ZipFile apk = new ZipFile(app.getApplicationInfo().sourceDir)) {
            for (String name : PROFILE) {
                ZipEntry file = apk.getEntry("assets/" + name);
                if (file == null) throw new IOException("Missing PC VR component " + name);
                revision.append('/').append(name).append(':').append(file.getCrc());
            }
        }
        return revision.toString();
    }

    // Finish all required overlays before handing control to the VR activity.
    // Only the selected device's DXVK build is installed. VKD3D adds the
    // separate D3D12 DLLs, so games using either API can share this prefix.
    private static void installProfile(Context app, Setup setup, Container container,
                                       File root, File drive) throws IOException {
        File windows = new File(drive, "windows");
        File system = new File(windows, "system32");
        File pulse = new File(app.getFilesDir(), "pulseaudio");
        String revision = profileRevision(app);
        String installed = container.getExtra("pcvrFiles");
        if (revision.equals(installed) && profileReady(root, windows, pulse)) return;
        if (!installed.isEmpty()) {
            // An interrupted update must not leave the old profile marked ready.
            container.putExtra("pcvrFiles", null);
            container.saveData();
        }
        setup.unpack(FEX, system, "FEXCore");
        setup.unpack(COMMON, root, "the Windows launch helper");
        setup.unpack(AUDIO, pulse, "the audio driver");
        setup.unpack(WRAPPER, root, "the Vulkan wrapper");
        setup.unpack(GRAPHICS, root, "the graphics libraries");
        setup.unpack(DXVK, windows, "DXVK");
        setup.unpack(VKD3D, windows, "VKD3D");
        setup.check();
        if (!profileReady(root, windows, pulse))
            throw new IOException("The installed PC VR files are incomplete. Check free space and try again.");
        container.putExtra("pcvrFiles", revision);
        container.saveData();
    }

    private static boolean profileReady(File root, File windows, File pulse) {
        for (String name : new String[]{"winhandler.exe", "system32/libarm64ecfex.dll", "system32/libwow64fex.dll",
                "system32/d3d11.dll", "syswow64/d3d11.dll", "system32/d3d12.dll", "syswow64/d3d12.dll"})
            if (new File(windows, name).length() == 0) return false;
        return new File(pulse, "modules/arm64/module-native-protocol-unix.so").length() > 0
                && new File(pulse, "modules/arm64/module-aaudio-sink.so").length() > 0
                && new File(root, "usr/lib/libvulkan_wrapper.so").length() > 0
                && new File(root, "usr/lib/libutil_layer.so").length() > 0;
    }

    private static void mountDrives(Path prefix) throws IOException {
        Path devices = prefix.resolve("dosdevices");
        Path settings = prefix.resolve("drive_d");
        Path exchange = prefix.resolve("drive_z");
        Path xr = exchange.resolve("tmp/xr");
        for (Path dir : new Path[]{devices, settings, exchange, xr.getParent(), xr}) {
            if (!Files.exists(dir, LinkOption.NOFOLLOW_LINKS)) Files.createDirectory(dir);
            if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS))
                throw new IOException("Invalid PC VR drive directory");
        }
        // Clear stale handshake files before either side can start. A renderer
        // starting after the Windows client must not delete its version request.
        for (String name : new String[]{"version", "vr", "sbs", "system", "mask"})
            Files.deleteIfExists(xr.resolve(name));
        // Refuse a real directory or file in place of an unexpected mapping.
        try (DirectoryStream<Path> drives = Files.newDirectoryStream(devices, "[A-Za-z]:")) {
            for (Path drive : drives) {
                String name = drive.getFileName().toString();
                if (!Files.isSymbolicLink(drive)) throw new IOException("Invalid drive " + name);
                if (!name.equals("c:") && !name.equals("d:") && !name.equals("z:")) Files.delete(drive);
            }
        }
        link(devices.resolve("c:"), new File("../drive_c").toPath());
        link(devices.resolve("d:"), new File("../drive_d").toPath());
        link(devices.resolve("z:"), new File("../drive_z").toPath());
    }

    // AssetManager streams these stored archives in order. Count the bytes
    // consumed, including components already installed on a previous attempt.
    private static final class Setup implements BooleanSupplier {
        private final AssetManager assets;
        private final IntPredicate progress;
        private final Map<String, Long> offsets = new HashMap<>();
        private long done, total;

        Setup(AssetManager assets, IntPredicate progress) {
            this.assets = assets;
            this.progress = progress;
        }

        @Override public boolean getAsBoolean() {
            return progress.test(total == 0 ? 0 : (int) (100 * done / total));
        }

        void check() throws IOException {
            if (!getAsBoolean()) throw new IOException("Runtime preparation cancelled.");
        }

        void unpack(String name, File destination, String label) throws IOException {
            try (InputStream source = open(name)) {
                if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, source, destination))
                    throw new IOException("Could not unpack " + label + ". Check free space and try again.");
            }
        }

        private void measure(String... files) throws IOException {
            for (String file : files) {
                try (AssetFileDescriptor fd = assets.openFd(file)) {
                    offsets.put(file, total);
                    total += fd.getLength();
                }
            }
        }

        InputStream open(String name) throws IOException {
            if (offsets.isEmpty()) {
                measure(IMAGE, OXR, COMPOSITE, WINE, PREFIX);
                measure(PROFILE);
            }
            done = offsets.get(name);
            check();
            return new FilterInputStream(assets.open(name, AssetManager.ACCESS_STREAMING)) {
                @Override public int read(byte[] buffer, int offset, int length) throws IOException {
                    check();
                    int n = super.read(buffer, offset, length);
                    if (n > 0) done += n;
                    return n;
                }
            };
        }
    }

    private static void installImage(ImageFs image, Setup setup) throws IOException {
        if (image.isValid() && image.getVersion() == ImageFsInstaller.LATEST_VERSION) return;
        if (image.getRootDir().exists())
            throw new IOException("The existing headset runtime needs repair. Your game data has been kept.");
        File stage = new File(image.getRootDir().getParentFile(), "imagefs.install");
        if (stage.exists() && !FileUtils.delete(stage)) throw new IOException("Cannot clear incomplete runtime.");
        Files.createDirectory(stage.toPath());
        try (InputStream input = setup.open(IMAGE)) {
            if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, input, stage))
                throw new IOException("Could not unpack the headset runtime. Check free space.");
            ImageFs next = ImageFs.find(stage);
            next.createImgVersionFile(ImageFsInstaller.LATEST_VERSION);
            if (!next.isValid() || next.getVersion() != ImageFsInstaller.LATEST_VERSION)
                throw new IOException("Could not save the headset runtime version.");
            Path fonts = new File(stage, "usr/share/fonts").toPath();
            Path cjk = new File("/system/fonts/NotoSansCJK-Regular.ttc").toPath();
            if (Files.isReadable(cjk)) {
                Files.createDirectories(fonts);
                Files.createSymbolicLink(fonts.resolve(cjk.getFileName()), cjk);
            }
            setup.check();
            Files.move(stage.toPath(), image.getRootDir().toPath(), StandardCopyOption.ATOMIC_MOVE);
        } finally {
            if (stage.exists()) FileUtils.delete(stage);
        }
    }

    private static File install(Context app, ContentsManager manager, String file, String entry,
                                Setup setup) throws IOException {
        if (manager.getProfileByEntryName(entry) == null) {
            try (InputStream source = setup.open(file)) {
                manager.installBundled(source, entry);
            }
            manager.syncContents();
        }
        if (manager.getProfileByEntryName(entry) == null)
            throw new IOException("Missing headset runtime component " + entry);
        return ContentsManager.getInstallDir(app, manager.getProfileByEntryName(entry));
    }
}
