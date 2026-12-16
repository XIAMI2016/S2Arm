package org.s2arm.android;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.function.Consumer;

/**
 * On-screen gamepad state: layout and multi-touch tracking, no Android types (unit-tested).
 * Same Npad bits and signed stick range as GamepadState. A pointer that lands on a stick
 * keeps it until lifted; other pointers press whatever button or D-pad sector they are over,
 * so a finger can slide between face buttons as on a physical pad.
 * A game's preset may add TouchBehavior (floating / full-tilt / pulse sticks, minimum press time, pages);
 * without one every path below behaves as before.
 */
final class TouchPad {
    static final int BUTTON = 0, DPAD = 1, STICK = 2;
    static final float STICK_DEADZONE = 0.12f;
    static final float DPAD_DEADZONE = 0.25f;

    static final class Control {
        final int kind, bit;   // bit: Npad button (BUTTON); unused for DPAD; 0 = left, 1 = right (STICK)
        final String id, label; // id: F01 button id, "DPAD", or F01 stick id
        float x, y, radius;    // view pixels; radius = half the longer side of a BUTTON
        float homeX, homeY;    // centre from the layout (an editor drag moves x, y only)
        float halfWidth, halfHeight, corner;   // BUTTON: F01 frame (a round key has corner == half side)
        boolean pressed;       // drawing only
        float opacity = 1;     // drawing only: the key's own opacity times the layout's overall one
        boolean hidden;        // the player hid this key: present (and drawn faint) only while editing
        float knobX, knobY;    // STICK: deflection in [-1, 1], y down (drawing only)
        TouchBehavior.Stick feel = TouchBehavior.Stick.PLAIN;   // STICK: behaviour on the current page
        float areaLeft, areaTop, areaRight, areaBottom;   // STICK: activation region (floating capture)
        boolean fired;         // STICK with pulseMs: this touch already sent its pulse
        boolean swiping;       // STICK with swipeArea: grabbed from the empty area, not from the stick itself
        float swipeLeft, swipeTop, swipeRight, swipeBottom;   // STICK: swipe area (empty when not declared)
        float[] radialAngles;     // STICK radial wheel: polar angles (rad, +X right, +Y up); null if analog
        int radialSelected = -1;  // active hovered or synced sector index (-1 = none)
        int radialGameSelected = -1;
        long radialDownNs;        // touch-down timestamp for short-tap latch
        int radialCount() { return radialAngles != null ? radialAngles.length : 0; }
        float radialAngleRad(int i) { return (radialAngles != null && i >= 0 && i < radialAngles.length) ? radialAngles[i] : 0f; }
        int radialActiveSector() { return (pressed && radialSelected >= 0) ? radialSelected : radialGameSelected; }
        Control(int kind, int bit, String id, String label) {
            this.kind = kind; this.bit = bit; this.id = id; this.label = label;
        }
        /** Within the drawn shape grown by its slack: a disc for sticks and the D-pad, the rounded frame for keys. */
        boolean hit(float px, float py) {
            if (kind != BUTTON) {
                float slack = kind == STICK ? 1.25f : 1.2f;
                float dx = px - x, dy = py - y, r = radius * slack;
                return dx * dx + dy * dy <= r * r;
            }
            // Signed distance to the rounded rectangle; equals |p - c| - r for a round key.
            float qx = Math.abs(px - x) - (halfWidth - corner), qy = Math.abs(py - y) - (halfHeight - corner);
            float outside = (float) Math.hypot(Math.max(qx, 0), Math.max(qy, 0));
            float distance = outside + Math.min(Math.max(qx, qy), 0) - corner;
            return distance <= 0.15f * Math.min(halfWidth, halfHeight);
        }
    }

    private static final String[] DIRECTIONS = {"UP", "DOWN", "LEFT", "RIGHT"};

    private static final String[][] KEYS = {   // F01 id, label, Npad bit
        {"A", "A", "0"}, {"B", "B", "1"}, {"X", "X", "2"}, {"Y", "Y", "3"}, {"LS", "LS", "4"}, {"RS", "RS", "5"},
        {"L", "L", "6"}, {"R", "R", "7"}, {"ZL", "ZL", "8"}, {"ZR", "ZR", "9"}, {"PLUS", "+", "10"}, {"MINUS", "−", "11"}};

    /** Npad button bit (0..15) for an F01 key id, or -1 if unknown. */
    static int buttonBit(String id) {
        if ("LEFT".equals(id)) return 12;
        if ("UP".equals(id)) return 13;
        if ("RIGHT".equals(id)) return 14;
        if ("DOWN".equals(id)) return 15;
        for (String[] k : KEYS) if (k[0].equals(id)) return Integer.parseInt(k[2]);
        return -1;
    }

