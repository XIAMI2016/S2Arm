package org.s2arm.android;

/** Npad bit order and signed stick range, matching InputPump / s2a_vpad_read. */
final class GamepadState {
    /**
     * Face-button layout, same choice and values as iOS / Mac padFace (runtime/src/pad.c s2a_pad_layout_parse,
     * launchers/shared/game_settings.v1.json): auto follows the printed letters, switch puts Switch A on the right
     * button, xbox puts it on the bottom button. Android key codes are positional on every controller (AOSP key
     * layouts map a Nintendo pad's bottom "B" to BUTTON_A), so auto means Switch layout on Nintendo pads and Xbox
     * layout on everything else (Xbox, PlayStation where x confirms, unknown). Older Android values stay accepted:
     * position = switch, label = xbox.
     * #528 item 10: the layout is now a PadFace permutation byte (runtime/include/s2a_pad_face.h, the Mac custom
     * layout), one for Nintendo pads and one for every other pad, as Mac. auto / switch / xbox are presets of it
     * (setMapping sets both groups, as before); a custom layout is any other permutation (setFaceMap, one group).
     */
    static final int FACE_AUTO = PadFace.AUTO, FACE_SWITCH = PadFace.SWITCH, FACE_XBOX = PadFace.XBOX, FACE_CUSTOM = PadFace.CUSTOM;
    private int faceMap = PadFace.IDENTITY, faceMapNintendo = PadFace.IDENTITY;
    private boolean nintendo;
    private int keys;
    private int hat;
    private int triggers;
    private int lx, ly, rx, ry;

    /** Strict (intent extras): auto / switch / xbox, or the older position / label; anything else is -1. */
    static int parseFace(String mode) {
        if ("auto".equals(mode)) return FACE_AUTO;
        if ("switch".equals(mode) || "position".equals(mode)) return FACE_SWITCH;
        if ("xbox".equals(mode) || "label".equals(mode)) return FACE_XBOX;
        return -1;
    }
    static String faceName(int face) { return face == FACE_SWITCH ? "switch" : face == FACE_XBOX ? "xbox" : "auto"; }

    /** A preset for both groups (intent extra, older saved padFace). */
    void setMapping(String mode) {
        int parsed = parseFace(mode);
        if (parsed < 0) throw new IllegalArgumentException("s2arm.gamemap must be auto, switch or xbox (or position / label): " + mode);
        faceMap = PadFace.preset(parsed, false);
        faceMapNintendo = PadFace.preset(parsed, true);
    }

    /** One group's permutation (in-game layout menu, saved maps). */
    void setFaceMap(boolean forNintendo, int map) {
        if (!PadFace.valid(map)) throw new IllegalArgumentException("not a face-button permutation: " + map);
        if (forNintendo) faceMapNintendo = map; else faceMap = map;
    }
    int faceMap(boolean forNintendo) { return forNintendo ? faceMapNintendo : faceMap; }

    /** Layout name of the group of the pad now driving input: auto / switch / xbox / custom. */
    int face() { return PadFace.layoutOf(faceMap(nintendo), nintendo); }

    /** The controller now driving input is a Nintendo pad (decides which group's layout applies). */
    void setNintendo(boolean value) { nintendo = value; }
    boolean nintendo() { return nintendo; }

    /**
     * Same test as pad.c s2a_pad_kind for Nintendo: Nintendo's USB vendor id (also used by Switch-mode third-party
     * pads), or the name fragments Apple's category strings carry (any case).
     */
    static boolean nintendo(int vendorId, String name) {
        if (vendorId == 0x057e) return true;
        if (name == null) return false;
        String n = name.toLowerCase(java.util.Locale.ROOT);
        return n.contains("nintendo") || n.contains("switch") || n.contains("joy-con") || n.contains("joycon");
    }

    void button(int bit, boolean down) {
        if (down) keys |= 1 << bit;
        else keys &= ~(1 << bit);
    }

    private static int axis(float value, float deadzone) {
        if (!Float.isFinite(value) || Math.abs(value) <= deadzone) return 0;
        return Math.round(Math.max(-1f, Math.min(1f, value)) * 32767f);
    }

    void motion(float x, float y, float z, float rz, float hatX, float hatY,
                float leftTrigger, float rightTrigger, float deadzone) {
        lx = axis(x, deadzone); ly = axis(-y, deadzone);
        rx = axis(z, deadzone); ry = axis(-rz, deadzone);
        hat = (hatX < -0.5f ? 1 << 12 : hatX > 0.5f ? 1 << 14 : 0)
            | (hatY < -0.5f ? 1 << 13 : hatY > 0.5f ? 1 << 15 : 0);
        triggers = (leftTrigger > 0.5f ? 1 << 8 : 0)
            | (rightTrigger > 0.5f ? 1 << 9 : 0);
    }

    void copyMotion(GamepadState from) {
        lx = from.lx; ly = from.ly; rx = from.rx; ry = from.ry; hat = from.hat; triggers = from.triggers;
    }
    /** A D-pad or trigger press, or a stick past half: not drift. */
    boolean deliberate() {
        return (hat | triggers) != 0 || Math.max(Math.max(Math.abs(lx), Math.abs(ly)), Math.max(Math.abs(rx), Math.abs(ry))) > 16384;
    }

    void reset() { keys = hat = triggers = lx = ly = rx = ry = 0; }
    int buttons() {
        // Keep physical key state in positional order so changing modes while held cannot
        // leave the old mapped button stuck when its key-up event arrives.
        int mapped = (keys & ~15) | PadFace.apply(PadFace.sources(keys, nintendo), faceMap(nintendo));
        return mapped | hat | triggers;
    }
    int leftX() { return lx; }
    int leftY() { return ly; }
    int rightX() { return rx; }
    int rightY() { return ry; }
}

