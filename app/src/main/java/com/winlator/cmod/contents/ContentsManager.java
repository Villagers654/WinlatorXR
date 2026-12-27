package com.winlator.cmod.contents;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.Log;

import androidx.annotation.NonNull;

import com.winlator.cmod.core.FileUtils;
import com.winlator.cmod.core.TarCompressorUtils;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.Objects;

public class ContentsManager {
    public static final String PROFILE_NAME = "profile.json";
    public static final String[] DXVK_TRUST_FILES = {"${system32}/d3d8.dll", "${system32}/d3d9.dll", "${system32}/d3d10.dll", "${system32}/d3d10_1.dll",
            "${system32}/d3d10core.dll", "${system32}/d3d11.dll", "${system32}/dxgi.dll", "${syswow64}/d3d8.dll", "${syswow64}/d3d9.dll", "${syswow64}/d3d10.dll",
            "${syswow64}/d3d10_1.dll", "${syswow64}/d3d10core.dll", "${syswow64}/d3d11.dll", "${syswow64}/dxgi.dll"};
    public static final String[] VKD3D_TRUST_FILES = {"${system32}/d3d12core.dll", "${system32}/d3d12.dll",
            "${syswow64}/d3d12core.dll", "${syswow64}/d3d12.dll"};
    public static final String[] BOX64_TRUST_FILES = {"${bindir}/box64"};
    public static final String[] WOWBOX64_TRUST_FILES = {"${system32}/wowbox64.dll"};
    public static final String[] FEXCORE_TRUST_FILES = {"${system32}/libwow64fex.dll", "${system32}/libarm64ecfex.dll"};
    private Map<String, String> dirTemplateMap;
    private Map<ContentProfile.ContentType, List<String>> trustedFilesMap;

    private SharedPreferences preferences;

    public enum ContentDirName {
        CONTENT_MAIN_DIR_NAME("contents"),
        CONTENT_WINE_DIR_NAME("wine"),
        CONTENT_PROTON_DIR_NAME("proton"),
        CONTENT_DXVK_DIR_NAME("dxvk"),
        CONTENT_VKD3D_DIR_NAME("vkd3d"),
        CONTENT_BOX64_DIR_NAME("box64");

        private String name;

        ContentDirName(String name) {
            this.name = name;
        }

        @NonNull
        @Override
        public String toString() {
            return name;
        }
    }

    private final Context context;

    private HashMap<ContentProfile.ContentType, List<ContentProfile>> profilesMap;


    public ContentsManager(Context context) {
        this.context = context;
        this.preferences = context.getSharedPreferences("contents_manager_prefs", Context.MODE_PRIVATE);
    }

    // Method to mark the graphics driver as installed
    public void setGraphicsDriverInstalled(String driverVersion, boolean installed) {
        preferences.edit().putBoolean("graphics_driver_installed_" + driverVersion, installed).apply();
    }

    /**
     * A field that an entry does not have to carry, as null rather than as an empty string.
     *
     * optString answers "" for a missing key and the literal "null" for a JSON null, and neither
     * is a value: an entry that says nothing about its game has to be told apart from one that
     * names a game, not given a blank one.
     */
    private static String optionalString(JSONObject object, String key) {
        if (object.isNull(key)) return null;
        String value = object.optString(key, "").trim();
        return value.isEmpty() ? null : value;
    }

    public void syncContents() {
        profilesMap = new HashMap<>();

        // Ensure all content types are initialized in the profilesMap
        for (ContentProfile.ContentType type : ContentProfile.ContentType.values()) {
            profilesMap.put(type, new LinkedList<>());
        }

        for (ContentProfile.ContentType type : ContentProfile.ContentType.values()) {
            List<ContentProfile> profiles = profilesMap.get(type);


            // Load local profiles
            File typeFile = getContentTypeDir(context, type);
            File[] fileList = typeFile.listFiles();
            if (fileList != null) {
                for (File file : fileList) {
                    File proFile = new File(file, PROFILE_NAME);
                    if (proFile.exists() && proFile.isFile()) {
                        ContentProfile profile = readProfile(proFile);
                        if (profile != null) {
                            profiles.add(profile);
                            Log.d("ContentsManager", "Local profile loaded: " + profile.verName);
                        } else {
                            Log.w("ContentsManager", "Invalid local profile at: " + proFile.getAbsolutePath());
                        }
                    }
                }
            }

        }
    }

