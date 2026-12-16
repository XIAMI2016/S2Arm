// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Platform.Storage;
using S2Arm.Launcher.Protocol;

namespace S2Arm.Launcher;

// 欢迎页：游戏库为空（或刚导入第一款）时显示，同时是环境检查。
// 左列：App 介绍；右列：三步（准备这台电脑 → 添加游戏 → 放入密钥）。
// 回到窗口自动重查；导入成功后右下角「一键出包」。
// Windows 版不提 Xcode / Metal / iOS 平台组件，只列后端返回的 non-ok 检查项。
public sealed partial class EnvironmentWindow
{
    private enum WelcomeStep { Pc = 0, Games = 1, Keys = 2 }

    private bool ShowsWelcome =>
        catalog == null ||
        (catalog.Games.All(g => g.Hidden) && welcomeGameId == null) ||
        welcomeGameId != null;

    // 检查本身没做成不等于环境有问题：不拦玩家，真缺东西时出包会报具体原因
    private bool EnvironmentUnknown => !busy && (report is { Error: not null } ||
        (report is null && summaryKey is "process.start_failed" or "protocol.invalid_report" or "process.interrupted" or "environment.failed"));
    // PcReady = 可以往下走（真准备好，或检查本身没做成也不拦）；绿勾和「检查全部通过」只给真准备好的（剃刀 W5：没查成也打绿勾、写全部通过，文案对不上）
    private bool PcReady => report is { Ready: true } || EnvironmentUnknown;
    private bool PcChecked => report is { Ready: true };
    /// <summary>Metal 编译器没就绪但欢迎页不挡（作业层 winenv IPA_ONLY：只有 iPhone / iPad 包才用，点出这类包时才提示去装，AskInstallMetalAsync）：欢迎页第一步照常打勾往下走，
    ///   这一项留在第一步下面当提示（只出安卓包可以先跳过）；玩家装好切回窗口照样自动重查（EnvironmentWindow Activated）</summary>
    private EnvironmentCheck? MetalHint => report?.Checks.FirstOrDefault(c => c.Id == "metal" && !c.Blocking && c.Status != "ok");
    private bool GamesChosen => pendingImportPaths.Length > 0 || welcomeGameId != null;
    private bool KeysSettled => welcomeGameId != null ||
        (catalog?.KeysReady == true && !keysRejected) ||
        (pendingImportPaths.Length > 0 && catalog?.KeysReady == true);
    private WelcomeStep WelcomeCurrent =>
        !PcReady ? WelcomeStep.Pc : !GamesChosen ? WelcomeStep.Games : WelcomeStep.Keys;
    private bool WelcomeDone(WelcomeStep s) => s switch
    {
        WelcomeStep.Pc => PcChecked,
        WelcomeStep.Games => GamesChosen,
        WelcomeStep.Keys => KeysSettled,
        _ => false
    };
    private LibraryGame? WelcomeGame => welcomeGameId is null ? null
        : catalog?.Games.FirstOrDefault(g => g.Id == welcomeGameId && !g.Hidden);

