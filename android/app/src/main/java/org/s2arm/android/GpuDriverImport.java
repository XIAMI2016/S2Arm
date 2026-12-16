package org.s2arm.android;

import android.content.ContentResolver;
import android.content.Context;
import android.net.Uri;
import android.provider.DocumentsContract;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * 第三方 Vulkan 驱动（Turnip 等）的玩家入口：驱动目录放进 <filesDir>/gpu_drivers/<名字>，
 * 选择写进 <externalFilesDir>/gpu_drivers/selected.txt（原生 android/native/direct_session.c 读它；
 * 裸名字解析成 <filesDir>/gpu_drivers/<名字>）。目录里要有 meta.json 的 libraryName 和那个库文件。
 * 上限与原生同口径（S2A_GPU_DRIVER_MAX_FILES / S2A_GPU_DRIVER_MAX_BYTES）。
 */
final class GpuDriverImport {
    static final String DIR = "gpu_drivers";
    static final int MAX_FILES = 256;
    static final long MAX_BYTES = 512L << 20;
    static final long MAX_ARCHIVE_BYTES = 1L << 30;   // 复制进来的压缩包本身上限

    enum Reason { OK, NOT_ARCHIVE, TOO_MANY_FILES, TOO_LARGE, NO_META, NO_LIBRARY, NO_EXTERNAL, IO }

    static final class Result {
        final Reason reason;
        final String name;
        final String detail;
        final String warning;   // 已知坏驱动（非阻断）：命中的版本标签，UI 追加一句提示
        Result(Reason reason, String name, String detail) { this(reason, name, detail, null); }
        Result(Reason reason, String name, String detail, String warning) {
            this.reason = reason; this.name = name; this.detail = detail; this.warning = warning;
        }
    }

    // 已知画坏的驱动版本（按 meta.json 原文里的构建片段匹配；Peanuts 的 KnownDrivers.BAD 同一做法）：
    //   Turnip 27.0.0-R3（Mesa 27.0.0-devel git-c5ef4bdfab）在 Adreno 7xx 上花屏、菜单破损（2026-11-24/25，AYN Thor）。
    private static final String[][] KNOWN_BAD = {
        {"c5ef4bdfab", "Turnip 27.0.0-R3"},
    };

    private static final Pattern LIBRARY = Pattern.compile("\"libraryName\"\\s*:\\s*\"([^\"\\\\/]+)\"");

    private GpuDriverImport() { }

    static File privateRoot(Context context) { return new File(context.getFilesDir(), DIR); }

    /** 当前选择的驱动命中已知坏版本 → 版本标签；没选 / 没命中 = null。运行时审计用：只记日志，不拦开局。 */
    static String knownBadSelected(Context context) {
        String name = current(context);
        if (name == null) return null;
        File dir = name.startsWith("/") ? new File(name) : new File(privateRoot(context), name);
        File root = driverRoot(dir);
        return root == null ? null : knownBad(root);
    }

    static File externalRoot(Context context) {
        File external = context.getExternalFilesDir(null);
        return external == null ? null : new File(external, DIR);
    }

    /** 当前选中的驱动名；没有 / 读不到 = null（走系统驱动）。 */
    static String current(Context context) {
        File root = externalRoot(context);
        if (root == null) return null;
        File file = new File(root, "selected.txt");
        if (!file.isFile()) return null;
        try {
            String text = new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
            int end = 0;
            while (end < text.length() && text.charAt(end) != '\n' && text.charAt(end) != '\r') end++;
            String name = text.substring(0, end).trim();
            return name.isEmpty() ? null : name;
        } catch (IOException unreadable) {
            return null;
        }
    }

    /** 恢复系统驱动：只删选择文件，驱动文件留着（换回来不用再导一遍）。 */
    static boolean clear(Context context) {
        File root = externalRoot(context);
        if (root == null) return false;
        File file = new File(root, "selected.txt");
        return !file.exists() || file.delete();
    }

    static Result importZip(Context context, Uri uri) {
        ContentResolver resolver = context.getContentResolver();
        String shown = displayName(resolver, uri);
        File work = null;
        try {
            work = workDir(context);
            // 先整份复制进工作目录再解压：文件选择器给的 fd 不一定可 seek（原生解压第一步就要 RandomAccessFile），
            // 直接读 /proc/self/fd 会抛 IO。
            File zip = new File(work, "picked.zip");
            long copied = 0;
            byte[] buffer = new byte[1 << 16];
            try (InputStream in = resolver.openInputStream(uri); OutputStream out = new FileOutputStream(zip)) {
                if (in == null) return fail(Reason.IO, null, "cannot open the picked file", null);
                for (int n; (n = in.read(buffer)) > 0; ) {
                    copied += n;
                    if (copied > MAX_ARCHIVE_BYTES) return fail(Reason.TOO_LARGE, null, "archive larger than 1 GiB", null);
                    out.write(buffer, 0, n);
                }
            }
            File unpacked = new File(work, "z");
            try {
                GameMods.unpackZip(zip, shown, unpacked, MAX_FILES, MAX_BYTES);
            } catch (GameMods.Failure failure) {
                return fail(reasonOf(failure), null, shown, failure);
            }
            return finish(context, unpacked, baseName(shown));
        } catch (IOException error) {
            return fail(Reason.IO, null, String.valueOf(error.getMessage()), error);
        } catch (RuntimeException error) {
            // 非 UTF-8 的 zip 条目名会让 Java 的 zip 读取抛 IllegalArgumentException（Peanuts 同一坑）
            return fail(Reason.IO, null, String.valueOf(error), error);
        } finally {
            deleteQuietly(work);
        }
    }