    /** Only the host's signed PC VR profiles enter this path. Publish a complete
     * profile in one rename so a cancellation or full disk is safe to retry. */
    public void installBundled(InputStream source, String expected) throws IOException {
        cleanTmpDir(context);
        File stage = getTmpDir(context);
        try {
            if (!TarCompressorUtils.extract(source, stage))
                throw new IOException("Could not unpack " + expected + ". Check free space.");
            File metadata = new File(stage, PROFILE_NAME);
            ContentProfile profile = metadata.isFile() ? readProfile(metadata) : null;
            if (profile == null || !expected.equals(getEntryName(profile)))
                throw new IOException("Unexpected profile for " + expected);
            if (profile.type == ContentProfile.ContentType.CONTENT_TYPE_PROTON) {
                for (String name : new String[]{"lib/wine/aarch64-unix/ntdll.so", "share/wine/nls/l_intl.nls",
                        "lib/wine/aarch64-windows/ntdll.dll", "lib/wine/i386-windows/ntdll.dll"}) {
                    if (!new File(stage, name).isFile()) throw new IOException("Missing " + name);
                }
            } else if (profile.type == ContentProfile.ContentType.CONTENT_TYPE_OPENCOMPOSITE ||
                    profile.type == ContentProfile.ContentType.CONTENT_TYPE_OXRWXR) {
                if (profile.fileList.isEmpty()) throw new IOException("Empty profile for " + expected);
                for (ContentProfile.ContentFile item : profile.fileList) {
                    File file = new File(stage, item.source);
                    if (!file.isFile() || !file.toPath().toRealPath().startsWith(stage.toPath().toRealPath()) ||
                            item.target.isEmpty() || item.target.contains("..") || new File(item.target).isAbsolute())
                        throw new IOException("Invalid runtime file in " + expected);
                }
            } else {
                throw new IOException("Unsupported runtime profile");
            }
            File dest = getInstallDir(context, profile);
            Files.createDirectories(dest.toPath().getParent());
            Files.move(stage.toPath(), dest.toPath(), StandardCopyOption.ATOMIC_MOVE);
        } finally {
            if (stage.exists()) FileUtils.delete(stage);
        }
    }

    public ContentProfile readProfile(File file) {
        try {
            ContentProfile profile = new ContentProfile();
            JSONObject profileJSONObject = new JSONObject(FileUtils.readString(file));
            String typeName = profileJSONObject.optString(ContentProfile.MARK_TYPE, "");
            profile.type = ContentProfile.ContentType.getTypeByName(typeName);
            if (profile.type == null) return null;

            profile.verName = profileJSONObject.optString(ContentProfile.MARK_VERSION_NAME, "");
            profile.verCode = profileJSONObject.optInt(ContentProfile.MARK_VERSION_CODE, 0);
            profile.desc = profileJSONObject.optString(ContentProfile.MARK_DESC, "");
            profile.game = optionalString(profileJSONObject, ContentProfile.MARK_GAME);

            JSONArray fileJSONArray = profileJSONObject.optJSONArray(ContentProfile.MARK_FILE_LIST);
            List<ContentProfile.ContentFile> fileList = new ArrayList<>();
            if (fileJSONArray != null) {
                for (int i = 0; i < fileJSONArray.length(); i++) {
                    JSONObject contentFileJSONObject = fileJSONArray.getJSONObject(i);
                    ContentProfile.ContentFile contentFile = new ContentProfile.ContentFile();
                    contentFile.source = contentFileJSONObject.optString(ContentProfile.MARK_FILE_SOURCE, "");
                    contentFile.target = contentFileJSONObject.optString(ContentProfile.MARK_FILE_TARGET, "");
                    fileList.add(contentFile);
                }
            }
            profile.fileList = fileList;

            if (profile.type == ContentProfile.ContentType.CONTENT_TYPE_WINE) {
                JSONObject wineJSONObject = profileJSONObject.optJSONObject(ContentProfile.MARK_WINE);
                if (wineJSONObject != null) {
                    profile.wineLibPath = wineJSONObject.optString(ContentProfile.MARK_WINE_LIBPATH, "");
                    profile.wineBinPath = wineJSONObject.optString(ContentProfile.MARK_WINE_BINPATH, "");
                    profile.winePrefixPack = wineJSONObject.optString(ContentProfile.MARK_WINE_PREFIX_PACK, "");
                } else {
                    profile.wineLibPath = profileJSONObject.optString(ContentProfile.MARK_WINE_LIBPATH, "");
                    profile.wineBinPath = profileJSONObject.optString(ContentProfile.MARK_WINE_BINPATH, "");
                    profile.winePrefixPack = profileJSONObject.optString(ContentProfile.MARK_WINE_PREFIX_PACK, "");
                }
            }

            if (profile.type == ContentProfile.ContentType.CONTENT_TYPE_PROTON) {
                JSONObject protonJSONObject = profileJSONObject.optJSONObject(ContentProfile.MARK_PROTON);
                if (protonJSONObject != null) {
                    profile.protonLibPath = protonJSONObject.optString(ContentProfile.MARK_PROTON_LIBPATH, "");
                    profile.protonBinPath = protonJSONObject.optString(ContentProfile.MARK_PROTON_BINPATH, "");
                    profile.protonPrefixPack = protonJSONObject.optString(ContentProfile.MARK_PROTON_PREFIX_PACK, "");
                } else {
                    profile.protonLibPath = profileJSONObject.optString(ContentProfile.MARK_PROTON_LIBPATH, "");
                    profile.protonBinPath = profileJSONObject.optString(ContentProfile.MARK_PROTON_BINPATH, "");
                    profile.protonPrefixPack = profileJSONObject.optString(ContentProfile.MARK_PROTON_PREFIX_PACK, "");
                }
            }

            return profile;
        } catch (Exception e) {
            return null;
        }
    }

