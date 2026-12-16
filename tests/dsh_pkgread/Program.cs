// 着色器包读法（graphics/tools/direct/dsh/batch/PkgRead.cs Open / Pack）：
//   small <dir>：手拼的包（含分隔符前的杂字节、相邻分隔符、重叠分隔符、无分隔符、空文件），各种块长切出的记录逐字节等于手写期望
//   big <file>：200 MB 的包在 64 MB 堆上限下建索引、按序号取首 / 中 / 末记录（原先整包读进一个数组，这个上限下必然内存不足）
//   readall <file>：同一上限下整包读一次，期望内存不足（证明上限真的生效，big 通过不是因为上限没设上）
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

static class T
{
    static readonly byte[] S = Encoding.ASCII.GetBytes("BTCDBTCD");
    static byte[] B(string s) => Encoding.ASCII.GetBytes(s);
    static byte[] Cat(params byte[][] x) => x.SelectMany(y => y).ToArray();
    static int bad;

    static void Check(string name, byte[] file, byte[][] want, string dir)
    {
        string p = Path.Combine(dir, name + ".bin"); File.WriteAllBytes(p, file);
        foreach (int blk in new[] { 1, 2, 3, 5, 7, 8, 9, 13, 64, 1 << 20 })
        {
            var pk = PkgRead.Open(p, blk);
            var got = Enumerable.Range(0, pk.Count).Select(i => pk[i]).ToArray();
            bool ok = got.Length == want.Length && got.Zip(want).All(z => z.First.AsSpan().SequenceEqual(z.Second));
            if (!ok) { bad++; Console.WriteLine($"不通 {name} 块 {blk}：期望 {want.Length} 条 [{string.Join(",", want.Select(w => w.Length))}]，实际 {got.Length} 条 [{string.Join(",", got.Select(g => g.Length))}]"); }
        }
    }

    static int Main(string[] a)
    {
        if (a[0] == "small")
        {
            // 杂字节 junk 不成记录；S+AB | 两个相邻的 S 里间隔 4 字节有三处分隔符（BTCD | BTCD | S+C）| BTCD（与下一个分隔符重叠的前半）| S+Z 到文件尾
            Check("mixed", Cat(B("junk"), S, B("AB"), S, S, B("C"), B("BTCD"), S, B("Z")),
                new[] { Cat(S, B("AB")), B("BTCD"), B("BTCD"), Cat(S, B("C")), B("BTCD"), Cat(S, B("Z")) }, a[1]);
            Check("tail_sep", Cat(B("AB"), S), new[] { S }, a[1]);
            Check("none", B("BTCDBTC no separator here"), new byte[0][], a[1]);
            Check("empty", new byte[0], new byte[0][], a[1]);
            if (PkgRead.Pack.Empty.Count != 0) { bad++; Console.WriteLine("不通 Pack.Empty.Count 期望 0"); }
            Console.WriteLine(bad == 0 ? "全通 small" : $"有不通 small {bad}"); return bad == 0 ? 0 : 1;
        }
        const int N = 51200, L = 4096;   // 200 MiB：每条 = 分隔符 + 4088 个字节值 (条号 & 0x7f)
        if (a[0] == "make")
        {
            using var f = File.Create(a[1]); var r = new byte[L];
            for (int i = 0; i < N; i++) { S.CopyTo(r, 0); Array.Fill(r, (byte)(i & 0x7f), 8, L - 8); f.Write(r); }
            return 0;
        }
        if (a[0] == "big")
        {
            var pk = PkgRead.Open(a[1]);
            if (pk.Count != N) { Console.WriteLine($"不通 big 条数 期望 {N} 实际 {pk.Count}"); return 1; }
            foreach (int i in new[] { 0, N / 2, N - 1 })
            {
                var r = pk[i];
                if (r.Length != L || !r.AsSpan(0, 8).SequenceEqual(S) || r.Skip(8).Any(x => x != (byte)(i & 0x7f))) { Console.WriteLine($"不通 big 第 {i} 条内容"); return 1; }
            }
            Console.WriteLine($"全通 big 条数={pk.Count}"); return 0;
        }
        if (a[0] == "readall")
        {
            try { var d = File.ReadAllBytes(a[1]); Console.WriteLine($"整读成功 {d.Length}"); return 0; }
            catch (OutOfMemoryException) { Console.WriteLine("整读内存不足"); return 2; }
        }
        return 9;
    }
}
