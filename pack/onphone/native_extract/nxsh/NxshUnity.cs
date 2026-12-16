// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Unity 资源里的着色器（Python 版 graphics/tools/shbake/unity_res.py 的原生移植）：UnityFS 资源包逐节点解出、序列化文件（v17–40）按类型树通用读 Shader 对象、
//   compressedBlob 按平台 / 分段 LZ4 解开后交出代码块条目。按类型树读出的值沿用 Python 的形态：字节串 byte[]、4 字节原子 long、数组 List<object>、对象 UDict（保持字段顺序）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Linq;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

static class UnityRes
{
    public sealed class Node { public int Level, Flags, Size, Meta; public string Name; public List<Node> Kids = new(); }
    sealed class UDict
    {
        public readonly Dictionary<string, object> D = new();
        public void Set(string k, object v) => D[k] = v;
        public bool TryGet(string k, out object v) => D.TryGetValue(k, out v);
        public object this[string k] => D.TryGetValue(k, out var v) ? v : throw new PyKeyError(k);
    }
    public static bool IsBundle(byte[] head) => Py.Starts(head, "UnityFS\0"u8);
    static (string s, long next) CStr(Mem d, long p)
    {
        long e = d.Find(new byte[] { 0 }, p);
        if (e < 0) throw new PyValueError("字符串没有结尾");
        return (Py.Latin1(d.Span(p, e)), e + 1);
    }
    static byte[] BundleBlock(Mem raw, int method, long size, string kind)
    {
        if (method == 0) return raw.ToArray();
        if (method == 2 || method == 3) return Lz4.Block(raw.All, size);
        if (method != 1) throw new PyValueError($"{kind}压缩方式 {method}（{(method == 4 ? "LZHAM" : "未知")}）");
        if (raw.N < 5) throw new PyValueError($"{kind} LZMA 属性截断");
        int prop = raw[0]; int lc = prop % 9, lp = prop / 9 % 5, pb = prop / 45;
        if (prop >= 225 || lc + lp > 4) throw new PyValueError($"{kind} LZMA 属性不支持");
        long dictionary = raw.U32(1);
        dictionary = Math.Max(4096, Math.Min(dictionary, Math.Max(4096, size)));
        byte[] decoded; bool eof; long used;
        try { decoded = LzmaDec.Raw1(raw.Span(5, raw.N), lc, lp, pb, (uint)dictionary, size + 1, out eof, out used); }
        catch (LzmaError) { throw new PyValueError($"{kind} LZMA 解压失败"); }
        if (decoded.Length != size) throw new PyValueError($"{kind} LZMA 解出长度 {decoded.Length} != 声明原长 {size}");
        if (eof && used < raw.N - 5) throw new PyValueError($"{kind} LZMA 尾随数据");
        return decoded;
    }
    public static IEnumerable<(string name, byte[] data)> IterBundle(Mem d)
    {
        if (!d.Eq(0, "UnityFS\0"u8)) throw new PyValueError("不是 UnityFS");
        uint ver = d.U32BE(8); long p = 12;
        p = CStr(d, p).next; p = CStr(d, p).next;
        d.U64BE(p); long csz = d.U32BE(p + 8), usz = d.U32BE(p + 12); uint flags = d.U32BE(p + 16); p += 20;
        if (ver >= 7) p = (p + 15) & ~15L;
        var bi0 = (flags & 0x80) != 0 ? d.Sub(Math.Max(0, d.N - csz)) : d.Sub(p, p + csz);
        if ((flags & 0x80) == 0) p += csz;
        var bi = Mem.Of(BundleBlock(bi0, (int)(flags & 0x3f), usz, "块信息"));
        long q = 16; long nb = bi.U32BE(q); q += 4; var blocks = new List<(long u, long cc, int fl)>();
        for (long i = 0; i < nb; i++) { blocks.Add((bi.U32BE(q), bi.U32BE(q + 4), bi.U16BE(q + 8))); q += 10; }
        long nn = bi.U32BE(q); q += 4; var nodes = new List<(long off, long sz, string name)>();
        for (long i = 0; i < nn; i++)
        {
            long off = (long)bi.U64BE(q), sz = (long)bi.U64BE(q + 8); bi.U32BE(q + 16); q += 20;
            var (name, nq) = CStr(bi, q); q = nq; nodes.Add((off, sz, name));
        }
        if ((flags & 0x200) != 0) p = (p + 15) & ~15L;
        var starts = new List<long>(); var at = new List<long>(); long u0 = 0;
        foreach (var (u, cc, fl) in blocks) { starts.Add(u0); at.Add(p); u0 += u; p += cc; }
        int lastI = -1; byte[] lastB = Array.Empty<byte>();
        byte[] Block(int i)
        {
            if (lastI != i)
            {
                lastB = Array.Empty<byte>();
                var (u, cc, fl) = blocks[i]; lastI = i; lastB = BundleBlock(d.Sub(at[i], at[i] + cc), fl & 0x3f, u, "数据块");
            }
            return lastB;
        }
        foreach (var (off, sz, name) in nodes)
        {
            if (name.EndsWith(".resS", StringComparison.Ordinal) || name.EndsWith(".resource", StringComparison.Ordinal)) continue;
            var parts = new List<byte[]>(); long pos = off, end = off + sz;
            int lo = 0, hi = starts.Count; while (lo < hi) { int m = (lo + hi) >> 1; if (starts[m] <= off) lo = m + 1; else hi = m; }
            int ix = Math.Max(0, lo - 1);
            while (pos < end && ix < blocks.Count)
            {
                var b = Block(ix); var take = Py.Slice(b, pos - starts[ix], Math.Min(end, starts[ix] + b.Length) - starts[ix]);
                parts.Add(take); pos += take.Length; ix++;
            }
            yield return (name, Py.Cat(parts));
        }
    }

