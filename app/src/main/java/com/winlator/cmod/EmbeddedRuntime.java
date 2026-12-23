// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod;

import android.content.Context;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.content.res.AssetManager;
import android.os.ResultReceiver;

import com.winlator.cmod.container.Container;
import com.winlator.cmod.container.ContainerManager;
import com.winlator.cmod.contents.ContentsManager;
import com.winlator.cmod.core.DefaultVersion;
import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.TarCompressorUtils;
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

/** One private Proton prefix. All executable assets come from the signed application. */
public final class EmbeddedRuntime {
    private static final String PROTON = "Proton-11.0-2-arm64ec-7";
    private static final String IMAGE = "imagefs.tzst";
    private static final String OXR = "contents/OXRWXR_v41.wcp";
    private static final String COMPOSITE = "contents/OpenComposite_v25.wcp";
    private static final String WINE = "contents/proton-11.0-2-arm64ec-wxr-vr.wcp";
    private static final String PREFIX = "prefix.tzst";
    public static final String SESSION = "com.winlator.xr.SESSION";
    public static final int STARTED = 1;
    public static final int FINISH = 2;
    public static final int START_FAILED = 3;
    public static final String XR_RESULT = "com.winlator.xr.RESULT";
    public static final String CONTROL = "com.winlator.xr.CONTROL";

    private EmbeddedRuntime() {}

    public static File drive(Context context) {
        return new File(ImageFs.find(context).getRootDir(), "home/xuser-1/.wine/drive_c");
    }

    public static Intent launch(Context context, String game, String executable,
                                String arguments, boolean direct, ResultReceiver receiver) {
        return new Intent(context, XrDevice.getRuntime())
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
            mountDrives(drive.toPath().getParent());
            installFexCore(app, container);
            setup.check();
            linkLibraries(xr, new File(drive, "oxrwxr"), "openxr_wxr.dll", "openxr_wxr32.dll");
            linkLibraries(vr, new File(drive, "OpenComposite/Runtime/bin"), "vrclient.dll", "vrclient_x64.dll");
            PcvrRuntime.prepare(app, drive);
            setup.check();
            return drive;
        } catch (JSONException | RuntimeException | LinkageError failure) {
            throw new IOException("Could not prepare the headset runtime.", failure);
        }
    }

    // Android 10+ restricts executing programs in writable app data. Make
    // Wine's conventional paths point at the copies installed with the APK.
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

    private static void installFexCore(Context context, Container container) throws IOException {
        String version = container.getFEXCoreVersion();
        File target = new File(container.getRootDir(), ".wine/drive_c/windows/system32");
        File arm = new File(target, "libarm64ecfex.dll");
        File wow = new File(target, "libwow64fex.dll");
        if (version.equals(container.getExtra("fexcoreVersion")) && arm.length() > 0 && wow.length() > 0) return;
        if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context,
                "fexcore/fexcore-" + version + ".tzst", target) || arm.length() == 0 || wow.length() == 0)
            throw new IOException("Could not install FEXCore");
        container.putExtra("fexcoreVersion", version);
        container.saveData();
    }

    private static void mountDrives(Path prefix) throws IOException {
        Path devices = prefix.resolve("dosdevices");
        Path settings = prefix.resolve("drive_d");
        for (Path dir : new Path[]{devices, settings}) {
            if (!Files.exists(dir, LinkOption.NOFOLLOW_LINKS)) Files.createDirectory(dir);
            if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS))
                throw new IOException("Invalid PC VR drive directory");
        }
        // Expose only the prefix and the private OXRWXR settings folder. Never
        // remove a real directory or a file in place of an unexpected mapping.
        try (DirectoryStream<Path> drives = Files.newDirectoryStream(devices, "[A-Za-z]:")) {
            for (Path drive : drives) {
                String name = drive.getFileName().toString();
                if (!Files.isSymbolicLink(drive)) throw new IOException("Invalid drive " + name);
                if (!name.equals("c:") && !name.equals("d:")) Files.delete(drive);
            }
        }
        link(devices.resolve("c:"), new File("../drive_c").toPath());
        link(devices.resolve("d:"), new File("../drive_d").toPath());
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

        InputStream open(String name) throws IOException {
            // A fully installed prefix never opens any setup files.
            if (offsets.isEmpty()) {
                for (String file : new String[]{IMAGE, OXR, COMPOSITE, WINE, PREFIX}) {
                    try (AssetFileDescriptor fd = assets.openFd("runtime/" + file)) {
                        offsets.put(file, total);
                        total += fd.getLength();
                    }
                }
            }
            done = offsets.get(name);
            check();
            return new FilterInputStream(assets.open("runtime/" + name, AssetManager.ACCESS_STREAMING)) {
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
