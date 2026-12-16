// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System.Diagnostics;
using System.Text;
using System.Text.Json;

namespace S2Arm.Launcher.Protocol;

/// <summary>
/// Incremental check of one jobs NDJSON stream (same rules as <see cref="LibraryJobResult.Parse"/>): schema 1, the request's
/// jobId / operation, strictly increasing seq, non-result events still running, exactly one terminal result and nothing after it,
/// and the process exit agreeing with that result. Long jobs (ipa / install) need each event as it arrives, not after exit.
/// </summary>
public sealed class JobEventReader(string jobId, string operation)
{
    private long previous;
    public LibraryJobResult? Result { get; private set; }
    /// <summary>收到过至少一条作业事件（#3081：一条都没有、stderr 也空 = 启动后被外部结束，JobSilentExit）</summary>
    public bool AnyEvent => previous > 0;

    /// <summary>Validates one stdout line; returns the event (detached from the parser) or null for a blank line.</summary>
    public JsonElement? Accept(string line)
    {
        if (string.IsNullOrWhiteSpace(line)) return null;
        try
        {
            if (Result is not null) throw new LibraryProtocolException("Event follows the terminal result.");
            using var document = JsonDocument.Parse(line);
            var e = document.RootElement;
            LibraryJobResult.UniqueFields(e);
            if (e.GetProperty("schema").GetInt32() != 1 || LibraryJobResult.Text(e, "jobId") != jobId ||
                LibraryJobResult.Text(e, "operation") != operation ||
                (e.TryGetProperty("taskId", out var task) && task.GetString() != jobId))
                throw new LibraryProtocolException("Event schema, task or operation does not match the request.");
            var seq = e.GetProperty("seq").GetInt64();
            if (seq <= previous) throw new LibraryProtocolException("Event sequence is not increasing.");
            previous = seq;
            var type = LibraryJobResult.Text(e, "type");
            var state = LibraryJobResult.Text(e, "state");
            if (type != "result")
            {
                if (state != "running") throw new LibraryProtocolException("Terminal state lacks a result event.");
                return e.Clone();
            }
            // paused：出包编排停在要玩家处理的点上（磁盘满 / 启动器退出，剃刀 H13 pack/jobs/export_plan.py），不算完成也不算失败
            if (state is not ("succeeded" or "failed" or "cancelled" or "paused"))
                throw new LibraryProtocolException("Unknown terminal result state.");
            var payload = e.GetProperty("result");
            if (payload.ValueKind != JsonValueKind.Object) throw new LibraryProtocolException("Result must be an object.");
            Result = new(state, LibraryJobResult.Text(e, "message", allowEmpty: true), payload.Clone(),
                e.TryGetProperty("diagnostics", out var diagnostics) ? diagnostics.Clone() : default);
            return e.Clone();
        }
        catch (Exception error) when (error is JsonException or InvalidOperationException or KeyNotFoundException or FormatException or OverflowException)
        {
            throw new LibraryProtocolException("Invalid jobs event stream.", error);
        }
    }

    /// <summary>End of stream: a terminal result must exist and agree with the process exit code.</summary>
    public LibraryJobResult Finish(int exitCode)
    {
        if (Result is null) throw new LibraryProtocolException("EOF without a terminal result.");
        if (exitCode != (Result.State is "succeeded" or "paused" ? 0 : Result.State == "cancelled" ? 130 : 1))
            throw new LibraryProtocolException("Terminal result disagrees with process exit.");
        return Result;
    }
}

/// <summary>
/// Export / install operations of <c>pack/jobs/main.py run --request</c>:
/// the iPhone package (ipa), the pre-install checklist (installCheck) and install, plus the per-game library operations of
/// library layout v3 (moveGame / relinkGame / forgetGame, clean = clear cache). Same private request, same fixed
/// command line and same cancel path as the library operations; events stream to the caller as they arrive.
/// </summary>
public static class PackJobClient
{
    // 操作名不在前端设白名单（11-15：前端清单是自己给自己加的卡点——0.4.0 漏登记两页，请求进引擎前就被拒，#1149 卡死）：
    //   请求原样交给引擎，引擎不认识的操作自己回失败结果（pack/jobs/main.py「不支持的任务类型。」），界面把它当普通失败显示成文字

    /// <param name="Secrets">Environment variables for this one job process only (the developer certificate password,
    /// pack/jobs/devcert.py); never written into the request file, and main.run_request drops them from its environment first.</param>
    public sealed record Request(LauncherPaths Paths, string PrivateRoot, string Library, string LibraryId, string Operation,
        string GameId, IReadOnlyDictionary<string, object?>? Extra = null, IReadOnlyDictionary<string, string>? Secrets = null);

