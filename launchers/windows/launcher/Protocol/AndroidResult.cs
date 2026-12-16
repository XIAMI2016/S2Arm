// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System.Text.Json;

namespace S2Arm.Launcher.Protocol;

/// <summary>
/// 安卓出包结果页的选法（成功页、推到手机失败页；同 Mac launchers/macos/frontend/Sources/NX2Apple/AndroidResult.swift）。安卓结果单独一种写法，
/// 不复用 iPhone 的「导出…」那一套：手机上装一次通用 S2Arm 安卓 App，每款游戏只出两个文件 &lt;名字&gt;.s2arm + &lt;名字&gt;.img，
/// 拷进手机的「放这里导入」文件夹就能玩；启动器可选经 USB 调试把两个文件推过去。文案都在共享体验表 launcher.items（export.done.android.* / export.fail.android.*）。
/// </summary>
public static class AndroidResult
{
    /// <summary>推到手机失败码（作业层：只在请求带 installSerial、且确实是推送那步失败时出）</summary>
    public const string PushFailedCode = "android_install_failed";
    /// <summary>「打开下载页」：通用 S2Arm 安卓 App（S2Arm-Android.apk）挂在仓库发布页（同 Mac EnvironmentService.releases）</summary>
    public const string DownloadPage = "https://github.com/jhaizhou-ops/S2Arm/releases";
    /// <summary>作业层 facts.reason 的取值（推到手机失败）；认不出的按 other</summary>
    public static readonly string[] Reasons = ["unauthorized", "offline", "storage", "app_missing", "stalled", "other"];

    /// <summary>这一步是不是安卓（编排作业 step.platform）</summary>
    public static bool IsAndroid(string? platform) => platform == "android";

    /// <summary>状态行「· 平台」用哪个名字：安卓写安卓，其余照旧 iPhone / iPad</summary>
    public static string PlatformKey(string? platform) => IsAndroid(platform) ? "export.platform.android" : "export.platform.ios";

    /// <summary>「复制错误摘要」按哪个作业取记录：安卓 = android（pack/jobs/android_export.py），其余照旧 ipa</summary>
    public static string ReportOperation(string? platform) => IsAndroid(platform) ? "android" : "ipa";

    /// <summary>成功页副标题：推到手机了 →「已推到你的安卓手机」（打开 S2Arm 自动导入那句在正文）；没推 →「安卓包出好了」</summary>
    public static string Subtitle(string? installedSerial) =>
        string.IsNullOrEmpty(installedSerial) ? "export.done.android.built" : "export.done.android.pushed";

    /// <summary>推到手机失败页按 facts.reason 给的下一步；没有 reason（作业层没给 facts）或认不出按 other</summary>
    public static string ReasonKey(string? reason) => "export.fail.android.reason." + (Reasons.Contains(reason) ? reason : "other");

    /// <summary>两个文件的文件名（s2arm、img 路径取末段）；缺一个就 null（不写半句）</summary>
    public static (string S2arm, string Img)? FileNames(string? s2arm, string? img) =>
        string.IsNullOrEmpty(s2arm) || string.IsNullOrEmpty(img) ? null : (FileName(s2arm), FileName(img));

    /// <summary>两个文件所在的文件夹：作业层 folder；没给就取 s2arm 所在目录；都没有 null</summary>
    public static string? Folder(string? folder, string? s2arm) =>
        !string.IsNullOrEmpty(folder) ? folder : string.IsNullOrEmpty(s2arm) ? null : DirName(s2arm);

    /// <summary>推到手机失败诊断里最后一条 error 的机读事实 facts {reason, serial, s2arm, img, folder}（pack/jobs/core.py describe_failure 带进诊断）；没有为 null</summary>
    public static PushFacts Facts(JsonElement diagnostics)
    {
        if (diagnostics.ValueKind != JsonValueKind.Array) return new();
        JsonElement? facts = null;
        foreach (var d in diagnostics.EnumerateArray())
            if (d.ValueKind == JsonValueKind.Object && d.TryGetProperty("severity", out var s) && s.ValueKind == JsonValueKind.String && s.GetString() == "error")
                facts = d.TryGetProperty("facts", out var f) && f.ValueKind == JsonValueKind.Object ? f : null;
        if (facts is not { } x) return new();
        static string? Text(JsonElement e, string k) => e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String && v.GetString() is { Length: > 0 } t ? t : null;
        return new(Text(x, "reason"), Text(x, "serial"), Text(x, "s2arm"), Text(x, "img"), Text(x, "folder"));
    }

    /// <summary>推到手机失败的机读事实（作业层 facts）</summary>
    public readonly record struct PushFacts(string? Reason = null, string? Serial = null, string? S2arm = null, string? Img = null, string? Folder = null);

    // 路径按两种分隔符都认（作业层回报的是 Windows 路径，单测在 Mac / Linux 上也要算对）
    private static int LastSep(string p) => p.LastIndexOfAny(['/', '\\']);
    private static string FileName(string p) => p[(LastSep(p) + 1)..];
    private static string? DirName(string p) => LastSep(p) is var i and > 0 ? p[..i] : null;
}
