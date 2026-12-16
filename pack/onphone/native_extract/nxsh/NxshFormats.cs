// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 抽取用到的各种容器格式（Python 版 graphics/tools/nxfmt.py、shbake/pkz.py、telltale.py、volition_vpp.py、idtech_idcl.py、kitpak.py、hgpak.py、
//   re_pak.py、casc_flat.py、nso_zstd.py、trpfs.py、translator/mdb1.py 的原生移植）：认法、越界检查、报错类别逐条对应，字段说明见各 Python 文件。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;


// ---------------- SARC（nxfmt.sarc_members） ----------------
static class Sarc
{
    /// 成员是 data 的子视图（不复制）
    public static List<(string name, Mem data)> Members(Mem data)
    {
        if (data.N < 0x14 || !data.Eq(0, "SARC"u8)) throw new PyValueError("不是 SARC");
        bool be;
        var bom = data.Span(6, 8);
        if (bom[0] == 0xFF && bom[1] == 0xFE) be = false; else if (bom[0] == 0xFE && bom[1] == 0xFF) be = true; else throw new PyValueError("SARC 字节序标记无法识别");
        uint R32(long o) => be ? data.U32BE(o) : data.U32(o);
        ushort R16(long o) => be ? data.U16BE(o) : data.U16(o);
        long hs = R16(4), doff = R32(12);
        if (hs < 0x14 || hs + 12 > data.N || !data.Eq(hs, "SFAT"u8)) throw new PyValueError("SARC 的 SFAT 头不对");
        long count = R16(hs + 6), nodes = hs + 0x0C, sfnt = nodes + 16 * count;
        if (sfnt + 8 > data.N || !data.Eq(sfnt, "SFNT"u8)) throw new PyValueError("SARC 的 SFNT 头不对");
        if (doff > data.N) throw new PyValueError("SARC 数据区越界");
        long names = sfnt + 8; var r = new List<(string, Mem)>();
        for (long i = 0; i < count; i++)
        {
            long at = nodes + 16 * i;
            uint attr = R32(at + 4), start = R32(at + 8), end = R32(at + 12);
            if (end < start || doff + end > data.N) throw new PyValueError("SARC 节点越界");
            string name;
            if ((attr >> 24) != 0)
            {
                long off = (attr & 0xFFFFFF) * 4L;
                if (names + off > data.N) throw new PyValueError("SARC 名字越界");
                var raw = data.Span(names + off, doff); int z = raw.IndexOf((byte)0); if (z >= 0) raw = raw.Slice(0, z);
                name = Py.Utf8Replace.GetString(raw);
            }
            else name = "#" + i;
            r.Add((name, data.Sub(doff + start, doff + end)));
        }
        return r;
    }
}

