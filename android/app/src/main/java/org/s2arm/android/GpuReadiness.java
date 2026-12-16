package org.s2arm.android;

import android.content.Context;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * GPU 就绪检查：读原生写下的设备档案 files/devprofile/*.json（capprobe 的事实快照：GPU/驱动身份、
 * Vulkan 扩展与特性、内存、子组、系统信息）和 files/capprobe/*.json 的判定，整理成一页可复制的报告。
 * 只读、不改任何开关；目的是把「有声音黑屏 / 画坏」这类问题在开跑前就能对症（Peanuts 的 readiness 同一思路）。
 */
final class GpuReadiness {
    static final class Report {
        boolean empty = true;
        String profile = "", provenance = "", model = "", soc = "", android = "";
        String gpu = "", vendor = "", device = "", driver = "", driverId = "", api = "";
        String selected = "";
        String gsVerdict = "", tessVerdict = "", probeSource = "";
        final List<String[]> checks = new ArrayList<>();   // {ok|warn|info, 名称, 说明}
    }

    private GpuReadiness() { }

    static Report build(Context context) {
        Report report = new Report();
        File profile = newest(new File(context.getFilesDir(), "devprofile"));
        if (profile == null) return report;
        JSONObject root;
        try {
            root = new JSONObject(new String(Files.readAllBytes(profile.toPath()), StandardCharsets.UTF_8));
        } catch (Exception unreadable) {
            return report;
        }
        report.empty = false;
        report.profile = profile.getName();
        String selected = GpuDriverImport.current(context);
        report.selected = selected == null ? context.getString(R.string.gpu_readiness_system) : selected;
        report.provenance = root.optString("provenance", "");
        JSONObject model = root.optJSONObject("model");
        if (model != null) {
            report.model = model.optString("model", "");
            report.soc = model.optString("socModel", "");
            report.android = model.optString("androidRelease", "");
        }
        JSONObject identity = root.optJSONObject("identity");
        if (identity != null) {
            report.gpu = identity.optString("deviceName", "");
            report.vendor = identity.optString("vendorId", "");
            report.device = identity.optString("deviceId", "");
            report.driver = identity.optString("driverName", "");
            report.driverId = String.valueOf(identity.optInt("driverId", -1));
        }
        JSONObject api = root.optJSONObject("api");
        if (api != null) report.api = api.optString("version", "");
        JSONObject vulkan = root.optJSONObject("vulkan");
        JSONObject features = vulkan == null ? null : vulkan.optJSONObject("features");
        JSONObject extensions = vulkan == null ? null : vulkan.optJSONObject("extensions");
        JSONObject properties = vulkan == null ? null : vulkan.optJSONObject("properties");
        JSONObject limits = properties == null ? null : properties.optJSONObject("limits");

        check(report, features, "memoryMapPlaced", "显存放置映射（placed maps）", true);
        check(report, features, "memoryMapRangePlaced", "放置映射（范围）", false);
        check(report, features, "textureCompressionBC", "BC 纹理", true);
        check(report, features, "textureCompressionASTC_LDR", "ASTC 纹理", true);
        check(report, features, "geometryShader", "几何着色器", true);
        check(report, features, "tessellationShader", "细分着色器", true);
        check(report, features, "shaderFloat64", "着色器 float64", false);
        check(report, features, "timelineSemaphore", "时间线信号量", true);
        check(report, features, "swapchainMaintenance1", "交换链维护 1", false);
        check(report, features, "hostQueryReset", "主机查询重置", false);
        check(report, features, "pipelineCreationCacheControl", "管线缓存控制", false);
        check(report, features, "runtimeDescriptorArray", "运行时描述符数组", true);
        check(report, features, "descriptorBindingPartiallyBound", "部分绑定描述符", true);
        if (extensions != null) {
            int on = extensions.optInt("VK_EXT_conditional_rendering", 0)
                + extensions.optInt("VK_KHR_dynamic_rendering", 0)
                + extensions.optInt("VK_EXT_map_memory_placed", 0);
            report.checks.add(new String[] {on == 3 ? "ok" : "warn", "关键扩展",
                "conditional_rendering " + extensions.optInt("VK_EXT_conditional_rendering", 0)
                + " / dynamic_rendering " + extensions.optInt("VK_KHR_dynamic_rendering", 0)
                + " / map_memory_placed " + extensions.optInt("VK_EXT_map_memory_placed", 0)});
        }
        if (properties != null) {
            report.checks.add(new String[] {"info", "子组大小", String.valueOf(properties.optInt("subgroupSize", 0))});
        }
        long max = properties == null ? 0 : properties.optLong("maxMemoryAllocationSize", 0);
        if (max == 0 && limits != null) max = limits.optLong("maxMemoryAllocationSize", 0);
        if (max > 0) report.checks.add(new String[] {"info", "单次分配上限", (max >> 20) + " MB"});

        JSONObject probe = newestJson(new File(context.getFilesDir(), "capprobe"));
        if (probe != null) {
            report.probeSource = probe.optString("source", "");
            JSONObject verdict = probe.optJSONObject("verdict");
            if (verdict != null) {
                report.gsVerdict = verdict.optString("gs_occlusion", "");
                report.tessVerdict = verdict.optString("tess_occlusion", "");
            }
        }
        return report;
    }

    private static void check(Report report, JSONObject features, String key, String label, boolean important) {
        if (features == null || !features.has(key)) return;
        int value = features.optInt(key, 0);
        report.checks.add(new String[] {value == 1 ? "ok" : important ? "warn" : "info", label, value == 1 ? "支持" : "不支持"});
    }

    /** 报告文本：给弹窗显示，也给「复制」与调试日志用。 */
    static String text(Report report) {
        if (report.empty) return "";
        StringBuilder out = new StringBuilder();
        line(out, "GPU", report.gpu + "  (" + report.vendor + " / " + report.device + ")");
        line(out, "驱动", report.driver + "  id=" + report.driverId);
        line(out, "Vulkan", report.api);
        line(out, "设备", report.model + "  " + report.soc + "  Android " + report.android);
        line(out, "档案", report.profile + "  (" + report.provenance + ")");
        line(out, "当前选择", report.selected);
        if (!report.gsVerdict.isEmpty() || !report.tessVerdict.isEmpty())
            line(out, "GS 探测", "gs=" + report.gsVerdict + " tess=" + report.tessVerdict + " source=" + report.probeSource);
        out.append('\n');
        for (String[] row : report.checks) {
            String mark = row[0].equals("ok") ? "✔" : row[0].equals("warn") ? "✘" : "·";
            line(out, mark + " " + row[1], row[2]);
        }
        return out.toString();
    }

    private static void line(StringBuilder out, String key, String value) {
        out.append(String.format(Locale.ROOT, "%-14s %s%n", key, value));
    }

    private static File newest(File dir) {
        File[] files = dir.listFiles((d, name) -> name.endsWith(".json"));
        if (files == null || files.length == 0) return null;
        File best = null;
        for (File file : files) if (best == null || file.lastModified() > best.lastModified()) best = file;
        return best;
    }

    private static JSONObject newestJson(File dir) {
        File file = newest(dir);
        if (file == null) return null;
        try {
            return new JSONObject(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8));
        } catch (Exception unreadable) {
            return null;
        }
    }
}