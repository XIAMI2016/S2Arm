// 着色器包与 shader_map.tsv 的读法：整份出库（Build.cs）与出包 Vulkan 库工具（graphics/tools/direct/vklib/VkLib.cs 经 <Compile Include> 编进去）共用这一份，
//   两边永远读同一种格式（#783、#1419 直连缺陷线审 2：原先 VkLib 里是 Build.Records / Translate / LoadTables 取法的一份副本）。
// 着色器包 <阶段>*.bin：一串以 "BTCDBTCD" 起头的记录；记录 +0x28 = 控制段字节数、+0x2c = 代码字节数，代码从 +0x38 起、控制段紧随其后。
// shader_map.tsv：包文件名 \t 记录序号 \t … \t 键 \t …；≥ 5 列且包文件以 .bin 结尾的行才是一条记录。
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

static class PkgRead
{
    static readonly byte[] Sep = Encoding.ASCII.GetBytes("BTCDBTCD");

    /// <summary>一个包的记录索引：只记每条记录的起止位置，记录按序号现读（不把整包读进内存）。
    ///   原先整份读进来再切：手机档 GC 上限下大作的 ps 包近 500 MB 一份数组就占满大对象堆，键摘要多路并行同时载几个包即内存不足（12-09 沙盒档段 7）</summary>
    internal sealed class Pack
    {
        readonly string path; readonly long[] at;   // at[i] = 第 i 条记录起点；末一项 = 文件长度
        internal Pack(string path, long[] at) { this.path = path; this.at = at; }
        internal static readonly Pack Empty = new(null, new long[] { 0 });
        internal int Count => at.Length - 1;
        internal long Len(int i) => (uint)i < (uint)Count ? at[i + 1] - at[i] : 0;   // 第 i 条记录的字节数（不读内容；翻译准入按它估内存，Build.Translate）
        internal byte[] this[int i]
        {
            get
            {
                if ((uint)i >= (uint)Count) throw new ArgumentOutOfRangeException(nameof(i));
                var b = new byte[checked((int)(at[i + 1] - at[i]))];
                using var h = File.OpenHandle(path);
                for (int got = 0; got < b.Length;)
                {
                    int n = RandomAccess.Read(h, b.AsSpan(got), at[i] + got);
                    if (n <= 0) throw new IOException($"{path}：记录 {i} 读到 {got}/{b.Length} 字节就到文件尾（包在出库期间被改了？）");
                    got += n;
                }
                return b;
            }
        }
    }

    /// <summary>包文件切成记录：每个分隔符起头一条，到下一个分隔符（从上一个的下一字节接着找：重叠的分隔符也切开）或文件尾为止；第一个分隔符之前的字节不要。
    ///   按块扫，块间留分隔符长 − 1 字节的尾巴，跨块的分隔符也找得到</summary>
    internal static Pack Open(string path, int block = 1 << 20)
    {
        var at = new List<long>(); long len;
        using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1, FileOptions.SequentialScan))
        {
            len = fs.Length; var buf = new byte[block + Sep.Length - 1]; int keep = 0; long base0 = 0;   // base0 = buf[0] 在文件里的位置
            while (true)
            {
                int n = fs.Read(buf, keep, buf.Length - keep), total = keep + n;
                var span = buf.AsSpan(0, total);
                for (int s = 0, q; (q = span[s..].IndexOf(Sep)) >= 0; s = q + 1) { q += s; at.Add(base0 + q); }
                if (n == 0) break;
                keep = Math.Min(total, Sep.Length - 1);   // 找到过的分隔符都起于 total − 8 之前，留下的尾巴里不会重复找到
                Buffer.BlockCopy(buf, total - keep, buf, 0, keep); base0 += total - keep;
            }
        }
        at.Add(len); return new Pack(path, at.ToArray());
    }

    /// <summary>记录头里写的长度装得下：至少 0x38 字节，代码 + 控制段不越过记录末尾（不满足时 Split 会越界抛异常）</summary>
    internal static bool Fits(byte[] rec) => rec.Length >= 0x38 && 0x38L + BitConverter.ToUInt32(rec, 0x2c) + BitConverter.ToUInt32(rec, 0x28) <= rec.Length;

    /// <summary>记录里的代码与控制段（不核长度，调用方先 Fits）</summary>
    internal static (byte[] Code, byte[] Ctl) Split(byte[] rec)
    {
        uint nctl = BitConverter.ToUInt32(rec, 0x28), ncode = BitConverter.ToUInt32(rec, 0x2c);
        return (rec[0x38..(0x38 + (int)ncode)], rec[(0x38 + (int)ncode)..(0x38 + (int)(ncode + nctl))]);
    }

    /// <summary>按行带换行符原样（同 Python open(..., 'rb') 逐行）</summary>
    internal static IEnumerable<byte[]> ReadRawLines(string path)
    {
        var d = File.ReadAllBytes(path); int s = 0;
        for (int i = 0; i < d.Length; i++) if (d[i] == (byte)'\n') { yield return d[s..(i + 1)]; s = i + 1; }
        if (s < d.Length) yield return d[s..];
    }

    /// <summary>shader_map.tsv 逐行：原样字节与按 \t 切开的列</summary>
    internal static IEnumerable<(byte[] Raw, string[] C)> MapLines(string path)
    {
        foreach (var raw in ReadRawLines(path)) yield return (raw, Encoding.UTF8.GetString(raw).TrimEnd('\n').Split('\t'));
    }

    /// <summary>这一行是不是着色器包里的一条记录（键 c[3]、包文件 c[0]、序号 c[1]）</summary>
    internal static bool IsRecord(string[] c) => c.Length > 4 && c[0].EndsWith(".bin", StringComparison.Ordinal);
}
