package org.s2arm.android;

public final class GamepadStateTest {
    private static void check(boolean condition) {
        if (!condition) throw new AssertionError("Gamepad state mismatch");
    }
    // Android key codes are positional: BUTTON_A = bottom, B = right, X = left, Y = top on every pad.
    // MainActivity turns them into the Switch-position bits 1 / 0 / 3 / 2 (bottom = Switch B ...).
    private static final int[] BOTTOM_RIGHT_LEFT_TOP = {1, 0, 3, 2};
    private static final int A = 1, B = 2, X = 4, Y = 8;
    /** First input decides the player; a slot stays with its controller and is reused after it disconnects. */
    private static void padSlots() {
        PadSlots slots = new PadSlots();
        check(slots.find(7) == PadSlots.NONE && slots.occupied() == 0);
        check(slots.take(7) == 0 && slots.take(4) == 1 && slots.take(7) == 0 && slots.take(9) == 2 && slots.occupied() == 7);
        slots.remove(4);
        check(slots.find(9) == 2 && slots.occupied() == 5);
        check(slots.take(12) == 1);
        for (int id = 20; id < 25; id++) check(slots.take(id) == id - 17);
        check(slots.take(30) == PadSlots.NONE);
        slots.remove(30);
        check(slots.occupied() == 255);
        GamepadState drift = new GamepadState(), pad = new GamepadState();
        drift.motion(0.3f, 0, 0, 0, 0, 0, 0, 0, 0.15f);
        check(drift.leftX() != 0 && !drift.deliberate());
        drift.motion(0, 0, 0, 0.8f, 1, 0, 0, 0, 0.15f);
        check(drift.deliberate());
        pad.button(4, true); pad.copyMotion(drift);
        check(pad.buttons() == (1 << 4 | 1 << 14) && pad.rightY() == drift.rightY());
    }
    private static int press(GamepadState pad, int bit) {
        pad.button(bit, true);
        int result = pad.buttons();
        pad.button(bit, false);
        check(pad.buttons() == 0);
        return result;
    }
    private static void expect(GamepadState pad, int bottom, int right, int left, int top) {
        int[] want = {bottom, right, left, top};
        for (int i = 0; i < 4; i++) check(press(pad, BOTTOM_RIGHT_LEFT_TOP[i]) == want[i]);
    }

    /** padFace (pad.c s2a_pad_layout_parse / s2a_pad_abxy_order), worked out from where the buttons sit. */
    private static void faceLayout() {
        GamepadState pad = new GamepadState();
        // Xbox / PlayStation / unknown pads under auto: letters are Xbox's (A bottom, B right, X left, Y top; PS x bottom).
        expect(pad, A, B, X, Y);
        // Nintendo pads under auto: printed letters are Switch's (A right, B bottom, X top, Y left).
        pad.setNintendo(true);
        expect(pad, B, A, Y, X);
        // switch: Switch positions whatever the pad.
        pad.setMapping("switch");
        expect(pad, B, A, Y, X);
        pad.setNintendo(false);
        expect(pad, B, A, Y, X);
        // xbox: Xbox positions whatever the pad.
        pad.setMapping("xbox");
        expect(pad, A, B, X, Y);
        pad.setNintendo(true);
        expect(pad, A, B, X, Y);
        // Older Android values keep their meaning; a preset sets both groups (Mac switchPosition / xboxPosition):
        //   switch = other pads 0xb1, Nintendo pads 0xe4; xbox = other 0xe4, Nintendo 0xb1; auto = both 0xe4.
        pad.setMapping("position"); check(pad.faceMap(false) == 0xb1 && pad.faceMap(true) == 0xe4);
        pad.setMapping("label"); check(pad.faceMap(false) == 0xe4 && pad.faceMap(true) == 0xb1);
        pad.setMapping("auto"); check(pad.faceMap(false) == 0xe4 && pad.faceMap(true) == 0xe4);
        // Negative control: same pad, auto vs switch differ on a non-Nintendo pad (the test can see a wrong default).
        pad.setNintendo(false);
        check(press(pad, BOTTOM_RIGHT_LEFT_TOP[0]) == A);
        pad.setMapping("switch");
        check(press(pad, BOTTOM_RIGHT_LEFT_TOP[0]) == B);
        // Changing the pad kind while a face key is held must not leave a mapped bit stuck on release.
        pad.setMapping("auto");
        pad.button(1, true); check(pad.buttons() == A);
        pad.setNintendo(true); check(pad.buttons() == B);
        pad.button(1, false); check(pad.buttons() == 0);
        // Kind detection (pad.c s2a_pad_kind): Nintendo vendor id or name fragments, any case.
        check(GamepadState.nintendo(0x057e, "Wireless Gamepad"));
        check(GamepadState.nintendo(0x2dc8, "8BitDo Pro 2 for Nintendo Switch"));
        check(GamepadState.nintendo(0, "Joy-Con (L)"));
        check(GamepadState.nintendo(0, "JOYCON pair"));
        check(!GamepadState.nintendo(0x045e, "Xbox Wireless Controller"));
        check(!GamepadState.nintendo(0x054c, "DualSense Wireless Controller"));
        check(!GamepadState.nintendo(0x054c, null));
        for (String bad : new String[] {null, "", "Switch", "XBOX", "letter", "auto "}) check(GamepadState.parseFace(bad) == -1);
        check(GamepadState.faceName(GamepadState.parseFace("position")).equals("switch"));
        check(GamepadState.faceName(GamepadState.parseFace("label")).equals("xbox"));
        customLayout();
    }