// ---------------- PKZ / DAT（pkz.py） ----------------
static class Pkz
{
    public sealed class FormatError : PyValueError { public FormatError(string m) : base(m) { } }
    public sealed record Member(string Name, string Compression, long Size, long Offset, long Stored);
    const long MAX_MEMBER = 512L << 20, MAX_ENTRIES = 1_000_000;
    public static string StageOf(ReadOnlySpan<byte> m)
    {
        if (m.Length < 4 || m[1] != (byte)'S' || m[2] != (byte)'O' || m[3] != 0) return null;
        return m[0] switch { (byte)'V' => "vs", (byte)'H' => "hs", (byte)'D' => "ds", (byte)'G' => "gs", (byte)'P' => "ps", (byte)'C' => "cs", _ => null };
    }
    static void Bounds(long len, long offset, long size, string label) { if (offset < 0 || size < 0 || offset > len || size > len - offset) throw new FormatError($"{label} 越界"); }
    static Mem SpanM(Mem d, long offset, long size, string label) { Bounds(d.N, offset, size, label); return d.Sub(offset, offset + size); }
    static uint[] Words(Mem d, long offset, int count, string label) { var s = SpanM(d, offset, count * 4L, label); var r = new uint[count]; for (int i = 0; i < count; i++) r[i] = s.U32(i * 4); return r; }
    static string Str(Mem d, long offset, string label)
    {
        if (!(0 <= offset && offset < d.N)) throw new FormatError($"{label} 偏移越界");
        long end = d.Find(new byte[] { 0 }, offset);
        if (end < 0) throw new FormatError($"{label} 未终止");
        string v;
        try { v = Py.Utf8Strict.GetString(d.Span(offset, end)); }
        catch (DecoderFallbackException) { throw new FormatError($"{label} 不是 UTF-8"); }
        if (v.Length == 0 || v.IndexOfAny(new[] { '\t', '\r', '\n' }) >= 0) throw new FormatError($"{label} 为空或含表格控制字符");
        return v;
    }
    public static List<Member> IndexEntries(Mem data)
    {
        if (!SpanM(data, 0, 4, "PKZ 魔数").All.SequenceEqual("pkzl"u8)) throw new FormatError("不是 PKZ");
        SpanM(data, 0, 32, "PKZ 头");
        if (data.U64(8) != (ulong)data.N) throw new FormatError("PKZ 文件长度不符");
        var w = Words(data, 16, 3, "PKZ 索引头"); long count = w[0], table = w[1], namesSize = w[2];
        if (count > MAX_ENTRIES || table < 32 || namesSize > 64 << 20) throw new FormatError("PKZ 索引大小或偏移不支持");
        Bounds(data.N, table, count * 32, "PKZ 索引");
        long namesAt = table + count * 32;
        var names = SpanM(data, namesAt, namesSize, "PKZ 字符串表");
        var result = new List<Member>();
        for (long i = 0; i < count; i++)
        {
            long b = table + i * 32;
            uint no = data.U32(b), mo = data.U32(b + 4); ulong size = data.U64(b + 8), offset = data.U64(b + 16), stored = data.U64(b + 24);
            var name = Str(names, no, "PKZ 成员名"); var method = Str(names, mo, "PKZ 压缩方式");
            if (size > MAX_MEMBER || stored > MAX_MEMBER) throw new FormatError($"PKZ 成员 {i} 超过 {MAX_MEMBER} 字节上限");
            if (offset > long.MaxValue) throw new FormatError("PKZ 成员 越界");
            Bounds(data.N, (long)offset, (long)stored, "PKZ 成员");
            if ((long)offset < namesAt + namesSize) throw new FormatError("PKZ 成员与索引重叠");
            if (method == "None" && size != stored) throw new FormatError("PKZ 未压缩成员长度不符");
            result.Add(new Member(name, method, (long)size, (long)offset, (long)stored));
        }
        return result;
    }
    public static bool IsOodle(string m) => m.StartsWith("Oodle", StringComparison.Ordinal);
    public static List<Member> Entries(Mem data, bool oodle)
    {
        var r = IndexEntries(data);
        foreach (var m in r) if (m.Compression != "None" && m.Compression != "ZStandard" && !(oodle && IsOodle(m.Compression))) throw new FormatError($"PKZ 不支持压缩方式 {m.Compression}");
        return r;
    }
    public static byte[] Read(Mem data, Member m, Func<byte[], long, byte[]> dec, Func<byte[], long, byte[]> oodle)
    {
        if (m.Compression != "None" && m.Compression != "ZStandard" && !IsOodle(m.Compression)) throw new FormatError($"PKZ 不支持压缩方式 {m.Compression}");
        var payload = SpanM(data, m.Offset, m.Stored, "PKZ 成员").ToArray();
        if (m.Compression == "ZStandard")
        {
            try { payload = dec(payload, m.Size); }
            catch (Exception e) { throw new FormatError($"PKZ ZStandard 解码失败：{e.Message}"); }
        }
        else if (IsOodle(m.Compression))
        {
            if (oodle == null) throw new FormatError($"PKZ 成员 {m.Name} 是 {m.Compression}，需要游戏自带解码器（宿主工具模式：设 DM_OODLE_HOST 与 DM_OODLE_MODULES）");
            try { payload = oodle(payload, m.Size); }
            catch (Exception e) { throw new FormatError($"PKZ {m.Compression} 解码失败（{m.Name}）：{e.Message}"); }
        }
        if (payload.Length != m.Size) throw new FormatError("PKZ 解压后长度与索引不符");
        return payload;
    }
    public static List<(int i, string name, long offset, long size)> DatEntries(Mem data)
    {
        if (!SpanM(data, 0, 4, "DAT 魔数").All.SequenceEqual("DAT\0"u8)) throw new FormatError("不是 DAT");
        SpanM(data, 0, 32, "DAT 头");
        var w = Words(data, 4, 5, "DAT 索引头"); long count = w[0], offsetsAt = w[1], extAt = w[2], namesAt = w[3], sizesAt = w[4];
        if (count > MAX_ENTRIES) throw new FormatError("DAT 条目数过大");
        var result = new List<(int, string, long, long)>();
        if (count == 0) return result;
        if (Math.Min(Math.Min(offsetsAt, extAt), Math.Min(namesAt, sizesAt)) < 32) throw new FormatError("DAT 索引与文件头重叠");
        var offsets = Words(data, offsetsAt, (int)count, "DAT 偏移表"); var sizes = Words(data, sizesAt, (int)count, "DAT 长度表");
        var exts = SpanM(data, extAt, count * 4, "DAT 扩展名表");
        long stride = Words(data, namesAt, 1, "DAT 名字宽度")[0];
        if (!(0 < stride && stride <= 4096) || count * stride > 64 << 20) throw new FormatError("DAT 名字表过大或宽度无效");
        var names = SpanM(data, namesAt + 4, count * stride, "DAT 名字表");
        long metaEnd = Math.Max(Math.Max(offsetsAt + count * 4, extAt + count * 4), Math.Max(namesAt + 4 + count * stride, sizesAt + count * 4));
        for (int i = 0; i < count; i++)
        {
            long offset = offsets[i], size = sizes[i];
            var name = Str(names.Sub(i * stride, (i + 1) * stride), 0, "DAT 成员名");
            var ext = Str(exts.Sub(i * 4, (i + 1) * 4), 0, "DAT 扩展名");
            if (!PyLower(name).EndsWith("." + PyLower(ext), StringComparison.Ordinal)) throw new FormatError("DAT 名字与扩展名不符");
            if (size > MAX_MEMBER || (size != 0 && offset < metaEnd)) throw new FormatError("DAT 成员过大或与索引重叠");
            Bounds(data.N, offset, size, "DAT 成员");
            result.Add((i, name, offset, size));
        }
        return result;
    }
    static string PyLower(string s) => s.ToLowerInvariant();
    static readonly byte[] CTLM = { 0x34, 0x12, 0x76, 0x98 }, H8 = { 0x78, 0x56, 0x34, 0x12 }, H9 = { 0x79, 0x56, 0x34, 0x12 };
    public static (string stage, byte[] ctl, byte[] code) Shader(Mem data)
    {
        var stage = StageOf(data.Span(0, 4));
        if (stage == null) throw new FormatError("未知着色器包装");
        var w = Words(data, 4, 5, "着色器包装"); long cn = w[1], co = w[2], dn = w[3], dof = w[4];
        if (co != 24 || dof != co + cn || dof + dn != data.N) throw new FormatError("着色器包装的分段偏移或长度不符");
        var ctlM = SpanM(data, co, cn, "控制段"); var codeM = SpanM(data, dof, dn, "机器码");
        if (cn < 0x708 || !Py.Starts(ctlM.All, CTLM)) throw new FormatError("NVN 控制段无效或过短");
        if (Words(ctlM, 0x20, 1, "控制段长度")[0] != cn) throw new FormatError("NVN 控制段自报长度不符");
        var cw = Words(ctlM, 0x700, 2, "代码与常量长度");
        if (cw[1] != dn || cw[0] > dn) throw new FormatError("NVN 机器码或常量范围不符");
        if (stage == "cs")
        {
            var local = Words(ctlM, 0x748, 3, "计算线程组"); Words(ctlM, 0x754, 1, "计算共享内存");
            if (local[0] == 0 || local[1] == 0 || local[2] == 0 || Py.Starts(codeM.All, H8)) throw new FormatError("计算着色器线程组为 0 或带图形代码头");
            if (Py.Starts(codeM.All, H9) && (dn <= 0x100 || codeM.Span(0x30, 0x100).IndexOfAnyExcept((byte)0) >= 0)) throw new FormatError("计算着色器带 0x12345679 头，但 +0x30..+0x100 不全为零（指令起点不在 +0x100）");
        }
        else
        {
            if (dn < 0x80 || !Py.Starts(codeM.All, H8)) throw new FormatError("图形着色器缺少代码头或 SPH");
            uint ty = Words(codeM, 0x30, 1, "SPH")[0] >> 10 & 15;
            bool ok = stage switch { "vs" => ty == 0 || ty == 1, "hs" => ty == 2, "ds" => ty == 3, "gs" => ty == 4, _ => ty == 5 };
            if (!ok) throw new FormatError("包装阶段与 SPH 不符");
        }
        return (stage, ctlM.ToArray(), codeM.ToArray());
    }
}

// ---------------- 厂商归档（telltale / volition_vpp / idtech_idcl / kitpak / hgpak） ----------------
static class Vendor
{
    static readonly byte[][] TT = { "NCTT"u8.ToArray(), "ZCTT"u8.ToArray(), "ECTT"u8.ToArray(), "4ATT"u8.ToArray() };
    const uint VPP_MAGIC = 0x51890ACE;
    public static string Recognize(Mem d)
    {
        foreach (var m in TT) if (d.Eq(0, m)) return "telltale";
        if (d.N >= 0x28 && d.U32(0) == VPP_MAGIC && d.U32(4) == 10) return "volition_vpp";
        if (d.N >= 8 && d.Eq(0, "IDCL"u8) && d.U32(4) == 12) return "idtech_idcl";
        return null;
    }
    /// 认出的归档 → 成员（目录先整个核完、越界就抛；内容逐个解）；加密 / 不支持返回 null
    public static IEnumerable<(string, byte[])> Members(string name, Mem d, Func<byte[], long, byte[]> oodle) => name switch
    {
        "telltale" => TelltaleMembers(d),
        "volition_vpp" => VppMembers(d),
        _ => IdclMembers(d, oodle),
    };

