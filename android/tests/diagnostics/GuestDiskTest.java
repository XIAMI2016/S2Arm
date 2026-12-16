// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;

/**
 * #3088: the game-memory backing choice. Expectations are written by hand from the rule (a foreground
 * REASON_LOW_MEMORY = 3 exit of the previous launch's :game process turns that game to the file backing for good)
 * and the platform constants; nothing is computed by GuestDisk itself.
 */
public final class GuestDiskTest {
    private static int checks, fails;
    private static final String GAME = "org.s2arm.android.w2:game";
    private static final String A = "0100000000010000", B = "0100000000020000";

    private static void expect(String what, Object want, Object got) {
        checks++;
        if (!java.util.Objects.equals(want, got)) {
            fails++;
            System.out.println("【红】" + what + "\n  期望 " + want + "\n  真结果 " + got);
        }
    }

    private static boolean launch(File files, String title, long now, String[] p, long[] t, int[] r, int[] imp)
            throws IOException {
        return GuestDisk.prepare(files, title, now, GAME, p, t, r, imp);
    }

    private static final String[] NONE_P = {};
    private static final long[] NONE_T = {};
    private static final int[] NONE_I = {};

    public static void main(String[] args) throws IOException {
        Path root = Files.createTempDirectory("guestdisk");
        File files = root.toFile();
        File marker = new File(files, "guest-disk.enabled");
        try {
            // 第一次起局：没有上一局记录 → memfd，记下本局
            expect("首局用 memfd", false, launch(files, A, 1000, NONE_P, NONE_T, NONE_I, NONE_I));
            expect("首局不留标记", false, marker.exists());
            expect("首局记下本局", A + " 1000\n",
                new String(Files.readAllBytes(root.resolve("guest-disk/last")), StandardCharsets.US_ASCII));

            // A 上一局被用户划掉（REASON_USER_REQUESTED = 10）→ 仍 memfd
            expect("用户结束不切换", false, launch(files, A, 2000,
                new String[] {GAME}, new long[] {1500}, new int[] {10}, new int[] {100}));

            // A 上一局在后台被低内存回收（importance 400 = CACHED）→ 不算，仍 memfd
            expect("后台低内存不切换", false, launch(files, A, 3000,
                new String[] {GAME}, new long[] {2500}, new int[] {3}, new int[] {400}));

            // 早于上一局起局时刻的低内存记录属于更早的局 → 不算
            expect("旧记录不算", false, launch(files, A, 4000,
                new String[] {GAME}, new long[] {2999}, new int[] {3}, new int[] {100}));

            // 别的进程（库页）低内存 → 不算
            expect("非游戏进程不算", false, launch(files, A, 5000,
                new String[] {"org.s2arm.android.w2"}, new long[] {4500}, new int[] {3}, new int[] {100}));

            // A 上一局在前台被低内存结束；这次起的是 B → B 仍 memfd，A 记上
            expect("B 不受 A 影响", false, launch(files, B, 6000,
                new String[] {GAME, GAME}, new long[] {5200, 5600}, new int[] {10, 3}, new int[] {100, 100}));
            expect("A 记为要文件后备", true, new File(files, "guest-disk/" + A).isFile());
            expect("B 局不留标记", false, marker.exists());

            // 再起 A → 文件后备，标记在
            expect("A 改用文件后备", true, launch(files, A, 7000, NONE_P, NONE_T, NONE_I, NONE_I));
            expect("A 局留标记", true, marker.isFile());

            // 之后 A 正常退出，仍沿用（一次被杀即长期用）
            expect("A 沿用文件后备", true, launch(files, A, 8000,
                new String[] {GAME}, new long[] {7500}, new int[] {10}, new int[] {100}));

            // 切回 B → 标记撤掉
            expect("B 撤标记", false, launch(files, B, 9000, NONE_P, NONE_T, NONE_I, NONE_I) || marker.exists());

            // 最新那条才算：B 局先有一条前台低内存、后有一条更新的用户结束 → 取最新（用户结束）
            expect("取最新记录", false, launch(files, A, 10000,
                new String[] {GAME, GAME}, new long[] {9800, 9500}, new int[] {10, 3}, new int[] {100, 100})
                && new File(files, "guest-disk/" + B).isFile());
            expect("B 没被记上", false, new File(files, "guest-disk/" + B).isFile());

            // 坏的 last 记录 → 当没有，不抛
            Files.write(root.resolve("guest-disk/last"), "garbage\n".getBytes(StandardCharsets.US_ASCII));
            expect("坏记录当没有", false, launch(files, B, 11000,
                new String[] {GAME}, new long[] {10500}, new int[] {3}, new int[] {100}));
        } finally {
            try (java.util.stream.Stream<Path> walk = Files.walk(root)) {
                walk.sorted(Comparator.reverseOrder()).map(Path::toFile).forEach(File::delete);
            }
        }
        System.out.println((fails == 0 ? "PASS" : "FAIL") + ": GuestDisk " + (checks - fails) + "/" + checks);
        if (fails != 0) System.exit(1);
    }
}
