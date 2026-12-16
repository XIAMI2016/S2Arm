// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 游戏库的两件事：更新 / 导出（0.6.4 改版，维护者 11-21 定稿；同 Mac 前端同一份作业层契约）。
//   更新：作业 updateGame，只在电脑上重做这一款（重编着色器库 + 按本版改写器刷新程序），不找设备、不推、不二次确认；
//         做过 iPhone 版的款才有按钮：有原因 = 主色「更新这款」+ 橙色原因行，全对上 = 灰色「无需更新」；做完重拉 updateHints，做不齐的黄字列在按钮下。
//   导出：一个入口「导出…」→ 导出确认页（page = "exportgame"）：① 怎么签名 ② 出法 ③ 导到哪（设备多选，默认都不勾 = 导出到文件夹并打开）→ 开始；
//         开始后同一页变逐台结果（每台一行、失败的单独重试）。原先的「推到 iPhone」「导出自签包」「更新这款 = 推」和出包页「出完之后」都并进这里。
//   判定规则（按钮三态、设备行可勾规则、起哪几单 install）在 Protocol/ExportChoice.cs，这里只画和串作业。
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Platform.Storage;
using Avalonia.Threading;
using S2Arm.Launcher.Protocol;

namespace S2Arm.Launcher;

public sealed partial class EnvironmentWindow
{
    // ---- 更新这款（作业 updateGame）----

    /// <summary>正在更新的款：进度（作业 overall 或 done / total 折成 0–1，没有 = null）与当前步骤说明（作业原句）</summary>
    private readonly Dictionary<string, (double? Fraction, string Message)> gameUpdating = new(StringComparer.OrdinalIgnoreCase);
    /// <summary>正在更新的款当前这一段的计数（作业事件 doneUnits / totalUnits / unit）与速率起点：重编着色器库一段可能几小时，
    /// 只看整单百分比分不出卡没卡（11-21），按钮下写「3214 / 8191 MB · 1.2 MB/s · 还剩约 68 分钟」（同 Mac HeroUpdateLines）</summary>
    private readonly Dictionary<string, (double Done, double Total, string Unit, double T0, double D0, double? Rate)> gameUpdateCount = new(StringComparer.OrdinalIgnoreCase);
    /// <summary>最近一次更新的结局：成没成、没成的原因（作业原句）、做不齐的黄字（诊断 update_incomplete 的玩家句）</summary>
    private readonly Dictionary<string, (bool Ok, string Message, IReadOnlyList<string> Warnings)> gameUpdated = new(StringComparer.OrdinalIgnoreCase);
    private bool GameUpdating(string? gameId) => gameId is not null && gameUpdating.ContainsKey(gameId);
    /// <summary>黄字带「重新添加原件…」的款（#1961，诊断 facts.action = relinkSource）：offer = 给按钮；checking = 正在核对；done = 已找回；其余 = 核对没过的原句</summary>
    private readonly Dictionary<string, string> gameRelink = new(StringComparer.OrdinalIgnoreCase);
    /// <summary>上一次「更新这款」回了要整款重出、原件在（#1961，诊断 facts.action = repack）：按钮下写建议 +「重新出包」按钮，不自动排（玩家点了才排）</summary>
    private readonly Dictionary<string, bool> gameRepack = new(StringComparer.OrdinalIgnoreCase);
    /// <summary>上一次更新带 action 那条诊断的 facts.why（为什么要整款重出，建议句按它出）与那条黄字原句（画了建议句就不再重复列）</summary>
    private readonly Dictionary<string, string> gameRepackWhy = new(StringComparer.OrdinalIgnoreCase);
    private readonly Dictionary<string, string> gameActionLine = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>更新按钮三态：要整款重新出包算「有事要做」——原因清空了也不出灰色「无需更新」和下方「建议重新出包」并存（同 Mac updateButton）</summary>
    private ExportChoice.Update UpdateStateOf(LibraryGame game)
    {
        var state = ExportChoice.UpdateState(game.IphoneReady, UpdateReasons(game));
        return state == ExportChoice.Update.UpToDate && RepackNoteNeeded(game) ? ExportChoice.Update.Suggested : state;
    }

    private bool RepackNoteNeeded(LibraryGame game) =>
        UpdateRepack.NoteNeeded(UpdateReasons(game), gameRepack.GetValueOrDefault(game.Id),
            gameRelink.TryGetValue(game.Id, out var relink) && relink == "done", relinkPending: gameRelink.ContainsKey(game.Id) && relink != "done");

    /// <summary>点「更新这款」：不二次确认，按钮当场变进度；做完拿结果里还剩的原因换掉提示（空 = 已是最新 → 灰色「无需更新」），再重拉一次 updateHints</summary>
    private async Task UpdateGameAsync(LibraryGame game)
    {
        if (GameUpdating(game.Id) || connectedFolder is null || libraryId is null) return;
        var front = BeginJob(JobKind.Update, game.Id);
        gameUpdating[game.Id] = (null, ""); gameUpdated.Remove(game.Id); gameRelink.Remove(game.Id); gameRepack.Remove(game.Id);
        gameRepackWhy.Remove(game.Id); gameActionLine.Remove(game.Id);
        Render();
        try
        {
            var job = await PackJobClient.RunAsync(PackRequest("updateGame", game.Id), e => Dispatcher.UIThread.Post(() =>
            {
                double? fraction = null;
                if (e.TryGetProperty("overall", out var o) && o.ValueKind == System.Text.Json.JsonValueKind.Number) fraction = o.GetDouble();
                else if (e.TryGetProperty("done", out var d) && d.ValueKind == System.Text.Json.JsonValueKind.Number &&
                         e.TryGetProperty("total", out var t) && t.ValueKind == System.Text.Json.JsonValueKind.Number && t.GetDouble() > 0) fraction = d.GetDouble() / t.GetDouble();
                var message = e.TryGetProperty("message", out var m) && m.ValueKind == System.Text.Json.JsonValueKind.String ? m.GetString() ?? "" : "";
                if (e.TryGetProperty("type", out var ty) && ty.GetString() == "stage") gameUpdateCount.Remove(game.Id);
                else if (e.TryGetProperty("doneUnits", out var du) && du.ValueKind == System.Text.Json.JsonValueKind.Number &&
                         e.TryGetProperty("totalUnits", out var tu) && tu.ValueKind == System.Text.Json.JsonValueKind.Number && tu.GetDouble() > 0)
                {
                    double dn = du.GetDouble(), tn = tu.GetDouble(), now = Clock;
                    var unit = e.TryGetProperty("unit", out var un) && un.ValueKind == System.Text.Json.JsonValueKind.String ? un.GetString() ?? "" : "";
                    var prev = gameUpdateCount.GetValueOrDefault(game.Id);
                    // 换了计数器（总数变 / 从头数）就从这一条重算速率（同 MilestoneTrack）；量满 2 秒才报速率
                    gameUpdateCount[game.Id] = !gameUpdateCount.ContainsKey(game.Id) || prev.Total != tn || dn < prev.Done
                        ? (dn, tn, unit, now, dn, null)
                        : (dn, tn, unit, prev.T0, prev.D0, now - prev.T0 >= 2 && dn > prev.D0 ? (dn - prev.D0) / (now - prev.T0) : prev.Rate);
                }
                var was = gameUpdating.GetValueOrDefault(game.Id);
                if (gameUpdating.ContainsKey(game.Id)) gameUpdating[game.Id] = (fraction ?? was.Fraction, message.Length > 0 ? message : was.Message);
                RefreshLive();   // 只换按钮那一格（大卡按钮放在活格子里）
            }), front.Token, front.Next());
            AcceptUpdateReport(game, job.Report);
        }
        catch (Exception error) when (error is LibraryProtocolException or IOException or UnauthorizedAccessException or ArgumentException or
            InvalidOperationException or OperationCanceledException or PlatformNotSupportedException or System.ComponentModel.Win32Exception)
        { gameUpdated[game.Id] = (false, error.Message.Length > 0 ? error.Message : error.GetType().Name, []); }
        finally { EndJob(front); gameUpdating.Remove(game.Id); gameUpdateCount.Remove(game.Id); Render(); }
        await RefreshUpdateHintsAsync();   // 判据照旧以 updateHints 为准（只读指纹、秒回）
    }

