// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 出 iPhone / iPad 包缺 Metal 工具：开工前提示安装、装好接着出（12-15 #3235，只这一种方案）。期望手写（中、英界面各一遍）：
//   ① 缺 Metal 时点出包弹的窗：标题「需要先安装 Metal 开发工具」/「Install Metal developer tools first」，正文讲去「准备这台电脑」装、装好接着出；
//      两个按钮「返回」「去安装」，没有「仍然出包」类放行按钮；离屏截一张图。
//   ② 点「去安装」：窗关掉、回到欢迎页（第一步「准备这台电脑」列着 Metal 那一项），这一单先不出。
//   ③ 重查后 Metal 还缺：不出；重查后 Metal 就绪：自动接着出这一单（不用重选），只出一次。
//   ④ 点「返回」：这一单作废，之后 Metal 装好也不自己出。
// 负对照：AskInstallMetalAsync 的「去安装」不记这一单（afterMetalInstall 不赋值）→ ③ 的「就绪后接着出」不通。调用方核退出码 0 和末行「✓」。
using System.Reflection;
using Avalonia.Controls;
using Avalonia.Headless;
using Avalonia.Interactivity;
using Avalonia.Threading;
using Avalonia.VisualTree;
using S2Arm.Launcher;
using S2Arm.Launcher.Protocol;

static class MetalInstallProbe
{
    static string Report(bool metal) => "{\"schema\":1,\"ready\":true,\"checks\":[" +
        "{\"id\":\"host\",\"name\":\"Windows 64位宿主\",\"status\":\"ok\",\"ok\":true,\"message\":\"就绪\",\"code\":null,\"action\":null,\"blocking\":false}," +
        "{\"id\":\"metal\",\"name\":\"Metal 编译器（出 iPhone / iPad 包用）\",\"status\":\"" + (metal ? "ok" : "missing") + "\",\"ok\":" + (metal ? "true" : "false") +
        ",\"message\":\"x\",\"code\":null,\"action\":null,\"blocking\":false}]}";