    private final List<Control> controls = new ArrayList<>();
    private final Map<Integer, float[]> pointers = new HashMap<>();   // id -> {x, y}
    private final Map<Integer, Control> sticks = new HashMap<>();     // id -> captured stick
    private int buttons;
    private final int[] axes = new int[4];   // lx, ly, rx, ry
    private TouchLayout custom;              // null: Android's built-in layout for the current box
    private TouchLayout current;
    private int layoutGeneration;
    private Consumer<String> layoutTrace;
    private boolean layoutTracePendingInput;
    private final float[] box = new float[4];
    private final float[] area = new float[4];   // the last layout() arguments (page changes re-run it)
    private boolean laidOut;
    private boolean editing;                     // hidden keys are laid out too, so they can be picked and shown again
    private TouchBehavior behavior;
    private String page, pendingPage;
    private boolean pagePending;
    private java.util.function.LongSupplier clock = System::nanoTime;
    private int rawButtons;                       // buttons under fingers, before minPressMs holds
    private final long[] holdUntil = new long[16];
    private final long[] pulseUntil = new long[2];
    private final int[] pulseAxes = new int[4];
    private final float[] facing = {1f, 0f, 1f, 0f};   // per stick: last direction (x, y up) it was held in
    static final float RADIAL_DEADZONE = 0.14f;
    static final long RADIAL_TAP_HOLD_NS = 70_000_000L;
    static final long RADIAL_QUICK_TAP_NS = 120_000_000L;
    private final float[][] dynamicRadialAngles = new float[2][];
    private final int[] dynamicRadialSelected = {-1, -1};
    private boolean radialHapticPending;

    List<Control> controls() { return controls; }

    boolean hit(float x, float y) {
        for (Control c : controls) if (c.hit(x, y) || inFloatingArea(c, x, y) || inSwipeArea(c, x, y)) return true;
        return false;
    }

    private static boolean inFloatingArea(Control c, float x, float y) {
        return c.kind == STICK && c.feel.floating
                && x >= c.areaLeft && x <= c.areaRight && y >= c.areaTop && y <= c.areaBottom;
    }

    private static boolean inSwipeArea(Control c, float x, float y) {
        return c.kind == STICK && c.feel.swipeArea != null
                && x >= c.swipeLeft && x <= c.swipeRight && y >= c.swipeTop && y <= c.swipeBottom;
    }

    /** The game's behaviour (null = none). Takes effect at the next layout(); the page is reset to none. */
    void setBehavior(TouchBehavior behavior) {
        this.behavior = behavior;
        page = null; pendingPage = null; pagePending = false;
        java.util.Arrays.fill(holdUntil, 0); java.util.Arrays.fill(pulseUntil, 0);
    }

    /** Supply live game-driven sector angles (radians, +X right, +Y up) for a stick ("left"/"right"). */
    void setRadialWheelAngles(String stickId, float[] anglesRad, int gameSelected) {
        int idx = "left".equals(stickId) ? 0 : ("right".equals(stickId) ? 1 : -1);
        if (idx < 0) return;
        if (anglesRad == null || anglesRad.length < 2 || anglesRad.length > 28) {
            clearRadialWheelAngles(stickId);
            return;
        }
        float[] copy = java.util.Arrays.copyOf(anglesRad, anglesRad.length);
        dynamicRadialAngles[idx] = copy;
        dynamicRadialSelected[idx] = (gameSelected >= 0 && gameSelected < copy.length) ? gameSelected : -1;
        for (Control c : controls) {
            if (c.kind == STICK && c.bit == idx) {
                boolean switched = (c.radialAngles == null || c.radialAngles.length != copy.length);
                c.radialAngles = copy;
                c.radialGameSelected = dynamicRadialSelected[idx];
                if (switched) c.radialSelected = -1;
                // Re-anchor stick to fixed center if a finger remained held across a focus/ring switch
                if (sticks.containsValue(c)) {
                    c.x = c.homeX; c.y = c.homeY;
                }
            }
        }
    }

    /** Revert stick to its declared TouchBehavior radialSectors (or normal analog stick). */
    void clearRadialWheelAngles(String stickId) {
        int idx = "left".equals(stickId) ? 0 : ("right".equals(stickId) ? 1 : -1);
        if (idx < 0) return;
        dynamicRadialAngles[idx] = null;
        dynamicRadialSelected[idx] = -1;
        for (Control c : controls) {
            if (c.kind == STICK && c.bit == idx) {
                c.radialAngles = buildDefaultRadialAngles(c.feel);
                c.radialGameSelected = -1;
                c.radialSelected = -1;
            }
        }
    }

