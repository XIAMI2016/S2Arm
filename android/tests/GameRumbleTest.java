// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * 震动强度档位（GameRumble，同 iOS S2ARumbleLevel）宿主单测：
 * 档数、缺省档对共用定义表 launchers/shared/game_settings.v1.json rumbleLevel 与 iOS（ios/vpad.m 缺省 2）；
 * 文案六种语言逐字对 iOS vpad.rumble.strength / vpad.rumble.level.0–5；
 * 读写：没有文件 = 2、坏值当 2、超范围截、2 删文件、换名写入不留临时文件、程序号不合规不存。
 * 用法：java org.s2arm.android.GameRumbleTest &lt;仓库根&gt; &lt;android/app/src/main/res&gt;
 */
public final class GameRumbleTest {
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

    public static void main(String[] args) throws Exception {
        Path repo = Path.of(args[0]), res = Path.of(args[1]), l10n = repo.resolve("ios/l10n");

        // 档数、缺省档对共用定义表（rumbleLevel 那一行：options 个数、default）与 iOS
        String table = read(repo.resolve("launchers/shared/game_settings.v1.json"));
        int at = table.indexOf("{\"id\": \"rumbleLevel\"");
        demand(at >= 0, "shared table has rumbleLevel");
        int next = table.indexOf("{\"id\":", at + 1);
        String line = table.substring(at, next < 0 ? table.length() : next);   // 这一项（可能跨行）到下一项之前
        Matcher def = Pattern.compile("\"default\": \"(\\d+)\"").matcher(line);
        demand(def.find(), "rumbleLevel default");
        eq(GameRumble.DEFAULT, Integer.parseInt(def.group(1)), "default level = shared table");
        int options = 0;
        for (Matcher v = Pattern.compile("\\{\"value\": \"\\d+\"").matcher(line); v.find(); ) options++;
        eq(GameRumble.LEVELS, options, "level count = shared table options");
        demand(read(repo.resolve("ios/vpad.m")).contains("return o ? MAX(0, MIN(5, [o integerValue])) : 2;"), "iOS menu default 2, range 0..5");

        // 取值
        eq(GameRumble.clamp(-1), 0, "clamp low");
        eq(GameRumble.clamp(9), 5, "clamp high");
        eq(GameRumble.parse(null), 2, "parse null");
        eq(GameRumble.parse(""), 2, "parse empty");
        eq(GameRumble.parse("x"), 2, "parse garbage");
        eq(GameRumble.parse("4\n"), 4, "parse newline");
        eq(GameRumble.parse("0"), 0, "parse weakest");
        eq(GameRumble.parse("7"), 5, "parse high clamps");
        eq(GameRumble.parse("-2"), 0, "parse negative clamps");
        eq(GameRumble.parse("99999999999"), 2, "parse overflow = unset");

        // 存取（真文件）
        Path root = Files.createTempDirectory("s2a-game-rumble");
        File dir = root.toFile();
        String id = "0100abcd12345678";
        eq(GameRumble.file(dir, id), new File(new File(dir, "game_rumble"), "0100ABCD12345678"), "file per game, upper-case id");
        eq(GameRumble.file(dir, "../x/0000000000"), null, "bad id: no file");
        eq(GameRumble.read(dir, id), 2, "never set = standard");
        GameRumble.write(dir, id, 5);
        eq(GameRumble.read(dir, id), 5, "write 5 read 5");
        eq(read(root.resolve("game_rumble/0100ABCD12345678")), "5\n", "stored as a plain number");
        String[] left = new File(dir, "game_rumble").list();
        eq(left == null ? 0 : left.length, 1, "no temporary file left");
        GameRumble.write(dir, id, 0);
        eq(GameRumble.read(dir, id), 0, "weakest is stored");
        GameRumble.write(dir, id, 2);
        demand(!Files.exists(root.resolve("game_rumble/0100ABCD12345678")), "standard deletes the file");
        eq(GameRumble.read(dir, id), 2, "back to standard");
        GameRumble.write(dir, id, 2);
        demand(!Files.exists(root.resolve("game_rumble/0100ABCD12345678")), "standard when already unset: still nothing");
        eq(GameRumble.read(dir, "0100000000000001"), 2, "another game untouched");
        boolean refused = false;
        try { GameRumble.write(dir, "nope", 3); } catch (java.io.IOException e) { refused = true; }
        demand(refused, "bad id: write refused");
        try (java.util.stream.Stream<Path> walk = Files.walk(root)) {
            walk.sorted(java.util.Comparator.reverseOrder()).forEach(p -> p.toFile().delete());
        }

        // 文案逐字同 iOS：标题 vpad.rumble.strength、六档 vpad.rumble.level.0–5；菜单那一行 = 标题 + 分隔 + 档名
        String[][] langs = {{"values", "en", ": "}, {"values-zh", "zh-Hans", "："}, {"values-ja", "ja", "："}, {"values-fr", "fr", " : "},
                            {"values-es", "es", ": "}, {"values-b+zh+Hant", "zh-Hant", "："}};
        for (String[] l : langs) {
            String title = iosString(l10n, l[1], "vpad.rumble.strength");
            eq(androidString(res, l[0], "rumble_strength"), title, l[1] + " title = iOS");
            eq(androidString(res, l[0], "rumble_strength_item"), title + l[2] + "%1$s", l[1] + " menu row");
            for (int i = 0; i < GameRumble.LEVELS; i++)
                eq(androidString(res, l[0], "rumble_level_" + i), iosString(l10n, l[1], "vpad.rumble.level." + i), l[1] + " level " + i + " = iOS");
            demand(!androidString(res, l[0], "rumble_strength_save_failed").isEmpty(), l[1] + " save failure text");
        }

        System.out.println("PASS GameRumbleTest: " + checks + " checks");
    }
}
