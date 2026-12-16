// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Unreal .pak 只读与着色器代码存档布局（Python 版 graphics/tools/shbake/unreal_pak.py、pak_crypto.py、translator/uepak.lslg 的原生移植）。
// 布局说明见 unreal_pak.py 文件头；找钥：先试本进程找到过的，再试代码构造的 32 字节常量候选，最后全镜像 4 字节对齐窗口扫描，一律按索引 SHA-1 全符才算。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

static class UePak
{
    public class Unsupported : PyValueError { public Unsupported(string m) : base(m) { } }
    public sealed class Corrupt : Unsupported { public Corrupt(string m) : base(m) { } }
    const uint MAGIC = 0x5A6F12E1;
    static readonly Encoding Utf16Strict = new UnicodeEncoding(false, false, true);

    sealed class Footer { public uint Version; public int Back; public int Enc; public ulong Off, Size; public byte[] Digest; public List<string> Methods; public int Frozen; public bool MethodU8; }
    static Footer ReadFooter(RomFile f, long size)
    {
        foreach (int back in new[] { 0x2c, 0xcc, 0xc8, 0xac, 0xcd })
        {
            if (size < back + 1) continue;
            f.Seek(size - back - 1); var t = f.Read(back + 1);
            if (t.Length != back + 1 || Py.U32(t, 1) != MAGIC) continue;
            uint v = Py.U32(t, 5); ulong off = Py.U64(t, 9), isz = Py.U64(t, 17);
            if (back == 0x2c && !(1 <= v && v <= 7)) continue;
            if (((back == 0xcc || back == 0xc8) && v < 8) || (back == 0xac && v != 8) || (back == 0xcd && v != 9)) continue;
            int n0 = back == 0xcd ? 46 : 45;
            List<string> names = null;
            if (back != 0x2c)
            {
                names = new List<string>();
                int cnt = (back - (n0 - 1) + 31) / 32;
                for (int i = 0; i < cnt; i++)
                {
                    var s = Py.Slice(t, n0 + 32 * i, n0 + 32 + 32 * i); int z = Array.IndexOf(s, (byte)0);
                    names.Add(Py.Latin1(z >= 0 ? s.AsSpan(0, z) : s));
                }
            }
            return new Footer { Version = v, Back = back, Enc = v >= 4 ? t[0] : 0, Off = off, Size = isz, Digest = t.AsSpan(25, 20).ToArray(), Methods = names, Frozen = back == 0xcd ? t[45] : 0, MethodU8 = back == 0xac };
        }
        return null;
    }
    public static bool IsPak(string path)
    {
        try { using var f = RomfsList.OpenFile(path); return ReadFooter(f, RomfsList.FileSize(path)) != null; }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }

    /// 小端读游标；越界抛 Corrupt
    sealed class B
    {
        readonly byte[] b; public long O;
        public B(byte[] b, long o = 0) { this.b = b; O = o; }
        void Need(int n) { if (O < 0 || O + n > b.Length) throw new Corrupt("PAK 索引越界"); }
        public int I32() { Need(4); var v = BinaryPrimitives.ReadInt32LittleEndian(b.AsSpan((int)O)); O += 4; return v; }
        public uint U32() { Need(4); var v = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan((int)O)); O += 4; return v; }
        public long I64() { Need(8); var v = BinaryPrimitives.ReadInt64LittleEndian(b.AsSpan((int)O)); O += 8; return v; }
        public ulong U64() { Need(8); var v = BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan((int)O)); O += 8; return v; }
        public byte U8() { Need(1); return b[O++]; }
        public byte[] Raw(long n) { if (n < 0 || O + n > b.Length) throw new Corrupt("PAK 索引越界"); var v = b.AsSpan((int)O, (int)n).ToArray(); O += n; return v; }
        public string FStr()
        {
            int n = I32();
            if (n == 0) return "";
            long size = n < 0 ? -2L * n : n;
            if (size > b.Length - O) throw new Corrupt("PAK 字符串越界");
            var r = Raw(size);
            try
            {
                if (n < 0) { var s = Utf16Strict.GetString(r); return s.Length > 0 ? s[..^1] : s; }
                return Py.Latin1(r.AsSpan(0, r.Length - 1));
            }
            catch (DecoderFallbackException) { throw new Corrupt("PAK 字符串编码无效"); }
        }
    }
    readonly record struct LEnt(long Off, long Raw, long Size, long Fl, long Enc, long Bs, List<(long a, long b)> Blocks, long Head);
    static LEnt LegacyStd(B r, uint ver, bool methodU8)
    {
        long off = r.I64(), size = r.I64(), raw = r.I64(); long fl = methodU8 ? r.U8() : r.I32();
        if (ver == 1) r.I64();
        r.Raw(20); long head = 24 + (methodU8 ? 1 : 4) + (ver == 1 ? 8 : 0) + 20; var blocks = new List<(long, long)>(); long enc = 0, bs = 65536;
        if (ver >= 3)
        {
            if (fl != 0)
            {
                int nb = r.I32(); head += 4 + 16L * nb;
                if (nb < 0) throw new Corrupt("PAK 块数无效");
                for (int i = 0; i < nb; i++) blocks.Add((r.I64(), r.I64()));
            }
            enc = r.U8(); bs = r.U32(); head += 5;
        }
        else if (fl != 0) throw new Unsupported($"pak 版本 {ver} 的压缩条目");
        return new LEnt(off, raw, size, fl, enc, bs, blocks, head);
    }
    static LEnt LegacyCompact(B r, uint ver, bool methodU8)
    {
        long off = (long)r.U64(), size = r.U32(), raw = r.U32(), fl = r.U8(); var blocks = new List<(long, long)>();
        if (fl != 0) { uint nb = r.U32(); for (uint i = 0; i < nb; i++) blocks.Add((r.I64(), r.I64())); }
        long enc = r.U8();
        return new LEnt(off, raw, size, fl, enc, 65536, blocks, 8 + 4 + 4 + 1 + (fl != 0 ? 4 + 16L * blocks.Count : 0) + 1);
    }
    static readonly string[] LEGACY = { "Zlib", "Gzip", "LZ5", "Oodle" };

    public sealed class Pak
    {
        readonly RomFile f; readonly long fsize; public byte[] Key; public uint Version; public bool Encrypted, Legacy;
        public string Mount; List<string> methods; List<string> names; List<long> handles; List<LEnt> ents; byte[] enc;
        public List<(string name, long h)> Files;
        public Pak(string path, byte[] key = null, IEnumerable<byte[]> images = null)
        {
            images ??= Array.Empty<byte[]>();
            f = RomfsList.OpenFile(path); fsize = RomfsList.FileSize(path); Key = key;
            try
            {
                var ft = ReadFooter(f, fsize);
                if (ft == null) throw new Corrupt("PAK 文件尾无效（没有魔数或截断）");
                Version = ft.Version; Encrypted = ft.Enc != 0; Legacy = Version <= 9;
                if (ft.Frozen != 0 && Encrypted) throw new Unsupported("pak 版本 9 的冻结索引且加密（文件尾不记索引 SHA-1，找不到能核的密钥）");
                var idx = Index((long)ft.Off, (long)ft.Size, Encrypted, ft.Digest, images);
                if (ft.Frozen != 0) LoadFrozen(idx, ft.Methods);
                else if (Legacy) LoadLegacy(idx, ft.Methods, ft.MethodU8);
                else
                {
                    if (Version != 10 && Version != 11) throw new Unsupported($"pak 版本 {Version}");
                    methods = ft.Methods; LoadV10(idx, images);
                }
            }
            catch (Exception e) when (e is PyStructError || e is PyIndexError || e is IndexOutOfRangeException || e is ArgumentOutOfRangeException || e is DecoderFallbackException)
            {
                f.Dispose(); throw new Corrupt($"PAK 索引结构或加密数据无效（{e.Message}）");
            }
            catch (Exception) { f.Dispose(); throw; }
            Files = names.Zip(handles, (a, b) => (a, b)).ToList();
        }
        public void Close() => f.Dispose();
        byte[] ReadAt(long off, long size)
        {
            if (off < 0 || size < 0 || off + size > fsize) throw new Corrupt("PAK 数据范围越界");
            f.Seek(off); var data = f.Read(size);
            if (data.Length != size) throw new Corrupt("PAK 数据截断");
            return data;
        }
        byte[] Index(long off, long size, bool encrypted, byte[] digest, IEnumerable<byte[]> images)
        {
            var data = ReadAt(off, size);
            if (!encrypted) return data;
            if (size < 16 || size % 16 != 0) throw new Corrupt("加密索引长度无效");
            byte[] plain;
            try
            {
                if (Key == null)
                    foreach (var image in images) { Key = PakCrypto.FindKey(image, data, digest); if (Key != null) break; }
                if (Key == null) throw new Unsupported("索引加密");
                plain = PakCrypto.AesEcb(Key, data);
            }
            catch (Unsupported) { throw; }
            catch (PyValueError e) { throw new Corrupt(e.Message); }
            if (!SHA1.HashData(plain).AsSpan().SequenceEqual(digest)) throw new Corrupt("加密索引 SHA-1 不符");
            return plain;
        }
        void LoadV10(byte[] idx, IEnumerable<byte[]> images)
        {
            var r = new B(idx); Mount = r.FStr(); int n = r.I32(); r.U64();
            if (r.I32() != 0) { r.U64(); r.U64(); r.Raw(20); }
            if (r.I32() == 0) throw new Unsupported("没有完整目录索引");
            long fdo = r.I64(), fds = r.I64(); var fdHash = r.Raw(20);
            enc = r.Raw(r.I32());
            var fd = Index(fdo, fds, Encrypted, fdHash, images); var d = new B(fd); names = new List<string>(); handles = new List<long>();
            int nd = d.I32();
            for (int i = 0; i < nd; i++)
            {
                var dn = d.FStr(); int nf = d.I32();
                for (int j = 0; j < nf; j++) { var fn = d.FStr(); int eo = d.I32(); if (eo >= 0) { names.Add(dn + fn); handles.Add(eo); } }
            }
            if (Encrypted && (n < 0 || names.Count != n)) throw new Corrupt("加密索引条目计数不符");
        }
        void LoadLegacy(byte[] idx, List<string> ftMethods, bool methodU8)
        {
            methods = Version >= 8 ? ftMethods : Enumerable.Range(1, 7).Select(i => i <= 4 ? LEGACY[i - 1] : $"标志 {i}").ToList();
            var why = new List<string>();
            var layouts = Version < 8 ? new (string nm, Func<B, uint, bool, LEnt> fn)[] { ("legacy_std", LegacyStd), ("legacy_compact", LegacyCompact) } : new (string, Func<B, uint, bool, LEnt>)[] { ("legacy_std", LegacyStd) };
            foreach (var (lname, layout) in layouts)
            {
                var r = new B(idx); string mount; var nm = new List<string>(); var es = new List<LEnt>();
                try
                {
                    mount = r.FStr(); int cnt = r.I32();
                    for (int i = 0; i < cnt; i++) { nm.Add(r.FStr()); es.Add(layout(r, Version, methodU8)); }
                }
                catch (Corrupt e) { why.Add($"{lname}：{e.Message}"); continue; }
                var tail = idx.AsSpan((int)Math.Min(r.O, idx.Length));
                if (tail.Length < 16 && (tail.SequenceEqual(idx.AsSpan(0, tail.Length)) || tail.IndexOfAnyExcept((byte)0) < 0))
                {
                    Mount = mount; names = nm; handles = Enumerable.Range(0, nm.Count).Select(i => (long)i).ToList(); ents = es; return;
                }
                why.Add($"{lname}：读完条目还剩 {tail.Length} 字节");
            }
            throw new Corrupt($"旧版 pak（版本 {Version}）索引的条目布局认不出：" + string.Join("；", why));
        }
        void LoadFrozen(byte[] idx, List<string> ftMethods)
        {
            long L = idx.Length;
            ulong U64(long o) => Py.U64(idx, o);
            int I32(long o) { if (o < 0 || o + 4 > L) throw new PyStructError(); return BinaryPrimitives.ReadInt32LittleEndian(idx.AsSpan((int)o)); }
            long? Ptr(long o)
            {
                ulong p = U64(o);
                if (p == 0) return null;
                if ((p & 1) == 0 || !(0 <= o + (long)(p >> 1) && o + (long)(p >> 1) <= L)) throw new Corrupt($"冻结索引 0x{o:x} 处不是有效的冻结偏移（0x{p:x}）");
                return o + (long)(p >> 1);
            }
            (long a, int n) Arr(long o)
            {
                int n = I32(o + 8), m = I32(o + 12);
                if (n < 0 || m < n) throw new Corrupt($"冻结索引 0x{o:x} 处数组 Num {n} / Max {m} 无效");
                var a = Ptr(o);
                if (n != 0 && a == null) throw new Corrupt($"冻结索引 0x{o:x} 处数组非空却没有数据");
                return (a ?? 0, n);
            }
            string FStr(long o)
            {
                var (a, n) = Arr(o);
                if (n == 0) return "";
                if (a + 2L * n > L) throw new Corrupt($"冻结索引 0x{o:x} 处字符串越界");
                var t = Utf16Strict.GetString(idx, (int)a, 2 * n);
                if (t.Length == 0 || t[^1] != '\0') throw new Corrupt($"冻结索引 0x{o:x} 处字符串没有结尾 0");
                return t[..^1];
            }
            List<long> Sparse(long o, long elem)
            {
                var (a, n) = Arr(o); var (fa, fn) = Arr(o + 16);
                if (fn != n || (n != 0 && fa + (n + 7) / 8 > L) || (n != 0 && a + elem * n > L)) throw new Corrupt($"冻结索引 0x{o:x} 处稀疏数组越界或位数不符");
                var r = new List<long>(); for (int i = 0; i < n; i++) if ((idx[fa + (i >> 3)] >> (i & 7) & 1) != 0) r.Add(a + elem * i);
                return r;
            }
            methods = ftMethods; Mount = FStr(0);
            var (ea, en) = Arr(16);
            if (en != 0 && ea + 80L * en > L) throw new Corrupt("冻结索引条目数组越界");
            var es = new List<LEnt>();
            for (int i = 0; i < en; i++)
            {
                long o = ea + 80L * i;
                long off = (long)U64(o), size = (long)U64(o + 8), raw = (long)U64(o + 16); var (ba, nb) = Arr(o + 48);
                long bs = (uint)I32(o + 64), meth = (uint)I32(o + 68); if (o + 72 >= L) throw new PyStructError(); long flags = idx[o + 72];
                if (nb != 0 && ba + 16L * nb > L) throw new Corrupt($"冻结索引条目 {i} 块表越界");
                var blocks = new List<(long, long)>(); for (int k = 0; k < nb; k++) blocks.Add(((long)U64(ba + 16L * k), (long)U64(ba + 16L * k + 8)));
                es.Add(new LEnt(off, raw, size, meth, flags, bs, blocks, 53 + (meth != 0 ? 4 + 16L * nb : 0)));
            }
            var nms = new string[en];
            foreach (var d in Sparse(32, 80))
            {
                var dn = FStr(d);
                if (Arr(d + 16).n == 0) continue;
                foreach (var e in Sparse(d + 16, 32))
                {
                    int k = I32(e + 16);
                    if (!(0 <= k && k < en) || nms[k] != null) throw new Corrupt($"冻结索引目录 {dn} 里的条目号 {k} 越界或重复");
                    nms[k] = dn + FStr(e);
                }
            }
            int miss = nms.Count(x => x == null);
            if (miss > 0) throw new Corrupt($"冻结索引有 {miss} 个条目没有名字");
            names = nms.ToList(); handles = Enumerable.Range(0, en).Select(i => (long)i).ToList(); ents = es;
        }
        sealed record Entry(long Off, long Raw, long Size, string Method, long Encrypted, long BlockSize, List<(long a, long n)> Blocks, long Head);
        Entry GetEntry(long h)
        {
            if (Legacy)
            {
                var e = ents[(int)h];
                var blocks = e.Blocks.Select(x => Version < 5 ? (x.a - e.Off, x.b - x.a) : (x.a, x.b - x.a)).ToList();
                string m = 0 < e.Fl && e.Fl <= methods.Count && !string.IsNullOrEmpty(methods[(int)e.Fl - 1]) ? methods[(int)e.Fl - 1] : (e.Fl != 0 ? $"标志 {e.Fl}" : "");
                return new Entry(e.Off, e.Raw, e.Size, m, e.Enc & 1, e.Bs, blocks, e.Head);
            }
            var r = new B(enc, h); uint v = r.U32();
            long bs = (v & 0x3f) << 11;
            if ((v & 0x3f) == 0x3f) bs = r.U32();
            long nblk = v >> 6 & 0xffff, encf = v >> 22 & 1, meth = v >> 23 & 0x3f;
            long off = (v >> 31 & 1) != 0 ? r.U32() : (long)r.U64(); long raw = (v >> 30 & 1) != 0 ? r.U32() : (long)r.U64();
            long size = meth != 0 ? ((v >> 29 & 1) != 0 ? r.U32() : (long)r.U64()) : raw;
            long head = 53 + (meth != 0 ? 4 + 16 * nblk : 0); var bl = new List<(long, long)>();
            if (meth != 0)
            {
                if (nblk == 1) bs = Math.Max(bs, raw);
                if (nblk == 1 && encf == 0) bl.Add((head, size));
                else { long a = head; for (long i = 0; i < nblk; i++) { long n = r.U32(); bl.Add((a, n)); a += encf != 0 ? (n + 15) & ~15L : n; } }
            }
            string mm = meth != 0 ? (meth <= methods.Count ? methods[(int)meth - 1] : $"方式 {meth}") : "";
            return new Entry(off, raw, size, mm, encf, bs, bl, head);
        }
        byte[] Block(long start, long size, long encf)
        {
            if (encf != 0 && Key == null) throw new Unsupported("条目加密");
            var data = ReadAt(start, encf != 0 ? (size + 15) & ~15L : size);
            return encf != 0 ? Py.Slice(PakCrypto.AesEcb(Key, data), 0, size) : data;
        }
        /// 条目内容放原生内存、调用方扫完即放（using）：几十到几百 MB 的条目做成托管数组时要等 2 代 GC 才收、收了也不立刻还系统
        public NativeBuf Read(long h, Func<byte[], long, byte[]> decode = null)
        {
            var e = GetEntry(h); NativeBuf nb;
            if (string.IsNullOrEmpty(e.Method) && e.Encrypted == 0)
            {
                // 不压缩不加密（大条目多是这类）：从文件直接读进原生内存，不经托管数组；越界 / 截断判据同 ReadAt
                long off = e.Off + e.Head, size = e.Size;
                if (off < 0 || size < 0 || off + size > fsize) throw new Corrupt("PAK 数据范围越界");
                long m = Math.Min(size, Math.Max(0, e.Raw));
                if (m != e.Raw) throw new Corrupt($"条目解压长度 {m} 与索引原长 {e.Raw} 不符");
                nb = new NativeBuf(m);
                try { f.Seek(off); if (f.ReadInto(nb.Span(0, (int)m)) != m) throw new Corrupt("PAK 数据截断"); }
                catch { nb.Dispose(); throw; }
                return nb;
            }
            if (string.IsNullOrEmpty(e.Method))
            {
                var raw = Block(e.Off + e.Head, e.Size, e.Encrypted); long m = Math.Min(raw.Length, Math.Max(0, e.Raw));
                if (m != e.Raw) throw new Corrupt($"条目解压长度 {m} 与索引原长 {e.Raw} 不符");
                nb = new NativeBuf(m); raw.AsSpan(0, (int)m).CopyTo(nb.Span(0, (int)m)); return nb;
            }
            Func<byte[], long, byte[]> dec;
            if (e.Method == "Zlib" || e.Method == "Gzip") dec = (b, k) => Inflater.Decompress(b, Inflater.Auto);
            else if (e.Method == "Zstd") dec = (b, k) => Zstd.Stream(b);
            else if (decode != null) dec = decode;
            else throw new Unsupported($"压缩方式 {e.Method}");
            // 按索引原长一次分配，每块解出即拷入；总长照算，对不上同样报损坏
            long cap = Math.Min(e.Raw, Array.MaxLength); nb = new NativeBuf(cap);
            try
            {
                long left = e.Raw, got = 0;
                foreach (var (a, n) in e.Blocks)
                {
                    long k = Math.Min(left, e.BlockSize); var d = dec(Block(e.Off + a, n, e.Encrypted), k); left -= k;
                    if (got + d.Length <= cap) d.CopyTo(nb.Span(got, d.Length));
                    got += d.Length;
                }
                if (got != e.Raw) throw new Corrupt($"条目解压长度 {got} 与索引原长 {e.Raw} 不符");
                return nb;
            }
            catch { nb.Dispose(); throw; }
        }
    }

    static readonly byte[][] OODLE_HEADS = { new byte[] { 0x8c, 0x0a }, new byte[] { 0x8c, 0x06 }, new byte[] { 0x8c, 0x0c }, new byte[] { 0x8c, 0x05 } };
    public static byte[] UnpackShader(byte[] b, long raw, Func<byte[], long, byte[]> oodle)
    {
        if (OODLE_HEADS.Any(h => Py.Starts(b, h)))
        {
            if (oodle == null) throw new Unsupported("着色器是 Oodle 压缩（只有游戏自带解码器能解）");
            b = oodle(b, raw);
        }
        else
        {
            try { b = Lz4.Block(b, raw); }
            catch (Exception)
            {
                try { b = Inflater.Decompress(b, Inflater.Zlib); }
                catch (Exception) { throw new Unsupported("着色器压缩格式认不出（不是 LZ4 / zlib）"); }
            }
        }
        if (b.Length != raw) throw new Unsupported($"解压后长 {b.Length} ≠ 原长 {raw}");
        return b;
    }
    public static (long b, List<(long o, long st, long raw)> ents)? LegacyLayout(Mem d)
    {
        if (d.N < 4) return null;
        long n = d.U32(0), bse = 4 + 32 * n;
        if (n == 0 || bse > d.N) return null;
        var ents = new List<(long, long, long)>();
        for (long i = 0; i < n; i++) ents.Add((d.U32(4 + 32 * i + 20), d.U32(4 + 32 * i + 24), d.U32(4 + 32 * i + 28)));
        long at = 0;
        foreach (var (off, size, raw) in ents) { if (off != at || size == 0 || size > raw) return null; at += size; }
        return bse + at == d.N ? (bse, ents) : null;
    }
    public sealed class V1 { public long Base; public List<(long o, long st, long raw, int fr)> Ents; }
    public static V1 V1Layout(Mem d)
    {
        if (d.N < 8 || d.U32(0) != 1) return null;
        long n = d.U32(4), bse = 8 + 37 * n;
        if (n == 0 || bse > d.N) return null;
        var ents = new List<(long, long, long, int)>();
        for (long i = 0; i < n; i++) { long b = 8 + 37 * i; ents.Add(((long)d.U64(b + 20), d.U32(b + 28), d.U32(b + 32), d.U8(b + 36))); }
        long at = 0;
        foreach (var (off, size, raw, fr) in ents) { if (off != at || size == 0 || size > raw || fr > 5) return null; at += size; }
        return bse + at == d.N ? new V1 { Base = bse, Ents = ents } : null;
    }
    public static (string tag, byte[] ctl, byte[] code)? Lslg(byte[] s)
    {
        if (!Py.Starts(s, "LSLG"u8)) return null;
        int k = s.AsSpan().IndexOf(new byte[] { 0x34, 0x12, 0x76, 0x98 });
        if (k < 8 || k + 0x708 > s.Length) return null;
        long nctl = Py.U32(s, k - 4), ncode = Py.U32(s, k + 0x704);
        long c = k - 4 - ncode;
        if (ncode == 0 || c < 4 || Py.U32(s, c - 4) != ncode || k + nctl > s.Length) return null;
        return (Py.Latin1(s.AsSpan(4, 2)), Py.Slice(s, k, k + nctl), Py.Slice(s, c, c + ncode));
    }
}