    // telltale
    static byte[] Unshell(Mem d)
    {
        if (d.Eq(0, "NCTT"u8))
        {
            ulong n = d.U64(4);
            if (12 + (decimal)n > d.N) throw new PyValueError($"NCTT 内层长 {n} 超出文件 {d.N}");
            return d.Bytes(12, 12 + (long)n);
        }
        if (d.Eq(0, "ZCTT"u8))
        {
            uint bs = d.U32(4), n = d.U32(8);
            if (!(0 < bs && bs <= 1 << 24) || 12 + 8 * ((long)n + 1) > d.N) throw new PyValueError($"ZCTT 块表越界（块长 {bs}，块数 {n}）");
            var b = new ulong[n + 1]; for (long i = 0; i <= n; i++) b[i] = d.U64(12 + 8 * i);
            bool bad = b[0] != (ulong)(12 + 8 * ((long)n + 1)) || b[n] > (ulong)d.N; for (long i = 0; i < n && !bad; i++) if (b[i] > b[i + 1]) bad = true;
            if (bad) throw new PyValueError("ZCTT 块边界不自洽");
            var outl = new List<byte[]>();
            for (long i = 0; i < n; i++)
            {
                var o = Inflater.DecompressObj(d.Span((long)b[i], (long)b[i + 1]), Inflater.Raw);
                if ((i < n - 1 && o.Length != bs) || o.Length > bs) throw new PyValueError($"ZCTT 第 {i} 块解出 {o.Length} 字节（块长 {bs}）");
                outl.Add(o);
            }
            return Py.Cat(outl);
        }
        if (d.Eq(0, "ECTT"u8)) return null;
        throw new PyValueError("不是 Telltale 外壳");
    }
    static IEnumerable<(string, byte[])> TelltaleMembers(Mem d)
    {
        if (d.Eq(0, "4ATT"u8)) return Tta4(d);
        var inner = Unshell(d);
        return inner == null ? null : new[] { ("", inner) };
    }
    static IEnumerable<(string, byte[])> Tta4(Mem a)
    {
        uint S = a.U32(4), n = a.U32(8);
        long names = 12 + 28L * n, data = names + S; var ents = new List<(string, long, long)>();
        if (data > a.N) throw new PyValueError($"4ATT 目录越界（{n} 个文件，名字区 {S}）");
        for (long i = 0; i < n; i++)
        {
            long b = 12 + 28 * i; ulong off = a.U64(b + 8); uint sz = a.U32(b + 16); ushort blk = a.U16(b + 24), no = a.U16(b + 26);
            long p = names + blk * 0x10000L + no; long e = a.Find(new byte[] { 0 }, p, data);
            if (!(names <= p && p < data) || e < 0 || data + (decimal)off + sz > a.N) throw new PyValueError($"4ATT 第 {i} 个文件越界");
            ents.Add((Py.Latin1(a.Span(p, e)), data + (long)off, sz));
        }
        return Lazy(ents, a);
        static IEnumerable<(string, byte[])> Lazy(List<(string, long, long)> ents, Mem a) { foreach (var (nm, o, sz) in ents) yield return (nm, a.Bytes(o, o + sz)); }
    }

    // volition
    static byte[] VppInflate(ReadOnlySpan<byte> b, long n)
    {
        var o = Inflater.DecompressObj(b, Inflater.Zlib, n);
        if (o.Length != n) throw new PyValueError($"zlib 解出 {o.Length} 字节，要 {n}");
        return o;
    }
    static IEnumerable<(string, byte[])> VppMembers(Mem d)
    {
        var h = new uint[10]; for (int i = 0; i < 10; i++) h[i] = d.U32(4 * i);
        uint mg = h[0], ver = h[1], fs = h[3], fl = h[4], n = h[5], ds = h[6], fns = h[7], usz = h[8], csz = h[9];
        if (mg != VPP_MAGIC || ver != 10) throw new PyValueError("不是 VPP v10");
        if (ds != 24L * n || fs != d.N) throw new PyValueError($"VPP 目录长 {ds}（{n} 条）或文件长 {fs}（实际 {d.N}）不符");
        long names = 0x28 + (long)ds, data = names + fns; bool whole = (fl & 3) == 3; var ents = new List<(string nm, long so, long ul, long cl, bool packed)>();
        if (data + ((fl & 1) != 0 ? csz : usz) > d.N) throw new PyValueError("VPP 数据区越界");
        for (long i = 0; i < n; i++)
        {
            long b = 0x28 + 24 * i; uint no = d.U32(b), so = d.U32(b + 8), ul = d.U32(b + 12), cl = d.U32(b + 16); d.U16(b + 22);
            long e = no < fns ? d.Find(new byte[] { 0 }, names + no, data) : -1;
            if (e < 0) throw new PyValueError($"VPP 第 {i} 条名字越界");
            bool packed = (fl & 1) != 0 && !whole && cl != 0xffffffff;
            if (whole ? (so + (long)ul > usz) : (data + so + (packed ? (long)cl : ul) > d.N)) throw new PyValueError($"VPP 第 {i} 条越界");
            ents.Add((Py.Latin1(d.Span(names + no, e)), so, ul, cl, packed));
        }
        return Gen(d, ents, whole, data, csz);
        static IEnumerable<(string, byte[])> Gen(Mem d, List<(string nm, long so, long ul, long cl, bool packed)> ents, bool whole, long data, long csz)
        {
            if (whole)
            {
                long tot = 0; foreach (var e in ents) tot += e.ul;
                var blob = VppInflate(d.Span(data, data + csz), tot); long pos = 0;
                foreach (var e in ents.OrderBy(x => x.so)) { yield return (e.nm, Py.Slice(blob, pos, pos + e.ul)); pos += e.ul; }
                yield break;
            }
            foreach (var e in ents)
            {
                if (e.packed) yield return (e.nm, VppInflate(d.Span(data + e.so, data + e.so + e.cl), e.ul));
                else yield return (e.nm, d.Bytes(data + e.so, data + e.so + e.ul));
            }
        }
    }

    // id Tech
    static IEnumerable<(string, byte[])> IdclMembers(Mem d, Func<byte[], long, byte[]> oodle)
    {
        uint n = d.U32(0x20), ndi = d.U32(0x28), nsi = d.U32(0x2c);
        ulong oStr = d.U64(0x40), oEnt = d.U64(0x50), oDi = d.U64(0x60);
        if ((decimal)oStr + 8 > d.N || (decimal)oEnt + 144m * n > d.N) throw new PyValueError("IDCL 条目表 / 字符串表越界");
        ulong ns = d.U64((long)oStr); decimal baseD = (decimal)oStr + 8 + 8m * ns, siAtD = (decimal)oDi + 4m * ndi;
        if (baseD > d.N || siAtD + 8m * nsi > d.N) throw new PyValueError("IDCL 字符串索引越界");
        long bse = (long)baseD, siAt = (long)siAtD;
        var offs = new ulong[ns]; for (long i = 0; i < (long)ns; i++) offs[i] = d.U64((long)oStr + 8 + 8 * i);
        var si = new ulong[nsi]; for (long i = 0; i < nsi; i++) si[i] = d.U64(siAt + 8 * i);
        string S(ulong k)
        {
            if (k + 1 > nsi || si[k] >= ns) throw new PyValueError($"IDCL 字符串号 {k} 越界");
            long a = bse + (long)offs[si[k]]; long e = d.Find(new byte[] { 0 }, a);
            if (e < 0) throw new PyValueError("IDCL 字符串没有结尾");
            return Py.Latin1(d.Span(a, e));
        }
        var want = new List<(string nm, long off, long csz, long usz, int how)>();
        for (long i = 0; i < n; i++)
        {
            long e = (long)oEnt + 0x90 * i; ulong k = d.U64(e + 0x20);
            ulong off = d.U64(e + 0x38), csz = d.U64(e + 0x40), usz = d.U64(e + 0x48); int how = d[e + 0x70];
            if ((decimal)off + csz > d.N) throw new PyValueError($"IDCL 第 {i} 条数据越界");
            string ty = S(k), nm = S(k + 1);
            if (ty == "renderProgResource") want.Add((nm, (long)off, (long)csz, (long)usz, how));
        }
        return Gen(d, want, oodle);
        static IEnumerable<(string, byte[])> Gen(Mem d, List<(string nm, long off, long csz, long usz, int how)> want, Func<byte[], long, byte[]> oodle)
        {
            foreach (var (nm, off, csz, usz, how) in want)
            {
                var raw = d.Bytes(off, off + csz);
                if (how == 0 && csz == usz) yield return (nm, raw);
                else if (how == 2)
                {
                    var o = oodle(raw, usz);
                    if (o == null || o.Length != usz) throw new PyValueError($"IDCL {nm} Oodle 解出长度不符");
                    yield return (nm, o);
                }
                else throw new PyValueError($"IDCL {nm} 压缩方式 {how} 不认识");
            }
        }
    }

