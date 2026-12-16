// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System;
using System.IO;
using Microsoft.Win32.SafeHandles;

// 写不下：这一步要 Need 字节，当时那块盘只剩 Free 字节
sealed class DiskFullError : IOException {
    public readonly long Need, Free; public readonly string Dir;
    public DiskFullError(string dir, long need, long free, Exception inner) : base("disk full", inner) { Dir = dir; Need = need; Free = free; }
    static string Gb(long n) => (n / (double)(1L << 30)).ToString("F1", System.Globalization.CultureInfo.InvariantCulture);
    string Volume() {
        string full = Path.GetFullPath(Dir);
        if (OperatingSystem.IsWindows()) return (Path.GetPathRoot(full) ?? full).TrimEnd('\\');
        string[] parts = full.Split('/'); return parts.Length > 2 && parts[1] == "Volumes" ? parts[2] : "本机";
    }
    public string Player => $"空间不够：解出这款的资源要 {Gb(Need)} GB，现在只剩 {Gb(Free)} GB，还差 {Gb(Need - Free + (1L << 30) / 20)} GB。腾出空间后再试；游戏文件没有坏，不用换";
    // 与 tools/fullnote.py 同一种行：pack/jobs/errors.py 认它，给玩家带数字的句子
    public string Note => $"【写满】{Dir}（盘「{Volume()}」）所在盘剩 {Gb(Free)} GB，解出的游戏资源 要 {Gb(Need)} GB";
}
static class OutputSpace {
    // 新建一个定长输出文件、先占好空间。.NET 预占失败抛的 IOException 不带系统错误码（只有一句 "because the disk was full"），
    //   按错误码分类认不出，原先落进「文件被截断、换一份完整的」（D-WN5M：手机上差几 GB，玩家去重下游戏）。当场量一次剩余，装不下就抛带数字的
    internal static SafeFileHandle Create(string path, long total) {
        try { return File.OpenHandle(path, FileMode.CreateNew, FileAccess.Write, FileShare.None, FileOptions.None, total); }
        catch (IOException e) {
            string dir = Path.GetDirectoryName(Path.GetFullPath(path)); long free;
            try { free = new DriveInfo(dir).AvailableFreeSpace; } catch (Exception x) when (x is IOException or UnauthorizedAccessException or ArgumentException) { throw e; }
            if (free < total) throw new DiskFullError(dir, total, free, e);
            throw;
        }
    }
}
