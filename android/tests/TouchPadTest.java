package org.s2arm.android;

import java.util.ArrayList;
import java.util.List;

/** Plain Java checks for the on-screen pad (no Android runtime). */
public final class TouchPadTest {
    private static int failures;

    private static void check(boolean ok, String what) {
        if (!ok) { System.err.println("FAILED: " + what); failures++; }
    }

    /** Control at {x, y, radius} within a thousandth of a pixel. */
    private static boolean near(TouchPad.Control c, float[] want) {
        return Math.abs(c.x - want[0]) < 1e-3 && Math.abs(c.y - want[1]) < 1e-3 && Math.abs(c.radius - want[2]) < 1e-3;
    }

    private static TouchPad.Control find(TouchPad pad, int kind, String label, int bit) {
        for (TouchPad.Control c : pad.controls())
            if (c.kind == kind && (kind == TouchPad.BUTTON ? c.label.equals(label) : c.bit == bit)) return c;
        throw new AssertionError(label);
    }

    /** The pre-F01 TouchPad table, kept here as the reference the built-in layout must reproduce. */
    private static float[] historical(TouchPad.Control c, float left, float top, float width, float height) {
        float bw = width, bh = height, by = top;
        if (height > width) { bh = width * 0.56f; by = top + height - bh; }
        float u = Math.min(bw, bh) / 10f, rx, ry, r;
        switch (c.kind == TouchPad.BUTTON ? c.label : c.kind == TouchPad.DPAD ? "DPAD" : c.bit == 0 ? "LSTICK" : "RSTICK") {
            case "LSTICK": rx = 0.13f; ry = 0.56f; r = 1.45f; break;
            case "RSTICK": rx = 0.73f; ry = 0.80f; r = 1.20f; break;
            case "DPAD":   rx = 0.27f; ry = 0.82f; r = 1.20f; break;
            case "A":      rx = 0.93f; ry = 0.56f; r = 0.55f; break;
            case "B":      rx = 0.87f; ry = 0.56f + 1.15f * u / bh; r = 0.55f; break;
            case "X":      rx = 0.87f; ry = 0.56f - 1.15f * u / bh; r = 0.55f; break;
            case "Y":      rx = 0.81f; ry = 0.56f; r = 0.55f; break;
            case "LS":     rx = 0.13f + 1.9f * u / bw; ry = 0.56f - 1.3f * u / bh; r = 0.38f; break;
            case "RS":     rx = 0.73f - 1.7f * u / bw; ry = 0.80f - 1.1f * u / bh; r = 0.38f; break;
            case "L":      rx = 0.17f; ry = 0.15f; r = 0.50f; break;
            case "ZL":     rx = 0.07f; ry = 0.15f; r = 0.50f; break;
            case "R":      rx = 0.83f; ry = 0.15f; r = 0.50f; break;
            case "ZR":     rx = 0.93f; ry = 0.15f; r = 0.50f; break;
            case "+":      rx = 0.58f; ry = 0.12f; r = 0.40f; break;
            default:       rx = 0.42f; ry = 0.12f; r = 0.40f; break;   // minus
        }
        return new float[] {left + rx * bw, by + ry * bh, r * u};
    }

    private static void layoutTrace() {
        TouchPad late = new TouchPad();
        List<String> lines = new ArrayList<>();
        late.layout(0, 0, 2400, 1080);
        check(lines.isEmpty(), "trace off is silent");
        late.setLayoutTrace(lines::add);
        check(lines.size() == 1, "layout before enable: one immediate snapshot");
        if (!lines.isEmpty()) {
            String line = lines.get(0);
            check(line.startsWith("touchpad layout: LSTICK=(312,605,r157) RSTICK=(1752,864,r130) DPAD=")
                    && line.split("=\\(").length - 1 == 15 && line.endsWith(" generation=1"),
                    "complete snapshot preserves the layout log format and includes its generation");
        }
        late.setLayoutTrace(lines::add);
        late.down(1, 2232, 605);
        check(late.buttons() == 1, "trace leaves input unchanged");
        late.up(1);
        check(lines.size() == 1, "repeat enable does not print a snapshot");

        late.setLayoutTrace(null);
        late.layout(0, 0, 1600, 1200);
        check(lines.size() == 1, "relayout while trace is off is silent");
        late.setLayoutTrace(lines::add);
        check(lines.size() == 2 && lines.get(1).contains("RSTICK=(1168,960,r144)")
                && lines.get(1).endsWith(" generation=2"), "re-enable: one current snapshot");
        late.setLayoutTrace(null);
        late.setLayoutTrace(lines::add);
        check(lines.size() == 3 && lines.get(2).equals(lines.get(1)), "reopen trace requests the current generation");

        TouchPad early = new TouchPad();
        lines.clear();
        early.setLayoutTrace(lines::add);
        check(lines.isEmpty(), "enable before layout: no empty snapshot");
        early.layout(0, 0, 2400, 1080);
        check(lines.size() == 1 && lines.get(0).endsWith(" generation=1"),
                "enable before layout: first generation is published once");
        early.layout(0, 0, 1600, 1200);
        check(lines.size() == 2 && lines.get(1).contains("RSTICK=(1168,960,r144)")
                && lines.get(1).endsWith(" generation=2"), "relayout: one snapshot with current geometry");
    }