    boolean consumeRadialHapticTick() {
        boolean v = radialHapticPending;
        radialHapticPending = false;
        return v;
    }

    private static float[] buildDefaultRadialAngles(TouchBehavior.Stick feel) {
        if (feel == null || feel.radialSectors < 2) return null;
        int n = feel.radialSectors;
        float[] out = new float[n];
        double step = 360.0 / n;
        for (int i = 0; i < n; i++) {
            double deg = feel.radialStartDeg + i * step;
            while (deg > 180.0) deg -= 360.0;
            while (deg <= -180.0) deg += 360.0;
            out[i] = (float) Math.toRadians(deg);
        }
        java.util.Arrays.sort(out);
        return out;
    }

    private static float wrapPi(float a) {
        float twoPi = (float) (Math.PI * 2.0);
        while (a > Math.PI) a -= twoPi;
        while (a <= -Math.PI) a += twoPi;
        return a;
    }

    private static int pickRadialSector(float[] angles, float touchRad, int prevSector) {
        int n = angles.length;
        int best = 0;
        float bestDist = Float.POSITIVE_INFINITY;
        for (int i = 0; i < n; i++) {
            float d = Math.abs(wrapPi(touchRad - angles[i]));
            if (d < bestDist) { bestDist = d; best = i; }
        }
        if (prevSector >= 0 && prevSector < n && best != prevSector) {
            float prevDist = Math.abs(wrapPi(touchRad - angles[prevSector]));
            float localStep = Math.abs(wrapPi(angles[best] - angles[prevSector]));
            float avgStep = (float) (Math.PI * 2.0 / n);
            if (localStep < avgStep * 0.25f || localStep > avgStep * 2.2f) localStep = avgStep;
            float hyst = Math.min((float) Math.toRadians(3.0), localStep * 0.16f);
            if ((prevDist - bestDist) <= hyst) return prevSector;
        }
        return best;
    }

    /** Host tests drive time; production reads System.nanoTime. */
    void setClock(java.util.function.LongSupplier clock) { this.clock = clock; }

    String page() { return pagePending ? pendingPage : page; }

    /**
     * A page change waits while any button/D-pad, pulse/swipe stick, or a stick hidden on the target page
     * is held. Continuous sticks that remain present on the target page (e.g. a floating movement stick)
     * survive the transition uninterrupted so walking does not stall page switches.
     */
    private boolean pageSwitchBlocked(String targetPage) {
        if (pointers.isEmpty()) return false;
        TouchBehavior.Page next = behavior != null && targetPage != null ? behavior.page(targetPage) : null;
        for (Integer pointerId : pointers.keySet()) {
            Control stick = sticks.get(pointerId);
            if (stick == null) return true;
            if (stick.swiping || stick.feel.pulseMs > 0) return true;
            if (next != null && next.hidden.contains(stick.id)) return true;
            TouchBehavior.Stick nextFeel = behavior != null ? behavior.stick(stick.id, targetPage) : TouchBehavior.Stick.PLAIN;
            if (nextFeel.pulseMs > 0) return true;
        }
        return false;
    }

    /**
     * Show a behaviour page (null = the layout as declared). Waits while a button/D-pad, pulse/swipe stick,
     * or a stick hidden on the target page is held; continuous sticks that stay visible on the target page
     * are preserved across the rebuild. Returns true when the controls were rebuilt now.
     */
    boolean setPage(String id) {
        if (id != null && (behavior == null || behavior.page(id) == null)) throw new IllegalArgumentException("unknown page " + id);
        if (!pagePending && java.util.Objects.equals(id, page)) return false;
        if (pageSwitchBlocked(id)) { pendingPage = id; pagePending = !java.util.Objects.equals(id, page); return false; }
        pagePending = false; pendingPage = null;
        page = id;
        if (laidOut) rebuildControls(true);
        return true;
    }

    private void applyPendingPage() {
        if (!pagePending || pageSwitchBlocked(pendingPage)) return;
        pagePending = false;
        page = pendingPage; pendingPage = null;
        if (laidOut) rebuildControls(true);
    }

    /** Next time (System.nanoTime scale) a hold or pulse ends and tick() must run; 0 = none pending. */
    long deadline() {
        long next = 0;
        for (long t : holdUntil) if (t != 0 && (next == 0 || t < next)) next = t;
        for (long t : pulseUntil) if (t != 0 && (next == 0 || t < next)) next = t;
        return next;
    }

