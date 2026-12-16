package org.s2arm.android;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashMap;
import java.util.Map;

/**
 * Plain Java checks for preset touch behaviour (TouchBehavior / HudRule / TouchPad with a behaviour).
 * Expected values are worked out by hand from the declarations below, not read back from the code under test.
 * Args: the APK assets directory (touch-layouts/TITLE.json presets).
 */
public final class TouchBehaviorTest {
    private static int failures, checks;
    private static long now;   // the pad's clock in these tests, nanoseconds
    private static final long MS = 1_000_000L;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) { System.err.println("FAILED: " + what); failures++; }
    }

    private static void rejects(String behaviorJson, String what) {
        checks++;
        try { TouchBehavior.parse(Json.parseStrict(behaviorJson)); }
        catch (IllegalArgumentException expected) { return; }
        System.err.println("FAILED: accepted " + what); failures++;
    }

    private static TouchPad.Control stick(TouchPad pad, int bit) {
        for (TouchPad.Control c : pad.controls()) if (c.kind == TouchPad.STICK && c.bit == bit) return c;
        return null;
    }

    private static TouchPad.Control key(TouchPad pad, String id) {
        for (TouchPad.Control c : pad.controls()) if (c.kind == TouchPad.BUTTON && c.id.equals(id)) return c;
        return null;
    }

    private static boolean hasDpad(TouchPad pad) {
        for (TouchPad.Control c : pad.controls()) if (c.kind == TouchPad.DPAD) return true;
        return false;
    }

    /** The iOS reference geometry on a 1000 x 500 box (no portrait letterbox): left stick region = left half. */
    private static TouchPad pad(String reference, String behaviorJson) {
        TouchPad pad = new TouchPad();
        pad.setClock(() -> now);
        pad.setLayout(TouchLayout.read(reference.getBytes(StandardCharsets.UTF_8)));
        pad.setBehavior(behaviorJson == null ? null : TouchBehavior.parse(Json.parseStrict(behaviorJson)));
        pad.layout(0, 0, 1000, 500);
        return pad;
    }

    public static void main(String[] args) throws Exception {
        Path assets = Path.of(args[0]);
        String reference = Files.readString(Path.of(args[1]), StandardCharsets.UTF_8);
        preset(assets);
        floating(reference);
        fullTilt(reference);
        pulse(reference);
        minPress(reference);
        pages(reference);
        continuousStickSurvivesPageSwitch(reference);
        hudRules();
        pageState();
        optimisticAutoPage();
        radialWheel(reference);
        rejections();
        System.out.println(failures == 0 ? "TouchBehavior: " + checks + " checks, ok" : "TouchBehavior: " + failures + " of " + checks + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }

    /** The shipped preset: geometry unchanged by the extra field, behaviour parsed, F01 itself still strict. */
    private static void preset(Path assets) throws Exception {
        Path dir = Files.createTempDirectory("touch-behavior");
        TouchLayoutStore.Presets fromAssets = path -> new java.io.FileInputStream(assets.resolve(path).toFile());
        TouchLayoutStore store = new TouchLayoutStore(dir.toFile(), "01001B300B9BE000", fromAssets);
        TouchLayout layout = store.load();
        check(layout != null && layout.identifier.equals("preset-01001b300b9be000"), "preset geometry loads past behavior");
        check(Math.abs(layout.button("A").x - 758.0 / 844) < 1e-12, "preset A centre unchanged");
        TouchBehavior b = store.loadBehavior();
        check(b != null && b.opacityPercent == 80 && b.minPressMs == 36, "opacity 80, min press 36 ms");
        check(b.pages.size() == 2 && b.autoPage != null && b.autoPage.page.equals("combat") && b.autoPage.otherwise.equals("menu"),
                "combat / menu pages with auto switch");
        check(b.autoPage.leaveKeys.contains("PLUS") && b.autoPage.leaveKeys.contains("MINUS") && b.autoPage.leaveKeys.contains("DOWN")
                && b.autoPage.enterKeys.contains("B") && b.autoPage.leaveGuardMs == 420,
                "autoPage declares instant leaveKeys, enterKeys, and 420 ms leaveGuardMs");
        check(layout.button("MINUS").x >= 0.45 && layout.button("MINUS").y >= 0.80,
                "MINUS sits on bottom utility row, clear of top-left HUD");
        check(b.hud.regionNames.size() == 10 && b.hud.tile == 64 && b.hud.strideFrames == 2, "10 regions, 64 px tiles, every 2nd present");
        check(b.hud.set(2560.0 / 1600) == 0 && b.hud.set(2400.0 / 1080) == 1, "16:10 view -> first set, 20:9 view -> second");
        check(b.hud.icons.size() == 7 && b.hud.icons.get("R").region == 6, "seven key icons, R on the potion tile");
        check(b.stick("right", "combat").pulseMs == 140 && b.stick("right", "combat").tapPulse, "right stick dodges");
        check(b.stick("left", "combat").fullTilt && b.stick("left", "combat").floating
                && !b.stick("left", "menu").fullTilt && !b.stick("left", "menu").floating
                && b.stick("left", "menu").radialSectors == 14 && b.stick("left", "menu").radialStartDeg == 180.0,
                "left stick floats+runs on combat, fixed 14-sector radial wheel on menu");
        check(b.page("menu").name("zh-Hans-CN").equals("菜单") && b.page("menu").name("zh-Hant-TW").equals("選單")
                && b.page("menu").name("de-DE").equals("Menu"), "page names by language tag");
        byte[] raw = Files.readAllBytes(assets.resolve("touch-layouts/01001B300B9BE000.json"));
        boolean strict = false;
        try { TouchLayout.read(raw); } catch (IllegalArgumentException expected) { strict = true; }
        check(strict, "F01 reader (saved / imported layouts) still rejects the preset-only field");
        boolean importRejected = false;
        try { store.importLayout(raw); } catch (IllegalArgumentException expected) { importRejected = true; }
        check(importRejected && !store.file().isFile(), "importing a preset file with behaviour is refused, nothing saved");
        check(new String(store.exportBytes(TouchLayout.androidDefault(844, 390)), StandardCharsets.UTF_8).indexOf("behavior") < 0,
                "export without a saved layout writes plain F01");
        // A saved player layout keeps the game's behaviour.
        store.save(layout.copyAs("mine", "Mine"));
        check(store.loadBehavior() != null && store.load().identifier.equals("mine"), "saved geometry, preset behaviour");
        TouchLayoutStore other = new TouchLayoutStore(dir.toFile(), "0100000000010000", fromAssets);
        check(other.loadBehavior() == null, "a game without a preset has no behaviour");
    }

    private static void floating(String reference) {
        // Reference left activation = x 0..0.5, y 0..1 of the box. (300, 100) is no key's frame.
        TouchPad plain = pad(reference, null);
        plain.down(1, 300, 100);
        plain.move(1, 380, 100);
        check(plain.leftX() == 0 && plain.leftY() == 0, "no behaviour: a touch outside the stick ring is not a stick");
        TouchPad pad = pad(reference, "{\"sticks\":{\"left\":{\"floating\":true}}}");
        TouchPad.Control left = stick(pad, 0);
        float homeX = left.x, homeY = left.y;
        pad.down(1, 300, 100);
        check(left.x == 300 && left.y == 100, "floating stick centres on the finger");
        pad.move(1, 300 + left.radius / 2, 100);
        check(Math.abs(pad.leftX() - 16384) <= 1 && pad.leftY() == 0, "half radius right = half deflection (32767 / 2, float rounding +-1)");
        pad.up(1);
        check(left.x == homeX && left.y == homeY && pad.leftX() == 0, "lift: back to rest, released");
        pad.down(2, 88, 130);   // the D-pad's up key, inside the left stick's region
        check(pad.buttons() == 1 << 13 && left.x == homeX && left.y == homeY, "keys inside the region win over the floating stick");
        pad.up(2);
        check(pad.hit(300, 100) && !plain.hit(300, 100), "routing: the floating region belongs to the pad");
    }

    private static void fullTilt(String reference) {
        TouchPad pad = pad(reference, "{\"sticks\":{\"left\":{\"floating\":true,\"fullTilt\":true}}}");
        TouchPad.Control left = stick(pad, 0);
        pad.down(1, 300, 100);
        pad.move(1, 300, 100 - left.radius * 0.2f);   // 20 % up: past the 12 % dead zone
        check(pad.leftX() == 0 && pad.leftY() == 32767, "full tilt: 20 % deflection reads full up");
        pad.move(1, 300 + left.radius * 0.2f, 100);
        check(pad.leftX() == 32767 && pad.leftY() == 0, "full tilt: 20 % deflection reads full right");
        pad.move(1, 300, 100 - left.radius * 0.1f);
        check(pad.leftY() == 0, "inside the dead zone still nothing");
    }

    private static void pulse(String reference) {
        TouchPad pad = pad(reference, "{\"sticks\":{\"left\":{\"floating\":true},\"right\":{\"pulseMs\":140,\"tapPulse\":true}}}");
        TouchPad.Control right = stick(pad, 1), left = stick(pad, 0);
        now = 1000 * MS;
        pad.down(5, right.x, right.y);
        pad.move(5, right.x, right.y + right.radius * 0.5f);   // drag down past the dead zone
        check(pad.rightX() == 0 && pad.rightY() == -32767, "drag: one full pulse in the drag direction (down)");
        check(pad.deadline() == 1140 * MS, "pulse ends 140 ms after it fired");
        now = 1139 * MS; pad.tick();
        check(pad.rightY() == -32767, "still pulsing at 139 ms");
        now = 1140 * MS; pad.tick();
        check(pad.rightX() == 0 && pad.rightY() == 0 && pad.deadline() == 0, "pulse over at 140 ms although the finger stays");
        pad.move(5, right.x - right.radius * 0.5f, right.y);
        check(pad.rightX() == 0, "one pulse per touch");
        pad.up(5);
        check(pad.rightX() == 0 && pad.deadline() == 0, "lift after a drag pulse: no second pulse");
        // Facing: hold the left stick to the left, then tap the dodge.
        pad.down(1, 300, 100);
        pad.move(1, 300 - left.radius, 100);
        pad.up(1);
        now = 2000 * MS;
        pad.down(5, right.x, right.y);
        check(pad.rightX() == 0, "touching the dodge sends nothing yet");
        pad.up(5);
        check(pad.rightX() == -32767 && pad.rightY() == 0, "tap: pulse the way the left stick last pointed (left)");
        now = 2140 * MS; pad.tick();
        check(pad.rightX() == 0, "tap pulse ends too");
        TouchPad noTap = pad(reference, "{\"sticks\":{\"right\":{\"pulseMs\":140}}}");
        TouchPad.Control r2 = stick(noTap, 1);
        noTap.down(5, r2.x, r2.y); noTap.up(5);
        check(noTap.rightX() == 0 && noTap.deadline() == 0, "without tapPulse a tap sends nothing");
        // swipeArea: empty space right of 46% dodges after one stick radius of travel, never on a tap.
        TouchPad sw = pad(reference, "{\"sticks\":{\"right\":{\"pulseMs\":140,\"tapPulse\":true,\"swipeArea\":[0.46,0,1,1]}}}");
        TouchPad.Control r3 = stick(sw, 1);
        float sx = 620, sy = 60, home = r3.x;
        check(sw.hit(sx, sy), "fixture: an empty spot inside the area is the pad's");
        check(!noTap.hit(sx, sy), "without swipeArea the same spot stays the game's touch");
        now = 3000 * MS;
        sw.down(7, sx, sy); sw.move(7, sx + r3.radius * 0.9f, sy);
        check(sw.rightX() == 0, "a slip shorter than the stick radius sends nothing");
        sw.up(7);
        check(sw.rightX() == 0 && sw.deadline() == 0 && r3.x == home, "lifting without a swipe sends nothing, the stick is back home");
        sw.down(7, sx, sy); sw.move(7, sx + r3.radius * 1.1f, sy);
        check(sw.rightX() == 32767 && sw.rightY() == 0, "swipe right: one full pulse right");
        sw.up(7); now = 3140 * MS; sw.tick();
        check(sw.rightX() == 0 && r3.x == home, "swipe pulse ends at 140 ms");
        TouchPad.Control a3 = key(sw, "A");
        sw.down(8, a3.x, a3.y); sw.move(8, a3.x + r3.radius * 2, a3.y);
        check(sw.rightX() == 0, "a drag that starts on a key is not a swipe");
        sw.up(8);
    }

    private static void minPress(String reference) {
        TouchPad plain = pad(reference, null);
        TouchPad.Control a0 = key(plain, "A");
        plain.down(1, a0.x, a0.y); plain.up(1);
        check(plain.buttons() == 0, "no behaviour: lift releases at once");
        TouchPad pad = pad(reference, "{\"minPressMs\":55}");
        TouchPad.Control a = key(pad, "A");
        now = 5000 * MS;
        pad.down(1, a.x, a.y);
        now = 5010 * MS;
        pad.up(1);
        check(pad.buttons() == 1 && pad.deadline() == 5055 * MS, "10 ms tap held until 55 ms");
        now = 5054 * MS; pad.tick();
        check(pad.buttons() == 1, "still held at 54 ms");
        now = 5055 * MS; pad.tick();
        check(pad.buttons() == 0 && pad.deadline() == 0, "released at 55 ms");
        now = 6000 * MS;
        pad.down(1, a.x, a.y);
        now = 6100 * MS; pad.tick();
        check(pad.buttons() == 1, "a long press stays a press");
        pad.up(1);
        check(pad.buttons() == 0, "lifting a long press releases at once");
    }

    private static void pages(String reference) {
        String b = "{\"pages\":[{\"id\":\"one\",\"hide\":[\"L\"]},"
                + "{\"id\":\"two\",\"hide\":[\"ZR\",\"UP\",\"DOWN\",\"LEFT\",\"RIGHT\",\"right\"],"
                + "\"buttons\":[{\"id\":\"R\",\"x\":0.9,\"y\":0.3,\"width\":0.16,\"height\":0.08,\"cornerRadius\":0.04}]}]}";
        TouchPad pad = pad(reference, b);
        int all = pad.controls().size();
        check(pad.setPage("one") && key(pad, "L") == null && pad.controls().size() == all - 1, "page one hides L");
        TouchPad.Control a = key(pad, "A");
        pad.down(1, a.x, a.y);
        check(!pad.setPage("two") && key(pad, "ZR") != null && "two".equals(pad.page()), "no page change under a finger");
        pad.up(1);
        check(key(pad, "ZR") == null && !hasDpad(pad) && stick(pad, 1) == null && stick(pad, 0) != null, "after lift: page two");
        TouchPad.Control r = key(pad, "R");
        // F01 projection: centre (0.9 * 1000, 0.3 * 500), size in short-side units 0.16 * 500 x 0.08 * 500.
        check(Math.abs(r.x - 900) < 1e-3 && Math.abs(r.y - 150) < 1e-3 && Math.abs(r.halfWidth - 40) < 1e-3
                && Math.abs(r.halfHeight - 20) < 1e-3, "page two moves R to its own frame");
        check(Math.abs(pad.layoutModel().button("R").x - 0.9) > 0.01, "the player's layout itself is not changed by a page");
        pad.layout(0, 0, 1000, 500);
        check(key(pad, "ZR") == null, "relayout keeps the page");
        check(pad.setPage(null) && key(pad, "ZR") != null && key(pad, "L") != null, "no page: everything as declared");
    }

    private static void continuousStickSurvivesPageSwitch(String reference) {
        String b = "{\"minPressMs\":36,\"sticks\":{\"left\":{\"floating\":true,\"fullTilt\":true},"
                + "\"right\":{\"pulseMs\":140,\"swipeArea\":[0.5,0,1,1]}},"
                + "\"pages\":[{\"id\":\"combat\",\"hide\":[\"L\"]},"
                + "{\"id\":\"menu\",\"hide\":[\"ZR\",\"right\",\"UP\",\"DOWN\",\"LEFT\",\"RIGHT\"],"
                + "\"sticks\":{\"left\":{\"floating\":true}}}]}";
        now = 1_000 * MS;
        TouchPad pad = pad(reference, b);
        check(pad.setPage("menu") && key(pad, "ZR") == null, "start on menu page");

        // Continuous floating left stick held while autoPage switches menu -> combat: must switch immediately and keep walking.
        pad.down(1, 150, 260);
        TouchPad.Control leftBefore = stick(pad, 0);
        float r = leftBefore.radius;
        pad.move(1, 150 + r * 0.3f, 260);   // 30 % right on menu (proportional, no fullTilt)
        int menuX = pad.leftX();
        check(menuX > 5000 && menuX < 20000, "menu page left stick is proportional before switch");
        check(pad.setPage("combat"), "held continuous left stick does not block menu -> combat switch");
        check(key(pad, "ZR") != null && key(pad, "L") == null, "combat buttons appeared immediately while walking");
        TouchPad.Control leftAfter = stick(pad, 0);
        check(leftAfter != null && leftAfter.pressed && Math.abs(leftAfter.x - 150) < 1e-3 && Math.abs(leftAfter.y - 260) < 1e-3,
                "floating stick anchor preserved across page switch");
        check(pad.leftX() == 32767 && pad.leftY() == 0, "combat page fullTilt applies seamlessly to preserved stick");
        pad.move(1, 150, 260 - r * 0.4f);   // continue moving up with same pointer
        check(pad.leftX() == 0 && pad.leftY() == 32767, "subsequent move tracks preserved stick uninterrupted");

        // Negative control 1: holding a button alongside the left stick still defers the page switch until button lift.
        TouchPad.Control a = key(pad, "A");
        pad.down(2, a.x, a.y);
        check(!pad.setPage("menu") && key(pad, "ZR") != null && "menu".equals(pad.page()),
                "button held alongside left stick defers page switch");
        pad.up(2);   // lift button while left stick (pointer 1) stays down
        check(key(pad, "ZR") == null && stick(pad, 0) != null && stick(pad, 0).pressed && pad.leftY() > 8000,
                "lifting button applies pending page immediately without dropping held left stick");
        pad.up(1);
        TouchPad.Control leftReleased = stick(pad, 0);
        check(leftReleased != null && !leftReleased.pressed && Math.abs(leftReleased.x - leftReleased.homeX) < 1e-3,
                "releasing preserved floating stick returns it to home");

        // Negative control 2: holding a stick hidden on the target page (right stick -> menu) still defers until lift.
        check(pad.setPage("combat"), "back to combat");
        TouchPad.Control right = stick(pad, 1);
        pad.down(3, right.x, right.y);
        check(!pad.setPage("menu") && stick(pad, 1) != null, "hidden pulse stick still defers page switch");
        pad.up(3);
        check(stick(pad, 1) == null && key(pad, "ZR") == null, "lifting hidden stick applies pending menu page");

        // minPressMs preservation: tapping PLUS and switching pages immediately on release does not clip the 36 ms hold.
        check(pad.setPage("combat"), "back to combat for minPressMs test");
        now = 2_000 * MS;
        TouchPad.Control plus = key(pad, "PLUS");
        int plusBit = 1 << TouchPad.buttonBit("PLUS");
        pad.down(4, plus.x, plus.y);
        check((pad.rawButtons() & plusBit) != 0 && (pad.buttons() & plusBit) != 0, "PLUS pressed");
        now += 10 * MS;
        pad.up(4);
        check((pad.rawButtons() & plusBit) == 0 && (pad.buttons() & plusBit) != 0, "PLUS released early: minPressMs holds it");
        check(pad.setPage("menu"), "immediate combat -> menu switch on PLUS release");
        check((pad.buttons() & plusBit) != 0, "page switch preserves active minPressMs hold");
        now += 30 * MS;
        pad.tick();
        check((pad.buttons() & plusBit) == 0, "minPressMs hold expires on schedule after page switch");
    }

    /** One strip of n tiles of size t, every pixel of tile i = rgb[i]. */
    private static ByteBuffer strip(int n, int t, int[][] rgb) {
        ByteBuffer b = ByteBuffer.allocate(n * t * t * 4);
        for (int y = 0; y < t; y++)
            for (int x = 0; x < n * t; x++) {
                int[] c = rgb[x / t];
                int at = (y * n * t + x) * 4;
                b.put(at, (byte) c[0]); b.put(at + 1, (byte) c[1]); b.put(at + 2, (byte) c[2]); b.put(at + 3, (byte) 255);
            }
        return b;
    }

    private static void hudRules() {
        Map<String, Integer> regions = new HashMap<>();
        regions.put("life", 0); regions.put("dark", 1);
        int[][] colors = {{164, 11, 10}, {4, 4, 4}};
        HudRule.Frame f = new HudRule.Frame(strip(2, 16, colors), 2, 16);
        String crimson = "\"pixel\":{\"r\":[111,255],\"rg\":[71,255],\"rb\":[71,255]}";
        check(HudRule.measure(f, 0, "match", null) == 0, "match without pixel counts nothing");
        check(HudRule.parse(Json.parseStrict("{\"region\":\"life\",\"metric\":\"match\"," + crimson + ",\"min\":0.99}"), regions).test(f),
                "crimson tile: every sample matches");
        check(!HudRule.parse(Json.parseStrict("{\"region\":\"dark\",\"metric\":\"match\"," + crimson + ",\"min\":0.01}"), regions).test(f),
                "dark tile: no sample matches");
        // luma(164, 11, 10) = (164*77 + 11*150 + 10*29) >> 8 = (12628 + 1650 + 290) >> 8 = 56
        check(HudRule.measure(f, 0, "lumaMean", null) == 56 && HudRule.measure(f, 0, "lumaP95", null) == 56
                && HudRule.measure(f, 0, "lumaStd", null) == 0 && HudRule.measure(f, 0, "edgeMean", null) == 0, "flat tile statistics");
        check(HudRule.measure(f, 1, "lumaMean", null) == 4, "luma(4,4,4) = 4");
        // Checkerboard of 0 / 255 in 2-pixel cells on a 32 px tile: step 2, neighbours 2 px away always differ by 255 twice.
        int t = 32;
        ByteBuffer b = ByteBuffer.allocate(t * t * 4);
        for (int y = 0; y < t; y++) for (int x = 0; x < t; x++) {
            int v = ((x / 2 + y / 2) % 2 == 0) ? 255 : 0, at = (y * t + x) * 4;
            b.put(at, (byte) v); b.put(at + 1, (byte) v); b.put(at + 2, (byte) v);
        }
        HudRule.Frame checker = new HudRule.Frame(b, 1, t);
        check(HudRule.measure(checker, 0, "edgeMean", null) == 510, "checkerboard: every edge sample is 255 + 255");
        check(Math.abs(HudRule.measure(checker, 0, "lumaStd", null) - 127.5) < 1e-9, "checkerboard: half 0, half 255 -> std 127.5");
        Map<String, Integer> one = new HashMap<>(); one.put("t", 0);
        HudRule.Node composite = HudRule.parse(Json.parseStrict("{\"all\":[{\"region\":\"t\",\"metric\":\"lumaMean\",\"min\":100},"
                + "{\"not\":{\"region\":\"t\",\"metric\":\"lumaStd\",\"max\":10}},"
                + "{\"any\":[{\"region\":\"t\",\"metric\":\"lumaP95\",\"max\":10},{\"region\":\"t\",\"metric\":\"lumaP95\",\"min\":250}]}]}"), one);
        check(composite.test(checker), "all / not / any combine");
    }

    private static void pageState() {
        TouchBehavior b = TouchBehavior.parse(Json.parseStrict("{\"pages\":[{\"id\":\"fight\"},{\"id\":\"menu\"}],"
                + "\"autoPage\":{\"page\":\"fight\",\"otherwise\":\"menu\",\"enter\":2,\"leave\":3,"
                + "\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1}},"
                + "\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0,0,1,1]}}]}}"));
        TouchBehavior.PageState s = new TouchBehavior.PageState(b);
        check(s.auto() && s.page().equals("menu"), "auto starts on the otherwise page");
        check(!s.sample(true) && s.page().equals("menu"), "one positive sample is not enough");
        check(s.sample(true) && s.page().equals("fight"), "two positive samples switch");
        check(!s.sample(false) && !s.sample(false) && s.page().equals("fight"), "two negative of three: stay");
        check(s.sample(false) && s.page().equals("menu"), "third negative: back");
        check(s.cycle().equals("fight") && !s.auto(), "menu: lock the first page");
        check(!s.sample(true) && !s.sample(true) && s.page().equals("fight"), "locked: samples do not move it");
        check(s.cycle().equals("menu") && !s.auto(), "menu: lock the second page");
        check(s.cycle().equals("fight") && s.auto(), "menu: back to auto, which followed the samples meanwhile");
        TouchBehavior noAuto = TouchBehavior.parse(Json.parseStrict("{\"pages\":[{\"id\":\"a\"},{\"id\":\"b\"}]}"));
        TouchBehavior.PageState n = new TouchBehavior.PageState(noAuto);
        check(!n.auto() && n.page().equals("a") && n.cycle().equals("b") && n.cycle().equals("a"), "without autoPage: pages only cycle");
    }

    private static void optimisticAutoPage() {
        TouchBehavior b = TouchBehavior.parse(Json.parseStrict("{\"pages\":[{\"id\":\"combat\"},{\"id\":\"menu\"}],"
                + "\"hud\":{\"regionSets\":[{\"regions\":{\"h\":[0,0,1,1]}}]},"
                + "\"autoPage\":{\"page\":\"combat\",\"otherwise\":\"menu\",\"enter\":2,\"leave\":2,"
                + "\"leaveKeys\":[\"PLUS\",\"MINUS\",\"DOWN\"],\"enterKeys\":[\"B\",\"PLUS\"],\"leaveGuardMs\":420,"
                + "\"when\":{\"region\":\"h\",\"metric\":\"lumaMean\",\"min\":1}}}"));
        now = 10_000 * MS;
        TouchBehavior.PageState s = new TouchBehavior.PageState(b);
        s.setClock(() -> now);
        check(s.sample(true) == false && s.sample(true) && s.page().equals("combat"), "enter combat via 2 positive samples");

        int plusBit = 1 << TouchPad.buttonBit("PLUS");
        int bBit = 1 << TouchPad.buttonBit("B");
        int aBit = 1 << TouchPad.buttonBit("A");
        // Unrelated key does not leave combat.
        check(!s.onKeysReleased(aBit) && s.page().equals("combat"), "unrelated key release keeps combat");
        // leaveKey switches combat -> menu in 0 ms and guards against stale combat HUD frames.
        check(s.onKeysReleased(plusBit) && s.page().equals("menu"), "leaveKey switches combat -> menu immediately");
        now += 50 * MS;
        check(!s.sample(true) && !s.sample(true) && s.page().equals("menu"), "stale positive frames ignored during leaveGuard");
        // Once a negative frame confirms the menu is drawn, the guard clears early.
        now += 50 * MS;
        check(!s.sample(false) && s.page().equals("menu"), "first non-HUD frame confirms menu and clears guard");
        now += 50 * MS;
        check(!s.sample(true) && s.sample(true) && s.page().equals("combat"), "return to combat succeeds immediately after confirmation");

        // False-trigger recovery: if no menu opened, guard expires after 420 ms and combat recovers.
        check(s.onKeysReleased(plusBit) && s.page().equals("menu"), "second leaveKey switch");
        now += 419 * MS;
        check(!s.sample(true) && s.page().equals("menu"), "still guarded at 419 ms");
        now += 2 * MS;
        check(!s.sample(true) && s.sample(true) && s.page().equals("combat"), "guard expires after 420 ms and combat recovers");

        // enterKey cancels an active leaveGuard early so quick open-and-close snaps back immediately.
        check(s.onKeysReleased(plusBit) && s.page().equals("menu"), "third leaveKey switch");
        now += 50 * MS;
        check(!s.onKeysReleased(bBit) && s.page().equals("menu"), "enterKey on menu clears guard without guessing page");
        check(!s.sample(true) && s.sample(true) && s.page().equals("combat"), "combat confirmed immediately after enterKey");

        // Negative control: locked page ignores onKeysReleased.
        check(s.cycle().equals("combat") && !s.auto(), "locked to combat");
        check(!s.onKeysReleased(plusBit) && s.page().equals("combat"), "locked page ignores leaveKeys");
    }

    private static void rejections() {
        rejects("{\"opacity\":80}", "unknown field");
        rejects("{\"opacityPercent\":101}", "opacity above 100");
        rejects("{\"sticks\":{\"left\":{\"tapPulse\":true}}}", "tapPulse without pulseMs");
        rejects("{\"sticks\":{\"right\":{\"swipeArea\":[0,0,1,1]}}}", "swipeArea without pulseMs");
        rejects("{\"sticks\":{\"right\":{\"pulseMs\":140,\"swipeArea\":[0.5,0,0.5,1]}}}", "empty swipeArea");
        rejects("{\"sticks\":{\"left\":{\"pulseMs\":140,\"fullTilt\":true}}}", "pulse and full tilt together");
        rejects("{\"sticks\":{\"middle\":{}}}", "unknown stick");
        rejects("{\"pages\":[{\"id\":\"a\",\"hide\":[\"UP\",\"DOWN\"]}]}", "half a D-pad hidden");
        rejects("{\"pages\":[{\"id\":\"a\",\"hide\":[\"Q\"]}]}", "hide of an unknown key");
        rejects("{\"pages\":[{\"id\":\"a\"},{\"id\":\"a\"}]}", "duplicate page");
        rejects("{\"pages\":[{\"id\":\"a\",\"buttons\":[{\"id\":\"A\",\"x\":0.5,\"y\":0.5,\"width\":0.5,\"height\":0.1,\"cornerRadius\":0}]}]}",
                "page button wider than F01 allows");
        rejects("{\"pages\":[{\"id\":\"a\"},{\"id\":\"b\"}],\"autoPage\":{\"page\":\"a\",\"otherwise\":\"b\","
                + "\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1}}}", "autoPage without hud");
        rejects("{\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0,0,1,1]}},{\"regions\":{\"y\":[0,0,1,1]}}]}}", "region sets disagree");
        rejects("{\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0.5,0,0.5,1]}}]}}", "empty region");
        rejects("{\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0,0,1,1]}}],\"icons\":{\"A\":{\"region\":\"y\"}}}}", "icon on an unknown region");
        rejects("{\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0,0,1,1]}}],\"icons\":{\"A\":{\"region\":\"x\","
                + "\"when\":{\"region\":\"x\",\"metric\":\"brightness\",\"min\":1}}}}}", "unknown metric");
        StringBuilder eleven = new StringBuilder("{\"hud\":{\"regionSets\":[{\"regions\":{");
        for (int i = 0; i < 11; i++) eleven.append(i == 0 ? "" : ",").append("\"r").append(i).append("\":[0,0,1,1]");
        rejects(eleven.append("}}]}}").toString(), "more than 10 regions (native maximum)");
        String minHud = "\"pages\":[{\"id\":\"a\"},{\"id\":\"b\"}],\"hud\":{\"regionSets\":[{\"regions\":{\"x\":[0,0,1,1]}}]},";
        rejects("{" + minHud + "\"autoPage\":{\"page\":\"a\",\"otherwise\":\"b\",\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1},"
                + "\"leaveKeys\":[\"Q\"]}}", "unknown key in leaveKeys");
        rejects("{" + minHud + "\"autoPage\":{\"page\":\"a\",\"otherwise\":\"b\",\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1},"
                + "\"enterKeys\":[\"Q\"]}}", "unknown key in enterKeys");
        rejects("{" + minHud + "\"autoPage\":{\"page\":\"a\",\"otherwise\":\"b\",\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1},"
                + "\"leaveGuardMs\":200}}", "leaveGuardMs without leaveKeys");
        rejects("{" + minHud + "\"autoPage\":{\"page\":\"a\",\"otherwise\":\"b\",\"when\":{\"region\":\"x\",\"metric\":\"lumaMean\",\"min\":1},"
                + "\"leaveKeys\":[\"PLUS\"],\"leaveGuardMs\":2500}}", "leaveGuardMs above 2000 ms");
    }

    private static void radialWheel(String reference) {
        rejects("{\"sticks\":{\"left\":{\"floating\":true,\"radialSectors\":14}}}", "radialSectors with floating");
        rejects("{\"sticks\":{\"left\":{\"pulseMs\":140,\"radialSectors\":6}}}", "radialSectors with pulseMs");
        rejects("{\"sticks\":{\"left\":{\"radialSectors\":1}}}", "radialSectors below 2");
        rejects("{\"sticks\":{\"left\":{\"radialSectors\":29}}}", "radialSectors above 28");
        rejects("{\"sticks\":{\"left\":{\"radialStartDeg\":90}}}", "radialStartDeg without radialSectors");

        long[] now = {1_000_000_000L};
        TouchPad p = pad(reference, "{\"sticks\":{\"left\":{\"radialSectors\":18,\"radialStartDeg\":180}}}");
        p.setClock(() -> now[0]);
        TouchPad.Control left = stick(p, 0);
        check(left.radialCount() == 18, "18-sector radial wheel initialized");
        float cx = left.x, cy = left.y, r = left.radius;

        // Center deadzone stays neutral
        p.down(1, cx + r * 0.05f, cy);
        check(p.leftX() == 0 && p.leftY() == 0 && !p.consumeRadialHapticTick(), "radial center deadzone neutral");
        p.up(1);

        // Direct tap at 9 o'clock (180 deg) -> exact (-32767, 0) + haptic tick
        p.down(1, cx - r * 0.7f, cy);
        check(p.leftX() == -32767 && Math.abs(p.leftY()) <= 1, "direct tap 180 deg snaps exact unit vector");
        check(p.consumeRadialHapticTick(), "initial tap fires radial haptic tick");

        // Move slightly past midpoint (10.5 deg -> inside 3 deg hysteresis): stays locked to 180 deg
        double slight = Math.toRadians(180.0 - 10.5);
        p.move(1, cx + (float) Math.cos(slight) * r * 0.7f, cy - (float) Math.sin(slight) * r * 0.7f);
        check(p.leftX() == -32767 && !p.consumeRadialHapticTick(), "18-sector hysteresis prevents boundary chatter");

        // Move clearly into neighbor sector (160 deg): snaps cleanly + fires haptic tick
        double nextAng = Math.toRadians(160.0);
        p.move(1, cx + (float) Math.cos(nextAng) * r * 0.7f, cy - (float) Math.sin(nextAng) * r * 0.7f);
        check(Math.abs(p.leftX() - Math.round(Math.cos(nextAng) * 32767)) <= 1
                && Math.abs(p.leftY() - Math.round(Math.sin(nextAng) * 32767)) <= 1,
                "crossing hysteresis snaps cleanly to 160 deg sector");
        check(p.consumeRadialHapticTick(), "sector transition fires haptic tick");

        // Quick-tap release (<120ms) holds exact sector for 70ms then releases
        now[0] += 40_000_000L;
        p.up(1);
        check(p.leftX() != 0 || p.leftY() != 0, "quick tap latches sector for 70ms");
        now[0] += 80_000_000L;
        p.tick();
        check(p.leftX() == 0 && p.leftY() == 0, "quick tap releases cleanly after 70ms");

        // Dynamic angles + multi-touch re-engagement across focus toggle while left thumb stays held
        float[] paragon4 = {
            (float) Math.toRadians(-135), (float) Math.toRadians(-45),
            (float) Math.toRadians(45), (float) Math.toRadians(135)
        };
        p.setRadialWheelAngles("left", paragon4, 2);
        check(left.radialCount() == 4 && left.radialActiveSector() == 2, "dynamic 4-sector ring syncs selected slot");
        p.down(2, cx + r * 0.6f, cy - r * 0.6f); // NE (+45 deg = slot 2)
        p.consumeRadialHapticTick();
        p.clearRadialWheelAngles("left");
        p.setRadialWheelAngles("left", paragon4, 2);
        p.move(2, cx - r * 0.6f, cy - r * 0.6f); // NW (+135 deg = slot 3)
        check(p.leftX() < -20000 && p.leftY() > 20000, "multi-touch re-engages fixed wheel center accurately");
        check(p.consumeRadialHapticTick(), "multi-touch re-engaged drag resumes haptic ticks");
        p.up(2);
    }
}