    static long FloorDiv(long a, long b) => a >= 0 ? a / b : -((-a + b - 1) / b);
    sealed class En
    {
        readonly Mem b; readonly bool be; public bool Be => be;
        public En(Mem b, bool be) { this.b = b; this.be = be; }
        public int I32(long o) => be ? (int)b.U32BE(o) : b.I32(o);
        public uint U32(long o) => be ? b.U32BE(o) : b.U32(o);
        public ushort U16(long o) => be ? b.U16BE(o) : b.U16(o);
        public short I16(long o) => (short)U16(o);
        public long I64(long o) => be ? (long)b.U64BE(o) : b.I64(o);
    }
    static long Index0(Mem b, long p)
    {
        long e = b.Find(new byte[] { 0 }, p);
        if (e < 0) throw new PyValueError("subsection not found");
        return e;
    }
    static (List<(long pid, int cid, Node rt, long st, long sz)> objs, bool be) ParseSerialized(Mem b)
    {
        long ver = b.U32BE(8), dof = b.U32BE(12); b.U32BE(0);
        if (ver < 17 || ver > 40) throw new PyValueError($"序列化文件版本 {ver}");
        long p = 20;
        if (ver >= 22) { b.U32BE(20); b.U64BE(24); dof = (long)b.U64BE(32); b.U64BE(40); p = 48; }
        if (!(p <= dof && dof <= b.N)) throw new PyValueError("数据偏移越界");
        bool be = b[16] != 0; var E = new En(b, be);
        p = Index0(b, p) + 1 + 4; int tt = b[p]; p += 1;
        long nt = E.I32(p); p += 4; var types = new List<(int cid, Node root)>();
        if (nt < 0 || nt > FloorDiv(dof - p, 23)) throw new PyValueError("类型表长度不合理");
        for (long t = 0; t < nt; t++)
        {
            int cid = E.I32(p); b.U8(p + 4); E.I16(p + 5); p += 7;
            if (cid == 114) p += 16;
            p += 16; Node root = null;
            if (tt != 0)
            {
                long nn = E.I32(p), sb = E.I32(p + 4); p += 8; long rec = ver >= 19 ? 32 : 24;
                if (nn < 0 || sb < 0 || nn * rec + sb > dof - p) throw new PyValueError("类型树长度不合理");
                var raw = new List<(int lvl, int fl, uint no, int sz, int meta)>();
                for (long i = 0; i < nn; i++)
                {
                    long o = p + i * rec;
                    E.U16(o); int lvl = b.U8(o + 2), fl = b.U8(o + 3); E.U32(o + 4); uint no = E.U32(o + 8); int sz = E.I32(o + 12); E.I32(o + 16); int meta = E.I32(o + 20);
                    raw.Add((lvl, fl, no, sz, meta));
                }
                p += nn * rec;
                var sbuf = b.Sub(p, p + sb); p += sb; var stack = new List<Node>();
                foreach (var (lvl, fl, no, sz, meta) in raw)
                {
                    var n = new Node { Level = lvl, Flags = fl, Size = sz, Meta = meta };
                    if ((no & 0x80000000) != 0) n.Name = "#" + (no & 0x7fffffff).ToString("x");
                    else
                    {
                        long e = no < sbuf.N ? sbuf.Find(new byte[] { 0 }, no) : -1;
                        if (e < 0) throw new PyValueError("subsection not found");
                        n.Name = Py.Latin1(sbuf.Span(no, e));
                    }
                    while (stack.Count > 0 && stack[^1].Level >= lvl) stack.RemoveAt(stack.Count - 1);
                    if (stack.Count > 0) stack[^1].Kids.Add(n); else root = n;
                    stack.Add(n);
                }
                if (ver >= 21)
                {
                    long n2 = E.I32(p); p += 4;
                    if (n2 < 0 || n2 > FloorDiv(dof - p, 4)) throw new PyValueError("类型依赖长度不合理");
                    p += 4 * n2;
                }
            }
            types.Add((cid, root));
        }
        long no2 = E.I32(p); p += 4; var objs = new List<(long, int, Node, long, long)>();
        long recO = ver >= 22 ? 24 : 20;
        if (no2 < 0 || no2 > FloorDiv(dof - p, recO)) throw new PyValueError("对象表长度不合理");
        for (long i = 0; i < no2; i++)
        {
            p = (p + 3) & ~3L;
            long pid = E.I64(p), st, sz; int ti;
            if (ver >= 22) { st = E.I64(p + 8); sz = E.U32(p + 16); ti = E.I32(p + 20); }
            else { st = E.U32(p + 8); sz = E.U32(p + 12); ti = E.I32(p + 16); }
            p += recO;
            if (!(0 <= ti && ti < types.Count)) throw new PyValueError("对象类型索引越界");
            if (st < 0 || st + sz > b.N - dof) throw new PyValueError("对象数据越界");
            objs.Add((pid, types[ti].cid, types[ti].root, dof + st, sz));
        }
        return (objs, be);
    }
    static (object v, long p) ReadObj(Mem b, long p, Node n, En E)
    {
        object v;
        if ((n.Flags & 1) != 0)
        {
            long cnt = E.I32(p); p += 4; var el = n.Kids.Count > 1 ? n.Kids[1] : throw new PyIndexError("list index out of range");
            if (cnt < 0 || cnt > b.N) throw new PyValueError("数组长度不合理");
            if (el.Size == 1 && el.Kids.Count == 0) { v = b.Bytes(p, p + cnt); p += cnt; }
            else if (el.Size == 4 && el.Kids.Count == 0)
            {
                if (p < 0 || p + 4 * cnt > b.N) throw new PyStructError();
                var l = new List<object>((int)cnt); for (long i = 0; i < cnt; i++) l.Add((long)E.U32(p + 4 * i)); v = l; p += 4 * cnt;
            }
            else
            {
                var l = new List<object>();
                for (long i = 0; i < cnt; i++) { var (x, np) = ReadObj(b, p, el, E); l.Add(x); p = np; }
                v = l;
            }
        }
        else if (n.Kids.Count == 0)
        {
            var bytes = b.Bytes(p, p + n.Size); p += n.Size;
            if (n.Size == 4)
            {
                if (bytes.Length != 4) throw new PyStructError("unpack requires a buffer of 4 bytes");
                v = (long)ReadU32(bytes, E);
            }
            else v = bytes;
        }
        else if (n.Kids.Count == 1 && (n.Kids[0].Flags & 1) != 0)
        {
            (v, p) = ReadObj(b, p, n.Kids[0], E);
            if ((n.Kids[0].Meta & 0x4000) != 0) p = (p + 3) & ~3L;
        }
        else
        {
            var d = new UDict();
            foreach (var k in n.Kids) { var (x, np) = ReadObj(b, p, k, E); d.Set(k.Name, x); p = np; }
            v = d;
        }
        if ((n.Meta & 0x4000) != 0) p = (p + 3) & ~3L;
        return (v, p);
    }
    static uint ReadU32(byte[] b, En E) => E.Be ? BinaryPrimitives.ReadUInt32BigEndian(b) : BinaryPrimitives.ReadUInt32LittleEndian(b);