    /** Re-evaluate time-based state (minimum press holds, stick pulses). */
    void tick() { update(); }

    /** Editor on / off. Takes effect at the next layout(). */
    void setEditing(boolean editing) { this.editing = editing; }

    /** The F01 keys an editor control stands for: the D-pad disc is its four direction keys; a stick has none. */
    static String[] keyIds(Control c) {
        return c.kind == DPAD ? DIRECTIONS.clone() : c.kind == BUTTON ? new String[] {c.id} : new String[0];
    }

    /**
     * The look of one control. The D-pad is one disc here and four keys on iOS, so a file that styles them apart shows the
     * largest size and opacity of the directions still visible, and hides the disc only when all four are hidden.
     */
    static TouchLayout.KeyStyle styleOf(TouchLayout layout, String... ids) {
        double scale = 0, opacity = 0;
        boolean hidden = true;
        for (String id : ids) hidden &= layout.styles.key(id).hidden;
        for (String id : ids) {
            TouchLayout.KeyStyle s = layout.styles.key(id);
            if (s.hidden && !hidden) continue;
            scale = Math.max(scale, s.scale); opacity = Math.max(opacity, s.opacity);
        }
        return new TouchLayout.KeyStyle(scale, opacity, hidden);
    }

    /** Applies the control's look; false = a hidden key outside the editor, which is neither drawn nor pressed. */
    private boolean applyStyle(Control c) {
        TouchLayout.KeyStyles all = current.styles;
        TouchLayout.KeyStyle own = c.kind == STICK ? TouchLayout.KeyStyle.PLAIN : styleOf(current, keyIds(c));
        if (own.hidden && !editing) return false;
        // About the centre, after the frame was kept inside the pad box (as iOS does).
        float scale = (float) (own.scale * all.globalScale);
        c.radius *= scale; c.halfWidth *= scale; c.halfHeight *= scale; c.corner *= scale;
        c.opacity = (float) (own.opacity * all.globalOpacity);
        c.hidden = own.hidden;
        return true;
    }

    /** Use an F01 layout (null = built-in). Takes effect at the next layout(), which drops held contacts. */
    void setLayout(TouchLayout layout) { custom = layout; }

    /** The F01 layout of the last layout(), and the pad box it was projected into (left, top, width, height). */
    TouchLayout layoutModel() { return current; }
    float[] box() { return box.clone(); }

    /** Publish the current layout on enable, then publish each completed generation. */
    void setLayoutTrace(Consumer<String> trace) {
        boolean changed = (layoutTrace == null) != (trace == null);
        layoutTrace = trace;
        if (changed) traceLayout();
    }

    private void traceLayout() {
        layoutTracePendingInput = layoutTrace != null && current != null;
        if (layoutTracePendingInput) logLayout();
    }

    /** The collector may miss startup logs. Replay the current layout once on live input. */
    void traceInput(boolean active) {
        if (!active || !layoutTracePendingInput) return;
        layoutTracePendingInput = false;
        logLayout();
    }

    private void logLayout() {
        StringBuilder line = new StringBuilder("touchpad layout:");
        for (Control c : controls) {
            String name = c.label;
            if (c.kind == STICK) name = c.bit == 0 ? "LSTICK" : "RSTICK";
            if (c.kind == DPAD) name = "DPAD";
            line.append(String.format(Locale.ROOT, " %s=(%.0f,%.0f,r%.0f)", name, c.x, c.y, c.radius));
        }
        layoutTrace.accept(line.append(" generation=").append(layoutGeneration).toString());
    }

    /**
     * Lay the controls out in the area left, top, width x height (view pixels, inside the system
     * bars). Landscape uses the whole area; portrait puts the pad in a landscape-shaped box at
     * the bottom. Geometry is the F01 layout projected into that box; the four direction keys
     * become one D-pad disc and sticks sit fixed at their activation centres.
     */
    private static final class SavedStick {
        final int pointerId;
        final float px, py, anchorX, anchorY;
        final String stickId;
        final boolean wasFloating;
        SavedStick(int pointerId, float px, float py, String stickId, boolean wasFloating, float anchorX, float anchorY) {
            this.pointerId = pointerId; this.px = px; this.py = py; this.stickId = stickId;
            this.wasFloating = wasFloating; this.anchorX = anchorX; this.anchorY = anchorY;
        }
    }

    void layout(float left, float top, float width, float height) {
        area[0] = left; area[1] = top; area[2] = width; area[3] = height; laidOut = true;
        rebuildControls(false);
    }

