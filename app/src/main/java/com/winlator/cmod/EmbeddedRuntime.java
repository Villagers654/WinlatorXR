// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod;

import android.content.Context;
import android.content.Intent;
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
import com.winlator.xr.utils.XrDevice;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.function.BooleanSupplier;

/** One private Proton prefix. All executable assets come from the signed application. */
public final class EmbeddedRuntime {
    private static final String PROTON = "Proton-11.0-2-arm64ec-7";
    public static final String SESSION = "com.winlator.xr.SESSION";
    public static final int STARTED = 1;

    private EmbeddedRuntime() {}

    public static File drive(Context context) {
        return new File(ImageFs.find(context).getRootDir(), "home/xuser-1/.wine/drive_c");
    }

    public static Intent launch(Context context, File shortcut, ResultReceiver receiver) {
        return new Intent(context, XrDevice.getRuntime())
                .putExtra("container_id", 1)
                .putExtra("shortcut_path", shortcut.getAbsolutePath())
                .putExtra(SESSION, receiver)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
    }

    /** Call on a worker thread. A retry reuses each fully installed component. */
    public static synchronized File prepare(Context context, BooleanSupplier keepGoing) throws IOException {
        Context app = context.getApplicationContext();
        try {
            check(keepGoing);
            ImageFs image = ImageFs.find(app);
            installImage(app, image, keepGoing);
            ContentsManager contents = new ContentsManager(app);
            contents.syncContents();
            install(app, contents, "OXRWXR_v41", "OXRWXR-OXRWXR_v41-41", keepGoing);
            install(app, contents, "OpenComposite_v25", "OpenComposite-OpenComposite_v25-25", keepGoing);
            install(app, contents, "proton-11.0-2-arm64ec-wxr-vr", PROTON, keepGoing);
            check(keepGoing);
            ContainerManager manager = new ContainerManager(app);
            Container container = manager.getContainerById(1);
            if (container == null) {
                // Keep an interrupted or unreadable prefix available for recovery.
                Path home = new File(image.getRootDir(), "home/xuser-1").toPath();
                if (Files.exists(home)) {
                    Files.move(home, home.resolveSibling("recovery-" + System.currentTimeMillis()));
                }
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
                container = manager.createContainer(data, contents);
            }
            File drive = drive(app);
            if (container == null || container.id != 1 || !container.getConfigFile().isFile()
                    || !PROTON.equals(container.getWineVersion()) || !drive.isDirectory()
                    || !drive.getCanonicalFile().equals(drive.getAbsoluteFile()))
                throw new IOException("Could not prepare drive C. Check free space and retry.");
            check(keepGoing);
            return drive;
        } catch (JSONException | RuntimeException | LinkageError failure) {
            throw new IOException("Could not prepare the headset runtime.", failure);
        }
    }

    private static void check(BooleanSupplier keepGoing) throws IOException {
        if (!keepGoing.getAsBoolean()) throw new IOException("Runtime preparation cancelled.");
    }

    private static InputStream asset(Context app, String name, BooleanSupplier keepGoing) throws IOException {
        check(keepGoing);
        InputStream stream = app.getAssets().open("runtime/" + name, AssetManager.ACCESS_STREAMING);
        return new FilterInputStream(stream) {
            @Override public int read(byte[] buffer, int offset, int length) throws IOException {
                check(keepGoing);
                return super.read(buffer, offset, length);
            }
        };
    }

    private static void installImage(Context app, ImageFs image, BooleanSupplier keepGoing) throws IOException {
        if (image.isValid() && image.getVersion() == ImageFsInstaller.LATEST_VERSION) return;
        if (image.getRootDir().exists())
            throw new IOException("The existing headset runtime needs repair. Your game data has been kept.");
        File stage = new File(app.getFilesDir(), "imagefs.install");
        if (stage.exists() && !FileUtils.delete(stage)) throw new IOException("Cannot clear incomplete runtime.");
        Files.createDirectory(stage.toPath());
        try (InputStream input = asset(app, "imagefs.tzst", keepGoing)) {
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
            check(keepGoing);
            Files.move(stage.toPath(), image.getRootDir().toPath(), StandardCopyOption.ATOMIC_MOVE);
        } finally {
            if (stage.exists()) FileUtils.delete(stage);
        }
    }

    private static void install(Context app, ContentsManager manager, String file, String entry,
                                BooleanSupplier keepGoing) throws IOException {
        if (manager.getProfileByEntryName(entry) != null) return;
        try (InputStream source = asset(app, "contents/" + file + ".wcp", keepGoing)) {
            manager.installBundled(source, entry);
        }
        manager.syncContents();
        if (manager.getProfileByEntryName(entry) == null)
            throw new IOException("Missing headset runtime component " + entry);
    }
}