    /// <summary>收下 updateGame 的结局：黄字（诊断 update_incomplete 的玩家句）、原件不在给「重新添加原件…」、
    /// 要整款重出（#1961，facts.action = repack）只记下、按钮下给建议 +「重新出包」，不自动排；成没成、结果里还剩的原因照旧。</summary>
    private void AcceptUpdateReport(LibraryGame game, LibraryJobResult report)
    {
        var warnings = new List<string>();
        if (report.Diagnostics.ValueKind == System.Text.Json.JsonValueKind.Array)
            foreach (var d in report.Diagnostics.EnumerateArray())
                if (d.TryGetProperty("code", out var c) && c.GetString() == "update_incomplete" &&
                    (d.TryGetProperty("summary", out var s) || d.TryGetProperty("message", out s)) && s.GetString() is { Length: > 0 } line && !warnings.Contains(line))
                    warnings.Add(line);
        if (UpdateRepack.NeedsSource(report.Diagnostics)) gameRelink[game.Id] = "offer";
        if (report.Succeeded && report.Result.TryGetProperty("reasons", out var rs) && rs.ValueKind == System.Text.Json.JsonValueKind.Array)
        {
            var left = rs.EnumerateArray().Select(r => r.GetString() ?? "").Where(r => UpdateReasonKey(r) is not null).ToArray();
            if (left.Length > 0) updateHints[game.Id] = left; else updateHints.Remove(game.Id);
        }
        gameUpdated[game.Id] = (report.Succeeded, report.Succeeded ? "" : report.Message.Length > 0 ? report.Message : report.State, warnings);
        gameRepack[game.Id] = UpdateRepack.Requested(report.Diagnostics);
        if (UpdateRepack.Why(report.Diagnostics) is { } why) gameRepackWhy[game.Id] = why; else gameRepackWhy.Remove(game.Id);
        if (UpdateRepack.ActionLine(report.Diagnostics) is { } actionLine) gameActionLine[game.Id] = actionLine; else gameActionLine.Remove(game.Id);
        Render();
    }

    /// <summary>把这款排进从原件整款重出（#1961，只由玩家点「重新出包」触发）：复用「更新并重新出这几款」那条（OpenBatch → 只出 iPhone → StartBatchAsync），
    /// 不新造出包流程、不连手机：出完不装设备。弄不成（正在出别的批、建批次失败）把原因照实写在按钮下，不静默。</summary>
    private async Task RepackWholeGameAsync(LibraryGame game)
    {
        var plan = UpdateRepack.Plan(game.Id);
        if (batchRunning || PackBusy)
        {
            AddUpdateWarning(game.Id, "正在出别的批次，这款的整款重出还没排上：等这一批出完，再点一次「重新出包」。");
            Render(); return;
        }
        OpenBatch(plan.GameIds, []);
        batchControlPlatforms = new Dictionary<string, string[]>(plan.Platforms, StringComparer.OrdinalIgnoreCase);
        if (!await StartBatchAsync(plan.InstallAfterDevice) && batchError.Length == 0)
        {
            AddUpdateWarning(game.Id, "整款重出没排上：这款现在没有可出的平台。");
            Render();
        }
    }

    /// <summary>按钮下的黄字再多一条（同一次更新的诊断黄字一起显示）：同一句不重复堆</summary>
    private void AddUpdateWarning(string gameId, string line)
    {
        var done = gameUpdated.TryGetValue(gameId, out var d) ? d : (Ok: true, Message: "", Warnings: []);
        if (done.Warnings.Contains(line)) return;
        gameUpdated[gameId] = (done.Ok, done.Message, [.. done.Warnings, line]);
    }