    private void rebuildControls(boolean preserveSticks) {
        float left = area[0], top = area[1], width = area[2], height = area[3];
        float bw = width, bh = height, by = top;
        if (height > width) { bh = width * 0.56f; by = top + height - bh; }
        box[0] = left; box[1] = by; box[2] = bw; box[3] = bh;
        current = custom != null ? custom : TouchLayout.androidDefault(bw, bh);
        // A page swaps some key frames and hides controls; current stays the player's layout (the editor saves it).
        TouchBehavior.Page shown = behavior != null && page != null ? behavior.page(page) : null;
        TouchLayout effective = current;
        if (shown != null)
            for (java.util.Map.Entry<String, double[]> e : shown.buttons.entrySet()) {
                double[] f = e.getValue();
                effective = effective.withButton(e.getKey(), f[0], f[1], f[2], f[3], f[4]);
            }
        double unit = Math.min(bw, bh);
        List<SavedStick> saved = null;
        if (preserveSticks && !sticks.isEmpty()) {
            saved = new ArrayList<>(sticks.size());
            for (Map.Entry<Integer, Control> e : sticks.entrySet()) {
                float[] p = pointers.get(e.getKey());
                if (p == null) continue;
                Control c = e.getValue();
                saved.add(new SavedStick(e.getKey(), p[0], p[1], c.id, c.feel.floating, c.x, c.y));
            }
        }
        pointers.clear();
        sticks.clear();
        controls.clear();
        if (!preserveSticks) {
            java.util.Arrays.fill(holdUntil, 0); java.util.Arrays.fill(pulseUntil, 0);
        }
        rawButtons = 0;
        for (TouchLayout.Stick s : effective.sticks) {
            if (shown != null && shown.hidden.contains(s.id)) continue;
            boolean leftStick = "left".equals(s.id);
            Control c = new Control(STICK, leftStick ? 0 : 1, s.id, leftStick ? "L" : "R");
            double[] p = effective.stickCentre(s.id, left, by, bw, bh);
            c.x = (float) p[0]; c.y = (float) p[1]; c.radius = (float) (s.radius * unit);
            if (behavior != null) c.feel = behavior.stick(s.id, page);
            TouchLayout.Rect a = s.activation;
            c.areaLeft = (float) (left + a.x * bw); c.areaRight = (float) (left + (a.x + a.width) * bw);
            c.areaTop = (float) (by + a.y * bh); c.areaBottom = (float) (by + (a.y + a.height) * bh);
            if (c.feel.swipeArea != null) {
                double[] w = c.feel.swipeArea;
                c.swipeLeft = (float) (left + w[0] * bw); c.swipeRight = (float) (left + w[2] * bw);
                c.swipeTop = (float) (by + w[1] * bh); c.swipeBottom = (float) (by + w[3] * bh);
            }
            applyStyle(c);
            c.radialAngles = dynamicRadialAngles[c.bit] != null
                    ? dynamicRadialAngles[c.bit]
                    : buildDefaultRadialAngles(c.feel);
            c.radialGameSelected = dynamicRadialSelected[c.bit];
            add(c);
        }
        boolean dpad = false;
        for (TouchLayout.Button b : effective.buttons) {
            if (shown != null && shown.hidden.contains(b.id)) continue;
            if (b.id.equals("UP") || b.id.equals("DOWN") || b.id.equals("LEFT") || b.id.equals("RIGHT")) {
                if (dpad) continue;
                dpad = true;
                double[] d = effective.dpad(left, by, bw, bh);
                Control c = new Control(DPAD, 0, "DPAD", "");
                c.x = (float) d[0]; c.y = (float) d[1]; c.radius = (float) d[2];
                if (applyStyle(c)) add(c);
                continue;
            }
            String[] key = null;
            for (String[] k : KEYS) if (k[0].equals(b.id)) key = k;
            TouchLayout.Rect f = effective.frameForButton(b.id, left, by, bw, bh);
            Control c = new Control(BUTTON, Integer.parseInt(key[2]), b.id, key[1]);
            c.halfWidth = (float) (f.width / 2); c.halfHeight = (float) (f.height / 2);
            c.x = (float) (f.x + f.width / 2); c.y = (float) (f.y + f.height / 2);
            c.corner = (float) Math.min(b.cornerRadius * unit, Math.min(f.width, f.height) / 2);
            c.radius = Math.max(c.halfWidth, c.halfHeight);
            if (applyStyle(c)) add(c);
        }
        if (saved != null) {
            for (SavedStick s : saved) {
                for (Control c : controls) {
                    if (c.kind == STICK && c.id.equals(s.stickId)) {
                        if (s.wasFloating && c.feel.floating) { c.x = s.anchorX; c.y = s.anchorY; }
                        pointers.put(s.pointerId, new float[] {s.px, s.py});
                        sticks.put(s.pointerId, c);
                        break;
                    }
                }
            }
        }
        update();
        layoutGeneration++;
        traceLayout();
    }