    public static int Run(string outDir)
    {
        Directory.CreateDirectory(outDir);
        int fails = 0;
        void Check(string name, bool ok, string got = "") { Console.WriteLine($"{(ok ? "通" : "不通")} {name}{(ok ? "" : "（实际 " + got + "）")}"); if (!ok) fails++; }
        foreach (var lang in new[] { "zh-Hans", "en" })
        {
            var zh = lang == "zh-Hans";
            var w = new EnvironmentWindow { Width = 1280, Height = 900 };
            try
            {
                w.Show(); Dispatcher.UIThread.RunJobs();
                SetW(w, "language", lang);
                SetW(w, "report", EnvironmentReport.Parse(Report(false), 0));
                SetW(w, "page", "storage");
                CallW(w, "Render"); Dispatcher.UIThread.RunJobs();
                Check($"[{lang}] 缺 Metal 判得出", (bool)GetW(w, "MetalMissing")!);

                Window? Open(Action proceed)
                {
                    _ = (Task)CallW(w, "AskInstallMetalAsync", "Alpha Probe Game", (object)proceed)!;
                    Window? d = null;
                    for (int i = 0; i < 200 && d is null; i++) { Dispatcher.UIThread.RunJobs(); d = w.OwnedWindows.FirstOrDefault(); }
                    for (int i = 0; i < 20; i++) Dispatcher.UIThread.RunJobs();
                    return d;
                }
                Button? Btn(Window d, string id) => d.GetVisualDescendants().OfType<Button>().FirstOrDefault(b => Avalonia.Automation.AutomationProperties.GetAutomationId(b) == id);

                var started = 0;
                var dialog = Open(() => started++);
                Check($"[{lang}] 弹出提示窗", dialog is not null);
                if (dialog is null) continue;
                var texts = dialog.GetVisualDescendants().OfType<TextBlock>().Select(t => t.Text ?? "").ToList();
                var buttons = dialog.GetVisualDescendants().OfType<Button>().Select(b => b.Content?.ToString() ?? "").ToList();
                var all = string.Join(" | ", texts);
                Check($"[{lang}] 标题说需要先安装", texts.Contains(zh ? "需要先安装 Metal 开发工具" : "Install Metal developer tools first"), all);
                Check($"[{lang}] 正文讲去准备这台电脑装、装好接着出", zh ? all.Contains("准备这台电脑") && all.Contains("接着出这一款")
                                                                      : all.Contains("Prepare this PC") && all.Contains("continues exporting this game"), all);
                Check($"[{lang}] 两个按钮：返回 / 去安装", buttons.SequenceEqual(zh ? new[] { "返回", "去安装" } : new[] { "Back", "Install" }), string.Join(" | ", buttons));
                Check($"[{lang}] 没有放行按钮", !buttons.Any(b => b.Contains("仍然") || b.Contains("anyway", StringComparison.OrdinalIgnoreCase)), string.Join(" | ", buttons));
                var bmp = dialog.CaptureRenderedFrame();
                if (bmp is not null) { using var s = File.Create(Path.Combine(outDir, $"metal_install_{lang}.png")); bmp.Save(s); Console.WriteLine($"  saved: metal_install_{lang}.png"); }
                else Check($"[{lang}] 截到弹窗画面", false, "no frame");

                Btn(dialog, "export.nometal.install")?.RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
                for (int i = 0; i < 50; i++) Dispatcher.UIThread.RunJobs();
                Check($"[{lang}] 去安装：窗关掉", w.OwnedWindows.Count == 0);
                Check($"[{lang}] 去安装：回到欢迎页", (string)GetW(w, "page")! == "library" && (bool)GetW(w, "welcomeHome")!,
                      GetW(w, "page") + " / " + GetW(w, "welcomeHome"));
                Check($"[{lang}] 去安装：这一单先不出", started == 0, started.ToString());
                CallW(w, "ResumeAfterMetal");
                Check($"[{lang}] 重查后还缺：不出", started == 0, started.ToString());
                SetW(w, "report", EnvironmentReport.Parse(Report(true), 0));
                CallW(w, "ResumeAfterMetal");
                Check($"[{lang}] 重查后就绪：接着出这一单", started == 1, started.ToString());
                CallW(w, "ResumeAfterMetal");
                Check($"[{lang}] 只接着出一次", started == 1, started.ToString());

                SetW(w, "report", EnvironmentReport.Parse(Report(false), 0));
                var back = 0;
                var d2 = Open(() => back++);
                if (d2 is not null) Btn(d2, "export.nometal.later")?.RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
                for (int i = 0; i < 50; i++) Dispatcher.UIThread.RunJobs();
                SetW(w, "report", EnvironmentReport.Parse(Report(true), 0));
                CallW(w, "ResumeAfterMetal");
                Check($"[{lang}] 点返回：装好也不自己出", d2 is not null && back == 0, back.ToString());
            }
            catch (Exception e) { fails++; Console.WriteLine($"不通 {(e is TargetInvocationException { InnerException: { } x } ? x : e)}"); }
            finally { try { w.Close(); Dispatcher.UIThread.RunJobs(); } catch (Exception) { } }
        }
        Console.WriteLine($"{(fails == 0 ? "✓" : "✗")} 缺 Metal 提示安装、装好接着出：不通 {fails}");
        return fails == 0 ? 0 : 1;
    }

    static void SetW(object obj, string field, object? value)
    {
        var fi = obj.GetType().GetField(field, BindingFlags.NonPublic | BindingFlags.Instance);
        if (fi is not null) { fi.SetValue(obj, value); return; }
        var pi = obj.GetType().GetProperty(field, BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Public)
            ?? throw new MissingMemberException(field);
        pi.SetValue(obj, value);
    }

    static object? GetW(object obj, string field)
    {
        var fi = obj.GetType().GetField(field, BindingFlags.NonPublic | BindingFlags.Instance);
        if (fi is not null) return fi.GetValue(obj);
        return (obj.GetType().GetProperty(field, BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Public)
            ?? throw new MissingMemberException(field)).GetValue(obj);
    }

    static object? CallW(object obj, string method, params object[] args)
        => (obj.GetType().GetMethod(method, BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Public, args.Select(x => x is Action ? typeof(Action) : x.GetType()).ToArray())
            ?? throw new MissingMethodException(method)).Invoke(obj, args);
}