    /// <summary>The request body the backend reads (pure; unit-tested).</summary>
    public static Dictionary<string, object?> Payload(Request request, string jobId)
    {
        // The developer certificate and the install mode belong to this computer, installUpdate to the phone (install.update_phone): no game.
        // export 的游戏在计划里（plan.items，ExportStream），信封上不带
        // 要不要游戏号由作业层自己判（自己人之间不设允许清单，#1149）：有就带，没有就不带；要游戏的作业缺了由作业层报「请求里没有游戏号」。
        //   原先这里按名单要求带游戏号，名单漏登的 phoneKeptPull / installUpdatePrepare 在这一步抛异常、被循环吞掉，Windows 上自动更新一次都没发出去（0.5.0 候选验收）
        var payload = new Dictionary<string, object?>
        {
            ["schema"] = 1, ["jobId"] = jobId, ["operation"] = request.Operation,
            ["privateRoot"] = Path.GetFullPath(request.PrivateRoot), ["library"] = Path.GetFullPath(request.Library),
            ["engineDir"] = Path.GetFullPath(request.Paths.Engine), ["libraryId"] = request.LibraryId,
            // The job stops itself when this launcher process is gone (main.py supervise).
            ["parentPid"] = Environment.ProcessId
        };
        if (!string.IsNullOrWhiteSpace(request.GameId)) payload["gameId"] = request.GameId;
        // 随包壳目录、Apple TV 壳、随包资源：所有作业一律带（同 Mac JobClient 每个请求都带 resources）。
        //   原先按作业名点名带，新加的 pushSelected（「更新这 N 款 / 更新所选」）漏了：ipa.bundled_shell 回落到私有目录下不存在的 Shell，
        //   0.5 升上来的 Windows 玩家每款约 1.5 秒报 tool_missing「应用自带的预编壳缺失」（#1756，v0.6.1 热修）。作业要不要用由作业层自己判
        // The bundled iPhone shell is a launcher path setting (Settings → Shell); ipa.bundled_shell reads shellDir.
        payload["shellDir"] = Path.GetFullPath(request.Paths.Shell);
        // Apple TV 预编壳（启动器目录 Shell-tvOS，安装包带了才有）：tvos.tv_shell / derive 读 tvShellDir，Windows 不能现出壳
        var tvShell = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(request.Paths.Shell)) ?? "", "Shell-tvOS");
        if (Directory.Exists(tvShell)) payload["tvShellDir"] = tvShell;
        // Bundled resources next to S2Arm.exe (bundle_win.py layout): sgradeScan reads CommunityPatches/patches-v3.tar (v2 on older installs);
        // ipa reads the shared fonts from resources/Fonts (core.fonts_dir; without it
        // "shared fonts missing", Windows build machine 11-07); installCheck / install use the Impactor + plumesign shipped in resources/ThirdParty/Impactor
        // (pack/jobs/impactor.py bundled, 11-07 维护者: no download detour for players).
        payload["resources"] = Path.GetFullPath(AppContext.BaseDirectory);
        foreach (var (key, value) in request.Extra ?? new Dictionary<string, object?>())
        {
            if (payload.ContainsKey(key)) throw new ArgumentException("Extra field overrides the request envelope: " + key);
            payload[key] = value;
        }
        // Library layout v3 (pack/jobs/library.py): a storage location / game folder is an absolute path chosen by the player;
        // moveGame / relinkGame need theirs, ipa may carry one (export page), clean is offered only as "clear cache".
        foreach (var (operation, key, required) in new[] { ("ipa", "location", false), ("moveGame", "location", true), ("relinkGame", "folder", true) })
            if (request.Operation == operation && (payload.TryGetValue(key, out var value) ? value is not string path || !Path.IsPathFullyQualified(path) : required))
                throw new ArgumentException("An absolute folder is required: " + key, nameof(request));
        if (request.Operation == "clean" && (payload.TryGetValue("kind", out var kind) ? kind as string : null) != "cache")
            throw new ArgumentException("Only the cache can be cleared here.", nameof(request));
        JobLanguage.Stamp(payload);   // 界面语言（自签导出的文件夹名 / 说明按它出）
        return payload;
    }

    public static async Task<LibraryJobOutput> RunAsync(Request request, Action<JsonElement>? onEvent, CancellationToken cancellationToken, string? jobId = null)
    {
        jobId ??= "win-" + Guid.NewGuid().ToString("N");
        try { return await RunOnceAsync(request, onEvent, cancellationToken, jobId); }
        catch (JobSilentExit.Exception silent) { throw new LibraryProtocolException(silent.Message, silent); }
    }

    private static async Task<LibraryJobOutput> RunOnceAsync(Request request, Action<JsonElement>? onEvent, CancellationToken cancellationToken, string jobId)
    {
        cancellationToken.ThrowIfCancellationRequested();
        // jobId：前端作业登记先取好的任务号（控制口 /cancel 按它核对）；不给就在 RunAsync 现取
        var privateRoot = Path.GetFullPath(request.PrivateRoot);
        using var file = PrivateJobRequest.Create(privateRoot, JsonOut.Serialize(Payload(request, jobId)));
        var info = EnvironmentProbe.StartInfo(request.Paths, file.FilePath);
        info.Arguments = EnvironmentProbe.Arguments("python -X utf8 pack/jobs/main.py run --request \"%S2A_UI_REQUEST%\"",
            "python3 -X utf8 pack/jobs/main.py run --request \"$S2A_UI_REQUEST\"");
        foreach (var (key, value) in request.Secrets ?? new Dictionary<string, string>()) info.Environment[key] = value;
        var reader = new JobEventReader(jobId, request.Operation);
        using var process = EnvironmentProbe.StartProcess(info);
        var stderr = new StringBuilder();
        var errors = Task.Run(async () =>
        {
            var buffer = new char[4096];
            int count;
            while ((count = await process.StandardError.ReadAsync(buffer.AsMemory())) != 0)
                lock (stderr)
                {
                    stderr.Append(buffer, 0, count);
                    if (stderr.Length > 128 * 1024) stderr.Remove(0, stderr.Length - 128 * 1024);   // keep the tail only
                }
        });
        var events = Task.Run(async () =>
        {
            // One event per line; a single line over 4 Mi characters is not a jobs event.
            try
            {
                while (await process.StandardOutput.ReadLineAsync() is { } line)
                {
                    if (line.Length > 4 * 1024 * 1024) throw new LibraryProtocolException("Event line exceeded the limit.");
                    if (reader.Accept(line) is { } e) onEvent?.Invoke(e);
                }
            }
            catch { KillOwned(process); throw; }   // an invalid stream ends this invocation and its own process tree
        });
        var interrupted = Task.Delay(Timeout.Infinite, cancellationToken);
        var finished = Task.WhenAll(events, errors, process.WaitForExitAsync());
        try
        {
            if (await Task.WhenAny(finished, interrupted) != finished)
            {
                await CancelAsync(request.Paths, file.FilePath, privateRoot, jobId);
                // 点取消时作业恰好已经跑完：照它的真实结局走（产物已生成就是已出好），不一律报已取消（社区贡献者补丁 #7）
                if (await Task.WhenAny(finished, Task.Delay(TimeSpan.FromSeconds(3))) != finished)
                    throw new OperationCanceledException(cancellationToken);
            }
            await finished;
        }
        catch (LibraryProtocolException error)
        {
            throw new LibraryProtocolException(request.Operation + "：" + error.Message + "\n" + Tail(stderr), error);
        }
        finally { KillOwned(process); }
        var output = new ProbeOutput(process.ExitCode, "", Tail(stderr));
        try { return new(reader.Finish(process.ExitCode), output); }
        catch (LibraryProtocolException error)
        {
            JobSilentExit.LogStderr(request.PrivateRoot, request.Operation, jobId, process.ExitCode, output.StandardError);   // 子进程 stderr 一律落盘
            if (!reader.AnyEvent && process.ExitCode != 0 && output.StandardError.Trim().Length == 0) throw new JobSilentExit.Exception(request.Operation, process.ExitCode, error);
            throw new LibraryProtocolException(request.Operation + "：" + error.Message + "\nExit: " + process.ExitCode + "\n" + output.StandardError, error);
        }
    }

    // Ask the job control plane first (it verifies the journal's pid / start time), then stop only our own process tree.
    //   唯一一份取消（剃刀 W17：LibraryJobClient 原先另抄一份，#7「3 秒内跑完照真实结局」只改到这边）
    internal static async Task CancelAsync(LauncherPaths paths, string requestFile, string privateRoot, string jobId)
    {
        using var limit = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        try
        {
            var control = EnvironmentProbe.StartInfo(paths, requestFile);
            control.Environment["S2A_UI_PRIVATE"] = privateRoot;
            control.Environment["S2A_UI_JOB"] = jobId;
            control.Arguments = EnvironmentProbe.Arguments("python -X utf8 pack/jobs/main.py cancel --private-root \"%S2A_UI_PRIVATE%\" --task \"%S2A_UI_JOB%\"",
                "python3 -X utf8 pack/jobs/main.py cancel --private-root \"$S2A_UI_PRIVATE\" --task \"$S2A_UI_JOB\"");
            await EnvironmentProbe.RunProcessAsync(control, limit.Token);
        }
        catch (Exception error) when (error is IOException or OperationCanceledException or
            System.ComponentModel.Win32Exception or InvalidOperationException) { }
    }

    private static void KillOwned(Process process)
    {
        try { if (!process.HasExited) process.Kill(entireProcessTree: true); }
        catch (InvalidOperationException) { }
    }

    private static string Tail(StringBuilder stderr)
    {
        lock (stderr) return stderr.ToString();
    }
}
