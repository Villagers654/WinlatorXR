package com.winlator.cmod.core;

import android.content.Context;
import android.graphics.Color;

import com.winlator.cmod.xenvironment.ImageFs;

import java.io.File;

/** The embedded profile opens the game directly. Keep a plain background
 * behind its windows instead of generating a Windows desktop bitmap. */
public abstract class WineThemeManager {
    private static final String BACKGROUND = "#1b1c1f";
    public static final String DEFAULT_DESKTOP_THEME = "LIGHT,COLOR," + BACKGROUND;

    public static void apply(Context context) {
        File rootDir = ImageFs.find(context).getRootDir();
        File userRegFile = new File(rootDir, ImageFs.WINEPREFIX+"/user.reg");
        int color = Color.parseColor(BACKGROUND);
        String background = Color.red(color)+" "+Color.green(color)+" "+Color.blue(color);
        try (WineRegistryEditor registryEditor = new WineRegistryEditor(userRegFile)) {
            registryEditor.removeValue("Control Panel\\Desktop", "Wallpaper");
            registryEditor.setStringValue("Control Panel\\Colors", "ActiveBorder", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "ActiveTitle", "96 125 139");
            registryEditor.setStringValue("Control Panel\\Colors", "Background", background);
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonAlternateFace", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonDkShadow", "158 158 158");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonFace", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonHilight", "224 224 224");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonLight", "255 255 255");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonShadow", "158 158 158");
            registryEditor.setStringValue("Control Panel\\Colors", "ButtonText", "0 0 0");
            registryEditor.setStringValue("Control Panel\\Colors", "GradientActiveTitle", "96 125 139");
            registryEditor.setStringValue("Control Panel\\Colors", "GradientInactiveTitle", "117 117 117");
            registryEditor.setStringValue("Control Panel\\Colors", "GrayText", "158 158 158");
            registryEditor.setStringValue("Control Panel\\Colors", "Hilight", "2 136 209");
            registryEditor.setStringValue("Control Panel\\Colors", "HilightText", "255 255 255");
            registryEditor.setStringValue("Control Panel\\Colors", "HotTrackingColor", "2 136 209");
            registryEditor.setStringValue("Control Panel\\Colors", "InactiveBorder", "255 255 255");
            registryEditor.setStringValue("Control Panel\\Colors", "InactiveTitle", "117 117 117");
            registryEditor.setStringValue("Control Panel\\Colors", "InactiveTitleText", "200 200 200");
            registryEditor.setStringValue("Control Panel\\Colors", "InfoText", "0 0 0");
            registryEditor.setStringValue("Control Panel\\Colors", "InfoWindow", "255 255 255");
            registryEditor.setStringValue("Control Panel\\Colors", "Menu", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "MenuBar", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "MenuHilight", "2 136 209");
            registryEditor.setStringValue("Control Panel\\Colors", "MenuText", "0 0 0");
            registryEditor.setStringValue("Control Panel\\Colors", "Scrollbar", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "TitleText", "255 255 255");
            registryEditor.setStringValue("Control Panel\\Colors", "Window", "245 245 245");
            registryEditor.setStringValue("Control Panel\\Colors", "WindowFrame", "158 158 158");
            registryEditor.setStringValue("Control Panel\\Colors", "WindowText", "0 0 0");
        }
    }
}
