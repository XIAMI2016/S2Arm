// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Declarative tests on small tiles read back from the game image (touch layout behaviour "hud").
 * The tiles arrive as one RGBA8 strip, count * tile pixels wide and tile pixels high, tile i at x = i * tile
 * (NativeBridge.pollHudIcons). A rule names a tile by its region name and compares one pixel statistic
 * with a bound; rules combine with all / any / not. No Android types: host tests feed synthetic strips.
 *
 * Leaf: {"region": name, "metric": m, "min": n, "max": n, "pixel": {...}} (min and/or max; pixel only for match).
 * Metrics, all over the same sample grid (inner margin tile/8, step tile/16):
 *   match     fraction of samples whose pixel passes "pixel" (0..1)
 *   lumaMean  mean luma (0..255), luma = (77 r + 150 g + 29 b) >> 8
 *   lumaStd   standard deviation of luma
 *   lumaP95   95th percentile of luma
 *   edgeMean  mean of |luma - right neighbour| + |luma - lower neighbour| (neighbours max(2, step) away)
 * Pixel ranges (inclusive [lo, hi]): r g b, rg = r - g, rb = r - b, gb = g - b, chroma = max - min, max, luma.
 */
final class HudRule {
    private HudRule() { }

    /** One strip of tiles. */
    static final class Frame {
        final ByteBuffer rgba;
        final int count, tile;
        Frame(ByteBuffer rgba, int count, int tile) {
            if (rgba == null || count <= 0 || tile <= 0 || rgba.capacity() < count * tile * tile * 4)
                throw new IllegalArgumentException("hud: strip smaller than count * tile * tile * 4");
            this.rgba = rgba; this.count = count; this.tile = tile;
        }
    }

    interface Node { boolean test(Frame frame); }

    static final String[] METRICS = {"match", "lumaMean", "lumaStd", "lumaP95", "edgeMean"};
    private static final String[] CHANNELS = {"r", "g", "b", "rg", "rb", "gb", "chroma", "max", "luma"};

    /** regions: region name -> tile index. Unknown fields, regions or metrics are rejected. */
    static Node parse(Object json, Map<String, Integer> regions) {
        Map<String, Object> o = Json.object(json, "hud rule");
        if (o.size() == 1 && o.containsKey("all")) return combine(o.get("all"), regions, true);
        if (o.size() == 1 && o.containsKey("any")) return combine(o.get("any"), regions, false);
        if (o.size() == 1 && o.containsKey("not")) {
            Node inner = parse(o.get("not"), regions);
            return frame -> !inner.test(frame);
        }
        return leaf(o, regions);
    }

    private static Node combine(Object list, Map<String, Integer> regions, boolean all) {
        List<Object> items = Json.array(list, "hud rule list");
        require(!items.isEmpty() && items.size() <= 32, "rule list needs 1..32 items");
        List<Node> nodes = new ArrayList<>();
        for (Object item : items) nodes.add(parse(item, regions));
        Node[] n = nodes.toArray(new Node[0]);
        return all ? frame -> { for (Node x : n) if (!x.test(frame)) return false; return true; }
                   : frame -> { for (Node x : n) if (x.test(frame)) return true; return false; };
    }

    private static Node leaf(Map<String, Object> o, Map<String, Integer> regions) {
        Set<String> allowed = new HashSet<>(Arrays.asList("region", "metric", "min", "max", "pixel"));
        require(allowed.containsAll(o.keySet()), "unknown field in rule");
        require(o.get("region") instanceof String && regions.containsKey(o.get("region")), "rule names an unknown region");
        int region = regions.get(o.get("region"));
        require(o.get("metric") instanceof String && Arrays.asList(METRICS).contains(o.get("metric")), "unknown metric");
        String metric = (String) o.get("metric");
        require(o.containsKey("min") || o.containsKey("max"), "rule needs min or max");
        double min = o.containsKey("min") ? number(o.get("min")) : Double.NEGATIVE_INFINITY;
        double max = o.containsKey("max") ? number(o.get("max")) : Double.POSITIVE_INFINITY;
        require(min <= max, "min above max");
        int[] pixel = null;
        if ("match".equals(metric)) {
            require(o.containsKey("pixel"), "match needs pixel");
            pixel = pixel(o.get("pixel"));
        } else require(!o.containsKey("pixel"), "pixel only for match");
        int[] p = pixel;
        return frame -> {
            double v = measure(frame, region, metric, p);
            return v >= min && v <= max;
        };
    }

