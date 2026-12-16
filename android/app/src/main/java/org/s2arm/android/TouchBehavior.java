// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * How a game's touch controls behave, beyond F01 geometry: the optional "behavior" object of a built-in
 * title preset (APK assets touch-layouts/TITLE.json). Every game gets these capabilities from its own
 * declaration; nothing here or in the pad knows any title. No declaration = no behaviour change.
 * F01 itself stays exactly the iOS schema: the player's saved / imported / exported layouts never carry this,
 * and a saved layout keeps the preset's behaviour (the behaviour belongs to the game, the geometry to the player).
 *
 * <pre>
 * "behavior": {
 *   "opacityPercent": 80,                 control opacity until the player picks one
 *   "minPressMs": 55,                     a tapped key stays down at least this long (games that poll slowly)
 *   "sticks": {"left": STICK, "right": STICK},
 *   "pages": [PAGE, ...],                 alternative control sets; the touch menu switches them
 *   "autoPage": {"page": id, "otherwise": id, "when": RULE, "enter": n, "leave": n},
 *   "hud": {"tile": 64, "strideFrames": 4, "regionSets": [SET, ...], "icons": {KEY: ICON}}
 * }
 * STICK = {"floating": bool, "fullTilt": bool, "pulseMs": n, "tapPulse": bool, "swipeArea": [x0, y0, x1, y1]}
 *   floating  any touch in the activation region that misses every key grabs the stick, centred on the finger
 *   fullTilt  past the dead zone the stick reads full deflection (run, not walk)
 *   pulseMs   the stick does not hold a deflection: the first move past the dead zone sends one pulse of
 *             pulseMs in that direction (a dodge), then nothing until the finger lifts
 *   tapPulse  with pulseMs: lifting without moving sends the pulse in the other stick's last direction
 *   swipeArea with pulseMs: a touch in this part of the pad (fractions of its width / height) that misses every
 *             control sends the pulse once it has travelled a stick radius; a tap or a smaller slip there does nothing
 * PAGE = {"id", "name": {"en": .., "zh": ..}, "hide": [key ids, "left", "right"],
 *         "buttons": [F01 button objects replacing those keys' frames], "sticks": {"left": STICK}}
 *   The four direction keys are one D-pad: hide all four or none.
 * autoPage: while the menu says "auto", RULE true on enter consecutive HUD samples selects page, false on
 *   leave consecutive samples selects otherwise (HudRule). Needs "hud".
 * hud: game-image tiles read back at present (NativeBridge.configureHudCapture), only while this is declared.
 *   SET = {"maxAspect": n (optional), "regions": {name: [u0, v0, u1, v1], ...}}: the first set whose maxAspect
 *   is at least the view's width / height (else the last); every set names the same regions in the same order,
 *   at most 10, u / v in [0, 1] of the game image. ICON = {"region": name, "when": RULE (optional)}: the tile
 *   is drawn inside that key while RULE holds.
 * </pre>
 */
final class TouchBehavior {
    static final int MAX_REGIONS = 10;

    static final class Stick {
        static final Stick PLAIN = new Stick(false, false, 0, false, null, 0, 0.0);
        final boolean floating, fullTilt, tapPulse;
        final int pulseMs;
        final double[] swipeArea;   // {x0, y0, x1, y1}; null: none
        final int radialSectors;    // 0: normal analog; 2..28: fixed sector radial wheel
        final double radialStartDeg; // polar angle (deg, 0=right, 90=up, 180=left) of sector 0
        Stick(boolean floating, boolean fullTilt, int pulseMs, boolean tapPulse, double[] swipeArea,
              int radialSectors, double radialStartDeg) {
            this.floating = floating; this.fullTilt = fullTilt; this.pulseMs = pulseMs; this.tapPulse = tapPulse;
            this.swipeArea = swipeArea;
            this.radialSectors = radialSectors; this.radialStartDeg = radialStartDeg;
        }
    }

    static final class Page {
        final String id;
        final Map<String, String> names;
        final Set<String> hidden;
        final Map<String, double[]> buttons;   // key id -> {x, y, width, height, cornerRadius}
        final Map<String, Stick> sticks;
        Page(String id, Map<String, String> names, Set<String> hidden, Map<String, double[]> buttons, Map<String, Stick> sticks) {
            this.id = id; this.names = names; this.hidden = hidden; this.buttons = buttons; this.sticks = sticks;
        }
        /** Name for a BCP 47 tag: the tag, then shorter prefixes (zh-Hant-TW, zh-Hant, zh), then "en", then the id. */
        String name(String languageTag) {
            String tag = languageTag == null ? "" : languageTag;
            while (!tag.isEmpty()) {
                if (names.containsKey(tag)) return names.get(tag);
                int cut = tag.lastIndexOf('-');
                tag = cut < 0 ? "" : tag.substring(0, cut);
            }
            return names.getOrDefault("en", id);
        }
    }

    static final class AutoPage {
        static final int DEFAULT_LEAVE_GUARD_MS = 420;
        final String page, otherwise;
        final int enter, leave;
        final HudRule.Node when;
        final Set<String> leaveKeys, enterKeys;
        final int leaveKeyMask, enterKeyMask;
        final int leaveGuardMs;
        AutoPage(String page, String otherwise, int enter, int leave, HudRule.Node when,
                 Set<String> leaveKeys, int leaveKeyMask, Set<String> enterKeys, int enterKeyMask, int leaveGuardMs) {
            this.page = page; this.otherwise = otherwise; this.enter = enter; this.leave = leave; this.when = when;
            this.leaveKeys = leaveKeys; this.leaveKeyMask = leaveKeyMask;
            this.enterKeys = enterKeys; this.enterKeyMask = enterKeyMask;
            this.leaveGuardMs = leaveGuardMs;
        }
    }

    static final class Icon {
        final int region;
        final HudRule.Node when;   // null: always while a tile is there
        Icon(int region, HudRule.Node when) { this.region = region; this.when = when; }
    }

    static final class Hud {
        final int tile, strideFrames;
        final List<String> regionNames;
        final double[] maxAspects;   // per set; +inf when absent
        final float[][] sets;        // per set: u0 v0 u1 v1 per region, in regionNames order
        final Map<String, Icon> icons;   // key id -> icon
        Hud(int tile, int strideFrames, List<String> regionNames, double[] maxAspects, float[][] sets, Map<String, Icon> icons) {
            this.tile = tile; this.strideFrames = strideFrames; this.regionNames = regionNames;
            this.maxAspects = maxAspects; this.sets = sets; this.icons = icons;
        }
        /** Index of the region set for a view of this width / height. */
        int set(double aspect) {
            for (int i = 0; i < sets.length; i++) if (aspect <= maxAspects[i]) return i;
            return sets.length - 1;
        }
    }

    final Integer opacityPercent;   // null: not declared
    final int minPressMs;
    final Map<String, Stick> sticks;
    final List<Page> pages;
    final AutoPage autoPage;
    final Hud hud;

    private TouchBehavior(Integer opacityPercent, int minPressMs, Map<String, Stick> sticks, List<Page> pages,
                          AutoPage autoPage, Hud hud) {
        this.opacityPercent = opacityPercent; this.minPressMs = minPressMs; this.sticks = sticks;
        this.pages = pages; this.autoPage = autoPage; this.hud = hud;
    }

    Page page(String id) {
        for (Page p : pages) if (p.id.equals(id)) return p;
        return null;
    }

    /** The stick's behaviour on a page (page override, else the layout-wide one, else plain). */
    Stick stick(String id, String page) {
        Page p = page == null ? null : page(page);
        if (p != null && p.sticks.containsKey(id)) return p.sticks.get(id);
        return sticks.getOrDefault(id, Stick.PLAIN);
    }

    static TouchBehavior parse(Object json) {
        Map<String, Object> o = fields(json, "behavior", "opacityPercent", "minPressMs", "sticks", "pages", "autoPage", "hud");
        Integer opacity = o.containsKey("opacityPercent") ? integer(o.get("opacityPercent"), 0, 100) : null;
        int minPress = o.containsKey("minPressMs") ? integer(o.get("minPressMs"), 0, 500) : 0;
        Map<String, Stick> sticks = o.containsKey("sticks") ? sticks(o.get("sticks")) : Collections.emptyMap();
        Hud hud = o.containsKey("hud") ? hud(o.get("hud")) : null;
        Map<String, Integer> regions = new HashMap<>();
        if (hud != null) for (int i = 0; i < hud.regionNames.size(); i++) regions.put(hud.regionNames.get(i), i);
        List<Page> pages = new ArrayList<>();
        Set<String> pageIds = new HashSet<>();
        if (o.containsKey("pages")) {
            List<Object> list = Json.array(o.get("pages"), "behavior pages");
            require(!list.isEmpty() && list.size() <= 8, "pages needs 1..8 entries");
            for (Object item : list) {
                Page p = page(item);
                require(pageIds.add(p.id), "duplicate page id");
                pages.add(p);
            }
        }
        AutoPage auto = null;
        if (o.containsKey("autoPage")) {
            require(hud != null, "autoPage needs hud");
            Map<String, Object> a = fields(o.get("autoPage"), "autoPage",
                    "page", "otherwise", "when", "enter", "leave", "leaveKeys", "enterKeys", "leaveGuardMs");
            String page = string(a.get("page")), otherwise = string(a.get("otherwise"));
            require(pageIds.contains(page) && pageIds.contains(otherwise) && !page.equals(otherwise), "autoPage pages must be two declared pages");
            require(a.containsKey("when"), "autoPage needs when");
            Set<String> leaveKeys = a.containsKey("leaveKeys") ? keySet(a.get("leaveKeys"), "leaveKeys") : Collections.emptySet();
            Set<String> enterKeys = a.containsKey("enterKeys") ? keySet(a.get("enterKeys"), "enterKeys") : Collections.emptySet();
            require(!a.containsKey("leaveGuardMs") || !leaveKeys.isEmpty(), "leaveGuardMs needs leaveKeys");
            int leaveGuardMs = a.containsKey("leaveGuardMs") ? integer(a.get("leaveGuardMs"), 0, 2000)
                    : (leaveKeys.isEmpty() ? 0 : AutoPage.DEFAULT_LEAVE_GUARD_MS);
            auto = new AutoPage(page, otherwise, a.containsKey("enter") ? integer(a.get("enter"), 1, 30) : 2,
                    a.containsKey("leave") ? integer(a.get("leave"), 1, 60) : 2, HudRule.parse(a.get("when"), regions),
                    leaveKeys, keyMask(leaveKeys), enterKeys, keyMask(enterKeys), leaveGuardMs);
        }
        if (hud != null && o.get("hud") instanceof Map) {
            Map<String, Object> h = Json.object(o.get("hud"), "hud");
            if (h.containsKey("icons")) {
                Map<String, Icon> icons = new LinkedHashMap<>();
                for (Map.Entry<String, Object> e : Json.object(h.get("icons"), "hud icons").entrySet()) {
                    require(TouchLayout.buttonId(e.getKey()), "icon on an unknown key");
                    Map<String, Object> i = fields(e.getValue(), "icon", "region", "when");
                    require(i.get("region") instanceof String && regions.containsKey(i.get("region")), "icon names an unknown region");
                    icons.put(e.getKey(), new Icon(regions.get(i.get("region")),
                            i.containsKey("when") ? HudRule.parse(i.get("when"), regions) : null));
                }
                hud = new Hud(hud.tile, hud.strideFrames, hud.regionNames, hud.maxAspects, hud.sets, Collections.unmodifiableMap(icons));
            }
        }
        return new TouchBehavior(opacity, minPress, sticks, Collections.unmodifiableList(pages), auto, hud);
    }

    private static Map<String, Stick> sticks(Object json) {
        Map<String, Stick> out = new HashMap<>();
        for (Map.Entry<String, Object> e : Json.object(json, "behavior sticks").entrySet()) {
            require("left".equals(e.getKey()) || "right".equals(e.getKey()), "unknown stick id");
            out.put(e.getKey(), stick(e.getValue()));
        }
        return Collections.unmodifiableMap(out);
    }

    private static Stick stick(Object json) {
        Map<String, Object> s = fields(json, "stick",
                "floating", "fullTilt", "pulseMs", "tapPulse", "swipeArea", "radialSectors", "radialStartDeg");
        boolean floating = bool(s, "floating");
        int pulse = s.containsKey("pulseMs") ? integer(s.get("pulseMs"), 16, 1000) : 0;
        boolean tap = bool(s, "tapPulse");
        require(!tap || pulse > 0, "tapPulse needs pulseMs");
        boolean fullTilt = bool(s, "fullTilt");
        require(!(fullTilt && pulse > 0), "fullTilt and pulseMs exclude each other");
        int radialSectors = s.containsKey("radialSectors") ? integer(s.get("radialSectors"), 2, 28) : 0;
        double radialStartDeg = s.containsKey("radialStartDeg") ? number(s.get("radialStartDeg")) : 0.0;
        if (s.containsKey("radialStartDeg")) {
            require(radialSectors >= 2, "radialStartDeg needs radialSectors");
            require(radialStartDeg >= -360.0 && radialStartDeg <= 360.0, "radialStartDeg outside [-360, 360]");
        }
        require(!(radialSectors > 0 && floating), "radialSectors and floating exclude each other");
        require(!(radialSectors > 0 && pulse > 0), "radialSectors and pulseMs exclude each other");
        double[] swipe = null;
        if (s.containsKey("swipeArea")) {
            require(pulse > 0, "swipeArea needs pulseMs");
            List<Object> r = Json.array(s.get("swipeArea"), "swipeArea");
            require(r.size() == 4, "swipeArea needs [x0, y0, x1, y1]");
            swipe = new double[4];
            for (int i = 0; i < 4; i++) { swipe[i] = number(r.get(i)); require(swipe[i] >= 0 && swipe[i] <= 1, "swipeArea outside [0, 1]"); }
            require(swipe[2] > swipe[0] && swipe[3] > swipe[1], "swipeArea is empty");
        }
        return new Stick(floating, fullTilt, pulse, tap, swipe, radialSectors, radialStartDeg);
    }

    private static Page page(Object json) {
        Map<String, Object> p = fields(json, "page", "id", "name", "hide", "buttons", "sticks");
        String id = string(p.get("id"));
        require(id.matches("[a-z0-9][a-z0-9_-]{0,31}"), "invalid page id");
        Map<String, String> names = new HashMap<>();
        if (p.containsKey("name"))
            for (Map.Entry<String, Object> e : Json.object(p.get("name"), "page name").entrySet()) {
                String text = string(e.getValue());
                require(e.getKey().matches("[a-z]{2}(-[A-Za-z]{2,8})?") && !text.isEmpty() && text.length() <= 32, "invalid page name");
                names.put(e.getKey(), text);
            }
        Set<String> hidden = new HashSet<>();
        if (p.containsKey("hide"))
            for (Object item : Json.array(p.get("hide"), "page hide")) {
                String key = string(item);
                require(TouchLayout.buttonId(key) || "left".equals(key) || "right".equals(key), "hide names an unknown control");
                require(hidden.add(key), "duplicate hide entry");
            }
        int directions = 0;
        for (String d : new String[] {"UP", "DOWN", "LEFT", "RIGHT"}) if (hidden.contains(d)) directions++;
        require(directions == 0 || directions == 4, "hide all four direction keys or none");
        Map<String, double[]> buttons = new HashMap<>();
        if (p.containsKey("buttons"))
            for (Object item : Json.array(p.get("buttons"), "page buttons")) {
                Map<String, Object> b = fields(item, "page button", "id", "x", "y", "width", "height", "cornerRadius");
                require(b.size() == 6, "page button needs every F01 button field");
                String key = string(b.get("id"));
                double[] frame = {number(b.get("x")), number(b.get("y")), number(b.get("width")),
                        number(b.get("height")), number(b.get("cornerRadius"))};
                TouchLayout.checkButton(key, frame[0], frame[1], frame[2], frame[3], frame[4]);
                require(!hidden.contains(key) && buttons.put(key, frame) == null, "page button hidden or repeated");
            }
        Map<String, Stick> sticks = p.containsKey("sticks") ? sticks(p.get("sticks")) : Collections.emptyMap();
        return new Page(id, Collections.unmodifiableMap(names), Collections.unmodifiableSet(hidden),
                Collections.unmodifiableMap(buttons), sticks);
    }

    private static Hud hud(Object json) {
        Map<String, Object> h = fields(json, "hud", "tile", "strideFrames", "regionSets", "icons");
        int tile = h.containsKey("tile") ? integer(h.get("tile"), 16, 128) : 64;
        int stride = h.containsKey("strideFrames") ? integer(h.get("strideFrames"), 1, 60) : 4;
        List<Object> list = Json.array(h.get("regionSets"), "hud regionSets");
        require(!list.isEmpty() && list.size() <= 4, "regionSets needs 1..4 sets");
        List<String> names = null;
        double[] maxAspects = new double[list.size()];
        float[][] sets = new float[list.size()][];
        for (int s = 0; s < list.size(); s++) {
            Map<String, Object> set = fields(list.get(s), "region set", "maxAspect", "regions");
            maxAspects[s] = set.containsKey("maxAspect") ? number(set.get("maxAspect")) : Double.POSITIVE_INFINITY;
            require(maxAspects[s] > 0, "maxAspect must be positive");
            Map<String, Object> regions = Json.object(set.get("regions"), "hud regions");
            List<String> here = new ArrayList<>(regions.keySet());
            require(!here.isEmpty() && here.size() <= MAX_REGIONS, "1..10 regions");
            if (names == null) names = here;
            require(names.equals(here), "every region set names the same regions in the same order");
            float[] uv = new float[here.size() * 4];
            for (int i = 0; i < here.size(); i++) {
                require(here.get(i).matches("[A-Za-z0-9_]{1,32}"), "invalid region name");
                List<Object> r = Json.array(regions.get(here.get(i)), "hud region");
                require(r.size() == 4, "region needs [u0, v0, u1, v1]");
                for (int k = 0; k < 4; k++) {
                    double v = number(r.get(k));
                    require(v >= 0 && v <= 1, "region outside [0, 1]");
                    uv[i * 4 + k] = (float) v;
                }
                require(uv[i * 4 + 2] > uv[i * 4] && uv[i * 4 + 3] > uv[i * 4 + 1], "region is empty");
            }
            sets[s] = uv;
        }
        return new Hud(tile, stride, Collections.unmodifiableList(names), maxAspects, sets, Collections.emptyMap());
    }

    private static Set<String> keySet(Object json, String what) {
        Set<String> out = new LinkedHashSet<>();
        for (Object item : Json.array(json, "behavior " + what)) {
            String key = string(item);
            require(TouchLayout.buttonId(key) && TouchPad.buttonBit(key) >= 0, what + " names an unknown key");
            out.add(key);
        }
        return Collections.unmodifiableSet(out);
    }

    private static int keyMask(Set<String> keys) {
        int mask = 0;
        for (String key : keys) mask |= 1 << TouchPad.buttonBit(key);
        return mask;
    }

    /**
     * Which page shows: "auto" follows autoPage (starting on its otherwise page), or the player locks one.
     * Without autoPage the first page shows and the menu only cycles locked pages.
     */
    static final class PageState {
        private final TouchBehavior behavior;
        private java.util.function.LongSupplier clock = System::nanoTime;
        private String locked;        // null = auto
        private String autoCurrent;
        private int positive, negative;
        private long leaveGuardUntil;   // 0 = inactive; ignores stale positive samples after a leaveKey switch

        PageState(TouchBehavior behavior) {
            if (behavior.pages.isEmpty()) throw new IllegalArgumentException("behavior: no pages");
            this.behavior = behavior;
            if (behavior.autoPage == null) locked = behavior.pages.get(0).id;
            else autoCurrent = behavior.autoPage.otherwise;
        }

        /** Host tests drive time; production reads System.nanoTime. */
        void setClock(java.util.function.LongSupplier clock) { this.clock = clock; }

        boolean auto() { return locked == null; }
        String page() { return locked != null ? locked : autoCurrent; }

        /**
         * Physical key release (Npad bit mask): if auto mode is on autoPage.page and a declared leaveKey was
         * released, switch immediately to otherwise and guard briefly against stale pre-transition HUD frames.
         * If on otherwise and an enterKey was released, drop any remaining guard so HUD confirmation is immediate.
         * Returns true when the active page changed.
         */
        boolean onKeysReleased(int releasedMask) {
            AutoPage a = behavior.autoPage;
            if (a == null || !auto() || releasedMask == 0) return false;
            if (autoCurrent.equals(a.page) && (releasedMask & a.leaveKeyMask) != 0) {
                autoCurrent = a.otherwise;
                positive = 0;
                negative = 0;
                if (a.leaveGuardMs > 0) {
                    long until = clock.getAsLong() + a.leaveGuardMs * 1_000_000L;
                    leaveGuardUntil = until == 0 ? 1 : until;
                } else {
                    leaveGuardUntil = 0;
                }
                return true;
            }
            if (autoCurrent.equals(a.otherwise) && (releasedMask & a.enterKeyMask) != 0) {
                leaveGuardUntil = 0;
                negative = 0;
            }
            return false;
        }

        /** One HUD sample while auto: true when the auto page changed. Locked pages ignore samples but keep counting. */
        boolean sample(boolean present) {
            AutoPage a = behavior.autoPage;
            if (a == null) return false;
            String before = page();
            if (leaveGuardUntil != 0) {
                if (clock.getAsLong() - leaveGuardUntil < 0) {
                    if (!present) {
                        // The expected non-HUD screen has arrived, flushing stale frames: guard fulfilled.
                        leaveGuardUntil = 0;
                        positive = 0;
                        negative = a.leave;
                    }
                    return false;
                }
                leaveGuardUntil = 0;
            }
            if (present) { negative = 0; if (++positive >= a.enter) autoCurrent = a.page; }
            else { positive = 0; if (++negative >= a.leave) autoCurrent = a.otherwise; }
            return !before.equals(page());
        }

        /** Menu: auto -> each page locked in order -> auto (no auto step without autoPage). Returns the new page. */
        String cycle() {
            List<Page> pages = behavior.pages;
            leaveGuardUntil = 0;
            if (locked == null) locked = pages.get(0).id;
            else {
                int i = 0;
                while (!pages.get(i).id.equals(locked)) i++;
                if (i + 1 < pages.size()) locked = pages.get(i + 1).id;
                else locked = behavior.autoPage != null ? null : pages.get(0).id;
            }
            return page();
        }
    }

    private static Map<String, Object> fields(Object value, String what, String... names) {
        Map<String, Object> object = Json.object(value, "behavior " + what);
        require(new HashSet<>(Arrays.asList(names)).containsAll(object.keySet()), "unknown field in " + what);
        return object;
    }

    private static boolean bool(Map<String, Object> o, String key) {
        if (!o.containsKey(key)) return false;
        require(o.get(key) instanceof Boolean, key + " must be true or false");
        return (Boolean) o.get(key);
    }

    private static String string(Object value) {
        require(value instanceof String, "expected a string");
        return (String) value;
    }

    private static double number(Object value) {
        require(value instanceof Number && Double.isFinite(((Number) value).doubleValue()), "expected a number");
        return ((Number) value).doubleValue();
    }

    private static int integer(Object value, int min, int max) {
        double v = number(value);
        require(v == Math.rint(v) && v >= min && v <= max, "integer out of range");
        return (int) v;
    }

    private static void require(boolean condition, String message) {
        if (!condition) throw new IllegalArgumentException("behavior: " + message);
    }

    @Override public String toString() {
        return String.format(Locale.ROOT, "behavior(opacity=%s minPress=%d pages=%d auto=%b hud=%b)",
                opacityPercent, minPressMs, pages.size(), autoPage != null, hud != null);
    }
}
