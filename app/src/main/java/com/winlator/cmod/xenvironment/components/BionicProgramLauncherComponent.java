package com.winlator.cmod.xenvironment.components;

import android.app.Service;
import android.content.Context;
import android.content.SharedPreferences;
import android.net.ConnectivityManager;
import com.winlator.cmod.xenvironment.EnvironmentComponent;
import android.util.Log;

import androidx.preference.PreferenceManager;

import com.winlator.cmod.container.Container;
import com.winlator.cmod.container.Shortcut;
import com.winlator.cmod.core.EnvVars;
import com.winlator.cmod.core.ProcessHelper;
import com.winlator.cmod.core.TarCompressorUtils;
import com.winlator.cmod.core.WineInfo;
import com.winlator.cmod.inputcontrols.ControllerManager;
import com.winlator.cmod.xconnector.UnixSocketConfig;
import com.winlator.cmod.xenvironment.ImageFs;
import com.winlator.xr.utils.XrDevice;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.net.InetAddress;
import java.util.ArrayList;

public final class BionicProgramLauncherComponent extends EnvironmentComponent {
    private final Container container;
    private final WineInfo wineInfo;
    private final Shortcut shortcut;
    private final String guestExecutable;
    private final EnvVars settings;
    private Process process;

    public BionicProgramLauncherComponent(Container container, WineInfo wineInfo, Shortcut shortcut,
                                          String guestExecutable, EnvVars settings) {
        this.container = container;
        this.wineInfo = wineInfo;
        this.shortcut = shortcut;
        this.guestExecutable = guestExecutable;
        this.settings = settings;
    }

