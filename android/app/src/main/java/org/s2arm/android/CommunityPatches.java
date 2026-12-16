// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * 游戏库「社区补丁…」的数据层（#528 第 13 项），口径照 iOS ios/cpatch_model.m，安卓的差别见下。
 * 读这款包里的 cpatch.tsv（pack/cpatch.py plan 出的装载器表，运行时 runtime/src/cpatch.c 读的同一份）：
 * 按名字分 满屏 / 帧率 / 画面 三组，同一编号跨模块的多行并成一项，定画幅的宽屏变体并成一项 widescreen:auto；开关写成 S2A_CPATCH_ON。
 * 和 iOS 不一样的（维护方在 #528 定的）：
 * <ul>
 * <li>画面类 gfx: 全列，由玩家自己选（iOS 只列降负载的；安卓运行时本来就不挡提画质的，cpatch.c cp_ios_blocked 只在 iOS 生效）。</li>
 * <li>不列 fps:（跟游戏库这款的「帧率」开关，#3176）和 wsauto:（跟满屏开关）。fps: 的补丁位由运行时按 S2A_FPS60 开，不看 S2A_CPATCH_ON。
 *     wsauto: 跟游戏库这款的「满屏」开关（#2921，同 iOS settings.m s2a_ios_set_fullscreen：没选过 = 开，关 = 写出的列表里不带族编号）；
 *     动了别的补丁开关时族编号按满屏开关现在的状态带上或不带，不把满屏顺手打开或关掉。</li>
 * <li>「没选过」时谁开着照安卓运行时：other: 不开、降负载的 gfx:（第 14 列 load）不开，其余开。</li>
 * <li>定画幅变体按运行时的画幅范围（0.2 &lt; 画幅 &lt; 8）认，同 cpatch.c；范围外的那行运行时当普通行，这里也单列。</li>
 * </ul>
 * 三态同 iOS / Mac：没选过（null，起局不设 S2A_CPATCH_ON）/ 只开这些（逗号串）/ 全关（none）。下次起局生效。
 * 不依赖 Android，宿主单测 CommunityPatchesTest 直接测；按钮、对话框、存取、起局交给原生层由 CommunityPatchSettings 做。
 */
final class CommunityPatches {
    static final String NONE = "none", AUTO_RATIO = "widescreen:auto";
    static final String WIDESCREEN = "widescreen", FPS = "fps", GFX = "gfx";

    /** 显示文字：iOS 的键（如 cpatch.title.fps）+ 参数；参数可以是另一个 Text（分辨率后面的「（主机模式）」）。 */
    static final class Text {
        final String key;
        final Object[] args;
        Text(String key, Object... args) { this.key = key; this.args = args; }
    }

    /** 按 iOS 键取 Android 资源里的格式串（%1$s …）。 */
    interface Strings { String get(String key); }

    static String resolve(Text text, Strings strings) {
        Object[] args = new Object[text.args.length];
        for (int i = 0; i < args.length; i++)
            args[i] = text.args[i] instanceof Text nested ? resolve(nested, strings) : text.args[i];
        String format = strings.get(text.key);
        return args.length == 0 ? format : String.format(Locale.ROOT, format, args);
    }

    static final class Item {
        final String ident, license, group;
        final boolean loadDir, other;
        final Text title;
        String name;
        boolean verified;   // 表「缺省开」列：我方验过（只作标签，同 iOS）

        Item(String ident, String name, String license, String group, boolean verified, boolean loadDir, boolean other, Text title) {
            this.ident = ident; this.name = name; this.license = license; this.group = group;
            this.verified = verified; this.loadDir = loadDir; this.other = other; this.title = title;
        }

        /** 玩家没选过时开不开（同 cpatch.c：other: 不开、降负载的 gfx: 不开，其余开；定画幅变体开）。 */
        boolean defaultOn() { return !other && !loadDir; }
    }

    static final class Group {
        final String kind;
        final List<Item> items = new ArrayList<>();
        Group(String kind) { this.kind = kind; }
        Text title() { return new Text(kind.equals(WIDESCREEN) ? "cpatch.group.widescreen" : kind.equals(FPS) ? "cpatch.group.fps" : "cpatch.group.gfx"); }
    }

