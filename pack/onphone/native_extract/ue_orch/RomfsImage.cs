// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// RomFS 按路径读的 ue_orch 侧形状（graphics/nvn/tools/romfs_list.py 的 image_of / walk / listdir / open_file / read_file / file_size / is_file / has-ext）。
// 实现在 native_extract/common/S2A.NxCommon.csproj（RomfsImage / RomFile / RomfsList，三份旧实现合成一份），这里只剩 ue 抽取要用的封装与 Python 字符串口径。
using System;
using System.Collections.Generic;
using System.IO;
using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

/// <summary>Python str 的比较 / 截断口径（按 Unicode 码点，不按 UTF-16 码元）</summary>
public static class Str
{
    public static int CodePointCompare(string? a, string? b)
    {
        if (ReferenceEquals(a, b)) return 0;
        if (a is null) return -1;
        if (b is null) return 1;
        int i = 0, j = 0;
        while (i < a.Length && j < b.Length)
        {
            int ca = NextCp(a, ref i), cb = NextCp(b, ref j);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return (i < a.Length ? 1 : 0) - (j < b.Length ? 1 : 0);
    }

    static int NextCp(string s, ref int i)
    {
        char c = s[i++];
        if (char.IsHighSurrogate(c) && i < s.Length && char.IsLowSurrogate(s[i])) return char.ConvertToUtf32(c, s[i++]);
        return c;
    }

    public static readonly IComparer<string> CodePoint = Comparer<string>.Create(CodePointCompare);

    /// <summary>s[:n]（按码点数，同 Python 切片）</summary>
    public static string Head(string s, int n)
    {
        int i = 0, k = 0;
        while (i < s.Length && k < n) { i += char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1]) ? 2 : 1; k++; }
        return s[..i];
    }
}

/// <summary>RomFS 按路径读（romfs_list 的 image_of / walk / listdir / open_file / read_file / file_size / is_file / has-ext）</summary>
public static class RomfsFs
{
    /// <summary>&lt;top&gt; 目录不在、&lt;top&gt;.std 是文件 → 镜像路径；否则 null</summary>
    public static string? ImageOf(string top) => RomfsList.ImageOf(top);

    /// <summary>open(p, "rb") 的替身（随机读句柄）：盘上有就读盘，不在就从所在镜像读</summary>
    public static RomFile OpenFile(string p) => RomfsList.OpenFile(p);
    public static byte[] ReadFile(string p) => RomfsList.ReadFile(p);
    public static long FileSize(string p) => RomfsList.FileSize(p);
    public static bool IsFile(string p) => RomfsList.IsFile(p);

    /// <summary>os.walk(top)（topdown、不跟随软链目录）的替身：每层 (目录路径, 子目录名, 其余名)</summary>
    public static IEnumerable<(string Dir, List<string> Dirs, List<string> Files)> Walk(string top) => RomfsList.Walk(top);

    /// <summary>os.listdir(top) 的替身（镜像里的子目录也认）</summary>
    public static List<string> ListDir(string top) => RomfsList.ListDir(top);

    /// <summary>romfs_list.py has-ext：任一条目名（目录也算，不分大小写）以其中一个后缀结尾</summary>
    public static bool HasExt(string top, params string[] exts)
    {
        var low = new string[exts.Length];
        for (int i = 0; i < exts.Length; i++) low[i] = exts[i].ToLowerInvariant();
        foreach (var (_, ds, fs) in RomfsList.Walk(top))
            foreach (var n in ds)
            {
                string l = n.ToLowerInvariant();
                foreach (var e in low) if (l.EndsWith(e, StringComparison.Ordinal)) return true;
            }
        foreach (var (_, _, fs) in RomfsList.Walk(top))
            foreach (var n in fs)
            {
                string l = n.ToLowerInvariant();
                foreach (var e in low) if (l.EndsWith(e, StringComparison.Ordinal)) return true;
            }
        return false;
    }
}
