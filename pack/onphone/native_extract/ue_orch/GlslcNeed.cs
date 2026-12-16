// 要不要 GLSLC 离线编（translator/glslc_offline.py need() 的 C# 移植）：手机上编不了，但得把「这款要编」与「这款不用编」分开——
//   不用的照常抽，要的具名报错，不能一刀切挡住本来能出包的款。
// 判据同 Python 版（三处条件 + 一处兜底）：
//   ① main 映像或 RomFS 里某个 NRO 模块含 '#version '；② main 导入 glslcCompile；③ ExeFS 里另有模块定义 glslcCompile；
//   ④ main 与 NRO 里认得出整段 GLSL 源码（只有版本头片段 / 源码是别的格式 → 运行时现编，出包期本来也不用编）。
// 源码识别（plain_at / DXA 压缩包）只用来回答「有没有」，不产出源码列表。
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public static class GlslcNeed
{
    /// <summary>要不要离线编：mod != null = 要（mod 是定义 glslcCompile 的模块名）；否则 why 是不需要的理由。
    /// 判不了（NSO 解析失败）抛 IOException——调用方按「判不了」处理，别默默当成不需要。</summary>
    public static (string? Mod, string Why) Need(string root)
    {
        string exefs = J(root, "exefs");
        byte[] img = NsoLoad(J(exefs, "main"));
        var nros = RomfsNros(root);
        if (!Contains(img, "#version "u8) && !nros.Any(n => Contains(n.Img, "#version "u8))) return (null, "main 与 RomFS 的 NRO 模块里都没有 GLSL 源码");
        var imp = DynSyms(img);
        if (!imp.Any(s => s.Name == "glslcCompile" && !s.Defined)) return (null, "main 不导入 glslcCompile");
        string? mod = null;
        foreach (var name in Directory.GetFileSystemEntries(exefs).Select(Path.GetFileName).Where(n => n is not null).Select(n => n!).OrderBy(n => n, StringComparer.Ordinal))
        {
            string p = J(exefs, name);
            if (name is "main" or "rtld" || name.EndsWith(".npdm", StringComparison.Ordinal) || !File.Exists(p)) continue;
            List<(string Name, bool Defined)> syms;
            try { syms = DynSyms(NsoLoad(p)); }
            catch (Exception e) when (e is IOException or IndexOutOfRangeException or ArgumentException or OverflowException)
            {
                // 不是 NSO 的旁路文件本来就解析不了，照旧跳过；带 NSO 魔数却解析失败 = 判不了它定不定义 glslcCompile
                if (!FileHead(p, 4).SequenceEqual("NSO0"u8)) continue;
                throw new IOException($"{name} 是 NSO 却解析不了（{e.GetType().Name}: {e.Message}），判不了它是否定义 glslcCompile");
            }
            if (syms.Any(s => s.Name == "glslcCompile" && s.Defined)) { mod = name; break; }
        }
        if (mod is null) return (null, "main 导入 glslcCompile，但 ExeFS 里没有模块定义它（导入不会被绑定）");
        return HasSources(img) || nros.Any(n => HasSources(n.Img)) ? (mod, "") : (null, "源码不在模块里，运行时现编");
    }

    static bool Contains(byte[] hay, ReadOnlySpan<byte> needle) => hay.AsSpan().IndexOf(needle) >= 0;
    static string J(string a, string b) => Path.Combine(a, b);

    static byte[] FileHead(string p, int n)
    {
        using var f = new FileStream(p, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        var b = new byte[Math.Min(n, f.Length)];
        f.ReadExactly(b);
        return b;
    }

    // ---------- NSO ----------
    static uint U32(byte[] d, int o) => (uint)(d[o] | d[o + 1] << 8 | d[o + 2] << 16 | d[o + 3] << 24);
    static int I32(byte[] d, int o) => unchecked((int)U32(d, o));

    /// <summary>graphics/nvn/tools/nso_syms.py load：三段按 flags 解压后按内存偏移拼成映像</summary>
    public static byte[] NsoLoad(string path)
    {
        byte[] d = File.ReadAllBytes(path);
        uint flags = U32(d, 0xc);
        var segs = new (long Fo, long Mo, long Sz)[3];
        for (int i = 0; i < 3; i++) segs[i] = (U32(d, 0x10 + i * 0x10), U32(d, 0x14 + i * 0x10), U32(d, 0x18 + i * 0x10));
        long[] csz = { U32(d, 0x60), U32(d, 0x64), U32(d, 0x68) };
        long total = segs[2].Mo + segs[2].Sz + U32(d, 0x3c);
        var img = new byte[total];
        for (int i = 0; i < 3; i++)
        {
            var (fo, mo, sz) = segs[i];
            var raw = d.AsSpan((int)fo, (int)csz[i]).ToArray();
            if ((flags >> i & 1) != 0) raw = Lz4Block(raw, (int)sz);
            if (raw.Length != sz) throw new IOException($"NSO segment {i} 解出 {raw.Length} 字节，声明 {sz}");
            raw.CopyTo(img.AsSpan((int)mo));
        }
        return img;
    }

    /// <summary>LZ4 块解压（lz4blk.lz4_block 同口径：解出长度必须正好 n）</summary>
    public static byte[] Lz4Block(byte[] src, int n)
    {
        var o = new byte[n]; int ip = 0, op = 0;
        while (ip < src.Length)
        {
            int tok = src[ip++], lit = tok >> 4;
            if (lit == 15) { int s; do { if (ip >= src.Length) throw new IOException("LZ4 块截断（字面量长度）"); s = src[ip++]; lit += s; } while (s == 255); }
            if (op + lit > n || ip + lit > src.Length) throw new IOException("LZ4 块越界（字面量）");
            Array.Copy(src, ip, o, op, lit); ip += lit; op += lit;
            if (ip >= src.Length) break;
            if (ip + 2 > src.Length) throw new IOException("LZ4 块截断（回看距离）");
            int off = src[ip] | src[ip + 1] << 8; ip += 2;
            int mlen = tok & 15;
            if (mlen == 15) { int s; do { if (ip >= src.Length) throw new IOException("LZ4 块截断（匹配长度）"); s = src[ip++]; mlen += s; } while (s == 255); }
            mlen += 4;
            if (off == 0 || off > op || op + mlen > n) throw new IOException("LZ4 块越界（匹配）");
            for (int k = 0; k < mlen; k++, op++) o[op] = o[op - off];
        }
        if (op != n) throw new IOException($"LZ4 块解出 {op} 字节，应为 {n}");
        return o;
    }

    /// <summary>graphics/nvn/tools/nso_syms.py dynsyms：→ [(名字, 是否定义)]</summary>
    public static List<(string Name, bool Defined)> DynSyms(byte[] img)
    {
        long mod0 = U32(img, 4);
        if (mod0 + 4 > img.Length || !img.AsSpan((int)mod0, 4).SequenceEqual("MOD0"u8)) throw new IOException("no MOD0");
        long dyn = mod0 + I32(img, (int)mod0 + 4);
        Dictionary<long, long> Read(bool b64)
        {
            var tags = new Dictionary<long, long>();
            for (int i = 0; i < 4096; i++)
            {
                long t, v;
                if (b64) { t = (long)BitConverter.ToUInt64(img, (int)(dyn + i * 16)); v = (long)BitConverter.ToUInt64(img, (int)(dyn + i * 16 + 8)); }
                else { t = I32(img, (int)(dyn + i * 8)); v = U32(img, (int)(dyn + i * 8 + 4)); }
                if (t == 0) break;
                tags.TryAdd(t, v);
            }
            return tags;
        }
        var tags = Read(true); bool b32 = !tags.ContainsKey(6) || !tags.ContainsKey(5);
        if (b32) tags = Read(false);
        long symtab = tags[6], strtab = tags[5]; int ent = b32 ? 16 : 24;
        long cnt = tags.TryGetValue(4, out var hash) ? U32(img, (int)hash + 4) : (strtab - symtab) / ent;
        var o = new List<(string, bool)>();
        for (long i = 1; i < cnt; i++)
        {
            long name; int shndx;
            if (b32) { int q = (int)(symtab + i * 16); name = U32(img, q); shndx = img[q + 14] | img[q + 15] << 8; }
            else { int q = (int)(symtab + i * 24); name = U32(img, q); shndx = img[q + 6] | img[q + 7] << 8; }
            long st = strtab + name; int e = Array.IndexOf(img, (byte)0, (int)st);
            if (e < 0) e = img.Length;
            string s = Encoding.Latin1.GetString(img, (int)st, e - (int)st);
            if (s.Length > 0) o.Add((s, shndx != 0));
        }
        return o;
    }

    // ---------- GLSL 源码识别（sources() 的「有没有」部分） ----------
    static bool IsText(byte c) => c == 9 || c == 10 || c == 13 || (c >= 0x20 && c <= 0x7e);
    static readonly byte[] MainCall = Encoding.ASCII.GetBytes("main");

    /// <summary>glslc_offline.py plain_at：d[a:] 起的 '#version' 是不是一整段明文源码的开头</summary>
    static bool PlainAt(byte[] d, int a, int back = 0x1000)
    {
        int s = a;
        while (s > 0 && a - s < back && d[s - 1] != 0) s--;
        if (s > 0 && d[s - 1] != 0) return false;
        if (!LeadOk(d, s, a)) return false;
        int e = Array.IndexOf(d, (byte)0, a);
        if (e < 0) return false;
        for (int i = s; i < e; i++) if (!IsText(d[i])) return false;
        return MainIn(d, a, e);
    }

    /// <summary>LEAD：d[s..a) 只有空白与注释、且正好吃掉整段</summary>
    static bool LeadOk(byte[] d, int s, int a)
    {
        int i = s;
        while (i < a)
        {
            byte c = d[i];
            if (c is 9 or 10 or 11 or 12 or 13 or 32) { i++; continue; }
            if (c == '/' && i + 1 < a && d[i + 1] == '/') { i += 2; while (i < a && d[i] != 10) i++; continue; }
            if (c == '/' && i + 1 < a && d[i + 1] == '*')
            {
                int j = i + 2;
                while (j + 1 < a && !(d[j] == '*' && d[j + 1] == '/')) j++;
                if (j + 1 >= a) return false;
                i = j + 2; continue;
            }
            return false;
        }
        return i == a;
    }

    /// <summary>MAIN：d[a..e) 里有 \bmain\s*\(</summary>
    static bool MainIn(byte[] d, int a, int e)
    {
        for (int i = a; i + 4 <= e; i++)
        {
            if (d[i] != (byte)'m' || d[i + 1] != (byte)'a' || d[i + 2] != (byte)'i' || d[i + 3] != (byte)'n') continue;
            bool left = i == 0 || !(char.IsLetterOrDigit((char)d[i - 1]) || d[i - 1] == (byte)'_');
            int j = i + 4;
            while (j < e && d[j] is 9 or 10 or 11 or 12 or 13 or 32) j++;
            if (left && j < e && d[j] == (byte)'(') return true;
        }
        return false;
    }

    /// <summary>d[s..] 里有没有一整段认得出的 GLSL 源码（plain_at 命中，或在 DxLib 压缩包里解出来后命中）</summary>
    public static bool HasSources(byte[] img, int back = 0x40000)
    {
        var needle = "#version "u8;
        var covered = new List<(int Off, int Len)>();
        int from = 0;
        while (true)
        {
            int a = img.AsSpan(from).IndexOf(needle);
            if (a < 0) return false;
            a += from; from = a + 1;
            if (PlainAt(img, a)) return true;
            if (covered.Any(c => c.Off <= a && a < c.Off + c.Len)) continue;
            for (int h = a - 9; h > Math.Max(-1, a - back); h--)
            {
                uint dest = U32(img, h), src = U32(img, h + 4);
                if (!(h + src > a && src < 2L * dest)) continue;
                var blob = Dxa(img, h);
                if (blob is null || !Contains(blob, needle)) continue;
                covered.Add((h, (int)src));
                int bfrom = 0;
                while (true)
                {
                    int b = blob.AsSpan(bfrom).IndexOf(needle);
                    if (b < 0) break;
                    if (PlainAt(blob, b)) return true;
                    bfrom = b + 1;
                }
                break;
            }
        }
    }

    /// <summary>glslc_offline.py dxa_decode：DxLib 的 DXA 压缩块 → 解出的字节；头不对 / 解不开 / 长度对不上 → null</summary>
    static byte[]? Dxa(byte[] d, int s)
    {
        if (s < 0 || s + 9 > d.Length) return null;
        uint dest = U32(d, s), src = U32(d, s + 4); byte key = d[s + 8];
        if (!(16 < dest && dest < 1 << 28 && 9 < src && s + src <= d.Length)) return null;
        int sp = s + 9, end = (int)(s + src);
        var o = new List<byte>((int)dest);
        try
        {
            while (sp < end)
            {
                byte c = d[sp];
                if (c != key) { o.Add(c); sp++; continue; }
                if (d[sp + 1] == key) { o.Add(key); sp += 2; continue; }
                int code = d[sp + 1] - (d[sp + 1] > key ? 1 : 0); sp += 2;
                int n = code >> 3;
                if ((code & 4) != 0) { n |= d[sp] << 5; sp++; }
                n += 4; int w = (code & 3) + 1;
                if (w == 4) return null;
                int dist = 0;
                for (int i = 0; i < w; i++) dist |= d[sp + i] << (8 * i);
                sp += w; dist += 1;
                if (dist > o.Count || o.Count + n > dest) return null;
                for (int i = 0; i < n; i++) o.Add(o[o.Count - dist]);
            }
        }
        catch (IndexOutOfRangeException) { return null; }
        return o.Count == dest && sp == end ? o.ToArray() : null;
    }

    /// <summary>glslc_offline.py romfs_nros：产物根 romfs（或 romfs.std 镜像）下 +0x10 是 NRO0 的文件 → [(相对路径, 映像)]，按路径排序</summary>
    static List<(string Rel, byte[] Img)> RomfsNros(string root)
    {
        string rf = J(root, "romfs"); var o = new List<(string, byte[])>();
        if (!Directory.Exists(rf) && RomfsFs.ImageOf(rf) is null) return o;
        foreach (var (dir, _, files) in RomfsFs.Walk(rf))
            foreach (var fn in files)
            {
                string p = J(dir, fn);
                try
                {
                    using var f = RomfsFs.OpenFile(p);
                    if (f.Size < 0x14) continue;
                    var head = f.Read(0, 0x14);
                    if (!head.AsSpan(0x10, 4).SequenceEqual("NRO0"u8)) continue;
                    o.Add((p, f.Read(0, f.Size)));
                }
                catch (IOException) { }
            }
        o.Sort((a, b) => Str.CodePointCompare(a.Item1, b.Item1));
        return o;
    }
}
