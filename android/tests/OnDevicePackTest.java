package org.s2arm.android;

import com.sun.net.httpserver.HttpServer;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

import org.s2arm.android.pack.PackPayload;

/**
 * 在手机上出包（OnDevicePack，宿主 JDK 真跑；guest 换成桩、下载连本机 HttpServer）。期望都在测试里手写：
 *   ② 全新出包目录：上次留下的全删（外指符号链接不跟随，外面的文件还在），建 run-&lt;时刻&gt;
 *   ③ 出包命令（fd_exec.py 收原件后 exec oneclick.sh）/ two_piece.py 的参数逐字等于约定
 *   ④ 事件流取最后一条 result；游戏名按 control.nacp 语言 0 → 14 → 13，大小不对用回退名
 *   ⑤ 整条流程（桩原件来源 + 桩 guest）：prod.keys 拷进本次 keys/、日志列出原件与峰值预估、oneclick 带 --consume 且 game.img 写进「放这里导入」里的
 *      隐藏暂存目录、two_piece 拿 --img 在同一暂存目录交付、两件套改名进「放这里导入」、暂存目录与出包目录都清掉、日志里有两件套的 sha256；
 *      峰值预估 = 原件 + 原件 × 1.1（10 GB → 21 GB）
 *   ⑥ 负对照：guest 退出码非 0（报红行进原因）/ 执行层判失败 / 没有 prod.keys / result ok=false / 两件套没报结果 —— 都不往「放这里导入」放东西
 *   ⑦ 下载：断点续传（206 接着写）、服务器不认 Range（200 从头写）、404 报错；环境包来源：本地 payload.pkg 优先，否则按常量顺序试、前一个失败换下一个
 */
public final class OnDevicePackTest {
    private static int failures, checks;

    private static void check(boolean ok, String what) {
        checks++;
        System.out.println((ok ? "✓ " : "✗ ") + what);
        if (!ok) failures++;
    }

    private static void eq(Object got, Object want, String what) {
        check(want.equals(got), what + "：" + got + (want.equals(got) ? "" : "（期望 " + want + "）"));
    }

    private interface Body { void run() throws Exception; }

    private static void throwsWith(Body b, String needle, String what) {
        try {
            b.run();
            check(false, what + "：没有报错");
        } catch (Exception e) {
            check(String.valueOf(e.getMessage()).contains(needle), what + "：" + e.getMessage());
        }
    }