    private void RenderWelcome(StackPanel body)
    {
        // 宽窗左右两栏；窗宽不够左栏放下大标题时（右栏固定 580，左栏会被挤到一两个字宽）改上下排：介绍在上、三步在下（11-14 体验梳理）
        var outer = new Grid { ColumnDefinitions = new ColumnDefinitions("*,580"), RowDefinitions = new RowDefinitions("Auto,Auto") };

        // ── 左列：介绍 ──────────────────────────────────────────────────
        var intro = new StackPanel { Spacing = 0 };
        var journey = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12 };
        void JourneyNode(string label) => journey.Children.Add(new TextBlock
        {
            Text = label, FontSize = 17, FontWeight = FontWeight.Light, Foreground = Accent, Opacity = 0.75,
            VerticalAlignment = VerticalAlignment.Center
        });
        void JourneyBar() => journey.Children.Add(new Border
        { Width = 40, Height = 1, Background = Accent, Opacity = 0.35, VerticalAlignment = VerticalAlignment.Center });
        JourneyNode("Switch"); JourneyBar(); JourneyNode(T("welcome.win.journey.pc")); JourneyBar(); JourneyNode(T("welcome.win.journey.phone"));
        intro.Children.Add(journey);
        intro.Children.Add(Spacer(34));
        intro.Children.Add(BigTitle(T("welcome.win.title")));
        intro.Children.Add(Spacer(20));
        intro.Children.Add(Lead(KeepTogether(T("welcome.win.lead.export"))));
        intro.Children.Add(Spacer(14));
        intro.Children.Add(new TextBlock { Text = T("welcome.soon"), FontSize = 14, FontWeight = FontWeight.SemiBold,
            Foreground = Accent, Opacity = 0.75, TextWrapping = TextWrapping.Wrap });
        intro.VerticalAlignment = VerticalAlignment.Center;
        intro.Margin = new Thickness(48);
        Grid.SetColumn(intro, 0); outer.Children.Add(intro);