    private void installFexCore() {
        String version = container.getFEXCoreVersion();
        File target = new File(container.getRootDir(), ".wine/drive_c/windows/system32");
        if (version.equals(container.getExtra("fexcoreVersion")) &&
                new File(target, "libarm64ecfex.dll").isFile() &&
                new File(target, "libwow64fex.dll").isFile()) return;
        if (!TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, environment.getContext(),
                "fexcore/fexcore-" + version + ".tzst", target))
            throw new IllegalStateException("Could not install FEXCore");
        container.putExtra("fexcoreVersion", version);
        container.saveData();
    }

    @Override
    public synchronized void start() {
        installFexCore();
        process = execGuestProgram();
    }

    @Override
    public synchronized void stop() {
        if (process != null) process.destroyForcibly();
        process = null;
    }

    private Process execGuestProgram() {
        File padDir = new File(environment.getImageFs().getRootDir(), "tmp");
        // Get the number of enabled players directly from ControllerManager.
        final int enabledPlayerCount = ControllerManager.getInstance().getEnabledPlayerCount();
        for (int i = 0; i < enabledPlayerCount; i++) {
            File memFile = new File(padDir, "gamepad" + (i == 0 ? "" : i) + ".mem");
            memFile.getParentFile().mkdirs();
            try (RandomAccessFile raf = new RandomAccessFile(memFile, "rw")) {
                raf.setLength(64);
            } catch (IOException e) {
                Log.e("EVSHIM_HOST", "Failed to create mem file for player index "+i, e);
            }
        }


        Context context = environment.getContext();
        ImageFs imageFs = environment.getImageFs();
        File rootDir = imageFs.getRootDir();

        SharedPreferences preferences = PreferenceManager.getDefaultSharedPreferences(context);
        EnvVars envVars = new EnvVars();

        // Use the ControllerManager's dynamic count for the environment variable
        envVars.put("EVSHIM_MAX_PLAYERS", String.valueOf(enabledPlayerCount));


        envVars.put("EVSHIM_SHM_ID", 1);

        // Setting up essential environment variables for Wine
        envVars.put("HOME", imageFs.home_path);
        envVars.put("USER", ImageFs.USER);
        envVars.put("TMPDIR", rootDir.getPath() + "/usr/tmp");
        envVars.put("LD_LIBRARY_PATH", rootDir.getPath() + "/usr/lib" + ":" + "/system/lib64");
        envVars.put("XDG_CONFIG_DIRS", rootDir.getPath() + "/usr/etc/xdg");
        envVars.put("GST_PLUGIN_PATH", rootDir.getPath() + "/usr/lib/gstreamer-1.0");
        envVars.put("FONTCONFIG_PATH", rootDir.getPath() + "/usr/etc/fonts");
        envVars.put("VK_LAYER_PATH", rootDir.getPath() + "/usr/share/vulkan/implicit_layer.d" + ":" + rootDir.getPath() + "/usr/share/vulkan/explicit_layer.d");
        envVars.put("WINE_NO_DUPLICATE_EXPLORER", "1");
        envVars.put("PREFIX", rootDir.getPath() + "/usr");
        envVars.put("DISPLAY", ":0");
        envVars.put("WINE_DISABLE_FULLSCREEN_HACK", "1");
        envVars.put("ENABLE_UTIL_LAYER", "1");
        // Proton's protonaudioconverterbin outranks the libav WMA decoders and, without Valve's transcoded
        // media cache, turns xWMA into silence (Skyrim's voices), so let libav decode WMA itself
        envVars.put("GST_PLUGIN_FEATURE_RANK", "ximagesink:3000,avdec_wmav1:512,avdec_wmav2:512,avdec_wmapro:512");
        envVars.put("ALSA_CONFIG_PATH", rootDir.getPath() + "/usr/share/alsa/alsa.conf" + ":" + rootDir.getPath() + "/usr/etc/alsa/conf.d/android_aserver.conf");
        envVars.put("ALSA_PLUGIN_DIR", rootDir.getPath() + "/usr/lib/alsa-lib");
        envVars.put("OPENSSL_CONF", rootDir.getPath() + "/usr/etc/tls/openssl.cnf");
        envVars.put("SSL_CERT_FILE", rootDir.getPath() + "/usr/etc/tls/cert.pem");
        envVars.put("SSL_CERT_DIR", rootDir.getPath() + "/usr/etc/tls/certs");
        envVars.put("WINE_X11FORCEGLX", "1");
        envVars.put("WINE_GST_NO_GL", "1");
        envVars.put("SteamGameId", "0");

        String winePath = imageFs.getWinePath() + "/bin";

        Log.d("BionicProgramLauncherComponent", "WinePath is " + winePath);

        envVars.put("PATH", winePath + ":" +
                rootDir.getPath() + "/usr/bin");

 
        envVars.put("ANDROID_SYSVSHM_SERVER", rootDir.getPath() + UnixSocketConfig.SYSVSHM_SERVER_PATH);

        String primaryDNS = "8.8.4.4";
        ConnectivityManager connectivityManager = (ConnectivityManager) context.getSystemService(Service.CONNECTIVITY_SERVICE);
        if (connectivityManager.getActiveNetwork() != null) {
            ArrayList<InetAddress> dnsServers = new ArrayList<>(connectivityManager.getLinkProperties(connectivityManager.getActiveNetwork()).getDnsServers());

            // Check if the dnsServers list is not empty before getting an item
            if (!dnsServers.isEmpty()) {
                primaryDNS = dnsServers.get(0).toString().substring(1);
            }
        }
        envVars.put("ANDROID_RESOLV_DNS", primaryDNS);
        envVars.put("WINE_NEW_NDIS", "1");
        
        String libDir = context.getApplicationInfo().nativeLibraryDir;
        String kgslShimPath = libDir + "/libkgsl_turnip_shim.so";
        String sysvPath = imageFs.getLibDir() + "/libandroid-sysvshm.so";
        String ld_preload = (new File(sysvPath).exists() ? sysvPath + ":" : "") + libDir + "/libevshim.so";
        envVars.put("EVSHIM_GAMEPAD_DIR", padDir.getPath());

        // Confirmed a no-op no matter what (tries the real ioctl first), but scope it to
        // Quest 3/3S by default anyway to keep it out of every other device's process.
        // "force_kgsl_shim_all_devices" lets advanced users override the device gate.
        boolean forceKgslShimAllDevices = preferences.getBoolean("force_kgsl_shim_all_devices", false);
        boolean isQuest3 = XrDevice.getDevice() == XrDevice.HmdModel.QUEST_3;
        if ((isQuest3 || forceKgslShimAllDevices) && new File(kgslShimPath).exists())
            ld_preload += ":" + kgslShimPath;

        // Lets the kernel merge Wine's small 64 KB-aligned allocations, so games that make
        // tens of thousands of them stay under the per-process mapping limit (Half-Life: Alyx).
        // arm64ec only: under Box64 the emulator tracks free addresses itself and could reuse the extended tails.
        // Off unless the "mapMergeShim" tick box is on in the container settings; a shortcut can override it either way.
        String mapMergeShimPath = context.getApplicationInfo().nativeLibraryDir + "/libmap_merge_shim.so";
        boolean mapMergeShim = container.isMapMergeShim();
        if (shortcut != null)
            mapMergeShim = shortcut.getExtra("mapMergeShim", mapMergeShim ? "1" : "0").equals("1");
        if (mapMergeShim && wineInfo.isArm64EC() && new File(mapMergeShimPath).exists())
            ld_preload += ":" + mapMergeShimPath;

        envVars.put("LD_PRELOAD", ld_preload);

        envVars.put("EVSHIM_SHM_NAME", "controller-shm0");
        
        envVars.putAll(settings);
        // This runtime always uses the ARM64EC Proton build and FEXCore for
        // both guest architectures. Do not honor an arbitrary host command.
        envVars.put("HODLL", "libwow64fex.dll");
        // The installed wineserver resolves wine/nls relative to this directory.
        envVars.put("XDG_DATA_DIRS", imageFs.getWinePath() + "/share");
        envVars.put("WXR_NTDLL", imageFs.getWinePath() + "/lib/wine/aarch64-unix/ntdll.so");
        envVars.put("WINESERVER", winePath + "/wineserver");
        String command = winePath + "/" + guestExecutable;
        return ProcessHelper.start(command, envVars.toStringArray(), rootDir);
    }
}