    private void add(Control c) {
        c.homeX = c.x; c.homeY = c.y;
        controls.add(c);
    }

    /** The control with this id, or null (hidden, or not in this layout). */
    Control control(String id) {
        for (Control c : controls) if (c.id.equals(id)) return c;
        return null;
    }

    /** Editor pick: keys and the D-pad first (they are small and may sit inside a stick's reach), then sticks. */
    Control controlAt(float x, float y) {
        for (Control c : controls) if (c.kind != STICK && c.hit(x, y)) return c;
        for (Control c : controls) if (c.kind == STICK && c.hit(x, y)) return c;
        return null;
    }

    /** Editor drag: keep every direction frame in bounds when translating the D-pad as a group. */
    void moveControl(Control c, float x, float y) {
        if (c.kind == DPAD) {
            double minDx = -box[2], maxDx = box[2], minDy = -box[3], maxDy = box[3];
            for (String key : DIRECTIONS) {
                TouchLayout.Rect frame = current.frameForButton(key, box[0], box[1], box[2], box[3]);
                minDx = Math.max(minDx, box[0] - frame.x);
                maxDx = Math.min(maxDx, (double) box[0] + box[2] - frame.x - frame.width);
                minDy = Math.max(minDy, box[1] - frame.y);
                maxDy = Math.min(maxDy, (double) box[1] + box[3] - frame.y - frame.height);
            }
            c.x = (float) (c.homeX + Math.max(minDx, Math.min(maxDx, (double) x - c.homeX)));
            c.y = (float) (c.homeY + Math.max(minDy, Math.min(maxDy, (double) y - c.homeY)));
        } else {
            c.x = Math.max(box[0], Math.min(box[0] + box[2], x));
            c.y = Math.max(box[1], Math.min(box[1] + box[3], y));
        }
    }

    boolean edited() {
        for (Control c : controls) if (c.x != c.homeX || c.y != c.homeY) return true;
        return false;
    }

    /**
     * Editor save: the current layout with every dragged control at its new place, as a new user
     * layout (TouchLayout.withButtonCenters). A dragged D-pad moves its four keys together; a dragged
     * stick moves its activation region with it, kept inside the box. Throws IllegalArgumentException
     * when the result is not a valid F01 layout (e.g. stick regions dragged onto each other).
     */
    TouchLayout editedLayout(String id, String name) {
        double left = box[0], top = box[1], width = box[2], height = box[3];
        Map<String, double[]> centres = new HashMap<>();
        for (Control c : controls) {
            if (c.x == c.homeX && c.y == c.homeY) continue;
            if (c.kind == BUTTON) centres.put(c.id, new double[] {c.x, c.y});
            else if (c.kind == DPAD)
                for (String key : DIRECTIONS) {
                    TouchLayout.Rect f = current.frameForButton(key, left, top, width, height);
                    centres.put(key, new double[] {f.x + f.width / 2 + (c.x - c.homeX), f.y + f.height / 2 + (c.y - c.homeY)});
                }
        }
        TouchLayout out = current.withButtonCenters(centres, left, top, width, height, id, name);
        for (Control c : controls) {
            if (c.kind != STICK || (c.x == c.homeX && c.y == c.homeY)) continue;
            TouchLayout.Stick s = out.stick(c.id);
            TouchLayout.Rect a = s.activation;
            double x = Math.max(0, Math.min(1 - a.width, a.x + (c.x - c.homeX) / width));
            double y = Math.max(0, Math.min(1 - a.height, a.y + (c.y - c.homeY) / height));
            out = out.withStick(c.id, x, y, a.width, a.height, s.radius);
        }
        return out;
    }

