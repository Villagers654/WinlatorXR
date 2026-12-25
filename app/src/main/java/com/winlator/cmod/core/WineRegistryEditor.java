package com.winlator.cmod.core;

import com.winlator.cmod.math.Mathf;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.Closeable;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.util.Iterator;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class WineRegistryEditor implements Closeable {
    private final File file;
    private final StringBuilder text;
    private boolean modified;
    private boolean createKeyIfNotExist = true;

    public static class Location {
        public final int offset;
        public final int start;
        public final int end;

        public Location(int offset, int start, int end) {
            this.offset = offset;
            this.start = start;
            this.end = end;
        }

        public int length() {
            return end - start;
        }
    }

    public WineRegistryEditor(File file) {
        this.file = file;
        // A launch sets several values in the same multi-megabyte registry.
        // Keep one working copy and publish it only after all edits succeed.
        text = new StringBuilder((int) Math.min(file.length(), 4 * 1024 * 1024) + 4096);
        if (!file.exists()) return;
        try (FileReader reader = new FileReader(file)) {
            char[] buffer = new char[StreamUtils.BUFFER_SIZE];
            int n;
            while ((n = reader.read(buffer)) != -1) text.append(buffer, 0, n);
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
    }

    private static String escape(String str) {
        return str.replace("\\", "\\\\").replace("\"", "\\\"");
    }

    private static String unescape(String str) {
        return str.replace("\\\"", "\"").replace("\\\\", "\\");
    }

    @Override
    public void close() {
        if (!modified) return;
        modified = false;
        File pending = null;
        try {
            pending = File.createTempFile("reg-", ".tmp", file.getAbsoluteFile().getParentFile());
            try (FileWriter writer = new FileWriter(pending)) {
                char[] buffer = new char[StreamUtils.BUFFER_SIZE];
                for (int i = 0; i < text.length(); i += buffer.length) {
                    int n = Math.min(buffer.length, text.length() - i);
                    text.getChars(i, i + n, buffer, 0);
                    writer.write(buffer, 0, n);
                }
            }
            if (!pending.renameTo(file)) throw new IOException("Cannot update " + file.getName());
        } catch (IOException e) {
            if (pending != null) pending.delete();
            throw new UncheckedIOException(e);
        }
    }

    public void setCreateKeyIfNotExist(boolean createKeyIfNotExist) {
        this.createKeyIfNotExist = createKeyIfNotExist;
    }

    private void createKey(String key, String name, String value) {
        long now = System.currentTimeMillis();
        long fileTime = (now + 11644473600000L) * 10000L;
        if (text.length() > 0 && text.charAt(text.length() - 1) != '\n') text.append('\n');
        text.append("\n[").append(escape(key)).append("] ").append(now / 1000)
                .append("\n#time=").append(Long.toHexString(fileTime)).append('\n')
                .append(name).append(value).append('\n');
        modified = true;
    }

    public String getStringValue(String key, String name) {
        return getStringValue(key, name, null);
    }

    public String getStringValue(String key, String name, String fallback) {
        String value = getRawValue(key, name);
        return value != null && value.length() >= 2 && value.startsWith("\"") && value.endsWith("\"")
                ? value.substring(1, value.length() - 1) : fallback;
    }

    public void setStringValue(String key, String name, String value) {
        setRawValue(key, name, value != null ? "\"" + escape(value) + "\"" : "\"\"");
    }

    public Integer getDwordValue(String key, String name) {
        return getDwordValue(key, name, null);
    }

    public Integer getDwordValue(String key, String name, Integer fallback) {
        String value = getRawValue(key, name);
        if (value == null || !value.startsWith("dword:")) return fallback;
        try {
            return Integer.parseUnsignedInt(value.substring(6), 16);
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    public void setDwordValue(String key, String name, int value) {
        setRawValue(key, name, "dword:" + String.format(Locale.ENGLISH, "%08x", value));
    }

    public void setHexValue(String key, String name, String value) {
        int start = (int) Mathf.roundTo(name == null ? 0 : name.length(), 2) + 7;
        StringBuilder lines = new StringBuilder();
        for (int i = 0, j = start; i < value.length(); i++) {
            if (i > 0 && (i % 2) == 0) lines.append(",");
            if (j++ > 56) {
                lines.append("\\\n  ");
                j = 8;
            }
            lines.append(value.charAt(i));
        }
        setRawValue(key, name, "hex:" + lines);
    }

    public void setHexValue(String key, String name, byte[] bytes) {
        StringBuilder data = new StringBuilder();
        for (byte b : bytes)
            data.append(String.format(Locale.ENGLISH, "%02x", Byte.toUnsignedInt(b)));
        setHexValue(key, name, data.toString());
    }

    private static String valuePrefix(String name) {
        return name == null ? "@=" : "\"" + escape(name) + "\"=";
    }

    private String getRawValue(String key, String name) {
        Location section = getKeyLocation(key, false);
        if (section == null) return null;
        Location value = getValueLocation(section, valuePrefix(name));
        return value == null ? null : unescape(text.substring(value.start, value.end));
    }

    public void setRawValue(String key, String name, String value) {
        Location section = getKeyLocation(key, false);
        String prefix = valuePrefix(name);
        if (section == null) {
            if (createKeyIfNotExist) createKey(key, prefix, value);
            return;
        }

        Location previous = getValueLocation(section, prefix);
        if (previous == null) {
            text.insert(section.end, "\n" + prefix + value);
        } else {
            if (value.equals(text.substring(previous.start, previous.end))) return;
            text.replace(previous.start, previous.end, value);
        }
        modified = true;
    }

    public void removeValue(String key, String name) {
        Location section = getKeyLocation(key, false);
        if (section == null) return;
        Location value = getValueLocation(section, valuePrefix(name));
        if (value != null) removeRegion(value);
    }

    public boolean removeKey(String key) {
        return removeKey(key, false);
    }

    public boolean removeKey(String key, boolean removeTree) {
        boolean removed = false;
        Location section;
        while ((section = getKeyLocation(key, removeTree)) != null) {
            removeRegion(section);
            removed = true;
            if (!removeTree) break;
        }
        return removed;
    }

    private void removeRegion(Location location) {
        int end = Math.min(location.end + 1, text.length());
        if (text.charAt(location.offset) == '[' && end < text.length() && text.charAt(end) == '\n') end++;
        text.delete(location.offset, end);
        modified = true;
    }

    private int lineEnd(int start) {
        int end = text.indexOf("\n", start);
        return end == -1 ? text.length() : end;
    }

    private Location getKeyLocation(String key, boolean subtree) {
        // Android's native literal matcher can skip directly to a header without
        // allocating a String for every preceding line in system.reg.
        String header = "[" + escape(key) + (subtree ? "" : "]");
        Matcher match = Pattern.compile(header, Pattern.LITERAL).matcher(text);
        while (match.find()) {
            int offset = match.start();
            if (offset > 0 && text.charAt(offset - 1) != '\n') continue;
            if (subtree && !key.endsWith("\\")) {
                if (match.end() == text.length()) continue;
                char next = text.charAt(match.end());
                if (next != ']' && next != '\\') continue;
            }
            int start = lineEnd(match.end());
            int end = text.indexOf("\n[", start);
            if (end == -1) end = text.length();
            while (end > start && text.charAt(end - 1) == '\n') end--;
            return new Location(offset, Math.min(start + 1, end), end);
        }
        return null;
    }

    private Location getValueLocation(Location section, String prefix) {
        int offset = section.start;
        while (offset < section.end) {
            int end = lineEnd(offset);
            if (end - offset >= prefix.length() && prefix.equals(text.substring(offset, offset + prefix.length()))) {
                // Hex data can span several lines with a trailing backslash.
                while (end < section.end && text.charAt(end - 1) == '\\') end = lineEnd(end + 1);
                return new Location(offset, offset + prefix.length(), end);
            }
            offset = end + 1;
        }
        return null;
    }

    public void importReg(String regFile) {
        try {
            JSONObject jobj = new JSONObject(regFile);
            Iterator<String> iterator = jobj.keys();
            while (iterator.hasNext()) {
                String key = iterator.next();
                JSONArray entries = jobj.getJSONArray(key);
                for (int i = 0; i < entries.length(); i++) {
                    JSONObject entry = entries.getJSONObject(i);
                    String type = entry.getString("type");
                    String name = (entry.getString("name").isEmpty()) ? null : entry.getString("name");
                    String value = entry.getString("value");
                    switch (type) {
                        case "String":
                            setStringValue(key, name, value);
                            break;
                        case "Dword":
                            setDwordValue(key, name, Integer.parseInt(value));
                            break;
                        default:
                            break;
                    }
                }
            }
        } catch (JSONException | NumberFormatException e) {
            modified = false;
            throw new IllegalArgumentException(e);
        }
    }
}
