// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * 游戏库「社区补丁…」数据层（CommunityPatches，#528 第 13 项）的宿主回归。期望按 iOS runtime/tests/t_cpatch_settings.m 的同一组夹具
 * （runtime/tests/cpatch/{xc3,mk8d,acnh}.cpatch.tsv，pack/cpatch.py plan 真实跑出、数据写入列是合成字节）手读手写，
 * 安卓与 iOS 不同的几处按维护方在 #528 定的改写：
 * - 画面类 gfx: 全列（iOS 只列降负载的）：xc3 的 7 份 gfx: 安卓列出，iOS 不列；
 * - fps:（跟帧率开关）、wsauto:（跟满屏开关）不列；acnh 只有 fps: → 没有可开关的补丁（入口不显示）；
 * - 没选过时：other: 不开、降负载 gfx: 不开、其余开（安卓运行时；iOS 上 cp_ios_blocked 另挡）；
 * - 写列表时带上表里的 wsauto: 族编号（不然动了别的开关会把自适应满屏一起关掉）。
 * 运行时口径：runtimeOn 照 runtime/src/cpatch.c cpatch_load_stream 里定 en / fen / x-&gt;en 的那几行手抄（不用被测代码），
 * 每一步核「页面上开着的」与「运行时按写出的 S2A_CPATCH_ON 会开的」逐行一致。
 * 文案：CommunityPatchStrings 的键 → 资源逐条对、CommunityPatches 用到的键都在里面、中英逐字等于 iOS（%@ 写成 %1$s …）。
 * 参数：res 目录、ios/l10n 目录、runtime/tests/cpatch 目录、安卓 Java 源目录。
 */
public final class CommunityPatchesTest {
    private static int checks;
    private static void eq(Object got, Object want, String what) { checks++; if (!java.util.Objects.equals(want, got)) throw new AssertionError(what + ": got " + got + " want " + want); }
    private static void demand(boolean ok, String what) { checks++; if (!ok) throw new AssertionError(what); }

    private static final String HEAD = "编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\t目标帧率\t画幅\t模式\t组\t方向\n";

    private static String read(Path p) throws Exception { return new String(Files.readAllBytes(p), StandardCharsets.UTF_8); }

    private static String groups(CommunityPatches.Table t, CommunityPatches.Strings s) {
        List<String> out = new ArrayList<>();
        for (CommunityPatches.Group g : t.groups) out.add(CommunityPatches.resolve(g.title(), s) + "×" + g.items.size());
        return String.join(" ", out);
    }
    private static List<String> idents(CommunityPatches.Table t) {
        List<String> out = new ArrayList<>();
        for (CommunityPatches.Item it : t.items()) out.add(it.ident);
        return out;
    }

    // ---- 运行时口径（runtime/src/cpatch.c，安卓：cp_ios_blocked 恒 0）手抄 ----
    private static boolean inList(String list, String id) {   // in_list：逗号分隔、逐项全等
        for (String x : list.split(",", -1)) if (x.equals(id)) return true;
        return false;
    }
    private static double atof(String s) {
        Matcher m = Pattern.compile("^\\s*[+-]?(\\d+\\.?\\d*|\\.\\d+)").matcher(s);
        return m.find() ? Double.parseDouble(m.group().trim()) : 0;
    }
    /** 这一行运行时开不开；fps: / cheat: / mod: 不归开关列表管，回 null。 */
    static Boolean runtimeOn(String on, String[] c) {
        String id = c[0];
        if (id.startsWith("fps:") || id.startsWith("cheat:") || id.startsWith("mod:")) return null;
        if (id.startsWith("wsauto:")) {   // fen = on ? (strcmp(on,"none") && (in_list(on,fam) || in_list(on,c[0]))) : 1
            String fam = id.substring(0, id.lastIndexOf(':'));
            return on == null || !on.equals("none") && (inList(on, fam) || inList(on, id));
        }
        double fa = id.startsWith("widescreen:") && c.length > 10 ? atof(c[10]) : 0;
        if (fa > 0.2 && fa < 8)   // x->en = on ? (strcmp(on,"none") && (in_list(on,c[0]) || in_list(on,"widescreen:auto"))) : 1
            return on == null || !on.equals("none") && (inList(on, id) || inList(on, "widescreen:auto"));
        // en = on ? (strcmp(on,"none") && in_list(on,c[0])) : strncmp(c[0],"other:",6) != 0 && !(gfx: && c[13] && !strcmp(c[13],"load"))
        return on != null ? !on.equals("none") && inList(on, id)
            : !id.startsWith("other:") && !(id.startsWith("gfx:") && c.length > 13 && c[13].equals("load"));
    }
    /** 页面显示开着的项 ⇔ 运行时按存值会开这一项的每一行；不列的 wsauto: 行保持没选过时的样子（开）。 */
    private static void agrees(String tsv, String saved, String what) {
        CommunityPatches.Table t = CommunityPatches.parse(tsv);
        Set<String> page = CommunityPatches.enabled(t, saved);
        String[] lines = tsv.split("\n");
        for (int i = 1; i < lines.length; i++) {
            String[] c = lines[i].split("\t", -1);
            Boolean rt = runtimeOn(saved, c);
            if (rt == null) continue;
            if (c[0].startsWith("wsauto:")) { eq(rt, true, what + "：" + c[0] + " 照旧开（自适应满屏族随列表带上）"); continue; }
            double fa = c[0].startsWith("widescreen:") && c.length > 10 ? atof(c[10]) : 0;
            String ident = fa > 0.2 && fa < 8 ? CommunityPatches.AUTO_RATIO : c[0];
            eq(rt, page.contains(ident), what + "：" + c[0] + " 页面与运行时一致（存值 " + saved + "）");
        }
    }