        // ── 右列：三步 ──────────────────────────────────────────────────
        var steps = new StackPanel { Spacing = 0, Margin = new Thickness(0, 44, 48, 44) };
        steps.Children.Add(WelcomeStepRow(WelcomeStep.Pc,
            T(PcChecked ? "welcome.win.step.pc.done" : EnvironmentUnknown ? "welcome.win.step.pc.unknown" : "welcome.win.step.pc.title"), false, PcContent()));
        steps.Children.Add(WelcomeStepRow(WelcomeStep.Games,
            T(GamesChosen ? "welcome.step.games.done" : "welcome.step.games.title"), false, GamesContent()));
        steps.Children.Add(WelcomeStepRow(WelcomeStep.Keys,
            T(KeysSettled ? "welcome.step.keys.done" : welcomeGameId != null ? "welcome.step.keys.notNeeded" : "welcome.step.keys.title"),
            true, KeysContent()));
        // 「一键出包」放在三步清单下面、和清单左对齐（原先浮在页面右侧中间，不挨着任何一步；11-14 体验梳理）
        if (PcReady && welcomeGameId != null)
        {
            var oneclick = new Button
            {
                Content = T("welcome.export"), Background = Accent, Foreground = Canvas,
                Padding = new Thickness(28, 12), CornerRadius = new CornerRadius(24), Margin = new Thickness(44, 28, 0, 0),
                FontSize = 16, FontWeight = FontWeight.SemiBold, HorizontalAlignment = HorizontalAlignment.Left
            };
            oneclick.Click += (_, _) => StartOneClick(WelcomeGame!);
            steps.Children.Add(oneclick);
        }
        Grid.SetColumn(steps, 1); outer.Children.Add(steps);
        bool? stacked = null;
        void Arrange(double width)
        {
            var narrow = width < WelcomeTwoColumnMinWidth;
            if (stacked == narrow) return;
            stacked = narrow;
            outer.ColumnDefinitions = new ColumnDefinitions(narrow ? "*" : "*,580");
            Grid.SetColumn(steps, narrow ? 0 : 1); Grid.SetRow(steps, narrow ? 1 : 0);
            intro.Margin = narrow ? new Thickness(48, 48, 48, 8) : new Thickness(48);
            steps.Margin = narrow ? new Thickness(48, 24, 48, 44) : new Thickness(0, 44, 48, 44);
        }
        Arrange(Bounds.Width);
        outer.SizeChanged += (_, e) => Arrange(e.NewSize.Width);
        body.Children.Add(outer);
    }

    private string? metalPickError;

    /// <summary>「已经装了但没识别到？手动指定安装文件夹」：在选的文件夹里找 metal.exe，找到就记住并重新检查，找不到写明找过哪几处。</summary>
    private async Task PickMetalFolderAsync()
    {
        var folders = await StorageProvider.OpenFolderPickerAsync(new FolderPickerOpenOptions { Title = T("welcome.win.metal.pick_title") });
        if (folders.Count == 0 || LocalPath(folders[0]) is not { Length: > 0 } folder) return;
        if (MetalFolder.Resolve(folder) is { } bin)
        {
            MetalFolder.Save(privateRoot, bin);
            metalPickError = null;
            await CheckAsync();
            return;
        }
        metalPickError = T("welcome.win.metal.pick_missing").Replace("{0}", folder).Replace("{1}", string.Join("、", MetalFolder.Candidates(folder)));
        Render();
    }

    private string EnvironmentSummary()
    {
        var lines = new List<string> { T("envcopy.title"), "", T("envcopy.app").Replace("{0}", AppVersion),
            T("envcopy.system").Replace("{0}", System.Runtime.InteropServices.RuntimeInformation.OSDescription), "" };
        lines.AddRange((report?.Checks ?? []).Where(c => c.Status != "ok").Select(c => T("envcopy.check")
            .Replace("{0}", c.Name).Replace("{1}", c.Status).Replace("{2}", c.Code ?? "-").Replace("{3}", c.Message)));
        lines.Add(""); lines.Add(diagnostics);
        return string.Join("\n", lines).Replace(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "~");
    }

    private Control GamesContent()
    {
        var panel = new StackPanel { Spacing = 8 };
        if (welcomeGameId != null)
        {
            var game = WelcomeGame;
            panel.Children.Add(Muted(game is not null ? game.Name : welcomeGameId));
            return panel;
        }
        if (pendingImportPaths.Length > 0)
        {
            var name = Path.GetFileName(pendingImportPaths[0]);
            var suffix = pendingImportPaths.Length > 1 ? $" +{pendingImportPaths.Length - 1}" : "";
            panel.Children.Add(Muted(name + suffix));
            return panel;
        }
        if (WelcomeCurrent == WelcomeStep.Games)
            panel.Children.Add(Muted(T("welcome.step.games.what")));
        // Xcode 下载很久：不是当前步骤也能先把游戏选了（Mac 同逻辑），但用次级按钮样式
        var btn = WelcomePrimary(T("welcome.step.games.action"), () => OpenWelcomeGames(), WelcomeCurrent == WelcomeStep.Games);
        panel.Children.Add(btn);
        return panel;
    }

    private Control KeysContent()
    {
        var panel = new StackPanel { Spacing = 8 };
        if (KeysSettled) return panel;   // 完成后标题已改，内容留空
        if (WelcomeCurrent == WelcomeStep.Keys)
        {
            panel.Children.Add(Muted(T("welcome.step.keys.what")));
            if (keysRejected)
                panel.Children.Add(new TextBlock { Text = T("welcome.keys.unusable"), FontSize = 13,
                    Foreground = Brush.Parse("#E55"), TextWrapping = TextWrapping.Wrap });
            panel.Children.Add(WelcomePrimary(T("welcome.step.keys.action"), () => OpenWelcomeKeys(), true));
        }
        else
            panel.Children.Add(Muted(T("welcome.step.keys.skip")));
        return panel;
    }

    private Button WelcomePrimary(string text, Action handler, bool primary)
    {
        if (primary)
        {
            var btn = new Button
            {
                Content = text, Background = Accent, Foreground = Canvas,
                Padding = new Thickness(20, 10), CornerRadius = new CornerRadius(20),
                FontSize = 14, FontWeight = FontWeight.SemiBold
            };
            btn.Click += (_, _) => handler();
            return btn;
        }
        else
        {
            var btn = Action("", handler);
            btn.Content = text;
            return btn;
        }
    }

    private void OpenWelcomeGames()
    {
        if (libraryBusy) return;
        // 确保游戏库存在（没库就建一个私有默认库）
        importDialog = new ImportDialogState(ImportKind.Games); importError = ""; importNotice = "";   // 弹窗先开：建库失败的原因显示在弹窗里，不能点了没反应
        EnsureLibrary(() => { });
    }

    private void OpenWelcomeKeys()
    {
        if (libraryBusy) return;
        importDialog = new ImportDialogState(ImportKind.Keys); importError = "";   // 弹窗先开：建库失败的原因显示在弹窗里，不能点了没反应
        EnsureLibrary(() => { });
    }

    // 默认库：%USERPROFILE%\S2Arm（LibraryPaths.DefaultLibrary；玩家选过就用选的），如果还没连接就先 setup。
    //   第一次建库且有不止一块盘时先问放哪块盘（NeedsLibraryDrive）。
    private void EnsureLibrary(Action next)
    {
        if (connectedFolder is not null && libraryId is not null) { next(); Render(); return; }
        var defaultLib = SavedLibrary();
        // 第一次建库、这台电脑不止一块能放库的盘：先让玩家选盘（LibraryDrivePicker 选盘模式），不再不问就放进系统盘的用户目录
        if (NeedsLibraryDrive(defaultLib))
        {
            libraryFailCode = LibraryChooseDrive; libraryFailMoveFrom = null; libraryFailFolder = defaultLib; libraryFolder = defaultLib;
            Render();
            return;
        }
        // 玩家没选过位置：缺省位置被别的文件占着（多半是把 S2Arm 解压到了 %USERPROFILE%\S2Arm）时由作业层 setup 换到旁边（freeDefault，规则在
        //   pack/jobs/library.py setup，剃刀 W19），连上后记住实际位置。原先 setup 拒收后整个添加游戏卡死（v0.2.8 热修，「一直提示还有任务在进行」）
        freeDefault = !File.Exists(LibraryPreference);
        libraryFolder = defaultLib;
        libraryOperation = EnsureLibraryAsync(defaultLib, next);
    }

    /// <summary>这次连的是缺省库、玩家没选过位置（EnsureLibrary）：setup 换了位置就写进设置，下次启动直接连它</summary>
    private bool freeDefault;
    /// <summary>游戏库最近一次没连上的原因（建库作业的原话 / 异常）：添加游戏时显示它，不再说成「有任务在进行」</summary>
    private string libraryFailure = "";

    private async Task EnsureLibraryAsync(string folder, Action next)
    {
        if (connectedFolder is not null && libraryId is not null) { next(); Render(); return; }
        var front = BeginJob(JobKind.Library); librarySummary = "library.working"; Render();
        try
        {
            ClearSelectedGame("setup");   // 欢迎页建库 / 选库：整段清空，先记一行（#1392）
            connectedFolder = null; libraryId = null; catalog = null; ClearCovers();
            PrivateJobRequest.EnsurePrivateRoot(privateRoot);
            var free = freeDefault; freeDefault = false;   // 文件夹由 setup 建（先过库路径规则，不在启动器目录里留空文件夹）
            var accept = new HashSet<string>();
            if (acceptFormatOnce) accept.Add("acceptFormat");   // 「仍然用这里」（LibraryDrivePicker）：这一次带 acceptFormat
            acceptFormatOnce = false;
            var setup = await LibraryJobClient.RunAsync(paths, privateRoot, folder, null, "setup", null, front.Token, libraryMoveFrom, jobId: front.Next(), freeDefault: free, accept: accept);
            while (await ConfirmLibraryAsync(setup, accept))   // 认得出的风险（云盘目录 / 有别的文件）：讲清后果、玩家选「仍然继续」就带上对应参数重来（v0.3.1）
                setup = await LibraryJobClient.RunAsync(paths, privateRoot, folder, null, "setup", null, front.Token, libraryMoveFrom, jobId: front.Next(), freeDefault: free, accept: accept);
            var moveFrom = libraryMoveFrom; libraryMoveFrom = null;
            DisplayJob(setup);
            libraryFailCode = setup.Report.Succeeded ? null : JobCode(setup); libraryFailMoveFrom = moveFrom; libraryFailFolder = folder;   // 盘格式不对时给「换一个存放位置」（LibraryDrivePicker）
            if (!setup.Report.Succeeded) { librarySummary = "library.failed"; importError = libraryFailure = LibraryFailed(folder, setup.Report.Message); return; }
            var conn = LibraryConnection.Parse(setup.Report.Result);
            connectedFolder = conn.Folder; libraryId = conn.Id; libraryFolder = connectedFolder; libraryFailure = "";
            if (free && !SameFolder(connectedFolder, folder))
            {
                try { File.WriteAllText(LibraryPreference, connectedFolder); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException) { libraryDiagnostics += "\n" + error.Message; }
            }
            var listing = await LibraryJobClient.RunAsync(paths, privateRoot, connectedFolder, libraryId, "catalog", null, front.Token, jobId: front.Next(), startup: TakeStartupCatalog());
            DisplayJob(listing);
            if (listing.Report.Succeeded)
            { catalog = LibraryCatalog.Parse(listing.Report.Result); ClearCovers(); }
            librarySummary = "library.completed";
            next();
        }
        catch (LibraryProtocolException error)
        { librarySummary = "library.invalid_result"; libraryDiagnostics += "\n" + error.Message; importError = libraryFailure = LibraryFailed(folder, error.Message); }
        catch (OperationCanceledException) { librarySummary = "library.interrupted"; }
        catch (UnauthorizedAccessException error)   // 写不进去：不甩英文原文，说清是哪个文件夹、怎么办（原文进诊断）
        { librarySummary = "library.failed"; libraryDiagnostics += "\n" + error.Message; importError = libraryFailure = LibraryFailed(folder, NoWrite(error, folder)); }
        catch (Exception error)   // 玩家输入驱动的连接 / 创建：任何异常都报出来、不逃出去（玩家反馈：点「连接或创建游戏库」闪退）
        { librarySummary = "library.failed"; libraryDiagnostics += "\n" + error.Message;
          importError = libraryFailure = error is BundleIncompleteException ? ErrorText(error) : LibraryFailed(folder, error.Message); }   // 没解压完整不是游戏库的事（#2591）
        finally { EndJob(front); Render(); }
    }

    // 欢迎页三步做完后的下一步：进这款的出包页（平台卡：iPhone / iPad、Apple TV、安卓 Beta…），同 Mac oneClickExport。
    //   0.6.4 起曾进导出确认页，那页只有 iPhone 设备，只出安卓包的玩家走不下去（0.7.0 开放安卓）
    public void StartOneClick(LibraryGame game)
    {
        welcomeGameId = null;
        selectedGame = game.Id;
        OpenBuild();
    }

    // 两栏的下限：右栏 580 + 左栏放得下「大标题一行至少一个完整词」约 380 + 左右边距
    private const double WelcomeTwoColumnMinWidth = 1060;

    private static Canvas Spacer(double height) => new() { Height = height };

    private static TextBlock BigTitle(string text) => new()
    {
        Text = text, FontSize = 40, FontWeight = FontWeight.Bold, Foreground = Ink,
        TextWrapping = TextWrapping.Wrap, LineHeight = 48
    };

    /// <summary>长介绍句里的设备名窄窗时不拆到两行（同 Mac WelcomeView.keepTogether，两端同一张词表）：词里的空格换成不断行空格，
    /// 相邻两个非 ASCII 字之间插 U+2060（WORD JOINER，零宽、不画）——中日文本来逐字可断，「安卓手机」会断成「安卓 / 手机」</summary>
    public static readonly string[] DeviceTerms = ["iPhone / iPad", "安卓手机", "安卓手機", "Android スマホ", "Android phones", "Android phone",
        "téléphones Android", "téléphone Android", "teléfonos Android", "teléfono Android"];
    public static string KeepTogether(string text) => DeviceTerms.Aggregate(text, (output, term) =>
    {
        var glued = new System.Text.StringBuilder();
        foreach (var c in term)
        {
            if (c == ' ') { glued.Append('\u00A0'); continue; }
            if (glued.Length > 0 && glued[^1] is var last && last != '\u00A0' && last > 0x7F && c > 0x7F) glued.Append('\u2060');
            glued.Append(c);
        }
        return output.Replace(term, glued.ToString(), StringComparison.Ordinal);
    });

    private static TextBlock Lead(string text) => new()
    {
        Text = text, FontSize = 16, Foreground = Brush.Parse("#A8A6A1"),
        TextWrapping = TextWrapping.Wrap, MaxWidth = 440, LineHeight = 24, HorizontalAlignment = HorizontalAlignment.Left
    };

    private Control WelcomeStepRow(WelcomeStep step, string title, bool last, Control content)
    {
        var done = WelcomeDone(step);
        var active = step == WelcomeCurrent && !done;   // 三步都做完时最后一步不算「当前」：原先它按当前步放大成 22 号，和前两步不一样（11-14 体验梳理）
        var leftCol = new Grid { RowDefinitions = new RowDefinitions("Auto,*") };
        var circle = new Border
        {
            Width = 30, Height = 30, CornerRadius = new CornerRadius(15),
            Background = done ? Brush.Parse("#3D8565") : Brushes.Transparent,
            BorderBrush = done ? Brushes.Transparent : (active ? Accent : Brush.Parse("#30FFFFFF")),
            BorderThickness = new Thickness(1.5),
            Child = new TextBlock
            {
                Text = done ? "✓" : ((int)step + 1).ToString(), FontSize = done ? 13 : 14,
                FontWeight = FontWeight.Bold, Foreground = done ? Canvas : (active ? Accent : Brush.Parse("#FFFFFF60")),
                HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center
            }
        };
        leftCol.Children.Add(circle);
        if (!last)
        {
            var line = new Border { Width = 1, Background = Brush.Parse("#FFFFFF1A"),
                HorizontalAlignment = HorizontalAlignment.Center, Margin = new Thickness(0, 4, 0, 0) };
            Grid.SetRow(line, 1); leftCol.Children.Add(line);
        }
        var right = new StackPanel { Spacing = 10, Margin = new Thickness(0, 0, 0, last ? 0 : 30) };
        right.Children.Add(new TextBlock { Text = title, FontSize = active ? 22 : 18, FontWeight = FontWeight.Bold,
            Foreground = active || done ? Ink : Brush.Parse("#FFFFFF80"), TextWrapping = TextWrapping.Wrap });
        right.Children.Add(content);
        var row = new Grid { ColumnDefinitions = new ColumnDefinitions("Auto,*"), ColumnSpacing = 16 };
        row.Children.Add(leftCol);
        Grid.SetColumn(right, 1); row.Children.Add(right);
        return row;
    }

    private Control PcContent()
    {
        var panel = new StackPanel { Spacing = 10 };
        if (busy)
        {
            panel.Children.Add(Muted(T("welcome.win.step.pc.checking")));
            panel.Children.Add(new ProgressBar { IsIndeterminate = true, Height = 4, MaxWidth = 200 });
            return panel;
        }
        if (PcChecked)
        {
            // 只差 Metal（提示、不挡）时不写「检查全部通过」，直接列 Metal 那一项（说明句首就是「只在出 iPhone / iPad 包时需要」）
            if (MetalHint is { } hint) panel.Children.Add(CheckRow(hint));
            else panel.Children.Add(Muted(T("welcome.win.step.pc.doneDetail")));
            return panel;
        }
        if (EnvironmentUnknown)
        {
            // 没查成：说实话，可以先继续（真缺东西时出包会报具体原因），给重查 / 复制错误摘要
            panel.Children.Add(Muted(T("welcome.win.step.pc.unknownDetail")));
            var again = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Margin = new Thickness(0, 8, 0, 0) };
            again.Children.Add(Action("action.recheck", () => _ = CheckAsync(), !busy));
            again.Children.Add(CopyReportButton(null, null, EnvironmentSummary));
            panel.Children.Add(again);
            panel.Children.Add(ReportHintText());
            return panel;
        }
        if (report is null)
        {
            // 尚未检查：Activated 事件会自动触发；从压缩包里直接打开时不会有报告，要告诉玩家先解压
            panel.Children.Add(Muted(T(summaryKey == "environment.unzip_first" ? summaryKey : "welcome.win.step.pc.checking")));
            return panel;
        }
        panel.Children.Add(Muted(T("welcome.win.step.pc.what")));
        // 随包项先列；Metal 编译器要玩家自己装，放最后（OrderBy 稳定，其余顺序不变）
        // 只列还差的（标题写「只差下面几样」；走查：原先把「Windows 64位 就绪」「Impactor 2.7.3 + plumesign」也列进来）
        foreach (var item in report.Checks.Where(c => (c.Blocking || c == MetalHint) && c.Status != "ok").OrderBy(c => c.Id == "metal" ? 1 : 0))
            panel.Children.Add(CheckRow(item));
        var pcButtons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Margin = new Thickness(0, 8, 0, 0) };
        pcButtons.Children.Add(Action("action.recheck", () => _ = CheckAsync(), !busy));
        pcButtons.Children.Add(CopyReportButton(null, null, EnvironmentSummary));
        panel.Children.Add(pcButtons);
        panel.Children.Add(ReportHintText());
        return panel;
    }

    /// <summary>第一步下面的一项检查：名字、玩家句（原文放悬停）、官方页面 / 手动指定文件夹按钮</summary>
    private Control CheckRow(EnvironmentCheck item)
    {
        if (item.Id == "metal" && OperatingSystem.IsLinux()) return LinuxMetalCard();   // Linux 装不了苹果给 Windows 的安装程序：用设置页同一张卡片，一键下载工具链
        var row = new StackPanel { Spacing = 4, Margin = new Thickness(0, 8, 0, 0) };
        row.Children.Add(new TextBlock { Text = B(item.Name), FontSize = 14.5, FontWeight = FontWeight.SemiBold,
            Foreground = Ink, TextWrapping = TextWrapping.Wrap });
        // 有玩家句的检查项（welcome.win.check.<id>）写玩家句，作业层原文（查过哪些端口 / 服务）放悬停里、「故障报修」照带（走查：Apple 驱动那行直接露出 usbmux 端口号）
        var plain = item.Id == "metal" && item.Status == "missing" ? T("welcome.win.metal.detail")
            : text.Has("welcome.win.check." + item.Id) ? T("welcome.win.check." + item.Id) : item.Message;
        var detail = new TextBlock { Text = plain, FontSize = 13, Foreground = Brush.Parse("#A8A6A1"), TextWrapping = TextWrapping.Wrap };
        if (plain != item.Message) ToolTip.SetTip(detail, item.Message);
        row.Children.Add(detail);
        var btns = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        if (item.OfficialUrl is { } url)
        {
            var official = Action("action.open_official", async () => await OpenOfficialAsync(url), !busy);
            btns.Children.Add(official);
        }
        if (item.Id == "metal") btns.Children.Add(Action("welcome.win.metal.pick", () => _ = PickMetalFolderAsync(), !busy));
        if (btns.Children.Count > 0) row.Children.Add(btns);
        if (item.Id == "metal" && metalPickError is { } pickError)
            row.Children.Add(new TextBlock { Text = pickError, FontSize = 13, Foreground = Brush.Parse("#E0A458"), TextWrapping = TextWrapping.Wrap });
        return row;
    }

    /// <summary>「写不进去」的平实说明：异常原文里带被拒的路径就点名它所在的文件夹，取不到用给定的位置（11-16：原先直接显示
    /// 「Access to the path '…request-….json' is denied.」）</summary>
    private string NoWrite(UnauthorizedAccessException error, string fallback)
    {
        var m = System.Text.RegularExpressions.Regex.Match(error.Message, "'([^']+)'");
        var where = m.Success ? m.Groups[1].Value : fallback;
        if (Path.HasExtension(where)) where = Path.GetDirectoryName(where) ?? where;
        return T("library.no_write").Replace("{0}", where);
    }

    private string LibraryFailed(string folder, string reason) =>
        T("welcome.sheet.libraryFailed").Replace("{0}", folder).Replace("{1}", reason.Length > 0 ? B(reason) : T("library.failed"));   // 作业层原句按界面语言翻
}
