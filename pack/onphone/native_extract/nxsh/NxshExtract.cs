// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// S2Arm 通用着色器抽取（graphics/tools/shbake/nxsh_extract.py 的原生移植，给手机上出包用：手机起不了子进程、Python 只能单线程）。
// 递归（Yaz0 / SARC / zstd / 认不出的打包格式按 zlib 流）扫游戏资源与主程序模块，找标准容器 BNSH / 引擎归档 BAHS / 相邻的控制段 + 机器码，
//   沿 变体 → 二进制程序 → 各阶段代码记录 取出 Maxwell 机器码与控制段，按运行时键落盘。各扫描器的认法、计数、来源串与 Python 版逐条对应（注释里的出处见 Python 版）。
// 用法同 Python 版：Run(["<输出目录>", "<资源目录>|@<列表文件>"…, "--nso", "<主程序 NSO>"…, "--miss", "<目录>", "--raw"], log, progress)。
// 并行：任务划分照 Python 版（普通文件按 J × 8 份轮转分、大文件按 128 MB 分段、pak / 厂商档案按条目分），结果按提交顺序合并，所以输出只取决于 J（与 Python 版同 J 时逐字节相同），
//   与实际开几条线程无关；线程数缺省 = J，可用环境变量 NXSH_THREADS 单独指定。
// 输出：<输出目录>/rows.tsv、index.tsv、degrade.tsv、trpfs.tsv、zsdict/、src/p0.pk（srcpack 格式；Python 版每个进程一份 p<进程号>.pk，这里按提交顺序合成一份、同键取第一份）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using ZstdSharp.Unsafe;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

/// <summary>Python collections.Counter（保持插入顺序，打印同 dict 顺序）</summary>
sealed class Counter
{
    readonly Dictionary<string, long> d = new(); readonly List<string> order = new();
    public long this[string k] => d.TryGetValue(k, out var v) ? v : 0;
    public void Add(string k, long n = 1) { if (!d.ContainsKey(k)) { order.Add(k); d[k] = 0; } d[k] += n; }
    public void Set(string k, long v) { if (!d.ContainsKey(k)) order.Add(k); d[k] = v; }
    public void Update(Counter o) { foreach (var k in o.order) Add(k, o.d[k]); }
    public IEnumerable<(string k, long v)> Items() { foreach (var k in order) yield return (k, d[k]); }
}

readonly record struct Row(string Key, string St, string Src, long V);

/// <summary>Python 的有序 dict：键 → (机器码, 控制段)</summary>
sealed class Blobs
{
    public readonly Dictionary<string, int> Idx = new(); public readonly List<(string key, byte[] code, byte[] ctl)> L = new();
    /// 写盘顺位（Runner 按提交顺序写 .pk 的任务才有）：轮到队首后不在内存里攒，直接写盘
    internal NxshExtract.Lane Lane;
    public bool Has(string k) => Idx.ContainsKey(k);
    public void Put(string k, byte[] code, byte[] ctl)
    {
        if (Lane != null && Lane.Live(this)) { Lane.Put(k, code, ctl); return; }
        // 同键多内容留 (控制段, 机器码) 字节序最小的那份：任务内先到者会让留下的内容随任务划分（J）变，最终产物就不确定
        if (Idx.TryGetValue(k, out int i))
        {
            var (_, ocode, octl) = L[i];
            if (NxshExtract.SrcWriter.CmpRec(ctl, code, octl, ocode) >= 0) return;
            L[i] = (k, code, ctl); return;
        }
        Idx[k] = L.Count; L.Add((k, code, ctl));
    }
    public int Count => L.Count;
}

/// <summary>一个扫描任务的产出（rows、统计、着色器字节）</summary>
sealed class Ctx
{
    public List<Row> Rows = new(); public Counter Stat = new(); public Blobs Blobs = new();
    public object UnityTTObj;
}

static class Zstd
{
    public const ulong ContentUnknown = ulong.MaxValue, ContentError = ulong.MaxValue - 1;
    public static unsafe bool IsErr(nuint r) => Methods.ZSTD_isError(r);
    [ThreadStatic] static unsafe ZSTD_DCtx_s* dctx;
    public static Dictionary<uint, byte[]> Dicts = new();
    public static unsafe uint DictIdFromFrame(byte* p, long n) => Methods.ZSTD_getDictID_fromFrame(p, (nuint)n);
    public static unsafe uint DictIdFromDict(ReadOnlySpan<byte> d) { fixed (byte* p = d) return Methods.ZSTD_getDictID_fromDict(p, (nuint)d.Length); }
    /// _zdecompress：按帧头字典号选字典；没字典号走普通解压；要的字典没收到返回错误码
    public static unsafe nuint Decompress(byte* dst, long cap, byte* src, long slen)
    {
        uint did = Methods.ZSTD_getDictID_fromFrame(src, (nuint)slen);
        if (did == 0) return Methods.ZSTD_decompress(dst, (nuint)cap, src, (nuint)slen);
        byte[] d;
        lock (Dicts) Dicts.TryGetValue(did, out d);
        if (d == null) return unchecked((nuint)(-1));
        if (dctx == null) dctx = Methods.ZSTD_createDCtx();
        fixed (byte* dp = d) return Methods.ZSTD_decompress_usingDict(dctx, dst, (nuint)cap, src, (nuint)slen, dp, (nuint)d.Length);
    }
    /// zstd_dec：整份数据是一个写明原长的帧
    static unsafe ulong DecSize(Mem data)
    {
        using var pin = data.Pin();
        ulong n = Methods.ZSTD_getFrameContentSize(pin.P, (nuint)data.N);
        if (n >= 1UL << 62 || n > 1UL << 31) throw new PyValueError("zstd 帧没写解压后长度或过大");
        return n;
    }
    static unsafe void DecTo(Mem data, byte* dst, ulong n)
    {
        using var pin = data.Pin();
        nuint r = Decompress(dst, (long)n, pin.P, data.N);
        if (IsErr(r) || r != (nuint)n) throw new PyValueError("zstd 解压失败");
    }
    public static unsafe byte[] Dec(Mem data) { ulong n = DecSize(data); var buf = new byte[n]; fixed (byte* b = buf) DecTo(data, b, n); return buf; }
    /// 同 Dec，解进原生内存（调用方用完即放）
    public static unsafe NativeBuf DecNative(Mem data) { ulong n = DecSize(data); var nb = new NativeBuf((long)n); try { DecTo(data, nb.P, n); } catch { nb.Dispose(); throw; } return nb; }
    /// zstd_frame：data[i:] 起一个帧 → (内容, 压缩长)；不行返回 null
    public static unsafe (byte[] outp, long cs)? Frame(Mem data, long i)
    {
        long avail = Math.Min(data.N - i, 64L << 20);
        if (avail <= 0) return null;
        using var pin = data.Pin(i, i + avail);
        byte* b = pin.P;
        nuint cs = Methods.ZSTD_findFrameCompressedSize(b, (nuint)avail);
        ulong n = Methods.ZSTD_getFrameContentSize(b, (nuint)avail);
        if (IsErr(cs) || n == ContentError || (n < 1UL << 62 && n > 256UL << 20)) return null;
        if (n == ContentUnknown)
        {
            foreach (long cap in new long[] { 1 << 20, 16 << 20, 256 << 20 })
            {
                var buf = new byte[cap]; nuint r;
                fixed (byte* o = buf) r = Decompress(o, cap, b, (long)cs);
                if (!IsErr(r)) return (buf.AsSpan(0, (int)r).ToArray(), (long)cs);
            }
            return null;
        }
        var bb = new byte[n]; nuint rr;
        fixed (byte* o = bb) rr = Decompress(o, (long)n, b, (long)cs);
        if (IsErr(rr) || rr != (nuint)n) return null;
        return (bb, (long)cs);
    }
    /// zstd_head：不带字典号的帧只解出前 n 字节
    public static unsafe byte[] Head(ReadOnlySpan<byte> b, int n = 4)
    {
        var ds = Methods.ZSTD_createDStream(); Methods.ZSTD_initDStream(ds);
        try
        {
            var dst = new byte[n];
            fixed (byte* s = b) fixed (byte* d = dst)
            {
                var i = new ZSTD_inBuffer_s { src = s, size = (nuint)b.Length, pos = 0 };
                var o = new ZSTD_outBuffer_s { dst = d, size = (nuint)n, pos = 0 };
                while (o.pos < (nuint)n && i.pos < i.size)
                {
                    nuint r = Methods.ZSTD_decompressStream(ds, &o, &i);
                    if (IsErr(r) || r == 0) break;
                }
                return dst.AsSpan(0, (int)o.pos).ToArray();
            }
        }
        finally { Methods.ZSTD_freeDStream(ds); }
    }
    /// zstd_lib.decompress：流式解完（可多帧）
    public static unsafe byte[] Stream(ReadOnlySpan<byte> data)
    {
        var dc = Methods.ZSTD_createDStream(); Methods.ZSTD_initDStream(dc);
        try
        {
            var o = new OutBuf(Math.Max(1024, data.Length * 4));
            fixed (byte* s = data)
            {
                var i = new ZSTD_inBuffer_s { src = s, size = (nuint)data.Length, pos = 0 };
                nuint r = 1; const int step = 131072;
                while (true)
                {
                    o.Ensure(step);
                    fixed (byte* d = o.B)
                    {
                        var ob = new ZSTD_outBuffer_s { dst = d + o.Len, size = step, pos = 0 };
                        r = Methods.ZSTD_decompressStream(dc, &ob, &i);
                        if (IsErr(r)) throw new PyValueError("zstd 解压失败");
                        o.Len += (int)ob.pos;
                        if (r == 0 && i.pos == i.size) break;
                        if (i.pos == i.size && ob.pos < step) break;
                    }
                }
                if (r != 0) throw new PyValueError("zstd 数据截断（最后一帧没收尾）");
            }
            return o.ToArray();
        }
        finally { Methods.ZSTD_freeDStream(dc); }
    }
}

public static partial class NxshExtract
{
    static readonly string[] STAGES = { "vs", "hs", "ds", "gs", "ps", "cs" };
    static readonly byte[] CTLMAGIC4 = { 0x34, 0x12, 0x76, 0x98 };
    static readonly byte[] CM = { 0x34, 0x12, 0x76, 0x98, 0x01, 0x00, 0x00, 0x00 };
    static readonly byte[] HDR16 = { 0x78, 0x56, 0x34, 0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static readonly byte[] HDR4 = { 0x78, 0x56, 0x34, 0x12 };
    static readonly byte[] CHDR4 = { 0x79, 0x56, 0x34, 0x12 };
    static readonly byte[] BNSH8 = "BNSH\0\0\0\0"u8.ToArray();
    static readonly byte[] ZSTDMAGIC = { 0x28, 0xb5, 0x2f, 0xfd };

    // 运行期配置（Run 开头设好；工作线程只读）
    static bool RAW, SHAD_MSB, WWISE_AUDIT;
    static string UND;
    static TextWriter Log;

    // 协作式取消（12-08 手机出包）：编排里某一步失败后要停掉后台这一路。取消标志在段 / 文件 / 条目循环处检查，
    //   命中就停在任务边界、返回 2（正在解压或扫描的那一个条目不打断：同 Python 版 terminate 也只能等到它自然结束）。
    //   原先手机上没有这个过程内信号，ExtractOrch 的 finally 里 sxp.Wait() 等的是无期限（壳 75e19ac91 一款大型 3D 游戏 卡在 25%）。
    static volatile bool CancelReq;
    public static void Cancel() { CancelReq = true; }
    static bool Cancelled => CancelReq;

    static string StageOf(uint ty) => ty switch { 1 => "vs", 2 => "hs", 3 => "ds", 4 => "gs", 5 => "ps", _ => null };
    static string Hx(long v) => "0x" + v.ToString("x");
    static void Err(string s) { Log.WriteLine(s); }

    // ---------- 键 ----------
    [ThreadStatic] static IncrementalHash sha;
    static readonly byte[] Zeros = new byte[0x40];
    /// key_of：sha256(nvn_key.key_bytes(控制段) ‖ 机器码) 前 16 位；控制段不足 0x708 字节抛 struct.error（同 Python）
    static string KeyOf(ReadOnlySpan<byte> ctl, ReadOnlySpan<byte> code)
    {
        if (ctl.Length < 0x24 || ctl.Length < 0x708) throw new PyStructError();
        uint cn = BinaryPrimitives.ReadUInt32LittleEndian(ctl.Slice(0x20)), dn = BinaryPrimitives.ReadUInt32LittleEndian(ctl.Slice(0x704));
        if (!ctl.Slice(0, 4).SequenceEqual(CTLMAGIC4) || cn != ctl.Length || dn != code.Length) return null;
        var h = sha ??= IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        // 第 2 代：[0x790, 0x798) 与 [0x7d0, 0x7e8) 置零（只在控制段长度之内）
        int n = ctl.Length;
        void Part(ReadOnlySpan<byte> c, int lo, int hi, bool zero)
        {
            lo = Math.Min(lo, n); hi = Math.Min(hi, n);
            if (hi <= lo) return;
            if (zero) h.AppendData(Zeros.AsSpan(0, hi - lo)); else h.AppendData(c.Slice(lo, hi - lo));
        }
        Part(ctl, 0, 0x790, false); Part(ctl, 0x790, 0x798, true); Part(ctl, 0x798, 0x7d0, false); Part(ctl, 0x7d0, 0x7e8, true); Part(ctl, 0x7e8, n, false);
        h.AppendData(code);
        Span<byte> dig = stackalloc byte[32];
        h.GetHashAndReset(dig);
        return Convert.ToHexStringLower(dig.Slice(0, 8));
    }
    static uint U32(ReadOnlySpan<byte> b, int o) { if (o < 0 || o + 4 > b.Length) throw new PyStructError(); return BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(o)); }
    /// code[:4] == 78563412 时按 SPH 取阶段（code 不足 0x34 字节抛 struct.error）
    static string StageOfCode(ReadOnlySpan<byte> code) => StageOf(U32(code, 0x30) >> 10 & 0xf);
    static bool StartsWith(ReadOnlySpan<byte> b, ReadOnlySpan<byte> p) => b.Length >= p.Length && b.Slice(0, p.Length).SequenceEqual(p);