    // ---- 文案 ----
    private static String xml(Path res, String dir, String name) throws Exception {
        Matcher m = Pattern.compile("<string name=\"" + name + "\">([^<]*)</string>").matcher(read(res.resolve(dir).resolve("strings.xml")));
        if (!m.find()) throw new AssertionError(dir + " has no " + name);
        return m.group(1).replace("\\u0020", " ").replace("\\'", "'").replace("&amp;", "&").replace("&lt;", "<");
    }
    private static String ios(Path l10n, String lproj, String key) throws Exception {
        Matcher m = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*=\\s*\"((?:[^\"\\\\]|\\\\.)*)\";").matcher(read(l10n.resolve(lproj).resolve("S2ArmHost.strings")));
        if (!m.find()) throw new AssertionError(lproj + " has no " + key);
        return m.group(1).replace("\\\"", "\"");
    }
    private static String numbered(String ios) {   // %@ → %1$s、%2$s …
        StringBuilder out = new StringBuilder(); int n = 0, from = 0;
        for (int at; (at = ios.indexOf("%@", from)) >= 0; from = at + 2) out.append(ios, from, at).append('%').append(++n).append("$s");
        return out.append(ios.substring(from)).toString();
    }
    private static String resName(String key) {   // cpatch.title.splitScreen → cpatch_title_split_screen
        return key.replace('.', '_').replaceAll("([A-Z])", "_$1").toLowerCase(java.util.Locale.ROOT);
    }
    /** 从 res 里按 iOS 键取格式串，Android 资源转义还原成 String.format 用的样子。 */
    private static CommunityPatches.Strings strings(Path res, String dir) {
        return key -> { try { return xml(res, dir, resName(key)).replace("\\n", "\n"); } catch (Exception e) { throw new AssertionError(e); } };
    }

    public static void main(String[] args) throws Exception {
        Path res = Path.of(args[0]), l10n = Path.of(args[1]), fixtures = Path.of(args[2]), java = Path.of(args[3]);
        CommunityPatches.Strings zh = strings(res, "values-zh"), en = strings(res, "values");
        String xc3 = read(fixtures.resolve("xc3.cpatch.tsv")), mk8d = read(fixtures.resolve("mk8d.cpatch.tsv")), acnh = read(fixtures.resolve("acnh.cpatch.tsv"));

        // ① xc3：fps 1 份（不列）+ gfx 7 份（安卓全列）→ 画面×7；名字都落在画面（graphic / resolution / shadow / depth of field / effect / blur / outline）
        CommunityPatches.Table t = CommunityPatches.parse(xc3);
        eq(groups(t, zh), "画面×7", "① xc3 分组（fps: 不列，gfx: 全列）");
        eq(idents(t), List.of("gfx:2650ee6bf8178da9", "gfx:62a23f9c4a54cce2", "gfx:d83915246a3c3bcd", "gfx:b37a633f3efd001e",
            "gfx:d8924cd2d83361d7", "gfx:311904557b081df7", "gfx:ae54675e6f5fe2f1"), "① xc3 七项按表序");
        eq(CommunityPatches.enabled(t, null).size(), 7, "① xc3 没选过：7 项全开（没写方向的 gfx: 安卓缺省开）");
        List<String> verified = new ArrayList<>();
        for (CommunityPatches.Item it : t.items()) if (it.verified) verified.add(it.ident);
        eq(verified, List.of("gfx:311904557b081df7"), "① xc3「缺省开」列只有去动态模糊为 1（我方已验标签）");
        eq(t.families, List.of(), "① xc3 没有自适应满屏族");
        agrees(xc3, null, "① xc3 没选过");

        // ② mk8d：5 份都在 ultrawide 目录、编号都是 widescreen:，按名字分 → 满屏 1、帧率 1、画面 3（同 iOS ⑤）
        t = CommunityPatches.parse(mk8d);
        eq(groups(t, zh), "满屏×1 帧率×1 画面×3", "② mk8d 分组");
        List<String> page = List.of("widescreen:e712a07043861394", "widescreen:596d8b8800ab84e6", "widescreen:7851c65e30e67e48",
            "widescreen:c55265572777508a", "widescreen:b26418e7dac5640e");
        eq(idents(t), page, "② mk8d 页面顺序（组序 满屏 → 帧率 → 画面）");
        eq(new ArrayList<>(CommunityPatches.enabled(t, null)), page, "② mk8d 没选过：5 项全开");
        String one = CommunityPatches.set(t, null, "widescreen:c55265572777508a", false);
        eq(one, "widescreen:e712a07043861394,widescreen:596d8b8800ab84e6,widescreen:7851c65e30e67e48,widescreen:b26418e7dac5640e",
            "② 关一项：写回其余 4 项（页面顺序）");
        agrees(mk8d, one, "② 关一项");
        String all = one;
        for (String id : page) all = CommunityPatches.set(t, all, id, false);
        eq(all, "none", "② 全关 → none");
        eq(CommunityPatches.enabled(t, "none").size(), 0, "② none：开着 0 项");
        agrees(mk8d, "none", "② 全关");
        eq(new ArrayList<>(CommunityPatches.enabled(t, "widescreen:e712a07043861394,widescreen:b26418e7dac5640e")),
            List.of("widescreen:e712a07043861394", "widescreen:b26418e7dac5640e"), "② 逗号串：只开串里两项");
        eq(t.items().get(0).license, "none(未声明)", "② 许可列原样读出（页面显示「未声明」）");
        eq(CommunityPatches.set(t, "widescreen:e712a07043861394", "fps:not-here", true), "widescreen:e712a07043861394", "② 不是这一页的编号：存值不动");
        eq(String.valueOf(CommunityPatches.set(t, null, "fps:not-here", true)), "null", "② 没选过时拨了不是这一页的编号：仍是没选过（不写成显式列表）");

        // ③ acnh：只有 2 份 fps: → 没有可开关的补丁（游戏库不显示入口）
        demand(CommunityPatches.parse(acnh).isEmpty(), "③ acnh 只有帧率补丁：表为空");

        // ④ 两表合并：mk8d + xc3 去表头 → 满屏×1 帧率×1 画面×10；同编号跨模块多一行仍并成一项
        eq(groups(CommunityPatches.parse(mk8d + xc3.substring(xc3.indexOf('\n') + 1)), zh), "满屏×1 帧率×1 画面×10", "④ 两表合并组序");
        eq(groups(CommunityPatches.parse(mk8d + "widescreen:c55265572777508a\tsdk\t0\tultrawide\tDisabled dynamic resolution\t\t-\t\t0\n"), zh),
            "满屏×1 帧率×1 画面×3", "④ 同编号两模块：仍 5 项");

        // ⑤ 中文名：两张表能开关的 12 项（逐条手对表里段名，同 iOS ⑩）；fps: 三份不在页面上，直接核对照表那几支
        String[][] names = {
            {"2208x1204 Docked", "分辨率 2208×1204（主机模式）"}, {"Force the game run at 60FPS in all split screen modes", "强制 60 帧（分屏）"},
            {"Removed depth of field", "去景深"}, {"Disabled dynamic resolution", "关动态分辨率"}, {"Improved lodbias", "改进 LOD 偏移"},
            {"Xenoblade Chronicles 3 - Graphics", "画面增强"},
            {"Disables resolution scaling, Game will display 1080p, and 720p respectively. All cutscenes are 720p", "关分辨率缩放（固定分辨率）"},
            {"Increases the shadow resolution", "提高阴影分辨率"}, {"Improves Depth of Field for resolution mods (2K+)", "改进景深"},
            {"Removes effect from cutscenes", "去过场特效"}, {"Removes all motion blur", "去动态模糊"}, {"Remove outlines around characters", "去角色描边"}};
        int named = 0;
        for (String table : new String[]{mk8d, xc3})
            for (CommunityPatches.Item it : CommunityPatches.parse(table).items()) {
                String want = null;
                for (String[] n : names) if (n[0].equals(it.name)) want = n[1];
                eq(CommunityPatches.resolve(it.title, zh), want, "⑤ 中文名「" + it.name + "」");
                named++;
            }
        eq(named, 12, "⑤ 两表共 12 项都核了中文名");
        eq(CommunityPatches.resolve(CommunityPatches.title("2208x1204 Docked", "widescreen"), en), "Resolution 2208×1204 (Docked mode)", "⑤ 英文分辨率名（后缀前的空格保留）");
        eq(CommunityPatches.resolve(CommunityPatches.title("60fps in game (dynamic), 30fps Cutscenes WIP10", "fps"), zh), "游戏中 60 帧（过场 30 帧）", "⑤ 游戏中 / 过场");
        eq(CommunityPatches.resolve(CommunityPatches.title("Present interval: swap interval of each queued frame 2 -> 1 (surface setting ignored), 30 -> 60 FPS", "fps"), zh),
            "60 帧（交换间隔 2→1）", "⑤ 交换间隔");
        eq(CommunityPatches.resolve(CommunityPatches.title("120 FPS enabler hook: both copies of the present method call the enabler routine just before the frame is queued", "fps"), zh),
            "120 帧（启用钩子）", "⑤ 启用钩子");

        // ⑥ 名字里没有关键词：看「类别」列，再没有看编号前缀；对照表对不上的用「<组名>补丁」（同 iOS ⑪）
        eq(CommunityPatches.classify("Some patch", "60fps", "widescreen:x"), "fps", "⑥ 类别 60fps → 帧率");
        eq(CommunityPatches.classify("Some patch", "", "widescreen:x"), "widescreen", "⑥ 类别空 → 按编号前缀满屏");
        eq(CommunityPatches.classify("Some patch", "other-gfx", "fps:x"), "gfx", "⑥ other-gfx → 画面");
        eq(CommunityPatches.resolve(CommunityPatches.title("Some patch", "gfx"), zh), "画面补丁", "⑥ 兜底名「画面补丁」");

        // ⑦ 金手指 / mod 自带的 / 帧率的不进页面；gfx: 安卓照列：widescreen:a「LOD」+ gfx:z「LOD2」→ 画面×2（iOS 这里只有 1 项）
        t = CommunityPatches.parse(HEAD + "widescreen:a\tmain\t0\tother-gfx\tLOD\t\ta.pchtxt\t\t0\ngfx:z\tmain\t3\tother-gfx\tLOD2\t\tz.pchtxt\t\t0\n"
            + "cheat:ab:1\tmain\t1\tcheat\tInfinite Health\t\td.txt\t\t0\nmod:m1\tmain\t2\tmod\tMod code\t\tm.txt\t\t0\nfps:f\tmain\t4\t60fps\t60 FPS\t\tf.pchtxt\t\t1\n");
        eq(groups(t, zh), "画面×2", "⑦ 只列 widescreen:a 和 gfx:z");
        eq(idents(t), List.of("widescreen:a", "gfx:z"), "⑦ 金手指 / mod / 帧率行不列");

        // ⑧ 定画幅宽屏变体：画幅在运行时范围（0.2–8）里的三份并成 widescreen:auto，名字列画幅；没写画幅的单列；画幅 9（运行时当普通行）也单列
        String variants = HEAD + "widescreen:v1\tmain\t0\tultrawide\tHUD 16:10\t\ta\t\t0\t\t1.6000\nwidescreen:v2\tmain\t1\tultrawide\tHUD 21:9\t\tb\t\t0\t\t2.3333\n"
            + "widescreen:v3\tmain\t2\tultrawide\tWIP\t\tc\t\t0\t\t1.5000\nwidescreen:x\tmain\t3\tultrawide\tUltrawide\t\td\t\t0\t\t\n"
            + "widescreen:far\tmain\t4\tultrawide\tFar\t\te\t\t0\t\t9.0\n";
        t = CommunityPatches.parse(variants);
        eq(idents(t), List.of("widescreen:auto", "widescreen:x", "widescreen:far"), "⑧ 变体并成 widescreen:auto，没画幅 / 画幅出范围的单列");
        eq(t.items().get(0).name, "16:10 / 21:9 / 3:2", "⑧ 名字列画幅");
        eq(CommunityPatches.resolve(t.items().get(0).title, zh), "满屏补丁（按屏幕比例自动选）", "⑧ 变体项中文名");
        agrees(variants, null, "⑧ 没选过");
        String noAuto = CommunityPatches.set(t, null, "widescreen:auto", false);
        eq(noAuto, "widescreen:x,widescreen:far", "⑧ 关变体：写回另两项");
        agrees(variants, noAuto, "⑧ 关变体");
        agrees(variants, CommunityPatches.set(t, noAuto, "widescreen:auto", true), "⑧ 再开变体");

        // ⑨ 画面类全列、没选过时降负载的不开（gfx:L 方向 load；gfx:Q quality、gfx:U 空、gfx:O 旧表没有第 14 列 → 开）；other: 列出、没选过不开
        String dirs = HEAD + "gfx:L\tmain\t0\tgfx\tDisable DOF\t\tl.pchtxt\t\t0\t\t\t\t\tload\ngfx:Q\tmain\t1\tgfx\t4K\t\tq.pchtxt\t\t0\t\t\t\t\tquality\n"
            + "gfx:U\tmain\t2\tgfx\tLOD\t\tu.pchtxt\t\t0\t\t\t\t\t\ngfx:O\tmain\t3\tgfx\tNo Bloom\t\to.pchtxt\t\t0\nother:g\tmain\t4\tother\tSound fix\t\tg.pchtxt\t\t0\n";
        t = CommunityPatches.parse(dirs);
        eq(idents(t), List.of("gfx:L", "gfx:Q", "gfx:U", "gfx:O", "other:g"), "⑨ gfx: 四个方向全列，other: 也列");
        eq(new ArrayList<>(CommunityPatches.enabled(t, null)), List.of("gfx:Q", "gfx:U", "gfx:O"), "⑨ 没选过：降负载的和 other: 不开");
        agrees(dirs, null, "⑨ 没选过");
        String withL = CommunityPatches.set(t, null, "gfx:L", true);
        eq(withL, "gfx:L,gfx:Q,gfx:U,gfx:O", "⑨ 开降负载的：写回四项（other: 仍不开）");
        agrees(dirs, withL, "⑨ 开降负载的");
        String withOther = CommunityPatches.set(t, withL, "other:g", true);
        eq(withOther, "gfx:L,gfx:Q,gfx:U,gfx:O,other:g", "⑨ 开 other:");
        agrees(dirs, withOther, "⑨ 开 other:");

        // ⑩ 自适应满屏族（wsauto:）不列；写列表时带上族编号，动了别的开关不把它关掉；全关时只剩族编号（不写 none）
        String ws = HEAD + "wsauto:fam1:w\tmain\t0\tultrawide\tAdaptive\t\tw.pchtxt\t\t1\nwsauto:fam1:n\tmain\t1\tultrawide\tAdaptive\t\tn.pchtxt\t\t1\n"
            + "widescreen:a\tmain\t2\tultrawide\tUltrawide\t\ta.pchtxt\t\t0\n";
        t = CommunityPatches.parse(ws);
        eq(idents(t), List.of("widescreen:a"), "⑩ wsauto: 不列");
        eq(t.families, List.of("wsauto:fam1"), "⑩ 记下族编号（去掉 :w / :n）");
        String off = CommunityPatches.set(t, null, "widescreen:a", false);
        eq(off, "wsauto:fam1", "⑩ 关掉唯一一项：只剩族编号");
        agrees(ws, off, "⑩ 关掉唯一一项");
        String on = CommunityPatches.set(t, off, "widescreen:a", true);
        eq(on, "widescreen:a,wsauto:fam1", "⑩ 再开：项 + 族编号");
        agrees(ws, on, "⑩ 再开");
        demand(!runtimeOn("widescreen:a", "wsauto:fam1:w\tmain\t0\tultrawide\tAdaptive\t\tw.pchtxt\t\t1".split("\t", -1)),
            "⑩ 负对照：列表里不带族编号，运行时就把自适应满屏关了（所以要带）");

        // ⑩d 游戏库「帧率」开关（#3176）。手算：有 fps: 行才出；目标取最高；没选过照清单，清单口径同 caps.c s2a_caps_fps60_verified
        String fh = "id\tmodule\tbit\tcat\tname\tlicense\tsrc\twrites\ton\tfps\n", f60 = "fps:a\tmain\t0\tf\tA\t\ta\t\t1\t60\n";
        CommunityPatches.Table ft = CommunityPatches.parse(fh + f60 + "fps:b\tmain\t1\tf\tB\t\tb\t\t1\t120\n");
        demand(CommunityPatches.hasFps(ft) && ft.fpsTarget == 120 && ft.isEmpty(), "⑩d 两档取最高 120，补丁页不列");
        CommunityPatches.Table fn = CommunityPatches.parse(fh + "fps:a\tmain\t0\tf\tA\t\ta\t\t1\n");
        demand(CommunityPatches.hasFps(fn) && fn.fpsTarget == 0, "⑩d 没写目标：照样出，目标 0");
        demand(!CommunityPatches.hasFps(CommunityPatches.parse(fh + "gfx:a\tmain\t0\tg\tA\t\ta\t\t1\t60\n")) && !CommunityPatches.hasFps(null), "⑩d 没有帧率补丁：不出");
        String ok = "fps60\t1\t# 社区帧率补丁；逻辑速度同局 A/B 绿\n", only = "fps60\t1\t# 社区帧率补丁\n", nat = "plat\tandroid\nfps60\t1\t# 游戏原生 60 帧\n", zero = "fps60\t0\t# 社区帧率补丁；逻辑速度同局 A/B 绿\n";
        demand(CommunityPatches.fpsVerified(ok) && CommunityPatches.fpsVerified(nat), "⑩d 速度已验证 / 原生 60 = 已验证");
        demand(!CommunityPatches.fpsVerified(only) && !CommunityPatches.fpsVerified(zero) && !CommunityPatches.fpsVerified("fps60_display\t1\t# 游戏原生 60 帧\n") && !CommunityPatches.fpsVerified(null), "⑩d 只写补丁 / 写 0 / 别的键 / 没清单 = 没验证");
        demand(CommunityPatches.fpsOn(null, false, ok) && !CommunityPatches.fpsOn(null, false, only), "⑩d 没选过照清单");
        demand(CommunityPatches.fpsOn(true, false, null) && !CommunityPatches.fpsOn(false, false, ok), "⑩d 明确选过照选的");
        demand(!CommunityPatches.fpsOn(true, true, ok) && !CommunityPatches.fpsOn(null, true, ok), "⑩d 被停帧救场关着 = 关");
        // ⑩b 游戏库「满屏」开关（#2921，同 iOS settings.m s2a_ios_fullscreen_state / s2a_ios_set_fullscreen）。手算：
        //   缺省开：带自适应满屏补丁的款没选过 = 开、运行时两档都加载；没补丁的款没选过 = 关（我方通用满屏缺省不开），起局都不设 S2A_WIDESCREEN；
        //   关：族编号拿掉 → 运行时这族不加载，起局 S2A_WIDESCREEN=0（原比例加黑边）；别的补丁项不动；满屏关着时拨别的项不把族带回来；
        //   没补丁的款明确开 → 起局 "1"（我方通用满屏）；能力清单强信号判坏 → 显示关、起局不设
        String[] wsW = "wsauto:fam1:w\tmain\t0\tultrawide\tAdaptive\t\tw.pchtxt\t\t1".split("\t", -1), wsN = "wsauto:fam1:n\tmain\t1\tultrawide\tAdaptive\t\tn.pchtxt\t\t1".split("\t", -1);
        CommunityPatches.Table plain = CommunityPatches.parse(HEAD + "gfx:a\tmain\t2\tgraphics\tBloom off\t\ta.pchtxt\t\t0\n");
        demand(CommunityPatches.fullscreenOn(null, false, t, null), "⑩b 缺省开：带补丁的款没选过 = 开");
        demand(CommunityPatches.familiesOn(t, null) && runtimeOn(null, wsW) && runtimeOn(null, wsN), "⑩b 缺省开：没选过运行时两档都加载");
        eq(CommunityPatches.fullscreenLaunch(null, false, t), null, "⑩b 没选过：起局不设 S2A_WIDESCREEN");
        demand(!CommunityPatches.fullscreenOn(null, false, plain, null) && !CommunityPatches.fullscreenOn(null, false, null, null), "⑩b 没补丁的款没选过 = 关（同 iOS）");
        String fsOff = CommunityPatches.setFullscreen(t, null, false);
        eq(fsOff, "none", "⑩b 关满屏：族编号和宽屏补丁一起拿掉");
        demand(!CommunityPatches.familiesOn(t, fsOff) && !CommunityPatches.fullscreenOn(false, false, t, fsOff), "⑩b 关了读回关");
        demand(!runtimeOn(fsOff, wsW) && !runtimeOn(fsOff, wsN), "⑩b 关满屏：运行时这族补丁不加载");
        eq(CommunityPatches.fullscreenLaunch(false, false, t), "0", "⑩b 关满屏：起局 S2A_WIDESCREEN=0");
        eq(CommunityPatches.fullscreenLaunch(false, false, plain), "0", "⑩b 没补丁的款关：起局 S2A_WIDESCREEN=0");
        eq(CommunityPatches.setFullscreen(t, "none", false), "none", "⑩b 全关时关满屏：仍是 none");
        String fsOffOther = CommunityPatches.set(t, fsOff, "widescreen:a", false);
        eq(fsOffOther, "none", "⑩b 满屏关着再关别的：不把族编号带回来");
        demand(!runtimeOn(fsOffOther, wsW), "⑩b 满屏关着再关别的：运行时仍不加载");
        String fsOn = CommunityPatches.setFullscreen(t, fsOffOther, true);
        eq(fsOn, "wsauto:fam1", "⑩b 再开满屏：带回族编号");
        demand(CommunityPatches.familiesOn(t, fsOn) && runtimeOn(fsOn, wsW), "⑩b 再开满屏：运行时加载");
        eq(CommunityPatches.fullscreenLaunch(true, false, t), null, "⑩b 带补丁的款明确开：补丁铺满，不设");
        eq(CommunityPatches.fullscreenLaunch(true, false, plain), "1", "⑩b 没补丁的款明确开：走我方通用满屏");
        eq(CommunityPatches.fullscreenLaunch(true, false, null), "1", "⑩b 没有补丁表的款明确开：走我方通用满屏");
        String strong = "plat\tandroid\nwiden\t0\t# 强信号：宽屏画面坏\n", weak = "plat\tandroid\nwiden\t0\t# 发布缺省关\n";
        demand(CommunityPatches.fullscreenBlocked(strong) && !CommunityPatches.fullscreenBlocked(weak) && !CommunityPatches.fullscreenBlocked(null), "⑩b 改不动只认强信号");
        demand(!CommunityPatches.fullscreenOn(true, true, plain, null), "⑩b 改不动：明确开也显示关");
        eq(CommunityPatches.fullscreenLaunch(true, true, plain), null, "⑩b 改不动：明确开也不设（不拿 S2A_WIDEN_VERIFIED 盖过清单）");

        // ⑩c 只有普通宽屏补丁、没有自适应族的款（#3151：旧包没选过时补丁缺省开、画面铺满，开关却显示关，拨关也关不掉）。手算：
        //   没选过 = 开关显示开；关 → 宽屏补丁不加载、画面补丁照旧，读回关；再开 → 宽屏补丁带回、起局不叠我方满屏；
        //   旧版留下的「关过、补丁没选过」→ 起局按关算；关了满屏又在补丁页单独打开宽屏补丁 → 开关如实显示开
        CommunityPatches.Table w = CommunityPatches.parse(HEAD + "widescreen:a\tmain\t2\tultrawide\tUltrawide\t\ta.pchtxt\t\t0\ngfx:b\tmain\t3\tgraphics\tBloom off\t\tb.pchtxt\t\t0\n");
        String[] wA = "widescreen:a\tmain\t2\tultrawide\tUltrawide\t\ta.pchtxt\t\t0".split("\t", -1), wB = "gfx:b\tmain\t3\tgraphics\tBloom off\t\tb.pchtxt\t\t0".split("\t", -1);
        demand(runtimeOn(null, wA) && CommunityPatches.fullscreenOn(null, false, w, null), "⑩c 没选过：补丁开着，开关显示开");
        String wOff = CommunityPatches.setFullscreen(w, null, false);
        eq(wOff, "gfx:b", "⑩c 关满屏：只剩画面补丁");
        demand(!runtimeOn(wOff, wA) && runtimeOn(wOff, wB) && !CommunityPatches.fullscreenOn(false, false, w, wOff), "⑩c 关满屏：运行时宽屏补丁不加载，读回关");
        String wOn = CommunityPatches.setFullscreen(w, wOff, true);
        eq(wOn, "widescreen:a,gfx:b", "⑩c 再开：宽屏补丁带回");
        eq(CommunityPatches.fullscreenLaunch(true, false, w), null, "⑩c 明确开：补丁铺满，不叠我方满屏");
        eq(CommunityPatches.launchPatches(w, null, false), "gfx:b", "⑩c 旧版关过、补丁没选过：起局按关满屏算");
        demand(!CommunityPatches.fullscreenOn(false, false, w, null), "⑩c 旧版关过、补丁没选过：显示关");
        eq(CommunityPatches.launchPatches(w, null, null), null, "⑩c 什么都没选过：不带，照运行时缺省");
        eq(CommunityPatches.launchPatches(w, "widescreen:a", false), "widescreen:a", "⑩c 补丁页单独开过：照玩家选的");
        demand(CommunityPatches.fullscreenOn(false, false, w, "widescreen:a"), "⑩c 补丁页单独开着宽屏补丁：开关如实显示开");

        // ⑪ 行尾 \r（Windows 换行的表）照样读：最后一列「缺省开」不带上 \r
        CommunityPatches.Table crlf = CommunityPatches.parse(mk8d.replace("\n", "\r\n"));
        eq(idents(crlf), page, "⑪ \\r\\n 换行的表");
        List<String> crlfVerified = new ArrayList<>();
        for (CommunityPatches.Item it : crlf.items()) if (it.verified) crlfVerified.add(it.ident);
        eq(crlfVerified, List.of("widescreen:c55265572777508a"), "⑪ \\r\\n 换行：「缺省开」列照样认");

        // ⑫ 文案：键 → 资源逐条对、用到的键都在、中英逐字等于 iOS
        String stringsSrc = read(java.resolve("CommunityPatchStrings.java")), modelSrc = read(java.resolve("CommunityPatches.java"));
        Set<String> mapped = new LinkedHashSet<>();
        Matcher cm = Pattern.compile("case \"([^\"]+)\" -> R\\.string\\.([a-z_]+);").matcher(stringsSrc);
        while (cm.find()) { eq(cm.group(2), resName(cm.group(1)), "⑫ " + cm.group(1) + " 对上同名资源"); mapped.add(cm.group(1)); }
        Set<String> keys = new LinkedHashSet<>();
        Matcher km = Pattern.compile("\\s+\"(cpatch\\.[A-Za-z.]+)\",?\\n").matcher(stringsSrc.substring(stringsSrc.indexOf("KEYS = {"), stringsSrc.indexOf("};")));
        while (km.find()) keys.add(km.group(1));
        eq(mapped, keys, "⑫ KEYS 与 switch 一一对应");
        Matcher um = Pattern.compile("\"(cpatch\\.[A-Za-z.]+)\"").matcher(modelSrc);
        Set<String> used = new HashSet<>();
        while (um.find()) used.add(um.group(1));
        demand(keys.containsAll(used), "⑫ CommunityPatches 用到的键都在 KEYS 里：缺 " + new HashSet<>(used) {{ removeAll(keys); }});
        for (String key : keys) {
            eq(xml(res, "values-zh", resName(key)), numbered(ios(l10n, "zh-Hans.lproj", key)), "⑫ zh " + key + " = iOS");
            eq(xml(res, "values", resName(key)), numbered(ios(l10n, "en.lproj", key)), "⑫ en " + key + " = iOS");
        }
        for (String own : new String[]{"cpatch_open", "cpatch_load_failed"}) { xml(res, "values-zh", own); xml(res, "values", own); checks++; }
        // #2921 满屏开关文案：六种语言逐字同 iOS（settings.toggle.fullscreen / settings.fullscreen.patchNote）
        String[][] langs = {{"values", "en"}, {"values-zh", "zh-Hans"}, {"values-b+zh+Hant", "zh-Hant"}, {"values-es", "es"}, {"values-fr", "fr"}, {"values-ja", "ja"}};
        for (String[] l : langs) {
            eq(xml(res, l[0], "settings_toggle_fullscreen"), ios(l10n, l[1] + ".lproj", "settings.toggle.fullscreen"), "满屏 " + l[1] + " = iOS");
            eq(xml(res, l[0], "settings_fullscreen_patch_note"), ios(l10n, l[1] + ".lproj", "settings.fullscreen.patchNote"), "满屏说明 " + l[1] + " = iOS");
            eq(xml(res, l[0], "settings_fps_title"), ios(l10n, l[1] + ".lproj", "settings.fps.patchTitle"), "帧率 " + l[1] + " = iOS");
            eq(xml(res, l[0], "settings_fps_patch_note"), ios(l10n, l[1] + ".lproj", "settings.fps.patchNote").replace("%ld", "%1$d"), "帧率说明 " + l[1] + " = iOS");
            eq(xml(res, l[0], "settings_patch_note"), ios(l10n, l[1] + ".lproj", "settings.patchNote"), "补丁说明 " + l[1] + " = iOS");
        }
        System.out.println("PASS CommunityPatchesTest: " + checks + " checks");
    }
}