    static final class Table {
        final List<Group> groups;
        final List<String> families;   // 表里的自适应满屏族（wsauto:<族>），不列，写列表时带上
        final int fpsTarget;   // 帧率补丁（fps:，不列、跟「帧率」开关）里最高的目标帧率；0 = 表没写，-1 = 表里没有帧率补丁
        Table(List<Group> groups, List<String> families, int fpsTarget) { this.groups = groups; this.families = families; this.fpsTarget = fpsTarget; }
        boolean isEmpty() { return groups.isEmpty(); }
        List<Item> items() {
            List<Item> all = new ArrayList<>();
            for (Group g : groups) all.addAll(g.items);
            return all;
        }
    }

    private static boolean has(String s, String re) {
        return Pattern.compile(re, Pattern.CASE_INSENSITIVE).matcher(s).find();
    }

    private static String cap(String s, String re, int group) {
        Matcher m = Pattern.compile(re, Pattern.CASE_INSENSITIVE).matcher(s);
        return m.find() ? m.group(group) : null;
    }

    /** 显示分组：先看名字关键词（帧率 → 满屏 → 画面），都没有看「类别」列，再没有看编号前缀（同 iOS S2ACPatchClassify）。 */
    static String classify(String name, String category, String ident) {
        if (has(name, "\\d+\\s*fps|\\bfps\\b|frame\\s*rate|present interval|swap interval")) return FPS;
        if (has(name, "ultra\\s*wide|widescreen|aspect|\\b(21|32):9\\b|16:10|\\b\\d{3,4}\\s*x\\s*\\d{3,4}\\b|docked")) return WIDESCREEN;
        if (has(name, "depth of field|\\bdof\\b|resolution|\\blod|blur|\\baa\\b|anti-?alias|shadow|outline|bloom|effect|graphic|texture|\\bfog\\b")) return GFX;
        if (has(category, "ultra\\s*wide|widescreen")) return WIDESCREEN;
        if (has(category, "fps")) return FPS;
        if (!category.isEmpty()) return GFX;
        return ident.startsWith("widescreen:") ? WIDESCREEN : ident.startsWith("fps:") ? FPS : GFX;
    }

    /** 中文显示名：常见写法对照（同 iOS S2ACPatchTitle），对不上的用「<组名>补丁」。 */
    static Text title(String name, String group) {
        String fps = cap(name, "(\\d+)\\s*fps", 1);
        if (has(name, "split\\s*screen") && fps != null) return new Text("cpatch.title.splitScreen", fps);
        if (has(name, "present interval|swap interval")) {
            String to = cap(name, "->\\s*(\\d+)\\s*fps", 1);
            return new Text("cpatch.title.swapInterval", to != null ? to : "60");
        }
        if (has(name, "enabler") && fps != null) return new Text("cpatch.title.enabler", fps);
        if (has(name, "\\d+\\s*fps in game") && has(name, "cutscene")) {
            String cut = cap(name, "(\\d+)\\s*fps\\s*cutscene", 1);
            return new Text("cpatch.title.inGame", fps, cut != null ? cut : "30");
        }
        if (fps != null) return new Text("cpatch.title.fps", fps);
        String w = cap(name, "\\b(\\d{3,4})\\s*x\\s*(\\d{3,4})\\b", 1), h = cap(name, "\\b(\\d{3,4})\\s*x\\s*(\\d{3,4})\\b", 2);
        if (w != null) return new Text("cpatch.title.resolution", w, h,
            has(name, "docked") ? new Text("cpatch.title.docked") : has(name, "handheld") ? new Text("cpatch.title.handheld") : "");
        if (has(name, "depth of field|\\bdof\\b"))
            return new Text(has(name, "remov|disabl") ? "cpatch.title.dofRemove" : has(name, "improv") ? "cpatch.title.dofImprove" : "cpatch.title.dofTweak");
        if (has(name, "dynamic resolution") && has(name, "disabl|remov")) return new Text("cpatch.title.noDynamicRes");
        if (has(name, "resolution scaling") && has(name, "disabl|remov")) return new Text("cpatch.title.noResScaling");
        if (has(name, "lod\\s*bias")) return new Text("cpatch.title.lodBias");
        if (has(name, "motion blur") && has(name, "remov|disabl")) return new Text("cpatch.title.noMotionBlur");
        if (has(name, "outline") && has(name, "remov|disabl")) return new Text("cpatch.title.noOutlines");
        if (has(name, "shadow resolution") && has(name, "increas|improv")) return new Text("cpatch.title.shadowRes");
        if (has(name, "cutscene") && has(name, "effect") && has(name, "remov|disabl")) return new Text("cpatch.title.noCutsceneFx");
        String ratio = cap(name, "\\b(21:9|32:9|16:10)\\b", 1);
        if (ratio != null) return new Text("cpatch.title.ratio", ratio);
        if (has(name, "ultra\\s*wide|widescreen|aspect")) return new Text("cpatch.title.ultrawide");
        if (has(name, "\\bgraphics?\\b")) return new Text("cpatch.title.graphics");
        return new Text(group.equals(WIDESCREEN) ? "cpatch.title.widescreenPatch" : group.equals(FPS) ? "cpatch.title.fpsPatch" : "cpatch.title.gfxPatch");
    }

