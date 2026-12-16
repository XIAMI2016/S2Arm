// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * App 界面语言（UiLanguage，同 iOS「界面语言」）宿主单测：
 * 七项和顺序对 ios/app_settings.m 界面语言那一组，六种语言也在 ios/s2a_l10n.h 认的名单里；
 * 每种语言换成 Locale 后落到 App 带的那份字符串（values / -zh / -b+zh+Hant / -ja / -fr / -es）；
 * 文案六种语言逐字对 iOS settings.language.*；读写：没有文件 = 跟随系统、坏值当跟随系统、跟随系统删文件、换名不留临时文件。
 * 用法：java org.s2arm.android.UiLanguageTest &lt;仓库根&gt; &lt;android/app/src/main/res&gt;
 */
public final class UiLanguageTest {
    private static int checks;

    private static void eq(Object got, Object want, String what) { checks++; if (!java.util.Objects.equals(want, got)) throw new AssertionError(what + ": got " + got + " want " + want); }
    private static void demand(boolean ok, String what) { checks++; if (!ok) throw new AssertionError(what); }

    private static String read(Path p) throws Exception { return new String(Files.readAllBytes(p), StandardCharsets.UTF_8); }

    private static String iosString(Path l10n, String lang, String key) throws Exception {
        Matcher m = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*=\\s*\"([^\"]*)\";").matcher(read(l10n.resolve(lang + ".lproj/S2ArmHost.strings")));
        if (!m.find()) throw new AssertionError("iOS " + lang + " has no " + key);
        return m.group(1);
    }

    private static String androidString(Path res, String dir, String name) throws Exception {
        Matcher m = Pattern.compile("<string name=\"" + Pattern.quote(name) + "\">([^<]*)</string>").matcher(read(res.resolve(dir + "/strings.xml")));
        if (!m.find()) throw new AssertionError(dir + " has no " + name);
        return m.group(1).replace("\\'", "'");
    }

    private static List<String> quoted(String text) {
        List<String> out = new ArrayList<>();
        for (Matcher m = Pattern.compile("@\"([^\"]*)\"").matcher(text); m.find(); ) out.add(m.group(1));
        return out;
    }

    /** 安卓按 Locale 挑字符串的那份目录（App 带的六份）：简体 zh 无文字代码 / Hans → values-zh，繁体 Hant → values-b+zh+Hant，英文 → values。 */
    private static String resourceDir(Locale l) {
        if (l.getLanguage().equals("zh")) return "Hant".equals(l.getScript()) ? "values-b+zh+Hant" : "values-zh";
        if (l.getLanguage().equals("en")) return "values";
        return "values-" + l.getLanguage();
    }

    public static void main(String[] args) throws Exception {
        Path repo = Path.of(args[0]), res = Path.of(args[1]), l10n = repo.resolve("ios/l10n");

        // 七项和顺序逐个对 iOS（ios/app_settings.m 界面语言那一组的 values 数组）
        Matcher values = Pattern.compile("NSArray \\*values = (@\\[@\"system\", @\"zh-Hans\"[^\\]]*\\]);").matcher(read(repo.resolve("ios/app_settings.m")));
        demand(values.find(), "ios/app_settings.m interface language values found");
        eq(UiLanguage.VALUES, quoted(values.group(1)), "seven values in iOS order");
        // 六种语言也是 iOS 起进程时认的那几种（ios/s2a_l10n.h s2a_l10n_apply_choice）
        Matcher apply = Pattern.compile("if \\(\\[(@\\[@\"zh-Hans\"[^\\]]*\\]) containsObject:c\\]\\)").matcher(read(repo.resolve("ios/s2a_l10n.h")));
        demand(apply.find(), "ios/s2a_l10n.h apply list found");
        eq(UiLanguage.VALUES.subList(1, UiLanguage.VALUES.size()), quoted(apply.group(1)), "six languages = iOS apply list");

        // 取值与 Locale：跟随系统不套；六种各自落到 App 带的那份字符串
        eq(UiLanguage.normalize(null), "system", "null = system");
        eq(UiLanguage.normalize(" ja \n"), "ja", "trimmed");
        eq(UiLanguage.normalize("de"), "system", "unknown = system");
        eq(UiLanguage.normalize("zh-hans"), "system", "case matters (same as iOS keys)");
        // 地区：六种界面语言都不带地区 → 手机的地区照旧交给游戏；跟随系统时进程语言就是手机的，原样
        for (String v : UiLanguage.VALUES.subList(1, UiLanguage.VALUES.size())) eq(UiLanguage.country(UiLanguage.locale(v), Locale.GERMANY), "DE", v + " keeps the phone's region");
        eq(UiLanguage.country(Locale.JAPAN, Locale.GERMANY), "JP", "a locale with a region keeps its own");
        eq(UiLanguage.country(Locale.JAPANESE, Locale.JAPANESE), "", "no region anywhere = none");
        eq(UiLanguage.locale("system"), null, "system: no override");
        for (String v : UiLanguage.VALUES.subList(1, UiLanguage.VALUES.size())) {
            Locale l = UiLanguage.locale(v);
            eq(l.toLanguageTag(), v, v + " locale tag");
            demand(Files.isRegularFile(res.resolve(resourceDir(l) + "/strings.xml")), v + " → " + resourceDir(l) + " shipped");
        }
        eq(resourceDir(UiLanguage.locale("zh-Hans")), "values-zh", "Simplified → values-zh");
        eq(resourceDir(UiLanguage.locale("zh-Hant")), "values-b+zh+Hant", "Traditional → values-b+zh+Hant");

        // 存取（真文件）
        Path root = Files.createTempDirectory("s2a-ui-language");
        File dir = root.toFile();
        eq(UiLanguage.read(dir), "system", "never set = system");
        UiLanguage.write(dir, "zh-Hant");
        eq(UiLanguage.read(dir), "zh-Hant", "write zh-Hant read zh-Hant");
        eq(read(root.resolve("ui_language")), "zh-Hant\n", "stored as the iOS key");
        eq(dir.list().length, 1, "no temporary file left");
        Files.write(root.resolve("ui_language"), "klingon".getBytes(StandardCharsets.US_ASCII));
        eq(UiLanguage.read(dir), "system", "unreadable value = system");
        UiLanguage.write(dir, "system");
        demand(!Files.exists(root.resolve("ui_language")), "system deletes the file");
        UiLanguage.write(dir, "system");
        demand(!Files.exists(root.resolve("ui_language")), "system when already unset: still nothing");
        Files.deleteIfExists(root);

        // 文案逐字同 iOS：标题、七项、重开提示；那一行 = 标题 + 分隔 + 选项
        String[][] langs = {{"values", "en", ": "}, {"values-zh", "zh-Hans", "："}, {"values-ja", "ja", "："}, {"values-fr", "fr", " : "},
                            {"values-es", "es", ": "}, {"values-b+zh+Hant", "zh-Hant", "："}};
        String[][] keys = {{"ui_language_system", "settings.language.system"}, {"ui_language_zh_hans", "settings.language.zhHans"},
                           {"ui_language_zh_hant", "settings.language.zhHant"}, {"ui_language_en", "settings.language.en"},
                           {"ui_language_ja", "settings.language.ja"}, {"ui_language_es", "settings.language.es"},
                           {"ui_language_fr", "settings.language.fr"}, {"ui_language_restart", "settings.language.restart"}};
        for (String[] l : langs) {
            String title = iosString(l10n, l[1], "settings.language");
            eq(androidString(res, l[0], "ui_language"), title, l[1] + " title = iOS");
            eq(androidString(res, l[0], "ui_language_item"), title + l[2] + "%1$s", l[1] + " row");
            for (String[] k : keys) eq(androidString(res, l[0], k[0]), iosString(l10n, l[1], k[1]), l[1] + " " + k[0] + " = iOS");
            demand(!androidString(res, l[0], "ui_language_save_failed").isEmpty(), l[1] + " save failure text");
        }

        System.out.println("PASS UiLanguageTest: " + checks + " checks");
    }
}
