// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

/** Pure model checks, runnable with Json.java and TouchLayout.java on a host JDK. */
public final class TouchAppearanceModelTest {
    private static int checks;
    private static void same(double expected, double actual) {
        checks++;
        if (Math.abs(expected - actual) > 1e-10)
            throw new AssertionError("expected " + expected + ", got " + actual);
    }
    private static TouchPad.Control control(TouchPad pad, String id) {
        for (TouchPad.Control c : pad.controls()) if (c.id.equals(id)) return c;
        throw new AssertionError("missing control " + id);
    }
    private static void padEdits() {
        TouchPad pad = new TouchPad();
        pad.layout(0, 0, 1920, 1080);
        for (String id : new String[] {"A", "DPAD", "left"}) {
            TouchPad.Control c = control(pad, id);
            pad.moveControl(c, c.x - 12, c.y - 10);
        }
        TouchLayout dragged = pad.editedLayout("mine", "Mine");
        TouchLayout resized = dragged.withButtonScale(1.25);
        pad.setLayout(resized);
        pad.layout(0, 0, 1920, 1080);
        TouchLayout saved = pad.editedLayout("mine", "Mine");
        for (TouchLayout.Button b : dragged.buttons) {
            same(b.x, saved.button(b.id).x); same(b.y, saved.button(b.id).y);
            same(b.width * 1.25, saved.button(b.id).width);
        }
        same(dragged.stick("left").activation.x, saved.stick("left").activation.x);
        same(dragged.stick("left").activation.y, saved.stick("left").activation.y);
        TouchPad.Control a = control(pad, "A");
        float px = a.x + a.halfWidth * 1.1f;
        checks++;
        if (!a.hit(px, a.y)) throw new AssertionError("resized hit region did not grow");
        pad.setLayout(dragged);
        pad.layout(0, 0, 1920, 1080);
        a = control(pad, "A");
        checks++;
        if (a.hit(px, a.y)) throw new AssertionError("unscaled hit region unexpectedly covers enlarged edge");
        pad.setLayout(saved);
        pad.layout(0, 0, 1080, 1920);
        // Portrait projection may clamp screen centres; saved normalized model must not drift.
        for (TouchLayout.Button b : saved.buttons) {
            same(b.width, pad.layoutModel().button(b.id).width);
            same(b.x, pad.layoutModel().button(b.id).x);
        }
    }
    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError(what);
    }
    private static TouchLayout read(String json) {
        return TouchLayout.read(json.getBytes(java.nio.charset.StandardCharsets.UTF_8));
    }
    private static void rejected(String json, String what) {
        checks++;
        try { read(json); } catch (IllegalArgumentException expected) { return; }
        throw new AssertionError("accepted " + what);
    }
    /** One key's own size / opacity / hidden (F01 "keyStyles", shared with iOS): 1920x1080, so short side 1080. */
    private static void keyStyles() {
        TouchPad pad = new TouchPad();
        pad.layout(0, 0, 1920, 1080);
        float a = control(pad, "A").halfWidth, b = control(pad, "B").halfWidth, dpad = control(pad, "DPAD").radius, stick = control(pad, "left").radius;
        float ax = control(pad, "A").x, ay = control(pad, "A").y, xx = control(pad, "X").x, xy = control(pad, "X").y;
        TouchLayout edited = pad.editedLayout("mine", "Mine")
                .withKeyStyle(new TouchLayout.KeyStyle(2, 0.5, false), "A")
                .withKeyStyle(new TouchLayout.KeyStyle(1, 1, true), "X")
                .withKeyStyle(new TouchLayout.KeyStyle(1.5, 1, false), "UP", "DOWN", "LEFT", "RIGHT");
        // A file round trip keeps the styles; the geometry itself is untouched.
        TouchLayout saved = TouchLayout.read(edited.jsonBytes());
        same(edited.button("A").width, pad.editedLayout("mine", "Mine").button("A").width);
        pad.setLayout(saved);
        pad.layout(0, 0, 1920, 1080);
        same(a * 2, control(pad, "A").halfWidth); same(0.5, control(pad, "A").opacity);
        same(ax, control(pad, "A").x); same(ay, control(pad, "A").y);
        same(b, control(pad, "B").halfWidth); same(1, control(pad, "B").opacity);
        same(dpad * 1.5f, control(pad, "DPAD").radius); same(stick, control(pad, "left").radius);
        pad.down(1, ax + a * 1.8f, ay);
        check(pad.buttons() == 1, "enlarged A is not pressed at its new edge");
        pad.up(1);
        // Hidden: gone in play (its place presses nothing), back while editing.
        check(pad.control("X") == null, "hidden key still laid out");
        pad.down(1, xx, xy);
        check(pad.buttons() == 0, "hidden X can be pressed");
        pad.up(1);
        pad.setEditing(true);
        pad.layout(0, 0, 1920, 1080);
        check(pad.control("X") != null && pad.control("X").hidden, "hidden key cannot be picked in the editor");
        // Saving a drag, the overall resize and an import rename all keep the styles.
        pad.moveControl(control(pad, "A"), ax - 30, ay);
        TouchLayout again = pad.editedLayout("mine", "Mine").withButtonScale(1.1).copyAs("other", "Other");
        check(again.styles.key("X").hidden && again.styles.key("A").scale == 2, "an edit dropped the key styles");
        // Reset puts the file back to plain F01, byte for byte what an older build reads.
        TouchLayout plain = saved;
        for (String id : new String[] {"A", "X", "UP", "DOWN", "LEFT", "RIGHT"}) plain = plain.withKeyStyle(TouchLayout.KeyStyle.PLAIN, id);
        check(!new String(plain.jsonBytes(), java.nio.charset.StandardCharsets.UTF_8).contains("keyStyles"), "reset keeps an empty keyStyles");
        // The object iOS writes (vpad_layout.m keyStyleSnapshot): overall size / opacity multiply, colour theme survives.
        String base = new String(plain.jsonBytes(), java.nio.charset.StandardCharsets.UTF_8);
        String open = base.substring(0, base.length() - 1) + ",\"keyStyles\":";
        TouchLayout ios = read(open + "{\"theme\":2,\"globalScale\":1.5,\"globalOpacity\":0.5,\"keys\":{\"A\":{\"scale\":2,\"opacity\":0.5,\"hidden\":false},"
                + "\"UP\":{\"scale\":1,\"opacity\":1,\"hidden\":true}}}}");
        pad = new TouchPad();
        pad.setLayout(ios);
        pad.layout(0, 0, 1920, 1080);
        same(a * 3, control(pad, "A").halfWidth); same(0.25, control(pad, "A").opacity);
        same(stick * 1.5f, control(pad, "left").radius); same(0.5, control(pad, "left").opacity);
        check(pad.control("DPAD") != null, "one hidden direction hid the whole D-pad");
        check(TouchLayout.read(ios.jsonBytes()).styles.theme == 2, "iOS colour theme lost");
        String key = "{\"theme\":0,\"globalScale\":1,\"globalOpacity\":1,\"keys\":{\"A\":{\"scale\":%s,\"opacity\":%s,\"hidden\":%s}}}}";
        rejected(open + String.format(key, "4.1", "1", "false"), "a size above 4");
        rejected(open + String.format(key, "0.5", "1", "false"), "a size below 0.6");
        rejected(open + String.format(key, "1", "0.1", "false"), "an opacity below 0.2");
        rejected(open + String.format(key, "1", "1", "0"), "a hidden flag that is a number");
        rejected(open + "{\"theme\":0,\"keys\":{}}}", "missing overall values");
        rejected(open + String.format(key.replace("\"A\"", "\"HOME\""), "1", "1", "false"), "an unknown key");
    }
    public static void main(String[] args) {
        keyStyles();
        TouchLayout original = TouchLayout.androidDefault(1920, 1080);
        TouchLayout scaled = original.withButtonScale(1.25);
        for (TouchLayout.Button b : original.buttons) {
            TouchLayout.Button out = scaled.button(b.id);
            same(b.x, out.x); same(b.y, out.y);
            same(b.width * 1.25, out.width); same(b.height * 1.25, out.height);
            same(b.cornerRadius * 1.25, out.cornerRadius);
        }
        for (TouchLayout.Stick stick : original.sticks) {
            TouchLayout.Stick out = scaled.stick(stick.id);
            same(stick.radius, out.radius);
            same(stick.activation.x, out.activation.x); same(stick.activation.y, out.activation.y);
            same(stick.activation.width, out.activation.width); same(stick.activation.height, out.activation.height);
        }
        TouchLayout roundTrip = TouchLayout.read(scaled.jsonBytes());
        for (TouchLayout.Button b : scaled.buttons) {
            same(b.width, roundTrip.button(b.id).width);
            same(b.height, roundTrip.button(b.id).height);
            same(b.cornerRadius, roundTrip.button(b.id).cornerRadius);
        }
        TouchLayout saturated = original;
        for (int i = 0; i < 100; i++) saturated = saturated.withButtonScale(.9);
        for (int i = 0; i < 100; i++) saturated = saturated.withButtonScale(1.0 / .9);
        for (TouchLayout.Button b : saturated.buttons) {
            if (b.width < .04 || b.width > .4 || b.height < .04 || b.height > .4)
                throw new AssertionError("saturation escaped legal bounds");
            checks++;
        }
        original.withButtonScale(Double.MIN_VALUE);
        TouchLayout roundoff = original;
        for (TouchLayout.Button b : original.buttons)
            roundoff = roundoff.withButton(b.id, b.x, b.y, .14566843023791312,
                .14566843023791312, .05);
        same(.04, roundoff.withButtonScale(.01).button("A").width);
        for (TouchLayout.Button b : original.buttons)
            roundoff = roundoff.withButton(b.id, b.x, b.y, .35367664391787657,
                .35367664391787657, .05);
        same(.4, roundoff.withButtonScale(10).button("A").width);
        TouchLayout wide = original.withButton("A", .2, .3, .4, .04, .02);
        // One button at both legal bounds prevents global scaling in either direction.
        same(.4, wide.withButtonScale(2).button("A").width);
        same(.04, wide.withButtonScale(.5).button("A").height);
        same(.11, original.button("A").width); // original model remains immutable
        for (double factor : new double[] {0, -1, Double.NaN, Double.POSITIVE_INFINITY}) {
            boolean rejected = false;
            try { original.withButtonScale(factor); }
            catch (IllegalArgumentException expected) { rejected = true; }
            checks++;
            if (!rejected) throw new AssertionError("invalid factor accepted: " + factor);
        }
        padEdits();
        System.out.println("PASS: " + checks + " model assertions");
    }
}
