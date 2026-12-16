// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System.Text.Json;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Threading;
using S2Arm.Launcher.Protocol;

namespace S2Arm.Launcher;

// Linux 启动器的 Apple ID 登录面板（交互同 Mac AppleLoginViews.swift；作业层 pack/jobs/apple_login.py 的 appleLogin 作业）。
//   一个窗口走到底：邮箱 + 密码 →（要两步验证时）同一窗口填 6 位验证码，能改短信就给「改用短信接收」，「没收到？再发一次」= 停掉这次重起 →
//   成功写「已登录：账号（团队 名）」。密码只在输入框里、只经环境变量 S2A_APPLE_PASSWORD 交给登录那一次作业；验证码 / 改短信写进作业在等的文件
//   （<私有目录>/login/<作业号>.code，作业读到立刻删）。不打开 Impactor 的窗口：登录、签名都能用随包 plumesign 的命令行做完，
//   多一个 GUI 既要在 Wayland 下另开显示、也嵌不进启动器（维护者 12-07：单独开个界面好丑）。
public sealed partial class EnvironmentWindow
{
    private CancellationTokenSource? appleLoginCancel;
    private string appleLoginPhase = "idle";   // idle | signingIn | needCode | done | failed
    private string appleLoginEmail = "", appleLoginPassword = "";
    private string appleLoginAccount = "", appleLoginTeam = "", appleLoginTeamName = "";
    private string appleLoginMessage = "", appleLoginSuggestion = "", appleLoginCodeError = "";
    private bool appleLoginExpired, appleLoginCanSms, appleLoginSms;
    private int? appleLoginWait;
    private string appleLoginTask = "";
    private Window? appleLoginWindow;
    private TextBox? appleLoginEmailBox, appleLoginPasswordBox, appleLoginCodeBox;
    private TextBlock? appleLoginStatus, appleLoginExpiredText;
    private StackPanel? appleLoginCodePanel;
    private Button? appleLoginSignInButton, appleLoginConfirmButton, appleLoginSmsButton, appleLoginSwitchButton, appleLoginCloseButton, appleLoginResendButton;

    /// <summary>登录入口能不能点：Windows 要有随包 Impactor；Linux 登录面板自带（不需要任何外部程序）。</summary>
    private bool AppleLoginAvailable => OperatingSystem.IsWindows() ? File.Exists(BundledImpactor) : true;

    /// <summary>登录入口的按钮文案键：Windows 是「打开 Impactor」，Linux 是「登录 Apple ID」（落点同一个）。</summary>
    private string AppleLoginActionKey => OperatingSystem.IsWindows() ? "action.open_impactor" : "install.login.open";

    /// <summary>清单 / 出包页 / 设置里「登录 Apple ID」的唯一入口：Linux 打开启动器自己的登录面板；Windows 仍打开随包 Impactor。</summary>
    private void OpenAppleLoginOrImpactor(bool expired = false)
    {
        if (OperatingSystem.IsWindows()) { TryOpenBundledImpactor(); return; }
        _ = ShowAppleLoginAsync(expired);
    }

    private async Task ShowAppleLoginAsync(bool expired)
    {
        if (appleLoginWindow is not null) { appleLoginWindow.Activate(); return; }
        appleLoginExpired = expired;
        if (appleLoginEmail.Length == 0) appleLoginEmail = readiness?.Account ?? "";
        var dialog = NewDialog(T("install.login.title"), 480);
        dialog.SizeToContent = SizeToContent.Manual;   // 固定高度：先量内容再定高在这套 Avalonia 上会把最后一排按钮量掉（登录 / 取消看不见）
        dialog.Height = 420;
        appleLoginWindow = dialog;
        var body = new StackPanel { Spacing = 12, Margin = new Thickness(28) };
        dialog.Content = body;
        BuildAppleLoginForm(body);
        dialog.Closed += (_, _) =>
        {
            appleLoginCancel?.Cancel(); appleLoginCancel = null; appleLoginTask = "";
            appleLoginWindow = null; appleLoginEmailBox = appleLoginPasswordBox = appleLoginCodeBox = null;
            appleLoginStatus = appleLoginExpiredText = null; appleLoginCodePanel = null;
            appleLoginSignInButton = appleLoginConfirmButton = appleLoginSmsButton = appleLoginSwitchButton = appleLoginCloseButton = appleLoginResendButton = null;
            if (appleLoginPhase != "done") appleLoginPhase = "idle";
            appleLoginMessage = appleLoginSuggestion = appleLoginCodeError = "";
            Render();
        };
        RefreshAppleLogin();
        await dialog.ShowDialog(this);
    }