    // kitpak / hgpak：带索引 / 分卷，按条目切任务
    public static (List<(string p, object part)> jobs, HashSet<string> taken) Jobs(string mod, List<string> files, Dictionary<string, byte[]> heads)
        => mod == "kitpak" ? Kitpak.Jobs(files, heads) : Hgpak.Jobs(files, heads, NxshExtract.Oodle);
    public static IEnumerable<(string, byte[])> JobMembers(string mod, string p, object part, Func<byte[], long, byte[]> oodle)
        => mod == "kitpak" ? Kitpak.Members(p, (List<Kitpak.Ent>)part) : Hgpak.Members(p, (List<(string, long, long)>)part, oodle);
}

static class Kitpak
{
    public sealed record Ent(ulong H, int V, long Off, long Csz, long Usz, byte[] Sha);
    const int BLOCK = 0x10000;
    static List<Ent> KitEntries(string path)
    {
        var d = RomfsList.ReadFile(path);
        if (!Py.Starts(d, "kit!"u8)) return null;
        uint ver = Py.U32(d, 4), table = Py.U32(d, 16), n = Py.U32(d, 24), vols = Py.U32(d, 28);
        if (ver != 1 || table % 8 != 0) throw new PyValueError($"kit! version {ver}, hash table {Hx(table)} bytes: only version 1 with 8-byte slots is known");
        long at = 0x21 + (long)table;
        if (at + 56L * n + 4 != d.Length || !d.AsSpan(d.Length - 4).SequenceEqual("!tik"u8)) throw new PyValueError($"kit! with {n} entries does not end at {Hx(at + 56L * n + 4)} with !tik (the file is {Hx(d.Length)} bytes)");
        var r = new List<Ent>();
        for (long i = 0; i < n; i++)
        {
            long b = at + 56 * i; ulong h = Py.U64(d, b), loc = Py.U64(d, b + 8), csz = Py.U64(d, b + 16), usz = Py.U64(d, b + 24);
            var sha = d.AsSpan((int)b + 32, 20).ToArray();
            if ((loc & 0xffff) >= vols) throw new PyValueError($"kit! entry {h:x16} is in volume {loc & 0xffff} of {vols}");
            r.Add(new Ent(h, (int)(loc & 0xffff), (long)(loc >> 16), (long)csz, (long)usz, sha));
        }
        return r;
    }
    static string Hx(long v) => "0x" + v.ToString("x");
    static byte[] KitData(byte[] raw, long usz)
    {
        if (raw.Length == usz) return raw;
        var o = new List<byte>(); var outb = new MemoryStream(); long p = 0;
        while (outb.Length < usz && p + 4 <= raw.Length)
        {
            long c = Py.U32(raw, p); p += 4;
            var cur = outb.ToArray(); var dict = cur.AsSpan(Math.Max(0, cur.Length - BLOCK));
            var blk = Lz4.Block(Py.Slice(raw, p, p + c), Math.Min(BLOCK, usz - outb.Length), dict);
            outb.Write(blk); p += c;
        }
        if (p != raw.Length || outb.Length != usz) throw new PyValueError($"the LZ4 blocks end at {Hx(p)} of {Hx(raw.Length)} stored bytes with {Hx(outb.Length)} of {Hx(usz)} bytes");
        return outb.ToArray();
    }
    public static (List<(string, object)>, HashSet<string>) Jobs(List<string> files, Dictionary<string, byte[]> heads, int parts = 64)
    {
        var outl = new List<(string, object)>(); var taken = new HashSet<string>();
        foreach (var p in files)
        {
            byte[] h = heads != null && heads.TryGetValue(p, out var hh) ? hh : null;
            if (h == null) using (var f = RomfsList.OpenFile(p)) h = f.Read(4);
            if (!Py.Starts(h, "kit!"u8)) continue;
            var seen = new HashSet<string>(); var uniq = new List<Ent>();
            foreach (var e in KitEntries(p)) if (seen.Add(Convert.ToHexString(e.Sha))) uniq.Add(e);
            taken.Add(p); foreach (var v in uniq.Select(e => e.V).Distinct()) taken.Add($"{p}.{v}");
            double step = uniq.Sum(e => (double)e.Csz) / parts; var cur = new List<Ent>(); double size = 0;
            foreach (var e in uniq.OrderBy(e => e.V).ThenBy(e => e.Off))
            {
                cur.Add(e); size += e.Csz;
                if (size >= step) { outl.Add((p, cur)); cur = new List<Ent>(); size = 0; }
            }
            if (cur.Count > 0) outl.Add((p, cur));
        }
        return (outl, taken);
    }
    public static IEnumerable<(string, byte[])> Members(string path, List<Ent> ents)
    {
        var vols = new Dictionary<int, RomFile>();
        try
        {
            foreach (var e in ents)
            {
                if (!vols.TryGetValue(e.V, out var f)) vols[e.V] = f = RomfsList.OpenFile($"{path}.{e.V}");
                f.Seek(e.Off); var d = KitData(f.Read(e.Csz), e.Usz);
                if (!SHA1.HashData(d).AsSpan().SequenceEqual(e.Sha)) throw new PyValueError($"entry {e.H:x16}: its data does not match its SHA-1");
                yield return ($"{e.H:x16}", d);
            }
        }
        finally { foreach (var f in vols.Values) f.Dispose(); }
    }
}

