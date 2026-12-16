// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * 在手机上出包的原件来源：玩家用系统目录选择器（ACTION_OPEN_DOCUMENT_TREE）选自己放游戏的目录，App 记住它
 * （takePersistableUriPermission）。原件（NSP / XCI / NSZ / XCZ：本体、更新、DLC）原地读，不挪、不拷：
 * App 进程里用 ContentResolver 打开成文件描述符，经本地 socket（SCM_RIGHTS）交给 guest 里的
 * tool/tools/fd_exec.py，它在出包目录的 src/ 下按原相对路径建软链指向 /proc/self/fd/N，再 exec 出包命令。
 * prod.keys（旁边有 title.keys 一并）是几 KB 的小文件，拷进本次出包目录；目录里找不到就用玩家另选的那份。
 */
final class PackSource implements OnDevicePack.Source, AutoCloseable {
    static final String PREFS = "pack", TREE = "tree", KEYS_DOC = "keysDoc";
    static final String TITLE_KEYS = "title.keys";
    /** 一条 SCM_RIGHTS 消息最多带的描述符（内核 SCM_MAX_FD = 253，留余量）。 */
    static final int MAX_FILES = 250;

    /** 目录里的一个文件。 */
    static final class Doc {
        final String rel;
        final Uri uri;
        final long size;
        Doc(String rel, Uri uri, long size) { this.rel = rel; this.uri = uri; this.size = size; }
    }

    /** 一次扫描的结果：原件、prod.keys（目录里的，没有为 null）、它旁边的 title.keys（没有为 null）。 */
    static final class Scan {
        final List<Doc> games = new ArrayList<>();
        Doc keys, titleKeys;
        long gameBytes() { long n = 0; for (Doc d : games) n += d.size; return n; }
        /** 原件全是 NUP 容器（不加密）：出包不需要 prod.keys。混着 .nsp / .xci 时它们仍要密钥解。 */
        boolean onlyNup() { if (games.isEmpty()) return false; for (Doc d : games) if (!isNup(d.rel)) return false; return true; }
        /** 出包前要复制进应用私有目录的 .nup 字节数（{@link PackSource#stageNup}）。 */
        long nupBytes() { long n = 0; for (Doc d : games) if (isNup(d.rel)) n += d.size; return n; }
    }

    static boolean isGame(String name) {
        String n = name.toLowerCase(Locale.ROOT);
        return n.endsWith(".nsp") || n.endsWith(".xci") || n.endsWith(".nsz") || n.endsWith(".xcz")
            || isNup(name);   // SW2 的 NUP 容器（一个文件装本体 + 更新 + DLC，不加密、不要 prod.keys）
    }

    static boolean isNup(String name) { return name.toLowerCase(Locale.ROOT).endsWith(".nup"); }

    static Uri tree(Context c) {
        String s = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(TREE, null);
        return s == null ? null : Uri.parse(s);
    }

