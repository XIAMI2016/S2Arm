// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System.Text.Json;
using S2Arm.Launcher.Protocol;

// 安卓出包结果页的选法（AndroidResult）：期望值按作业层接口约定手写（成功结果 {s2arm, img, folder, outputBytes, installedSerial}、
// android_install_failed 的 facts {reason, serial, s2arm, img, folder}），不跑被测实现推导。
public static class AndroidResultCases
{
    private static JsonElement Json(string text) => JsonDocument.Parse(text).RootElement.Clone();

    public static void Run(Action<bool, string> check)
    {
        // 成功结局：安卓字段读得到；iPhone 结局这些为 null
        var ended = ExportStream.Read(Json("""
{"type":"stepEnded","state":"running","step":{"gameId":"G1","platform":"android","task":"exp-1-1","index":1,"count":1},
 "outcome":{"state":"completed","message":"","outputPath":"D:\\lib\\Android\\G1","s2arm":"D:\\lib\\Android\\G1\\Alpha.s2arm","img":"D:\\lib\\Android\\G1\\Alpha.img","folder":"D:\\lib\\Android\\G1","outputBytes":5368709120,"installedSerial":"10AF4N00TA002NC"}}
"""));
        check(ended is ExportStream.Ended { Outcome: { S2arm: "D:\\lib\\Android\\G1\\Alpha.s2arm", Img: "D:\\lib\\Android\\G1\\Alpha.img", Folder: "D:\\lib\\Android\\G1", OutputBytes: 5368709120, InstalledSerial: "10AF4N00TA002NC" } },
            "android: stepEnded s2arm / img / folder / outputBytes / installedSerial");
        var ios = ExportStream.Read(Json("""{"type":"stepEnded","step":{"gameId":"G1","platform":"iphone"},"outcome":{"state":"completed","message":"","ipa":"D:\\x.ipa"}}"""));
        check(ios is ExportStream.Ended { Outcome: { S2arm: null, Img: null, Folder: null, OutputBytes: null, InstalledSerial: null } }, "android: iPhone outcome has no android fields");

        // 页面分支：安卓 / 别的平台
        check(AndroidResult.IsAndroid("android") && !AndroidResult.IsAndroid("iphone") && !AndroidResult.IsAndroid(null), "android: branch only for platform android");
        check(AndroidResult.PlatformKey("android") == "export.platform.android" && AndroidResult.PlatformKey("iphone") == "export.platform.ios" && AndroidResult.PlatformKey(null) == "export.platform.ios",
            "android: status row platform name");
        check(AndroidResult.ReportOperation("android") == "android" && AndroidResult.ReportOperation("iphone") == "ipa", "android: copy-report operation");

        // 副标题：推了 / 没推
        check(AndroidResult.Subtitle("10AF4N00TA002NC") == "export.done.android.pushed", "android: pushed");
        check(AndroidResult.Subtitle(null) == "export.done.android.built" && AndroidResult.Subtitle("") == "export.done.android.built", "android: not pushed");

        // 推到手机失败：码名不变；六种 reason 各自一句；adb install 才有的 rejected / signature 已删，落 other；没给按 other
        check(AndroidResult.PushFailedCode == "android_install_failed", "android: push-failed code name unchanged");
        foreach (var r in new[] { "unauthorized", "offline", "storage", "app_missing", "stalled", "other" })
            check(AndroidResult.ReasonKey(r) == "export.fail.android.reason." + r, "android: reason " + r);
        foreach (var gone in new[] { "rejected", "signature", "bogus" })
            check(AndroidResult.ReasonKey(gone) == "export.fail.android.reason.other", "android: reason " + gone + " → other");
        check(AndroidResult.ReasonKey(null) == "export.fail.android.reason.other", "android: missing reason → other");
        check(AndroidResult.DownloadPage == "https://github.com/jhaizhou-ops/S2Arm/releases", "android: download page is the repo releases page");

        // facts 从子作业终态诊断里取：最后一条 error 的 facts；前面的警告不算
        var diags = Json("""
[{"code":"x_warn","severity":"warning","facts":{"reason":"storage","serial":"OLD"}},
 {"code":"android_install_failed","severity":"error","summary":"x","facts":{"reason":"app_missing","serial":"10AF4N00TA002NC","s2arm":"D:\\lib\\Android\\G1\\Alpha.s2arm","img":"D:\\lib\\Android\\G1\\Alpha.img","folder":"D:\\lib\\Android\\G1"}}]
""");
        check(AndroidResult.Facts(diags) == new AndroidResult.PushFacts("app_missing", "10AF4N00TA002NC", "D:\\lib\\Android\\G1\\Alpha.s2arm", "D:\\lib\\Android\\G1\\Alpha.img", "D:\\lib\\Android\\G1"),
            "android: facts from the last error diagnostic");
        check(AndroidResult.Facts(Json("""[{"code":"android_install_failed","severity":"error","facts":{"reason":"offline","serial":"S","folder":null}}]""")) == new AndroidResult.PushFacts("offline", "S"), "android: null facts fields → null");
        check(AndroidResult.Facts(Json("""[{"code":"job_failed","severity":"error"}]""")) == default, "android: no facts → nulls");
        check(AndroidResult.Facts(default) == default, "android: no diagnostics → nulls");

        // 两个文件名、所在文件夹（folder 优先，没有取 s2arm 所在目录；Windows / POSIX 分隔符都认）
        check(AndroidResult.FileNames("D:\\lib\\Android\\G1\\Alpha.s2arm", "D:\\lib\\Android\\G1\\Alpha.img") == ("Alpha.s2arm", "Alpha.img"), "android: file names (Windows path)");
        check(AndroidResult.FileNames("/lib/Android/G1/Alpha.s2arm", "/lib/Android/G1/Alpha.img") == ("Alpha.s2arm", "Alpha.img"), "android: file names (POSIX path)");
        check(AndroidResult.FileNames("D:\\x\\Alpha.s2arm", null) is null && AndroidResult.FileNames("", "D:\\x\\Alpha.img") is null, "android: one file missing → null");
        check(AndroidResult.Folder("D:\\lib\\Android\\G1", "E:\\other\\Alpha.s2arm") == "D:\\lib\\Android\\G1", "android: folder wins");
        check(AndroidResult.Folder(null, "D:\\lib\\Android\\G1\\Alpha.s2arm") == "D:\\lib\\Android\\G1" && AndroidResult.Folder("", "D:\\lib\\Android\\G1\\Alpha.s2arm") == "D:\\lib\\Android\\G1", "android: no folder → s2arm's dir");
        check(AndroidResult.Folder(null, null) is null, "android: neither → null");

        // 结构：安卓成功 / 推到手机失败那两段里没有 iPhone 的「导出…」、签名、Impactor（读 App 源码，只拷不编）
        var src = File.ReadAllText(Path.Combine(AppContext.BaseDirectory, "AppSource", "ExportPages.cs"));
        string Between(string from, string to) { var a = src.IndexOf(from, StringComparison.Ordinal); var b = a < 0 ? -1 : src.IndexOf(to, a, StringComparison.Ordinal); return a < 0 || b < 0 ? "" : src[a..b]; }
        var success = Between("if (android)\n            {\n                // 安卓主按钮", "else\n            {\n            // 主按钮只有「导出…」");
        var failure = Between("if (pushFailed)\n            {", "var retry = Action(\"progress.again\"");
        var howto = Between("private Control AndroidNext()", "private void RepushAndroid(");
        check(success.Length > 0 && failure.Length > 0 && howto.Length > 0, "android: success / failure / how-to blocks found in ExportPages.cs");
        // 旧的出 APK + adb 装机说法从结构上删掉：三段里不再有 APK、USB 调试五步、手机桌面图标、重新装到手机
        foreach (var old in new[] { "apk", "howto.4", "howto.5", "howto.again", "howto.usb3", "done.android.open", "reinstall", "installedModel" })
            check(!(success + failure + howto).Contains(old, StringComparison.OrdinalIgnoreCase), "android: no old APK / adb-install wording (" + old + ")");
        foreach (var bad in new[] { "library.hero.export", "OpenExport", "export.run.view", "Impactor", "sign", "progress.again", "reveal_ipa", "trust" })
            check(!(success + failure + howto).Contains(bad, StringComparison.OrdinalIgnoreCase), "android: no iOS flow in the android result blocks (" + bad + ")");
    }
}