    void down(int id, float x, float y) {
        pointers.put(id, new float[] {x, y});
        Control grabbed = null;
        for (Control c : controls)
            if (c.kind == STICK && !c.feel.floating && c.hit(x, y) && !sticks.containsValue(c)) { grabbed = c; break; }
        if (grabbed == null && !overKey(x, y))
            for (Control c : controls)
                if (c.kind == STICK && c.radialAngles != null && !sticks.containsValue(c)
                        && x >= c.areaLeft && x <= c.areaRight && y >= c.areaTop && y <= c.areaBottom) {
                    grabbed = c; break;
                }
        // Floating sticks (iOS order): keys and the D-pad first, then the activation region, centred on the finger.
        if (grabbed == null && !overKey(x, y))
            for (Control c : controls)
                if (inFloatingArea(c, x, y) && !sticks.containsValue(c)) { grabbed = c; c.x = x; c.y = y; break; }
        boolean swiping = false;
        if (grabbed == null && !overKey(x, y))
            for (Control c : controls)
                if (inSwipeArea(c, x, y) && !sticks.containsValue(c)) { grabbed = c; swiping = true; c.x = x; c.y = y; break; }
        if (grabbed != null) {
            grabbed.fired = false;
            grabbed.swiping = swiping;
            if (grabbed.radialAngles != null) {
                grabbed.x = grabbed.homeX; grabbed.y = grabbed.homeY;
                grabbed.radialSelected = -1;
                grabbed.radialDownNs = clock.getAsLong();
                pulseUntil[grabbed.bit] = 0;
            }
            sticks.put(id, grabbed);
        }
        update();
    }

    private boolean overKey(float x, float y) {
        for (Control c : controls) if (c.kind != STICK && c.hit(x, y)) return true;
        return false;
    }

    void move(int id, float x, float y) {
        float[] p = pointers.get(id);
        if (p == null) return;
        p[0] = x; p[1] = y;
        update();
    }

    void up(int id) {
        pointers.remove(id);
        Control stick = sticks.remove(id);
        if (stick != null) {
            long now = clock.getAsLong();
            if (stick.radialAngles != null && stick.radialSelected >= 0 && stick.radialSelected < stick.radialAngles.length) {
                if ((now - stick.radialDownNs) < RADIAL_QUICK_TAP_NS) {
                    float a = stick.radialAngles[stick.radialSelected];
                    pulseAxes[2 * stick.bit] = axis((float) Math.cos(a));
                    pulseAxes[2 * stick.bit + 1] = axis((float) Math.sin(a));
                    long until = now + RADIAL_TAP_HOLD_NS;
                    pulseUntil[stick.bit] = until == 0 ? 1 : until;
                }
                stick.radialSelected = -1;
            }
            // A tap on a pulse stick dodges the way the other stick last pointed.
            if (stick.feel.pulseMs > 0 && stick.feel.tapPulse && !stick.fired && !stick.swiping) {
                int other = 1 - stick.bit;
                firePulse(stick, facing[2 * other], facing[2 * other + 1], now);
            }
            if (stick.feel.floating || stick.swiping) { stick.x = stick.homeX; stick.y = stick.homeY; }
        }
        update();
        applyPendingPage();
    }

    void cancel() {
        pointers.clear();
        for (Control c : sticks.values()) if (c.feel.floating || c.swiping) { c.x = c.homeX; c.y = c.homeY; }
        sticks.clear();
        java.util.Arrays.fill(holdUntil, 0); java.util.Arrays.fill(pulseUntil, 0);
        rawButtons = 0;
        update();
        applyPendingPage();
    }

    private void firePulse(Control stick, float ux, float uy, long now) {
        float len = (float) Math.hypot(ux, uy);
        if (len < 1e-4f) { ux = 1; uy = 0; len = 1; }
        pulseAxes[2 * stick.bit] = axis(ux / len);
        pulseAxes[2 * stick.bit + 1] = axis(uy / len);
        long until = now + stick.feel.pulseMs * 1_000_000L;
        pulseUntil[stick.bit] = until == 0 ? 1 : until;
        stick.fired = true;
    }

    boolean active() { return !pointers.isEmpty(); }
    int buttons() { return buttons; }
    /** Physically held buttons before minPressMs holds are OR'd in. */
    int rawButtons() { return rawButtons; }
    int leftX() { return axes[0]; }
    int leftY() { return axes[1]; }
    int rightX() { return axes[2]; }
    int rightY() { return axes[3]; }

    private static int axis(float v) { return Math.round(Math.max(-1f, Math.min(1f, v)) * 32767f); }

    private static int dpadBits(Control d, float x, float y) {
        float dx = (x - d.x) / d.radius, dy = (y - d.y) / d.radius;
        if (dx * dx + dy * dy < DPAD_DEADZONE * DPAD_DEADZONE) return 0;
        double angle = Math.toDegrees(Math.atan2(-dy, dx));   // 0 = right, 90 = up
        int sector = (int) Math.floor(((angle + 360 + 22.5) % 360) / 45);   // 0 = right, counter-clockwise
        final int left = 1 << 12, up = 1 << 13, right = 1 << 14, down = 1 << 15;
        switch (sector) {
            case 0: return right;
            case 1: return right | up;
            case 2: return up;
            case 3: return up | left;
            case 4: return left;
            case 5: return left | down;
            case 6: return down;
            default: return down | right;
        }
    }

