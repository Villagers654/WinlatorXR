// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod.container;

import android.content.Context;
import android.util.Log;

import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.TarCompressorUtils;
import com.winlator.cmod.xenvironment.ImageFs;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.List;
import java.util.function.BooleanSupplier;

/** A single private PC VR prefix, published only after all files are ready. */
public final class ContainerManager {
    private final Context context;
    private final File home;
    private Container container;

    public ContainerManager(Context context) {
        this.context = context;
        home = new File(ImageFs.find(context).getRootDir(), "home/" + ImageFs.USER + "-1");
        if (home.isDirectory() && !FileUtils.isSymlink(home)) {
            Container existing = new Container(1, this);
            existing.setRootDir(home);
            try {
                existing.loadData(new JSONObject(FileUtils.readString(existing.getConfigFile())));
                container = existing;
            } catch (JSONException | RuntimeException error) {
                Log.e("ContainerManager", "Cannot open the existing PC VR prefix", error);
            }
        }
    }

    public Context getContext() { return context; }
    public Container getContainerById(int id) { return id == 1 ? container : null; }
    public int getNextContainerId() { return 1; }

    public void activateContainer(Container selected) {
        if (selected != container) throw new IllegalArgumentException("Invalid PC VR container");
        File link = new File(home.getParentFile(), ImageFs.USER);
        if (link.isDirectory() && !FileUtils.isSymlink(link))
            throw new IllegalStateException("Cannot replace the home directory");
        FileUtils.symlink(home.getName(), link.getAbsolutePath());
        if (!link.isDirectory()) throw new IllegalStateException("Cannot activate the PC VR container");
    }

    public Container createContainer(JSONObject data, File proton, InputStream prefix,
                                     BooleanSupplier keepGoing) throws IOException, JSONException {
        if (home.exists() || FileUtils.isSymlink(home))
            throw new IOException("Cannot open the existing headset runtime. Your saves have been kept.");
        File stage = new File(home.getParentFile(), ".prefix.install");
        if (stage.exists() && !FileUtils.delete(stage)) throw new IOException("Cannot clear incomplete prefix.");
        Files.createDirectories(stage.toPath());
        try {
            Container next = new Container(1, this);
            next.setRootDir(stage);
            next.loadData(data);
            next.setWineVersion(data.getString("wineVersion"));
            if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, prefix, stage))
                throw new IOException("Could not unpack the PC VR prefix. Check free space.");
            File windows = new File(stage, ".wine/drive_c/windows");
            installLibraries(proton, "aarch64-windows", new File(windows, "system32"), keepGoing);
            installLibraries(proton, "i386-windows", new File(windows, "syswow64"), keepGoing);
            next.saveData();
            if (!next.getConfigFile().isFile()) throw new IOException("Could not save headset settings.");
            Files.move(stage.toPath(), home.toPath(), StandardCopyOption.ATOMIC_MOVE);
            next.setRootDir(home);
            container = next;
            return next;
        } finally {
            if (stage.exists()) FileUtils.delete(stage);
        }
    }

    // wine.inf removes the Mono placeholders and comctl32_v6, and wineboot
    // rewrites iexplore. On Android those operations can follow a prefix link
    // and delete or overwrite the original PE in the Proton installation.
    private static final List<String> SETUP_FILES = Arrays.asList(
            "aspnet_regiis.exe", "ngen.exe", "fusion.dll", "diasymreader.dll",
            "mscorwks.dll", "regsvcs.exe", "regasm.exe", "servicemodelreg.exe",
            "presentationfontcache.exe", "comctl32_v6.dll", "iexplore.exe");

    public static boolean hasSetupLinks(File drive) {
        for (String dir : new String[]{"windows/system32", "windows/syswow64"})
            for (String name : SETUP_FILES)
                if (Files.isSymbolicLink(new File(drive, dir + "/" + name).toPath())) return true;
        return false;
    }

    // Upgrade older prefixes without reinstalling Proton or touching user files.
    // Restore both machine types before replacing any links. An interruption
    // leaves at least one link for the next setup to detect and retry.
    public static void restoreSetupFiles(InputStream source, File proton, File drive) throws IOException {
        File system = new File(proton, "lib/wine/aarch64-windows");
        File wow = new File(proton, "lib/wine/i386-windows");
        if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, source, proton, (file, size) ->
                (system.equals(file.getParentFile()) || wow.equals(file.getParentFile()))
                && SETUP_FILES.contains(file.getName()) ? file : null))
            throw new IOException("Could not restore the Windows setup files.");
        for (File dir : new File[]{system, wow}) {
            File target = new File(drive, system.equals(dir) ? "windows/system32" : "windows/syswow64");
            for (String name : SETUP_FILES) {
                Path dest = new File(target, name).toPath();
                if (!Files.isSymbolicLink(dest)) continue;
                Path copy = Files.createTempFile(target.toPath(), ".setup-", ".tmp");
                try {
                    Files.copy(new File(dir, name).toPath(), copy, StandardCopyOption.REPLACE_EXISTING);
                    Files.move(copy, dest, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                } finally {
                    Files.deleteIfExists(copy);
                }
            }
        }
    }

    private static void installLibraries(File proton, String arch, File destination,
                                         BooleanSupplier keepGoing) throws IOException {
        File source = new File(proton, "lib/wine/" + arch);
        File[] files = source.listFiles(File::isFile);
        if (files == null || files.length == 0) throw new IOException("Missing Proton libraries for " + arch);
        Files.createDirectories(destination.toPath());
        for (File file : files) {
            if (!keepGoing.getAsBoolean()) throw new IOException("Runtime preparation cancelled.");
            String name = file.getName();
            Path dest = destination.toPath().resolve(name);
            if (Files.exists(dest)) continue;
            if (SETUP_FILES.contains(name)) {
                Files.copy(file.toPath(), dest);
                continue;
            }
            // Android can disallow hard links even inside private storage.
            // Keep one copy of each PE file. Both the staging directory and
            // the published prefix have the same depth in the image.
            try {
                Files.createSymbolicLink(dest, dest.getParent().relativize(file.toPath()));
            } catch (IOException | UnsupportedOperationException cannotLink) {
                Files.copy(file.toPath(), dest);
            }
        }
    }
}
