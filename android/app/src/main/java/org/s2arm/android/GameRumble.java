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
import java.util.Locale;
import java.util.regex.Pattern;

/**
 * 震动强度档位（同 iOS S2ARumbleLevel，按款，0..5，缺省 2「标准」）：取值与存取，不碰 Android 接口（宿主单测直接跑）。
 * <ul>
 * <li>值在私有目录 game_rumble/&lt;程序号&gt;，一个十进制数；没有这个文件 = 2（同 iOS 没设过 S2ARumbleLevel）。
 *     存法同 GameVolume：每次现读文件、先写临时文件再换名。</li>
 * <li>倍率表在原生那一层（android/native/phone_feedback_policy.h s2a_android_rumble_gain），这里只管档位号；
 *     起局与局中都经 NativeBridge.setRumbleLevel 交给原生，手机马达和手柄马达同一档。</li>
 * <li>六档全列（同共用定义表与 iOS 设置页；安卓只有四指菜单这一个入口）。</li>
 * </ul>
 */
final class GameRumble {
    static final int LEVELS = 6;
    static final int DEFAULT = 2;
    static final String DIR = "game_rumble";
    private static final Pattern TITLE_ID = Pattern.compile("[0-9A-Fa-f]{16}");

    private GameRumble() {}

    /** 超范围按 iOS 截到 0 / 5。 */
    static int clamp(int level) {
        return Math.max(0, Math.min(LEVELS - 1, level));
    }

    /** 文件里的数：读不出来（空、不是数）当没设过 = 2；超范围截到 0..5。 */
    static int parse(String text) {
        if (text == null) return DEFAULT;
        String t = text.trim();
        if (t.isEmpty() || t.length() > 9 || !t.matches("-?[0-9]+")) return DEFAULT;
        return clamp(Integer.parseInt(t));
    }

    /** 这款的档位放在哪；程序号不是 16 位十六进制 → null（不存、按 2）。 */
    static File file(File privateRoot, String titleId) {
        if (privateRoot == null || titleId == null || !TITLE_ID.matcher(titleId).matches()) return null;
        return new File(new File(privateRoot, DIR), titleId.toUpperCase(Locale.ROOT));
    }

    static int read(File privateRoot, String titleId) {
        File f = file(privateRoot, titleId);
        if (f == null) return DEFAULT;
        try {
            if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS)) return DEFAULT;
            return parse(new String(Files.readAllBytes(f.toPath()), StandardCharsets.US_ASCII));
        } catch (IOException e) {
            return DEFAULT;
        }
    }

    /** 存这款的档位；「标准」删文件（回到没设过）。先写临时文件再换名。 */
    static void write(File privateRoot, String titleId, int level) throws IOException {
        File f = file(privateRoot, titleId);
        if (f == null) throw new IOException("bad title id: " + titleId);
        int v = clamp(level);
        if (v == DEFAULT) {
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
