// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.util.Arrays;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;

/**
 * Pure Java save-location policy (no Android imports so host JVM tests run it directly).
 *
 * <p>Two modes:
 * <ul>
 *   <li>{@link #MODE_DEFAULT}: keep saves strictly inside the app private directory (default).</li>
 *   <li>{@link #MODE_EXTERNAL}: bind {@code S2A_SAVE_FOLDER} to
 *       {@code <externalRoot>/games/<folderName>/SaveData}, matching the macOS / Windows layout
 *       ({@code pack/jobs/layout.py folder_name}) so external sync tools can map both sides directly.</li>
 * </ul>
 *
 * <p>The runtime still reads/writes live saves exclusively in private storage; {@code SaveFolder.cs}
 * only imports before game boot and writes back on clean exit if the external directory was untouched
 * during the session.
 */
final class SaveLocationSettings {
    static final String ENV_SAVE_FOLDER = "S2A_SAVE_FOLDER";
    static final String MODE_DEFAULT = "default";
    static final String MODE_EXTERNAL = "external";
    static final int NAME_MAX = 48;

    private static final Set<String> WIN_RESERVED = new HashSet<>(Arrays.asList(
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    ));

    interface Environment {
        void set(String key, String value);
        void unset(String key);
    }

    final String mode;
    final String externalRoot;

    SaveLocationSettings(String mode, String externalRoot) {
        this.mode = MODE_EXTERNAL.equals(mode) ? MODE_EXTERNAL : MODE_DEFAULT;
        this.externalRoot = normalizeRoot(externalRoot);
    }

    boolean isExternal() {
        return MODE_EXTERNAL.equals(mode);
    }

    /**
     * Sanitizes the game's English name identically to {@code pack/jobs/layout.py folder_name}:
     * keep {@code [A-Za-z0-9 \-_.()&]}, collapse repeated spaces, strip leading/trailing spaces and
     * dots, cap to {@link #NAME_MAX} chars, re-strip, and fall back to uppercase 16-hex {@code titleId}
     * when empty or Windows-reserved.
     */
    static String folderName(String englishName, String titleId) {
        String gid = titleId == null ? "" : titleId.trim().toUpperCase(Locale.ROOT);
        String raw = englishName == null ? "" : englishName;
        StringBuilder cleaned = new StringBuilder(raw.length());
        for (int i = 0; i < raw.length(); i++) {
            char c = raw.charAt(i);
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                    || c == ' ' || c == '-' || c == '_' || c == '.' || c == '(' || c == ')' || c == '&') {
                cleaned.append(c);
            }
        }
        String collapsed = collapseSpaces(cleaned.toString());
        String trimmed = stripSpacesAndDots(collapsed);
        if (trimmed.length() > NAME_MAX) {
            trimmed = stripSpacesAndDots(trimmed.substring(0, NAME_MAX));
        }
        if (trimmed.isEmpty()) return gid;
        int dot = trimmed.indexOf('.');
        String stem = (dot >= 0 ? trimmed.substring(0, dot) : trimmed).toUpperCase(Locale.ROOT);
        if (WIN_RESERVED.contains(stem)) return gid;
        return trimmed;
    }

    /**
     * Resolves {@code <externalRoot>/games/<folderName>/SaveData} for one game, or {@code null}
     * when default mode is active, root is missing/invalid, or {@code titleId} is not 16 hex digits.
     */
    String resolveGameFolder(String titleId, String englishName) {
        if (!isExternal() || externalRoot.isEmpty()) return null;
        if (titleId == null || !titleId.matches("[0-9A-Fa-f]{16}")) return null;
        String name = folderName(englishName, titleId);
        if (name.isEmpty()) return null;
        return externalRoot + "/games/" + name + "/SaveData";
    }

    /** Validates and normalizes an external directory root; returns "" when empty or unsafe. */
    static String normalizeRoot(String path) {
        if (path == null) return "";
        String p = path.trim();
        if (p.isEmpty() || !p.startsWith("/") || p.indexOf('\0') >= 0 || p.indexOf('\\') >= 0) return "";
        while (p.length() > 1 && p.endsWith("/")) p = p.substring(0, p.length() - 1);
        if ("/".equals(p)) return "";
        String[] parts = p.substring(1).split("/", -1);
        StringBuilder out = new StringBuilder(p.length());
        for (String part : parts) {
            if (part.isEmpty()) continue;
            if (".".equals(part) || "..".equals(part)) return "";
            out.append('/').append(part);
        }
        return out.toString();
    }

    /** Applies the launch snapshot into the :game process environment once before Host creation. */
    static void apply(Environment env, String gameFolder) {
        String normalized = normalizeRoot(gameFolder);
        if (!normalized.isEmpty()) env.set(ENV_SAVE_FOLDER, normalized);
        else env.unset(ENV_SAVE_FOLDER);
    }

    private static String collapseSpaces(String s) {
        StringBuilder out = new StringBuilder(s.length());
        boolean prevSpace = false;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == ' ') {
                if (!prevSpace) out.append(' ');
                prevSpace = true;
            } else {
                out.append(c);
                prevSpace = false;
            }
        }
        return out.toString();
    }

    private static String stripSpacesAndDots(String s) {
        int start = 0, end = s.length();
        while (start < end && (s.charAt(start) == ' ' || s.charAt(start) == '.')) start++;
        while (end > start && (s.charAt(end - 1) == ' ' || s.charAt(end - 1) == '.')) end--;
        return s.substring(start, end);
    }
}