    // ---------- 机器码像不像指令（code_ok） ----------
    const ulong NOP = 0x50b0000000070f00, BRA1 = 0xe2400fffff87000f, BRA2 = 0xe2400fffff07000f, EXIT = 0xe30000000007000f;
    static bool CodeOk(ReadOnlySpan<byte> code, ReadOnlySpan<byte> ctl)
    {
        uint c1o = U32(ctl, 0x700);
        if (!(16 <= c1o && c1o <= code.Length) || c1o % 8 != 0) return false;
        int nw = (int)(c1o / 8);
        int last = nw - 1;
        while (last >= 0 && BinaryPrimitives.ReadUInt64LittleEndian(code.Slice(last * 8)) == 0) last--;
        if (last < 0) return false;
        ulong w = BinaryPrimitives.ReadUInt64LittleEndian(code.Slice(last * 8));
        if (!(w == NOP || w == BRA1 || w == BRA2)) return false;
        for (int k = 0; k <= last; k++) if (BinaryPrimitives.ReadUInt64LittleEndian(code.Slice(k * 8)) == EXIT) return true;
        return false;
    }

    // ---------- BNSH ----------
    static List<(int v, string st, byte[] code, byte[] ctl, long co)> BnshCodes(Mem b)
    {
        if (!b.Eq(0x60, "grsc"u8)) return null;
        uint nvar = b.U32(0x7c); ulong va = b.U64(0x80); var outl = new List<(int, string, byte[], byte[], long)>();
        for (long v = 0; v < nvar; v++)
        {
            ulong binp = b.U64((long)(va + (ulong)(v * 0x40) + 0x10));
            if (binp == 0) continue;
            for (int si = 0; si < 6; si++)
            {
                ulong p = b.U64((long)binp + 8 + si * 8);
                if (p == 0) continue;
                ulong pc = b.U64((long)p + 8), pd = b.U64((long)p + 16); uint dsz = b.U32((long)p + 24), csz = b.U32((long)p + 28);
                if (csz < 0x708 || pc + csz > (ulong)b.N || pd + dsz > (ulong)b.N) throw new PyValueError("BNSH 着色器块越界或控制块过短");
                var ctlM = b.Sub((long)pc, (long)pc + csz);
                uint cn = ctlM.U32(0x20), dn = ctlM.U32(0x704);
                if (!ctlM.Eq(0, CTLMAGIC4) || !(0x708 <= cn && cn <= csz) || dn != dsz) throw new PyValueError("BNSH 控制段与机器码长度不符");
                outl.Add(((int)v, STAGES[si], b.Bytes((long)pd, (long)pd + dsz), ctlM.Bytes(0, cn), (long)pc));
            }
        }
        return outl;
    }

    static void ScanRaw(string path, Mem data, Ctx x)
    {
        var ctls = data.FindAll(CM); var codes = data.FindAll(HDR16);
        if (ctls.Count == 0 || codes.Count == 0 || (long)ctls.Count * codes.Count > 4096)
        {
            if (ctls.Count > 0 && codes.Count > 0) x.Stat.Add("裸着色器文件配对过多，跳过");
            return;
        }
        foreach (long c in ctls)
        {
            if (c + 0x708 > data.N) continue;
            uint cn = data.U32(c + 0x20), dn = data.U32(c + 0x704);
            if (!(0x708 <= cn && cn <= 0x10000) || c + cn > data.N || !(0x80 <= dn && dn <= (4 << 20))) continue;
            var ctl = data.Bytes(c, c + cn);
            foreach (long d in codes)
            {
                if (d + dn > data.N) continue;
                var code = data.Bytes(d, d + dn); var st = StageOfCode(code);
                if (st == null) continue;
                var key = KeyOf(ctl, code);
                if (key == null) continue;
                x.Stat.Add("裸配对"); x.Rows.Add(new Row(key, st, $"{path}@ctl{Hx(c)}+code{Hx(d)}", 0));
                x.Blobs.Put(key, code, ctl);
            }
        }
    }

    static HashSet<long> ScanBahs(string path, Mem data, Ctx x)
    {
        uint cs = data.U32(0x1c); int n = 0; var owned = new HashSet<long>();
        if (!(0x40 <= cs && cs <= data.N)) { x.Stat.Add("BAHS 头不认识"); return owned; }
        long nw = cs / 4;
        for (long q = 4; q < nw - 4; q++)
        {
            long S = data.U32((q - 4) * 4);
            if (data.U32((q - 1) * 4) != S - 0x10 || data.U32((q - 3) * 4) > 5 || data.U32((q - 2) * 4) != 0 || !(0x40 <= S && S <= 0x20000)) continue;
            long xo = q * 4; long off = data.U32(q * 4); int rel = (int)data.U32((q + 3) * 4); long c = xo + rel;
            bool comp = !data.Sub(cs + off, cs + off + 16).All.SequenceEqual(HDR16);
            if (!(0 <= c && c + 0x708 <= cs) || !data.Eq(c, CM) || (comp && data.U32((q - 3) * 4) != 3)) continue;
            uint cn = data.U32(c + 0x20), dn = data.U32(c + 0x704); var code = data.Bytes(cs + off, cs + off + dn);
            if (!(0x708 <= cn && cn <= 0x10000) || code.Length != dn) { x.Stat.Add("BAHS 记录对不上"); continue; }
            var ctl = data.Bytes(c, c + cn); string st = comp ? "cs" : StageOfCode(code); var key = KeyOf(ctl, code);
            if (st == null || key == null) { x.Stat.Add("BAHS 记录对不上"); continue; }
            x.Rows.Add(new Row(key, st, $"{path}@bahs{Hx(xo)}", 0)); n++; owned.Add(c);
            x.Blobs.Put(key, code, ctl);
        }
        x.Stat.Add("BAHS 归档"); x.Stat.Add("BAHS 着色器", n);
        return owned;
    }

    static HashSet<long> ScanNxfs(string path, Mem data, Ctx x)
    {
        var owned = new HashSet<long>();
        if (data.N < 0x40 || !data.Eq(0, "NXFS"u8)) return owned;
        long co = data.U32(0x0c), dof = data.U32(0x14), dn = data.U32(0x18);
        if (!(0x40 <= co && co < dof && dof < data.N) || co + 0x708 > dof || dof + dn > data.N) return owned;
        if (!data.Eq(co, CM)) return owned;
        long cn = data.U32(co + 0x20);
        if (!(0x708 <= cn && cn <= dof - co) || !data.Sub(dof, dof + 16).All.SequenceEqual(HDR16)) return owned;
        var ctl = data.Bytes(co, co + cn); var code = data.Bytes(dof, dof + dn);
        var st = StageOfCode(code); var key = KeyOf(ctl, code);
        if (st == null || key == null) return owned;
        x.Rows.Add(new Row(key, st, $"{path}@nxfs{Hx(co)}", 0)); owned.Add(co);
        x.Blobs.Put(key, code, ctl);
        x.Stat.Add("NXFS 容器"); x.Stat.Add("NXFS 着色器");
        return owned;
    }

    static HashSet<long> ScanOffhdr(string path, Mem data, Ctx x)
    {
        var owned = new HashSet<long>();
        if (data.N < 0x20 || data.Eq(0, "BAHS"u8)) return owned;
        long h0 = data.U32(0);
        if (h0 % 8 != 0 || !(8 <= h0 && h0 <= 0x80) || h0 + 0x708 > data.N || !data.Eq(h0, CM)) return owned;
        long n = h0 / 8; var got = new List<(string key, string st, long c, byte[] code, byte[] ctl)>();
        var W = new long[2 * n]; for (int i = 0; i < 2 * n; i++) W[i] = data.U32(i * 4);
        for (long i = 0; i < n; i++)
        {
            long c = W[i], d = W[n + i];
            if (c + 0x708 > data.N || !data.Eq(c, CM) || !data.Sub(d, d + 16).All.SequenceEqual(HDR16)) return owned;
            long cn = data.U32(c + 0x20), dn = data.U32(c + 0x704);
            var st = StageOf(data.U32(d + 0x30) >> 10 & 0xf);
            string key = c + cn <= data.N && d + dn <= data.N ? KeyOf(data.Span(c, c + cn), data.Span(d, d + dn)) : null;
            if (st == null || key == null) return owned;
            got.Add((key, st, c, data.Bytes(d, d + dn), data.Bytes(c, c + cn)));
        }
        foreach (var (key, st, c, code, ctl) in got)
        {
            x.Rows.Add(new Row(key, st, $"{path}@hdr{Hx(c)}", 0)); owned.Add(c);
            x.Blobs.Put(key, code, ctl);
        }
        x.Stat.Add("偏移头着色器文件"); x.Stat.Add("偏移头着色器", got.Count);
        return owned;
    }

    static bool SdfName(string nm)
    {
        if (nm.Length < 1 || nm.Length > 255) return false;
        foreach (char ch in nm) if (ch < 0x21 || ch > 0x7e) return false;
        return true;
    }
    static HashSet<long> ScanSdf(string path, Mem data, Ctx x)
    {
        var owned = new HashSet<long>();
        if (data.N < 0x10) return owned;
        int n = data.U16(6);
        if (0x10 + (long)n * 0x108 > data.N) { x.Stat.Add("SDF 头不认识"); return owned; }
        var got = new List<(string nm, List<(string key, string want, long c, byte[] code, byte[] ctl)> st)>();
        for (int r = 0; r < n; r++)
        {
            long b = 0x10 + (long)r * 0x108; var sl = new ulong[6]; for (int k = 0; k < 6; k++) sl[k] = data.U64(b + 0x10 + 8 * k);
            var st = new List<(string, string, long, byte[], byte[])>(); ulong no = data.U64(b);
            string nm = "";
            if (0 < no && no < (ulong)data.N)
            {
                long e = data.Find(new byte[] { 0 }, (long)no, (long)no + 256);
                if (e < 0) e = data.N - 1;   // data[no:-1]
                nm = Latin1(data.Span((long)no, e));
            }
            if (!SdfName(nm)) { x.Stat.Add("SDF 记录对不上"); return new HashSet<long>(); }
            for (int si = 0; si < 6; si++)
            {
                ulong o = sl[si];
                if (o == 0) continue;
                if (o > (ulong)data.N - 8) { x.Stat.Add("SDF 记录对不上"); return new HashSet<long>(); }
                long cn = data.U32((long)o), dn = data.U32((long)o + 4); long c = (long)o + 8;
                var ctl = data.Bytes(c, c + cn); var code = data.Bytes(c + cn, c + cn + dn); var key = KeyOf(ctl, code);
                string want = STAGES[si]; bool hdr = StartsWith(code, HDR16);
                string gotSt = hdr && code.Length >= 0x34 ? StageOfCode(code) : (!hdr ? "cs" : null);
                if (key == null || gotSt != want) { x.Stat.Add("SDF 记录对不上"); return new HashSet<long>(); }
                st.Add((key, want, c, code, ctl));
            }
            got.Add((nm, st));
        }
        for (int r = 0; r < got.Count; r++)
            foreach (var (key, want, c, code, ctl) in got[r].st)
            {
                x.Rows.Add(new Row(key, want, $"{path}#sdf|{got[r].nm}", r)); owned.Add(c);
                x.Blobs.Put(key, code, ctl);
            }
        x.Stat.Add("SDF 文件"); x.Stat.Add("SDF 记录", got.Count(g => g.st.Count > 0));
        return owned;
    }
    static string Latin1(ReadOnlySpan<byte> b) { var c = new char[b.Length]; for (int i = 0; i < b.Length; i++) c[i] = (char)b[i]; return new string(c); }

    static HashSet<long> ScanSpch(string path, Mem data, Ctx x)
    {
        var owned = new HashSet<long>();
        foreach (long s in data.FindAll("HCPS"u8))
        {
            var got = new List<(string key, string st, string src, long i, long c, byte[] code, byte[] ctl)>();
            try
            {
                long to = data.U32(s + 8), tn = data.U32(s + 12), sb = data.U32(s + 24), xo = data.U32(s + 32), xl = data.U32(s + 36), co = data.U32(s + 40), cl = data.U32(s + 44);
                data.U32(s + 44);
                if (!(0 < tn && tn < 0x10000) || s + co + cl > data.N || s + xo + xl > data.N) { x.Stat.Add("SPCH 头对不上（不认）"); continue; }
                for (long t = 0; t < tn; t++)
                {
                    long a = s + sb + data.U32(s + to + 8 * t);
                    if (!data.Eq(a, "SLCT"u8)) throw new PyValueError("SLCT 魔数");
                    data.U32(a + 52);
                    long pn = data.U32(a + 16), pt = data.U32(a + 28); long cr = data.U32(a + 40), cs = data.U32(a + 44), dr = data.U32(a + 48), ds = data.U32(a + 52);
                    if (cr + cs > cl || dr + ds > xl) throw new PyValueError("SLCT 块越界");
                    var ent = new List<(long dof, long cof)>();
                    for (long i = 0; i < pn; i++) ent.Add((data.U32(a + pt + 8 * i), data.U32(a + pt + 8 * i + 4)));
                    for (int i = 0; i < ent.Count; i++)
                    {
                        var (dof, cof) = ent[i];
                        long c = s + co + cr + cof, ce = s + co + cr + (i + 1 < pn ? ent[i + 1].cof : cs), d = s + xo + dr + dof;
                        while (c < ce)
                        {
                            if (!data.Eq(c, CM)) throw new PyValueError("控制段魔数");
                            long cn = data.U32(c + 0x20), dn = data.U32(c + 0x704);
                            var ctl = data.Bytes(c, c + cn); var code = data.Bytes(d, d + dn); var key = KeyOf(ctl, code);
                            if (key == null || d + dn > s + xo + dr + ds) throw new PyValueError("长度");
                            bool hdr = StartsWith(code, HDR4);
                            string st = hdr ? StageOfCode(code) : "cs";
                            if (st == null) throw new PyValueError("阶段");
                            got.Add((key, st, $"{path}#spch{Hx(s)}.{t}", i, c, code, ctl)); c += cn; d += dn;
                        }
                    }
                }
            }
            catch (Exception e) when (e is PyValueError || e is PyStructError)
            {
                x.Stat.Add("【红】SPCH 结构对不上（不认，退回相邻扫描）"); continue;
            }
            foreach (var (key, st, src, i, c, code, ctl) in got)
            {
                x.Rows.Add(new Row(key, st, src, i)); owned.Add(c);
                x.Blobs.Put(key, code, ctl);
            }
            x.Stat.Add("SPCH"); x.Stat.Add("SPCH 阶段记录", got.Count);
        }
        return owned;
    }

