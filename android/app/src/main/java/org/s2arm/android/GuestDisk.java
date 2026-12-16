// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/**
 * #3088: which backing the game memory uses this launch. Default memfd. A game whose previous session the system
 * ended for low memory while it was in front (ApplicationExitInfo REASON_LOW_MEMORY, importance foreground) uses an
 * unnamed file in the app's files dir from its next launch on, and keeps it: pages written back to the file can be
 * dropped under pressure, which shared anonymous memory cannot without swap. Games never killed that way stay on
 * memfd, so devices with enough memory pay no flash writeback. There is no player setting: the exit record decides.
 * The native side (android/native/runtime/vm/backing.c) reads only MARKER and still falls back to memfd when space or
 * its self-check fails. Pure Java so the host tests run it.
 */
final class GuestDisk {
    /** Read by backing.c at the first backing open of the :game process. */
    static final String MARKER = "guest-disk.enabled";
    /** files/guest-disk/: one empty file per game that needs the file backing, plus LAST. */
    static final String DIR = "guest-disk";
    /** "<titleId> <launch millis>": the game launched last, to tie the next exit record to it. */
    static final String LAST = "last";
    static final int REASON_LOW_MEMORY = 3;        // ApplicationExitInfo.REASON_LOW_MEMORY
    static final int IMPORTANCE_FOREGROUND = 100;  // ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND

    private GuestDisk() {}

    /**
     * Records whether the previous launch ended in a foreground low-memory kill, then sets MARKER for titleId and
     * records this launch. The arrays are the :game process exit records (any order); the newest one at or after the
     * previous launch belongs to it. Returns whether this launch asks for the file backing.
     */
    static boolean prepare(File files, String titleId, long now, String gameProcess,
                           String[] processes, long[] timestamps, int[] reasons, int[] importance) throws IOException {
        File dir = new File(files, DIR);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
        String[] last = readLast(new File(dir, LAST));
        if (last != null) {
            int found = LastSession.pick(gameProcess, Long.parseLong(last[1]), processes, timestamps);
            if (found >= 0 && found < reasons.length && found < importance.length
                    && reasons[found] == REASON_LOW_MEMORY && importance[found] <= IMPORTANCE_FOREGROUND)
                touch(new File(dir, last[0]));
        }
        boolean use = new File(dir, titleId).isFile();
        File marker = new File(files, MARKER);
        if (use) touch(marker);
        else Files.deleteIfExists(marker.toPath());
        File tmp = new File(dir, LAST + ".tmp");
        Files.write(tmp.toPath(), (titleId + " " + now + "\n").getBytes(StandardCharsets.US_ASCII));
        Files.move(tmp.toPath(), new File(dir, LAST).toPath(), StandardCopyOption.REPLACE_EXISTING,
            StandardCopyOption.ATOMIC_MOVE);
        return use;
    }

    /** {titleId, millis}, or null when there is no usable record. */
    private static String[] readLast(File file) throws IOException {
        if (!file.isFile()) return null;
        String[] parts = new String(Files.readAllBytes(file.toPath()), StandardCharsets.US_ASCII).trim().split(" ");
        return parts.length == 2 && parts[0].matches("[0-9A-F]{16}") && parts[1].matches("[0-9]{1,19}") ? parts : null;
    }

    private static void touch(File file) throws IOException {
        if (!file.isFile()) Files.write(file.toPath(), new byte[0]);
    }
}