    // Python 值的几种取法
    static int Len(object o) => o switch { byte[] b => b.Length, List<object> l => l.Count, UDict d => d.D.Count, _ => throw new PyError("object has no len()") };
    static object At(object o, long i) => o switch
    {
        byte[] b => i < b.Length ? (long)b[i] : throw new PyIndexError(),
        List<object> l => i < l.Count ? l[(int)i] : throw new PyIndexError(),
        UDict => throw new PyKeyError(i.ToString()),
        _ => throw new PyError("object is not subscriptable"),
    };
    static IEnumerable<object> Iter(object o)
    {
        switch (o)
        {
            case byte[] b: foreach (var x in b) yield return (long)x; break;
            case List<object> l: foreach (var x in l) yield return x; break;
            case UDict d: foreach (var k in d.D.Keys) yield return k; break;
            default: throw new PyError("object is not iterable");
        }
    }
    static bool Truthy(object o) => o switch { null => false, long v => v != 0, byte[] b => b.Length > 0, List<object> l => l.Count > 0, UDict d => d.D.Count > 0, _ => true };
    static long AsInt(object o) => o is long v ? v : throw new PyError("integer required");
    static string PyStr(object o) => o switch { long v => v.ToString(), byte[] b => "b'" + Py.Latin1(b) + "'", _ => o?.ToString() ?? "None" };