static class Hgpak
{
    static readonly byte[] MAGIC = "HGPAK\0\0\0"u8.ToArray(), CTL = { 0x34, 0x12, 0x76, 0x98 };
    const long CHUNK = 0x20000;
    sealed class Hdr { public long N, Comp, D; public List<(byte[] h, long o, long s)> Files; public ulong[] Csz; public long[] Starts; }
    static string Hx(long v) => "0x" + v.ToString("x");
    static Hdr Header(Mem d)
    {
        if (!d.Eq(0, MAGIC)) return null;
        ulong ver = d.U64(8), n = d.U64(16), c = d.U64(24), comp = d.U64(32), D = d.U64(40);
        if (ver != 2 || comp > 1) throw new PyValueError($"HGPAK version {ver}, compressed {comp}: only version 2 is known");
        if (0x30 + 32m * n + 8m * c > d.N) throw new PyValueError($"HGPAK tables of {n} files and {c} chunks run past the file ({Hx(d.N)} bytes)");
        var files = new List<(byte[], long, long)>();
        for (long i = 0; i < (long)n; i++) { long b = 0x30 + 32 * i; files.Add((d.Bytes(b, b + 16), (long)d.U64(b + 16), (long)d.U64(b + 24))); }
        if (comp == 0)
        {
            if (files.Any(f => f.Item2 + f.Item3 > d.N)) throw new PyValueError("HGPAK not compressed, but a file runs past its end");
            return new Hdr { N = (long)n, Comp = 0, D = (long)D, Files = files, Csz = Array.Empty<ulong>(), Starts = Array.Empty<long>() };
        }
        var csz = new ulong[c]; for (long i = 0; i < (long)c; i++) csz[i] = d.U64(0x30 + 32 * (long)n + 8 * i);
        long tend = 0x30 + 32 * (long)n + 8 * (long)c;
        if (((tend + 15) & ~15L) != (long)D) throw new PyValueError($"HGPAK tables end at {Hx(tend)}, the data starts at {Hx((long)D)}");
        var starts = new long[c]; long p = (long)D;
        for (long i = 0; i < (long)c; i++) { starts[i] = p; p = (p + (long)csz[i] + 15) & ~15L; }
        if (c > 0 && starts[c - 1] + (long)csz[c - 1] > d.N) throw new PyValueError($"HGPAK chunks run to {Hx(starts[c - 1] + (long)csz[c - 1])}, past the file ({Hx(d.N)} bytes)");
        if (files.Any(f => f.Item2 + f.Item3 > (long)D + CHUNK * (long)c)) throw new PyValueError($"HGPAK files reach past its {c} chunks");
        return new Hdr { N = (long)n, Comp = 1, D = (long)D, Files = files, Csz = csz, Starts = starts };
    }
    sealed class Reader
    {
        readonly Mem d; readonly Hdr h; readonly Func<byte[], long, byte[]> oodle; long ck = -1; byte[] cb; readonly long total;
        public Reader(Mem d, Func<byte[], long, byte[]> oodle) { this.d = d; h = Header(d); this.oodle = oodle; total = h.Files.Count == 0 ? 0 : h.Files.Max(f => f.o + f.s); }
        byte[] Chunk(long k)
        {
            if (ck != k)
            {
                long st = h.Starts[k], s = (long)h.Csz[k];
                long n = Math.Min(CHUNK, total - h.D - CHUNK * k);
                var raw = d.Bytes(st, st + s); byte[] o;
                if (s == n || s == CHUNK) o = raw;
                else
                {
                    try { o = oodle(raw, n); }
                    catch (PyValueError) { if (n == CHUNK) throw; o = oodle(raw, CHUNK); }
                    if (o.Length < n) throw new PyValueError($"HGPAK chunk {k}: {o.Length} of {n} bytes");
                }
                ck = k; cb = o;
            }
            return cb;
        }
        public byte[] Read(long off, long size)
        {
            if (h.Comp == 0) return d.Bytes(off, off + size);
            long D = h.D; var outl = new List<byte[]>();
            if (off < D) { var b0 = d.Bytes(off, Math.Min(D, off + size)); outl.Add(b0); size -= b0.Length; off += b0.Length; }
            while (size > 0)
            {
                long k = (off - D) / CHUNK, o = (off - D) % CHUNK; var b = Py.Slice(Chunk(k), o, o + size);
                if (b.Length == 0) throw new PyValueError($"HGPAK chunk {k} ends before {Hx(off)}");
                outl.Add(b); off += b.Length; size -= b.Length;
            }
            return Py.Cat(outl);
        }
        public List<(string, long, long)> Files()
        {
            var fs = h.Files; if (fs.Count == 0) return new List<(string, long, long)>();
            var all = Read(fs[0].o, fs[0].s); var names = new List<string>();
            int st = 0;
            for (int i = 0; i <= all.Length; i++)
                if (i == all.Length || all[i] == (byte)'\n')
                {
                    var x = all.AsSpan(st, i - st); int a = 0, e = x.Length;
                    while (a < e && (x[a] == '\r' || x[a] == 0)) a++; while (e > a && (x[e - 1] == '\r' || x[e - 1] == 0)) e--;
                    if (e > a) names.Add(Py.Utf8Replace.GetString(x.Slice(a, e - a)));
                    st = i + 1;
                }
            if (names.Count != fs.Count - 1) names = fs.Skip(1).Select(f => Convert.ToHexStringLower(f.h)).ToList();
            var r = new List<(string, long, long)>(); for (int i = 0; i < names.Count && i + 1 < fs.Count; i++) r.Add((names[i], fs[i + 1].o, fs[i + 1].s));
            return r;
        }
    }
    public static (byte[] ctl, byte[] code)? Shader(byte[] b)
    {
        if (b.Length < 0x40) return null;
        ulong co0 = Py.U64(b, 0), go0 = Py.U64(b, 8);
        decimal co = (decimal)co0 + 0x20, go = (decimal)go0 + 0x20;
        if (co + 0x708 > b.Length || !b.AsSpan((int)co, 4).SequenceEqual(CTL)) return null;
        long c = (long)co; uint nctl = Py.U32(b, c + 0x20), ncode = Py.U32(b, c + 0x704);
        if (c + nctl > b.Length || go < c + nctl || go + ncode > b.Length) throw new PyValueError($".nvb: control {Hx(c)}+{Hx(nctl)} and code {Hx((long)Math.Min(go, long.MaxValue))}+{Hx(ncode)} do not fit its {Hx(b.Length)} bytes");
        long g = (long)go;
        return (b.AsSpan((int)c, (int)nctl).ToArray(), b.AsSpan((int)g, (int)ncode).ToArray());
    }
    public static (List<(string, object)>, HashSet<string>) Jobs(List<string> files, Dictionary<string, byte[]> heads, Func<byte[], long, byte[]> oodle, int parts = 64)
    {
        var outl = new List<(string, object)>(); var taken = new HashSet<string>();
        foreach (var p in files)
        {
            byte[] h = heads != null && heads.TryGetValue(p, out var hh) ? hh : null;
            if (h != null && !Py.Starts(h, MAGIC)) continue;
            if (h == null) { using var f = RomfsList.OpenFile(p); if (!f.Read(8).AsSpan().SequenceEqual(MAGIC)) continue; }
            List<(string, long, long)> fl;
            using (var mm = RomfsList.MapFile(p)) fl = new Reader(mm.M, oodle).Files();
            taken.Add(p);
            double step = fl.Sum(x => (double)x.Item3) / parts; var cur = new List<(string, long, long)>(); double size = 0;
            foreach (var x in fl)
            {
                cur.Add(x); size += x.Item3;
                if (size >= step) { outl.Add((p, cur)); cur = new List<(string, long, long)>(); size = 0; }
            }
            if (cur.Count > 0) outl.Add((p, cur));
        }
        return (outl, taken);
    }
    public static IEnumerable<(string, byte[])> Members(string path, List<(string, long, long)> fl, Func<byte[], long, byte[]> oodle)
    {
        using var mm = RomfsList.MapFile(path);
        var r = new Reader(mm.M, oodle);
        foreach (var (name, off, size) in fl) yield return (name, r.Read(off, size));
    }
}