    public List<ContentProfile> getProfiles(ContentProfile.ContentType type) {
        if (profilesMap != null)
            return profilesMap.get(type);
        return null;
    }

        public List<ContentProfile> getProfiles(ArrayList<ContentProfile.ContentType> types) {
        if (profilesMap != null) {
            ArrayList<ContentProfile> profiles = new ArrayList<>();
            for (ContentProfile.ContentType type : types) {
                profiles.addAll(Objects.requireNonNull(profilesMap.get(type)));
            }
            return profiles;
        }
        return null;
    }

    public static File getInstallDir(Context context, ContentProfile profile) {
        return new File(getContentTypeDir(context, profile.type), profile.verName + "-" + profile.verCode);
    }

    public static File getContentDir(Context context) {
        return new File(context.getFilesDir(), ContentDirName.CONTENT_MAIN_DIR_NAME.toString());
    }

    public static File getContentTypeDir(Context context, ContentProfile.ContentType type) {
        return new File(getContentDir(context), type.toString());
    }

    public static File getTmpDir(Context context) {
        return new File(context.getFilesDir(), "tmp/" + ContentDirName.CONTENT_MAIN_DIR_NAME);
    }

    public static File getSourceFile(Context context, ContentProfile profile, String path) {
        return new File(getInstallDir(context, profile), path);
    }

    public static void cleanTmpDir(Context context) {
        File file = getTmpDir(context);
        FileUtils.delete(file);
        file.mkdirs();
    }

    public List<ContentProfile.ContentFile> getUnTrustedContentFiles(ContentProfile profile) {
        createTrustedFilesMap();
        List<ContentProfile.ContentFile> files = new ArrayList<>();
        for (ContentProfile.ContentFile contentFile : profile.fileList) {
            if (!trustedFilesMap.get(profile.type).contains(
                    Paths.get(getPathFromTemplate(contentFile.target)).toAbsolutePath().normalize().toString()))
                files.add(contentFile);
        }
        return files;
    }

    private boolean isSubPath(String parent, String child) {
        return Paths.get(child).toAbsolutePath().normalize().startsWith(Paths.get(parent).toAbsolutePath().normalize());
    }

