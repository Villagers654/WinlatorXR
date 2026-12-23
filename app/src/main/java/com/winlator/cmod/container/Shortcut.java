// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod.container;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.util.Log;

import com.winlator.cmod.core.FileUtils;
import com.winlator.xr.utils.PcvrRuntime;

/** Launch parameters from the host and the game's private in-session settings. */
public final class Shortcut {
    public final Container container;
    public final String path;
    public final String arguments;
    private final boolean direct;
    private final SharedPreferences settings;
    private SharedPreferences.Editor pending;

    public Shortcut(Context context, Container container, Intent intent) {
        this.container = container;
        path = intent.getStringExtra("executable");
        arguments = intent.getStringExtra("arguments");
        direct = intent.getBooleanExtra("direct", true);
        String game = intent.getStringExtra("game");
        settings = context.getSharedPreferences("pcvr_" + Uri.encode(game), Context.MODE_PRIVATE);
    }

    public String getExecutable() { return FileUtils.getName(path); }

    public boolean hasExtra(String key) { return settings.contains(key); }

    public String getExtra(String key) { return getExtra(key, ""); }

    public String getExtra(String key, String fallback) {
        if (PcvrRuntime.EXTRA_KEY.equals(key)) return "1";
        if (PcvrRuntime.DIRECT_KEY.equals(key)) return direct ? "1" : "0";
        return settings.getString(key, fallback);
    }

    // Commit before the VR process ends. Launch arguments are never persisted.
    public synchronized void putExtra(String key, String value) {
        if (pending == null) pending = settings.edit();
        pending.putString(key, value);
    }

    public synchronized void saveData() {
        if (pending != null && !pending.commit()) Log.w("PCVR", "Could not save session settings");
        pending = null;
    }
}