    /** {lo, hi} pairs in CHANNELS order; an absent channel is unbounded. */
    private static int[] pixel(Object json) {
        Map<String, Object> o = Json.object(json, "hud pixel");
        require(!o.isEmpty() && Arrays.asList(CHANNELS).containsAll(o.keySet()), "unknown pixel channel");
        int[] out = new int[CHANNELS.length * 2];
        for (int i = 0; i < CHANNELS.length; i++) {
            out[2 * i] = -256; out[2 * i + 1] = 256;
            if (!o.containsKey(CHANNELS[i])) continue;
            List<Object> range = Json.array(o.get(CHANNELS[i]), "pixel range");
            require(range.size() == 2, "pixel range needs [lo, hi]");
            double lo = number(range.get(0)), hi = number(range.get(1));
            require(lo >= -255 && hi <= 255 && lo <= hi && lo == Math.rint(lo) && hi == Math.rint(hi), "pixel range out of bounds");
            out[2 * i] = (int) lo; out[2 * i + 1] = (int) hi;
        }
        return out;
    }

    static int luma(int r, int g, int b) { return (r * 77 + g * 150 + b * 29) >> 8; }

    /** One statistic of tile region (see the class comment). */
    static double measure(Frame f, int region, String metric, int[] pixel) {
        if (region < 0 || region >= f.count) throw new IllegalArgumentException("hud: region outside the strip");
        int tile = f.tile, stride = f.count * tile * 4, base = region * tile * 4;
        int margin = Math.max(2, tile / 8), step = Math.max(1, tile / 16);
        if ("edgeMean".equals(metric)) {
            int d = Math.max(2, step), samples = 0;
            long sum = 0;
            for (int y = margin; y < tile - margin - d; y += step)
                for (int x = margin; x < tile - margin - d; x += step) {
                    int l = lumaAt(f.rgba, base, stride, x, y);
                    sum += Math.abs(l - lumaAt(f.rgba, base, stride, x + d, y)) + Math.abs(l - lumaAt(f.rgba, base, stride, x, y + d));
                    samples++;
                }
            return samples == 0 ? 0 : (double) sum / samples;
        }
        int samples = 0, hits = 0;
        long sum = 0, sum2 = 0;
        int[] histogram = "lumaP95".equals(metric) ? new int[256] : null;
        for (int y = margin; y < tile - margin; y += step)
            for (int x = margin; x < tile - margin; x += step) {
                int at = base + y * stride + x * 4;
                int r = f.rgba.get(at) & 0xFF, g = f.rgba.get(at + 1) & 0xFF, b = f.rgba.get(at + 2) & 0xFF;
                int l = luma(r, g, b);
                samples++; sum += l; sum2 += (long) l * l;
                if (histogram != null) histogram[l]++;
                if (pixel != null && passes(pixel, r, g, b, l)) hits++;
            }
        if (samples == 0) return 0;
        switch (metric) {
            case "match": return (double) hits / samples;
            case "lumaMean": return (double) sum / samples;
            case "lumaStd": {
                double mean = (double) sum / samples;
                return Math.sqrt(Math.max(0, (double) sum2 / samples - mean * mean));
            }
            default: {   // lumaP95: smallest luma with at least 95% of the samples at or below it
                int target = (samples * 95 + 99) / 100, seen = 0;
                for (int v = 0; v < 256; v++) { seen += histogram[v]; if (seen >= target) return v; }
                return 255;
            }
        }
    }

    private static boolean passes(int[] p, int r, int g, int b, int l) {
        int max = Math.max(r, Math.max(g, b)), min = Math.min(r, Math.min(g, b));
        int[] v = {r, g, b, r - g, r - b, g - b, max - min, max, l};
        for (int i = 0; i < v.length; i++) if (v[i] < p[2 * i] || v[i] > p[2 * i + 1]) return false;
        return true;
    }

    private static int lumaAt(ByteBuffer rgba, int base, int stride, int x, int y) {
        int at = base + y * stride + x * 4;
        return luma(rgba.get(at) & 0xFF, rgba.get(at + 1) & 0xFF, rgba.get(at + 2) & 0xFF);
    }

    private static double number(Object value) {
        require(value instanceof Number && Double.isFinite(((Number) value).doubleValue()), "rule bound must be a number");
        return ((Number) value).doubleValue();
    }

    private static void require(boolean condition, String message) {
        if (!condition) throw new IllegalArgumentException("hud: " + message);
    }
}
