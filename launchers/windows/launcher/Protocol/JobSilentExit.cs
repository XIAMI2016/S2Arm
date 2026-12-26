// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
namespace S2Arm.Launcher.Protocol;

/// <summary>
/// 作业子进程「没有任何输出就非 0 退出」（#3081：玩家 Windows 上 phoneKeptPull 243 次「EOF without a terminal result / Exit: 5」、stderr 全空；
/// 同一台机器上安卓出包作业的 nx_unpack 也两次退 5、零输出，再跑就好）。我们的作业层 / 工具都不会这样退（main.py 只回 0/1/2/130，出错必写 stderr），
/// 报错时按事实单独说清（不再报成「EOF without a terminal result」），stderr 与退出码每次记进 &lt;私有目录&gt;/logs/job-stderr.log。
/// 不自动重试（维护者 12-12：退避兜底不算根修，等定因后按根因修）。
/// 12-25 #3081 snow4789 实测：腾讯电脑管家把 pythonw / 目录加进「文件信任」无效，关「主动防御」后全部恢复——提示补上这一步。
/// </summary>
public static class JobSilentExit
{
    public sealed class Exception(string operation, int exitCode, System.Exception? inner = null)
        : System.Exception(Message(operation, exitCode), inner)
    {
        public int ExitCode { get; } = exitCode;
    }

    /// <summary>非 0 退出、标准输出与标准错误都是空白（没发出一条作业事件、也没报错）</summary>
    public static bool Is(int exitCode, string standardOutput, string standardError) =>
        exitCode != 0 && string.IsNullOrWhiteSpace(standardOutput) && string.IsNullOrWhiteSpace(standardError);

    // 口径与安卓出包作业一致（12-12）：前半句是事实，后半句是给玩家的操作，不下因果结论
    public static string Message(string operation, int exitCode) =>
        $"{operation}：作业进程刚启动就被结束（退出码 {exitCode}、没有任何输出），不是 S2Arm 自己退出的；" +
        "如果装了安全软件，把 S2Arm 安装目录和游戏库目录加进信任后重试；加了信任还是这样，暂时关掉它的主动防御（行为防护）再试。";

    public static void LogStderr(string privateRoot, string operation, string jobId, int exitCode, string standardError) =>
        Append(privateRoot, $"{operation}（{jobId}）退出码 {exitCode}，标准错误 {standardError.Length} 字：{Environment.NewLine}{standardError}");

    private static void Append(string privateRoot, string line)
    {
        try
        {
            var dir = Path.Combine(Path.GetFullPath(privateRoot), "logs"); Directory.CreateDirectory(dir);
            File.AppendAllText(Path.Combine(dir, "job-stderr.log"), $"{DateTimeOffset.Now:yyyy-MM-dd HH:mm:ss zzz} {line}{Environment.NewLine}");
        }
        catch (System.Exception e) when (e is IOException or UnauthorizedAccessException or ArgumentException) { }
    }
}
