// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * App 界面语言（同 iOS「界面语言」S2AUILanguageKey）：取值与存取，不碰 Android 接口（宿主单测直接跑）。
 * <ul>
 * <li>七项同 iOS（ios/app_settings.m 界面语言那一组，同序）：跟随系统 / 简 / 繁 / 英 / 日 / 西 / 法。</li>
 * <li>值存在私有目录 ui_language 一个文件，全 App 一份；没有这个文件 = 跟随系统。主进程（游戏库）写，两个进程起来时都现读。</li>
 * <li>只在进程起来时套一次（UiLanguageSettings.wrap），改了要重开 App 才生效，同 iOS。
 *     不用系统 LocaleManager：它当场切语言、重建所有进程的 activity，会把正在跑的游戏局重建掉。</li>
 * </ul>
 */
final class UiLanguage {
    static final String SYSTEM = "system";
    static final List<String> VALUES = Arrays.asList(SYSTEM, "zh-Hans", "zh-Hant", "en", "ja", "es", "fr");
    static final String FILE = "ui_language";

    private UiLanguage() {}

    /** 认不出（空、不在七项里）当跟随系统。 */
    static String normalize(String value) {
        if (value == null) return SYSTEM;
        String v = value.trim();
        return VALUES.contains(v) ? v : SYSTEM;
    }

    /** 选的语言 → 套给界面的 Locale（BCP 47 标签：简 zh-Hans → values-zh，繁 zh-Hant → values-b+zh+Hant）；跟随系统 → null（不套）。 */
    static Locale locale(String value) {
        String v = normalize(value);
        return SYSTEM.equals(v) ? null : Locale.forLanguageTag(v);
    }

    /** 交给游戏的地区：进程语言自带地区就用它；界面语言选的六种都不带地区（zh-Hans、ja…），用手机自己的——换界面语言不能把地区一起换掉。 */
    static String country(Locale process, Locale phone) {
        return process.getCountry().isEmpty() ? phone.getCountry() : process.getCountry();
    }

    static File file(File privateRoot) {
        return privateRoot == null ? null : new File(privateRoot, FILE);
    }

    static String read(File privateRoot) {
        File f = file(privateRoot);
        if (f == null) return SYSTEM;
        try {
            if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS)) return SYSTEM;
            return normalize(new String(Files.readAllBytes(f.toPath()), StandardCharsets.US_ASCII));
        } catch (IOException e) {
            return SYSTEM;
        }
    }

    /** 存；跟随系统删文件（回到没设过）。先写临时文件再换名，另一进程不会读到半份。 */
    static void write(File privateRoot, String value) throws IOException {
        File f = file(privateRoot);
        if (f == null) throw new IOException("no private directory");
        String v = normalize(value);
        if (SYSTEM.equals(v)) {
            Files.deleteIfExists(f.toPath());
            return;
        }
        Files.createDirectories(f.getParentFile().toPath());
        File tmp = new File(f.getParentFile(), "." + f.getName() + ".tmp");
        Files.write(tmp.toPath(), (v + "\n").getBytes(StandardCharsets.US_ASCII));
        try {
            Files.move(tmp.toPath(), f.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
        } catch (AtomicMoveNotSupportedException e) {
            Files.move(tmp.toPath(), f.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }
}