    private void update() {
        buttons = 0;
        java.util.Arrays.fill(axes, 0);
        long now = behavior != null ? clock.getAsLong() : 0;   // time only matters with a behaviour
        for (Control c : controls) { c.pressed = false; c.knobX = c.knobY = 0; }
        for (Map.Entry<Integer, float[]> e : pointers.entrySet()) {
            float x = e.getValue()[0], y = e.getValue()[1];
            Control stick = sticks.get(e.getKey());
            if (stick != null) {
                float dx = (x - stick.x) / stick.radius, dy = (y - stick.y) / stick.radius;
                float len = (float) Math.sqrt(dx * dx + dy * dy);
                if (len > 1) { dx /= len; dy /= len; len = 1; }
                stick.pressed = true; stick.knobX = dx; stick.knobY = dy;
                if (stick.feel.pulseMs > 0) {   // no held deflection: one pulse the first time it leaves the dead zone
                    if (!stick.fired && len > (stick.swiping ? 1f - 1e-3f : STICK_DEADZONE)) firePulse(stick, dx, -dy, now);
                    continue;
                }
                if (stick.radialAngles != null && stick.radialAngles.length >= 2) {
                    // Fixed symmetric sector radial wheel: center deadzone + angular hysteresis + exact unit vector
                    stick.x = stick.homeX; stick.y = stick.homeY;
                    float rdx = (x - stick.homeX) / stick.radius, rdy = (y - stick.homeY) / stick.radius;
                    float rlen = (float) Math.sqrt(rdx * rdx + rdy * rdy);
                    if (rlen >= RADIAL_DEADZONE) {
                        float ang = (float) Math.atan2(-rdy, rdx);
                        int prev = stick.radialSelected;
                        int next = pickRadialSector(stick.radialAngles, ang, prev);
                        if (next != prev) {
                            if (prev >= 0 || next != stick.radialGameSelected) {
                                radialHapticPending = true;
                            }
                            stick.radialSelected = next;
                        }
                        float sa = stick.radialAngles[next];
                        float ux = (float) Math.cos(sa), uy = (float) Math.sin(sa);
                        axes[2 * stick.bit] = axis(ux);
                        axes[2 * stick.bit + 1] = axis(uy);
                        facing[2 * stick.bit] = ux; facing[2 * stick.bit + 1] = uy;
                        stick.knobX = ux * 0.72f; stick.knobY = -uy * 0.72f;
                    }
                    continue;
                }
                if (len > STICK_DEADZONE) {
                    float ox = stick.feel.fullTilt ? dx / len : dx, oy = stick.feel.fullTilt ? dy / len : dy;
                    axes[2 * stick.bit] = axis(ox);
                    axes[2 * stick.bit + 1] = axis(-oy);   // up is positive
                    facing[2 * stick.bit] = dx / len; facing[2 * stick.bit + 1] = -dy / len;
                }
                continue;
            }
            for (Control c : controls) {
                if (c.kind == BUTTON && c.hit(x, y)) { buttons |= 1 << c.bit; c.pressed = true; break; }
                if (c.kind == DPAD && c.hit(x, y)) {
                    int bits = dpadBits(c, x, y);
                    buttons |= bits; c.pressed = bits != 0;
                    c.knobX = (x - c.x) / c.radius; c.knobY = (y - c.y) / c.radius;
                    break;
                }
            }
        }
        int raw = buttons;
        if (behavior == null) { rawButtons = raw; return; }
        for (int s = 0; s < 2; s++) {   // a running pulse owns its stick's axes
            if (pulseUntil[s] == 0) continue;
            if (now - pulseUntil[s] < 0) { axes[2 * s] = pulseAxes[2 * s]; axes[2 * s + 1] = pulseAxes[2 * s + 1]; }
            else pulseUntil[s] = 0;
        }
        int rising = raw & ~rawButtons;
        rawButtons = raw;
        if (behavior.minPressMs > 0) {   // a key pressed now stays down at least minPressMs, even if lifted sooner
            for (int bit = 0; bit < 16; bit++) {
                if ((rising & (1 << bit)) != 0) {
                    long until = now + behavior.minPressMs * 1_000_000L;
                    holdUntil[bit] = until == 0 ? 1 : until;
                }
                if (holdUntil[bit] == 0) continue;
                if (now - holdUntil[bit] < 0) buttons |= 1 << bit;
                else holdUntil[bit] = 0;
            }
        }
    }
}