    /** 画幅数 → 常见写法（1.6 → 16:10、2.3333 → 21:9），对不上的写两位小数（同 iOS S2ACPatchRatioText）。 */
    static String ratioText(double a) {
        int[][] r = {{16, 10}, {21, 9}, {32, 9}, {3, 2}, {4, 3}, {16, 9}, {5, 4}, {18, 9}, {19, 9}, {20, 9}, {24, 10}, {48, 9}, {1, 1}};
        for (int[] x : r) if (Math.abs(a - (double) x[0] / x[1]) < 0.005) return x[0] + ":" + x[1];
        return String.format(Locale.ROOT, "%.2f:1", a);
    }

    /** 第 10 列目标帧率、第 11 列画幅：同 cpatch.c 的 atof（读不出数字 = 0）。 */
    private static double aspect(String s) {
        Matcher m = Pattern.compile("^\\s*[+-]?(\\d+\\.?\\d*|\\.\\d+)").matcher(s);
        return m.find() ? Double.parseDouble(m.group().trim()) : 0;
    }

    static Table parse(String text) {
        String[] lines = text.split("\n", -1);
        Map<String, Item> seen = new LinkedHashMap<>();
        Set<String> families = new LinkedHashSet<>();
        int fpsTarget = -1;
        List<List<Item>> byKind = List.of(new ArrayList<>(), new ArrayList<>(), new ArrayList<>());
        for (int i = 1; i < lines.length; i++) {   // 第一行表头：编号 / 模块 / 位 / 类别 / 段名 / 许可 / 来源 / 数据写入 / 缺省开 / 目标帧率 / 画幅 / 模式 / 组 / 方向
            String line = lines[i].endsWith("\r") ? lines[i].substring(0, lines[i].length() - 1) : lines[i];
            String[] c = line.split("\t", -1);
            if (c.length < 9 || c[0].isEmpty()) continue;
            String id = c[0];
            if (id.startsWith("cheat:") || id.startsWith("mod:")) continue;   // 金手指、mod 自带的：不在这里列
            if (id.startsWith("fps:")) { fpsTarget = Math.max(fpsTarget, c.length > 9 ? (int) aspect(c[9]) : 0); continue; }   // 跟「帧率」开关：不列，记最高目标
            if (id.startsWith("wsauto:")) {   // 跟满屏开关：不列，记下族编号（去掉末尾 :w / :n），写列表时带上
                int side = id.lastIndexOf(':');
                String tail = id.substring(side + 1);
                if (side > "wsauto:".length() - 1 && (tail.equals("w") || tail.equals("n"))) families.add(id.substring(0, side));
                continue;
            }
            double fa = id.startsWith("widescreen:") && c.length > 10 ? aspect(c[10]) : 0;
            boolean variant = fa > 0.2 && fa < 8;
            String ident = variant ? AUTO_RATIO : id, ratio = variant ? ratioText(fa) : null;
            boolean verified = c[8].equals("1");
            Item it = seen.get(ident);
            if (it != null) {
                it.verified |= verified;
                if (ratio != null) it.name = it.name + " / " + ratio;
                continue;
            }
            String name = ratio != null ? ratio : !c[4].isEmpty() ? c[4] : id;
            String group = variant ? WIDESCREEN : classify(name, c[3], id);
            it = new Item(ident, name, c[5], group, verified, id.startsWith("gfx:") && c.length > 13 && c[13].equals("load"),
                id.startsWith("other:"), variant ? new Text("cpatch.title.autoRatio") : title(name, group));
            seen.put(ident, it);
            byKind.get(group.equals(WIDESCREEN) ? 0 : group.equals(FPS) ? 1 : 2).add(it);
        }
        List<Group> groups = new ArrayList<>();
        String[] kinds = {WIDESCREEN, FPS, GFX};
        for (int k = 0; k < 3; k++) {
            if (byKind.get(k).isEmpty()) continue;
            Group g = new Group(kinds[k]);
            g.items.addAll(byKind.get(k));
            groups.add(g);
        }
        return new Table(groups, new ArrayList<>(families), fpsTarget);
    }