    private void createDirTemplateMap() {
        if (dirTemplateMap == null) {
            dirTemplateMap = new HashMap<>();
            String imagefsPath = context.getFilesDir().getAbsolutePath() + "/imagefs";
            String drivecPath = imagefsPath + "/home/xuser/.wine/drive_c";
            dirTemplateMap.put("${libdir}", imagefsPath + "/usr/lib");
            dirTemplateMap.put("${system32}", drivecPath + "/windows/system32");
            dirTemplateMap.put("${syswow64}", drivecPath + "/windows/syswow64");
            dirTemplateMap.put("${bindir}", imagefsPath + "/usr/bin");
            dirTemplateMap.put("${sharedir}", imagefsPath + "/usr/share");
        }
    }

    private void createTrustedFilesMap() {
        if (trustedFilesMap == null) {
            trustedFilesMap = new HashMap<>();
            for (ContentProfile.ContentType type : ContentProfile.ContentType.values()) {
                List<String> pathList = new ArrayList<>();
                trustedFilesMap.put(type, pathList);

                String[] paths = switch (type) {
                    case CONTENT_TYPE_DXVK -> DXVK_TRUST_FILES;
                    case CONTENT_TYPE_VKD3D -> VKD3D_TRUST_FILES;
                    case CONTENT_TYPE_BOX64 -> BOX64_TRUST_FILES;
                    case CONTENT_TYPE_WOWBOX64 -> WOWBOX64_TRUST_FILES;
                    case CONTENT_TYPE_FEXCORE -> FEXCORE_TRUST_FILES;
                    default -> new String[0];
                };
                for (String path : paths)
                    pathList.add(Paths.get(getPathFromTemplate(path)).toAbsolutePath().normalize().toString());
            }
        }
    }

    private String getPathFromTemplate(String path) {
        createDirTemplateMap();
        String realPath = path;
        for (String key : dirTemplateMap.keySet()) {
            realPath = realPath.replace(key, dirTemplateMap.get(key));
        }
        return realPath;
    }

    public void removeContent(ContentProfile profile) {
        if (profilesMap.get(profile.type).contains(profile)) {
            FileUtils.delete(getInstallDir(context, profile));
            profilesMap.get(profile.type).remove(profile);
            syncContents();
        }
    }

    public static String getEntryName(ContentProfile profile) {
        return profile.type.toString() + '-' + profile.verName + '-' + profile.verCode;
    }

    public ContentProfile getProfileByEntryName(String entryName) {
        int firstDashIndex = entryName.indexOf('-');
        int lastDashIndex = entryName.lastIndexOf('-');

        try {
            String typeName = entryName.substring(0, firstDashIndex);
            String versionName = entryName.substring(firstDashIndex + 1, lastDashIndex);
            String versionCode = entryName.substring(lastDashIndex + 1);

            for (ContentProfile profile : profilesMap.get(ContentProfile.ContentType.getTypeByName(typeName))) {
                if (versionName.equals(profile.verName) && Integer.parseInt(versionCode) == profile.verCode)
                    return profile;
            }
        } catch (Exception e) {
        }

        return null;
    }

    public boolean applyContent(ContentProfile profile) {
        if (profile.type != ContentProfile.ContentType.CONTENT_TYPE_WINE && profile.type != ContentProfile.ContentType.CONTENT_TYPE_PROTON) {
            for (ContentProfile.ContentFile contentFile : profile.fileList) {
                File targetFile = new File(getPathFromTemplate(contentFile.target));
                File sourceFile = new File(getInstallDir(context, profile), contentFile.source);

                targetFile.delete();
                FileUtils.copy(sourceFile, targetFile);

                if (profile.type == ContentProfile.ContentType.CONTENT_TYPE_BOX64) {
                    FileUtils.chmod(targetFile, 0771);
                }
            }
        }
        else {
            // If we end up needing to inject winebus.so into user-installed contents
//            File installDir = getInstallDir(context, profile);
//            boolean arm64ec = profile.verName.contains("arm64ec");
//            File wineRoot = new File(installDir,        // root of the .wcp
//                    profile.type == ContentProfile.ContentType.CONTENT_TYPE_PROTON
//                            ? profile.protonLibPath     // “proton-…”
//                            : profile.wineLibPath       // “wine-…”
//            ).getParentFile().getParentFile().getParentFile(); // climb back to top
//
//            EvshimPatcher.patchWineTree(context, wineRoot, arm64ec);
        }
        return true;
    }
}
