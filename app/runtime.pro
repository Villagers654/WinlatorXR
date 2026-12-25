# The native OpenXR/X11 bridge calls Java directly.
-keep class com.winlator.xr.XrActivity { *; }
-keep class com.winlator.cmod.xconnector.** { *; }
-keep class com.winlator.cmod.core.XzInputStream { native <methods>; }
-keepclassmembers class com.winlator.cmod.renderer.GPUImage {
    private void setStride(short);
}