    private static void startupLayoutLogLoss() {
        TouchPad pad = new TouchPad();
        List<String> lines = new ArrayList<>();
        pad.setLayoutTrace(lines::add);
        pad.traceInput(true);
        check(lines.isEmpty(), "input before layout does not emit an empty snapshot");
        pad.layout(0, 0, 2400, 1080);
        check(lines.size() == 1, "startup snapshot logged");
        String startup = lines.isEmpty() ? "" : lines.get(0);

        // The collector misses startup logs but starts receiving before the user moves a stick.
        lines.clear();
        pad.traceInput(false);
        check(lines.isEmpty(), "neutral input does not replay or consume the snapshot");
        pad.traceInput(true);
        check(lines.equals(List.of(startup)), "surviving first active input carries the full startup snapshot");
        pad.traceInput(true);
        pad.traceInput(false);
        check(lines.size() == 1, "later inputs do not replay the same layout");

        pad.layout(0, 0, 1600, 1200);
        pad.traceInput(true);
        check(lines.size() == 3 && lines.get(1).equals(lines.get(2))
                && lines.get(2).endsWith(" generation=2"), "first active input also replays the latest generation");
        pad.layout(0, 0, 2400, 1080);
        int beforeDisable = lines.size();
        pad.setLayoutTrace(null);
        pad.traceInput(true);
        check(lines.size() == beforeDisable, "disabling trace cancels the input replay");
        pad.setLayoutTrace(lines::add);
        pad.traceInput(true);
        check(lines.size() == beforeDisable + 2
                && lines.get(lines.size() - 1).endsWith(" generation=3"), "reopening trace arms the current layout");
    }

