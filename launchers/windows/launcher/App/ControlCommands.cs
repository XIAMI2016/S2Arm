// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Avalonia;
using Avalonia.Media.Imaging;
using Avalonia.Threading;
using S2Arm.Launcher.Protocol;

namespace S2Arm.Launcher;

// 给玩家的 AI 用的本机控制口命令表（协议同 Mac S2ArmControl.swift，客户端同一份 s2armctl）：每个命令调界面按钮背后的同一个方法，屏幕上照常显示；
// 选文件的对话框改成直接给路径。Mac 专属命令（prepare、launch、选机型）明确回 409。
public sealed partial class EnvironmentWindow
{
    private static string HostName => OperatingSystem.IsWindows() ? "Windows" : "Linux";
    private static string HostPlatform => OperatingSystem.IsWindows() ? "windows" : "linux";

    private ControlPort? control;
    private DispatcherTimer? controlTimer;
    private bool aiControl;
    private string aiControlError = "";

    private static readonly bool ControlForced = Environment.GetCommandLineArgs().Contains("--control") ||
        Environment.GetEnvironmentVariable("S2ARM_CONTROL") == "1";
    private string ControlSwitchFile => Path.Combine(privateRoot, "ai-control.on");
    // 「装到 iPhone 时带主屏小组件」（11-16，缺省开）：私有目录里有 home-widget.off 即关；关掉时装机 / 更新 / 导出请求带 widget: false
    private string HomeWidgetOffFile => Path.Combine(privateRoot, "home-widget.off");
    private bool HomeWidget => !File.Exists(HomeWidgetOffFile);
    private string homeWidgetError = "";
    private void SetHomeWidget(bool on)
    {
        homeWidgetError = "";
        try
        {
            PrivateJobRequest.EnsurePrivateRoot(privateRoot);
            if (on) File.Delete(HomeWidgetOffFile); else File.WriteAllBytes(HomeWidgetOffFile, []);
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { homeWidgetError = error.Message; }
        Render();
    }

    // 「免费签名到期提醒」（11-20，缺省开；存法见 Protocol/FreeSignReminder.cs）：游戏库状态行「×」与设置页开关共用
    private string freeSignReminderError = "";
    private void SetFreeSignReminder(bool on)
    {
        freeSignReminderError = "";
        try { FreeSignReminder.Set(privateRoot, on); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { freeSignReminderError = error.Message; }
        Render();
    }

    /// <summary>崩溃日志用（LauncherCrash）：同 ResolvePrivateRoot，算不出（参数坏了）退回系统临时目录。</summary>
    internal static string PrivateRootForLogs()
    {
        try { return ResolvePrivateRoot(); } catch (Exception) { return Path.Combine(Path.GetTempPath(), "S2Arm"); }
    }

    private static string ResolvePrivateRoot() => LibraryPaths.PrivateRootFromArgs(Environment.GetCommandLineArgs()) ?? LibraryPaths.StandardPrivateRoot;

    private void StartControl()
    {
        aiControl = ControlForced || File.Exists(ControlSwitchFile);
        if (aiControl) OpenControl();
    }

    private void SetAiControl(bool on)
    {
        aiControlError = "";
        try
        {
            PrivateJobRequest.EnsurePrivateRoot(privateRoot);
            if (on) File.WriteAllBytes(ControlSwitchFile, []); else File.Delete(ControlSwitchFile);
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { aiControlError = error.Message; }
        aiControl = on || ControlForced;
        if (aiControl) OpenControl(); else CloseControl();
        Render();
    }

    private void OpenControl()
    {
        if (control is not null) return;
        try { control = new ControlPort(privateRoot, r => Dispatcher.UIThread.InvokeAsync(async () =>
        {
            var reply = await HandleControl(r);
            control?.UpdateState(ControlReply.Json(ControlState()).Body);   // 命令做完立刻更新快照：客户端接着读 /state，不能读到命令之前的错误
            return reply;
        })); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or System.Net.Sockets.SocketException)
        { aiControl = false; aiControlError = error.Message; ControlPort.ReportStartFailure(privateRoot, error.Message); return; }
        control.UpdateState(ControlReply.Json(ControlState()).Body);
        controlTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
        controlTimer.Tick += (_, _) => control?.UpdateState(ControlReply.Json(ControlState()).Body);
        controlTimer.Start();
        // AI 接手时游戏库要已连上，它才看得到游戏
        if (!libraryBusy) EnsureLibrary(() => { });
    }

    private void CloseControl()
    {
        controlTimer?.Stop(); controlTimer = null;
        control?.Dispose(); control = null;
    }

    private bool ControlBusy => AnyJob;
    private static ControlReply Busy() => ControlReply.Bad("有作业在跑：等它结束或 cancel 再来", 409);
    private static ControlReply MacOnly(string what) => ControlReply.Bad($"{HostName} 版没有{what}：只有 Mac 版有", 409);
    private LibraryGame? ControlGame(ControlRequest r) =>
        r.Text("gameId") is { } id ? catalog?.Games.FirstOrDefault(g => !g.Hidden && g.Id.Equals(id, StringComparison.OrdinalIgnoreCase)) : null;
    private static readonly ControlReply NoGame = ControlReply.Bad("没有这个 gameId");

    /// <summary>游戏库没连上时回给 AI 的话：第一次建库在等玩家选盘（LibraryDrivePicker 选盘模式）就说清楚，让 AI 先问玩家放哪块盘再 POST /library</summary>
    private string LibraryNotReady() =>
        importError.Length > 0 ? importError
        : libraryFailCode == LibraryChooseDrive ? "游戏库还没建：第一次建库要先选放哪块盘（界面上列出了各盘剩余空间）。先问玩家放哪块盘，再 POST /library {path}"
        : "游戏库没建好";

    private async Task<bool> ControlConnected()
    {
        if (connectedFolder is null || libraryId is null)
        {
            if (!libraryBusy) EnsureLibrary(() => { });
            if (libraryOperation is { } operation) await operation;
        }
        return connectedFolder is not null && libraryId is not null;
    }

    /// <summary>控制口出苹果包、Metal 工具没就绪：同界面开工前就拦（12-15 #3235，只这一种方案），409 写缺什么、去哪装；装好重查后再发。只出安卓不问</summary>
    private ControlReply? ControlMetalGate(bool apple) =>
        apple && MetalMissing ? ControlReply.Bad(OperatingSystem.IsLinux() ? NoShadersWhy : NoMetalWhy, 409) : null;

    internal const string NoShadersWhy = "需要先安装离线着色器：这台电脑没装好 Darling + Apple Metal Toolchain，出 iPhone / iPad 包编不了着色器库。"
        + "先去「设置 → 离线着色器」点「下载并安装离线着色器」，装好后重新检查环境再出包";
    internal const string NoMetalWhy = "需要先安装 Metal 开发工具：这台电脑没装 Metal Developer Tools for Windows，出 iPhone / iPad 包编不了着色器库。"
        + "先在「准备这台电脑」的 Metal 一项打开官方页面下载安装，装好后重新检查环境再出包";

    private async Task<ControlReply> ControlExport(LibraryGame game, bool spaceOverride = false)
    {
        selectedGame = game.Id;
        if (ExportBlockerKind(game) == "queued") return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = true, ["queued"] = true });   // 已在出包队列里
        if (ExportStops(game)) return ControlReply.Bad(ExportBlocker(game) ?? "这款现在出不了（出包页看原因）", 409);   // 原先拦下却没原因时照回 ok、什么也没起（#3081）
        if (ControlMetalGate(PacksApple(game)) is { } gate) return gate;
        var started = exportStartSignal = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
        StartPack(game, spaceOverride);
        // 等出包作业真起来再回（#3081：原先调完 StartPack 就回 ok，作业在后台起不来——游戏库没连上、请求被拒——只记在出包页，s2armctl 拿到 ok 却什么都没出；
        //   同 /batch 等批次建成，审计 P1-166）。排在别的出包后面：回 queued；作业发出第一条事件 = 起来了；第一步前就结束 = 没起来，回 409 带原因
        if (exportQueue.Any(q => q.Game.Id == game.Id)) { exportStartSignal = null; return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = true, ["queued"] = true }); }
        if (await Task.WhenAny(started.Task, Task.Delay(TimeSpan.FromSeconds(30))) != started.Task)
            return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = true, ["pending"] = true });   // 30 秒还没第一条事件：作业进程在，还没开始报进度
        if (!started.Task.Result)
            return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = false, ["error"] = string.Join("\n", new[] { packSummary, packDiagnostics }.Where(s => s.Length > 0).DefaultIfEmpty("出包作业没起来")) }, 409);
        return ControlReply.Ok();
    }

    /// <param name="export">mode = export（同游戏库「导出自签包」）：不连手机、出到文件夹</param>
    private ControlReply ControlInstall(LibraryGame game, IReadOnlySet<string> accept, bool export = false)
    {
        // 同游戏库「推到 iPhone」按钮（PhoneBlockedFor）：出包在跑照样能装，手机上装机在跑 / 这款正在出包由 InstallAsync 排队（11-16 维护者）
        if (PhoneBlockedFor(game)) return Busy();
        selectedGame = game.Id;
        _ = InstallAsync(game, accept, ask: false, export: export);
        Navigate("install");
        return ControlReply.Ok();
    }

    private async Task<ControlReply> HandleControl(ControlRequest r)
    {
        switch (r.Method, r.Path)
        {
            case ("GET", "/help"):
                return ControlReply.Json(new Dictionary<string, object?>
                {
                    ["version"] = AppVersion, ["frontend"] = "S2Arm " + HostName,
                    ["endpoints"] = Endpoints.Select(e => new Dictionary<string, string> { ["call"] = e.Call, ["what"] = e.What }).ToList()
                });
            case ("GET", "/targets"): case ("POST", "/target"):
                return MacOnly("选机型（iPhone 包通用，不用选）");
            case ("GET", "/snapshot"):
            {
                var size = new PixelSize(Math.Max(1, (int)Bounds.Width), Math.Max(1, (int)Bounds.Height));
                using var bitmap = new RenderTargetBitmap(size);
                bitmap.Render(this);
                using var stream = new MemoryStream();
                bitmap.Save(stream, new PngBitmapEncoderOptions());
                return new ControlReply(200, "image/png", stream.ToArray());
            }
            case ("POST", "/keys"):
            {
                if (r.Text("path") is not { Length: > 0 } path) return ControlReply.Bad("缺 path");
                if (ControlBusy) return Busy();
                if (!await ControlConnected()) return ControlReply.Bad(LibraryNotReady(), 409);
                importDialog = new ImportDialogState(ImportKind.Keys);
                _ = RunImportKeysAsync(path);
                return ControlReply.Ok();
            }
            case ("POST", "/games"):
            {
                if (r.Strings("paths") is not { Length: > 0 } selected) return ControlReply.Bad("缺 paths");
                if (ControlBusy) return Busy();
                if (!await ControlConnected()) return ControlReply.Bad(LibraryNotReady(), 409);
                importDialog = new ImportDialogState(ImportKind.Games);
                _ = RunImportGamesAsync(selected);
                return ControlReply.Ok();
            }
            case ("POST", "/ipa"):
                if (!await ControlConnected()) return ControlReply.Bad(LibraryNotReady(), 409);
                return ControlGame(r) is { } ipaGame ? await ControlExport(ipaGame, r.Flag("spaceOverride")) : NoGame;
            case ("POST", "/update-game"):   // #2875：同游戏库详情区「更新这款」，可一次给几款（s2armctl update <游戏号…>）；只在电脑上做、不要设备。
            {                                 //   各款按按钮同一判据：没出过 iPhone 包 / 无需更新 / 已在更新 / 按钮置灰的跳过并写原因；作业层同库一单一单做（后点的排队）
                if (r.Strings("gameIds") is not { Length: > 0 } ids) return ControlReply.Bad("缺 gameIds：要更新的游戏号列表");
                var started = new List<string>(); var skipped = new Dictionary<string, object?>();
                foreach (var id in ids.Distinct(StringComparer.OrdinalIgnoreCase))
                {
                    if (catalog?.Games.FirstOrDefault(g => !g.Hidden && g.Id.Equals(id, StringComparison.OrdinalIgnoreCase)) is not { } game) { skipped[id] = "没有这个 gameId"; continue; }
                    var state = UpdateStateOf(game);
                    var block = ExportChoice.BlockReasonKey(game.LocationState, SGradeUpgrading(game), BlockingJob(game));
                    string? why = state == ExportChoice.Update.Hidden ? "这款没出过 iPhone 包" : state == ExportChoice.Update.UpToDate ? "无需更新"
                        : GameUpdating(game.Id) ? "已在更新中" : block is not null ? "这款此刻不能更新：" + T(block) : null;
                    if (why is not null) { skipped[game.Id] = why; continue; }
                    _ = UpdateGameAsync(game); started.Add(game.Id);
                }
                var reply = new Dictionary<string, object?> { ["ok"] = started.Count > 0, ["started"] = started, ["skipped"] = skipped };
                return started.Count > 0 ? ControlReply.Json(reply) : ControlReply.Bad("一款都没起：" + string.Join("；", skipped.Select(kv => kv.Key + " " + kv.Value)), 409);
            }
            case ("POST", "/android-update"):   // 同详情区安卓「更新这款」按钮（0.7.2，同 Mac 控制口）：同一个 StartAndroidExport，按钮不出 / 置灰时同样不做
            {
                if (ControlGame(r) is not { } androidGame) return NoGame;
                var androidState = ExportChoice.AndroidUpdateState(androidEnabled, androidGame.AndroidReady, androidGame.AndroidUpdate);
                if (androidState != ExportChoice.Update.Suggested)
                    return ControlReply.Bad(androidState == ExportChoice.Update.UpToDate ? "这款的安卓包无需更新" : "这款没出过安卓包（或安卓出包关着）", 409);
                if (PhoneBlockedFor(androidGame) || BusyFor(androidGame) || androidGame.LocationState is "missing" or "offline" || SGradeUpgrading(androidGame) || androidUpdating.Contains(androidGame.Id))
                    return ControlReply.Bad("这款有作业在跑、存放位置没连上或在做 S 级优化升级：等它好了再来", 409);
                var pushedTo = await ExportAndroidAsync(androidGame);   // 同按钮：现读手机列表后定推不推
                return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = true, ["serial"] = pushedTo ?? "" });
            }
            case ("POST", "/selfsign"):   // 同游戏库「导出自签包」（同 Mac 控制口）
                if (ControlBusy) return Busy();
                if (ControlGame(r) is not { } selfSignGame) return NoGame;
                ExportSelfSign(selfSignGame);
                return ControlReply.Ok();
            case ("POST", "/batch"):   // 批量出包（同 Mac 控制口、同界面清单页）：建批次后一款接一款地出，进度看 GET /state 的 batch
            {
                if (ControlBusy || batchRunning) return Busy();
                if (batchState is { Summary.Done: false })   // 上一批暂停着 / 没出完：不盖掉（审计 P2-270，同 Mac）
                    return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = false, ["error"] = "上一批还没出完：在 S2Arm 的批量出包页「重试」/「继续」，或点「完成」清掉再建" }, 409);
                var (want, why) = BatchClient.ControlGames(r.Body);
                if (why is not null) return ControlReply.Bad(why);
                foreach (var (gid, _) in want)
                    if (BatchGame(gid) is null) return ControlReply.Bad("没有这个 gameId：" + gid);
                if (ControlMetalGate(want.Any(w => w.Platforms.Contains("iphone"))) is { } metalGate) return metalGate;
                var ids = want.Select(w => BatchGame(w.GameId)!.Id).ToList();
                OpenBatch(ids, []);
                if (r.Text("location") is { Length: > 0 } location) { locationsFor = ids[0]; exportLocation = location; }
                batchControlPlatforms = want.ToDictionary(w => BatchGame(w.GameId)!.Id, w => w.Platforms);
                var skipped = batchDraft.Where(row => row.Problem is not null)
                    .Select(row => new Dictionary<string, object?> { ["gameId"] = row.Id, ["reason"] = row.Problem }).ToList();
                if (batchDraft.All(row => row.Problem is not null)) { batchControlPlatforms = null; return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = false, ["skipped"] = skipped }, 409); }
                // 等批次真建成、编排作业起了再回 ok（审计 P1-166：原先先回 ok、后台才建，建失败时 s2armctl batch 空等或按上一批退出；同 Mac createBatch）
                if (!await StartBatchAsync())
                    return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = false, ["error"] = batchError.Length > 0 ? batchError : "批次没建成", ["skipped"] = skipped }, 409);
                return ControlReply.Json(new Dictionary<string, object?> { ["ok"] = true, ["skipped"] = skipped });
            }
            case ("POST", "/build"):
                if (!await ControlConnected()) return ControlReply.Bad(LibraryNotReady(), 409);   // 同 /keys：先把游戏库连上，catalog 空时不报「没有这个 gameId」（#3081）
                switch (r.Text("target") ?? "ios")
                {
                    case "ios" or "iphone" or "ipad":
                        exportIos = true; exportTv = false; exportAndroid = false;   // 明说了目标：不沿用上一条命令（android）或界面上勾的平台
                        return ControlGame(r) is { } buildGame ? await ControlExport(buildGame, r.Flag("spaceOverride")) : NoGame;
                    case "mac" or "macos": return MacOnly("Mac 版导出");
                    case "android":   // 开关缺省开；只有作业层 androidDevices 明说关（S2A_ANDROID_EXPORT=0）才 409，探测失败不算关：serial = 出好装到哪台（s2armctl build <gid> android --serial）
                        if (!androidEnabled) await LoadAndroidPhonesAsync();
                        if (!androidEnabled) return ControlReply.Json(new Dictionary<string, object?> { ["error"] = "即将上线，敬请期待", ["comingSoon"] = true }, 409);
                        if (ControlGame(r) is not { } androidGame) return NoGame;
                        exportIos = false; exportTv = false; exportAndroid = true; androidPhoneChoice = r.Text("serial") ?? "";
                        return await ControlExport(androidGame, r.Flag("spaceOverride"));
                    case "harmony" or "ohos": return ControlReply.Json(new Dictionary<string, object?> { ["error"] = "即将上线，敬请期待", ["comingSoon"] = true }, 409);
                    default: return ControlReply.Bad("target 只认 ios / android / harmony");
                }
            case ("POST", "/prepare"): return MacOnly("Mac 编译");
            case ("POST", "/launch"): return MacOnly("在电脑上启动游戏");
            case ("POST", "/fonts"): return ControlReply.Bad($"{HostName} 版用应用自带的开源字体，不能换", 409);
            case ("POST", "/customize"):
            {
                if (ControlBusy) return Busy();
                if (ControlGame(r) is not { } customized) return NoGame;
                _ = CustomizeAsync(customized, r.Text("name"), r.Text("coverPath"));
                return ControlReply.Ok();
            }
            case ("POST", "/mods"):   // 资源替换 mod（同游戏库「Mod…」页 ModsPage.cs、同 Mac 控制口）：import [路径] / enable {名字: 真/假} / remove [名字]；都不给只列
            {
                if (ControlBusy) return Busy();
                if (ControlGame(r) is not { } modded) return NoGame;
                var extra = new Dictionary<string, object?>();
                if (r.Strings("import") is { Length: > 0 } imp) extra["modsImport"] = imp.Cast<object?>().ToList();
                if (r.Strings("remove") is { Length: > 0 } rem) extra["modsRemove"] = rem.Cast<object?>().ToList();
                if (r.Body.ValueKind == System.Text.Json.JsonValueKind.Object && r.Body.TryGetProperty("enable", out var en) && en.ValueKind == System.Text.Json.JsonValueKind.Object)
                {
                    var want = new Dictionary<string, object?>();
                    foreach (var kv in en.EnumerateObject()) if (kv.Value.ValueKind is System.Text.Json.JsonValueKind.True or System.Text.Json.JsonValueKind.False) want[kv.Name] = kv.Value.GetBoolean();
                    if (want.Count > 0) extra["modsEnable"] = want;
                }
                var job = await PackJobClient.RunAsync(PackRequest(extra.Count == 0 ? "community" : "communitySave", modded.Id, extra.Count == 0 ? null : extra), null, CancellationToken.None);
                if (!job.Report.Succeeded) return ControlReply.Bad(job.Report.Message.Length > 0 ? job.Report.Message : job.Report.State);
                var res = job.Report.Result;
                if (modsFor?.Id == modded.Id) { modsList = null; Dispatcher.UIThread.Post(Render); }   // 「Mod…」页开着就重读
                return ControlReply.Json(new Dictionary<string, object?>
                {
                    ["mods"] = res.TryGetProperty("mods", out var m) ? m.Clone() : null,
                    ["modsImported"] = res.TryGetProperty("modsImported", out var d) ? d.Clone() : null
                });
            }
            case ("POST", "/delete"):   // 同界面「删除这款游戏」（delete 作业）；控制口不弹确认，由 AI 先问过玩家
            {
                if (ControlBusy) return Busy();
                if (ControlGame(r) is not { } doomed) return NoGame;
                BeginGameJob("delete", doomed);
                return ControlReply.Ok();
            }
            case ("POST", "/diagnostics"):
            {
                if (r.Text("action") == "pull") return ControlReply.Bad($"{HostName} 版不能拉回 iPhone 诊断：装机日志用 s2armctl logs 读", 409);
                if (r.Text("action") != "export" || r.Text("path") is not { Length: > 0 } output) return ControlReply.Bad("action 要 export，并带 path");
                if (ControlBusy) return Busy();
                if (!await ControlConnected()) return ControlReply.Bad(LibraryNotReady(), 409);
                var job = await LibraryJobClient.RunAsync(paths, privateRoot, connectedFolder!, libraryId, "diagnostics", [output], CancellationToken.None);
                return job.Report.Succeeded ? ControlReply.Ok() : ControlReply.Bad(job.Report.Message, 500);
            }
            case ("POST", "/installCheck"):
            {
                if (ControlGame(r) is not { } game) return NoGame;
                selectedGame = game.Id; readinessFor = game.Id; readiness = null;
                Navigate("install");
                _ = CheckInstallAsync();
                return ControlReply.Ok();
            }
            case ("POST", "/install"):
                return ControlGame(r) is { } installGame ? ControlInstall(installGame, AcceptFlags(r), r.Text("mode") == "export") : NoGame;
            case ("POST", "/install-action"):   // 同点装机前清单那一项的按钮（11-19 落点契约，同 Mac）：按 id 找当前清单那一项的 action，走同一个 RunInstallAction
            {
                if (ControlGame(r) is not { } game) return NoGame;
                if (readiness is not { } ready || !string.Equals(readinessFor, game.Id, StringComparison.OrdinalIgnoreCase))
                    return ControlReply.Bad("还没有这款的装机清单：先 POST /installCheck，等 GET /state 的 installReadiness 出来", 409);
                if (ready.Items.FirstOrDefault(i => i.Id == r.Text("id")) is not { } item) return ControlReply.Bad("清单里没有这一项");
                if (item.Ok || item.Action is null) return ControlReply.Bad("这一项已经好了，或者没有要点的按钮", 409);
                return RunInstallAction(item.Action, game) ? ControlReply.Ok() : ControlReply.Bad(installDiagnostics.Length > 0 ? installDiagnostics : "没做成", 500);
            }
            case ("POST", "/console-action"):   // 同点总控台这台手机上的按钮（11-19，同 Mac）：只认 GET /state 的 phoneConsole 里这台此刻显示的动作，走界面同一个 RunConsoleAction
            {
                if (r.Text("device") is not { Length: > 0 } device) return ControlReply.Bad("缺 device：说明是哪台手机（GET /state 的 phoneConsole）");
                if (phoneOverview?.Phones.FirstOrDefault(p => p.Device == device) is not { } phone) return ControlReply.Bad("总控台里没有这台手机（先看 GET /state 的 phoneConsole）", 409);
                var shown = PhoneOverview.Actions(phone);
                if (r.Text("action") is not { } action || !shown.Contains(action)) return ControlReply.Bad("这台手机的总控台上没有这个按钮（此刻有：" + string.Join(" / ", shown) + "）", 409);
                if (installBusy) return Busy();
                return RunConsoleAction(action, device, r.Strings("gameIds"), r.Text("bundleId")) is { } why ? ControlReply.Bad(why, 409) : ControlReply.Ok();
            }
            case ("POST", "/uninstall"):
            {
                if (ControlGame(r) is not { } game) return NoGame;
                if (ControlBusy) return Busy();
                selectedGame = game.Id;
                Navigate("install");
                _ = RunPhoneJobAsync(game, "installRemove", "install.remove", AcceptFlags(r), ask: false);
                return ControlReply.Ok();
            }
            case ("POST", "/update-phone"):   // 更新 iPhone 上的 S2Arm（v0.3.0，同 Mac 控制口 / 游戏库顶栏按钮，InstallModePage.cs）
                return ControlUpdatePhone(r);
            case ("POST", "/restore-iphone"):   // s2armctl restore-iphone：装回上一版手机 S2Arm（同 Mac 控制口）
            {
                if (ControlGame(r) is not { } game) return NoGame;
                if (ControlBusy) return Busy();
                selectedGame = game.Id;
                Navigate("install");
                _ = RunPhoneJobAsync(game, "installRestore", "install.restore");
                return ControlReply.Ok();
            }
            case ("POST", "/cancel"):
            {
                // 按任务号取消（启动器剃刀 W20）：原先不看 taskId，停的是「出包 / 导入 / 游戏库」里先排到的那个，装机根本停不了
                if (r.Text("taskId") is not { } taskId) return ControlReply.Bad("缺 taskId");
                if (jobs.FirstOrDefault(j => j.TaskId == taskId) is not { } running)
                    return ControlReply.Bad(AnyJob ? "这个 taskId 不是正在跑的作业（正在跑：" + string.Join("、", jobs.Select(j => j.TaskId)) + "）" : "没有能取消的作业", 409);
                running.Cancellation.Cancel();
                return ControlReply.Ok();
            }
            case ("POST", "/retry"):
            {
                var task = ControlJournal.Tasks(privateRoot, 500).FirstOrDefault(t => t.GetProperty("id").GetString() == r.Text("taskId"));
                if (task.ValueKind == System.Text.Json.JsonValueKind.Undefined) return ControlReply.Bad("没有这个 taskId");
                var id = task.TryGetProperty("gameId", out var value) ? value.GetString() : null;
                var game = catalog?.Games.FirstOrDefault(g => g.Id == id && !g.Hidden);
                return (task.GetProperty("operation").GetString(), game) switch
                {
                    ("ipa", { } g) => await ControlExport(g),
                    ("install", { } g) => ControlInstall(g, AcceptFlags(r)),
                    _ => ControlReply.Bad("这条任务不能直接重试：照原样再发一次命令（keys / games 带路径）")
                };
            }
            case ("POST", "/update"):
                switch (r.Text("action"))
                {
                    case "restart":
                        if (updateReady is null && availableUpdate is null) return ControlReply.Bad("没有新版", 409);   // 还没下好：同玩家点「现在更新」，先下、下完接着装
                        if (ControlBusy) return Busy();
                        Dispatcher.UIThread.Post(() => RestartToUpdate(), DispatcherPriority.Background);   // 先把回复发出去，再退出
                        return ControlReply.Ok();
                    case "retry":
                        _ = DownloadUpdateAsync();
                        return ControlReply.Ok();
                    default: return ControlReply.Bad("action 只认 restart / retry");
                }
            case ("POST", "/library"):
                if (r.Text("path") is not { Length: > 0 } library) return ControlReply.Bad("缺 path");
                if (ControlBusy) return Busy();
                libraryMoveFrom = r.Flag("move") ? connectedFolder : null;
                ConnectLibrary(Path.GetFullPath(library));
                return ControlReply.Ok();
            case ("POST", "/select"):
                if (r.Text("gameId") is { } selection) selectedGame = selection;
                return ControlReply.Ok();
            case ("POST", "/onboarding"): return ControlReply.Ok($"{HostName} 版没有引导页，已忽略");
            case ("POST", "/environment"):
                if (!busy) _ = CheckAsync();
                return ControlReply.Ok();
            case ("POST", "/show"):   // 打开某一页（同点顶栏「环境检查」/ 游戏的「出包」/ 回游戏库，同 Mac）：AI 照手册操作、截图核界面用
                switch (r.Text("page"))
                {
                    case "environment": Navigate("settings"); break;
                    case "library": Navigate("library"); break;
                    case "export":
                        if (ControlGame(r) is not { } showGame) return NoGame;
                        selectedGame = showGame.Id; OpenBuild(); break;
                    case "install":   // 装机页（进度 / 完成页），同点顶栏「查看结果」
                        if (ControlGame(r) is not { } installShow) return NoGame;
                        selectedGame = installShow.Id; Navigate("install"); break;
                    default: return ControlReply.Bad("page 只认 environment / export / library / install");
                }
                return ControlReply.Ok();
            case ("POST", "/refresh"):
                if (ControlBusy) return Busy();
                libraryFolder = connectedFolder ?? libraryFolder;
                libraryOperation = RunLibraryAsync("catalog", null);
                return ControlReply.Ok();
            case ("POST", "/dismiss"):   // 关掉提示框：报错条，以及更新弹窗 / 新功能大窗（同玩家点关闭：这一版 / 这一期不再弹）
                importError = ""; keysRejected = false; presented = null;
                if (updatePopup is not null) CloseUpdatePopup();
                Render();
                return ControlReply.Ok();
            default:
                return ControlReply.Bad($"不认识 {r.Method} {r.Path}", 404);
        }
    }

    private static readonly (string Call, string What)[] Endpoints =
    [
        ("GET /state", "当前界面状态：环境检查（checks）、密钥、游戏列表、作业记录（tasks）"),
        ("GET /snapshot", "主窗口截图（PNG）"),
        ("POST /mods {gameId, import?:[路径], enable?:{名字: 真/假}, remove?:[名字]}", "资源替换 mod（同游戏库「Mod…」页）：导入 zip / 文件夹、开关、删除；都不给只列；下次装到 iPhone 时推过去"),
        ("POST /keys {path}", "导入 prod.keys"),
        ("POST /games {paths:[…]}", "放入游戏（NSP / XCI 文件、游戏文件夹或解包好的游戏文件夹）"),
        ("POST /build {gameId, target, spaceOverride?, serial?}", "出包：spaceOverride = true 同界面「仍然继续」；target = ios（iPhone / iPad，缺省）；android 在开关后（缺省开，S2A_ANDROID_EXPORT=0 关、关着回 409），serial = 出好装到那台手机；harmony 回 409「即将上线」"),
        ("POST /update-game {gameIds:[…]}", "同详情区「更新这款」，可一次给几款：只在电脑上重编 / 刷新、不要设备；同库一单一单做（后起的排队），没出过 iPhone 包 / 无需更新 / 已在更新的跳过并写原因；进度看 GET /state"),
        ("POST /android-update {gameId}", "同详情区安卓「更新这款」：重出这款的安卓包，连着唯一一台安卓手机就接着推；没出过 / 无需更新 / 这款在忙回 409"),
        ("POST /customize {gameId, name?, coverPath?}", "改游戏显示名 / 封面（JPG、PNG）；不传的不动，传空字符串恢复默认；下次装到 iPhone 时带上"),
        ("POST /ipa {gameId, spaceOverride?}", "打 iPhone 包（出 IPA + 资源包）；spaceOverride = true 同界面「仍然继续」"),
        ("POST /batch {games:[{gameId, platforms:[mac|iphone]}], location?}", "批量出包：一批几款、每款出哪些平台（Windows 只出 iPhone，要了 Mac 记失败「这台电脑出不了这个平台的包」），location = 一批共用的存放位置；一款接一款地出，失败不挡后面、磁盘满暂停；进度看 GET /state 的 batch（summary / items）"),
        ("POST /installCheck {gameId}", "装机前清单：几秒后看 GET /state 的 installReadiness"),
        ("POST /install-action {gameId, id}", "同点装机前清单那一项的按钮（项的 action：openExport / openImpactor / devCertSettings）；做成后 GET /state 的 presented 是这个 action，已好 / 没按钮回 409"),
        ("POST /install {gameId, acceptDropped?, acceptNoBackup?, acceptStale?}", "用 Impactor 装到 iPhone（不用先 installCheck，缺什么作业报真实原因；Apple ID 由玩家本人在 Impactor 里登录）；可确认的失败码先问玩家、同意了带对应参数再发：container_would_drop → acceptDropped（手机上有别的电脑装的游戏这次带不上）、save_backup_failed → acceptNoBackup（覆盖前没能备份存档）、container_stale → acceptStale（旧资源包要重出）"),
        ("POST /show {page: environment|library|export|install, gameId?}", "打开环境检查 / 回游戏库 / 打开这款的出包页 / 装机页（同点对应按钮）"),
        ("POST /update-phone {ask?, acceptStale?, repack?, acceptDropped?, acceptNoBackup?}", "更新 iPhone 上的 S2Arm（同游戏库右上角按钮；GET /state 的 phoneUpdates 不空才有）：本版壳 + 手机上已有的程序模块，只装 App；有要按新版重新出包的款时没带 acceptStale 回 409 并列出 stale，repack = true 时更新完把它们排进批量出包、出完自动装；作业报可确认的失败码时（同 /install）玩家同意后带对应参数再发"),
        ("POST /console-action {device, action, gameIds?, bundleId?}", "同点总控台这台手机上的按钮：action 只认 GET /state 的 phoneConsole 里这台此刻显示的（installShell / updateShell / renewShell / exportShellIpa / handOverIdentity / updateSelected / pushS2arm / exportS2arm / chooseApp）；gameIds = 推 / 导出哪几款（不给 = 总控台勾选的）；chooseApp 带 bundleId = 选用 phoneConsole 里这台 candidates 的哪一个（同一台手机装着不止一个 S2Arm 时）；没有这个按钮回 409"),
        ("POST /uninstall {gameId, acceptDropped?}", "从 iPhone 上的 S2Arm 删一款；acceptDropped 同 /install"),
        ("POST /cancel {taskId} | /retry {taskId}", "停掉在跑的作业 / 重试出包、装机任务"),
        ("POST /diagnostics {action:export, path}", "导出诊断包（已脱敏的 zip）"),
        ("POST /environment", "重新检查环境"), ("POST /refresh", "刷新游戏库"),
        ("POST /update {action:restart|retry}", "更新：restart = 重启并换上已下载好的新版，retry = 重试下载；进度看 GET /state 的 update"),
        ("POST /library {path}", "换游戏库位置（外接盘也行，换后要重新放游戏）"),
        ("POST /dismiss", "关掉提示"), ("POST /select {gameId}", "选中一款"),
    ];

    /// <summary>GET /state 的 batch（同 Mac S2ArmControl）：running、summary、next、items（每款每个平台的 state / message / output）、paused；没有批次为 null</summary>
    private Dictionary<string, object?>? ControlBatch() => batchState is not { } s ? null : new()
    {
        ["running"] = batchRunning,
        ["summary"] = new Dictionary<string, object?> { ["total"] = s.Summary.Total, ["completed"] = s.Summary.Completed, ["failed"] = s.Summary.Failed,
            ["cancelled"] = s.Summary.Cancelled, ["pending"] = s.Summary.Pending, ["done"] = s.Summary.Done, ["unsent"] = s.Summary.Unsent },
        ["next"] = s.Next is { } n ? new Dictionary<string, object?> { ["gameId"] = n.GameId, ["platform"] = n.Platform } : null,
        ["items"] = s.Items.Select(i => new Dictionary<string, object?>
        {
            ["gameId"] = i.GameId, ["name"] = i.Name, ["platforms"] = i.Platforms,
            ["results"] = i.Platforms.ToDictionary(p => p, p => (object?)new Dictionary<string, object?>
                { ["state"] = i.Results[p].State, ["message"] = i.Results[p].Message, ["code"] = i.Results[p].Code, ["output"] = i.Results[p].Output })
        }).ToList(),
        ["paused"] = s.Paused,
    };

    private Dictionary<string, object?> ControlState()
    {
        var keysReady = catalog?.KeysReady;
        var games = (catalog?.Games ?? []).Where(g => !g.Hidden).Select(g => new Dictionary<string, object?>
        {
            ["id"] = g.Id, ["name"] = g.Name, ["customName"] = g.CustomName, ["customCover"] = g.CustomCover, ["display"] = g.Version, ["compatibility"] = "", ["ready"] = g.IphoneReady, ["iphoneReady"] = g.IphoneReady,
            ["androidReady"] = g.AndroidReady, ["androidUpdate"] = g.AndroidUpdate ?? [],   // 0.7.2：同详情区安卓角标 / 「更新这款」读的 catalog 字段
            ["needsPreparation"] = false, ["needsKeys"] = g.NeedsKeys, ["buildable"] = g.Missing.Count == 0, ["missing"] = g.Missing,
            ["baseBytes"] = (g.Packages ?? []).Where(p => p.Type == "base").Sum(g.OwnBytes), ["bytes"] = g.TotalBytes
        }).ToList();
        // overall：整单进度 0–1（作业层事件里最新的 overall，pack/jobs/overall.py；没有为 null），同 Mac state() 的 session，给测试 / 验收读。导入页不记作业事件的 overall，为 null
        object? session = null;
        if (packRunning) session = new Dictionary<string, object?> { ["kind"] = "ipa", ["gameId"] = packGame?.Id, ["name"] = packGame?.Name, ["phase"] = "running", ["overall"] = packTrack.Overall };
        else if (phoneUpdating) session = new Dictionary<string, object?> { ["kind"] = "installUpdate", ["gameId"] = null, ["name"] = "正在更新 iPhone 上的 S2Arm", ["phase"] = "running",
            ["done"] = updateDone, ["total"] = updateTotal, ["overall"] = updateTrack.Overall };
        else if (importBusy) session = new Dictionary<string, object?> { ["kind"] = "import", ["gameId"] = null, ["name"] = importJobName, ["phase"] = "running", ["overall"] = null };
        else if (installBusy) session = new Dictionary<string, object?> { ["kind"] = "install", ["gameId"] = installGameId, ["name"] = installGameName, ["phase"] = "running",   // 装的那款，不是当前选中的（#308）
            ["done"] = installDone, ["total"] = installTotal, ["unit"] = installUnit, ["overall"] = installTrack.Overall };
        object? install = null;
        if (readiness is { } ready && readinessFor is { } readyFor)
            install = new Dictionary<string, object?>
            {
                ["gameId"] = readyFor, ["ready"] = ready.Ready, ["device"] = ready.Device, ["account"] = ready.Account,
                ["items"] = ready.Items.Select(i => new Dictionary<string, object?>
                    { ["id"] = i.Id, ["ok"] = i.Ok, ["waiting"] = i.Waiting, ["title"] = i.Title, ["detail"] = i.Detail, ["who"] = i.Who,
                      ["action"] = i.Action, ["url"] = i.OfficialUrl?.ToString() }).ToList()
            };
        return new()
        {
            ["frontend"] = "S2Arm " + HostName, ["platform"] = HostPlatform,
            ["selection"] = page, ["selectedGame"] = selectedGame, ["showOnboarding"] = false, ["onboardingStep"] = 0,
            ["keyStatus"] = keysReady == true ? "已导入" : keysReady == false ? "没有密钥" : "还没读到", ["hasImportedKeys"] = keysReady == true,
            ["waitingForAccess"] = null, ["environmentReady"] = report?.Ready == true, ["runtimeReady"] = report?.Ready == true,
            ["checkingEnvironment"] = busy,
            ["checks"] = (report?.Checks ?? []).Select(c => new Dictionary<string, object?>
                { ["name"] = c.Name, ["ok"] = c.Status == "ok" || !c.Blocking, ["message"] = c.Message, ["group"] = "", ["action"] = c.Action }).ToList(),
            ["library"] = connectedFolder, ["games"] = games, ["session"] = session, ["busy"] = ControlBusy,
            ["tasks"] = ControlJournal.Tasks(privateRoot), ["queue"] = exportQueue.Select(q => q.Game.Id).ToList(), ["notice"] = null,
            ["error"] = importError.Length > 0 ? importError : aiControlError.Length > 0 ? aiControlError : null,
            ["installReadiness"] = install, ["presented"] = presented, ["installMode"] = ControlInstallMode(), ["phoneUpdates"] = ControlPhoneUpdates(),
            ["phoneConsole"] = phoneOverview?.ConsoleState(),   // 总控台每台手机实际显示的按钮（11-19，同 Mac；与界面同一个来源 PhoneOverview.Actions）；开关关着 = null ["update"] = UpdateStatus, ["batch"] = ControlBatch(), ["cachedAt"] = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds() / 1000.0,
            ["lastSnapshotPath"] = "", ["windows"] = Array.Empty<object>(),
        };
    }
}
