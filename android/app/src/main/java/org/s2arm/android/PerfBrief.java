package org.s2arm.android;

import java.util.Locale;

/**
 * 局内 FPS 浮层那一行（#528 第 15 项第二片）：「NN 帧 · X.X GB」，写法同 iOS / Mac 简版性能浮层（runtime/src/hud.c s2a_hud_brief）。
 * 帧数是游戏帧成功提交速率。内存取匿名常驻量与客体背板已分配空间之和。
 * 读不到的一段显示「—」，不显示 0。
 * 不依赖 Android，宿主单测 PerfBriefTest 直接测；显示由 FrameRateOverlay 做。
 */
final class PerfBrief {
    static final String NONE = "—";
    private PerfBrief() {}

    /** Linux status reports RssAnon in KiB, independently of the host page size. */
    static long anonKb(String status) {
        if (status == null) return -1;
        for (String line : status.split("\n")) {
            if (!line.startsWith("RssAnon:")) continue;
            String[] fields = line.substring("RssAnon:".length()).trim().split("\\s+");
            if (fields.length != 2 || !fields[1].equals("kB") || !fields[0].matches("[0-9]+")) return -1;
            try {
                return Long.parseLong(fields[0]);
            } catch (NumberFormatException e) {
                return -1;
            }
        }
        return -1;
    }

    /** 内存一段：GB 一位小数（1 GB = 1024³ 字节，同 hud.c 的 phys_footprint / 1073741824.0）；kb < 0（读不到）显示「—」。 */
    static String memText(long memoryKb) {
        return memoryKb < 0 ? NONE : String.format(Locale.ROOT, "%.1f GB", memoryKb / 1048576.0);
    }

    /** 帧数一段：四舍五入到整数（同 hud.c 的整数帧数）；没有读数（NaN、负数）显示「—」。 */
    static String fpsText(double fps) {
        return Double.isNaN(fps) || fps < 0 ? NONE : Long.toString(Math.round(fps));
    }

    /** 电池温度：BatteryManager.EXTRA_TEMPERATURE 是十分之一摄氏度；读不到（TEMP_NONE）显示「—」。 */
    static final int TEMP_NONE = Integer.MIN_VALUE;
    static String tempText(int tenthsC) {
        return tenthsC == TEMP_NONE ? NONE : String.format(Locale.ROOT, "%.1f℃", tenthsC / 10.0);
    }

    /** 热状态档：PowerManager.THERMAL_STATUS_NONE(0)…SHUTDOWN(6) 对资源 thermal_levels 的 7 项；档外 / 读不到（-1）显示「—」。 */
    static String thermalText(String[] levels, int status) {
        return levels != null && status >= 0 && status < levels.length ? levels[status] : NONE;
    }

    /** 第二行（#2993）：format 是资源 fps_overlay_thermal，中文「电池 %1$s · 发热 %2$s」。CPU / GPU 温度与占用、分项功耗不显示：
     *  安卓 12 起普通 App 读不到 /sys 下的这些节点，多数机型只会显示「—」。 */
    static String thermalLine(String format, String[] levels, int tenthsC, int status) {
        return String.format(Locale.ROOT, format, tempText(tenthsC), thermalText(levels, status));
    }

    /** 浮层位置（偏好 display/fps_pos）：0 上中（缺省，原位置）、1 左上、2 右上、3 左下、4 右下；档外按 0。 */
    static final int POS_TOP = 0, POS_TOP_START = 1, POS_TOP_END = 2, POS_BOTTOM_START = 3, POS_BOTTOM_END = 4;
    static int position(int stored) { return stored >= POS_TOP && stored <= POS_BOTTOM_END ? stored : POS_TOP; }
    static boolean atBottom(int pos) { return pos == POS_BOTTOM_START || pos == POS_BOTTOM_END; }

    /** 整行。format 是资源 fps_overlay_brief：中文「%1$s 帧 · %2$s」、英文「%1$s FPS · %2$s」，逐字对 s2a_ui_text.h 的 S2A_UI_HUD_BRIEF(_EN)。 */
    static String line(String format, double fps, long memoryKb) {
        return String.format(Locale.ROOT, format, fpsText(fps), memText(memoryKb));
    }
}
