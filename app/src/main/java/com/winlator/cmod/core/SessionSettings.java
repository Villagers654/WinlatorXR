package com.winlator.cmod.core;

import android.content.Context;
import android.content.SharedPreferences;

import androidx.preference.PreferenceManager;

import com.winlator.cmod.container.Shortcut;

/** In-session settings inherit the app defaults until changed for a given game. */
public final class SessionSettings {
    private static volatile Shortcut shortcut;

    private SessionSettings() {}

    public static void setShortcut(Shortcut value) { shortcut = value; }

    public static boolean isOverridden(String key) {
        return shortcut != null && shortcut.hasExtra(key);
    }

    private static SharedPreferences prefs(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context);
    }

    // Menus, the render thread and WinHandler can access the same key.
    private static String override(String key) {
        Shortcut current = shortcut;
        if (current == null) return null;
        synchronized (current) {
            return current.hasExtra(key) ? current.getExtra(key) : null;
        }
    }

    public static boolean getBoolean(Context context, String key, boolean fallback) {
        String value = override(key);
        if (value == null) return prefs(context).getBoolean(key, fallback);
        return value.equals("1") || value.equalsIgnoreCase("true");
    }

    public static int getInt(Context context, String key, int fallback) {
        String value = override(key);
        if (value == null) return prefs(context).getInt(key, fallback);
        try {
            return Integer.parseInt(value);
        }
        catch (NumberFormatException e) {
            return fallback;
        }
    }

    public static float getFloat(Context context, String key, float fallback) {
        String value = override(key);
        if (value == null) return prefs(context).getFloat(key, fallback);
        try {
            return Float.parseFloat(value);
        }
        catch (NumberFormatException e) {
            return fallback;
        }
    }

    public static String getString(Context context, String key, String fallback) {
        String value = override(key);
        return value != null ? value : prefs(context).getString(key, fallback);
    }

    public static void putBoolean(Context context, String key, boolean value) {
        edit(context).putBoolean(key, value).apply();
    }

    public static void putInt(Context context, String key, int value) {
        edit(context).putInt(key, value).apply();
    }

    public static void putFloat(Context context, String key, float value) {
        edit(context).putFloat(key, value).apply();
    }

    public static void putString(Context context, String key, String value) {
        edit(context).putString(key, value).apply();
    }

    public static Editor edit(Context context) {
        return new Editor(context);
    }

    /**
     * Batches a group of changes into one write. Writing a shortcut rewrites its .desktop
     * file, so a dialog that saves a dozen values on OK should collect them here rather than
     * rewrite the file a dozen times.
     */
    public static final class Editor {
        private final Context context;
        // Pinned when the editor is created, so a batch cannot land half in a shortcut and
        // half in the global preferences if the session ends underneath it.
        private final Shortcut target = shortcut;
        private SharedPreferences.Editor prefsEditor;
        private boolean shortcutChanged;

        private Editor(Context context) {
            this.context = context;
        }

        private SharedPreferences.Editor prefsEditor() {
            if (prefsEditor == null) prefsEditor = prefs(context).edit();
            return prefsEditor;
        }

        public Editor putBoolean(String key, boolean value) {
            if (target != null) putExtra(key, value ? "1" : "0");
            else prefsEditor().putBoolean(key, value);
            return this;
        }

        public Editor putInt(String key, int value) {
            if (target != null) putExtra(key, String.valueOf(value));
            else prefsEditor().putInt(key, value);
            return this;
        }

        public Editor putFloat(String key, float value) {
            if (target != null) putExtra(key, String.valueOf(value));
            else prefsEditor().putFloat(key, value);
            return this;
        }

        public Editor putString(String key, String value) {
            if (target != null) putExtra(key, value != null ? value : "");
            else prefsEditor().putString(key, value);
            return this;
        }

        /** Drops a shortcut's own answer, so the key inherits the global value again. */
        public Editor remove(String key) {
            if (target != null) {
                synchronized (target) {
                    if (!target.hasExtra(key)) return this;
                    target.putExtra(key, null);
                }
                shortcutChanged = true;
            }
            else prefsEditor().remove(key);
            return this;
        }

        // Skipping an unchanged value keeps a no-op from rewriting the file, which matters
        // for the screen distance: it is saved on every grip release, most of which move
        // nothing, and that call arrives on the render thread.
        private void putExtra(String key, String value) {
            synchronized (target) {
                if (target.hasExtra(key) && target.getExtra(key).equals(value)) return;
                target.putExtra(key, value);
            }
            shortcutChanged = true;
        }

        /** Writes everything collected so far. Synchronous, so a hard exit cannot lose it. */
        public void apply() {
            if (shortcutChanged) {
                synchronized (target) {
                    target.saveData();
                }
                shortcutChanged = false;
            }
            if (prefsEditor != null) {
                prefsEditor.commit();
                prefsEditor = null;
            }
        }
    }
}
