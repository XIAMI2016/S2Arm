// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using System.Diagnostics;
using S2Arm.Launcher.Protocol;

namespace S2Arm.Launcher;

/// <summary>Linux 离线着色器设置：Darling 随 AppImage 带；Apple Metal Toolchain 一键下载（编译着色器用的是苹果的工具）。</summary>
public sealed partial class EnvironmentWindow
{
    private string L(string zh, string en) => language.StartsWith("zh", StringComparison.OrdinalIgnoreCase) ? zh : en;

    private Control LinuxMetalCard()
    {
        var panel = new StackPanel { Spacing = 8 };
        panel.Children.Add(Label(L("离线着色器", "Offline shaders"), 16));
        panel.Children.Add(new TextBlock
        {
            Text = L("出 iPhone 包时预先编好 Metal 着色器，首局不卡。需要一次下载 Apple 的 Metal Toolchain（约 840 MB，解压后约 240 MB）。编译着色器用的是苹果的工具。",
                     "Precompile Metal shaders while packing so the first launch does not stutter. This downloads Apple's Metal Toolchain (about 840 MB downloaded, about 240 MB installed) once. The shader compiler is Apple's tool."),
            FontSize = 13, Foreground = Brush.Parse("#A8A6A1"), TextWrapping = TextWrapping.Wrap
        });
        var status = new TextBlock { FontSize = 13, Foreground = Ink, TextWrapping = TextWrapping.Wrap };
        if (report is not null)
        {
            foreach (var check in report.Checks)
            {
                if (check.Id != "metal") continue;
                status.Text = B(check.Message);
                status.Foreground = check.Status == "ok" ? Ink : Brush.Parse("#F0C674");
                break;
            }
        }
        panel.Children.Add(status);
        var bar = new ProgressBar { Minimum = 0, Maximum = 100, Height = 6, IsVisible = false };
        Avalonia.Automation.AutomationProperties.SetAutomationId(bar, "metal.progress");
        panel.Children.Add(bar);
        Button install = null!;
        install = LinuxAction("metal.install", L("下载并安装离线着色器", "Download and install offline shaders"),
            async () => await InstallMetalAsync(status, bar, install), !busy && !libraryBusy);
        install.HorizontalAlignment = HorizontalAlignment.Left;
        panel.Children.Add(install);
        return Card(panel);
    }

    /// <summary>Linux 专用按钮：文案是这一页自己的（不进共享登记表，免得只改 Windows 那边的文案表）。</summary>
    private Button LinuxAction(string id, string text, Action handler, bool enabled = true)
    {
        var button = new Button
        {
            Content = text, IsEnabled = enabled, Padding = new Thickness(16, 9),
            Background = Brush.Parse("#29292D"), Foreground = Ink, CornerRadius = new CornerRadius(8)
        };
        Avalonia.Automation.AutomationProperties.SetAutomationId(button, id);
        button.Click += (_, _) => handler();
        return button;
    }

    private async Task InstallMetalAsync(TextBlock status, ProgressBar bar, Button install)
    {
        var script = Path.Combine(paths.Engine, "pack", "metal", "toolchain.py");
        if (!File.Exists(script) || EnvironmentProbe.BundleIncomplete(paths))
        {
            status.Text = L("应用内置引擎缺少下载器，请安装最新版 S2Arm。", "The bundled engine has no downloader; install the latest S2Arm.");
            return;
        }
        install.IsEnabled = false;
        bar.IsVisible = bar.IsIndeterminate = true;
        status.Text = L("正在连接 Apple 下载…", "Connecting to Apple…");
        // 与作业、环境检查同一个起法：先 source Runtime/s2arm_env.sh（随包 python / ipsw / 7z 的 PATH，系统没有证书包时的 SSL_CERT_FILE），
        //   界面进程自己不带这套环境（AppRun 只导出 S2A_UI_RUNTIME / S2A_APPIMAGE_DIR / tools PATH）
        var info = new ProcessStartInfo("/bin/sh")
        {
            UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true,
            WorkingDirectory = paths.Engine, StandardOutputEncoding = System.Text.Encoding.UTF8, StandardErrorEncoding = System.Text.Encoding.UTF8,
            Arguments = EnvironmentProbe.Arguments("", "python3 -X utf8 pack/metal/toolchain.py install --progress")
        };
        info.Environment["S2A_UI_RUNTIME"] = Path.GetFullPath(paths.Runtime);
        info.Environment["S2A_UI_ENGINE"] = Path.GetFullPath(paths.Engine);
        try
        {
            using var process = new Process { StartInfo = info };
            process.Start();
            var errors = process.StandardError.ReadToEndAsync();
            var stdout = "";
            var clock = Stopwatch.StartNew();
            long first = -1;
            while (await process.StandardOutput.ReadLineAsync() is { } line)
            {
                var parts = line.Split(' ');
                if (parts is ["progress", var a, var b] && long.TryParse(a, out var done) && long.TryParse(b, out var total))
                {
                    if (first < 0) { first = done; clock.Restart(); }   // 接着上次的断点下：速度只按这次新下的算
                    bar.IsIndeterminate = total <= 0;
                    if (total > 0) bar.Value = 100.0 * done / total;
                    status.Text = DownloadText(done, total, done - first, clock.Elapsed.TotalSeconds);
                }
                else if (line == "unpacking")
                {
                    bar.IsIndeterminate = true;
                    status.Text = L("下载完成，正在解压并安装…", "Downloaded. Unpacking and installing…");
                }
                else stdout = line;
            }
            var stderr = await errors;
            await process.WaitForExitAsync();
            if (process.ExitCode != 0)
            {
                status.Text = L("安装失败：", "Install failed: ") + (stderr.Length > 0 ? stderr.Trim() : stdout.Trim())
                    + L("\n已下载的部分会保留，再点一次接着下。", "\nWhat was downloaded is kept; click again to continue.");
                return;
            }
            status.Text = L("已安装：", "Installed: ") + stdout.Trim();
            await CheckAsync();
        }
        catch (Exception error)
        {
            status.Text = L("安装失败：", "Install failed: ") + error.Message;
        }
        finally
        {
            bar.IsVisible = false;
            install.IsEnabled = true;
        }
    }

    private string DownloadText(long done, long total, long fresh, double seconds)
    {
        var text = L("正在下载 ", "Downloading ") + $"{done / 1e6:F0} / {total / 1e6:F0} MB";
        if (seconds < 2 || fresh <= 0 || total <= 0) return text;
        var speed = fresh / seconds;
        var left = (total - done) / speed;
        return text + L($"，{speed / 1e6:F1} MB/s，", $", {speed / 1e6:F1} MB/s, ")
            + (left < 60 ? L("不到 1 分钟", "less than a minute left") : L($"约剩 {Math.Ceiling(left / 60):F0} 分钟", $"about {Math.Ceiling(left / 60):F0} min left"));
    }
}
