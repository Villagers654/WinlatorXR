# The native OpenXR/X11 bridge calls Java directly.
-keep class com.winlator.xr.XrActivity { *; }
-keep class com.winlator.cmod.xconnector.** { *; }
-keep class com.github.luben.zstd.** { *; }
-keepclassmembers class com.winlator.cmod.renderer.GPUImage {
    private void setStride(short);
}