    /** 调试入口（am start --es s2arm.debug_gpu_driver_zip <路径>）：不走文件选择器，直接导入一个文件。 */
    static Result importFile(Context context, File picked) {
        File work = null;
        try {
            if (!picked.isFile()) return fail(Reason.IO, null, "not a file: " + picked, null);
            if (picked.length() > MAX_ARCHIVE_BYTES) return fail(Reason.TOO_LARGE, null, "archive larger than 1 GiB", null);
            work = workDir(context);
            File zip = new File(work, "picked.zip");
            Files.copy(picked.toPath(), zip.toPath());
            File unpacked = new File(work, "z");
            try {
                GameMods.unpackZip(zip, picked.getName(), unpacked, MAX_FILES, MAX_BYTES);
            } catch (GameMods.Failure failure) {
                return fail(reasonOf(failure), null, picked.getName(), failure);
            }
            return finish(context, unpacked, baseName(picked.getName()));
        } catch (IOException error) {
            return fail(Reason.IO, null, String.valueOf(error.getMessage()), error);
        } catch (RuntimeException error) {
            return fail(Reason.IO, null, String.valueOf(error), error);
        } finally {
            deleteQuietly(work);
        }
    }

    static Result importTree(Context context, Uri tree) {
        ContentResolver resolver = context.getContentResolver();
        File work = null;
        try {
            work = workDir(context);
            Map<String, String> ids = new HashMap<>();
            Set<String> dirs = new HashSet<>();
            GameLibrary.walk(resolver, tree, ids, dirs);
            if (ids.size() > MAX_FILES) return fail(Reason.TOO_MANY_FILES, null, String.valueOf(ids.size()), null);
            File root = new File(work, "z");
            Files.createDirectories(root.toPath());
            long total = 0;
            byte[] buffer = new byte[1 << 16];
            for (Map.Entry<String, String> entry : ids.entrySet()) {
                File target = GameMods.inside(root, entry.getKey());
                if (target == null) continue;
                if (dirs.contains(entry.getKey())) { Files.createDirectories(target.toPath()); continue; }
                Files.createDirectories(target.getParentFile().toPath());
                try (InputStream in = resolver.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, entry.getValue()));
                     OutputStream out = new FileOutputStream(target)) {
                    if (in == null) return fail(Reason.IO, null, entry.getKey(), null);
                    for (int n; (n = in.read(buffer)) > 0; ) {
                        total += n;
                        if (total > MAX_BYTES) return fail(Reason.TOO_LARGE, null, entry.getKey(), null);
                        out.write(buffer, 0, n);
                    }
                }
            }
            String shown = displayName(resolver, DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree)));
            return finish(context, root, baseName(shown));
        } catch (IOException error) {
            return fail(Reason.IO, null, String.valueOf(error.getMessage()), error);
        } catch (RuntimeException error) {
            return fail(Reason.IO, null, String.valueOf(error), error);
        } finally {
            deleteQuietly(work);
        }
    }

    private static Result fail(Reason reason, String name, String detail, Throwable error) {
        android.util.Log.w("S2Arm", "gpu driver import: " + reason + (detail == null ? "" : " (" + detail + ")"), error);
        return new Result(reason, name, detail);
    }

    private static Reason reasonOf(GameMods.Failure failure) {
        switch (failure.message.kind) {
            case NOT_ARCHIVE: return Reason.NOT_ARCHIVE;
            case TOO_MANY_FILES: return Reason.TOO_MANY_FILES;
            case TOO_LARGE: return Reason.TOO_LARGE;
            default: return Reason.IO;
        }
    }

    /** 认出驱动目录（meta.json 在根或唯一一层子目录里）→ 校验 → 落到 <filesDir>/gpu_drivers/<名字> → 写选择。 */
    private static Result finish(Context context, File root, String fallbackName) throws IOException {
        File driver = driverRoot(root);
        if (driver == null) return fail(Reason.NO_META, null, null, null);
        String library = libraryName(driver);
        if (library == null || !new File(driver, library).isFile()) return fail(Reason.NO_LIBRARY, null, library, null);
        String name = safeName(driver == root ? fallbackName : driver.getName());
        if (name == null) name = safeName(fallbackName);
        if (name == null) return fail(Reason.IO, null, "unusable name", null);
        String warning = knownBad(driver);

        // 选择文件先确认能写，写不进去就别动已装驱动
        File external = externalRoot(context);
        if (external == null) return fail(Reason.NO_EXTERNAL, name, null, null);
        Files.createDirectories(external.toPath());

        // 换入：旧目录先让位成备份，装好才删；新目录装失败时把旧目录还原（Peanuts 的 .installing 同口径）
        File parent = privateRoot(context);
        Files.createDirectories(parent.toPath());
        File target = new File(parent, name);
        File backup = new File(parent, name + ".old-" + System.nanoTime());
        boolean hadOld = target.exists();
        try {
            if (hadOld && !target.renameTo(backup)) copyTree(target, backup);
            if (!driver.renameTo(target)) {
                copyTree(driver, target);
                GameMods.deleteTree(driver.toPath());
            }
        } catch (IOException | RuntimeException error) {
            if (hadOld && !target.exists() && backup.exists()) backup.renameTo(target);
            throw error;
        }
        if (hadOld) { try { GameMods.deleteTree(backup.toPath()); } catch (IOException ignored) { } }

        File selected = new File(external, "selected.txt");
        File tmp = new File(external, "selected.txt.tmp");
        Files.write(tmp.toPath(), (name + "\n").getBytes(StandardCharsets.UTF_8));
        if (!tmp.renameTo(selected)) {
            Files.deleteIfExists(selected.toPath());
            if (!tmp.renameTo(selected)) throw new IOException("cannot write selected.txt");
        }
        return new Result(Reason.OK, name, null, warning);
    }

    /** meta.json 的 name/description/driverVersion 命中已知坏构建 → 版本标签；没命中 = null。 */
    private static String knownBad(File driver) {
        File meta = new File(driver, "meta.json");
        String text;
        try {
            byte[] raw = Files.readAllBytes(meta.toPath());
            text = new String(raw, StandardCharsets.UTF_8).toLowerCase(java.util.Locale.ROOT);
        } catch (IOException unreadable) {
            return null;
        }
        for (String[] row : KNOWN_BAD) if (text.contains(row[0])) return row[1];
        return null;
    }

    private static File driverRoot(File root) {
        return driverRoot(root, 2);
    }

    /** meta.json 在根、或往下最多两层子目录里（驱动包常套一到两层文件夹）。 */
    private static File driverRoot(File root, int depth) {
        if (new File(root, "meta.json").isFile()) return root;
        if (depth <= 0) return null;
        File[] children = root.listFiles();
        if (children == null) return null;
        for (File child : children) {
            if (!child.isDirectory()) continue;
            File found = driverRoot(child, depth - 1);
            if (found != null) return found;
        }
        return null;
    }

    private static String libraryName(File driver) {
        File meta = new File(driver, "meta.json");
        try {
            byte[] raw = Files.readAllBytes(meta.toPath());
            if (raw.length > 1 << 16) return null;
            Matcher matcher = LIBRARY.matcher(new String(raw, StandardCharsets.UTF_8));
            return matcher.find() ? matcher.group(1) : null;
        } catch (IOException unreadable) {
            return null;
        }
    }

    private static File workDir(Context context) throws IOException {
        File work = new File(privateRoot(context), ".work-" + System.nanoTime());
        Files.createDirectories(work.toPath());
        return work;
    }

    private static void copyTree(File from, File to) throws IOException {
        if (from.isDirectory()) {
            Files.createDirectories(to.toPath());
            File[] children = from.listFiles();
            if (children != null) for (File child : children) copyTree(child, new File(to, child.getName()));
            return;
        }
        Files.createDirectories(to.getParentFile().toPath());
        Files.copy(from.toPath(), to.toPath());
    }

    private static void deleteQuietly(File path) {
        if (path == null) return;
        try { GameMods.deleteTree(path.toPath()); } catch (IOException ignored) { }
    }

    private static String baseName(String shown) {
        if (shown == null) return null;
        String name = new File(shown).getName();
        int dot = name.lastIndexOf('.');
        return dot > 0 ? name.substring(0, dot) : name;
    }

    /** 目录名：只留 [A-Za-z0-9._-]，其余换 _，不以点开头，最长 64。 */
    private static String safeName(String raw) {
        if (raw == null) return null;
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < raw.length() && out.length() < 64; i++) {
            char c = raw.charAt(i);
            boolean ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
            out.append(ok ? c : '_');
        }
        while (out.length() > 0 && out.charAt(0) == '.') out.deleteCharAt(0);
        return out.length() == 0 ? null : out.toString();
    }

    private static String displayName(ContentResolver resolver, Uri uri) {
        try (android.database.Cursor cursor = resolver.query(uri,
                new String[] {DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToNext() && cursor.getString(0) != null) return cursor.getString(0);
        } catch (RuntimeException ignored) { }
        return "driver";
    }
}