    public static void main(String[] args) throws Exception {
        layoutTrace();
        startupLayoutLogLoss();
        TouchPad pad = new TouchPad();
        pad.layout(0, 0, 2400, 1080);
        TouchPad.Control a = find(pad, TouchPad.BUTTON, "A", 0), b = find(pad, TouchPad.BUTTON, "B", 0);
        TouchPad.Control dpad = find(pad, TouchPad.DPAD, "", 0), left = find(pad, TouchPad.STICK, "", 0);

        // Every control inside the view, none overlapping another.
        for (TouchPad.Control c : pad.controls()) {
            check(c.x - c.radius >= 0 && c.x + c.radius <= 2400 && c.y - c.radius >= 0 && c.y + c.radius <= 1080, "inside " + c.label);
            for (TouchPad.Control o : pad.controls())
                if (o != c) check(Math.hypot(c.x - o.x, c.y - o.y) >= c.radius + o.radius, "no overlap " + c.label + "/" + o.label);
        }

        // A press, slide to B (a finger moves between face buttons), release.
        pad.down(1, a.x, a.y);
        check(pad.buttons() == 1, "A pressed");
        pad.move(1, b.x, b.y);
        check(pad.buttons() == 2, "slid to B");
        pad.up(1);
        check(pad.buttons() == 0, "released");

        // D-pad: centre is neutral, up-right presses two directions.
        pad.down(2, dpad.x, dpad.y);
        check(pad.buttons() == 0, "dpad dead zone");
        pad.move(2, dpad.x + dpad.radius * 0.6f, dpad.y - dpad.radius * 0.6f);
        check(pad.buttons() == ((1 << 13) | (1 << 14)), "dpad up-right");
        pad.move(2, dpad.x - dpad.radius * 0.8f, dpad.y);
        check(pad.buttons() == (1 << 12), "dpad left");
        pad.up(2);

        // Left stick: full right, full up (positive), clamped, dead zone; captured while it crosses buttons.
        pad.down(3, left.x, left.y);
        check(pad.leftX() == 0 && pad.leftY() == 0, "stick dead zone");
        pad.move(3, left.x + left.radius, left.y);
        check(pad.leftX() == 32767 && pad.leftY() == 0, "stick right");
        pad.move(3, left.x, left.y - 3 * left.radius);
        check(pad.leftX() == 0 && pad.leftY() == 32767, "stick up, clamped");
        pad.move(3, left.x + left.radius * 0.05f, left.y);
        check(pad.leftX() == 0, "stick small move stays in dead zone");

        // Second finger on A while the stick is held; the stick finger over A does not press it.
        pad.down(4, a.x, a.y);
        check(pad.buttons() == 1 && pad.leftX() == 0, "stick + A");
        pad.move(3, a.x, a.y);
        check(pad.leftX() == 32767 && pad.buttons() == 1, "stick finger keeps the stick");
        pad.cancel();
        check(pad.buttons() == 0 && pad.leftX() == 0 && !pad.active(), "cancel releases everything");

        // Portrait and insets: everything stays inside the area given.
        pad.layout(40, 100, 1080, 2276);
        for (TouchPad.Control c : pad.controls())
            check(c.x - c.radius >= 40 && c.x + c.radius <= 1120 && c.y - c.radius >= 100 && c.y + c.radius <= 2376, "portrait inside " + c.label);

        // The built-in layout now comes from F01 (TouchLayout.androidDefault): same discs as the old table.
        float[][] boxes = {{0, 0, 2400, 1080}, {0, 0, 1600, 1200}, {40, 100, 1080, 2276}, {0, 0, 2000, 1800}};
        for (float[] area : boxes) {
            pad.layout(area[0], area[1], area[2], area[3]);
            for (TouchPad.Control c : pad.controls()) {
                float[] old = historical(c, area[0], area[1], area[2], area[3]);
                check(Math.abs(c.x - old[0]) < 0.01f && Math.abs(c.y - old[1]) < 0.01f
                        && Math.abs(c.radius - old[2]) < 0.01f, "historical geometry " + c.id + " in " + area[2] + "x" + area[3]);
                if (c.kind == TouchPad.BUTTON)
                    check(c.halfWidth == c.halfHeight && Math.abs(c.corner - c.halfWidth) < 0.01f, "round key " + c.id);
            }
        }
        check(pad.controls().size() == 15, "two sticks, one D-pad, twelve keys");

        // A custom F01 layout (the iOS reference: rectangular shoulder keys, half-screen stick regions).
        TouchLayout reference = TouchLayout.read(java.nio.file.Files.readAllBytes(java.nio.file.Path.of(args[0])));
        pad.setLayout(reference);
        pad.layout(0, 0, 2400, 1080);
        check(pad.layoutModel() == reference && pad.controls().size() == 13, "custom layout without LS/RS");
        TouchPad.Control zl = find(pad, TouchPad.BUTTON, "ZL", 0);
        TouchLayout.Rect zf = reference.frameForButton("ZL", 0, 0, 2400, 1080);
        check(Math.abs(zl.halfWidth * 2 - zf.width) < 0.01f && Math.abs(zl.halfHeight * 2 - zf.height) < 0.01f, "rect key frame");
        pad.down(5, zl.x + zl.halfWidth - 1, zl.y);
        check(pad.buttons() == (1 << 8), "rect key end inside the frame presses ZL");
        pad.up(5);
        pad.down(5, zl.x, zl.y + zl.halfHeight * 2.5f);
        check((pad.buttons() & (1 << 8)) == 0, "below the rect key misses ZL");
        pad.up(5);
        TouchPad.Control ls = find(pad, TouchPad.STICK, "", 0);
        double[] lc = reference.stickCentre("left", 0, 0, 2400, 1080);
        check(Math.abs(ls.x - lc[0]) < 0.01f && Math.abs(ls.y - lc[1]) < 0.01f, "fixed stick at activation centre");
        TouchPad.Control d = find(pad, TouchPad.DPAD, "", 0);
        pad.down(6, d.x, d.y - d.radius * 0.8f);
        check(pad.buttons() == (1 << 13), "custom D-pad up");
        pad.up(6);
        pad.setLayout(null);
        pad.layout(0, 0, 2400, 1080);
        check(pad.layoutModel().identifier.equals("default") && pad.controls().size() == 15, "back to built-in");

        // Editor: drag a key, the D-pad and a stick; save; the saved layout lays out where they were dropped.
        pad.setLayout(null);
        pad.layout(0, 0, 2400, 1080);
        check(!pad.edited(), "fresh layout is not edited");
        TouchPad.Control ea = find(pad, TouchPad.BUTTON, "A", 0), ed = find(pad, TouchPad.DPAD, "", 0);
        TouchPad.Control er = find(pad, TouchPad.STICK, "", 1);
        check(pad.controlAt(ea.x, ea.y) == ea && pad.controlAt(er.x, er.y) == er, "editor pick");
        check(pad.controlAt(1200, 700) == null, "editor pick misses empty space");
        float dx = ed.x, dy = ed.y, rx0 = er.x, ry0 = er.y;
        pad.moveControl(ea, 1500, 400);
        pad.moveControl(ed, dx + 100, dy - 80);
        pad.moveControl(er, rx0 - 200, ry0 - 150);
        pad.moveControl(find(pad, TouchPad.BUTTON, "ZR", 0), 9999, -50);   // clamped into the box
        check(pad.edited() && pad.buttons() == 0, "drags change no input");
        TouchLayout mine = pad.editedLayout(TouchLayoutStore.MINE, "My layout");
        check(mine.identifier.equals("mine"), "saved as the player's layout");
        pad.setLayout(mine);
        pad.layout(0, 0, 2400, 1080);
        TouchPad.Control na = find(pad, TouchPad.BUTTON, "A", 0), nd = find(pad, TouchPad.DPAD, "", 0);
        TouchPad.Control nr = find(pad, TouchPad.STICK, "", 1), nz = find(pad, TouchPad.BUTTON, "ZR", 0);
        check(Math.abs(na.x - 1500) < 0.01f && Math.abs(na.y - 400) < 0.01f, "key lands where dropped");
        check(Math.abs(nd.x - (dx + 100)) < 0.01f && Math.abs(nd.y - (dy - 80)) < 0.01f
                && Math.abs(nd.radius - ed.radius) < 0.01f, "D-pad moves as one");
        check(Math.abs(nr.x - (rx0 - 200)) < 0.01f && Math.abs(nr.y - (ry0 - 150)) < 0.01f, "stick lands where dropped");
        check(nz.x + nz.halfWidth <= 2400.01f && nz.y - nz.halfHeight >= -0.01f, "clamped key drawn inside");
        TouchPad fresh = new TouchPad();
        fresh.layout(0, 0, 2400, 1080);
        TouchPad.Control nb = find(pad, TouchPad.BUTTON, "B", 0), fb = find(fresh, TouchPad.BUTTON, "B", 0);
        check(Math.abs(nb.x - fb.x) < 0.01f && Math.abs(nb.y - fb.y) < 0.01f, "undragged key kept");
        pad.down(7, na.x, na.y);
        check(pad.buttons() == 1, "moved A presses A");
        pad.up(7);
        // Dragging the right stick onto the left one is refused (F01 regions may not overlap), model untouched.
        TouchPad.Control nl = find(pad, TouchPad.STICK, "", 0);
        pad.moveControl(nr, nl.x, nl.y);
        boolean refused = false;
        try { pad.editedLayout(TouchLayoutStore.MINE, "x"); } catch (IllegalArgumentException expected) { refused = true; }
        check(refused && pad.layoutModel() == mine, "overlapping sticks refused");

        // Store: per game file, round trip, damaged file reported, reset back to built-in.
        java.nio.file.Path dir = java.nio.file.Files.createTempDirectory("s2a-touch-store");
        TouchLayoutStore store = new TouchLayoutStore(dir.toFile(), "0100abcdef000000");
        check(store.file().getName().equals("0100ABCDEF000000.json"), "per-game file name");
        check(new TouchLayoutStore(dir.toFile(), "../x").file().getName().equals("app.json"), "no path from title");
        check(store.load() == null, "nothing saved");
        store.save(mine);
        TouchLayout loaded = store.load();
        check(loaded != null && java.util.Arrays.equals(loaded.jsonBytes(), mine.jsonBytes()), "store round trip");
        check(!new java.io.File(dir.toFile(), "0100ABCDEF000000.json.tmp").exists(), "no temp file left");
        java.nio.file.Files.write(store.file().toPath(), "{".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        boolean damaged = false;
        try { store.load(); } catch (IllegalArgumentException expected) { damaged = true; }
        check(damaged, "damaged file reported");
        store.reset();
        check(store.load() == null && !store.file().exists(), "reset");
        store.reset();   // idempotent

        // Transfer expectations come from F01 and the literal iOS reference, not a second serializer.
        byte[] classic = java.nio.file.Files.readAllBytes(java.nio.file.Path.of(args[0]));
        TouchLayout exported = TouchLayout.read(store.exportBytes(TouchLayout.androidDefault(2400, 1080)));
        check(exported.identifier.matches("layout-[a-f0-9-]{36}"), "built-in export gets user identity");
        check(exported.button("A").x == 0.93 && exported.buttons.size() == 16, "built-in export geometry");
        check(!store.file().exists(), "export does not save a layout");
        store.importLayout(classic);
        check(store.load().identifier.equals("classic-reference") && store.load().button("A").x == 0.944,
                "iOS reference imports with original identity and geometry");
        check(TouchLayoutStore.exportFilename(classic).equals("classic-reference.json"), "export filename is id.json");
        byte[] transfer = store.exportBytes(TouchLayout.androidDefault(2400, 1080));
        check(TouchLayout.read(transfer).identifier.equals("classic-reference"), "saved export keeps identity");
        TouchLayoutStore other = new TouchLayoutStore(dir.toFile(), "0000000000000001");
        other.importLayout(transfer);
        check(other.load().button("A").x == 0.944 && other.load().buttons.size() == 14, "export import round trip");
        store.importLayout(transfer); // Android's single slot replaces even the same id.
        byte[] before = java.nio.file.Files.readAllBytes(store.file().toPath());
        String text = new String(classic, java.nio.charset.StandardCharsets.UTF_8);
        byte[] boundary = java.util.Arrays.copyOf(classic, 65536);
        java.util.Arrays.fill(boundary, classic.length, boundary.length, (byte) ' ');
        other.importLayout(boundary);
        check(other.load().identifier.equals("classic-reference"), "exactly 64 KiB accepted");
        check(java.util.Arrays.equals(boundary, TouchLayoutStore.readImport(new java.io.ByteArrayInputStream(boundary))),
                "stream accepts exact 64 KiB without truncation");
        java.io.ByteArrayInputStream huge = new java.io.ByteArrayInputStream(new byte[100000]);
        boolean capped = false;
        try { TouchLayoutStore.readImport(huge); } catch (IllegalArgumentException expected) { capped = true; }
        check(capped && huge.available() == 100000 - 65537, "stream stops after cap plus sentinel");
        byte[] badUtf8 = classic.clone();
        for (int i = 0; i < badUtf8.length; i++) {
            if (badUtf8[i] < 0) { badUtf8[i] = (byte) 0xff; break; }
        } // Malformed bytes inside a valid JSON string: replacement decoding would wrongly accept it.
        byte[][] rejected = {
            java.util.Arrays.copyOf(boundary, 65537),
            "{".getBytes(java.nio.charset.StandardCharsets.UTF_8),
            badUtf8,
            text.replace("0.944", "1.944").getBytes(java.nio.charset.StandardCharsets.UTF_8),
            text.replace("\"schemaVersion\": 1", "\"schemaVersion\": true").getBytes(java.nio.charset.StandardCharsets.UTF_8),
            (text + "false").getBytes(java.nio.charset.StandardCharsets.UTF_8)
        };
        for (int i = 0; i < rejected.length; i++) {
            boolean failed = false;
            try { store.importLayout(rejected[i]); } catch (IllegalArgumentException expected) {
                failed = true;
                if (i == 0) check(expected.getMessage().contains("64 KiB"), "oversize reason");
                if (i == 2) check(expected.getMessage().contains("UTF-8"), "UTF-8 reason");
            }
            check(failed, "invalid transfer rejected " + i);
            check(java.util.Arrays.equals(before, java.nio.file.Files.readAllBytes(store.file().toPath())),
                    "failed import preserves bytes " + i);
        }
        // 内置保留名不挡：换新名字照常导入，按键位置与原文件一致（玩家拿到的是同一份布局）
        for (String reserved : new String[] {"default", "touch"}) {
            TouchLayoutStore renamed = new TouchLayoutStore(dir.toFile(), "00000000000000" + (reserved.equals("default") ? "0A" : "0B"));
            TouchLayout got = renamed.importLayout(text.replace("classic-reference", reserved).getBytes(java.nio.charset.StandardCharsets.UTF_8));
            check(got.identifier.startsWith("layout-") && renamed.load() != null
                    && renamed.load().identifier.equals(got.identifier), "reserved identity " + reserved + " imported under a new name");
            check(java.util.Arrays.equals(got.copyAs("classic-reference", got.name).jsonBytes(),
                    TouchLayout.read(classic).copyAs("classic-reference", got.name).jsonBytes()), "renamed import keeps the layout " + reserved);
        }
        java.io.File blockedTemp = new java.io.File(dir.toFile(), store.file().getName() + ".tmp");
        check(blockedTemp.mkdir(), "simulate unavailable temporary output");
        boolean writeFailed = false;
        try { store.importLayout(exported.jsonBytes()); } catch (java.io.IOException expected) { writeFailed = true; }
        check(writeFailed && java.util.Arrays.equals(before, java.nio.file.Files.readAllBytes(store.file().toPath())),
                "I/O failure preserves previous file");
        check(blockedTemp.delete(), "remove simulated output failure");
        store.importLayout(exported.jsonBytes());
        check(store.load().button("A").x == 0.93, "valid transfer replaces previous geometry (negative control)");
        check(TouchLayout.read(store.exportBytes(reference)).button("A").x == 0.93,
                "export chooses saved file over supplied default");

        // Per-game preset (APK assets touch-layouts/TITLE.json). Expected geometry is PR #2625's phone
        // formula at 844 x 390 with k = 1: A at (W - 86, H - 86) r40, evade (right stick) at A + (-156, +24) r25,
        // floating left stick resting at (116, H - 108) r60. Short side 390, so pixels equal dp here.
        java.io.File assets = new java.io.File(args[1]);
        TouchLayoutStore.Presets fromAssets = path -> new java.io.FileInputStream(new java.io.File(assets, path));
        String presetTitle = "01001b300b9be000";   // lower case on purpose: the store keys by upper case
        TouchLayoutStore withPreset = new TouchLayoutStore(dir.toFile(), presetTitle, fromAssets);
        TouchLayout preset = withPreset.load();
        check(preset != null && preset.identifier.equals("preset-01001b300b9be000"), "title gets its preset");
        if (preset != null) {
            check(Math.abs(preset.button("A").x - 758.0 / 844) < 1e-12 && Math.abs(preset.button("A").y - 304.0 / 390) < 1e-12,
                    "preset A centre");
            TouchPad presetPad = new TouchPad();
            presetPad.setLayout(preset);
            presetPad.layout(0, 0, 844, 390);
            TouchPad.Control presetA = find(presetPad, TouchPad.BUTTON, "A", 0);
            check(Math.abs(presetA.x - 758) < 1e-3 && Math.abs(presetA.y - 304) < 1e-3 && Math.abs(presetA.radius - 40) < 1e-3,
                    "preset A on screen");
            TouchPad.Control evade = find(presetPad, TouchPad.STICK, null, 1);
            check(Math.abs(evade.x - 602) < 1e-3 && Math.abs(evade.y - 328) < 1e-3 && Math.abs(evade.radius - 25) < 1e-3,
                    "preset evade is the right stick");
            TouchPad.Control move = find(presetPad, TouchPad.STICK, null, 0);
            check(Math.abs(move.x - 116) < 1e-3 && Math.abs(move.y - 282) < 1e-3 && Math.abs(move.radius - 60) < 1e-3,
                    "preset left stick rest point");
            check(TouchLayout.read(withPreset.exportBytes(TouchLayout.androidDefault(2400, 1080))).identifier
                    .equals(preset.identifier), "export without a saved layout is the preset");
        }
        check(new TouchLayoutStore(dir.toFile(), "0100ABCDEF000001", fromAssets).load() == null, "other title keeps built-in");
        check(new TouchLayoutStore(dir.toFile(), null, fromAssets).load() == null, "app file has no preset");
        withPreset.save(mine);
        check(java.util.Arrays.equals(withPreset.load().jsonBytes(), mine.jsonBytes()), "saved layout wins over preset");
        withPreset.reset();
        check(withPreset.load() != null && withPreset.load().identifier.equals("preset-01001b300b9be000"),
                "reset returns to the preset");

        // Preset for 0100726014352000 (PR #2374 combat layout, D2Touch.layout at 844 x 390 dp, density 1, no insets):
        // A at (W - 78, H - 74) r40; the five skill keys on a 112 arc at 190/160/130/100/70 degrees r27;
        // the second-set key (ZL) on a 172 arc at 128 degrees r20; map / menu / labels (MINUS / PLUS / L) at
        // y 34 r22 from the right edge; run (LS) at (46, H - 214), swap (RS) at A + (-176, +30).
        // Belt columns 1-4 are LEFT / UP / DOWN / RIGHT: Android draws the four as one D-pad disc, so they sit as
        // a compact cross (offset 30, r22) centred over the game's belt cells (16:9 frame x 699..831 / 1280), 60 up.
        TouchLayout d2 = new TouchLayoutStore(dir.toFile(), "0100726014352000", fromAssets).loadPreset();
        check(d2 != null && d2.identifier.equals("preset-0100726014352000"), "0100726014352000 gets its preset");
        if (d2 != null) {
            TouchPad d2Pad = new TouchPad();
            d2Pad.setLayout(d2);
            d2Pad.layout(0, 0, 844, 390);
            float[][] d2Keys = {{766, 316, 40}, {766 - 112 * (float) Math.cos(Math.toRadians(10)), 316 + 112 * (float) Math.sin(Math.toRadians(10)), 27}};
            TouchPad.Control d2A = find(d2Pad, TouchPad.BUTTON, "A", 0), d2B = find(d2Pad, TouchPad.BUTTON, "B", 0);
            check(near(d2A, d2Keys[0]) && near(d2B, d2Keys[1]), "d2 preset A and first skill key");
            double d2T = Math.toRadians(128);
            check(near(find(d2Pad, TouchPad.BUTTON, "ZL", 0), new float[] {766 + 172 * (float) Math.cos(d2T), 316 - 172 * (float) Math.sin(d2T), 20}),
                    "d2 preset second-set key is ZL");
            check(near(find(d2Pad, TouchPad.BUTTON, "+", 0), new float[] {754, 34, 22})
                    && near(find(d2Pad, TouchPad.BUTTON, "\u2212", 0), new float[] {810, 34, 22})
                    && near(find(d2Pad, TouchPad.BUTTON, "LS", 0), new float[] {46, 176, 22})
                    && near(find(d2Pad, TouchPad.BUTTON, "RS", 0), new float[] {590, 346, 22}), "d2 preset menu / map / run / swap");
            float beltX = 75 + 1f / 3 + (699 + 831) / 2f / 1280 * (693 + 1f / 3);
            TouchPad.Control d2Belt = find(d2Pad, TouchPad.DPAD, null, 0);
            check(near(d2Belt, new float[] {beltX, 330, 52}), "d2 preset belt cross centre and reach");
            int[][] d2Cells = {{-30, 0, 1 << 12}, {0, -30, 1 << 13}, {0, 30, 1 << 15}, {30, 0, 1 << 14}};   // columns 1..4
            for (int i = 0; i < d2Cells.length; i++) {
                d2Pad.down(1, beltX + d2Cells[i][0], 330 + d2Cells[i][1]);
                check(d2Pad.buttons() == d2Cells[i][2], "d2 belt column " + (i + 1) + " is one direction");
                d2Pad.up(1);
            }
            check(near(find(d2Pad, TouchPad.STICK, null, 0), new float[] {120, 280, 64}), "d2 preset move stick rest point");
            check(near(find(d2Pad, TouchPad.STICK, null, 1), new float[] {590, 280, 25}), "d2 preset right stick");
        }
        // Every built-in preset: named by the upper-case title id, valid F01, identity preset-<title>.
        java.io.File[] presetFiles = new java.io.File(assets, TouchLayoutStore.PRESET_DIR).listFiles();
        check(presetFiles != null && presetFiles.length >= 2, "presets present");
        if (presetFiles != null) for (java.io.File presetFile : presetFiles) {
            String presetName = presetFile.getName().replaceFirst("\\.json$", "");
            check(presetName.matches("[0-9A-F]{16}"), "preset file name is an upper-case title id: " + presetFile.getName());
            TouchLayout d2Each = new TouchLayoutStore(dir.toFile(), presetName, fromAssets).loadPreset();
            check(d2Each != null && d2Each.identifier.equals("preset-" + presetName.toLowerCase(java.util.Locale.ROOT)), "preset identity: " + presetFile.getName());
        }
        if (failures > 0) System.exit(1);
        System.out.println("TouchPad: ok");
    }
}