    public static IEnumerable<(long pid, string plat, int si, int i, byte[] ent)> ShaderEntries(Mem b, Node[] tt, Counter stat)
    {
        List<(long pid, int cid, Node rt, long st, long sz)> objs; bool be;
        try { (objs, be) = ParseSerialized(b); }
        catch (PyValueError e)
        {
            if (e.Message.StartsWith("序列化文件版本 ", StringComparison.Ordinal)) stat.Add(e.Message);
            throw;
        }
        var E = new En(b, be);
        foreach (var (pid, cid, rt0, st, sz) in objs)
        {
            if (cid != 48) continue;
            var rt = rt0;
            if (rt == null) { rt = tt[0]; stat.Add("Unity Shader 借类型树"); }
            else if (tt[0] == null) tt[0] = rt;
            if (rt == null) { stat.Add("Unity Shader 没有类型树可用（跳过）"); continue; }
            object v0;
            try
            {
                var (v1, p) = ReadObj(b, st, rt, E);
                if (p != st + sz) throw new PyValueError("按类型树没读到对象尾");
                v0 = v1;
            }
            catch (Exception) { stat.Add("Unity Shader 读失败"); continue; }
            stat.Add("Unity Shader");
            var v = v0 as UDict ?? throw new PyError("object has no attribute 'get'");
            bool flat = v.TryGet("offsets", out var offs0) && Truthy(offs0) && At(offs0, 0) is long;
            if (flat)
                foreach (var key in new[] { "offsets", "compressedLengths", "decompressedLengths" })
                    v.Set(key, Iter(v[key]).Select(x => (object)new List<object> { x }).ToList());
            int np = v.TryGet("platforms", out var plats) ? Len(plats) : 0;
            for (int pi = 0; pi < np; pi++)
            {
                int si = 0;
                foreach (var offO in Iter(At(v["offsets"], pi)).ToList())
                {
                    int sIdx = si++;
                    byte[] blob;
                    try
                    {
                        long off = AsInt(offO);
                        var cb = v["compressedBlob"] as byte[] ?? throw new PyError("compressedBlob 不是字节串");
                        long cl = AsInt(At(At(v["compressedLengths"], pi), sIdx)), dl = AsInt(At(At(v["decompressedLengths"], pi), sIdx));
                        blob = Lz4.Block(Py.Slice(cb, off, off + cl), dl);
                    }
                    catch (Exception) { stat.Add("Unity 代码块解压失败"); continue; }
                    long n = Py.U32(blob, 0);
                    long rec = flat ? 8 : 12;
                    if (4 + rec * n > blob.Length) { stat.Add("Unity 代码块条目表不认识"); continue; }
                    for (long i = 0; i < n; i++)
                    {
                        long o = Py.U32(blob, 4 + rec * i), l = Py.U32(blob, 4 + rec * i + 4);
                        if (o + l <= blob.Length) yield return (pid, PyStr(At(plats, pi)), sIdx, (int)i, Py.Slice(blob, o, o + l));
                    }
                }
            }
        }
    }
}