    /** 现在开着的（null = 没选过，按 defaultOn；none = 全关；逗号串 = 只开串里的，逐项全等，同 cpatch.c in_list）。 */
    static Set<String> enabled(Table table, String saved) {
        Set<String> listed = saved == null ? null : saved.equals(NONE) ? Set.of() : new HashSet<>(Arrays.asList(saved.split(",", -1)));
        Set<String> on = new LinkedHashSet<>();
        for (Item it : table.items())
            if (listed == null ? it.defaultOn() : listed.contains(it.ident)) on.add(it.ident);
        return on;
    }

    /** 玩家拨了一个开关：回新的存值（页面顺序的开着的项 + 满屏开着时表里的自适应满屏族；一个都没有写 none）。不是这一页的编号：原样回。 */
    static String set(Table table, String saved, String ident, boolean on) {
        boolean known = false;
        for (Item it : table.items()) known |= it.ident.equals(ident);
        if (!known) return saved;
        Set<String> now = enabled(table, saved);
        if (on) now.add(ident); else now.remove(ident);
        return write(table, now, familiesOn(table, saved));
    }

    /** 存值里自适应满屏族开没开（同运行时 cpatch.c wsauto 行：没选过 = 开；none = 关；列表 = 带了族编号才开）。表里没有族 = false。 */
    static boolean familiesOn(Table table, String saved) {
        if (table == null || table.families.isEmpty()) return false;
        if (saved == null) return true;
        if (saved.equals(NONE)) return false;
        Set<String> listed = new HashSet<>(Arrays.asList(saved.split(",", -1)));
        for (String family : table.families) if (listed.contains(family)) return true;
        return false;
    }

    /** 会让画面铺满的补丁：自适应满屏族（不列在补丁页）和列在补丁页的社区宽屏补丁（编号 widescreen:，含定画幅变体合成的一项）。 */
    static boolean fills(Item it) { return it.ident.startsWith("widescreen:"); }

    static boolean hasFill(Table table) {
        if (table == null) return false;
        if (!table.families.isEmpty()) return true;
        for (Item it : table.items()) if (fills(it)) return true;
        return false;
    }

    /** 照存值起局，有没有会铺满画面的补丁开着。 */
    static boolean fillOn(Table table, String saved) {
        if (table == null) return false;
        if (familiesOn(table, saved)) return true;
        Set<String> now = enabled(table, saved);
        for (Item it : table.items()) if (fills(it) && now.contains(it.ident)) return true;
        return false;
    }

    /** 铺满画面的补丁跟「满屏」开关（#2921、#3151）：关 = 族编号和 widescreen: 各项一起拿掉，回 16:9；开 = 带回族编号，
     *  表里没有族、宽屏补丁也都关着时按缺省带回宽屏补丁。别的补丁项保持现在的开关。 */
    static String setFullscreen(Table table, String saved, boolean on) {
        Set<String> now = enabled(table, saved);
        boolean any = false;
        for (Item it : table.items()) if (fills(it)) { if (!on) now.remove(it.ident); else any |= now.contains(it.ident); }
        if (on && !any && table.families.isEmpty()) for (Item it : table.items()) if (fills(it) && it.defaultOn()) now.add(it.ident);
        return write(table, now, on);
    }