    static long? RecHdr(Mem data, long c, long cn, long dn)
    {
        if (c < 0x20) return null;
        ulong o = data.U64(c - 0x20), cb = data.U64(c - 0x18), n = data.U64(c - 0x10), co = data.U64(c - 8);
        if (o != 0x20 || !((ulong)cn <= cb && cb <= (ulong)cn + 0x100) || n != (ulong)dn || co < 0x20 + cb || co > 0x20 + cb + 0x100) return null;
        long r = c - 0x20 + (long)co;
        if (r + dn > data.N) return null;
        return data.Eq(r, HDR4) || data.Eq(r, CHDR4) || CodeOk(data.Span(r, r + dn), data.Span(c, c + cn)) ? r : null;
    }

    static int ScanAdj(string path, Mem data, Ctx x, string tag = "adj", HashSet<long> owned = null, Blobs blobs = null, List<Row> rows = null)
    {
        blobs ??= x.Blobs; rows ??= x.Rows;
        int n = 0; var pend = new List<(long c, byte[] ctl, long dn)>(); var used = new HashSet<long>();
        void Put(long c, byte[] ctl, byte[] code, string how)
        {
            string st = StartsWith(code, HDR4) ? (StageOfCode(code) ?? "cs") : "cs"; var key = KeyOf(ctl, code);
            if (!StartsWith(code, HDR4) && !StartsWith(code, CHDR4) && (U32(ctl, 0x748) == 0 | U32(ctl, 0x74c) == 0 | U32(ctl, 0x750) == 0))
            {
                x.Stat.Add("无头且线程组为 0（不是计算着色器，丢弃）"); return;
            }
            if (key == null) return;
            rows.Add(new Row(key, st, $"{path}@{tag}{how}{Hx(c)}", 0)); n++;
            blobs.Put(key, code, ctl);
        }
        bool RevOk(long c, long cn, long dn) => 0 < dn && dn <= c && (data.Eq(c - dn, HDR4) || data.Eq(c - dn, CHDR4)) && CodeOk(data.Span(c - dn, c), data.Span(c, c + cn));
        var cands = data.FindAll(CM);
        int vote = 0;
        foreach (long c in cands)
        {
            if ((owned != null && owned.Contains(c)) || c + 0x708 > data.N) continue;
            long cn = data.U32(c + 0x20), dn = data.U32(c + 0x704);
            if (!(0x708 <= cn && cn <= 0x100000) || c + cn > data.N) continue;
            bool f = data.Sub(c + cn, c + cn + 16).All.SequenceEqual(HDR16) && c + cn + dn <= data.N && CodeOk(data.Span(c + cn, c + cn + dn), data.Span(c, c + cn));
            bool r = RevOk(c, cn, dn);
            vote += (r && !f ? 1 : 0) - (f && !r ? 1 : 0);
        }
        bool revFirst = vote > 0;
        foreach (long c in cands)
        {
            if ((owned != null && owned.Contains(c)) || c + 0x708 > data.N) continue;
            long cn = data.U32(c + 0x20), dn = data.U32(c + 0x704);
            if (!(0x708 <= cn && cn <= 0x100000) || c + cn > data.N) continue;
            var ctlS = data.Span(c, c + cn);
            bool fwd = data.Sub(c + cn, c + cn + 16).All.SequenceEqual(HDR16) && c + cn + dn <= data.N;
            if (fwd && revFirst && RevOk(c, cn, dn)) fwd = false;
            long cs, ce;
            if (fwd) { cs = c + cn; ce = c + cn + dn; used.Add(c + cn); }
            else if (RecHdr(data, c, cn, dn) is long r) { cs = r; ce = r + dn; used.Add(r); }
            else if (8 + dn <= c && data.U32(c - 4) == cn && data.U32(c - 8 - dn) == dn && CodeOk(data.Span(c - 4 - dn, c - 4), ctlS)) { cs = c - 4 - dn; ce = c - 4; }
            else if (0 < dn && dn <= c && CodeOk(data.Span(c - dn, c), ctlS)) { cs = c - dn; ce = c; }
            else if (c + cn + dn <= data.N && CodeOk(data.Span(c + cn, c + cn + dn), ctlS)) { cs = c + cn; ce = c + cn + dn; }
            else { pend.Add((c, ctlS.ToArray(), dn)); continue; }
            Put(c, ctlS.ToArray(), data.Bytes(cs, ce), "");
        }
        if (pend.Count > 0)
        {
            var hs = new List<long>(); foreach (long h in data.FindAll(HDR16)) if (!used.Contains(h)) hs.Add(h);
            int j = 0, nt = 0;
            foreach (var (c, ctl, dn) in pend)
            {
                bool hit = false;
                for (int k = j; k < hs.Count; k++)
                {
                    long h = hs[k]; long nxt = k + 1 < hs.Count ? hs[k + 1] : data.N;
                    if (h + dn <= nxt && CodeOk(data.Span(h, h + dn), ctl)) { Put(c, ctl, data.Bytes(h, h + dn), "tbl"); j = k + 1; nt++; hit = true; break; }
                }
                if (!hit) x.Stat.Add("相邻但机器码不像指令（丢弃）");
            }
            if (nt > 0) x.Stat.Add("分表配对", nt);
        }
        x.Stat.Add("相邻控制段+机器码", n);
        return n;
    }

    static void ScanUe(string path, Mem data, Ctx x)
    {
        int nOk = 0; long p = data.Find("LSLGS"u8); long L = data.N;
        while (p >= 0)
        {
            foreach (long i in new[] { p - 4, p - 5, p - 6, p - 7 })
            {
                if (i < 0) continue;
                long n = data.I32(i);
                if (!(16 <= n && n < (16 << 20)) || i + 9 + n > L) continue;
                long u = data.I32(i + 4 + n);
                if (data[i + 8 + n] > 5 || !(n <= u && u < (64 << 20))) continue;
                byte[] b;
                if (n == u) b = data.Bytes(i + 4, i + 4 + n);
                else
                {
                    try { b = Lz4.Block(data.Span(i + 4, i + 4 + n), u); }
                    catch (Exception) { continue; }
                }
                if (b.Length != u || !StartsWith(b, "LSLGS"u8)) continue;
                nOk++; ScanAdj(path, Mem.Of(b), x, $"ue{Hx(i)}+"); p = i + 9 + n - 1; break;
            }
            p = data.Find("LSLGS"u8, p + 1);
        }
        if (nOk > 0) x.Stat.Add("UE4 着色器条目", nOk);
    }

    static readonly Dictionary<string, int> LSLG_FREQ = new() { ["SV"] = 0, ["SH"] = 1, ["SD"] = 2, ["SP"] = 3, ["SG"] = 4, ["SC"] = 5 };
    static readonly string[] FreqTag = { "SV", "SH", "SD", "SP", "SG", "SC" };
    static readonly string[] FreqSt = { "vs", "hs", "ds", "ps", "gs", "cs" };
    static void ScanUeArchive(string path, Mem data, Ctx x, Func<byte[], long, byte[]> oodle)
    {
        long off = 0;
        Mem Take(long size) { if (size < 0 || off + size > data.N) throw new PyValueError("着色器存档截断或越界"); var v = data.Sub(off, off + size); off += size; return v; }
        long Count() => Take(4).U32(0);
        Mem Array_(long size) { long nn = Count(); return Take(nn * size); }
        var recs = new List<(long at, long stored, long raw, int? freq)>();
        var old = UePak.LegacyLayout(data);
        UePak.V1 v1 = null;
        if (old != null) foreach (var (o, st, raw) in old.Value.ents) recs.Add((old.Value.b + o, st, raw, null));
        else if ((v1 = UePak.V1Layout(data)) != null) foreach (var (o, st, raw, fr) in v1.Ents) recs.Add((v1.Base + o, st, raw, fr));
        else
        {
            if (Count() != 2) throw new PyValueError("着色器存档版本不支持");
            foreach (long size in new long[] { 20, 20, 16 }) Array_(size);
            var entries = Array_(17);
            foreach (long size in new long[] { 16, 4 }) Array_(size);
            for (long k = 0; k + 17 <= entries.N; k += 17)
                recs.Add((off + (long)entries.U64(k), entries.U32(k + 8), entries.U32(k + 12), entries[k + 16]));
        }
        for (int i = 0; i < recs.Count; i++)
        {
            var (at, stored, raw, freq0) = recs[i]; int? freq = freq0;
            if (!(0 < raw && raw <= (64 << 20)) || !(0 < stored && stored <= raw) || at + stored > data.N) throw new PyValueError("着色器存档代码范围无效");
            byte[] record = data.Bytes(at, at + stored);
            if (stored != raw)
            {
                try { record = UePak.UnpackShader(record, raw, oodle); }
                catch (Exception e) { throw new PyValueError($"着色器存档记录解不开：{e.Message}"); }
            }
            if (freq == null) freq = StartsWith(record, "LSLG"u8) && record.Length >= 6 && LSLG_FREQ.TryGetValue(Latin1(record.AsSpan(4, 2)), out int fq) ? fq : null;
            string want = freq is >= 0 and <= 5 ? FreqTag[freq.Value] : null;
            if (record.Length != raw || want == null || !StartsWith(record, Encoding.ASCII.GetBytes("LSLG" + want))) throw new PyValueError("着色器存档记录长度或阶段不符");
            var rr = new List<Row>(); var bb = new Blobs(); string st = FreqSt[freq.Value];
            ScanAdj(path, Mem.Of(record), x, $"uearc{i:x}+", null, bb, rr);
            if (rr.Count != 1 || rr[0].St != st)
            {
                var got = UePak.Lslg(record); string key = got == null ? null : KeyOf(got.Value.ctl, got.Value.code);
                if (key == null || got.Value.tag != want) throw new PyValueError("着色器存档控制段与代码不能唯一配对");
                if (st == "cs" && !StartsWith(got.Value.code, CHDR4) && (U32(got.Value.ctl, 0x748) == 0 | U32(got.Value.ctl, 0x74c) == 0 | U32(got.Value.ctl, 0x750) == 0)) throw new PyValueError("着色器存档里的计算着色器没有线程组");
                rr = new List<Row> { new Row(key, st, $"{path}@uearc{i:x}+lslg", 0) }; bb = new Blobs(); bb.Put(key, got.Value.code, got.Value.ctl); x.Stat.Add("UE 存档条目按 LSLG 结构取");
            }
            x.Rows.AddRange(rr); foreach (var (k, code, ctl) in bb.L) x.Blobs.Put(k, code, ctl); x.Stat.Add("UE 存档条目");
        }
        x.Stat.Add("UE 着色器存档");
    }

    // ---------- zlib 流 ----------
    /// _zlib_try：→ (输出, 用掉的输入, 结局 "ok" / "far" / null)
    static unsafe (byte[] outp, long used, string res) ZlibTry(Mem mv, long i, long lim, byte[] zdict = null, long? want = null)
    {
        long s0 = zdict == null ? i : i + 2; lim = Math.Min(16L << 20, lim - s0);
        if (lim < 0) lim = 0;
        s0 = Math.Min(s0, mv.N); using var pin = mv.Pin(s0, s0 + lim);
        var z = Inflater.Run(pin.P, lim, zdict == null ? Inflater.Zlib : Inflater.Raw, zdict);
        if (z.Status < 0) return (null, 0, z.Err.Contains("too far back") ? "far" : null);
        long used = (s0 - i) + z.Used;
        if (z.Status == 0 && zdict == null) used = (s0 - i) + lim;
        int olen = z.Out.Count;
        if (olen == 0) return (null, 0, null);
        bool eof = z.Status == 1;
        if (zdict == null) return eof ? (z.Result(), used, "ok") : (null, 0, null);
        if (!eof) used = (s0 - i) + lim;
        if (want != null)
        {
            long w = want.Value;
            return w <= olen && olen <= w + Math.Max(256, w >> 10) ? (z.Out.B.AsSpan(z.Out.Start, (int)w).ToArray(), used, "ok") : (null, 0, null);
        }
        var outb = z.Result();
        var tail = mv.Span(i + used, i + used + 4);
        Span<byte> ad = stackalloc byte[4]; BinaryPrimitives.WriteUInt32BigEndian(ad, Checksums.Adler32(outb));
        return eof && tail.SequenceEqual(ad) ? (outb, used + 4, "ok") : (null, 0, null);
    }
    static (long us, long end)? ChainHdr(Mem data, long i)
    {
        if (i < 6) return null;
        long us = data.U32(i - 6), cs = data.U16(i - 2);
        return 2 < cs && i + cs <= data.N && 0 < us && us <= (16 << 20) ? (us, i + cs) : null;
    }
    static void ScanZlib(string path, Mem data, Ctx x, long lo = 0, long hi = -1, long warm = 0)
    {
        int nz = 0, n = 0, nc = 0; if (hi < 0) hi = data.N;
        var got = new List<(long s, long e, byte[] o)>(); var far = new List<long>();
        long b0 = Math.Max(0, lo - warm);
        var win = data.Sub(b0, hi + 1);
        var cset = new SortedSet<long>();
        foreach (var h in new[] { new byte[] { 0x78, 0xda }, new byte[] { 0x78, 0x9c }, new byte[] { 0x78, 0x01 } }) foreach (long c in win.FindAll(h)) cset.Add(c);
        long skipTo = -1;
        foreach (long c in cset)
        {
            long i = b0 + c;
            if (i < skipTo) continue;
            var (o, used, res) = ZlibTry(data, i, data.N);
            if (res == "ok") { got.Add((i, i + used, o)); skipTo = i + Math.Max(2, used); }
            else if (res == "far" || (res == null && ChainHdr(data, i) != null)) far.Add(i);
        }
        const long CHAIN_GAP = 32;
        var starts = got.Select(g => g.s).ToList();
        foreach (long i in far)
        {
            int k = UpperBound(starts, i) - 1;
            (long s, long e, byte[] o)? prev = k >= 0 ? got[k] : null;
            if (prev != null && prev.Value.e > i) continue;
            if (prev == null || i - prev.Value.e > CHAIN_GAP) { x.Stat.Add("回指过远的假起点（不在块链上）"); continue; }
            var own = ChainHdr(data, i);
            if (!(own != null && i - prev.Value.e == 6) && data.Sub(i + 6, i + 7).All.SequenceEqual(new byte[] { 0x78 }) && ChainHdr(data, i + 6) != null) { x.Stat.Add("回指过远的假起点（块头里的 78 xx）"); continue; }
            long lim = k + 1 < starts.Count ? starts[k + 1] : data.N;
            byte[] w = prev.Value.o; int kk = k;
            while (w.Length < 32768 && kk > 0 && got[kk].s - got[kk - 1].e <= CHAIN_GAP) { kk--; w = Concat(got[kk].o, w); }
            if (w.Length > 32768) w = w.AsSpan(w.Length - 32768).ToArray();
            var h = ChainHdr(data, i);
            (byte[] o, long used, string res) t = h != null && h.Value.end <= lim ? ZlibTry(data, i, h.Value.end, w, h.Value.us) : ZlibTry(data, i, lim, w);
            if (t.res == "ok" && t.o != null && t.o.Length > 0)
            {
                got.Insert(k + 1, (i, i + t.used, t.o)); starts.Insert(k + 1, i); nc++;
            }
            else if (i >= lo && !(own != null && ChainHdr(data, prev.Value.s) is { } ph && ph.end == i - 6))
                x.Stat.Add("回指过远的假起点（紧跟前块但不在块链上）");
            else if (i >= lo)
            {
                x.Stat.Add("【红】zlib 块续解失败");
                if (x.Stat["【红】zlib 块续解失败"] <= 5) Err($"【红】zlib 块续解失败：{path}@{Hx(i)}（紧跟前块 {i - prev.Value.e} 字节，接前块窗口续解仍失败）");
            }
        }
        got.Sort((a, b) => a.s.CompareTo(b.s));
        byte[] tail = Array.Empty<byte>();
        foreach (var (i, e, o) in got)
        {
            if (i >= lo)
            {
                nz++; var buf = Concat(tail, o);
                HashSet<long> own = null;
                var om = Mem.Of(o);
                if (om.Contains("HCPS"u8)) { own = new HashSet<long>(); foreach (long c in ScanSpch($"{path}@z{Hx(i)}", om, x)) own.Add(tail.Length + c); }
                var bm = Mem.Of(buf);
                if (bm.Contains(CTLMAGIC4)) n += ScanAdj(path, bm, x, $"z{Hx(i)}+", own);
            }
            tail = o.Length > 0x12000 ? o.AsSpan(o.Length - 0x12000).ToArray() : o;
        }
        if (nz > 0) x.Stat.Add("zlib 流", nz);
        if (nc > 0) x.Stat.Add("zlib 块续解（接前块窗口）", nc);
        if (n > 0) x.Stat.Add("zlib 里的着色器", n);
    }
    static int UpperBound(List<long> a, long v) { int lo = 0, hi = a.Count; while (lo < hi) { int m = (lo + hi) >> 1; if (a[m] <= v) lo = m + 1; else hi = m; } return lo; }
    static byte[] Concat(byte[] a, byte[] b) { if (a.Length == 0) return b; var r = new byte[a.Length + b.Length]; Buffer.BlockCopy(a, 0, r, 0, a.Length); Buffer.BlockCopy(b, 0, r, a.Length, b.Length); return r; }

