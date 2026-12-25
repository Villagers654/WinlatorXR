// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod.contents;

import android.content.Context;
import android.util.Log;

import com.winlator.cmod.core.DefaultVersion;
import com.winlator.cmod.core.EnvVars;
import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.TarCompressorUtils;
import com.winlator.cmod.xenvironment.ImageFs;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/** Only the signed headset-specific Vulkan driver, if required. */
public final class AdrenotoolsManager {
    private final Context mContext;

    public AdrenotoolsManager(Context context) {
        mContext = context;
    }

    public void configure(EnvVars env, ImageFs image) {
        String id = DefaultVersion.PROTON11_WRAPPER;
        if ("system".equalsIgnoreCase(id)) return;
        File dir = new File(image.getRootDir(), "contents/adrenotools/" + id);
        File metadata = new File(dir, "meta.json");
        try {
            if (!metadata.isFile()) {
                if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("Cannot create driver folder");
                try (InputStream source = mContext.getAssets().open("graphics_driver/" + id + ".txz")) {
                    if (!TarCompressorUtils.extract(source, dir))
                        throw new IOException("Cannot extract the Vulkan driver");
                }
            }
            String library = new JSONObject(FileUtils.readString(metadata)).getString("libraryName");
            if (library.contains("/") || !new File(dir, library).isFile())
                throw new IOException("Invalid Vulkan library name");
            patchTurnipCompatIfNeeded(dir.getAbsolutePath(), library);
            env.put("ADRENOTOOLS_DRIVER_PATH", dir.getAbsolutePath() + "/");
            env.put("ADRENOTOOLS_HOOKS_PATH", image.getLibDir());
            env.put("ADRENOTOOLS_DRIVER_NAME", library);
        } catch (IOException | JSONException error) {
            metadata.delete();
            Log.e("AdrenotoolsManager", "Using the system Vulkan driver", error);
        }
    }

    private void patchTurnipCompatIfNeeded(String driverPath, String libraryName) {
        if (android.os.Build.VERSION.SDK_INT >= 30) return;

        File driverDir = new File(driverPath);
        File driverLib = new File(driverDir, libraryName);
        if (!driverLib.exists()) return;

        File patchedMarker = new File(driverDir, ".turnip_compat_patched");
        if (patchedMarker.exists()) return;

        String nativeLibraryDir = mContext.getApplicationInfo().nativeLibraryDir;
        File shimSrc = new File(nativeLibraryDir, "libturnip_compat_shim.so");
        File patchelfBin = new File(nativeLibraryDir, "libpatchelf_bin.so");
        if (!shimSrc.exists() || !patchelfBin.exists()) return;

        try {
            File shimDst = new File(driverDir, "libturnip_compat_shim.so");
            Files.copy(shimSrc.toPath(), shimDst.toPath(), StandardCopyOption.REPLACE_EXISTING);
            FileUtils.chmod(shimDst, 0755);

            Process proc = new ProcessBuilder(patchelfBin.getAbsolutePath(), "--add-needed", "libturnip_compat_shim.so", driverLib.getAbsolutePath())
                    .redirectErrorStream(true)
                    .start();
            int exit = proc.waitFor();
            Log.d("AdrenotoolsManager", "patchelf --add-needed on " + driverLib.getName() + " exit=" + exit);

            if (exit == 0) patchedMarker.createNewFile();
        } catch (IOException | InterruptedException e) {
            Log.e("AdrenotoolsManager", "Failed to patch turnip compat dependency", e);
        }
    }
}