    /**
     * #528 item 10: a custom layout is any permutation byte (runtime/include/s2a_pad_face.h), one per group, as Mac.
     * Expectations worked out by hand from where the buttons sit: 0x4e = Switch A from source 2, B from 3, X from 0, Y from 1.
     * Other pads' sources are the system A / B / X / Y (bottom / right / left / top); Nintendo pads' are the printed
     * A / B / X / Y (right / bottom / top / left).
     */
    private static void customLayout() {
        GamepadState pad = new GamepadState();
        pad.setNintendo(false);
        // Layout names follow the group of the pad in hand.
        check(pad.face() == GamepadState.FACE_AUTO);
        pad.setMapping("switch"); check(pad.face() == GamepadState.FACE_SWITCH);
        pad.setNintendo(true); check(pad.face() == GamepadState.FACE_AUTO);   // on a Nintendo pad Switch layout is its printed letters
        pad.setMapping("xbox"); check(pad.face() == GamepadState.FACE_XBOX);
        pad.setNintendo(false); check(pad.face() == GamepadState.FACE_AUTO);
        pad.setMapping("auto");
        // Other pads, 0x4e: bottom (system A, source 0) → X, right (B, 1) → Y, left (X, 2) → A, top (Y, 3) → B.
        pad.setFaceMap(false, 0x4e);
        check(pad.face() == GamepadState.FACE_CUSTOM);
        expect(pad, X, Y, A, B);
        // The Nintendo group keeps its own layout (printed letters).
        pad.setNintendo(true);
        expect(pad, B, A, Y, X);
        // Nintendo pads, 0x4e: right (A, 0) → X, bottom (B, 1) → Y, top (X, 2) → A, left (Y, 3) → B.
        pad.setFaceMap(true, 0x4e);
        expect(pad, Y, X, B, A);
        pad.setNintendo(false);
        expect(pad, X, Y, A, B);   // and setting the Nintendo group left the other one alone
        // Shoulders / sticks / hat / triggers are not touched by a face layout.
        for (int bit = 4; bit < 16; bit++) check(press(pad, bit) == 1 << bit);
        // Not a permutation: refused, layout unchanged.
        for (int bad : new int[]{0x00, 0xff, 0x100, -1, 0xe0}) {
            try { pad.setFaceMap(false, bad); throw new AssertionError("bad face map accepted: " + bad); }
            catch (IllegalArgumentException expected) { check(pad.faceMap(false) == 0x4e); }
        }
        // Changing the layout while a face key is held must not leave a mapped bit stuck on release.
        pad.button(1, true); check(pad.buttons() == X);   // bottom under 0x4e
        pad.setFaceMap(false, 0xe4); check(pad.buttons() == A);
        pad.button(1, false); check(pad.buttons() == 0);
        pad.setFaceMap(false, 0x4e); pad.button(1, true); pad.setNintendo(true); check(pad.buttons() == Y);
        pad.button(1, false); check(pad.buttons() == 0);
    }