    private void BuildAppleLoginForm(StackPanel body)
    {
        body.Children.Add(Label(T("install.login.title"), 20));
        body.Children.Add(Muted(T("install.login.note"), 13));
        appleLoginExpiredText = new TextBlock { Text = T("install.login.expired"), FontSize = 13, Foreground = Brush.Parse("#E0B15C"), TextWrapping = TextWrapping.Wrap };
        AutomationId(appleLoginExpiredText, "appleLogin.expired");
        body.Children.Add(appleLoginExpiredText);

        appleLoginEmailBox = new TextBox { PlaceholderText = T("install.login.email"), Text = appleLoginEmail };
        AutomationId(appleLoginEmailBox, "appleLogin.email");
        body.Children.Add(appleLoginEmailBox);
        appleLoginPasswordBox = new TextBox { PlaceholderText = T("install.login.password"), PasswordChar = '•', RevealPassword = false, Text = appleLoginPassword };
        AutomationId(appleLoginPasswordBox, "appleLogin.password");
        body.Children.Add(appleLoginPasswordBox);
        // 边打边判「登录」能不能点：原先只在开面板 / 换阶段时算一次，玩家填完两项按钮还是灰的（12-07 真机走查）
        appleLoginEmailBox.TextChanged += (_, _) => UpdateAppleLoginButtons();
        appleLoginPasswordBox.TextChanged += (_, _) => UpdateAppleLoginButtons();

        appleLoginCodePanel = new StackPanel { Spacing = 8 };
        var codeLabel = new TextBlock { Text = T("install.login.code"), FontSize = 13, TextWrapping = TextWrapping.Wrap };
        AutomationId(codeLabel, "appleLogin.codeLabel");
        appleLoginCodePanel.Children.Add(codeLabel);
        appleLoginCodeBox = new TextBox { MaxLength = 6, Width = 140, HorizontalAlignment = HorizontalAlignment.Left };
        AutomationId(appleLoginCodeBox, "appleLogin.code");
        appleLoginCodeBox.TextChanged += (_, _) => UpdateAppleLoginButtons();
        appleLoginCodePanel.Children.Add(appleLoginCodeBox);
        appleLoginSmsButton = DialogButton(T("install.login.useSms"), false, () => SubmitAppleLoginCode("sms"));
        AutomationId(appleLoginSmsButton, "appleLogin.useSms");
        appleLoginCodePanel.Children.Add(appleLoginSmsButton);
        body.Children.Add(appleLoginCodePanel);

        appleLoginStatus = new TextBlock { FontSize = 13, Foreground = Brush.Parse("#A8A6A1"), TextWrapping = TextWrapping.Wrap };
        AutomationId(appleLoginStatus, "appleLogin.status");
        body.Children.Add(appleLoginStatus);

        var buttons = new WrapPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right };
        appleLoginSwitchButton = DialogButton(T("install.login.switch"), false, () => { appleLoginPhase = "idle"; appleLoginMessage = appleLoginSuggestion = ""; RefreshAppleLogin(); });
        AutomationId(appleLoginSwitchButton, "appleLogin.switch");
        appleLoginSignInButton = DialogButton(T("install.login.signIn"), true, StartAppleLogin);
        AutomationId(appleLoginSignInButton, "appleLogin.signIn");
        appleLoginConfirmButton = DialogButton(T("install.login.confirm"), true, () => SubmitAppleLoginCode(appleLoginCodeBox?.Text ?? ""));
        AutomationId(appleLoginConfirmButton, "appleLogin.confirm");
        appleLoginResendButton = DialogButton(T("install.login.resend"), false, StartAppleLogin);
        AutomationId(appleLoginResendButton, "appleLogin.resend");
        appleLoginCloseButton = DialogButton(T("install.login.cancel"), false, () => appleLoginWindow?.Close());
        AutomationId(appleLoginCloseButton, "appleLogin.close");
        buttons.Children.Add(appleLoginSwitchButton);
        buttons.Children.Add(appleLoginResendButton);
        buttons.Children.Add(appleLoginCloseButton);
        buttons.Children.Add(appleLoginSignInButton);
        buttons.Children.Add(appleLoginConfirmButton);
        body.Children.Add(buttons);
    }

    /// <summary>按 appleLoginPhase 摆面板（同 Mac 视图的 switch）：输入页 / 等验证码 / 正在登录 / 已登录 / 失败。</summary>
    private void RefreshAppleLogin()
    {
        if (appleLoginEmailBox is null || appleLoginStatus is null || appleLoginCodePanel is null) return;
        var code = appleLoginPhase == "needCode";
        var done = appleLoginPhase == "done";
        var working = appleLoginPhase == "signingIn";
        var signedIn = appleLoginAccount.Length > 0;
        appleLoginEmailBox.IsVisible = appleLoginPasswordBox!.IsVisible = !code && !done;
        appleLoginEmailBox.IsEnabled = appleLoginPasswordBox.IsEnabled = !working;
        appleLoginCodePanel.IsVisible = code;
        appleLoginSmsButton!.IsVisible = code && appleLoginCanSms;
        appleLoginSignInButton!.IsVisible = !code && !done;
        appleLoginConfirmButton!.IsVisible = code;
        appleLoginResendButton!.IsVisible = code;
        appleLoginSwitchButton!.IsVisible = done;
        appleLoginCloseButton!.Content = T(done ? "install.login.close" : "install.login.cancel");
        appleLoginExpiredText!.IsVisible = appleLoginExpired && !done && !working;
        appleLoginStatus.Text = appleLoginPhase switch
        {
            "done" => T("install.login.done").Replace("{0}", appleLoginAccount).Replace("{1}", appleLoginTeamName.Length > 0 ? appleLoginTeamName : appleLoginTeam),
            "needCode" => T(appleLoginSms ? "install.login.codeSms" : "install.login.code"),
            "signingIn" => appleLoginWait is { } wait ? T("install.login.wait").Replace("{0}", wait.ToString()) : T("install.login.working"),
            "failed" => appleLoginMessage,
            _ => signedIn ? T("install.login.done").Replace("{0}", appleLoginAccount).Replace("{1}", appleLoginTeamName.Length > 0 ? appleLoginTeamName : appleLoginTeam) : T("install.login.none"),
        };
        appleLoginStatus.Foreground = Brush.Parse(appleLoginPhase == "failed" ? "#E06C6C" : "#A8A6A1");
        if (appleLoginPhase == "failed" && appleLoginSuggestion.Length > 0 && appleLoginSuggestion != appleLoginMessage)
            appleLoginStatus.Text += "\n" + appleLoginSuggestion;
        if (appleLoginCodeError.Length > 0) appleLoginStatus.Text += "\n" + appleLoginCodeError;
        UpdateAppleLoginButtons();
    }

    /// <summary>「登录」要邮箱和密码都填了才亮；「确认」要 6 位验证码。输入框每次变化都调（12-07：原先只在换阶段时算，按钮一直灰着）。</summary>
    private void UpdateAppleLoginButtons()
    {
        var working = appleLoginPhase == "signingIn";
        if (appleLoginSignInButton is not null)
            appleLoginSignInButton.IsEnabled = !working && (appleLoginEmailBox?.Text?.Trim().Length ?? 0) > 0 && (appleLoginPasswordBox?.Text?.Length ?? 0) > 0;
        if (appleLoginConfirmButton is not null)
            appleLoginConfirmButton.IsEnabled = !working && (appleLoginCodeBox?.Text?.Trim().Length ?? 0) == 6;
    }

    /// <summary>开始登录（「没收到？再发一次」也走这里：先停掉在等验证码的那次，再起一次）。</summary>
    private void StartAppleLogin()
    {
        var email = appleLoginEmailBox?.Text?.Trim() ?? appleLoginEmail;
        var password = appleLoginPasswordBox?.Text ?? appleLoginPassword;
        if (email.Length == 0 || password.Length == 0) { appleLoginMessage = T("install.login.email"); appleLoginPhase = "failed"; RefreshAppleLogin(); return; }
        appleLoginEmail = email; appleLoginPassword = password;
        appleLoginCancel?.Cancel();
        appleLoginCancel = new CancellationTokenSource();
        var token = appleLoginCancel.Token;
        appleLoginTask = "win-" + Guid.NewGuid().ToString("N");
        appleLoginPhase = "signingIn"; appleLoginWait = null;
        appleLoginMessage = appleLoginSuggestion = appleLoginCodeError = "";
        RefreshAppleLogin();

        var extra = new Dictionary<string, object?> { ["account"] = email };
        var secrets = new Dictionary<string, string> { ["S2A_APPLE_PASSWORD"] = password };
        // 登录作业不需要游戏库（main.py 的 NO_LIBRARY 名单里有 appleLogin）：库还没连上时用私有目录占位，作业不看这两个字段
        var request = new PackJobClient.Request(paths, privateRoot, connectedFolder ?? privateRoot, libraryId ?? "", "appleLogin", "", extra, secrets);
        _ = Task.Run(async () =>
        {
            try
            {
                var job = await PackJobClient.RunAsync(request, e => Dispatcher.UIThread.Post(() => OnAppleLoginEvent(e)), token, appleLoginTask);
                Dispatcher.UIThread.Post(() => FinishAppleLogin(job));
            }
            catch (OperationCanceledException) { Dispatcher.UIThread.Post(() => { if (appleLoginPhase != "done") { appleLoginPhase = "idle"; RefreshAppleLogin(); } }); }
            catch (Exception error) when (error is LibraryProtocolException or IOException or UnauthorizedAccessException or ArgumentException or
                InvalidOperationException or PlatformNotSupportedException or System.ComponentModel.Win32Exception)
            {
                Dispatcher.UIThread.Post(() => { appleLoginPhase = "failed"; appleLoginMessage = error.Message; RefreshAppleLogin(); });
            }
        });
    }

    private void OnAppleLoginEvent(JsonElement e)
    {
        var key = e.TryGetProperty("stageKey", out var k) && k.ValueKind == JsonValueKind.String ? k.GetString() : null;
        if (key == "appleLogin.wait")
        {
            appleLoginWait = e.TryGetProperty("wait", out var w) && w.ValueKind == JsonValueKind.Number && w.TryGetInt32(out var seconds) ? seconds : null;
            if (appleLoginPhase != "needCode") appleLoginPhase = "signingIn";
            RefreshAppleLogin();
        }
        else if (key == "appleLogin.needCode")
        {
            var entering = appleLoginPhase != "needCode";   // 只在刚进「等验证码」时清一次输入框；作业等码期间会持续发 appleLogin.wait，不能每来一条就清空
            appleLoginWait = null;
            appleLoginPhase = "needCode";
            appleLoginCanSms = e.TryGetProperty("canSms", out var c) && c.ValueKind == JsonValueKind.True;
            appleLoginSms = e.TryGetProperty("sms", out var s) && s.ValueKind == JsonValueKind.True;
            if (entering && appleLoginCodeBox is not null) appleLoginCodeBox.Text = "";
            RefreshAppleLogin();
        }
    }

    /// <summary>交验证码（6 位数字）或改用短信（sms）：写进作业在等的文件。作业读到立刻删。</summary>
    private void SubmitAppleLoginCode(string text)
    {
        if (appleLoginPhase != "needCode" || appleLoginTask.Length == 0) return;
        var value = text.Trim();
        if (value != "sms" && (value.Length != 6 || !value.All(char.IsAsciiDigit)))
        {
            appleLoginCodeError = T("install.login.code");
            RefreshAppleLogin();
            return;
        }
        try
        {
            var dir = Path.Combine(privateRoot, "login");
            Directory.CreateDirectory(dir);
            File.WriteAllText(Path.Combine(dir, appleLoginTask + ".code"), value);
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            appleLoginCodeError = error.Message;
            RefreshAppleLogin();
            return;
        }
        appleLoginCodeError = "";
        appleLoginSms = value == "sms";
        appleLoginPhase = "signingIn";
        RefreshAppleLogin();
    }

    private void FinishAppleLogin(LibraryJobOutput job)
    {
        if (job.Report.Succeeded)
        {
            var result = job.Report.Result;
            appleLoginAccount = Str(result, "account");
            appleLoginTeam = Str(result, "team");
            appleLoginTeamName = Str(result, "teamName");
            appleLoginPhase = "done"; appleLoginExpired = false;
            appleLoginMessage = appleLoginSuggestion = "";
            appleLoginPassword = "";
            if (appleLoginPasswordBox is not null) appleLoginPasswordBox.Text = "";
            RefreshAppleLogin();
            _ = CheckInstallAsync();   // 清单里「已登录 Apple ID」这一项跟着变，不等下一轮轮询
            _ = CheckAsync();
            return;
        }
        appleLoginPhase = "failed";
        appleLoginMessage = job.Report.Message;
        appleLoginSuggestion = JobSuggestion(job);
        if (JobCode(job) == "apple_session_expired") appleLoginExpired = true;
        RefreshAppleLogin();
    }
}