// ---------------- MDB1（translator/mdb1.py） ----------------
interface IReader { void Seek(long p); byte[] Read(long n); }
sealed class MemReader : IReader
{
    readonly Mem m; long pos;
    public MemReader(Mem m) { this.m = m; }
    public void Seek(long p) { pos = Math.Max(0, p); }
    public byte[] Read(long n) { var b = m.Bytes(pos, pos + Math.Max(0, n)); pos += b.Length; return b; }
}
sealed class FileReader : IReader
{
    readonly RomFile f;
    public FileReader(RomFile f) { this.f = f; }
    public void Seek(long p) => f.Seek(p);
    public byte[] Read(long n) => f.Read(n);
}
sealed class Mdb1
{
    readonly IReader f; readonly int bits; readonly long dataStart, total, treeN, nameN, dataN; long dataBase; readonly List<string> names = new();
    public Mdb1(IReader f)
    {
        this.f = f;
        var hdr = f.Read(0x20);
        if (!Py.Starts(hdr, "MDB1"u8)) throw new PyValueError("not an MDB1 archive");
        uint u14 = Py.U32(hdr, 0x14);
        if (u14 == 0 && hdr.Length >= 0x20)
        {
            bits = 64; treeN = Py.U32(hdr, 4); nameN = Py.U32(hdr, 8); dataN = Py.U32(hdr, 12);
            dataStart = (long)Py.U64(hdr, 0x10); total = (long)Py.U64(hdr, 0x18);
        }
        else
        {
            bits = 32; treeN = U16(hdr, 4); nameN = U16(hdr, 6); dataN = Py.U32(hdr, 8);
            dataStart = Py.U32(hdr, 0x0c); total = Py.U32(hdr, 0x10);
        }
        long esz = bits == 64 ? 16 : 12;
        dataBase = dataStart - esz * dataN;
        if (dataBase < 0) throw new PyValueError("MDB1 data table before file start");
        long want = bits == 64 ? 0x14 + treeN * 16 + nameN * 128 : 0x14 + treeN * 8 + nameN * 0x40;
        if (Math.Abs(dataBase - want) > 0x10000) dataBase = want;
        long noff = 0x14 + treeN * (bits == 64 ? 16 : 8), nrec = bits == 64 ? 128 : 0x40;
        f.Seek(noff); var raw = f.Read(nameN * nrec);
        for (long k = 0; k < nameN; k++)
        {
            var e = Py.Slice(raw, k * nrec, (k + 1) * nrec);
            var rest = Py.Slice(e, 4, e.Length); int z = Array.IndexOf(rest, (byte)0);
            string nm = Py.Strip(Py.Latin1(z >= 0 ? rest.AsSpan(0, z) : rest));
            var ex0 = Py.Slice(e, 0, 4); int ee = ex0.Length; while (ee > 0 && (ex0[ee - 1] == 0 || ex0[ee - 1] == ' ')) ee--;
            string ex = Py.Strip(Py.Latin1(ex0.AsSpan(0, ee)));
            names.Add(nm.Length > 0 || ex.Length > 0 ? (ex.Length > 0 && nm.Length > 0 ? nm + "." + ex : nm + ex) : null);
        }
    }
    static ushort U16(byte[] b, long o) { if (o + 2 > b.Length) throw new PyStructError(); return BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan((int)o)); }
    string NameOf(long k) => k >= names.Count ? null : (string.IsNullOrEmpty(names[(int)k]) ? null : names[(int)k]);
    List<long?> DataIds()
    {
        long esz = bits == 64 ? 16 : 8;
        f.Seek(0x14); var raw = f.Read(treeN * esz); var ids = new List<long?>();
        for (long k = 0; k < treeN; k++)
        {
            long did = esz == 16 ? Py.U32(raw, k * esz + 4) : U16(raw, k * esz + 2);
            ids.Add(did >= dataN && did != 0xffffffffL && did != 0xffff ? null : did);
        }
        return ids;
    }
    byte[] ReadData(long k)
    {
        long esz = bits == 64 ? 16 : 12;
        f.Seek(dataBase + esz * k); var rec = f.Read(esz);
        long off, ln, cn;
        if (bits == 64) { off = (long)Py.U64(rec, 0); ln = Py.U32(rec, 8); cn = Py.U32(rec, 12); }
        else { off = Py.U32(rec, 0); ln = Py.U32(rec, 4); cn = Py.U32(rec, 8); }
        if (ln == 0 && cn == 0) return Array.Empty<byte>();
        f.Seek(dataStart + off); var blob = f.Read(cn < ln ? cn : ln);
        if (cn < ln && bits == 32) throw new PyValueError("MDB1 32-bit compressed entry (doboz) not supported");
        if (cn < ln) blob = Lz4.Block(blob, ln);
        return blob;
    }
    public IEnumerable<(long did, string nm, byte[] blob)> Entries()
    {
        var ids = DataIds(); var seen = new HashSet<long>();
        for (int k = 0; k < ids.Count; k++)
        {
            var did = ids[k];
            if (did == null || seen.Contains(did.Value)) continue;
            seen.Add(did.Value);
            var nm = NameOf(k); byte[] blob;
            try { blob = ReadData(did.Value); } catch (Exception) { blob = Array.Empty<byte>(); }
            yield return (did.Value, nm, blob);
        }
        for (long k = 0; k < dataN; k++)
            if (!seen.Contains(k))
            {
                byte[] blob;
                try { blob = ReadData(k); } catch (Exception) { blob = Array.Empty<byte>(); }
                yield return (k, null, blob);
            }
    }
}