    private static File write(File f, String text) throws IOException {
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8));
        return f;
    }

    private static String sha(byte[] b) throws Exception {
        StringBuilder s = new StringBuilder();
        for (byte x : MessageDigest.getInstance("SHA-256").digest(b)) s.append(String.format("%02x", x & 0xff));
        return s.toString();
    }

    private static final class Rec implements OnDevicePack.Listener {
        final List<String> lines = new ArrayList<>();
        final List<OnDevicePack.Step> steps = new ArrayList<>();
        @Override public void step(OnDevicePack.Step s, int p) { if (steps.isEmpty() || steps.get(steps.size() - 1) != s) steps.add(s); }
        @Override public void line(String t) { lines.add(t); }
    }

    private static boolean isKeys(String text) throws java.io.IOException {
        return OnDevicePack.isKeys(new java.io.ByteArrayInputStream(text.getBytes(StandardCharsets.UTF_8)));
    }

    public static void main(String[] args) throws Exception {
        File root = Files.createTempDirectory("s2a-odpack").toFile();

        // ② 全新出包目录
        File packOut = new File(root, "pack-out"), outside = write(new File(root, "outside/keep.txt"), "keep");
        write(new File(packOut, "run-1/oneclick/extract/big.bin"), "old");
        new File(packOut, "run-1/oneclick").mkdirs();
        Files.createSymbolicLink(new File(packOut, "run-1/link").toPath(), outside.getParentFile().toPath());
        File fresh = OnDevicePack.freshOut(packOut, 7);
        eq(fresh, new File(packOut, "run-7"), "新目录 run-<时刻>");
        String[] left = packOut.list();
        eq(left == null ? -1 : left.length, 1, "上次留下的全删了，只剩新目录");
        check(outside.isFile(), "外指符号链接没被跟随：外面的文件还在");

        // 选的文件是不是 prod.keys：只认内容（#3137：选成游戏原件也照记，删掉原件后再也出不了包）
        String hex = "00112233445566778899aabbccddeeff";
        check(isKeys("; 注释\r\nheader_key = " + hex + hex + "\r\n"), "带注释、CRLF 的密钥文件认得");
        check(isKeys("\ufeffmaster_key_00=" + hex + "\nMASTER_KEY_01 = " + hex.toUpperCase(java.util.Locale.ROOT)), "带 BOM、大写的密钥文件认得");
        check(!isKeys(hex + " = " + hex + "\n"), "title.keys（行名是权利号）不算");
        check(!isKeys(""), "空文件不算");
        check(!isKeys("header_key = 12\n"), "值太短的不算");
        long[] read = {0};
        check(!OnDevicePack.isKeys(new java.io.InputStream() {
            @Override public int read() { read[0]++; return 0xA5; }
        }), "没有尽头的二进制内容不算");
        check(read[0] <= (1 << 20) + 8192, "最多读 1 MB，不整份读游戏原件：读了 " + read[0]);

        // ③ 参数
        PackPayload p = new PackPayload(new File(root, "env"));
        File media = new File(root, "media"), stage = new File(root, "src");
        File keys = new File(root, "keys/prod.keys"), out = new File(root, "o"), events = new File(out, "events.jsonl");
        String env = new File(root, "env").getPath();
        eq(OnDevicePack.bash(p), env + "/rootfs/usr/bin/bash", "guest bash");
        File imgDir = new File(root, "drop/.packing-1");
        eq(OnDevicePack.oneclickArgs(p, "sock", stage, keys, out, events, imgDir), List.of(env + "/tool/tools/fd_exec.py", "--socket", "sock",
            "--stage", stage.getPath(), "--", env + "/rootfs/usr/bin/bash", env + "/tool/s2a/pack/oneclick/oneclick.sh", stage.getPath(),
            "--keys", keys.getPath(), "--fonts", env + "/s2a-fonts", "--target", "android", "--out", out.getPath(), "--events", events.getPath(),
            "--consume", "--img-dir", imgDir.getPath()),
            "出包命令参数：fd_exec.py 收原件后 exec oneclick.sh（--consume、game.img 写进暂存目录）");
        eq(OnDevicePack.twoPieceArgs(p, "/P", "/Q", "/I/game.img", imgDir, "名字"), List.of(env + "/tool/tools/two_piece.py", "--tool", env + "/tool/s2a",
            "--program", "/P", "--pack", "/Q", "--img", "/I/game.img", "--engine", env + "/tool/s2a/Binaries/Android/engine", "--out", imgDir.getPath(), "--name", "名字"),
            "two_piece.py 参数");
        eq(OnDevicePack.peakBytes(10_000_000_000L), 21_000_000_000L, "峰值预估：10 GB 原件 → 21 GB（原件 + 解开的内容 × 1.1）");

        // ④ 事件流与游戏名
        write(events, "{\"ev\":\"say\",\"t\":1,\"msg\":\"x\"}\nnot json\n{\"ev\":\"result\",\"t\":2,\"ok\":false}\n{\"ev\":\"result\",\"t\":3,\"ok\":true,\"program\":\"/a\",\"pack\":\"/b\"}\n");
        Map<String, Object> r = OnDevicePack.result(events);
        eq(r.get("program"), "/a", "取最后一条 result");
        // 事件流里混进不合规 UTF-8（截断的多字节字符 0xE7 0xAE、孤立续字节 0x80）：照样取到最后一条 result，不抛异常
        java.io.ByteArrayOutputStream bad = new java.io.ByteArrayOutputStream();
        bad.write("{\"ev\":\"say\",\"t\":1,\"msg\":\"".getBytes(StandardCharsets.UTF_8));
        bad.write(new byte[]{(byte) 0xE7, (byte) 0xAE, 'x', (byte) 0x80, 'y'});
        bad.write("\"}\n{\"ev\":\"result\",\"t\":2,\"ok\":true,\"program\":\"/p2\",\"pack\":\"/q2\"}\n".getBytes(StandardCharsets.UTF_8));
        Files.write(events.toPath(), bad.toByteArray());
        Map<String, Object> rb = null;
        try { rb = OnDevicePack.result(events); } catch (IOException e) { eq(e.toString(), "不抛", "坏 UTF-8 不得抛异常"); }
        eq(rb == null ? null : rb.get("program"), "/p2", "事件流含坏 UTF-8 → 仍取到最后一条 result");

        // ⑤ 整条流程（桩 guest：oneclick 写事件流和交付目录，two_piece 写两件套并打 result 行）
        byte[] packBytes = "S2ARM-PACK".getBytes(StandardCharsets.UTF_8), imgBytes = "S2AIMG01-IMAGE".getBytes(StandardCharsets.UTF_8);
        Rec rec = new Rec();
        FakeSource src = new FakeSource();
        File[] placed = OnDevicePack.pack(p, src, media, packOut, 9, fakeGuest(packBytes, imgBytes, 0, null, true, true), rec);
        File importDrop = TwoFileImport.dropDir(media);
        eq(placed[0], new File(importDrop, "游戏.s2arm"), ".s2arm 进了「放这里导入」");
        eq(new String(Files.readAllBytes(placed[1].toPath()), StandardCharsets.UTF_8), "S2AIMG01-IMAGE", ".img 内容原样");
        String[] names = importDrop.list();
        java.util.Arrays.sort(names);
        eq(String.join(",", names), "游戏.img,游戏.s2arm", "导入文件夹里只有两件套，暂存目录已删");
        check(!new File(packOut, "run-9").exists(), "交付后出包目录清掉");
        check(rec.lines.contains("[原件] 游戏.nsp（5 字节）"), "日志列出原件");
        check(rec.lines.stream().anyMatch(l -> l.startsWith("[空间] 原件 0.0 GB，预计峰值 0.0 GB")), "日志写了峰值预估");
        check(src.served == 1 && new File(packOut, "run-9").exists() == false, "原件交出一次");
        check(rec.lines.contains("两件套 sha256：游戏.s2arm " + sha(packBytes) + "，游戏.img " + sha(imgBytes)), "日志里有两件套的 sha256");
        eq(rec.steps, List.of(OnDevicePack.Step.PACK, OnDevicePack.Step.ASSEMBLE, OnDevicePack.Step.DELIVER), "步骤顺序");
        for (File f : placed) f.delete();

        // ⑥ 负对照
        throwsWith(() -> OnDevicePack.pack(p, src, media, packOut, 10, fakeGuest(packBytes, imgBytes, 1, null, true, true), new Rec()),
            "🔴 解包失败：钥匙不对", "oneclick 退出码 1：原因带报红行");
        throwsWith(() -> OnDevicePack.pack(p, src, media, packOut, 11, fakeGuest(packBytes, imgBytes, 0, "出包进程组同时存活 30 个进程", true, true), new Rec()),
            "出包进程组同时存活 30 个进程", "执行层判失败：原因照传");
        throwsWith(() -> OnDevicePack.pack(p, src, media, packOut, 12, fakeGuest(packBytes, imgBytes, 0, null, false, true), new Rec()),
            "出包没有报告交付物", "result ok=false");
        throwsWith(() -> OnDevicePack.pack(p, src, media, packOut, 13, fakeGuest(packBytes, imgBytes, 0, null, true, false), new Rec()),
            "打两件套没有报告结果", "two_piece 没打 result 行");
        src.noKeys = true;
        throwsWith(() -> OnDevicePack.pack(p, src, media, packOut, 14, fakeGuest(packBytes, imgBytes, 0, null, true, true), new Rec()),
            "没有 prod.keys", "没有 prod.keys");
        String[] after = importDrop.list();
        eq(after == null ? 0 : after.length, 0, "失败的单都没往「放这里导入」放东西");

        // ⑦ 下载
        byte[] body = new byte[300_000];
        for (int i = 0; i < body.length; i++) body[i] = (byte) (i * 31);
        boolean[] honourRange = {true};
        HttpServer server = HttpServer.create(new InetSocketAddress("127.0.0.1", 0), 0);
        server.createContext("/pkg", ex -> {
            String range = ex.getRequestHeaders().getFirst("Range");
            int from = range != null && honourRange[0] ? Integer.parseInt(range.replaceAll("bytes=(\\d+)-", "$1")) : 0;
            ex.sendResponseHeaders(from > 0 ? 206 : 200, body.length - from);
            try (OutputStream o = ex.getResponseBody()) { o.write(body, from, body.length - from); }
        });
        server.start();
        String url = "http://127.0.0.1:" + server.getAddress().getPort() + "/pkg";
        File part = new File(root, "payload.pkg.part");
        Files.write(part.toPath(), java.util.Arrays.copyOf(body, 100_000));
        OnDevicePack.download(url, part, new Rec());
        check(java.util.Arrays.equals(Files.readAllBytes(part.toPath()), body), "断点续传：206 接着写，结果等于整份");
        honourRange[0] = false;
        Files.write(part.toPath(), "garbage".getBytes(StandardCharsets.UTF_8));
        OnDevicePack.download(url, part, new Rec());
        check(java.util.Arrays.equals(Files.readAllBytes(part.toPath()), body), "服务器不认 Range（200）：从头写");
        throwsWith(() -> OnDevicePack.download(url.replace("/pkg", "/none"), part, new Rec()), "HTTP 404", "404 报错");
        server.stop(0);

        File files = new File(root, "files");
        files.mkdirs();
        List<String> tried = new ArrayList<>();
        File[] got = OnDevicePack.obtainPayload(media, files, "0.7.1", (u, f, l) -> {
            tried.add(u);
            if (tried.size() == 1) throw new IOException("连不上");
            Files.write(f.toPath(), body);
        }, new Rec());
        eq(tried, List.of("https://dl.s2arm.com/v0.7.1/payload.pkg",
            "https://github.com/jhaizhou-ops/S2Arm/releases/download/v0.7.1/payload.pkg"), "按版本钉死：先 R2、不通再 GitHub");
        eq(got[0], new File(files, "payload.pkg.part"), "下载的环境包落 files/payload.pkg.part，用完要删");
        throwsWith(() -> OnDevicePack.obtainPayload(media, files, "0.7.1", (u, f, l) -> { throw new IOException("断网"); }, new Rec()),
            "下载出包环境失败", "两个地址都不通：报真原因");
        write(new File(media, "payload.pkg"), "local");
        tried.clear();
        got = OnDevicePack.obtainPayload(media, files, "0.7.1", (u, f, l) -> tried.add(u), new Rec());
        check(got[0].equals(new File(media, "payload.pkg")) && got[1] == null && tried.isEmpty(), "本地 payload.pkg 优先，不下载、不删");

        GameInstall.deleteTree(root);
        System.out.println((failures == 0 ? "PASS" : "FAIL") + " OnDevicePackTest: " + checks + " checks, " + failures + " failed");
        if (failures > 0) System.exit(1);
    }

    /** 桩 guest：第一次调用当 oneclick（写事件流与交付目录），第二次当 two_piece（写两件套，按需打 result 行）。 */
    /** 桩原件来源：一份 5 字节的原件；keys 写一份假 prod.keys，noKeys 时照生产报「没有 prod.keys」。 */
    private static final class FakeSource implements OnDevicePack.Source {
        boolean noKeys;
        int served;
        @Override public List<String> games() { return List.of("游戏.nsp（5 字节）"); }
        @Override public long gameBytes() { return 5; }
        @Override public File keys(File dir) throws IOException {
            if (noKeys) throw new OnDevicePack.Failure("游戏目录里没有 prod.keys，也没有单独选过");
            return write(new File(dir, "prod.keys"), "k");
        }
        @Override public void stageNup(File srcDir, OnDevicePack.Listener listener) { }
        @Override public String serve() { served++; return "sock"; }
    }

    private static OnDevicePack.Guest fakeGuest(byte[] packBytes, byte[] imgBytes, int rc, String failure, boolean ok, boolean report) {
        int[] n = {0};
        return (program, args, lines) -> {
            if (n[0]++ == 0) {
                check(args.get(0).endsWith("/tool/tools/fd_exec.py") && args.get(args.indexOf("--socket") + 1).equals("sock"), "出包命令先经 fd_exec.py 收原件");
                File keysArg = new File(args.get(args.indexOf("--keys") + 1));
                check(keysArg.isFile() && keysArg.getParentFile().getName().equals("keys"), "prod.keys 拷进了本次出包目录 keys/");
                File out = new File(args.get(args.indexOf("--out") + 1)), ev = new File(args.get(args.indexOf("--events") + 1));
                check(args.contains("--consume"), "出包带 --consume（中间产物用完即删）");
                File imgDir = new File(args.get(args.indexOf("--img-dir") + 1));
                check(imgDir.isDirectory() && imgDir.getName().startsWith(".packing-") && imgDir.getParentFile().getName().equals(TwoFileImport.DROP),
                    "game.img 的落点是「放这里导入」里的隐藏暂存目录（已建好）");
                File gameImg = new File(imgDir, "game.img");
                Files.write(gameImg.toPath(), imgBytes);
                File prog = new File(out, "android-delivery/program"), pk = new File(out, "android-delivery/pack");
                prog.mkdirs(); pk.mkdirs();
                lines.line("[12:00:00] ▶ 解包开始");
                if (rc != 0) lines.line("[12:00:01] 🔴 解包失败：钥匙不对");
                Files.write(ev.toPath(), ("{\"ev\":\"result\",\"t\":1,\"ok\":" + ok + ",\"program\":\"" + prog + "\",\"pack\":\"" + pk + "\",\"img\":\"" + gameImg + "\",\"name\":\"游戏\"}\n")
                    .getBytes(StandardCharsets.UTF_8));
                return new OnDevicePack.Run(rc, failure, failure != null);
            }
            File out = new File(args.get(args.indexOf("--out") + 1)), gameImg = new File(args.get(args.indexOf("--img") + 1));
            check(gameImg.isFile() && gameImg.getParentFile().equals(out), "two_piece 拿到 oneclick 写的 game.img，与两件套落点同一目录");
            String name = args.get(args.indexOf("--name") + 1);
            File s2arm = new File(out, name + ".s2arm"), img = new File(out, name + ".img");
            Files.write(s2arm.toPath(), packBytes);
            Files.move(gameImg.toPath(), img.toPath());   // 同 adapter.deliver：game.img 同目录改名
            if (report) lines.line("{\"ev\":\"result\",\"ok\":true,\"s2arm\":\"" + s2arm + "\",\"img\":\"" + img + "\"}");
            return new OnDevicePack.Run(0, null, false);
        };
    }
}