    public static void main(String[] args) {
        padSlots();
        GamepadState pad = new GamepadState();
        check(pad.face() == GamepadState.FACE_AUTO);   // padFace default, as iOS / Mac
        pad.setMapping("switch");
        pad.button(0, true); pad.button(6, true);
        pad.motion(0.05f, -1f, 2f, Float.NaN, -1f, 1f, 1f, 0f, 0.15f);
        check(pad.leftX() == 0 && pad.leftY() == 32767);
        check(pad.rightX() == 32767 && pad.rightY() == 0);
        check(pad.buttons() == ((1 << 0) | (1 << 6) | (1 << 8) | (1 << 12) | (1 << 15)));
        // Releasing a key must not clear an independently held hat or trigger.
        pad.button(12, true); pad.button(12, false);
        check((pad.buttons() & (1 << 12)) != 0);
        pad.motion(0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0.15f);
        check(pad.buttons() == ((1 << 0) | (1 << 6)));
        pad.reset();
        check(pad.buttons() == 0 && pad.leftX() == 0 && pad.leftY() == 0
            && pad.rightX() == 0 && pad.rightY() == 0);

        // MainActivity passes Android A/B/X/Y as positional Npad bits 1/0/3/2.
        int[] faceBits = {1, 0, 3, 2};
        for (int bit : faceBits) {
            pad.button(bit, true); check(pad.buttons() == 1 << bit);
            pad.button(bit, false); check(pad.buttons() == 0);
        }
        pad.setMapping("label");
        for (int i = 0; i < faceBits.length; i++) {
            pad.button(faceBits[i], true); check(pad.buttons() == 1 << i);
            pad.button(faceBits[i], false); check(pad.buttons() == 0);
        }
        for (int bit = 4; bit < 16; bit++) {
            pad.button(bit, true); check(pad.buttons() == 1 << bit);
            pad.button(bit, false); check(pad.buttons() == 0);
        }
        pad.button(1, true); pad.button(3, true); pad.button(6, true);
        pad.motion(-1f, 1f, 1f, -1f, -1f, 0f, 0f, 1f, 0.15f);
        check(pad.buttons() == (1 | 4 | 64 | 512 | 4096));
        check(pad.leftX() == -32767 && pad.leftY() == -32767
            && pad.rightX() == 32767 && pad.rightY() == 32767);
        pad.setMapping("position");
        check(pad.buttons() == (2 | 8 | 64 | 512 | 4096));
        pad.setMapping("label");
        pad.button(1, false); pad.button(3, false);
        check(pad.buttons() == (64 | 512 | 4096));
        pad.reset();
        pad.button(1, true); check(pad.buttons() == 1); // focus reset retains mapping
        pad.setMapping("label"); check(pad.buttons() == 1); // repeated request retains held keys
        for (String invalid : new String[] {null, "", "labels", "LABEL", " label", "position "}) {
            try {
                pad.setMapping(invalid);
                throw new AssertionError("Invalid mapping accepted: " + invalid);
            } catch (IllegalArgumentException expected) {
                check(pad.buttons() == 1);
            }
        }
        pad.setMapping("position");
        pad.button(1, false); check(pad.buttons() == 0);
        faceLayout();
        System.out.println("Android gamepad: Npad mapping, padFace auto/switch/xbox, custom face layouts per group, axis direction, clamping, independent sources, reset passed");
    }
}