// ---------------- RE 引擎 pak（re_pak.py） ----------------
static class RePak
{
    public class Unsupported : Exception { public Unsupported(string m) : base(m) { } }
    public sealed record Ent(string Path, ulong H, long Off, long Csz, long Usz, long Attr);
    public static bool IsPak(string path)
    {
        try { using var f = RomfsList.OpenFile(path); return f.Read(4).AsSpan().SequenceEqual("KPKA"u8); }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }
    static List<(ulong h, long off, long csz, long usz, long attr)> Entries(string path)
    {
        byte[] h, E; uint n;
        using (var f = RomfsList.OpenFile(path))
        {
            h = f.Read(16);
            if (!Py.Starts(h, "KPKA"u8)) throw new Unsupported("不是 KPKA");
            if (h.Length < 12) throw new PyStructError();
            byte maj = h[4], mnr = h[5]; ushort feat = BinaryPrimitives.ReadUInt16LittleEndian(h.AsSpan(6)); n = Py.U32(h, 8);
            if (maj != 4 || feat != 0) throw new Unsupported($"KPKA {maj}.{mnr} 特性位 0x{feat:x}");
            E = f.Read(n * 48L);
        }
        if (E.Length != n * 48L) throw new Unsupported("条目表截断");
        var r = new List<(ulong, long, long, long, long)>();
        for (long i = 0; i < n; i++)
        {
            long b = i * 48; uint lo = Py.U32(E, b), hi = Py.U32(E, b + 4);
            r.Add(((ulong)hi << 32 | lo, (long)Py.U64(E, b + 8), (long)Py.U64(E, b + 16), (long)Py.U64(E, b + 24), (long)Py.U64(E, b + 32)));
        }
        return r;
    }
    static readonly Regex PATCH = new(@"^(.*\.pak)\.patch_(\d+)\.pak$", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
    public static List<(string bse, List<string> chain)> Chains(List<string> paths)
    {
        var g = new Dictionary<string, List<(long no, string p)>>();
        foreach (var p in paths)
        {
            var m = PATCH.Match(PyPath.Basename(p));
            string bse; long no;
            if (m.Success) { bse = m.Groups[1].Value; no = long.Parse(m.Groups[2].Value); } else { bse = PyPath.Basename(p); no = -1; }
            var k = PyPath.Join(PyPath.Dirname(p), bse);
            if (!g.TryGetValue(k, out var l)) g[k] = l = new List<(long, string)>();
            l.Add((no, p));
        }
        return g.OrderBy(kv => kv.Key, CodePointComparer.I)
            .Select(kv => (kv.Key, kv.Value.OrderBy(x => x.no).ThenBy(x => x.p, CodePointComparer.I).Select(x => x.p).ToList())).ToList();
    }
    public static (List<Ent>, long) Resolve(List<string> chain)
    {
        var last = new Dictionary<ulong, int>(); var lst = new List<Ent>(); long shadowed = 0;
        foreach (var p in chain)
            foreach (var (h, off, csz, usz, attr) in Entries(p))
            {
                var e = new Ent(p, h, off, csz, usz, attr);
                if (last.TryGetValue(h, out int i)) { shadowed++; lst[i] = e; } else { last[h] = lst.Count; lst.Add(e); }
            }
        return (lst, shadowed);
    }
    public static byte[] Read(RomFile f, long off, long csz, long usz, long attr)
    {
        f.Seek(off); var raw = f.Read(csz);
        if (raw.Length != csz) throw new PyValueError("条目越过文件尾");
        long c = attr & 0xf; byte[] d;
        if (c == 0) d = raw;
        else if (c == 1) d = Inflater.Decompress(raw, Inflater.Raw);
        else if (c == 2) d = Zstd.Dec(Mem.Of(raw));
        else throw new Unsupported($"压缩方式 {c}");
        if (d.Length != usz) throw new PyValueError("解压长度与条目表不符");
        return d;
    }
}

// ---------------- 扁平 CASC（casc_flat.py） ----------------
static class CascFlat
{
    public sealed record Ent(string Path, int Ch, int Ar, long Off, long Es, long Cs, string Enc);
    public static List<Ent> Entries(string d)
    {
        var text = Py.Utf8Replace.GetString(RomfsList.ReadFile(PyPath.Join(d, "build_manifest.psv"))).Replace("\r\n", "\n").Replace('\r', '\n');
        var lines = new List<string>(); int st = 0;
        for (int i = 0; i < text.Length; i++) if (text[i] == '\n') { lines.Add(text.Substring(st, i - st + 1)); st = i + 1; }
        if (st < text.Length) lines.Add(text.Substring(st));
        var outl = new List<Ent>();
        foreach (var line in lines.Skip(1))
        {
            if (line.StartsWith("##", StringComparison.Ordinal)) continue;
            var c = line.TrimEnd('\n').Split('|');
            if (c.Length < 11) continue;
            byte[] ek;
            try { ek = Convert.FromHexString(c[6]); } catch (FormatException) { throw new PyValueError("non-hexadecimal number found in fromhex() arg"); }
            var t = ek.Length > 9 ? ek.AsSpan(9).ToArray() : Array.Empty<byte>();
            if (t.Length != 7 || t[0] != int.Parse(c[2]) || t[1] != int.Parse(c[3])) throw new PyValueError("EKey 定位与清单列不一致：" + c[9]);
            long off = 0; for (int k = 2; k < 7; k++) off = off << 8 | t[k];
            outl.Add(new Ent(c[9], t[0], t[1], off, long.Parse(c[7]), long.Parse(c[5]), c[8]));
        }
        return outl;
    }
    static byte[] Block(byte[] b)
    {
        if (b.Length == 0) throw new PyValueError("BLTE 块模式 b'' 不支持");
        var body = b.AsSpan(1);
        return b[0] switch
        {
            (byte)'N' => body.ToArray(),
            (byte)'Z' => Inflater.Decompress(body, Inflater.Zlib),
            (byte)'F' => Blte(body.ToArray()),
            _ => throw new PyValueError("BLTE 块模式不支持"),
        };
    }
    static byte[] Blte(byte[] b)
    {
        if (!Py.Starts(b, "BLTE"u8)) throw new PyValueError("不是 BLTE");
        if (b.Length < 8) throw new PyStructError();
        long hs = BinaryPrimitives.ReadUInt32BigEndian(b.AsSpan(4));
        if (hs == 0) return Block(b.AsSpan(8).ToArray());
        if (!(12 <= hs && hs <= b.Length)) throw new PyValueError("BLTE 头长度越界");
        long n = b[9] << 16 | b[10] << 8 | b[11]; long p = 12, o = hs; var outl = new List<byte[]>();
        if (hs != 12 + 24 * n) throw new PyValueError("BLTE 头长度与块表不符");
        for (long i = 0; i < n; i++)
        {
            if (p + 8 > b.Length) throw new PyStructError();
            long es = BinaryPrimitives.ReadUInt32BigEndian(b.AsSpan((int)p)), ds = BinaryPrimitives.ReadUInt32BigEndian(b.AsSpan((int)p + 4)); p += 24;
            if (es > b.Length - o) throw new PyValueError("BLTE 块编码长度越界");
            var x = Block(Py.Slice(b, o, o + es)); o += es;
            if (x.Length != ds) throw new PyValueError("BLTE 块解出长度不符");
            outl.Add(x);
        }
        return Py.Cat(outl);
    }
    public static byte[] Read(string d, Ent e)
    {
        byte[] raw;
        using (var f = RomfsList.OpenFile(PyPath.Join(d, $"{e.Ch:00}-{e.Ar:00000000}.data"))) { f.Seek(e.Off); raw = f.Read(e.Es); }
        if (raw.Length != e.Es) throw new IOException("读不满：" + e.Path);
        byte[] x = e.Enc == "n" ? raw : e.Enc == "z" ? Inflater.Decompress(raw, Inflater.Zlib) : e.Enc.StartsWith("b:", StringComparison.Ordinal) ? Blte(raw) : null;
        if (x == null) throw new PyValueError($"编码 '{e.Enc}' 不支持：{e.Path}");
        if (x.Length != e.Cs) throw new PyValueError($"解出长度 {x.Length} 与清单 {e.Cs} 不符：{e.Path}");
        return x;
    }
}

// ---------------- 主程序内嵌 zstd 字典与着色器帧（nso_zstd.py） ----------------
static class NsoZstd
{
    public sealed record Sh(string St, byte[] Ctl, byte[] Code);
    public static readonly Sh Bad = new(null, null, null);
    static readonly byte[] MAGIC = { 0x37, 0xa4, 0x30, 0xec }, CTL = { 0x34, 0x12, 0x76, 0x98, 0x01, 0, 0, 0 }, HDR = { 0x78, 0x56, 0x34, 0x12 };
    public static Dictionary<uint, byte[]> Dicts(Mem img)
    {
        var outd = new Dictionary<uint, byte[]>(); long p = img.Find(MAGIC);
        while (p >= 0)
        {
            long n = p >= 4 ? img.U32(p - 4) : 0;
            if (8 < n && n <= img.N - p)
            {
                var d = img.Bytes(p, p + n); uint did = Zstd.DictIdFromDict(d);
                if (did != 0 && !outd.ContainsKey(did)) outd[did] = d;
            }
            p = img.Find(MAGIC, p + 4);
        }
        return outd;
    }
    public static Sh FrameShader(byte[] r)
    {
        if (!Py.Starts(r, CTL) || r.Length < 0x708) return null;
        long n = Py.U32(r, 0x20), k = Py.U32(r, 0x704), gap = r.Length - n - k;
        if (!(0x708 <= n && n <= r.Length) || k <= 0 || gap < 0 || gap % 12 != 0) return null;
        var ctl = r.AsSpan(0, (int)n).ToArray(); var code = r.AsSpan((int)(r.Length - k)).ToArray(); string st;
        if (Py.Starts(code, HDR)) st = (Py.U32(code, 0x30) >> 10 & 0xf) switch { 1 => "vs", 2 => "hs", 3 => "ds", 4 => "gs", 5 => "ps", _ => null };
        else st = Py.U32(ctl, 0x748) != 0 && Py.U32(ctl, 0x74c) != 0 && Py.U32(ctl, 0x750) != 0 ? "cs" : null;
        return st != null && NxshExtract.CodeOkPub(code, ctl) ? new Sh(st, ctl, code) : Bad;
    }
}

// ---------------- Trinity 容器枚举（trpfs.py + nxsh_extract.trpfs_report） ----------------
static class Trpfs
{
    static long Root(Mem d, long at = 0) => at + d.U32(at);
    static long? Field(Mem d, long t, int i)
    {
        long vt = t - d.I32(t);
        if (4 + 2 * i >= d.U16(vt)) return null;
        long off = d.U16(vt + 4 + 2 * i);
        return off != 0 ? t + off : null;
    }
    static (long st, long n) Vec(Mem d, long t, int i)
    {
        var p0 = Field(d, t, i);
        if (p0 == null) return (0, 0);
        long p = p0.Value + d.U32(p0.Value);
        return (p + 4, d.U32(p));
    }
    static List<long> Refs(Mem d, long t, int i)
    {
        var (st, n) = Vec(d, t, i); var r = new List<long>();
        for (long k = 0; k < n; k++) r.Add(st + 4 * k + d.U32(st + 4 * k));
        return r;
    }
    static string FStr(Mem d, long s) => Py.Utf8Replace.GetString(d.Span(s + 4, s + 4 + d.U32(s)));
    sealed class Desc { public List<string> Names = new(); public List<ulong> Sizes = new(); public Dictionary<ulong, ulong> PackOf = new(); }
    static Desc Describe(Mem d)
    {
        if (d.N < 8) throw new PyValueError("trpfd 太短");
        long fr = Root(d); var (ha, hn) = Vec(d, fr, 0);
        var hashes = new List<ulong>(); for (long k = 0; k < hn; k++) hashes.Add(d.U64(ha + 8 * k));
        var r = new Desc();
        foreach (var s in Refs(d, fr, 1)) r.Names.Add(FStr(d, s));
        var refs2 = Refs(d, fr, 2);
        for (int k = 0; k < Math.Min(hashes.Count, refs2.Count); k++) { var p = Field(d, refs2[k], 0); r.PackOf[hashes[k]] = p != null ? d.U64(p.Value) : 0; }
        foreach (var t in Refs(d, fr, 3)) { var p = Field(d, t, 0); r.Sizes.Add(p != null ? d.U64(p.Value) : 0); }
        return r;
    }
    static List<(long off, string name, ulong size)> Packs(Mem d, string path, Desc desc)
    {
        if (d.N < 16 || !d.Eq(0, "ONEPACK\0"u8)) throw new PyValueError($"{path}: 不是 ONEPACK");
        long sr = Root(d, (long)d.U64(8)); var (st, n) = Vec(d, sr, 1); var outl = new List<(long, string, ulong)>();
        for (long i = 0; i < n; i++)
        {
            long off = (long)d.U64(st + 8 * i); long pr = Root(d, off); var (h0, hn) = Vec(d, pr, 0);
            ulong? first = hn != 0 ? d.U64(h0) : null;
            ulong? idx = first != null && desc.PackOf.TryGetValue(first.Value, out var v) ? v : null;
            string name = idx != null && idx < (ulong)desc.Names.Count ? desc.Names[(int)idx] : $"#{i}";
            outl.Add((off, name, idx != null && idx < (ulong)desc.Sizes.Count ? desc.Sizes[(int)idx] : 0));
        }
        return outl;
    }
    static List<(ulong h, int comp, ulong ln, long? doff)> Entries(Mem d, long off)
    {
        long pr = Root(d, off); var (hat, hn) = Vec(d, pr, 0);
        var refs = Refs(d, pr, 1);
        if (refs.Count != hn) throw new PyValueError($"包 @0x{off:x}：文件哈希 {hn} 个、文件条目 {refs.Count} 个，长度不自洽（不猜）");
        var outl = new List<(ulong, int, ulong, long?)>();
        for (int k = 0; k < hn; k++)
        {
            ulong h = d.U64(hat + 8 * k); long t = refs[k];
            var cp = Field(d, t, 1); var lp = Field(d, t, 3); var dp = Field(d, t, 4);
            int comp = cp != null ? (sbyte)d.U8(cp.Value) : 0; ulong ln = lp != null ? d.U64(lp.Value) : 0;
            long? doff = dp != null ? dp.Value + d.U32(dp.Value) : null;
            outl.Add((h, comp, ln, doff));
        }
        return outl;
    }
    public static void Report(string root, string outdir, Counter stat, TextWriter rf, TextWriter log)
    {
        long packs = 0, ents = 0, oodle = 0, stored = 0, shaderish = 0;
        string rep = PyPath.Join(outdir, "trpfs.tsv");
        var names = RomfsList.ListDir(root); names.Sort(CodePointComparer.I);
        foreach (var rel in names)
        {
            string p = PyPath.Join(root, rel);
            if (!p.EndsWith(".trpfs", StringComparison.Ordinal) || !RomfsList.Exists(p[..^1] + "d")) continue;
            try
            {
                using var fsrc = RomfsList.OpenFile(p);
                var desc = Describe(Mem.Of(RomfsList.ReadFile(p[..^1] + "d")));
                List<(long off, string name, ulong size)> pk;
                using (var mm = RomfsList.MapFile(p)) pk = Packs(mm.M, p, desc);
                foreach (var (off, name, size) in pk)
                {
                    List<(ulong h, int comp, ulong ln, long? doff)> rows;
                    using (var mm = RomfsList.MapFile(p)) rows = Entries(mm.M, off);
                    packs++;
                    foreach (var (h, comp, ln, doff) in rows)
                    {
                        rf?.Write($"{name}\t0x{off:x}\t{h:x16}\t{comp}\t{ln}\t{(doff ?? -1)}\n");
                        ents++;
                        if (comp == 3) oodle++;
                        else
                        {
                            stored++;
                            if (doff != null && ln >= 4)
                            {
                                fsrc.Seek(doff.Value); var head = fsrc.Read(4);
                                if (head.AsSpan().SequenceEqual("BNSH"u8) || head.AsSpan().SequenceEqual(new byte[] { 0x34, 0x12, 0x76, 0x98 })) shaderish++;
                            }
                        }
                    }
                }
            }
            catch (Exception e) when (e is PyValueError || e is IOException || e is PyStructError || e is UnauthorizedAccessException || e is PyOSError)
            {
                log.WriteLine($"【红】trpfs：{rel} 读不了（{(e is PyStructError ? "error" : e is PyValueError ? "ValueError" : "OSError")}：{e.Message}）");
                stat.Add("【红】trpfs 结构读不了");
            }
        }
        if (packs != 0)
        {
            stat.Add("trpfs 包", packs); stat.Add("trpfs 条目", ents); stat.Add("trpfs Oodle 条目（需游戏解码器）", oodle); stat.Add("trpfs 存储条目", stored);
            if (shaderish != 0) stat.Add("trpfs 存储条目里像着色器的", shaderish);
            log.WriteLine($"trpfs：{packs} 个包 / {ents} 个条目，Oodle {oodle}（要游戏解码器）、存储 {stored}（像着色器 {shaderish}）；清单 {rep}");
        }
    }
}