    /**
     * 玩家单独选过、现在还能用的 prod.keys；没选过返回 null。文件没了、读不了或内容不是密钥的，忘掉这条记录再返回 null，
     * 开始出包就会让玩家重选（#3137：选成了游戏原件，删掉原件后每次出包都停在「找不到那个文件」，没有重选的入口）。
     * 要读文件，只在后台线程调。
     */
    static Uri keysDoc(Context c) {
        String s = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEYS_DOC, null);
        if (s == null) return null;
        Uri uri = Uri.parse(s);
        if (isKeys(c, uri)) return uri;
        Log.w("S2Arm", "Remembered prod.keys is gone or not a key file, asking again: " + uri);
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().remove(KEYS_DOC).apply();
        release(c.getContentResolver(), s);
        return null;
    }

    /** 这个文档读得出、内容是 prod.keys。 */
    static boolean isKeys(Context c, Uri uri) {
        try (InputStream in = c.getContentResolver().openInputStream(uri)) {
            return in != null && OnDevicePack.isKeys(in);
        } catch (IOException | RuntimeException unreadable) {   // 文件没了 / 权限没了 / 提供方拒绝：都按不能用算
            Log.w("S2Arm", "Cannot read key file " + uri, unreadable);
            return false;
        }
    }

    private static void release(ContentResolver r, String uri) {
        try {
            r.releasePersistableUriPermission(Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (SecurityException alreadyGone) {
            Log.i("S2Arm", "Old pack folder permission already gone: " + uri);
        }
    }

    /** 记住玩家选的目录（或单独选的 prod.keys）：拿长期读权限，换了就放掉旧的。 */
    static void remember(Context c, String key, Uri uri) {
        ContentResolver r = c.getContentResolver();
        r.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        String old = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(key, null);
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString(key, uri.toString()).apply();
        if (old != null && !old.equals(uri.toString())) release(r, old);
    }

    /** 给玩家看的目录名：主存储下写相对路径（Download/Switch），别的卷写「卷名：路径」。 */
    static String shown(Uri tree) {
        String id = DocumentsContract.getTreeDocumentId(tree);
        int colon = id.indexOf(':');
        if (colon < 0) return id;
        String vol = id.substring(0, colon), path = id.substring(colon + 1);
        return "primary".equals(vol) ? (path.isEmpty() ? "/" : path) : vol + "：" + path;
    }

    /** 扫玩家选的目录：子目录 {@link OnDevicePack#KEYS_DEPTH} 层内（同 oneclick.sh「子目录深 4 层内都算」），隐藏目录不进；prod.keys 浅的优先。 */
    static Scan scan(ContentResolver r, Uri tree) throws IOException {
        Scan s = new Scan();
        List<String[]> level = new ArrayList<>();
        level.add(new String[] {DocumentsContract.getTreeDocumentId(tree), ""});
        for (int depth = 0; depth <= OnDevicePack.KEYS_DEPTH && !level.isEmpty(); depth++) {
            List<String[]> next = new ArrayList<>();
            List<Doc> keysHere = new ArrayList<>(), titleHere = new ArrayList<>();
            for (String[] dir : level) {
                Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, dir[0]);
                String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE};
                try (Cursor c = r.query(children, cols, null, null, null)) {
                    if (c == null) throw new OnDevicePack.Failure("读不出目录内容：" + dir[1]);
                    while (c.moveToNext()) {
                        String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                        long size = c.isNull(3) ? 0 : c.getLong(3);
                        if (name == null || name.isEmpty() || name.contains("/")) continue;
                        String rel = dir[1].isEmpty() ? name : dir[1] + "/" + name;
                        if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                            if (!name.startsWith(".")) next.add(new String[] {id, rel});
                        } else if (isGame(name)) {
                            s.games.add(new Doc(rel, DocumentsContract.buildDocumentUriUsingTree(tree, id), size));
                        } else if (name.equalsIgnoreCase(OnDevicePack.KEYS)) {
                            keysHere.add(new Doc(rel, DocumentsContract.buildDocumentUriUsingTree(tree, id), size));
                        } else if (name.equalsIgnoreCase(TITLE_KEYS)) {
                            titleHere.add(new Doc(rel, DocumentsContract.buildDocumentUriUsingTree(tree, id), size));
                        }
                    }
                } catch (SecurityException lost) {
                    throw new OnDevicePack.Failure("没有这个目录的读取权限了，请重新选一次游戏目录", lost);
                }
            }
            if (s.keys == null && !keysHere.isEmpty()) {
                keysHere.sort((a, b) -> a.rel.compareTo(b.rel));
                s.keys = keysHere.get(0);
                String parent = parentOf(s.keys.rel);
                for (Doc t : titleHere) if (parentOf(t.rel).equals(parent)) s.titleKeys = t;
            }
            level = next;
        }
        s.games.sort((a, b) -> a.rel.compareTo(b.rel));
        return s;
    }

    private static String parentOf(String rel) {
        int slash = rel.lastIndexOf('/');
        return slash < 0 ? "" : rel.substring(0, slash);
    }

    private final Context context;
    private final ContentResolver resolver;
    private final Scan scan;
    private final Uri keysFallback;
    private LocalServerSocket server;
    private String name;
    private volatile boolean accepted;
    private Thread serving;
    private final List<ParcelFileDescriptor> open = new ArrayList<>();

    PackSource(Context context, Scan scan, Uri keysFallback) {
        this.context = context;
        this.resolver = context.getContentResolver();
        this.scan = scan;
        this.keysFallback = keysFallback;
    }

    @Override public List<String> games() {
        List<String> out = new ArrayList<>();
        for (Doc d : scan.games) out.add(d.rel + "（" + d.size + " 字节）");
        return out;
    }

    @Override public long gameBytes() { return scan.gameBytes(); }

    @Override public File keys(File dir) throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new OnDevicePack.Failure("建不出密钥目录：" + dir);
        Uri keys = scan.keys != null ? scan.keys.uri : keysFallback;
        if (keys == null && scan.onlyNup()) return new File(dir, OnDevicePack.KEYS);   // 全是 NUP、不加密：不拷密钥，oneclick 按 NUP 分支跳过
        if (keys == null) throw new OnDevicePack.Failure("游戏目录里没有 " + OnDevicePack.KEYS + "，也没有单独选过");
        File out = new File(dir, OnDevicePack.KEYS);
        copy(keys, out);
        if (scan.keys != null && scan.titleKeys != null) copy(scan.titleKeys.uri, new File(dir, TITLE_KEYS));
        return out;
    }

    private void copy(Uri from, File to) throws IOException {
        try (InputStream in = resolver.openInputStream(from)) {
            if (in == null) throw new OnDevicePack.Failure("打不开 " + to.getName());
            Files.copy(in, to.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (SecurityException lost) {
            throw new OnDevicePack.Failure("没有 " + to.getName() + " 的读取权限了，请重新选一次", lost);
        }
    }

    /**
     * .nup 先复制成应用私有目录里的真实文件：guest 里的 nx_unpack（.NET）经 fd 软链打开时 CanSeek=false（实测），
     * 随机读不了；真实文件没有这个问题。复制落在 run 目录的 src/，出包结束随 run 目录一起删。
     */
    @Override public void stageNup(File srcDir, OnDevicePack.Listener listener) throws IOException {
        List<Doc> nups = new ArrayList<>();
        for (Doc d : scan.games) if (isNup(d.rel)) nups.add(d);
        if (nups.isEmpty()) return;
        if (!srcDir.isDirectory() && !srcDir.mkdirs()) throw new OnDevicePack.Failure("建不出出包暂存目录：" + srcDir);
        java.util.Set<String> used = new java.util.HashSet<>();
        for (Doc d : nups) {
            String base = d.rel.substring(d.rel.lastIndexOf('/') + 1);
            String name = base;
            for (int n = 2; used.contains(name); n++) name = n + "-" + base;
            used.add(name);
            File to = new File(srcDir, name);
            listener.line(String.format(Locale.ROOT, "[复制] %s → 应用私有目录（%.1f GB，出包结束后自动删除）", d.rel, d.size / 1e9));
            long done = 0, next = 512L << 20;
            try (InputStream in = resolver.openInputStream(d.uri); OutputStream out = Files.newOutputStream(to.toPath())) {
                byte[] buf = new byte[8 << 20];
                for (int got; (got = in.read(buf)) > 0; ) {
                    out.write(buf, 0, got);
                    done += got;
                    if (done >= next) { listener.line(String.format(Locale.ROOT, "  [复制] %.1f / %.1f GB", done / 1e9, d.size / 1e9)); next += 512L << 20; }
                }
            } catch (IOException e) {
                throw new OnDevicePack.Failure("复制 " + d.rel + " 失败：" + e.getMessage(), e);
            }
            if (d.size > 0 && done != d.size) throw new OnDevicePack.Failure("复制 " + d.rel + " 不完整：" + done + " / " + d.size + " 字节");
            listener.line(String.format(Locale.ROOT, "[复制] 完成：%s（%.1f GB）", name, done / 1e9));
        }
    }

    @Override public long copyBytes() { return scan.nupBytes(); }

    /**
     * 打开全部原件、起本地 socket 等 guest 的 fd_exec.py 连上：发一行 JSON（相对路径表，顺序同描述符）+ SCM_RIGHTS。
     * 只接一个连接；发完就关掉本进程这边的描述符（guest 收到的是各自的副本）。
     */
    @Override public String serve() throws IOException {
        if (scan.games.isEmpty()) throw new OnDevicePack.Failure("游戏目录里没有 .nsp / .xci / .nsz / .xcz / .nup");
        if (scan.games.size() > MAX_FILES) throw new OnDevicePack.Failure("游戏目录里的原件超过 " + MAX_FILES + " 份，请只放这一款的本体、更新和 DLC");
        // .nup 已由 stageNup 复制成 src/ 里的真实文件，不再走描述符
        List<Doc> sent = new ArrayList<>();
        for (Doc d : scan.games) if (!isNup(d.rel)) sent.add(d);
        FileDescriptor[] fds = new FileDescriptor[sent.size()];
        StringBuilder json = new StringBuilder("[");
        for (int i = 0; i < fds.length; i++) {
            Doc d = sent.get(i);
            ParcelFileDescriptor pfd;
            try {
                pfd = resolver.openFileDescriptor(d.uri, "r");
            } catch (SecurityException lost) {
                throw new OnDevicePack.Failure("没有这个目录的读取权限了，请重新选一次游戏目录", lost);
            }
            if (pfd == null) throw new OnDevicePack.Failure("打不开原件：" + d.rel);
            open.add(pfd);
            fds[i] = pfd.getFileDescriptor();
            if (i > 0) json.append(',');
            json.append(quote(d.rel));
        }
        json.append("]\n");
        name = "s2a-pack-" + android.os.Process.myPid() + "-" + System.nanoTime();
        server = new LocalServerSocket(name);
        byte[] line = json.toString().getBytes(StandardCharsets.UTF_8);
        serving = new Thread(() -> {
            try (LocalSocket s = server.accept()) {
                accepted = true;
                s.setFileDescriptorsForSend(fds);
                OutputStream out = s.getOutputStream();
                out.write(line);
                out.flush();
                s.shutdownOutput();
            } catch (IOException e) {
                Log.i("S2Arm", "Pack source socket closed before a guest connected: " + e.getMessage());
            } finally {
                closeFiles();
            }
        }, "pack-source");
        serving.start();
        return name;
    }

    /** JSON 字符串字面量（相对路径：控制字符、引号、反斜杠转义）。 */
    static String quote(String s) {
        StringBuilder b = new StringBuilder("\"");
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '"' || c == '\\') b.append('\\').append(c);
            else if (c < 0x20) b.append(String.format(Locale.ROOT, "\\u%04x", (int) c));
            else b.append(c);
        }
        return b.append('"').toString();
    }

    private synchronized void closeFiles() {
        for (ParcelFileDescriptor p : open) {
            try {
                p.close();
            } catch (IOException ignored) {
                // 只读描述符，关不掉也不影响出包
            }
        }
        open.clear();
    }

    @Override public void close() {
        LocalServerSocket s = server;
        server = null;
        if (s != null && !accepted) {
            // accept() 不会因为另一个线程关 socket 而返回：guest 没连上（出包前就失败 / 取消）时自己连一下把它叫醒
            try (LocalSocket wake = new LocalSocket()) {
                wake.connect(new android.net.LocalSocketAddress(name));
            } catch (IOException ignored) {
                // 已没人在等
            }
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
                // 已关
            }
        }
        Thread t = serving;
        if (t != null) t.interrupt();
        closeFiles();
    }
}