    /// <summary>大卡上的更新按钮（活格子：进度事件只换它）：没做过 iPhone 版 → null；更新中 → 不可点的进度；有原因 → 主色「更新这款」；全对上 → 灰色「无需更新」</summary>
    private Control? UpdateButton(LibraryGame game)
    {
        var state = UpdateStateOf(game);
        if (state == ExportChoice.Update.Hidden) return null;
        Button button;
        if (gameUpdating.TryGetValue(game.Id, out var now))
        {
            // #2875：百分比只在 overall > 0 时写；没有计数时旁边写当前步骤（阶段名）+ 不定进度动画，不写一直不动的「0%」（ExportChoice.UpdateProgress）
            var view = ExportChoice.UpdateProgress(now.Fraction, UpdateCountText(game.Id), now.Message);
            var text = "⟳ " + T("update.button.running") + (view.Percent is { } p ? " " + p : "");
            button = Primary(text, () => { }, enabled: false);
            if (now.Message.Length > 0) ToolTip.SetTip(button, B(now.Message));
            if (view.Line is { Length: > 0 } line)
            {
                var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Children = { button } };
                if (view.Indeterminate)
                {
                    var spin = new ProgressBar { IsIndeterminate = true, Width = 80, VerticalAlignment = VerticalAlignment.Center };
                    AutomationId(spin, "library.hero.update.busy");
                    row.Children.Add(spin);
                }
                var count = new TextBlock { Text = line, Foreground = Brush.Parse("#A0A0A8"), FontSize = 12, VerticalAlignment = VerticalAlignment.Center };
                AutomationId(count, "library.hero.update.count");
                AutomationId(button, "library.hero.update");
                row.Children.Add(count);
                return row;
            }
        }
        else if (state == ExportChoice.Update.Suggested)
        {
            // 原判据 !BusyFor && 位置在 && !SGradeUpgrading；灰时悬停说原因（0.7.3）
            var block = ExportChoice.BlockReasonKey(game.LocationState, SGradeUpgrading(game), BlockingJob(game));
            button = Primary(T("update.hint.button"), () => _ = UpdateGameAsync(game), block is null);
            BlockHint(button, block);
        }
        else
        {
            button = Action("update.button.upToDate", () => { }, enabled: false);
            button.VerticalAlignment = VerticalAlignment.Center;
        }
        AutomationId(button, "library.hero.update");
        return button;
    }

    /// <summary>详情区安卓那一格（0.7.3，同 Mac HeroAndroidButton）：iPhone 那排下面单独一行、固定一个位置，出过包前后只换文字和状态、不跳行——
    /// 没出过 → 次按钮「出安卓包」；出过、catalog android.update 有项 → 主色「更新这款 · 安卓（Beta）」+ 每项一行橙色原因；空 → 灰「无需更新 · 安卓（Beta）」；
    /// 安卓出包关着 → 没有这一格。点了都走 ExportAndroidAsync（点下时现读手机列表，连着唯一一台就接着推）；置灰时悬停说原因（AndroidBlock）</summary>
    private Control? AndroidUpdateBlock(LibraryGame game)
    {
        var first = ExportChoice.AndroidFirstPack(androidEnabled, game.AndroidReady);
        var state = ExportChoice.AndroidUpdateState(androidEnabled, game.AndroidReady, game.AndroidUpdate);
        if (!first && state == ExportChoice.Update.Hidden) return null;
        var android = T("batch.android");
        var box = new StackPanel { Spacing = 4, MaxWidth = 720, HorizontalAlignment = HorizontalAlignment.Left, Margin = new Thickness(0, 6, 0, 0) };
        Button button;
        if (first)
        {
            var block = AndroidBlock(game);
            button = Action("exportgame.android.start", () => _ = ExportAndroidAsync(game), block is null);
            AutomationId(button, "library.hero.androidFirstPack");
            BlockHint(button, block);
        }
        else if (state == ExportChoice.Update.Suggested)
        {
            var block = AndroidBlock(game);
            button = Primary(T("update.hint.button") + " · " + android, () => _ = ExportAndroidAsync(game), block is null);
            AutomationId(button, "library.hero.androidUpdate");
            BlockHint(button, block);
        }
        else
        {
            button = Action("update.button.upToDate", () => { }, enabled: false);   // 灰色同 iPhone「无需更新」
            button.Content = T("update.button.upToDate") + " · " + android;
            AutomationId(button, "library.hero.androidUpdate");
        }
        button.HorizontalAlignment = HorizontalAlignment.Left;
        box.Children.Add(button);
        if (!first && state == ExportChoice.Update.Suggested)
            foreach (var key in (game.AndroidUpdate ?? []).Select(ExportChoice.AndroidReasonKey).OfType<string>())
                box.Children.Add(new TextBlock { Text = "↻ " + T(key), Foreground = Brush.Parse("#FF9F0A"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
        AutomationId(box, "android.update");
        return box;
    }

    /// <summary>安卓那一格的按钮为什么灰（0.7.3）：原判据 !PhoneBlockedFor && !BusyFor && 位置在 && !SGradeUpgrading && 没在现读手机；
    /// BusyFor 的作业包含 PhoneBlockedFor 的作业，所以 job 看全部挡着这款的作业。null = 可点</summary>
    private string? AndroidBlock(LibraryGame game) =>
        ExportChoice.BlockReasonKey(game.LocationState, SGradeUpgrading(game), BlockingJob(game), PhoneQueued(game.Id), androidUpdating.Contains(game.Id));

    /// <summary>更新中这一段的计数：「3214 / 8191 MB · 1.2 MB/s · 还剩约 68 分钟」；没有计数 → 空</summary>
    private string UpdateCountText(string gameId)
    {
        if (!gameUpdateCount.TryGetValue(gameId, out var c)) return "";
        var parts = new List<string> { c.Unit == "B" ? FormatBytes((long)c.Done) + " / " + FormatBytes((long)c.Total)
                                                     : (long)c.Done + " / " + (long)c.Total + (c.Unit is "MB" ? " MB" : "") };
        if (c.Rate is { } rate && rate > 0)
        {
            parts.Add(c.Unit == "B" ? FormatBytes((long)rate) + "/s" : rate.ToString("0.0") + (c.Unit is "MB" ? " MB/s" : "/s"));
            var left = (c.Total - c.Done) / rate;
            parts.Add(T("install.eta").Replace("{0}", left < 90 ? Math.Max(1, (int)left) + T("install.eta_seconds") : (int)Math.Round(left / 60) + T("install.eta_minutes")));
        }
        return string.Join(" · ", parts);
    }

    /// <summary>按钮上方：对不上几样写几行橙色原因 + 末行说点了会怎样（只在建议更新、没在更新时）</summary>
    private Control? UpdateReasonLines(LibraryGame game)
    {
        if (UpdateStateOf(game) != ExportChoice.Update.Suggested || GameUpdating(game.Id)) return null;
        var box = new StackPanel { Spacing = 4, MaxWidth = 720, HorizontalAlignment = HorizontalAlignment.Left };
        foreach (var r in UpdateReasons(game))
            box.Children.Add(new TextBlock { Text = "↻ " + T(UpdateReasonKey(r)!), Foreground = Brush.Parse("#FF9F0A"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
        box.Children.Add(new TextBlock { Text = T("update.hint.tail"), Foreground = Brush.Parse("#A0A0A8"), FontSize = 12, TextWrapping = TextWrapping.Wrap });
        AutomationId(box, "update.hint");
        return box;
    }

    /// <summary>按钮下的建议重新出包（#1961）：原因含 hostAbi、上一次更新回了 repack、或刚找回原件 → 按真实原因的建议句（UpdateRepack.NoteKey）+ 「重新出包」按钮。
    /// 只建议、不自动排（整款重出要几小时）：玩家点了才走 RepackWholeGameAsync。
    /// 那次更新后原因可能已清空，这句照样要在（按钮同时按「有事要做」出主色「更新这款」，见 UpdateStateOf）。样式同 update.hint.tail 的说明小字</summary>
    private Control? UpdateRepackNote(LibraryGame game)
    {
        if (!game.IphoneReady || GameUpdating(game.Id) || !RepackNoteNeeded(game)) return null;
        var line = new TextBlock { Text = T(UpdateRepack.NoteKey(gameRepackWhy.GetValueOrDefault(game.Id), UpdateReasons(game))),
            Foreground = Brush.Parse("#A0A0A8"), FontSize = 12, TextWrapping = TextWrapping.Wrap };
        AutomationId(line, "update.repackNote");
        var box = new StackPanel { Spacing = 4, MaxWidth = 720, HorizontalAlignment = HorizontalAlignment.Left };
        box.Children.Add(line);
        box.Children.Add(InlineButton("update.repackButton", () => _ = RepackWholeGameAsync(game), "update.repackButton"));
        return box;
    }

    /// <summary>按钮下方：上次更新做不齐的黄字（不当失败）、没做成的原因</summary>
    private Control? UpdateOutcomeLines(LibraryGame game)
    {
        if (GameUpdating(game.Id) || !gameUpdated.TryGetValue(game.Id, out var done)) return null;
        var box = new StackPanel { Spacing = 4, MaxWidth = 720, HorizontalAlignment = HorizontalAlignment.Left };
        // 做好了：说清只换了电脑上这份，设备上要换新版走「导出…」（走查：按钮变灰「无需更新」后，玩家以为手机上也更新了）
        if (done.Ok) box.Children.Add(new TextBlock { Text = "✓ " + T("update.done.next"), Foreground = Brush.Parse("#30D158"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
        if (!done.Ok) box.Children.Add(new TextBlock { Text = "✕ " + B(done.Message), Foreground = Brush.Parse("#FF9F0A"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
        // 画了按原因的建议句：带 action 的那条黄字不再重复列（建议句已说清为什么、「重新出包」按钮就在那里）
        var actionLine = RepackNoteNeeded(game) ? gameActionLine.GetValueOrDefault(game.Id) : null;
        foreach (var w in done.Warnings.Where(w => w != actionLine))
            box.Children.Add(new TextBlock { Text = "⚠ " + B(w), Foreground = Brush.Parse("#FFD60A"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
        // #1961：原料和原件都不在 → 黄字下补原件；找回后指去出包页重新出包；选错了写作业层原句
        if (gameRelink.TryGetValue(game.Id, out var relink))
        {
            if (relink is "offer" or "checking")
                box.Children.Add(InlineButton(relink == "checking" ? "update.relink.checking" : "update.relink", () => _ = RelinkSourceAsync(game), "update.relink", relink == "offer"));
            else if (relink == "done")
                box.Children.Add(new TextBlock { Text = "✓ " + T("update.relink.done"), Foreground = Ink, FontSize = 13, TextWrapping = TextWrapping.Wrap });
            else
            {
                box.Children.Add(new TextBlock { Text = "✕ " + B(relink), Foreground = Brush.Parse("#FF9F0A"), FontSize = 13, TextWrapping = TextWrapping.Wrap });
                box.Children.Add(InlineButton("update.relink", () => _ = RelinkSourceAsync(game), "update.relink"));
            }
        }
        AutomationId(box, "update.outcome");
        return box;
    }

    /// <summary>「重新添加原件…」（#1961）：选这款的原件 → import 作业只认这一款（expectGameId）→ 记下新位置（不动已有出包）；
    /// 选错了作业层拒（input_wrong_game）、不记进库。找回后按钮下给建议 +「重新出包」，不自动重出</summary>
    private async Task RelinkSourceAsync(LibraryGame game)
    {
        if (connectedFolder is null || libraryId is null) return;
        var files = await StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions { AllowMultiple = false, Title = T("update.relink.pick") });
        var path = files.Select(f => f.TryGetLocalPath()).FirstOrDefault(p => !string.IsNullOrEmpty(p));
        if (path is null) return;
        gameRelink[game.Id] = "checking"; Render();
        try
        {
            var job = await LibraryJobClient.RunAsync(paths, privateRoot, connectedFolder, libraryId, "import", [path], CancellationToken.None,
                fields: new Dictionary<string, object?> { ["expectGameId"] = game.Id });
            AcceptRelinkReport(game, job.Report);
        }
        catch (Exception error) when (error is LibraryProtocolException or IOException or UnauthorizedAccessException or ArgumentException or
            InvalidOperationException or OperationCanceledException or PlatformNotSupportedException or System.ComponentModel.Win32Exception)
        { gameRelink[game.Id] = error.Message.Length > 0 ? error.Message : error.GetType().Name; }
        Render();
    }

    /// <summary>收下「重新添加原件…」的结局：成功记 done（按钮下给建议 +「重新出包」，不自动排）；没成功写作业层原句</summary>
    private void AcceptRelinkReport(LibraryGame game, LibraryJobResult report)
    {
        gameRelink[game.Id] = report.Succeeded ? "done" : report.Message.Length > 0 ? report.Message : report.State;
        Render();
    }

    // ---- 导出（导出确认页 → 逐台结果）----

    /// <summary>点了「开始」的一单：签名 / 出法 / 勾的设备（按列表顺序；空 = 导出到文件夹）、要不要先做 iPhone 版、每台的结局。
    /// Rows 的键是设备号，导出到文件夹那一行键为 ""；State：waiting（排着 / 在推，在推看 installDevice）/ succeeded / needsPlayer / failed / cancelled …</summary>
    private sealed class ExportRun(string gameId, string sign, string layout, IReadOnlyList<string> devices)
    {
        public string GameId { get; } = gameId;
        public string Sign { get; } = sign;
        public string Layout { get; } = layout;
        public IReadOnlyList<string> Devices { get; } = devices;
        public bool Packing;
        public string PackError = "";
        public readonly Dictionary<string, (string State, string Message, string? Code)> Rows = new(StringComparer.Ordinal);
        public bool Active => Packing || Rows.Values.Any(r => r.State == "waiting");
    }

    private readonly Dictionary<string, ExportRun> exportRuns = new(StringComparer.OrdinalIgnoreCase);
    private bool ExportRunPacking(string gameId) => exportRuns.TryGetValue(gameId, out var run) && run.Packing;

    // 确认页上玩家的选择（null = 跟缺省：签名跟设置、出法跟这款 / 设置）；勾了哪几台；正在现查设备
    private string? exportSignPick, exportLayoutPick;
    private string exportPlatform = PlatformIos;   // 导出确认页最上面选的平台，每次打开回到 iPhone / iPad
    private readonly HashSet<string> exportPicked = new(StringComparer.Ordinal);
    private bool exportProbing;

    private bool CertImported => devCert is { } st && Flag(st, "imported");
    private string ExportSign => exportSignPick is { } pick && (pick != ExportChoice.DevCert || CertImported) ? pick : ExportChoice.DefaultSign(signChoice, CertImported);
    private string ExportLayout(LibraryGame game) => exportLayoutPick ?? layoutGames.GetValueOrDefault(game.Id) ?? layout;

    /// <summary>打开这款的导出确认页。上一单做完了再点 = 新的一单；还在做就回到那一单的逐台结果。
    /// preDevice：总控台独立 App「续签」= 导出到那一台——这是确认页上唯一会预先勾上设备的入口（其余一律默认都不勾，维护者 11-21 定）</summary>
    private void OpenExport(LibraryGame game, string? preDevice = null, string? sign = null)
    {
        libraryFolder = libraryFolderBox.Text ?? libraryFolder;
        selectedGame = game.Id;
        if (exportRuns.TryGetValue(game.Id, out var run) && !run.Active) exportRuns.Remove(game.Id);
        exportSignPick = sign; exportLayoutPick = null; exportPlatform = PlatformIos; exportPicked.Clear();
        if (preDevice is { Length: > 0 }) exportPicked.Add(preDevice);
        EnsureInstallMode();
        if (devCert is null) EnsureDevCert();
        Navigate("exportgame");
        if (!exportRuns.ContainsKey(game.Id)) _ = ProbeExportDevicesAsync();
    }

    /// <summary>设备列表来源 = 总控台同一个作业 phoneOverview（probe：现查连着的设备、各装着谁的 S2Arm）</summary>
    private async Task ProbeExportDevicesAsync()
    {
        exportProbing = true; Render();
        try { await RefreshPhoneOverviewAsync(probe: true); }
        finally { exportProbing = false; Render(); }
    }

    private IReadOnlyList<ExportChoice.DeviceRow> ExportRows(LibraryGame game, string sign, string lay) =>
        (phoneOverview?.Phones ?? []).Select(p => ExportChoice.Row(p, game.Id, sign, lay)).ToList();

    /// <summary>「iPhone · 我的 iPhone」「设备 · 编号末 6 位」：类型照作业回的写，读不到写「设备」</summary>
    private string ExportDeviceLabel(string kind, string name, string device) =>
        (kind.Length > 0 ? kind : T("export.device.kind.unknown")) + " · " + (name.Length > 0 ? name : (device.Length > 6 ? device[^6..] : device).ToUpperInvariant());

    private string ExportDeviceLabel(string device) =>
        phoneOverview?.Phones.FirstOrDefault(p => p.Device == device) is { } p ? ExportDeviceLabel(p.Kind, p.Name, p.Device) : ExportDeviceLabel("", "", device);

    /// <summary>导出到文件夹（控制口 /selfsign、总控台「导出所选 .s2arm」）：自签、不勾设备，直接开始这一单</summary>
    private void ExportSelfSign(LibraryGame game)
    {
        selectedGame = game.Id;
        if (exportRuns.TryGetValue(game.Id, out var run) && run.Active) { Navigate("exportgame"); return; }
        Navigate("exportgame");
        _ = BeginExportRunAsync(game, ExportChoice.SelfSign, ExportLayout(game), []);
    }

    /// <summary>确认页「开始」：只带勾着且此刻能勾的那几台（按列表顺序）</summary>
    private Task StartExportAsync(LibraryGame game)
    {
        var sign = ExportSign; var lay = ExportLayout(game);
        var devices = ExportRows(game, sign, lay).Where(r => r.Checkable && exportPicked.Contains(r.Device)).Select(r => r.Device).ToList();
        return BeginExportRunAsync(game, sign, lay, devices);
    }

    /// <summary>开始一单：layoutSet 记住这款的出法 → 要先做 iPhone 版就先出包（只出 iPhone，进度在出包进度页，出好由出包收尾接着 ContinueExportRun）→ 导出 / 逐台推</summary>
    private async Task BeginExportRunAsync(LibraryGame game, string sign, string lay, IReadOnlyList<string> devices)
    {
        var run = new ExportRun(game.Id, sign, lay, devices);
        foreach (var d in devices.DefaultIfEmpty("")) run.Rows[d] = ("waiting", "", null);
        exportRuns[game.Id] = run;
        Render();
        await SetLayoutAsync(lay, game.Id);   // 作业 layoutSet（开始前调一次）；记不下也照常往下走，install 作业按它记着的出法分流
        if (ExportChoice.NeedsPack(game.IphoneReady, game.IphoneExportable, devices.Count))
        {
            run.Packing = true;
            if (ExportStops(game)) { PackFailedForExport(game.Id, ExportBlocker(game)); return; }
            await StartPackAskedAsync(game);
            return;
        }
        ContinueExportRun(run);
    }

    /// <summary>iPhone 版好了：没勾设备 → 一单 install mode = export；勾了 → 从第一台起逐台排队，每台做完接下一台（ExportChoice.InstallRequests 同一规则）</summary>
    private void ContinueExportRun(ExportRun run)
    {
        run.Packing = false;
        var game = catalog?.Games.FirstOrDefault(g => string.Equals(g.Id, run.GameId, StringComparison.OrdinalIgnoreCase)) ?? (packGame?.Id == run.GameId ? packGame : null);
        if (game is null) { PackFailedForExport(run.GameId, T("export.no_game")); return; }
        RunExportRow(run, game, run.Devices.Count == 0 ? "" : run.Devices[0], chain: run.Devices.Count > 1);
        if (page == "progress" && packGame?.Id == run.GameId) { selectedGame = run.GameId; Navigate("exportgame"); }   // 正看着这款出包：做好了带回逐台结果
        else Render();
    }

    /// <summary>起一台（device = "" 是导出到文件夹）。chain：做完接列表里的下一台；单独「重试」不接</summary>
    private void RunExportRow(ExportRun run, LibraryGame game, string device, bool chain)
    {
        run.Rows[device] = ("waiting", "", null);
        var request = ExportChoice.InstallRequests(run.Sign, device.Length == 0 ? [] : [device])[0];
        _ = InstallAsync(game, export: request.ContainsKey("mode"), device: device.Length == 0 ? null : device, sign: (string?)request["sign"], onDone: (state, message, code) =>
        {
            run.Rows[device] = (state, message, code);
            var next = chain ? run.Devices.ToList().IndexOf(device) + 1 : 0;
            if (chain && next > 0 && next < run.Devices.Count) RunExportRow(run, game, run.Devices[next], chain: true);
            Render();
        });
    }

    /// <summary>导出那一单要先做 iPhone 版、没做成：停在「没做好」写原因（出包页 / 进度页有详情）</summary>
    private void PackFailedForExport(string gameId, string? why = null)
    {
        if (!exportRuns.TryGetValue(gameId, out var run)) return;
        run.Packing = false;
        run.PackError = why is { Length: > 0 } ? why : packSummary.Length > 0 ? packSummary : T("progress.failed");
        foreach (var key in run.Rows.Keys.ToList()) run.Rows[key] = ("notStarted", "", null);
        Render();
    }

    /// <summary>行内「去 S2Arm 卡」：游戏库首位总控台，切到这台（装 / 更新 S2Arm、交签名身份都在那里）</summary>
    private void OpenConsoleFor(string device)
    {
        consoleDevice = device;
        ChangeSelectedGame(ConsoleId, "rowConsole");
        Navigate("library");
        _ = RefreshPhoneOverviewAsync(probe: true);
    }

    private void RenderExportGame(StackPanel body)
    {
        var game = SelectedGame;
        body.Children.Add(Action("export.back", () => Navigate("library")));
        if (game is null || connectedFolder is null || libraryId is null) { body.Children.Add(Label(T("export.no_game"), 18)); return; }
        var head = new StackPanel { Spacing = 4 };
        head.Children.Add(Label(T("export.page.title").Replace("{0}", game.Name), 26));
        head.Children.Add(Muted(game.Version.Length == 0 ? T("export.version_unknown") : T("library.version") + " · " + game.Version, 13));
        body.Children.Add(head);
        if (exportRuns.TryGetValue(game.Id, out var run)) RenderExportRun(body, game, run);
        else RenderExportForm(body, game);
    }

    private Control ExportStep(string titleKey, Control content, string? id = null)
    {
        var box = new StackPanel { Spacing = 10 };
        box.Children.Add(Label(T(titleKey), 16));
        box.Children.Add(content);
        var card = Card(box, 18);
        if (id is not null) AutomationId(card, id);
        return card;
    }

    /// <param name="recommended">作业层按签名推荐的那种出法：后面加「· 推荐」（走查：新手看不懂两种出法该选哪个）</param>
    private RadioButton ExportOption(string group, string textKey, bool on, bool enabled, Action pick, string id, bool recommended = false)
    {
        var radio = new RadioButton { GroupName = group, Content = new TextBlock { Text = T(textKey) + (recommended ? " · " + T("export.layout.recommended") : ""), TextWrapping = TextWrapping.Wrap, FontSize = 14 },
            IsChecked = on, IsEnabled = enabled, Foreground = Ink };
        radio.IsCheckedChanged += (_, _) => { if (radio.IsChecked == true && !on) { pick(); Dispatcher.UIThread.Post(Render); } };
        AutomationId(radio, id);
        return radio;
    }

    private void RenderExportForm(StackPanel body, LibraryGame game)
    {
        // 最上面先选出到哪个平台（12-14）：iPhone / iPad 是签名、出法、装到哪台那一套；安卓只有安卓那一组；Apple TV 没有这一页的选项，去出包页
        body.Children.Add(Label(T("export.platforms"), 16));
        body.Children.Add(PlatformTiles(p => p == exportPlatform, p =>
        {
            if (p == PlatformTv) { exportIos = exportAndroid = false; exportTv = true; OpenBuildPage(showLastResult: false); return; }
            exportPlatform = p; Render();
        }, true, single: true));
        if (exportPlatform == "android" && androidEnabled) { body.Children.Add(ExportStep("exportgame.android.title", AndroidExportForm(game), "exportgame.android")); return; }

        var sign = ExportSign; var lay = ExportLayout(game);

        // ① 怎么签名：我的证书只在导入过证书时可选
        var signs = new StackPanel { Spacing = 6 };
        signs.Children.Add(ExportOption("exportSign", "export.sign.option.appleId", sign == ExportChoice.AppleId, true, () => exportSignPick = ExportChoice.AppleId, "exportgame.sign.appleId"));
        if (sign == ExportChoice.AppleId)
        {   // Apple ID 在随包 Impactor 里登录（密码不经过 S2Arm）：走查里第一次用的人不知道要先登录，装到一半才报「还没登录 Apple ID」
            var hint = new WrapPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(28, -4, 0, 0) };
            hint.Children.Add(new TextBlock { Text = T("export.sign.option.appleId.note"), FontSize = 12, Foreground = Brush.Parse("#A8A6A1"), TextWrapping = TextWrapping.Wrap,
                VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 10, 0) });
            hint.Children.Add(InlineButton(AppleLoginActionKey, () => OpenAppleLoginOrImpactor(), "exportgame.open_impactor", AppleLoginAvailable));
            signs.Children.Add(hint);
        }
        signs.Children.Add(ExportOption("exportSign", "export.sign.option.devCert", sign == ExportChoice.DevCert, CertImported, () => exportSignPick = ExportChoice.DevCert, "exportgame.sign.devCert"));
        if (!CertImported)
        {   // 没导入证书：就地导入（走查：原先只写「去设置里导入」，买了 P12 的人要自己翻设置页）
            var none = new WrapPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(28, -4, 0, 0) };
            none.Children.Add(new TextBlock { Text = T("export.sign.option.devCert.none2"), FontSize = 12, Foreground = Brush.Parse("#8A8A92"), TextWrapping = TextWrapping.Wrap,
                VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 10, 0) });
            none.Children.Add(InlineButton("export.sign.option.devCert.import", () => _ = ImportCertForExportAsync(), "exportgame.import_cert"));
            signs.Children.Add(none);
        }
        signs.Children.Add(ExportOption("exportSign", "export.sign.option.none", sign == ExportChoice.SelfSign, true, () => exportSignPick = ExportChoice.SelfSign, "exportgame.sign.none"));
        body.Children.Add(ExportStep("export.page.sign", signs, "exportgame.sign"));

        // ② 出法：通用 S2Arm 里的一款 / 独立 App；下面一行按签名给的提示（同出法卡片下方那一行，LayoutNote）
        var lays = new StackPanel { Spacing = 6 };
        lays.Children.Add(ExportOption("exportLayout", "export.layout.option.shell", lay == "shell", true, () => exportLayoutPick = "shell", "exportgame.layout.shell", layoutRecommend == "shell"));
        lays.Children.Add(ExportOption("exportLayout", "export.layout.option.standalone", lay == "standalone", true, () => exportLayoutPick = "standalone", "exportgame.layout.standalone", layoutRecommend == "standalone"));
        // 选了独立 App：按 ① 这次选的签名方式给提示（作业 standaloneHints；显式 App ID 的描述文件只允许一个包名，装一款会顶掉前一款）；选通用 S2Arm 不出
        //   通用 S2Arm 只留一种：用分发证书签通用 S2Arm（游戏打不开），照设置页出法卡同一句
        var shellWarn = lay == "shell" && sign == ExportChoice.DevCert && layoutRecommendWhy == "distribution" ? ("layout.card.warn.distShell", "#FF9F0A") : ((string, string)?)null;
        if ((ExportChoice.StandaloneNote(standaloneHints, sign, lay) ?? shellWarn) is { } note)
        {
            var line = new TextBlock { Text = T(note.Key), TextWrapping = TextWrapping.Wrap, FontSize = 12, Foreground = Brush.Parse(note.Color) };
            AutomationId(line, "exportgame.layout.note");
            lays.Children.Add(line);
        }
        body.Children.Add(ExportStep("export.page.layout", lays, "exportgame.layout"));

        // ③ 导到哪：每台一行「类型 · 名字　这款状态」，可勾规则见 ExportChoice.Row；默认都不勾
        var devices = new StackPanel { Spacing = 8 };
        var rows = ExportRows(game, sign, lay);
        if (rows.Count == 0) devices.Children.Add(Muted(T(exportProbing ? "export.page.devices.checking" : "export.page.devices.none"), 13));
        foreach (var r in rows)
        {
            var on = r.Checkable && exportPicked.Contains(r.Device);
            var text = new StackPanel { Spacing = 2, Opacity = r.Checkable ? 1 : 0.6 };   // 勾不了的那台整行淡一号（框本身禁用时已变灰，文字颜色是自设的不会跟着变）
            var line = new WrapPanel { Orientation = Orientation.Horizontal };
            line.Children.Add(new TextBlock { Text = ExportDeviceLabel(r.Kind, r.Name, r.Device), FontSize = 14, Foreground = Ink, Margin = new Thickness(0, 0, 12, 0) });
            line.Children.Add(new TextBlock { Text = T(r.GameKey), FontSize = 13, Foreground = Brush.Parse(r.GameKey == "export.device.game.latest" ? "#30D158" : r.GameKey == "export.device.game.old" ? "#FF9F0A" : "#A0A0A8") });
            text.Children.Add(line);
            var device = r.Device;
            var box = new CheckBox { Content = text, IsChecked = on, IsEnabled = r.Checkable, VerticalAlignment = VerticalAlignment.Top };
            box.IsCheckedChanged += (_, _) => { if (box.IsChecked == true) exportPicked.Add(device); else exportPicked.Remove(device); Dispatcher.UIThread.Post(Render); };
            AutomationId(box, "exportgame.device." + r.Device);
            var row = new StackPanel { Spacing = 2 };
            row.Children.Add(box);
            if (r.NoteKey is { } nk)
            {
                // 行内提示在勾选框下面、缩进对齐设备名；「去 S2Arm 卡」紧跟在这句黄字后面（同一行），一看就是这一台的（原先浮在整块右侧、上下居中，看不出属于哪行）。
                //   按钮不放进勾选框的内容里：点它不会顺手勾上这台
                var noteRow = new WrapPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(32, 0, 0, 0), Opacity = r.Checkable ? 1 : 0.6 };
                var noteText = new TextBlock { Text = T(nk), FontSize = 12, TextWrapping = TextWrapping.Wrap, VerticalAlignment = VerticalAlignment.Center,
                    Foreground = Brush.Parse(r.Checkable ? "#FFD60A" : "#8A8A92"), Margin = new Thickness(0, 0, 10, 0) };
                AutomationId(noteText, "exportgame.note." + r.Device);
                noteRow.Children.Add(noteText);
                if (r.ConsoleLink)
                {
                    var link = new Button { Content = T("export.device.openConsole"), FontSize = 12, Padding = new Thickness(10, 3), CornerRadius = new CornerRadius(6),
                        Background = Brush.Parse("#29292D"), Foreground = Ink, VerticalAlignment = VerticalAlignment.Center };
                    link.Click += (_, _) => OpenConsoleFor(device);
                    AutomationId(link, "exportgame.console." + r.Device);
                    noteRow.Children.Add(link);
                }
                row.Children.Add(noteRow);
            }
            devices.Children.Add(row);
        }
        var foot = new WrapPanel { Orientation = Orientation.Horizontal };
        foot.Children.Add(new TextBlock { Text = (exportProbing && rows.Count > 0 ? "⟳ " + T("export.page.devices.checking") + "　" : "") + T("export.page.devices.note"),
            FontSize = 12.5, Foreground = Brush.Parse("#A8A6A1"), VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 12, 0), TextWrapping = TextWrapping.Wrap });
        var again = Action("export.page.devices.refresh", () => _ = ProbeExportDevicesAsync(), !exportProbing);
        foot.Children.Add(again);
        devices.Children.Add(foot);
        body.Children.Add(ExportStep("export.page.devices", devices, "exportgame.devices"));

        // 没做好 iPhone 版：写明开始后会先在电脑上做好（不擅自开始）
        var picked = rows.Count(r => r.Checkable && exportPicked.Contains(r.Device));
        var bar = new Grid { ColumnDefinitions = new ColumnDefinitions("*,Auto,Auto"), ColumnSpacing = 12 };
        if (ExportChoice.NeedsPack(game.IphoneReady, game.IphoneExportable, picked))
        {
            var prep = new TextBlock { Text = T("export.page.prepare"), FontSize = 13, Foreground = Brush.Parse("#FFD60A"), TextWrapping = TextWrapping.Wrap, VerticalAlignment = VerticalAlignment.Center };
            AutomationId(prep, "exportgame.prepare");
            bar.Children.Add(prep);
        }
        var cancel = Action("action.cancel", () => Navigate("library"));
        cancel.VerticalAlignment = VerticalAlignment.Center;
        AutomationId(cancel, "exportgame.cancel");
        Grid.SetColumn(cancel, 1); bar.Children.Add(cancel);
        // 按钮写这次会做什么：都不勾 =「导出到文件夹」，勾了 =「装到勾选的 N 台」（走查：只写「开始」，没勾设备的人不确定点了会怎样）
        var start = Primary(picked == 0 ? T("export.page.start.folder") : T("export.page.start.devices").Replace("{0}", picked.ToString()), () => _ = StartExportAsync(game),
            !PhoneBlockedFor(game) && game.LocationState is not ("missing" or "offline") && !SGradeUpgrading(game));
        AutomationId(start, "exportgame.start");
        Grid.SetColumn(start, 2); bar.Children.Add(start);
        body.Children.Add(Card(bar, 18));
    }

    /// <summary>导出确认页选了安卓（Beta）时的那一组（签名、出法只管 iPhone，这里不出）：推到哪台安卓手机（可选，不选只出两个文件）+「出安卓包」，
    /// 起一单只出安卓（StartAndroidExport → export inline platforms=['android'] + androidSerial；作业层判两件套没变就只推不重出）</summary>
    private Control AndroidExportForm(LibraryGame game)
    {
        if (!androidProbed) { androidProbed = true; _ = LoadAndroidPhonesAsync(); }
        var box = new StackPanel { Spacing = 10 };
        box.Children.Add(Muted(T("exportgame.android.only_note"), 13));
        box.Children.Add(AndroidPhoneRow(game));
        var go = Primary(T("exportgame.android.start"), () => _ = ExportAndroidAsync(game),   // 同详情区「更新这款」：点下时现读手机列表再定推不推
            !PhoneBlockedFor(game) && game.LocationState is not ("missing" or "offline") && !SGradeUpgrading(game) && !androidUpdating.Contains(game.Id));
        AutomationId(go, "exportgame.android.start");
        box.Children.Add(go);
        return box;
    }

    private void RenderExportRun(StackPanel body, LibraryGame game, ExportRun run)
    {
        var signName = T(run.Sign switch { ExportChoice.DevCert => "export.sign.option.devCert", ExportChoice.SelfSign => "export.sign.option.none", _ => "export.sign.option.appleId" });
        var layName = T(run.Layout == "standalone" ? "export.layout.option.standalone" : "export.layout.option.shell");
        body.Children.Add(Muted(signName + " · " + layName, 13));
        var box = new StackPanel { Spacing = 12 };
        if (run.Packing || run.PackError.Length > 0)
        {
            var line = new TextBlock { Text = run.Packing ? "⟳ " + T("export.run.packing") : T("export.run.packFailed").Replace("{0}", B(run.PackError)),
                FontSize = 14, TextWrapping = TextWrapping.Wrap, Foreground = run.Packing ? Ink : Brush.Parse("#FF9F0A") };
            AutomationId(line, "exportgame.packing");
            box.Children.Add(line);
            if (packGame?.Id == game.Id) box.Children.Add(Action("export.run.viewPack", () => Navigate("progress")));
        }
        else if (run.Devices.Count == 0)
        {
            // 导出到文件夹：同原「导出自签包」的结局卡（导出文件夹可点、怎么自签安装；成功时已自动打开文件夹）
            if (installExport && installGameId == game.Id && installState != "") { if (!installBusy) installSeen = true; box.Children.Add(LiveSlot(() => InstallStateCard(game, showsOperation: false))); }
            else box.Children.Add(Muted(T("export.row.waiting"), 14));
        }
        else box.Children.Add(LiveSlot(() => ExportRunRows(game, run)));   // 推的进度事件只刷新这一格
        body.Children.Add(Card(box));
        // 独立 App 成功了：说清之前独立 App 里的存档怎么搬（普通说明文字，签名方式不论）
        if (ExportChoice.ShowsStandaloneSaveCarry(run.Layout, run.Rows.Values.Select(r => r.State)))
        {
            var carry = Muted(T("export.done.standaloneSaveCarry"), 13);
            AutomationId(carry, "exportgame.saveCarry");
            body.Children.Add(carry);
        }
        var buttons = new WrapPanel { Orientation = Orientation.Horizontal };
        var done = Action(run.Active ? "export.running.back" : "export.run.done", () => Navigate("library"));   // 还在做时写「回到游戏库，后台继续」，不写「完成」
        done.Margin = new Thickness(0, 0, 12, 0); buttons.Children.Add(done);
        var again = Action("export.run.again", () => OpenExport(game), !run.Active);
        AutomationId(again, "exportgame.again");
        buttons.Children.Add(again);
        body.Children.Add(buttons);
    }

    /// <summary>逐台结果：每台一行（名字 | 状态 | 重试 / 去 S2Arm 卡）；在推的那台写作业当前步骤与计数</summary>
    private Control ExportRunRows(LibraryGame game, ExportRun run)
    {
        var list = new StackPanel { Spacing = 10 };
        foreach (var device in run.Devices)
        {
            var (state, message, code) = run.Rows.GetValueOrDefault(device, ("waiting", "", null));
            var pushing = state == "waiting" && PhonePushing(game.Id) && installDevice == device;
            var (text, color) = state switch
            {
                "waiting" when pushing => ("⟳ " + (installMessage.Length > 0 ? B(installMessage) : T("export.row.running")) + (PhoneProgressText() is { Length: > 0 } pct ? " · " + pct : ""), "#F2F0EB"),
                "waiting" => (T("export.row.waiting"), "#A0A0A8"),
                "succeeded" => ("✓ " + T("export.row.done") + (run.Layout == "standalone" ? " · " + T("app.done.open").Replace("{0}", game.Name) : ""), "#30D158"),   // 独立 App：说清去主屏幕点哪个图标
                "needsPlayer" => (B(message), "#FFD60A"),
                "cancelled" => (T("phone.cancelled"), "#A0A0A8"),
                _ => ("✕ " + (message.Length > 0 ? B(message) : T("export.row.failed")), "#FF9F0A"),
            };
            var row = new Grid { ColumnDefinitions = new ColumnDefinitions("Auto,*,Auto"), ColumnSpacing = 14 };
            row.Children.Add(new TextBlock { Text = ExportDeviceLabel(device), FontSize = 14, Foreground = Ink, MinWidth = 180, VerticalAlignment = VerticalAlignment.Center });
            var status = new TextBlock { Text = text, FontSize = 13, Foreground = Brush.Parse(color), TextWrapping = TextWrapping.Wrap, VerticalAlignment = VerticalAlignment.Center };
            AutomationId(status, "exportgame.row." + device);
            Grid.SetColumn(status, 1); row.Children.Add(status);
            if (state is not ("waiting" or "succeeded" or "needsPlayer"))
            {
                var acts = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, VerticalAlignment = VerticalAlignment.Center };
                if (code is "shell_install_required" or "shell_update_required") acts.Children.Add(Action("export.device.openConsole", () => OpenConsoleFor(device)));
                if (code is "apple_not_signed_in" or "apple_session_expired" or "apple_team_not_chosen") acts.Children.Add(Action(AppleLoginActionKey, () => OpenAppleLoginOrImpactor(expired: true), AppleLoginAvailable));   // 登录好点「重试」
                var retry = Action("phone.retry", () => { RunExportRow(run, game, device, chain: false); Render(); }, !PhonePushing(game.Id) || installDevice != device);
                AutomationId(retry, "exportgame.retry." + device);
                acts.Children.Add(retry);
                Grid.SetColumn(acts, 2); row.Children.Add(acts);
            }
            list.Children.Add(row);
        }
        return list;
    }

    /// <summary>行内小按钮（跟在一句说明后面）</summary>
    private Button InlineButton(string key, Action click, string id, bool enabled = true)
    {
        var b = new Button { Content = T(key), FontSize = 12, Padding = new Thickness(10, 3), CornerRadius = new CornerRadius(6), IsEnabled = enabled,
            Background = Brush.Parse("#29292D"), Foreground = Ink, VerticalAlignment = VerticalAlignment.Center };
        b.Click += (_, _) => click();
        AutomationId(b, id);
        return b;
    }

    /// <summary>导出确认页「导入证书…」：同设置里的导入弹窗；导好了这次就选「我的证书」</summary>
    private async Task ImportCertForExportAsync()
    {
        await ImportDevCertAsync();
        if (CertImported) exportSignPick = ExportChoice.DevCert;
        Render();
    }

    /// <summary>列表卡片 / 「建议更新」角标点了：选中这款，滚回顶部看大卡（更新按钮在那里）</summary>
    private void SelectGame(LibraryGame game)
    {
        libraryFolder = libraryFolderBox.Text ?? libraryFolder;
        selectedGame = game.Id;
        pageScroll.Offset = default;
        if (page != "library") Navigate("library"); else Render();
    }

    /// <summary>角标点击：按下就处理并吃掉事件（不冒泡到外面的封面按钮、卡片）</summary>
    private void ClickToSelect(Control control, LibraryGame game)
    {
        control.Cursor = new Cursor(StandardCursorType.Hand);
        control.PointerPressed += (_, e) => { e.Handled = true; SelectGame(game); };
    }
}