    // ---------- SHAD（暴雪排列表） ----------
    static List<(string name, List<string> vals)> ShadTable(Mem data)
    {
        if (!data.Eq(0, "SHADSHAD"u8) || !data.Eq(0x1c, "TXT[TXT["u8)) return null;
        long o = 0x1c; long n = data.U32(o + 8);
        var offs = new long[n]; for (long i = 0; i < n; i++) offs[i] = data.U32(o + 28 + 4 * i);
        long sb = o + data.U32(o + 20);
        var strs = new List<string>();
        foreach (long xo in offs) { long e = data.Find(new byte[] { 0 }, sb + xo); if (e < 0) throw new PyValueError("subsection not found"); strs.Add(Latin1(data.Span(sb + xo, e))); }
        long p = data.Find("SYM[SYM["u8, sb); if (p < 0) throw new PyValueError("subsection not found");
        long m = data.U32(p + 8); var outl = new List<(string, List<string>)>(); long q = p;
        for (long k = 0; k < m; k++)
        {
            q = data.Find("SYM "u8, q + 4); if (q < 0) throw new PyValueError("subsection not found");
            long name = data.U32(q + 4), nv = data.U32(q + 8);
            var vals = new List<string>(); for (long v = 0; v < nv; v++) vals.Add(strs[(int)data.U32(q + 28 + 4 * v)]);
            outl.Add((strs[(int)name], vals));
        }
        return outl;
    }
    static string ShadTag(List<(string name, List<string> vals)> table, long i)
    {
        var order = SHAD_MSB ? Enumerable.Reverse(table).ToList() : table; var d = new Dictionary<string, string>();
        foreach (var (name, vals) in order) { long nv = Math.Max(1, vals.Count); d[name] = vals.Count > 0 ? vals[(int)(i % nv)] : ""; i /= nv; }
        return string.Join(",", table.Select(t => $"{t.name}={d[t.name]}"));
    }
    static void ScanBlob(string path, Mem data, Ctx x)
    {
        List<(string, List<string>)> shad;
        try { shad = ShadTable(data); }
        catch (Exception) { shad = null; x.Stat.Add("SHAD 排列表解析失败"); }
        int n0 = x.Rows.Count;
        ScanBlob_(path, data, x);
        if (shad == null) return;
        long perm = 1; foreach (var (_, vals) in shad) perm *= Math.Max(1, vals.Count);
        var idx = Enumerable.Range(n0, x.Rows.Count - n0).ToList();
        long AdjOff(int j) { var s = x.Rows[j].Src; int k = s.LastIndexOf("@adj", StringComparison.Ordinal); return k >= 0 ? Convert.ToInt64(s.Substring(k + 4), 16) : -1; }
        var neu = idx.OrderBy(AdjOff).ToList();   // 稳定排序（同 Python sorted）
        if (neu.Count != perm || neu.Any(j => !x.Rows[j].Src.Contains("@adj"))) { x.Stat.Add("SHAD 排列数与代码记录数不符（不配对）"); return; }
        for (int i = 0; i < neu.Count; i++)
        {
            int j = neu[i]; var r = x.Rows[j]; var s = r.Src; s = s.Substring(0, s.LastIndexOf("@adj", StringComparison.Ordinal));
            x.Rows[j] = new Row(r.Key, r.St, $"{s}@shad{i}|{ShadTag(shad, i)}", i);
        }
        x.Stat.Add("SHAD 包");
    }
    static void ScanBlob_(string path, Mem data, Ctx x)
    {
        var owned = new HashSet<long>();
        if (data.Eq(0, "BAHS"u8) && data.N > 0x20) owned.UnionWith(ScanBahs(path, data, x));
        if (data.Eq(0, "SDF\0"u8)) owned.UnionWith(ScanSdf(path, data, x));
        owned.UnionWith(ScanNxfs(path, data, x));
        owned.UnionWith(ScanOffhdr(path, data, x));
        owned.UnionWith(ScanSpch(path, data, x));
        if (RAW && (data.Find(BNSH8) < 0 || path.StartsWith("nso:"))) ScanRaw(path, data, x);
        int k = 0;
        foreach (long o in data.FindAll(BNSH8))
        {
            int kk = k++;
            long size = data.U32(o + 0x1c); long end = 0 < size && size <= data.N - o ? o + size : data.N;
            if (end - o < 0x64 || !data.Eq(o + 0x60, "grsc"u8)) { x.Stat.Add("BNSH 无 grsc"); continue; }
            var b = data.Sub(o, end);
            List<(int v, string st, byte[] code, byte[] ctl, long co)> codes;
            try { codes = BnshCodes(b); }
            catch (Exception) { x.Stat.Add("BNSH 解析失败"); continue; }
            if (codes == null) { x.Stat.Add("BNSH 无 grsc"); continue; }
            x.Stat.Add("BNSH");
            foreach (var (v, st, code, ctl, co) in codes)
            {
                owned.Add(o + co); var key = KeyOf(ctl, code);
                if (key == null) { x.Stat.Add("控制段与机器码长度对不上"); continue; }
                x.Rows.Add(new Row(key, st, $"{path}#{kk}", v));
                x.Blobs.Put(key, code, ctl);
            }
        }
        ScanAdj(path, data, x, "adj", owned);
    }

