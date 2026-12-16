// nxsh 着色器包同键多份的取舍：不论到达顺序、任务何时轮到写盘队首，p0.pk 恒定且同键留 (控制段, 机器码) 字节序最小的那份。
//   每轮换一个随机种子：各任务内同键两份乱序到达、任务间也有同键，任务里随机让出线程，让「没轮到队首攒在内存里」与「轮到后直接写盘」两条路都走到。
//   期望的 p0.pk 由测试按 srcpack 布局逐字节另拼（键按 ASCII 排序、每键取构造时指定的小份），不跑被测实现算。
// 用法：dotnet NxshBlobsTest.dll <空目录> [轮数]
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using S2A.OnPhone.Extract;

static class T
{
    const int Tasks = 24, PerTask = 6, Shared = 12;
    // 一个键的两份：small 是字节序更小的那份（构造时就定好）
    static (byte[] ctl, byte[] code) Var(string key, bool small, bool lenDiff)
    {
        var code = Encoding.ASCII.GetBytes("CODE-" + key);
        int n = lenDiff && !small ? 0x48 : 0x40;
        var ctl = new byte[n];
        for (int i = 0; i < n; i++) ctl[i] = (byte)(i * 7 + key.Length);
        if (!lenDiff) ctl[0x20] = (byte)(small ? 1 : 2);   // 同长：第 0x20 字节 1 < 2
        // 不同长：前 0x40 字节相同，短的那份更小
        return (ctl, code);
    }
    static IEnumerable<(string key, bool lenDiff)> AllKeys()
    {
        for (int t = 0; t < Tasks; t++) for (int j = 0; j < PerTask; j++) yield return ($"K{t:d2}_{j}", j % 3 == 2);
        for (int j = 0; j < Shared; j++) yield return ($"S{j:d2}", j % 4 == 3);
    }
    static byte[] Expected()
    {
        var ms = new MemoryStream();
        foreach (var (k, ld) in AllKeys().OrderBy(x => x.key, StringComparer.Ordinal))
        {
            var (ctl, code) = Var(k, true, ld); var kb = Encoding.ASCII.GetBytes(k);
            ms.Write(BitConverter.GetBytes((ushort)kb.Length)); ms.Write(kb);
            ms.Write(BitConverter.GetBytes((uint)ctl.Length)); ms.Write(BitConverter.GetBytes((uint)code.Length));
            ms.Write(ctl); ms.Write(code);
        }
        return ms.ToArray();
    }
    static byte[] Round(string dir, int seed)
    {
        Directory.CreateDirectory(dir);
        // 每个任务要放的 (键, 是否小份, 是否不同长)：本任务的私有键两份都放；共享键 j 的两份分给任务 j 与 j+7
        var plan = new List<(string k, bool small, bool ld)>[Tasks];
        for (int t = 0; t < Tasks; t++) plan[t] = new();
        foreach (var (k, ld) in AllKeys())
        {
            if (k[0] == 'K') { int t = int.Parse(k.Substring(1, 2)); plan[t].Add((k, true, ld)); plan[t].Add((k, false, ld)); }
            else { int j = int.Parse(k.Substring(1)); var r0 = new Random(seed * 131 + j); bool f = r0.Next(2) == 0;
                   plan[j % Tasks].Add((k, f, ld)); plan[(j + 7) % Tasks].Add((k, !f, ld)); }
        }
        using var w = new NxshExtract.SrcWriter(dir);
        var pool = new NxshExtract.Runner { Threads = 4, W = w };
        var tasks = Enumerable.Range(0, Tasks).Select(t => (Func<Ctx, Ctx>)(x =>
        {
            var r = new Random(seed * 1000 + t);
            var items = plan[t].OrderBy(_ => r.Next()).ToList();
            foreach (var (k, small, ld) in items)
            {
                if (r.Next(3) == 0) Thread.Sleep(r.Next(3));
                var (ctl, code) = Var(k, small, ld);
                x.Blobs.Put(k, code, ctl);
            }
            return x;
        })).ToList();
        pool.Map(tasks, true);
        w.Dispose();
        NxshExtract.SrcWriter.Consolidate(dir);
        return File.ReadAllBytes(Path.Combine(dir, "src", "p0.pk"));
    }
    static int Main(string[] a)
    {
        int rounds = a.Length > 1 ? int.Parse(a[1]) : 30;
        var want = Expected(); int bad = 0; var seen = new HashSet<string>();
        for (int i = 0; i < rounds; i++)
        {
            var got = Round(Path.Combine(a[0], $"r{i}"), i + 1);
            seen.Add(Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(got)));
            if (!got.AsSpan().SequenceEqual(want)) { bad++; Console.WriteLine($"不通 第 {i} 轮 p0.pk 不等于期望（{got.Length} 字节，期望 {want.Length}）"); }
        }
        Console.WriteLine($"轮数={rounds} 产物种类={seen.Count} 不等于期望={bad}");
        if (bad == 0 && seen.Count == 1) { Console.WriteLine("全通"); return 0; }
        return 1;
    }
}