    /** 起局要给的补丁选择。明确关过满屏、补丁却从没选过（旧版只记了开关，宽屏补丁按缺省全开，关了照样铺满）：按关满屏算。 */
    static String launchPatches(Table table, String saved, Boolean chosen) {
        return saved == null && Boolean.FALSE.equals(chosen) && hasFill(table) ? setFullscreen(table, null, false) : saved;
    }

    // ---- 游戏库「满屏」开关（#2921），口径同 iOS ios/settings.m s2a_ios_fullscreen_state / 起局那段 ----

    /** 能力清单（s2a_caps.tsv）判满屏坏：widen 0 且原因是强信号（tools/caps_policy.py「强信号：宽屏画面坏 / 崩溃归因」）= 改不动，如实显示关。 */
    static boolean fullscreenBlocked(String caps) {
        if (caps == null) return false;
        for (String line : caps.split("\n", -1)) if (line.startsWith("widen\t0") && line.contains("强信号")) return true;
        return false;
    }

    /** 开关显示的生效值：改不动 = 关；带铺满补丁的款 = 照存值起局补丁开没开；别的款 = 选的，没选过 = 关（我方通用满屏缺省不开，手动打开才走）。 */
    static boolean fullscreenOn(Boolean chosen, boolean blocked, Table table, String saved) {
        if (blocked) return false;
        if (hasFill(table)) return fillOn(table, launchPatches(table, saved, chosen));
        return chosen != null && chosen;
    }

    /** 起局要给的 S2A_WIDESCREEN：null = 不设（没选过 / 改不动 / 由补丁铺满）；"0" = 明确关（原比例加黑边，我方通用满屏也不顶上来）；
     *  "1" = 明确开、又没有铺满画面的补丁 → 走我方通用满屏（同时设 S2A_WIDEN_VERIFIED=1，不看已验证名单，满屏自检兜底）。 */
    static String fullscreenLaunch(Boolean chosen, boolean blocked, Table table) {
        if (chosen == null || blocked) return null;
        if (!chosen) return "0";
        return hasFill(table) ? null : "1";
    }

    // ---- 游戏库「帧率」开关（#3176），口径同 iOS ios/settings.m s2a_ios_fps60_on_for / ios/game_options.m ----

    /** 有社区帧率补丁的款才出这一行（同 iOS：没有补丁的款拿到的就是游戏原本的帧率）。 */
    static boolean hasFps(Table table) { return table != null && table.fpsTarget >= 0; }

    /** 能力清单 fps60 行的速度是不是已验证：同 runtime/src/caps.c s2a_caps_fps60_verified（发布口径），没选过时照它定开关。 */
    static boolean fpsVerified(String caps) {
        if (caps == null) return false;
        for (String line : caps.split("\n", -1)) {
            if (!line.startsWith("fps60\t")) continue;
            int why = line.indexOf('#');
            if (!line.startsWith("fps60\t1") || why < 0) return false;
            return line.indexOf("游戏原生 60 帧", why) >= 0
                || (line.indexOf("社区帧率补丁", why) >= 0 && line.indexOf("逻辑速度同局 A/B 绿", why) >= 0);
        }
        return false;
    }

    /** 开关显示的生效值：被停帧救场关着（StallOff）= 关；明确选过照选的；没选过照清单。 */
    static boolean fpsOn(Boolean chosen, boolean stalled, String caps) {
        if (stalled) return false;
        return chosen != null ? chosen : fpsVerified(caps);
    }

    private static String write(Table table, Set<String> now, boolean fullscreen) {
        List<String> out = new ArrayList<>();
        for (Item it : table.items()) if (now.contains(it.ident)) out.add(it.ident);
        if (fullscreen) out.addAll(table.families);
        return out.isEmpty() ? NONE : String.join(",", out);
    }
}