    // ---------- zstd 字典 ----------
    static readonly byte[] ZDICT_MAGIC = { 0x37, 0xa4, 0x30, 0xec };
    const int ZSTD_BLOCK_IN = (128 << 10) + 3 + 18;
    static void LoadZdicts(string d)
    {
        var m = new Dictionary<uint, byte[]>();
        if (d != null && Directory.Exists(d))
            foreach (var f in Directory.EnumerateFiles(d))
            {
                var name = Path.GetFileName(f);
                if (name.EndsWith(".zsdict") && uint.TryParse(name.Substring(0, name.Length - 7), out uint id)) m[id] = File.ReadAllBytes(f);
            }
        lock (Zstd.Dicts) Zstd.Dicts = m;
    }
    static unsafe bool HeadHasDict(byte[] h)
    {
        var hh = h.AsSpan(0, Math.Min(18, h.Length));
        if (!StartsWith(hh, ZSTDMAGIC)) return false;
        fixed (byte* p = hh) return Zstd.DictIdFromFrame(p, hh.Length) != 0;
    }
    static unsafe long FindZsdicts(List<string> roots, string outd, int ioJ)
    {
        long n = 0; Directory.CreateDirectory(outd);
        var trees = roots.Select(RomfsList.Scan).ToList();
        var paths = new List<string>();
        foreach (var t in trees) foreach (var (dp, _, fn) in t.Walk()) foreach (var f in fn) paths.Add(PyPath.Join(dp, f));
        var hd = new Dictionary<string, byte[]>();
        foreach (var t in trees) foreach (var e in RomfsList.Heads(t).Files()) if (e.Error == null && e.Head != null) hd[e.Path] = e.Head;
        if (!Directory.EnumerateFileSystemEntries(outd).Any() && !hd.Values.Any(HeadHasDict)) return 0;
        bool Maybe(string p)
        {
            if (!hd.TryGetValue(p, out var h)) return true;
            return StartsWith(h, ZDICT_MAGIC) || StartsWith(h, "SARC"u8) || (StartsWith(h, ZSTDMAGIC) && !HeadHasDict(h));
        }
        paths = paths.Where(Maybe).ToList();
        List<byte[]> Dicts(string p)
        {
            var r = new List<byte[]>();
            try
            {
                if (RomfsList.FileSize(p) > 8 << 20) return r;
                byte[] b;
                using (var f = RomfsList.OpenFile(p))
                {
                    b = f.Read(ZSTD_BLOCK_IN);
                    if (StartsWith(b, ZSTDMAGIC))
                    {
                        uint did; fixed (byte* q = b) did = Zstd.DictIdFromFrame(q, b.Length);
                        if (did == 0 && !Zstd.Head(b).AsSpan().SequenceEqual("SARC"u8)) return r;
                    }
                    b = Concat(b, f.ReadAll());
                }
                if (StartsWith(b, ZDICT_MAGIC)) { r.Add(b); return r; }
                if (StartsWith(b, ZSTDMAGIC))
                {
                    uint did; fixed (byte* q = b) did = Zstd.DictIdFromFrame(q, b.Length);
                    if (did == 0)
                    {
                        try { b = Zstd.Dec(Mem.Of(b)); }
                        catch (Exception) { return r; }
                    }
                }
                if (StartsWith(b, "SARC"u8)) foreach (var (_, m) in Sarc.Members(Mem.Of(b))) if (m.Eq(0, ZDICT_MAGIC)) r.Add(m.ToArray());
            }
            catch (Exception) { }
            return r;
        }
        var results = new List<byte[]>[paths.Count];
        Parallel.For(0, paths.Count, new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, ioJ) }, i => results[i] = Dicts(paths[i]));
        foreach (var ds in results)
            foreach (var d in ds)
            {
                uint did = Zstd.DictIdFromDict(d);
                string fp = Path.Combine(outd, $"{did}.zsdict");
                if (did != 0 && !File.Exists(fp)) { File.WriteAllBytes(fp, d); n++; }
            }
        return n;
    }

    static void ScanZstdFrames(string path, Mem data, Ctx x, long lo = 0, long hi = -1)
    {
        if (hi < 0) hi = data.N; long i = lo; int n = 0;
        for (; ; )
        {
            i = data.Find(ZSTDMAGIC, i, hi);
            if (i < 0) break;
            (byte[] outp, long cs)? fr;
            try { fr = Zstd.Frame(data, i); }
            catch (Exception) { fr = null; }
            if (fr == null) { i += 4; continue; }
            var (o, cs) = fr.Value; n++;
            var om = Mem.Of(o);
            if (om.Contains(CTLMAGIC4) || om.Eq(0, "SARC"u8) || om.Eq(0, "Yaz0"u8) || om.Eq(0, "BAHS"u8)) Visit($"{path}@zs{Hx(i)}", om, x, 1, false);
            i += cs;
        }
        if (n > 0) x.Stat.Add("内嵌 zstd 帧", n);
    }

    static void ScanNsoZstd(string path, Mem img, Ctx x)
    {
        var zd = NsoZstd.Dicts(img);
        if (zd.Count == 0) return;
        lock (Zstd.Dicts) foreach (var kv in zd) Zstd.Dicts[kv.Key] = kv.Value;
        x.Stat.Add("主程序内嵌 zstd 字典", zd.Count); long i = img.Find(ZSTDMAGIC);
        while (i >= 0)
        {
            (byte[] outp, long cs)? fr;
            try { fr = Zstd.Frame(img, i); }
            catch (Exception) { fr = null; }
            var sh = fr == null ? null : NsoZstd.FrameShader(fr.Value.outp);
            string key = sh != null && sh != NsoZstd.Bad ? KeyOf(sh.Ctl, sh.Code) : null;
            if (key != null)
            {
                x.Rows.Add(new Row(key, sh.St, $"{path}@zs{Hx(i)}", 0)); x.Blobs.Put(key, sh.Code, sh.Ctl); x.Stat.Add("主程序 zstd 着色器帧");
            }
            else if (sh != null) x.Stat.Add("主程序 zstd 着色器帧对不上（丢弃）");
            i = img.Find(ZSTDMAGIC, i + (fr != null ? fr.Value.cs : 4));
        }
    }

    static void ScanCrilayla(string path, Mem data, Ctx x, long lo = 0, long hi = -1)
    {
        if (hi < 0) hi = data.N; long i = lo; int n = 0;
        for (; ; )
        {
            i = data.Find("CRILAYLA"u8, i, hi);
            if (i < 0) break;
            long us = data.U32(i + 8), ho = data.U32(i + 12); long tot = 0x10 + ho + 0x100;
            if (us > (512 << 20) || i + tot > data.N) { x.Stat.Add("CRILAYLA 头不对"); i += 8; continue; }
            long cap = 0x100 + us; var outb = new byte[cap]; long r = NxLz.Crilayla(data.Span(i, i + tot), outb);
            if (r < 0) { x.Stat.Add("CRILAYLA 失败"); i += 8; continue; }
            n++; Visit($"{path}@cri{Hx(i)}", Mem.Of(r == cap ? outb : outb.AsSpan(0, (int)r).ToArray()), x, 1, false); i += tot;
        }
        if (n > 0) x.Stat.Add("CRILAYLA", n);
    }

    // nxdecomp
    static readonly byte[] GZ = { 0x1f, 0x8b, 0x08 }, XZ = { 0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00 }, LZ4F = { 0x04, 0x22, 0x4d, 0x18 };
    static unsafe (byte[] o, long cs)? GzipDec(Mem b, long i)
    {
        if (!b.Eq(i, GZ)) return null;
        long n = Math.Min(b.N - i, NxLz.MaxOut);
        using var pin = b.Pin(i, i + n);
        var z = Inflater.Run(pin.P, n, Inflater.Gzip, default, NxLz.MaxOut);
        if (z.Status != 1 || z.Out.Count == 0) return null;
        return (z.Result(), z.Used);
    }
    static (byte[] o, long cs)? XzDec(Mem b, long i)
    {
        if (!b.Eq(i, XZ)) return null;
        byte[] o; bool eof; long used;
        try { o = LzmaDec.Xz(b.Span(i, i + NxLz.MaxOut), NxLz.MaxOut, out eof, out used); }
        catch (LzmaError) { return null; }
        if (!eof || o.Length == 0) return null;
        return (o, used);
    }
    static (byte[] o, long cs)? Lz4fDec(Mem b, long i)
    {
        if (!b.Eq(i, LZ4F)) return null;
        try
        {
            var r = Lz4Frame.Decode(b.Span(i, i + NxLz.MaxOut), NxLz.MaxOut);
            if (r == null || r.Value.data.Length == 0) return null;
            return r;
        }
        catch (Exception) { return null; }
    }
    static byte[] LzmaAloneDec(Mem b)
    {
        if (b.N < 13 || b[0] >= 225) return null;
        long dsz = b.U32(1); ulong usz = b.U64(5);
        long a = dsz & (dsz - 1);
        if (dsz < 4096 || (a != 0 && (a & (a - 1)) != 0)) return null;
        if (usz != ulong.MaxValue && usz > NxLz.MaxOut) return null;
        byte[] o;
        try { o = LzmaDec.Alone(b.Span(0, b.N), NxLz.MaxOut); }
        catch (LzmaError) { return null; }
        if (usz != ulong.MaxValue && (ulong)o.Length != usz) return null;
        return o.Length > 0 ? o : null;
    }
    static (string name, byte[] data)? DecompHead(Mem b)
    {
        var m = b.Span(0, 6);
        if (StartsWith(m, GZ)) { var r = GzipDec(b, 0); return r != null ? ("gzip", r.Value.o) : null; }
        if (m.SequenceEqual(XZ)) { var r = XzDec(b, 0); return r != null ? ("xz", r.Value.o) : null; }
        if (StartsWith(m, LZ4F)) { var r = Lz4fDec(b, 0); return r != null ? ("LZ4 帧", r.Value.o) : null; }
        if (StartsWith(m, "Yay0"u8)) { var r = NxLz.Yay0(b.All); return r != null ? ("Yay0", r) : null; }
        if (m.Length >= 1 && (m[0] == 0x10 || m[0] == 0x11)) { var r = NxLz.Lz1x(b.All); return r != null ? ($"LZ{m[0]:x}", r) : null; }
        if (m.Length >= 1 && m[0] == 0x5d && !m.Slice(1, Math.Min(4, m.Length - 1)).SequenceEqual(new byte[4])) { var r = LzmaAloneDec(b); return r != null ? ("LZMA", r) : null; }
        return null;
    }
    static void ScanStreams(string path, Mem data, Ctx x, long lo = 0, long hi = -1)
    {
        if (hi < 0) hi = data.N;
        var streams = new (byte[] mg, string name, Func<Mem, long, (byte[] o, long cs)?> dec)[] { (GZ, "gzip", GzipDec), (XZ, "xz", XzDec), (LZ4F, "LZ4 帧", Lz4fDec) };
        foreach (var (mg, name, dec) in streams)
        {
            long i = lo; int n = 0;
            for (; ; )
            {
                i = data.Find(mg, i, hi);
                if (i < 0) break;
                var r = dec(data, i);
                if (r == null) { i += mg.Length; continue; }
                var (o, cs) = r.Value; n++; Visit($"{path}@{name}{Hx(i)}", Mem.Of(o), x, 1, false); i += Math.Max(cs, mg.Length);
            }
            if (n > 0) x.Stat.Add($"内嵌 {name}", n);
        }
    }

    // ---------- Oodle：手机上没有宿主工具模式（Python 版在没有宿主时同样抛 RuntimeError，由各处按「读不了」计） ----------
    static byte[] PkzOodle(byte[] data, long size)
    {
        throw new PyRuntimeError("没有 Mac 宿主：设 DM_OODLE_HOST=<build/s2arm-host>（make host 编出）");
    }
    internal static byte[] Oodle(byte[] data, long size) => PkzOodle(data, size);
    internal static bool CodeOkPub(ReadOnlySpan<byte> code, ReadOnlySpan<byte> ctl) => CodeOk(code, ctl);
    static byte[] PkzZstd(byte[] data, long size) => PkzZstdImpl(data, size);
    static unsafe byte[] PkzZstdImpl(byte[] data, long size)
    {
        var buf = new byte[size]; nuint n;
        fixed (byte* o = buf) fixed (byte* s = data) n = Zstd.Decompress(o, size, s, data.Length);
        if (Zstd.IsErr(n) || n != (nuint)size) throw new PyValueError("解压长度或 Zstandard 帧无效");
        return buf;
    }

    static bool VendorArc(string path, Mem data, Ctx x, int depth, bool inPkz)
    {
        var m = Vendor.Recognize(data);
        if (m == null || depth >= 6) return false;
        string name = m;
        try
        {
            var ms = Vendor.Members(name, data, PkzOodle);
            if (ms == null) { x.Stat.Add($"{name} 加密 / 不支持的变体（未解）"); return true; }
            x.Stat.Add(name);
            foreach (var (nm, b) in ms) { x.Stat.Add($"{name} 成员"); Visit(nm.Length > 0 ? $"{path}//{nm}" : $"{path}@{name}", Mem.Of(b), x, depth + 1, true, inPkz); }
        }
        catch (Exception e) when (e is PyValueError || e is PyStructError || e is ZlibError || e is PyRuntimeError)
        {
            x.Stat.Add($"{name} 读不了"); Err($"{name}：{path} 读不了（{e.Message}）");
        }
        return true;
    }

    static void Visit(string path, Mem data, Ctx x, int depth = 0, bool zl = true, bool inPkz = false)
    {
        var magic = data.Span(0, 4).ToArray();
        List<(int i, string name, long offset, long size)> datMembers = null;
        bool magicCleared = false;
        if (magic.AsSpan().SequenceEqual("DAT\0"u8) && !inPkz)
        {
            try { datMembers = Pkz.DatEntries(data); }
            catch (Pkz.FormatError) { magicCleared = true; }
        }
        bool isPkzl = !magicCleared && magic.AsSpan().SequenceEqual("pkzl"u8), isDat = !magicCleared && magic.AsSpan().SequenceEqual("DAT\0"u8);
        if (isPkzl || isDat || (inPkz && Pkz.StageOf(magic) != null && !magicCleared))
        {
            try
            {
                if (depth >= 6) throw new Pkz.FormatError("PKZ / DAT 嵌套超过 6 层");
                if (isPkzl)
                {
                    var entries = Pkz.Entries(data, true); x.Stat.Add("PKZ");
                    for (int i = 0; i < entries.Count; i++)
                    {
                        var member = entries[i];
                        var payload = Pkz.Read(data, member, PkzZstd, PkzOodle); x.Stat.Add("PKZ 成员");
                        if (Pkz.IsOodle(member.Compression)) x.Stat.Add("PKZ Oodle 成员（游戏解码器解出）");
                        Visit($"{path}//{member.Name}@pkz{i}", Mem.Of(payload), x, depth + 1, true, true);
                    }
                }
                else if (isDat)
                {
                    var entries = datMembers ?? Pkz.DatEntries(data); x.Stat.Add("DAT");
                    foreach (var (i, name, offset, size) in entries)
                    {
                        x.Stat.Add("DAT 成员");
                        if (size == 0) { x.Stat.Add("DAT 空成员"); continue; }
                        Visit($"{path}//{name}@dat{i}", data.Sub(offset, offset + size), x, depth + 1, true, true);
                    }
                }
                else
                {
                    var (stage, ctl, code) = Pkz.Shader(data); var key = KeyOf(ctl, code);
                    if (key == null) throw new Pkz.FormatError("着色器运行时键无效");
                    x.Rows.Add(new Row(key, stage, path, 0)); x.Blobs.Put(key, code, ctl); x.Stat.Add("PKZ/DAT 着色器");
                }
            }
            catch (Pkz.FormatError e)
            {
                x.Stat.Add("【红】PKZ/DAT 解析失败");
                Err($"【红】PKZ/DAT 抽取：{path}：{e.Message}");
            }
            return;
        }
        if (VendorArc(path, data, x, depth, inPkz)) return;
        if (data.Eq(0, ZSTDMAGIC))
        {
            // 解出的整份放原生内存、子树扫完即放（留存的着色器字节都是复制出来的）：做成托管大数组时要等 2 代 GC 才收、收了也不立刻还系统，峰值是活集的两三倍
            NativeBuf dz;
            try { dz = Zstd.DecNative(data); x.Stat.Add("zstd"); }
            catch (Exception) { x.Stat.Add("zstd 失败"); return; }
            using (dz) VisitTail(path, dz.M, x, depth, zl, inPkz, magic, true);
            return;
        }
        VisitTail(path, data, x, depth, zl, inPkz, magic, false);
    }
    static void VisitTail(string path, Mem data, Ctx x, int depth, bool zl, bool inPkz, byte[] magic, bool whole)
    {
        if (data.Eq(0, "Yaz0"u8))
        {
            whole = true;
            try { data = Mem.Of(NxLz.Yaz0(data.All)); }
            catch (Exception) { x.Stat.Add("Yaz0 失败"); return; }
        }
        if (depth < 6)
        {
            var r = DecompHead(data);
            if (r != null) { x.Stat.Add(r.Value.name); Visit($"{path}@{r.Value.name}", Mem.Of(r.Value.data), x, depth + 1, zl, inPkz); return; }
        }
        if (data.Eq(0, "SARC"u8) && depth < 6)
        {
            List<(string name, Mem data)> arc;
            try { arc = Sarc.Members(data); }
            catch (Exception) { x.Stat.Add("SARC 失败"); return; }
            foreach (var (name, b) in arc) Visit(path + "//" + name, b, x, depth + 1, true, inPkz);
            return;
        }
        if (magic.AsSpan().SequenceEqual("MDB1"u8) && depth < 6)
        {
            Mdb1 arc = null;
            try { arc = new Mdb1(new MemReader(data)); }
            catch (PyValueError) { }
            if (arc != null) { Mdb1Visit(path, arc, x, depth); return; }
        }
        x.Stat.Add("叶子文件"); ScanBlob(path, data, x);
        if (data.Contains("LSLGS"u8)) ScanUe(path, data, x);
        if (zl && depth == 0 && !whole && !data.Contains(BNSH8) && !data.Eq(0, "BAHS"u8))
        {
            ScanZlib(path, data, x); ScanZstdFrames(path, data, x); ScanCrilayla(path, data, x); ScanStreams(path, data, x);
        }
    }

    static void Mdb1Visit(string path, Mdb1 arc, Ctx x, int depth = 0)
    {
        int n0 = x.Rows.Count;
        try
        {
            foreach (var (did, nm, blob) in arc.Entries())
            {
                if (blob.Length == 0) continue;
                Visit($"{path}//{nm ?? $"entry{did}"}", Mem.Of(blob), x, depth + 1);
            }
        }
        catch (Exception e)
        {
            x.Stat.Add("【红】MDB1 条目解不出");
            Err($"【红】MDB1 归档条目解不出：{path}（{PyTypeName(e)}：{e.Message}）"); return;
        }
        x.Stat.Add("MDB1 归档"); x.Stat.Add("MDB1 着色器条目", x.Rows.Count - n0);
    }
    static string PyTypeName(Exception e) => e switch
    {
        PyStructError => "error", PyIndexError => "IndexError", PyKeyError => "KeyError", PyUnicodeError => "UnicodeDecodeError", PyValueError => "ValueError",
        PyRuntimeError => "RuntimeError", ZlibError => "error", LzmaError => "LZMAError", Lz4Error => "LZ4BlockError", FileNotFoundException => "FileNotFoundError",
        IOException => "OSError", PyOSError => "OSError", IndexOutOfRangeException => "IndexError", _ => e.GetType().Name
    };

    // ---------- 顶层文件分类 ----------
    static string TopWwise(string p)
    {
        byte[] h; long n;
        try { using (var f = RomfsList.OpenFile(p)) h = f.Read(12); n = RomfsList.FileSize(p); }
        catch (IOException) { return null; }
        if (h.Length < 12) return null;
        uint a = BinaryPrimitives.ReadUInt32LittleEndian(h.AsSpan(4)), b = BinaryPrimitives.ReadUInt32LittleEndian(h.AsSpan(8));
        if (StartsWith(h, "AKPK"u8) && b == 1 && 0 < a && a + 8L <= n) return "AKPK";
        if (StartsWith(h, "BKHD"u8) && 0 < b && b < 0x200 && 0 < a && a + 8L <= n) return "BKHD";
        return null;
    }
    static bool SkipWwise(string root, string p, Ctx x)
    {
        var w = TopWwise(p);
        if (w == null || WWISE_AUDIT) return false;
        x.Stat.Add("Wwise 音频包不扫"); x.Stat.Add("Wwise 音频包不扫（字节）", RomfsList.FileSize(p));
        Err($"跳过 Wwise 音频包（{w}）：{Rel(p, root)}\t{RomfsList.FileSize(p)} 字节");
        return true;
    }
    static readonly long BIG = long.TryParse(Environment.GetEnvironmentVariable("NXSH_BIG"), out var v) && v > 0 ? v : 128L << 20;   // 大文件的界；环境变量只给单测把界调低
    static bool BigSplit(string p)
    {
        byte[] m;
        try
        {
            if (RomfsList.FileSize(p) <= BIG) return false;
            using var f = RomfsList.OpenFile(p); m = f.Read(0x80);
        }
        catch (IOException) { return false; }
        var mm = Mem.Of(m);
        return !(mm.Eq(0, ZSTDMAGIC) || mm.Eq(0, "Yaz0"u8) || mm.Eq(0, "SARC"u8) || mm.Eq(0, "pkzl"u8)) && Vendor.Recognize(mm) == null;
    }
    const string READ_RED = "【红】文件读不了"; const int READ_RED_SHOW = 3;
    static string Rel(string p, string root) => PyPath.RelPath(p, root);

    // ---------- 工作任务 ----------
    static Ctx Work(Ctx x, string root, List<string> files, Action tick)
    {
        foreach (var p in files)
        {
            tick?.Invoke();
            if (Cancelled) break;
            if (SkipWwise(root, p, x)) continue;
            Mem data; NativeBuf nb = null;
            try
            {
                byte[] head4; using (var f = RomfsList.OpenFile(p)) head4 = f.Read(4);
                bool pk = head4.AsSpan().SequenceEqual("pkzl"u8);
                if (head4.AsSpan().SequenceEqual("MDB1"u8))
                {
                    x.Stat.Add("顶层文件");
                    using var f = RomfsList.OpenFile(p);
                    Mdb1 arc;
                    try { arc = new Mdb1(new FileReader(f)); }
                    catch (PyValueError e)
                    {
                        x.Stat.Add("【红】MDB1 解析失败");
                        Err($"【红】MDB1 归档解析失败：{Rel(p, root)}（{e.Message}）"); continue;
                    }
                    Mdb1Visit(Rel(p, root), arc, x);
                    continue;
                }
                if (pk)
                {
                    using var mm = RomfsList.MapFile(p);
                    x.Stat.Add("顶层文件"); Visit(Rel(p, root), mm.M, x);
                    continue;
                }
                if (BigSplit(p))
                {
                    using var mm = RomfsList.MapFile(p);
                    x.Stat.Add("顶层文件"); x.Stat.Add("叶子文件"); ScanBlob(Rel(p, root), mm.M, x); continue;
                }
                // 读进原生内存、扫完即放：做成托管数组时每个文件一份大数组等 2 代 GC 收，峰值是活集的两倍多
                nb = RomfsList.ReadNative(p);
                data = nb.M;
            }
            catch (Exception e) when (!(e is PyStructError) || true)
            {
                if (e is OutOfMemoryException) throw;
                x.Stat.Add(READ_RED);
                if (x.Stat[READ_RED] <= READ_RED_SHOW) Err($"【红】文件读不了：{Rel(p, root)}（{PyTypeName(e)}：{e.Message}）");
                continue;
            }
            using (nb) { x.Stat.Add("顶层文件"); Visit(Rel(p, root), data, x); }
        }
        return x;
    }
    static Ctx WorkZlib(Ctx x, string root, string p, long lo, long hi)
    {
        if (Cancelled) return x;
        using var mm = RomfsList.MapFile(p);
        var data = mm.M;
        if (!data.Eq(0, "BAHS"u8))
        {
            string r = Rel(p, root);
            ScanZlib(r, data, x, lo, hi, 16L << 20); ScanZstdFrames(r, data, x, lo, hi); ScanCrilayla(r, data, x, lo, hi); ScanStreams(r, data, x, lo, hi);
        }
        return x;
    }
    static Ctx WorkPak(Ctx x, string p, List<(string name, long h)> eos, byte[] key)
    {
        var pk = new UePak.Pak(p, key);
        try
        {
            foreach (var (name, eo) in eos)
            {
                if (Cancelled) break;
                NativeBuf nb;
                try { nb = pk.Read(eo, PkzOodle); }
                catch (UePak.Unsupported e)
                {
                    bool fatal = pk.Encrypted || e is UePak.Corrupt;
                    string counter = fatal ? "【红】pak 条目解码失败" : $"pak 条目不支持：{e.Message}";
                    x.Stat.Add(counter);
                    if (x.Stat[counter] <= 20) Err($"{(fatal ? "【红】" : "")}pak 条目不支持（{e.Message}）：{PyPath.Basename(p)}:{name}");
                    continue;
                }
                catch (Exception) { x.Stat.Add(pk.Encrypted || key != null ? "【红】pak 条目解码失败" : "pak 条目解码失败"); continue; }
                using var own = nb; var data = nb.M;   // 条目扫完即放
                if (name.ToLowerInvariant().EndsWith(".ushaderbytecode"))
                {
                    try { ScanUeArchive("pak:" + name, data, x, PkzOodle); }
                    catch (PyValueError e)
                    {
                        x.Stat.Add("【红】pak 条目解码失败");
                        Err($"【红】pak 着色器存档：{PyPath.Basename(p)}（{e.Message}）");
                    }
                }
                else Visit("pak:" + name, data, x, 0, pk.Legacy);
            }
        }
        finally { pk.Close(); }
        return x;
    }
    static Ctx WorkMembers(Ctx x, string root, string mod, (string p, object part) job)
    {
        try
        {
            foreach (var (nm, b) in Vendor.JobMembers(mod, job.p, job.part, PkzOodle))
            {
                if (Cancelled) break;
                x.Stat.Add($"{mod} 条目"); string where = $"{Rel(job.p, root)}//{nm}";
                var sh = mod == "hgpak" ? Hgpak.Shader(b) : null;
                if (sh == null) { Visit(where, Mem.Of(b), x, 1); continue; }
                var (ctl, code) = sh.Value; var key = KeyOf(ctl, code);
                if (key == null) throw new PyValueError($"{nm}：控制段 / 机器码长度对不上");
                x.Rows.Add(new Row(key, StartsWith(code, HDR4) ? (StageOfCode(code) ?? "cs") : "cs", where, 0));
                x.Blobs.Put(key, code, ctl); x.Stat.Add($"{mod} 着色器");
            }
        }
        catch (Exception e) when (e is PyValueError || e is PyRuntimeError)
        {
            x.Stat.Add("【红】厂商档案读不了"); Err($"【红】{mod}：{Rel(job.p, root)} 读不了（{e.Message}）");
        }
        return x;
    }
    static Ctx WorkKpka(Ctx x, List<RePak.Ent> es)
    {
        var fs = new Dictionary<string, RomFile>();
        try
        {
            foreach (var e in es)
            {
                if (Cancelled) break;
                if (!fs.TryGetValue(e.Path, out var f)) fs[e.Path] = f = RomfsList.OpenFile(e.Path);
                byte[] data;
                try { data = RePak.Read(f, e.Off, e.Csz, e.Usz, e.Attr); }
                catch (RePak.Unsupported u) { x.Stat.Add($"RE pak 条目不支持：{u.Message}"); continue; }
                catch (Exception) { x.Stat.Add("RE pak 条目解码失败"); continue; }
                var dm = Mem.Of(data);
                if (dm.Contains(CTLMAGIC4) || dm.Eq(0, "SARC"u8) || dm.Eq(0, "Yaz0"u8) || dm.Eq(0, "BAHS"u8) || dm.Eq(0, ZSTDMAGIC)) Visit($"kpka:{PyPath.Basename(e.Path)}@{e.H:x16}", dm, x, 0, false);
            }
        }
        finally { foreach (var f in fs.Values) f.Dispose(); }
        return x;
    }
    static Ctx WorkCasc(Ctx x, string cd, List<CascFlat.Ent> es)
    {
        foreach (var e in es)
        {
            if (Cancelled) break;
            byte[] data;
            try { data = CascFlat.Read(cd, e); }
            catch (Exception) { x.Stat.Add("CASC 解码失败"); continue; }
            Visit("casc:" + e.Path, Mem.Of(data), x);
        }
        return x;
    }

    // ---------- Unity ----------
    const string NO_TT = "Unity Shader 没有类型树可用（跳过）";
    static void UnityFile(char kind, string p, string root, Ctx x, UnityRes.Node[] tt)
    {
        void Entries(string name, Mem b)
        {
            foreach (var (pid, plat, si, i, ent) in UnityRes.ShaderEntries(b, tt, x.Stat))
            {
                var r = new Ctx { Stat = x.Stat, Blobs = x.Blobs };
                ScanBlob_("e", Mem.Of(ent), r);
                foreach (var row in r.Rows) x.Rows.Add(new Row(row.Key, row.St, $"unity:{name}@{Py.Hex(pid)}#{plat}.{si}", i));
            }
        }
        if (kind == 'b')
        {
            try
            {
                using var mm = RomfsList.MapFile(p);
                foreach (var (n, b) in UnityRes.IterBundle(mm.M))
                {
                    try { Entries($"{Rel(p, root)}//{n}", Mem.Of(b)); }
                    catch (Exception) { x.Stat.Add("UnityFS 包内文件不是序列化文件"); }
                }
            }
            catch (Exception error)
            {
                var m = System.Text.RegularExpressions.Regex.Match(error.Message, @"压缩方式 \d+（([^）]+)）");
                string reason = m.Success ? m.Groups[1].Value : "其他";
                x.Stat.Add($"UnityFS 解不开（{reason}）");
                return;
            }
            x.Stat.Add("UnityFS 资源包");
        }
        else
        {
            try { Entries(Rel(p, root), Mem.Of(RomfsList.ReadFile(p))); }
            catch (Exception) { x.Stat.Add("Unity 序列化文件解析失败"); }
        }
    }
    static Ctx WorkUnity(Ctx x, string root, char kind, string p, UnityRes.Node rt)
    {
        if (Cancelled) return x;
        var tt = new UnityRes.Node[] { rt };
        UnityFile(kind, p, root, x, tt);
        x.UnityTTObj = tt[0];
        return x;
    }
    static (List<Row> rows, Blobs blobs) ScanUnity(string root, List<string> files, Counter stat, Dictionary<string, byte[]> known, Runner pool)
    {
        var heads = new Dictionary<string, byte[]>();
        foreach (var p in files)
        {
            if (known != null && known.TryGetValue(p, out var h)) { heads[p] = h; continue; }
            try { using var f = RomfsList.OpenFile(p); heads[p] = f.Read(32); }
            catch (IOException) { }
        }
        byte[] H(string p) => heads.TryGetValue(p, out var h) ? h : Array.Empty<byte>();
        var bund = files.Where(p => UnityRes.IsBundle(H(p))).ToList();
        var data = new List<string>();
        foreach (var p in files)
        {
            var h = H(p);
            if (h.Length < 20 || UnityRes.IsBundle(h) || h[16] > 1) continue;
            uint version = BinaryPrimitives.ReadUInt32BigEndian(h.AsSpan(8));
            if (!(17 <= version && version <= 40)) continue;
            long declared;
            if (version < 22) declared = BinaryPrimitives.ReadUInt32BigEndian(h.AsSpan(4));
            else { if (h.Length < 32) continue; declared = (long)BinaryPrimitives.ReadUInt64BigEndian(h.AsSpan(24)); }
            if (declared != RomfsList.FileSize(p)) continue;
            data.Add(p);
        }
        if (bund.Count == 0 && data.Count == 0) return (new List<Row>(), new Blobs());
        var rb = pool.Map(bund.Select(p => (Func<Ctx, Ctx>)(x => WorkUnity(x, root, 'b', p, null))).ToList(), false);
        var rt = rb.Select(r => r.UnityTTObj as UnityRes.Node).FirstOrDefault(t => t != null);
        var redo = Enumerable.Range(0, rb.Count).Where(i => rb[i].Stat[NO_TT] != 0 && rt != null).ToList();
        var rr = pool.Map(redo.Select(i => (Func<Ctx, Ctx>)(x => WorkUnity(x, root, 'b', bund[i], rt))).ToList(), false);
        for (int k = 0; k < redo.Count; k++) rb[redo[k]] = rr[k];
        var rd = pool.Map(data.Select(p => (Func<Ctx, Ctx>)(x => WorkUnity(x, root, 'd', p, rt))).ToList(), false);
        if (rt == null)
        {
            rt = rd.Select(r => r.UnityTTObj as UnityRes.Node).FirstOrDefault(t => t != null);
            redo = Enumerable.Range(0, rd.Count).Where(i => rd[i].Stat[NO_TT] != 0 && rt != null).ToList();
            rr = pool.Map(redo.Select(i => (Func<Ctx, Ctx>)(x => WorkUnity(x, root, 'd', data[i], rt))).ToList(), false);
            for (int k = 0; k < redo.Count; k++) rd[redo[k]] = rr[k];
        }
        var rows = new List<Row>(); var blobs = new Blobs();
        foreach (var r in rb.Concat(rd))
        {
            rows.AddRange(r.Rows); stat.Update(r.Stat);
            foreach (var (k, code, ctl) in r.Blobs.L) blobs.Put(k, code, ctl);
        }
        return (rows, blobs);
    }

    static byte[] NsoImage(string p)
    {
        // 先算三段的长度、一次分配整份镜像，各段直接解 / 拷进各自位置（逐段新数组再拼接时，137 MB 镜像分配 397 MB）
        var b = File.ReadAllBytes(p); var m = Mem.Of(b);
        var seg = new (Mem raw, bool lz, long n)[3]; long tot = 0;
        for (int i = 0; i < 3; i++)
        {
            int off = 0x10 + 0x10 * i;
            uint fo = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(off)), sz = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(off + 8));
            uint csz = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(0x60 + 4 * i));
            var raw = m.Sub(fo, (long)fo + csz); bool lz = ((b[0xc] >> i) & 1) != 0;
            seg[i] = (raw, lz, lz ? sz : raw.N); tot += seg[i].n;
        }
        var img = new byte[tot]; long at = 0;
        foreach (var (raw, lz, n) in seg)
        {
            var dst = img.AsSpan((int)at, (int)n);
            if (lz) Lz4.BlockInto(raw.All, dst); else raw.All.CopyTo(dst);
            at += n;
        }
        return img;
    }

    // ---------- 进程池的替身：任务按提交顺序交回，着色器字节按提交顺序写进一份 .pk ----------
    internal sealed class Runner
    {
        public int Threads; public SrcWriter W; public Action<int> Done;
        internal readonly object Lk = new(); internal int Next;   // Next：下一个该写盘的任务号（Lk 下读写）
        /// pmap：跑一组任务，结果按提交顺序；flush=true 时各任务的着色器字节按提交顺序写盘（Python 各任务的 flush）。
        /// 任务的 Ctx 由这里建好传入：flush 时挂写盘顺位，任务轮到队首后边扫边写，不必整个任务的着色器字节攒到结束（一份 UE 着色器存档就是 580 MB）
        public List<Ctx> Map(List<Func<Ctx, Ctx>> tasks, bool flush)
        {
            var res = new Ctx[tasks.Count]; var ready = new bool[tasks.Count]; var lk = Lk;
            lock (lk) Next = 0;
            ExceptionDispatchHolder err = null;
            Parallel.For(0, tasks.Count, new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, Threads) }, (i, state) =>
            {
                Ctx c; var x = new Ctx();
                if (flush) x.Blobs.Lane = new Lane(this, i);
                try { c = tasks[i](x); }
                catch (Exception e) { lock (lk) err ??= new ExceptionDispatchHolder(e); state.Stop(); return; }
                lock (lk)
                {
                    res[i] = c; ready[i] = true;
                    if (flush)
                        while (Next < tasks.Count && ready[Next]) { W.Flush(res[Next].Blobs); res[Next].Blobs = null; Next++; }
                    Done?.Invoke(1);
                }
            });
            if (err != null) err.Throw();
            if (flush) lock (lk) for (; Next < tasks.Count; Next++) { W.Flush(res[Next].Blobs); res[Next].Blobs = null; }
            return res.ToList();
        }
    }
    /// 一个任务的写盘顺位：前面的任务都写完（Runner.Next 到本任务）之后，本任务已攒的着色器字节先写出，之后的直接写；
    /// 写盘端此时只有本任务在写（Runner 要等本任务交回才往后写），不用加锁。语义同「攒到任务结束再按序写」：
    /// 同键多份统一留 (控制段, 机器码) 字节序最小的那份（内存里 Blobs.Put 与写盘 SrcWriter.Write 同一规则）；同长度的已写出的原地改写
    internal sealed class Lane
    {
        readonly Runner r; readonly int i; bool live;
        public Lane(Runner r, int i) { this.r = r; this.i = i; }
        public bool Live(Blobs b)
        {
            if (live) return true;
            lock (r.Lk) if (r.Next != i) return false;
            live = true;
            foreach (var (k, code, ctl) in b.L) Put(k, code, ctl);
            b.L.Clear(); b.Idx.Clear();
            return true;
        }
        /// 写盘规则统一在 SrcWriter.Write：同键同内容只留一份，同键不同内容留 (控制段, 机器码) 字节序最小的那份（与写盘先后无关）
        public void Put(string k, byte[] code, byte[] ctl) => r.W.Write(k, code, ctl);
    }
    sealed class ExceptionDispatchHolder
    {
        readonly System.Runtime.ExceptionServices.ExceptionDispatchInfo e;
        public ExceptionDispatchHolder(Exception x) { e = System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(x); }
        public void Throw() => e.Throw();
    }

    /// srcpack 写端：u16 键长 | 键 | u32 控制段长 | u32 机器码长 | 控制段 | 机器码
    /// 同键多份内容时统一取 (控制段, 机器码) 字节序最小的那份——与任务划分、线程数、写盘先后无关（Python 版同一规则，见 srcpack.py 头注）
    internal sealed class SrcWriter : IDisposable
    {
        readonly string dir; FileStream f; readonly Dictionary<string, (long at, int cl, int dl, ulong h)> seen = new(StringComparer.Ordinal);
        public SrcWriter(string outdir) { dir = Path.Combine(outdir, "src"); }
        public void Flush(Blobs b) { if (b != null) foreach (var (key, code, ctl) in b.L) Write(key, code, ctl); }

        static ulong Hash(byte[] ctl, byte[] code)
        {
            ulong h = 14695981039346656037UL;
            foreach (var x in ctl) { h ^= x; h *= 1099511628211UL; }
            foreach (var x in code) { h ^= x; h *= 1099511628211UL; }
            return h;
        }
        /// (控制段, 机器码) 的字节序比较：先比控制段，再比机器码
        internal static int CmpRec(ReadOnlySpan<byte> ctl, ReadOnlySpan<byte> code, ReadOnlySpan<byte> octl, ReadOnlySpan<byte> ocode)
        {
            int c = ctl.SequenceCompareTo(octl);
            return c != 0 ? c : code.SequenceCompareTo(ocode);
        }

        /// 写一条，返回控制段在文件里的偏移；同键已有更小或相同的内容 → -1（不写）
        public long Write(string key, byte[] code, byte[] ctl)
        {
            ulong h = Hash(ctl, code);
            if (seen.TryGetValue(key, out var o))
            {
                if (o.h == h) return -1;
                var old = new byte[o.cl + o.dl];
                f.Flush();   // 句柄定位读绕过 FileStream 缓冲：刚追加的记录可能还在缓冲里，不先刷下去会读到脏数据（J=1 时必现）
                RandomAccess.Read(f.SafeFileHandle, old, o.at);
                if (CmpRec(ctl, code, old.AsSpan(0, o.cl), old.AsSpan(o.cl)) >= 0) return -1;
                if (o.cl == ctl.Length && o.dl == code.Length)   // 长度不变：原地改写，不留废记录
                {
                    Patch(o.at, ctl, code);
                    seen[key] = (o.at, ctl.Length, code.Length, h);
                    return o.at;
                }
            }
            // 追加写，但不用 FileMode.Append：O_APPEND 下按偏移改写（Patch）会被系统改成追加
            if (f == null) { Directory.CreateDirectory(dir); f = new FileStream(Path.Combine(dir, "p0.pk"), FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.Read, 1 << 20); f.Seek(0, SeekOrigin.End); }   // 读写打开：读回旧记录要用同一句柄做定位读（只写句柄上 RandomAccess.Read 报 Bad file descriptor）
            Span<byte> hd = stackalloc byte[2], l = stackalloc byte[8];
            var kb = Encoding.ASCII.GetBytes(key);
            BinaryPrimitives.WriteUInt16LittleEndian(hd, (ushort)kb.Length); f.Write(hd); f.Write(kb);
            BinaryPrimitives.WriteUInt32LittleEndian(l, (uint)ctl.Length); BinaryPrimitives.WriteUInt32LittleEndian(l.Slice(4), (uint)code.Length); f.Write(l);
            long at = f.Position;
            f.Write(ctl); f.Write(code);
            seen[key] = (at, ctl.Length, code.Length, h);
            return at;
        }
        /// 原地改写已写出的一条（长度不变）
        public void Patch(long at, byte[] ctl, byte[] code)
        {
            f.Flush();
            RandomAccess.Write(f.SafeFileHandle, ctl, at); RandomAccess.Write(f.SafeFileHandle, code, at + ctl.Length);
        }
        public void Dispose() { f?.Dispose(); f = null; }

        /// <summary>把 p0.pk 规整成与写盘顺序无关的产物：同键取 (控制段, 机器码) 字节序最小的一份，记录按键的 ASCII 字节序排序。
        /// Python 版 srcpack.consolidate() 同一规则、同一布局，两边产物逐字节相同。</summary>
        public static void Consolidate(string outdir)
        {
            string d = Path.Combine(outdir, "src"), pk = Path.Combine(d, "p0.pk"), tmp = Path.Combine(d, "p0.tmp");
            if (!File.Exists(pk)) return;
            var best = new Dictionary<string, (long at, int cl, int dl)>(StringComparer.Ordinal);
            using (var h = File.OpenHandle(pk, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
            {
                long size = RandomAccess.GetLength(h), off = 0; var hb = new byte[10];
                while (off + 10 <= size)
                {
                    if (RandomAccess.Read(h, hb.AsSpan(0, 2), off) != 2) break;
                    int kl = BinaryPrimitives.ReadUInt16LittleEndian(hb);
                    if (kl == 0 || off + 10 + kl > size) break;   // 写到一半的尾巴不认
                    var kb = new byte[kl];
                    if (RandomAccess.Read(h, kb, off + 2) != kl) break;
                    if (RandomAccess.Read(h, hb.AsSpan(0, 8), off + 2 + kl) != 8) break;
                    int cl = (int)BinaryPrimitives.ReadUInt32LittleEndian(hb), dl = (int)BinaryPrimitives.ReadUInt32LittleEndian(hb.AsSpan(4));
                    long body = off + 10 + kl, end = body + cl + dl;
                    if (cl < 0 || dl < 0 || end > size) break;
                    string key = Encoding.ASCII.GetString(kb);
                    if (!best.TryGetValue(key, out var o)) best[key] = (body, cl, dl);
                    else
                    {
                        var nc = new byte[cl + dl]; RandomAccess.Read(h, nc, body);
                        var oc = new byte[o.cl + o.dl]; RandomAccess.Read(h, oc, o.at);
                        if (CmpRec(nc.AsSpan(0, cl), nc.AsSpan(cl), oc.AsSpan(0, o.cl), oc.AsSpan(o.cl)) < 0) best[key] = (body, cl, dl);
                    }
                    off = end;
                }
                var keys = new string[best.Count]; best.Keys.CopyTo(keys, 0); Array.Sort(keys, StringComparer.Ordinal);
                using (var w = new FileStream(tmp, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))
                {
                    byte[] hd = new byte[2], l = new byte[8];
                    foreach (var k in keys)
                    {
                        var (at, cl, dl) = best[k];
                        var kb = Encoding.ASCII.GetBytes(k);
                        BinaryPrimitives.WriteUInt16LittleEndian(hd, (ushort)kb.Length);   // 布局同 srcpack：键长 | 键 | 控制段长 | 机器码长 | 两段
                        BinaryPrimitives.WriteUInt32LittleEndian(l, (uint)cl);
                        BinaryPrimitives.WriteUInt32LittleEndian(l.AsSpan(4), (uint)dl);
                        w.Write(hd); w.Write(kb); w.Write(l);
                        var rec = new byte[cl + dl]; RandomAccess.Read(h, rec, at); w.Write(rec);
                    }
                }
            }
            File.Move(tmp, pk, overwrite: true);
        }
    }

    static string PyRepr(string s)
    {
        char q = s.Contains('\'') && !s.Contains('"') ? '"' : '\'';
        var sb = new StringBuilder(); sb.Append(q);
        foreach (char ch in s)
        {
            if (ch == q || ch == '\\') sb.Append('\\').Append(ch);
            else if (ch == '\n') sb.Append("\\n"); else if (ch == '\r') sb.Append("\\r"); else if (ch == '\t') sb.Append("\\t");
            else if (ch < 0x20 || ch == 0x7f) sb.Append($"\\x{(int)ch:x2}");
            else sb.Append(ch);
        }
        sb.Append(q); return sb.ToString();
    }
    static string PyDict(IEnumerable<(string k, long v)> items) => "{" + string.Join(", ", items.Select(t => $"{PyRepr(t.k)}: {t.v}")) + "}";

    /// <summary>入口：参数同 Python 版命令行。返回退出码（0 成功，2 用法错）。log 收 Python 版打到标准输出 / 标准错误的行，progress 报 0–1 的进度。</summary>
    public static int Run(string[] args, TextWriter log, Action<double> progress)
    {
        Log = TextWriter.Synchronized(log ?? TextWriter.Null);
        CancelReq = false;   // 每个作业开始清一次：上一次作业的取消不带到下一次
        progress ??= _ => { };
        var a = new List<string>(args); var nsos = new List<string>();
        RAW = a.Remove("--raw");
        if (a.Count == 0 || a[0] == "-h" || a[0] == "--help" || a[0].StartsWith("-"))
        {
            Err("用法：nxsh_extract <输出目录> <资源目录…> [--nso <主程序 NSO>…] [--miss <目录>] [--raw]；输出目录不能以 - 开头");
            return a.Count > 0 && (a[0] == "-h" || a[0] == "--help") ? 0 : 2;
        }
        int ix;
        while ((ix = a.IndexOf("--nso")) >= 0) { nsos.Add(a[ix + 1]); a.RemoveRange(ix, 2); }
        string miss = null;
        if ((ix = a.IndexOf("--miss")) >= 0) { miss = a[ix + 1]; a.RemoveRange(ix, 2); }
        string outdir = a[0]; var roots = new List<string>();
        foreach (var xr in a.Skip(1))
        {
            if (xr.StartsWith("@")) { foreach (var line in SplitLines(File.ReadAllText(xr.Substring(1), Encoding.UTF8))) if (line.Length > 0) roots.Add(line); }
            else if (xr.Length > 0) roots.Add(xr);
        }
        SHAD_MSB = Environment.GetEnvironmentVariable("S2A_SHAD_MSB") == "1";
        WWISE_AUDIT = Environment.GetEnvironmentVariable("NXSH_WWISE_AUDIT") == "1";
        UND = Environment.GetEnvironmentVariable("NXSH_UNDECODED");
        if (!string.IsNullOrEmpty(UND)) Err("【黄】NXSH_UNDECODED（解不开数据块诊断）原生版没有移植，照常抽取、不写诊断表");
        int J = Math.Max(1, int.TryParse(Environment.GetEnvironmentVariable("J"), out int jj) ? jj : 8);
        int threads = int.TryParse(Environment.GetEnvironmentVariable("NXSH_THREADS"), out int tt) && tt > 0 ? tt : J;
        Directory.CreateDirectory(Path.Combine(outdir, "src"));
        var rows = new List<Row>(); var stat = new Counter();
        using var W = new SrcWriter(outdir);
        long doneTasks = 0, totalTasks = 1;
        var pool = new Runner { Threads = threads, W = W, Done = k => { long d = Interlocked.Add(ref doneTasks, k); progress(Math.Min(0.99, 0.05 + 0.9 * d / Math.Max(1, Interlocked.Read(ref totalTasks)))); } };
        progress(0);
        // Trinity 容器
        string rep = Path.Combine(outdir, "trpfs.tsv");
        using (var rf = new StreamWriter(rep, false, new UTF8Encoding(false)) { NewLine = "\n" })
        {
            rf.Write("# 包名\t包偏移\t文件哈希\t压缩\t长度\t数据偏移\n");
            foreach (var rd in roots)
                if (RomfsList.IsDir(rd)) Trpfs.Report(RomfsList.IsDir(PyPath.Join(rd, "arc")) ? PyPath.Join(rd, "arc") : rd, outdir, stat, rf, Log);
        }
        string zd = Environment.GetEnvironmentVariable("NXSH_ZSDICT"); if (string.IsNullOrEmpty(zd)) zd = PyPath.Join(outdir, "zsdict");
        int ioJ = int.TryParse(Environment.GetEnvironmentVariable("NXSH_IO_J"), out int pj) ? pj : 32;
        stat.Set("zstd 字典", FindZsdicts(roots, zd, ioJ));
        LoadZdicts(zd);
        progress(0.05);
        foreach (var root in roots)
        {
            if (Cancelled) goto finish_cancel;
            var tree = RomfsList.Scan(root);
            var hd = new Dictionary<string, byte[]>();
            foreach (var e in RomfsList.Heads(tree).Files()) if (e.Error != null || e.Head != null) hd[e.Path] = e.Error == null ? e.Head : Array.Empty<byte>();
            var walk = tree.Walk().ToList();
            var cdirs = walk.Where(w => w.fn.Contains("build_manifest.psv")).Select(w => w.dp).OrderBy(s => s, CodePointComparer.I).ToList();
            var cset = new HashSet<string>(cdirs);
            var files = new List<string>();
            foreach (var (dp, _, fn) in walk) if (!cset.Contains(dp)) foreach (var f in fn) files.Add(PyPath.Join(dp, f));
            files.Sort(CodePointComparer.I);
            // UE4 pak
                        foreach (var pp in files.Where(f => f.ToLowerInvariant().EndsWith(".pak") && UePak.IsPak(f)).ToList())
            {
                if (Cancelled) goto finish_cancel;
                List<(string, long)> E; byte[] key;
                try
                {
                    var pk = new UePak.Pak(pp, null, nsos.Select(File.ReadAllBytes));
                    E = pk.Files; key = pk.Key; pk.Close();
                }
                catch (UePak.Unsupported e)
                {
                    if (e.Message == "索引加密") { stat.Add("【红】pak 索引加密"); Err($"【红】pak 索引加密：{PyPath.RelPath(pp, root)}（条目读不到，里面的着色器会全部漏抽）"); }
                    else if (e is UePak.Corrupt) { stat.Add("【红】pak 损坏"); Err($"【红】pak 损坏：{PyPath.RelPath(pp, root)}（{e.Message}）"); }
                    else { stat.Add($"pak 不支持：{e.Message}"); Err($"pak 不支持（{e.Message}），按普通文件扫：{PyPath.RelPath(pp, root)}"); }
                    if (e.Message == "索引加密" || e is UePak.Corrupt) files.Remove(pp);
                    continue;
                }
                files.Remove(pp); stat.Add("pak"); stat.Add("pak 条目", E.Count);
                var T = Enumerable.Range(0, J * 8).Select(i => (Func<Ctx, Ctx>)(x => WorkPak(x, pp, Stride(E, i, J * 8), key))).ToList();
                Interlocked.Add(ref totalTasks, T.Count);
                foreach (var r in pool.Map(T, true)) { rows.AddRange(r.Rows); stat.Update(r.Stat); }
            }
            // RE 引擎 pak
            var kp = files.Where(f => f.ToLowerInvariant().EndsWith(".pak") && RePak.IsPak(f)).ToList();
            foreach (var (bse, chain) in RePak.Chains(kp))
            {
                if (Cancelled) goto finish_cancel;
                List<RePak.Ent> E; long shadowed;
                try { (E, shadowed) = RePak.Resolve(chain); }
                catch (RePak.Unsupported e) { stat.Add($"RE pak 不支持：{e.Message}"); continue; }
                foreach (var p in chain) files.Remove(p);
                stat.Add("RE pak", chain.Count); stat.Add("RE pak 文件（取最新版）", E.Count); stat.Add("RE pak 被补丁换掉的旧版（不扫）", shadowed);
                E = E.OrderBy(e => e.Path, CodePointComparer.I).ThenBy(e => e.Off).ToList();
                var T = Enumerable.Range(0, J * 8).Select(i => (Func<Ctx, Ctx>)(x => WorkKpka(x, Stride(E, i, J * 8)))).ToList();
                Interlocked.Add(ref totalTasks, T.Count);
                foreach (var r in pool.Map(T, true)) { rows.AddRange(r.Rows); stat.Update(r.Stat); }
            }
            // 带索引 / 分卷的厂商档案
            foreach (var mod in new[] { "kitpak", "hgpak" })
            {
                if (Cancelled) goto finish_cancel;
                List<(string p, object part)> E; HashSet<string> taken;
                try { (E, taken) = Vendor.Jobs(mod, files, hd); }
                catch (Exception e) when (e is PyValueError || e is PyRuntimeError) { stat.Add("【红】厂商档案读不了"); Err($"【红】{mod}：目录读不了（{e.Message}）"); continue; }
                if (taken.Count == 0) continue;
                files = files.Where(f => !taken.Contains(f)).ToList(); stat.Add(mod, taken.Count);
                var T = E.Select(e => (Func<Ctx, Ctx>)(x => WorkMembers(x, root, mod, e))).ToList();
                Interlocked.Add(ref totalTasks, T.Count);
                foreach (var r in pool.Map(T, true)) { rows.AddRange(r.Rows); stat.Update(r.Stat); }
            }
            var (ur, ub) = ScanUnity(root, files, stat, hd, pool);
            if (ur.Count > 0) { rows.AddRange(ur); W.Flush(ub); stat.Add("Unity 着色器条目", ur.Select(r => (r.Src, r.V)).Distinct().Count()); }
            foreach (var cd in cdirs)
            {
                if (Cancelled) goto finish_cancel;
                var E = CascFlat.Entries(cd); var pick = E.Where(e => e.Path.ToLowerInvariant().Contains("shader")).ToList(); if (pick.Count == 0) pick = E;
                stat.Add("CASC 条目", E.Count); stat.Add("CASC 扫的条目", pick.Count);
                var T = Enumerable.Range(0, J * 4).Select(i => (Func<Ctx, Ctx>)(x => WorkCasc(x, cd, Stride(pick, i, J * 4)))).ToList();
                Interlocked.Add(ref totalTasks, T.Count);
                foreach (var r in pool.Map(T, true)) { rows.AddRange(r.Rows); stat.Update(r.Stat); }
            }
            var zt = new List<(string p, long lo, long hi)>();
            foreach (var p in files)
                if (BigSplit(p) && !(TopWwise(p) != null && !WWISE_AUDIT))
                {
                    long sz = RomfsList.FileSize(p);
                    for (long lo = 0; lo < sz; lo += BIG) zt.Add((p, lo, Math.Min(lo + BIG, sz)));
                }
            zt = zt.OrderBy(t => t.p, CodePointComparer.I).ToList();   // 稳定排序：同一文件内按段序
            var fw = Enumerable.Range(0, J * 8).Select(i => { var part = Stride(files, i, J * 8); return (Func<Ctx, Ctx>)(x => Work(x, root, part, null)); }).ToList();
            var fz = zt.Select(t => (Func<Ctx, Ctx>)(x => WorkZlib(x, root, t.p, t.lo, t.hi))).ToList();
            Interlocked.Add(ref totalTasks, fw.Count + fz.Count);
            foreach (var r in pool.Map(fw.Concat(fz).ToList(), true)) { rows.AddRange(r.Rows); stat.Update(r.Stat); }
        }
        foreach (var p in nsos)
        {
            if (Cancelled) goto finish_cancel;
            var x = new Ctx { Rows = rows, Stat = stat };
            var img = Mem.Of(NsoImage(p));
            ScanBlob("nso:" + PyPath.Basename(p), img, x);
            ScanNsoZstd("nso:" + PyPath.Basename(p), img, x);
            W.Flush(x.Blobs);
        }
        if (miss != null && Directory.Exists(miss))
        {
            var blobs = new Blobs();
            foreach (var f in Directory.EnumerateFiles(miss).Select(Path.GetFileName).OrderBy(s => s, CodePointComparer.I))
            {
                if (!f.EndsWith(".ctl")) continue;
                var ctl = File.ReadAllBytes(Path.Combine(miss, f)); var code = File.ReadAllBytes(Path.Combine(miss, f[..^4] + ".code")); var key = KeyOf(ctl, code);
                if (key != f[..^4]) { stat.Add("缺失目录里键对不上的"); continue; }
                uint ty = StartsWith(code, HDR4) ? U32(code, 0x30) >> 10 & 0xf : 0;
                string st = StageOf(ty) ?? "cs"; stat.Add("运行时落盘");
                rows.Add(new Row(key, st, "miss:" + f[..^4], 0)); blobs.Put(key, code, ctl);
            }
            W.Flush(blobs);
        }
        W.Dispose();
        SrcWriter.Consolidate(outdir);   // 同键取字节序最小、按键排序：产物与 J / 线程数无关
        var uniq = new Dictionary<string, (string st, string src, long v)>();
        // 同键多来源（多内容键的各份来自不同文件）取 (阶段, 来源, 变体号) 最小的一行：只依赖行内容，不依赖合并次序（次序随 J 变）
        foreach (var r in rows)
        {
            if (!uniq.TryGetValue(r.Key, out var o)) { uniq[r.Key] = (r.St, r.Src, r.V); continue; }
            int c = CodePointComparer.I.Compare(r.St, o.st);
            if (c == 0) c = CodePointComparer.I.Compare(r.Src, o.src);
            if (c == 0) c = r.V.CompareTo(o.v);
            if (c < 0) uniq[r.Key] = (r.St, r.Src, r.V);
        }
        var enc = new UTF8Encoding(false);
        using (var f = new StreamWriter(Path.Combine(outdir, "index.tsv"), false, enc) { NewLine = "\n" })
        {
            f.Write("# 键\t阶段\t首个来源\t变体号\n");
            foreach (var k in uniq.Keys.OrderBy(s => s, StringComparer.Ordinal)) { var u = uniq[k]; f.Write($"{k}\t{u.st}\t{u.src}\t{u.v}\n"); }
        }
        using (var f = new StreamWriter(Path.Combine(outdir, "rows.tsv"), false, enc) { NewLine = "\n" })
        {
            f.Write("# 键\t阶段\t来源\t变体号\n");
            var set = new HashSet<Row>(rows).ToList();
            set.Sort((x, y) =>
            {
                int c = CodePointComparer.I.Compare(x.Src, y.Src); if (c != 0) return c;
                c = x.V.CompareTo(y.V); if (c != 0) return c;
                c = CodePointComparer.I.Compare(x.St, y.St); if (c != 0) return c;
                return string.CompareOrdinal(x.Key, y.Key);
            });
            foreach (var r in set) f.Write($"{r.Key}\t{r.St}\t{r.Src}\t{r.V}\n");
        }
        if (WWISE_AUDIT)
        {
            var ww = new HashSet<string>();
            foreach (var rd in roots) if (RomfsList.IsDir(rd)) foreach (var (dp, _, fn) in RomfsList.Walk(rd)) foreach (var fl in fn) { var p = PyPath.Join(dp, fl); if (TopWwise(p) != null) ww.Add(PyPath.RelPath(p, rd)); }
            var bad = rows.Where(r => ww.Contains(r.Src.Split('@')[0].Split('#')[0].Split('|')[0])).ToList();
            stat.Set("Wwise 核查：包个数", ww.Count); stat.Set(bad.Count > 0 ? "【红】Wwise 核查：来自音频包的着色器记录（跳过规则反例）" : "Wwise 核查：反例", bad.Count);
            foreach (var r in bad.Take(20)) Err($"【红】Wwise 核查反例：{r.Src} → {r.Key}");
        }
        Log.WriteLine("统计 " + PyDict(stat.Items()));
        var byStage = new Counter(); foreach (var v in uniq.Values) byStage.Add(v.st);
        Log.WriteLine($"阶段记录 {rows.Count} 唯一键 {uniq.Count} 按阶段 {PyDict(byStage.Items())}");
        var skip = new[] { "【红】pak 索引加密", "【红】pak 损坏", "【红】pak 条目解码失败", "【红】zlib 块续解失败", "【红】PKZ/DAT 解析失败", "【红】厂商档案读不了", READ_RED }.Where(k => stat[k] != 0).Select(k => (k, n: stat[k])).ToList();
        using (var f = new StreamWriter(Path.Combine(outdir, "degrade.tsv"), false, enc) { NewLine = "\n" })
            foreach (var (k, n) in skip) f.Write($"extract\ts2x:{k.Substring(3)}\t{n}\t\tS2Arm 抽取跳过读不了的部分，里面的着色器运行时首遇现编\n");
        if (stat[READ_RED] != 0) Err($"【红】抽取：{stat[READ_RED]} 个文件读不了、整份没抽（前几个见上方「【红】文件读不了」行），其余照抽；这些文件里的着色器运行时首遇现编");
        if (skip.Count > 0) Err($"【黄】抽取：跳过读不了的部分（{string.Join("、", skip.Select(s => $"{s.k.Substring(3)} {s.n}"))}），其余照抽；这些着色器运行时首遇现编，逐条见上方");
        progress(1);
        Log.Flush();
        return 0;
    finish_cancel:
        Err("【黄】S2Arm 抽取被取消（出包作业已中止）：停在文件 / 条目边界，本次结果不写盘");
        return 2;
    }
    static List<T> Stride<T>(List<T> l, int start, int step) { var r = new List<T>(); for (int i = start; i < l.Count; i += step) r.Add(l[i]); return r; }
    static IEnumerable<string> SplitLines(string s)
    {
        // str.splitlines()
        int i = 0;
        while (i < s.Length)
        {
            int j = i;
            while (j < s.Length && !IsLineBreak(s[j])) j++;
            yield return s.Substring(i, j - i);
            if (j < s.Length && s[j] == '\r' && j + 1 < s.Length && s[j + 1] == '\n') j++;
            i = j + 1;
        }
    }
    static bool IsLineBreak(char c) => c is '\n' or '\r' or '\v' or '\f' or '\x1c' or '\x1d' or '\x1e' or '\x85' or '\u2028' or '\u2029';
}
