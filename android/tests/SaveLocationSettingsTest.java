// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.HashMap;
import java.util.Map;

/**
 * Host JVM tests for SaveLocationSettings, macOS/Windows layout parity, string resources,
 * and Android launch/UI wiring.
 */
public final class SaveLocationSettingsTest {
    private static final String[] REQUIRED_STRINGS = {
        "save_location_settings", "save_location_help", "save_location_running_note",
        "save_location_default", "save_location_external", "save_location_none_picked",
        "save_location_current_root", "save_location_pick", "save_location_pick_unsupported",
        "save_location_perm_note", "save_location_grant_perm", "save_location_need_folder",
        "save_location_save", "save_location_saved"
    };

    private static final String[] LOCALE_DIRS = {
        "values", "values-zh", "values-b+zh+Hant", "values-ja", "values-fr", "values-es"
    };

    public static void main(String[] args) throws Exception {
        if (args.length < 2) {
            throw new IllegalArgumentException("usage: SaveLocationSettingsTest <resDir> <javaSrcDir>");
        }
        testFolderNameParity();
        testResolveAndNormalize();
        testEnvironmentApply();
        testStringResources(Paths.get(args[0]));
        testWiring(Paths.get(args[1]));
        System.out.println("SaveLocationSettingsTest: PASS");
    }

    private static void testFolderNameParity() {
        String gid = "01007ef00011e000";
        eq("Hollow Knight", SaveLocationSettings.folderName("Hollow Knight", gid), "plain English");
        eq("The Legend of Zelda Breath of the Wild",
            SaveLocationSettings.folderName("The Legend of Zelda: Breath of the Wild", gid), "strip colon");
        eq("Super Mario Odyssey",
            SaveLocationSettings.folderName("  Super   Mario   Odyssey... ", gid), "collapse spaces and trim");
        eq("01007EF00011E000", SaveLocationSettings.folderName("塞尔达传说", gid), "non-ASCII fallback");
        eq("01007EF00011E000", SaveLocationSettings.folderName("", gid), "empty fallback");
        eq("01007EF00011E000", SaveLocationSettings.folderName(null, gid), "null fallback");
        eq("01007EF00011E000", SaveLocationSettings.folderName("CON", gid), "Windows reserved CON");
        eq("01007EF00011E000", SaveLocationSettings.folderName("com1.game", gid), "Windows reserved COM1");
        String longName = "A Very Long Game Title That Definitely Exceeds Forty Eight Characters Limit";
        String capped = SaveLocationSettings.folderName(longName, gid);
        check(capped.length() <= SaveLocationSettings.NAME_MAX, "capped to NAME_MAX: " + capped);
        eq("A Very Long Game Title That Definitely Exceeds F", capped, "exact 48-char slice");
    }

    private static void testResolveAndNormalize() {
        SaveLocationSettings def = new SaveLocationSettings("default", "/storage/emulated/0/S2Arm");
        check(!def.isExternal(), "default mode is not external");
        eq(null, def.resolveGameFolder("01007EF00011E000", "Hollow Knight"), "default mode returns null");

        SaveLocationSettings ext = new SaveLocationSettings("external", "/storage/emulated/0/S2Arm/");
        check(ext.isExternal(), "external mode is external");
        eq("/storage/emulated/0/S2Arm/games/Hollow Knight/SaveData",
            ext.resolveGameFolder("01007ef00011e000", "Hollow Knight"), "macOS-aligned SaveData path");
        eq("/storage/emulated/0/S2Arm/games/01007EF00011E000/SaveData",
            ext.resolveGameFolder("01007ef00011e000", null), "fallback to uppercase titleId");

        // Negative controls: invalid roots and invalid titleId
        eq(null, ext.resolveGameFolder("bad-id", "Hollow Knight"), "reject bad titleId");
        eq(null, new SaveLocationSettings("external", "").resolveGameFolder("01007EF00011E000", "Game"), "reject empty root");
        eq(null, new SaveLocationSettings("external", "relative/path").resolveGameFolder("01007EF00011E000", "Game"), "reject relative root");
        eq(null, new SaveLocationSettings("external", "/storage/../etc").resolveGameFolder("01007EF00011E000", "Game"), "reject dotdot root");
        eq(null, new SaveLocationSettings("external", "/").resolveGameFolder("01007EF00011E000", "Game"), "reject filesystem root");
    }

    private static void testEnvironmentApply() {
        Map<String, String> envMap = new HashMap<>();
        SaveLocationSettings.Environment env = new SaveLocationSettings.Environment() {
            @Override public void set(String key, String value) { envMap.put(key, value); }
            @Override public void unset(String key) { envMap.remove(key); }
        };
        SaveLocationSettings.apply(env, "/storage/emulated/0/S2Arm/games/Hollow Knight/SaveData");
        eq("/storage/emulated/0/S2Arm/games/Hollow Knight/SaveData",
            envMap.get(SaveLocationSettings.ENV_SAVE_FOLDER), "sets S2A_SAVE_FOLDER");

        SaveLocationSettings.apply(env, null);
        check(!envMap.containsKey(SaveLocationSettings.ENV_SAVE_FOLDER), "unsets S2A_SAVE_FOLDER on null");

        SaveLocationSettings.apply(env, "/storage/emulated/0/../bad");
        check(!envMap.containsKey(SaveLocationSettings.ENV_SAVE_FOLDER), "unsets S2A_SAVE_FOLDER on unsafe path");
    }

    private static void testStringResources(Path resDir) throws Exception {
        for (String locale : LOCALE_DIRS) {
            Path xml = resDir.resolve(locale).resolve("strings.xml");
            String text = Files.readString(xml, StandardCharsets.UTF_8);
            for (String key : REQUIRED_STRINGS) {
                check(text.contains("name=\"" + key + "\""), locale + "/strings.xml missing " + key);
            }
        }
    }

    private static void testWiring(Path javaSrcDir) throws Exception {
        String gameActivity = Files.readString(javaSrcDir.resolve("GameActivity.java"), StandardCharsets.UTF_8);
        String mainActivity = Files.readString(javaSrcDir.resolve("MainActivity.java"), StandardCharsets.UTF_8);
        String libraryActivity = Files.readString(javaSrcDir.resolve("LibraryActivity.java"), StandardCharsets.UTF_8);
        check(gameActivity.contains("AndroidSaveLocationSettings.copyToLaunch("), "GameActivity copies snapshot");
        check(mainActivity.contains("AndroidSaveLocationSettings.apply("), "MainActivity applies snapshot once");
        check(libraryActivity.contains("AndroidSaveLocationSettings.show("), "LibraryActivity shows settings dialog");
        check(libraryActivity.contains("AndroidSaveLocationSettings.deliverPickedFolder("), "LibraryActivity delivers picked folder");
    }

    private static void eq(Object want, Object got, String label) {
        if (want == null ? got != null : !want.equals(got)) {
            throw new AssertionError(label + ": want=" + want + ", got=" + got);
        }
    }

    private static void check(boolean cond, String label) {
        if (!cond) throw new AssertionError("FAILED: " + label);
    }
}
