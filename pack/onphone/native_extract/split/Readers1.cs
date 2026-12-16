// translator/shader_split.py 的容器读取（前半）：BNSH / BAHS / NDSR / sead 图元 / MSHD / GLSLC / KTGL（IDRK、SPKG、LINKDATA）/ RE Engine（KPKA、SDF）/
//   MT Framework（ARC、SPK）/ Bezel Engine（SCNE）/ Falcom 包 / Next Level Games 归档。每个函数与 Python 版同名同序，布局与判据见 Python 版注释。
using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public sealed partial class ShaderSplit
{
    public static readonly byte[] CTL_MAGIC = { 0x34, 0x12, 0x76, 0x98 }, GFX_MAGIC = { 0x78, 0x56, 0x34, 0x12 }, CS_MAGIC = { 0x79, 0x56, 0x34, 0x12 };
    static readonly byte[] GLSLC_MAGIC = { 0x91, 0x68, 0x86, 0x19 };
    static readonly string[] STAGES = { "vs", "hs", "ds", "gs", "ps", "cs" };
    const int NVN2_SLOTS = 3;
    static readonly Dictionary<string, string> STAGE_NAME = new() { ["vs"] = "vertex", ["hs"] = "hull", ["ds"] = "domain", ["gs"] = "geometry", ["ps"] = "pixel", ["cs"] = "compute", ["ts"] = "task", ["ms"] = "mesh" };

    static string SphStage(Mem code)
    {
        uint w = code.U32(0x30);
        if (((w >> 10) & 0xf) == 0 && (w & 0x1f) == 1) return "vs";
        return ((w >> 10) & 0xf) switch { 1 => "vs", 2 => "hs", 3 => "ds", 4 => "gs", 5 => "ps", _ => null };
    }

    static RedExit Red(string msg) => new(msg);

    static int CtlLen(Mem ctl) => Ns2.IsNvn2(ctl) ? Ns2.KeyCtl : NvnKey.CtlLen(ctl);
    static string Skey(Mem ctl, Mem code) => NvnKey.Skey(ctl, code);

    static bool SameShader(Sh a, Sh b)
    {
        Mem ca = a.Ctl, cb = b.Ctl;
        if (Ns2.IsNvn2(ca)) return a.Code.SeqEq(b.Code) && Ns2.KeyCtlBytes(ca).AsSpan().SequenceEqual(Ns2.KeyCtlBytes(cb));
        long n = ca.N >= 0x24 ? ca.U32(0x20) : ca.N;
        n = 0x760 <= n && n <= Math.Min(ca.N, cb.N) ? n : Math.Max(ca.N, cb.N);
        return a.Code.SeqEq(b.Code) && NvnKey.KeyBytes(ca.Sl(0, n)).AsSpan().SequenceEqual(NvnKey.KeyBytes(cb.Sl(0, n)));
    }

    static string Check(string where, string st, Mem ctl, Mem code)
    {
        if (Ns2.IsNvn2(ctl)) return Ns2.Check(st, ctl, code);
        if (!ctl.StartsWith(CTL_MAGIC) || ctl.N < CtlLen(ctl)) return "bad control section";
        bool csm = code.StartsWith(CS_MAGIC), gfx = code.StartsWith(GFX_MAGIC);
        if (st == "cs" && (csm || gfx) && !csm || st != "cs" && !gfx) return "code area header magic does not match the stage";
        if (ctl.U32(0x704) != code.N) return "control +0x704 does not match the code area length";
        return null;
    }

    sealed class BnshOut : Exception { public BnshOut(string m) : base(m) { } }

    static string Hx(Int128 v) => v < 0 ? "-0x" + (-v).ToString("x") : "0x" + v.ToString("x");
    static long Cl(Int128 v) => v > long.MaxValue / 2 ? long.MaxValue / 2 : v < long.MinValue / 2 ? long.MinValue / 2 : (long)v;

    List<Sh> BnshShaders(Mem d, long @base, string label)
    {
        if (!d.Eq(@base + 0x60, "grsc"u8)) throw Red($"{label} BNSH @{Py.Hx(@base)} has no grsc block");
        void At(Int128 off, int size, string what)
        {
            if (off < 0 || off + size > d.N) throw new BnshOut($"{what} at {Hx(off)} is outside the file ({Py.Hx(d.N)} bytes)");
        }
        var o = new List<Sh>();
        try
        {
            At(@base + 0x7c, 12, "variation table");
            uint nvar = d.RU32(@base + 0x7c); ulong pvar = d.RU64(@base + 0x80);
            for (uint v = 0; v < nvar; v++)
            {
                Int128 vo = (Int128)@base + pvar + 0x40 * (Int128)v + 0x10;
                At(vo, 8, $"variation {v}");
                ulong prog = d.RU64((long)vo);
                if (prog == 0) continue;
                for (int si = 0; si < STAGES.Length; si++)
                {
                    string st = STAGES[si];
                    Int128 po = (Int128)@base + prog + 8 + 8 * si;
                    At(po, 8, $"variation {v} program");
                    ulong sc = d.RU64((long)po);
                    if (sc == 0) continue;
                    Int128 so = (Int128)@base + sc + 8;
                    At(so, 24, $"variation {v} {st} shader");
                    ulong pctl = d.RU64((long)so), pcode = d.RU64((long)so + 8); uint ncode = d.RU32((long)so + 16), nctl = d.RU32((long)so + 20);
                    if ((Int128)@base + pctl + nctl > d.N || (Int128)@base + pcode + ncode > d.N) throw new BnshOut($"variation {v} {st}: control / code area runs past the file end");
                    Mem ctl = d.Sl(@base + (long)pctl, @base + (long)pctl + nctl), code = d.Sl(@base + (long)pcode, @base + (long)pcode + ncode);
                    string why = Check(label, st, ctl, code);
                    if (why != null) throw Red($"{label} BNSH @{Py.Hx(@base)} variation {v} {st}: {why}");
                    o.Add(new Sh($"{label}#BNSH@{Py.Hx(@base)}#var{v}", st, ctl, code));
                }
                for (int si = STAGES.Length; si < STAGES.Length + NVN2_SLOTS; si++)
                {
                    Int128 oo = (Int128)@base + prog + 8 + 8 * si;
                    if (oo + 8 > d.N) continue;
                    ulong sc = d.RU64((long)oo);
                    if (sc == 0 || (Int128)@base + sc + 0x20 > d.N) continue;
                    long so = @base + (long)sc + 8;
                    ulong pctl = d.RU64(so), pcode = d.RU64(so + 8); uint ncode = d.RU32(so + 16), nctl = d.RU32(so + 20);
                    if (!(0x60 <= nctl && nctl < 0x10000 && (Int128)@base + pctl + nctl <= d.N && (Int128)@base + pcode + ncode <= d.N)) continue;
                    Mem ctl = d.Sl(@base + (long)pctl, @base + (long)pctl + nctl), code = d.Sl(@base + (long)pcode, @base + (long)pcode + ncode);
                    if (!Ns2.IsNvn2(ctl)) continue;
                    string st = Ns2.Stage(ctl);
                    if (st != "ts" && st != "ms") throw Red($"{label} BNSH @{Py.Hx(@base)} variation {v}: NVN2 stage slot {si} holds stage byte {ctl.At(0x56)}, not a task or mesh shader");
                    string why = Check(label, st, ctl, code);
                    if (why != null) throw Red($"{label} BNSH @{Py.Hx(@base)} variation {v} {st}: {why}");
                    o.Add(new Sh($"{label}#BNSH@{Py.Hx(@base)}#var{v}", st, ctl, code));
                }
            }
        }
        catch (BnshOut e)
        {
            string where = $"{label}#BNSH@{Py.Hx(@base)}", why = $"BNSH pointers out of the file: {e.Message}";
            Log($"[RED] {where}: container left out ({why})"); Cur.Skipped.Add((where, why));
            return new List<Sh>();
        }
        return o;
    }

    List<Sh> BahsShaders(Mem d, string label)
    {
        d.Chk(0x18, 8);
        long region = d.RU32(0x1c), rsz = d.RU32(0x18);
        if (region + rsz > d.N) throw Red($"{label} BAHS code region out of bounds");
        var o = new List<Sh>();
        for (long a = 0; a < region - 16; a += 4)
        {
            d.Chk(a, 16);
            long off = d.RU32(a), z = d.RU32(a + 4), csz = d.RU32(a + 8), rel = d.RI32(a + 12);
            bool nvn2 = 0x48 <= csz && csz < 0x10000 && 0 <= a + rel && a + rel + csz <= region && Ns2.IsNvn2(d.Sl(a + rel, a + rel + csz));
            if (z != 0 || !(nvn2 || csz == 0x880 || csz == 0x88c || 0x760 <= csz && csz < 0x880) || off % 0x100 != 0) continue;
            long c = a + rel;
            if (c < 0 || c + csz > region || !d.Eq(c, CTL_MAGIC)) continue;
            long n = d.U32(c + (nvn2 ? 0x44 : 0x704));
            if (off + n > rsz) continue;
            Mem code = d.Sl(region + off, region + off + n), ctl = d.Sl(c, c + csz);
            string st = nvn2 ? Ns2.Stage(ctl) : code.StartsWith(CS_MAGIC) ? "cs" : code.StartsWith(GFX_MAGIC) ? SphStage(code) : null;
            if (st == null || Check(label, st, ctl, code) != null) continue;
            if (nvn2)
            {
                long rs, kind;
                if (a >= 0x10) { d.Chk(a - 0x10, 8); rs = d.RU32(a - 0x10); kind = d.RU32(a - 0xc); } else { rs = 0; kind = -1; }
                long want = st switch { "vs" => 0, "ps" => 1, "gs" => 2, "cs" => 3, _ => kind };
                if (rs < 0x20 || kind != want) continue;
            }
            o.Add(new Sh($"{label}#BAHS@{Py.Hx(a)}", st, ctl, code));
        }
        return o;
    }

    List<Sh> NdsrShaders(Mem d, string label, long @base = 0)
    {
        if (!d.Eq(@base, "NDSR"u8) || d.N - @base < 0x20) return new List<Sh>();
        var o = new List<Sh>(); long top = Math.Min(d.N, @base + 0x10000);
        Span<byte> word = stackalloc byte[4];
        foreach (long c in d.FindAll(Ns2.CtlMagicVer, @base + 8))
        {
            System.Buffers.Binary.BinaryPrimitives.WriteUInt32LittleEndian(word, (uint)(c - @base));
            long oo = d.Find(word, @base + 8, Math.Min(c, top));
            while (oo >= 0)
            {
                if ((oo - @base) % 4 == 0 && oo + 16 <= d.N)
                {
                    long cl = d.RU32(oo + 4), k = d.RU32(oo + 8), kl = d.RU32(oo + 12);
                    Mem ctl = d.Sl(c, c + Math.Max(cl >> 4, Ns2.KeyCtl));
                    if (cl >> 4 >= Ns2.KeyCtl && c + (cl >> 4) <= d.N && (kl & 0xf) == (cl & 0xf) + 1 && kl >> 4 == Ns2.CodeLen(ctl) && @base + k + (kl >> 4) <= d.N)
                    {
                        Mem code = d.Sl(@base + k, @base + k + (kl >> 4)); string st = Ns2.Stage(ctl);
                        if (st != null && Check(label, st, ctl, code) == null) o.Add(new Sh($"{label}#NDSR@{Py.Hx(c - @base)}", st, ctl, code));
                    }
                }
                oo = d.Find(word, oo + 1, Math.Min(c, top));
            }
        }
        return o;
    }

    List<Sh> SeadPrimShaders(Mem d, string label)
    {
        if (d.N < 0x10) return new List<Sh>();
        long[] offs = { d.RU32(0), d.RU32(4), d.RU32(8), d.RU32(12) }; var o = new List<Sh>();
        foreach (var (st, c, k) in new[] { ("vs", offs[0], offs[2]), ("ps", offs[1], offs[3]) })
        {
            if (!(0x10 <= c && c + Ns2.KeyCtl <= d.N && Ns2.IsNvn2(d.Sl(c, c + Ns2.KeyCtl)))) return new List<Sh>();
            Mem ctl = d.Sl(c, c + Math.Max(d.U32(c + 0x30), Ns2.KeyCtl));
            Mem code = d.Sl(k, k + Ns2.CodeLen(ctl));
            if (code.N != Ns2.CodeLen(ctl) || Check(label, st, ctl, code) != null) return new List<Sh>();
            o.Add(new Sh($"{label}#SEADPRIM@{Py.Hx(c)}", st, ctl, code));
        }
        return o;
    }

    List<Sh> MshdShaders(Mem d, string label)
    {
        var o = new List<Sh>(); long c = d.Find(CTL_MAGIC);
        while (c >= 0)
        {
            long nctl = d.U32(c + 0x20);
            long g = d.Find(GFX_MAGIC, c + nctl);
            if (nctl < 0x880 || g < 0 || g - c - nctl > 0x400) throw Red($"{label} MSHD control section @{Py.Hx(c)}: length {Py.Hx(nctl)}, no code area header after it");
            long ncode = d.U32(c + 0x704);
            Mem ctl = d.Sl(c, c + nctl), code = d.Sl(g, g + ncode);
            string st = SphStage(code);
            string want = o.Count % 2 == 0 ? "vs" : "ps";
            if (st != want) throw Red($"{label} MSHD @{Py.Hx(c)}: stage {o.Count} is {st ?? "None"}, not alternating vertex / pixel");
            string why = Check(label, st, ctl, code);
            if (why != null) throw Red($"{label} MSHD @{Py.Hx(c)} {st}: {why}");
            o.Add(new Sh($"{label}#MSHD#var{o.Count / 2}", st, ctl, code));
            c = d.Find(CTL_MAGIC, g + ncode);
        }
        if (o.Count % 2 != 0) throw Red($"{label} MSHD: {o.Count} stages, not in pairs");
        return o;
    }

    static string GlslcStage(Mem ctl, Mem code)
    {
        bool csm = code.StartsWith(CS_MAGIC), gfx = code.StartsWith(GFX_MAGIC);
        bool headerless = !csm && !gfx && ctl.N >= 0x754 && ctl.U32(0x748) != 0 && ctl.U32(0x74c) != 0 && ctl.U32(0x750) != 0;
        return csm || headerless ? "cs" : gfx && code.N >= 0x34 ? SphStage(code) : null;
    }

    static (Mem ctl, Mem code)? GlslcSection(Mem d, long h, long size)
    {
        long n = d.U32(h + 0x4c);
        if (!(0 < n && n <= 16) || h + 0x90 * (n + 1) > d.N) return null;
        var secs = new List<(Mem, Mem)>();
        for (long i = 0; i < n; i++)
        {
            long s = h + 0x90 + 0x90 * i;
            d.Chk(s, 12); long ssz = d.RU32(s), soff = d.RU32(s + 4), typ = d.RU32(s + 8);
            if (typ != 0) continue;
            d.Chk(s + 0x30, 16); long co = d.RU32(s + 0x30), ko = d.RU32(s + 0x34), kn = d.RU32(s + 0x38), cn = d.RU32(s + 0x3c);
            if (soff + ssz > size || co + cn > ssz || ko + kn > ssz) return null;
            secs.Add((d.Sl(h + soff + co, h + soff + co + cn), d.Sl(h + soff + ko, h + soff + ko + kn)));
        }
        return secs.Count == 1 ? secs[0] : null;
    }

    List<Sh> GlslcShaders(Mem d, string label, bool need = true)
    {
        var o = new List<Sh>();
        foreach (long h in d.FindAll(GLSLC_MAGIC))
        {
            if (h + 0x48 > d.N) continue;
            long size = d.U32(h + 0x44);
            long c = 0x760 < size && size <= d.N - h ? d.Find(CTL_MAGIC, h, h + size) : -1;
            if (c < 0 || c + 0x708 > h + size || d.Find(CTL_MAGIC, c + 4, h + size) >= 0) continue;
            long nctl = d.U32(c + 0x20), ncode = d.U32(c + 0x704);
            Mem ctl = d.Sl(c, c + nctl), code = d.Sl(c + nctl, c + nctl + ncode);
            string st = nctl >= 0x760 && (nctl & 3) == 0 && c + nctl + ncode <= h + size ? GlslcStage(ctl, code) : null;
            if (st == null || Check(label, st, ctl, code) != null)
            {
                var sec = GlslcSection(d, h, size);
                if (sec == null) continue;
                (ctl, code) = sec.Value; st = GlslcStage(ctl, code);
                if (st == null || Check(label, st, ctl, code) != null) continue;
            }
            o.Add(new Sh($"{label}#GLSLC@{Py.Hx(h)}", st, ctl, code));
        }
        o.AddRange(Ns2.GlslcShaders(d, label));
        if (o.Count == 0 && need) throw Red($"{label}: no GLSLC output");
        return o;
    }

    // ---------- Koei Tecmo ----------
    static readonly byte[] IDRK = Encoding.ASCII.GetBytes("IDRK0000"), PDRK = Encoding.ASCII.GetBytes("PDRK0000");

    static IEnumerable<(long a, long b, uint flags)> IdrkEntries(Mem d)
    {
        long o = 0;
        while (o + 0x30 <= d.N)
        {
            if (!d.Eq(o, IDRK)) { o = d.Find(IDRK, o); if (o < 0) yield break; }
            d.Chk(o + 8, 16); Int128 esz = d.RU64(o + 8), csz = d.RU64(o + 0x10);
            uint flags = d.U32(o + 0x2c);
            yield return (Cl(o + esz - csz), Cl(o + esz), flags);
            Int128 no = o + esz; if (no > long.MaxValue / 2) yield break; o = (long)no;
        }
    }

    static Mem IdrkData(Mem d, long a, long b, uint flags, long head = 0)
    {
        bool isNew = (flags & 0x400000) != 0, lz4b = (flags & 0x500000) == 0x500000;
        if ((flags & 0x500000) == 0) return d.Sl(a, head != 0 ? Math.Min(b, a + head) : b);
        var parts = new List<Mem>();
        while (a + 4 <= b)
        {
            long cs;
            if (isNew) { cs = d.U16(a); a += 10; } else { cs = d.U32(a); a += 4; }
            if (cs == 0) break;
            Mem r;
            if (lz4b)
            {
                r = Lz4.Block(d.Sl(a, a + cs), 0x4000);
                if (head != 0) return r.Sl(0, head);
            }
            else if (head != 0) return Inflater.DecompressObj(d.Sl(a, a + Math.Min(cs, 1024)), head);
            else r = Inflater.Decompress(d.Sl(a, a + cs));
            parts.Add(r); a += cs;
        }
        return Join(parts);
    }
    static Mem Join(List<Mem> parts)
    {
        long n = 0; foreach (var p in parts) n += p.N;
        var a = Mem.Alloc(n); long at = 0;
        foreach (var p in parts) { p.Span.CopyTo(a.W(at, p.N)); at += p.N; }
        return a.M;
    }

    void IdrkShaders(string path, string label, List<Sh> o)
    {
        using var mv = Vfs.Map(path); var d = Mem.FromView(mv);
        foreach (var (a, b, flags) in IdrkEntries(d))
        {
            var h = IdrkData(d, a, b, flags, 4);
            if (h.SeqEq(Mem.Copy("_S2G"u8)) || h.SeqEq(Mem.Copy("_DOK"u8)))
                o.AddRange(Owned(GlslcShaders(IdrkData(d, a, b, flags), $"{label}#IDRK@{Py.Hx(a)}", need: false)));
        }
    }
    /// <summary>映射用完前把着色器拷出来（映射 Dispose 后切片就失效）。</summary>
    static List<Sh> Owned(List<Sh> l) { foreach (var s in l) s.Own(); return l; }

    static readonly byte[] SPKG = Encoding.ASCII.GetBytes("SPKG");

    static Mem? KtGz(Mem d)
    {
        if (d.N < 16) return null;
        long cs = d.RU32(0), n = d.RU32(4), tot = d.RU32(8);
        if (cs != 0x10000 || n == 0 || n != (tot + cs - 1) / cs || 12 + 4 * n > d.N) return null;
        long o = (12 + 4 * n + 0x7f) & ~0x7fL; var parts = new List<Mem>();
        for (long i = 0; i < n; i++)
        {
            long s = d.RU32(12 + 4 * i);
            if (o + s > d.N) return null;
            if (s == Math.Min(cs, tot - i * cs)) parts.Add(d.Sl(o, o + s));
            else
            {
                long ln = d.U32(o);
                try { parts.Add(Inflater.Decompress(d.Sl(o + 4, o + 4 + ln))); }
                catch (PyExc e) when (e.Name == "error") { return null; }
            }
            o = (o + s + 0x7f) & ~0x7fL;
        }
        return Join(parts);
    }

    void KtShaders(Mem d, string label, List<Sh> o)
    {
        var z = KtGz(d);
        if (z != null) d = z.Value;
        if (d.Contains(GLSLC_MAGIC)) o.AddRange(GlslcShaders(d, label, need: false));
        if (d.StartsWith("SARC"u8) || d.Contains(BNSH8)) ScanBlob(d, label, o);
    }

    static string LinkdataIndex(string path)
    {
        string b = PathBase(path), dir = PathDir(path);
        string idx = b == "DATA1.bin" ? "DATA0.bin" : b == "LINKDATA.BIN" ? "LINKDATA.IDX" : b.StartsWith("LD_", StringComparison.Ordinal) && b.EndsWith(".BIN", StringComparison.Ordinal) && b.Length >= 7 ? "LI_" + b.Substring(3, b.Length - 7) + ".IDX" : null;
        return idx != null && Vfs.Exists(PathJoin(dir, idx)) ? PathJoin(dir, idx) : null;
    }

    static List<Job> LinkdataJobs(string path, string rel, int parts = 64)
    {
        string idx = LinkdataIndex(path);
        if (idx == null) return null;
        long n = Vfs.Size(idx) / 32; double step = Vfs.Size(path) / (double)parts; var jobs = new List<Job>(); long lo = 0;
        var f = Vfs.Read(idx, 0, 32 * n);
        for (long i = 1; i <= n; i++)
            if (i == n || (double)f.RU64(i * 32) >= (jobs.Count + 1) * step) { jobs.Add(new Job(path, rel) { Range = (lo, i) }); lo = i; }
        return jobs;
    }

    void LinkdataShaders(string path, string rel, (long lo, long hi) rng, List<Sh> o)
    {
        var idx = Vfs.Read(LinkdataIndex(path));
        using var mv = Vfs.Map(path); var d = Mem.FromView(mv);
        for (long i = rng.lo; i < rng.hi; i++)
        {
            idx.Chk(i * 32, 32);
            long off = (long)idx.RU64(i * 32), n = (long)idx.RU64(i * 32 + 8), stored = (long)idx.RU64(i * 32 + 16); ulong comp = idx.RU64(i * 32 + 24);
            if (n != 0) { var tmp = new List<Sh>(); KtShaders(d.Sl(off, off + (comp != 0 ? stored : n)), $"/{rel}#{i}", tmp); o.AddRange(Owned(tmp)); }
        }
    }

    // ---------- RE Engine ----------
    static readonly byte[] KPKA = Encoding.ASCII.GetBytes("KPKA");
    record struct KEnt(ulong Hash, long Off, long Csz, long Usz, long Attr);

    static List<KEnt> KpkaEntries(string path)
    {
        var h = Vfs.Read(path, 0, 16);
        if (!h.StartsWith(KPKA)) return null;
        int ver = h.N > 4 ? h.At(4) : throw PyExc.Index(); int feat = h.U16(6); long n = h.U32(8);
        if (ver != 4 || feat != 0) throw Red($"{path}: PAK version {ver}, features {Py.Hx(feat)}: only version 4 with a plain entry table is known");
        var t = Vfs.Read(path, 16, 0x30 * n);
        if (t.N % 0x30 != 0) throw PyExc.Struct($"iterative unpacking requires a buffer of a multiple of 48 bytes");
        var o = new List<KEnt>((int)(t.N / 0x30));
        for (long i = 0; i < t.N; i += 0x30)
            o.Add(new KEnt(t.RU32(i) | (ulong)t.RU32(i + 4) << 32, t.RI64(i + 8), t.RI64(i + 16), t.RI64(i + 24), t.RI64(i + 32)));
        return o;
    }

    Mem KpkaData(Mem d, KEnt e, long head = 0)
    {
        var raw = d.Sl(e.Off, e.Off + e.Csz);
        long m = e.Attr & 0xf;
        if (m == 0) return head != 0 ? raw.Sl(0, head) : raw;
        if (m == 1) return Inflater.DecompressObj(raw, head, zlib: false);
        if (m == 2) return Zstd.Decompress(raw, null, head != 0 ? head : -1);
        throw Red($"PAK entry {e.Hash:x16}: compression {m} is not known");
    }

    static (List<Job> jobs, HashSet<string> paks) KpkaJobs(List<(string p, string r)> files, int parts = 64)
    {
        var paks = new List<(string p, string r)>();
        foreach (var (p, r) in files) if (p.EndsWith(".pak", StringComparison.Ordinal) && KpkaEntries(p) != null) paks.Add((p, r));
        if (paks.Count == 0) return (new List<Job>(), new HashSet<string>());
        var view = new Dictionary<ulong, (string p, string r, KEnt e)>(); var order = new List<ulong>();
        foreach (var (p, r) in paks.OrderBy(x => x.r, Py.StrComparer))
            foreach (var e in KpkaEntries(p)) { if (!view.ContainsKey(e.Hash)) order.Add(e.Hash); view[e.Hash] = (p, r, e); }
        double step = Sum(order.Select(h => view[h].e.Csz)) / (double)parts;
        var jobs = new List<Job>(); var cur = new List<((string, string) k, List<KEnt> es)>(); long size = 0;
        void Flush() { foreach (var (k, es) in cur) jobs.Add(new Job(k.Item1, k.Item2) { Kents = es }); cur = new(); size = 0; }
        foreach (var (p, r, e) in order.Select(h => view[h]).OrderBy(x => x.r, Py.StrComparer).ThenBy(x => x.e.Off))
        {
            int at = cur.FindIndex(c => c.k == (p, r));
            if (at < 0) { cur.Add(((p, r), new List<KEnt>())); at = cur.Count - 1; }
            cur[at].es.Add(e); size += e.Csz;
            if (size >= step) Flush();
        }
        Flush();
        return (jobs, new HashSet<string>(paks.Select(x => x.p)));
    }
    static long Sum(IEnumerable<long> s) { long t = 0; foreach (var v in s) t += v; return t; }

    List<Sh> SdfShaders(Mem d, string label)
    {
        d.Chk(4, 4); int ver = d.RU16(4), n = d.RU16(6); var o = new List<Sh>();
        if (ver == 0 && n == 0) return o;
        if (ver != 1) throw Red($"{label}: SDF version {ver}");
        for (int i = 0; i < n; i++)
        {
            long b = 0x10 + 0x108L * i + 0x10; d.Chk(b, 48);
            for (int s = 0; s < 6; s++)
            {
                string st = STAGES[s]; long oo = (long)d.RU64(b + 8 * s);
                if (oo == 0) continue;
                d.Chk(oo, 8); long nctl = d.RU32(oo), ncode = d.RU32(oo + 4);
                Mem ctl = d.Sl(oo + 8, oo + 8 + nctl), code = d.Sl(oo + 8 + nctl, oo + 8 + nctl + ncode);
                string why = Check(label, st, ctl, code);
                if (why == null && st != "cs" && SphStage(code) != st) why = "the SPH stage does not match the entry slot";
                if (why != null) throw Red($"{label} SDF entry {i} {st}: {why}");
                o.Add(new Sh($"{label}#SDF#var{i}", st, ctl, code));
            }
        }
        return o;
    }

    void KpkaShaders(string path, string rel, List<KEnt> ents, List<Sh> o)
    {
        using var mv = Vfs.Map(path); var d = Mem.FromView(mv);
        foreach (var e in ents)
            if (e.Usz >= 0x10 && KpkaData(d, e, 4).SeqEq(Mem.Copy("SDF\0"u8))) o.AddRange(Owned(SdfShaders(KpkaData(d, e), $"/{rel}#{e.Hash:x16}")));
    }

    // ---------- MT Framework ----------
    static readonly byte[] MTARC = Encoding.ASCII.GetBytes("ARC\0"), MTSPK = Encoding.ASCII.GetBytes("SPK\0");

    IEnumerable<(string path, Mem data)> MtarcMembers(Mem d, string label)
    {
        d.Chk(4, 4); int ver = d.RU16(4), n = d.RU16(6);
        if (ver != 7) throw Red($"{label}: ARC version {ver}: only version 7 is known");
        bool Fits(int plen)
        {
            long table = 8 + (plen + 16L) * n;
            if (table > d.N) return false;
            for (int i = 0; i < n; i++)
            {
                long b = 8 + (plen + 16L) * i + plen + 4; d.Chk(b, 12);
                long csz = d.RU32(b), off = d.RU32(b + 8);
                if (off < table || off + csz > d.N) return false;
            }
            return true;
        }
        int plen = Fits(0x80) ? 0x80 : Fits(0x40) ? 0x40 : -1;
        if (plen < 0) throw Red($"{label}: ARC version 7 with {n} entries fits neither 128- nor 64-byte paths");
        for (int i = 0; i < n; i++)
        {
            long oo = 8 + (plen + 16L) * i;
            string path = d.Sl(oo, oo + plen).UntilNul().Latin1();
            long b = oo + plen + 4; d.Chk(b, 12);
            long csz = d.RU32(b), usz = d.RU32(b + 4) & 0x1fffffff, off = d.RU32(b + 8);
            Mem data = csz == usz ? d.Sl(off, off + csz) : Inflater.Decompress(d.Sl(off, off + csz));
            if (data.N != usz) throw Red($"{label}#{path}: {Py.Hx(data.N)} bytes, the entry says {Py.Hx(usz)}");
            yield return (path.Replace('\\', '/'), data);
        }
    }

    List<Sh> MtspkShaders(Mem d, string label)
    {
        var o = new List<Sh>(); long? end = null; long c = d.Find(CTL_MAGIC);
        bool beforeOk = false, afterOk = false;
        if (c >= 0)
        {
            long nctl0 = d.U32(c + 0x20), ncode0 = d.U32(c + 0x704);
            beforeOk = c >= ncode0 && d.Eq(c - ncode0, GFX_MAGIC); afterOk = d.Eq(c + nctl0, GFX_MAGIC);
        }
        bool after = c >= 0 && afterOk && !beforeOk;
        while (c >= 0)
        {
            long nctl = d.U32(c + 0x20), ncode = d.U32(c + 0x704);
            long a = after ? c + nctl : c - ncode;
            if (after) { if (!d.Eq(a, GFX_MAGIC)) throw Red($"{label} SPK control section @{Py.Hx(c)}: its code area does not start right after it"); }
            else if (a < 0 || !d.Eq(a, GFX_MAGIC) || end != null && a != end) throw Red($"{label} SPK control section @{Py.Hx(c)}: its code area does not end right before it");
            Mem ctl = d.Sl(c, c + nctl), code = d.Sl(a, a + ncode);
            string st = SphStage(code);
            string why = st != null ? Check(label, st, ctl, code) : "no stage in the SPH";
            if (why != null) throw Red($"{label} SPK @{Py.Hx(a)}: {why}");
            o.Add(new Sh($"{label}#MTSPK@{Py.Hx(a)}", st, ctl, code));
            end = after ? a + ncode : c + nctl; c = d.Find(CTL_MAGIC, end.Value);
        }
        if (!after && end != d.N) throw Red($"{label} SPK: the last shader ends at {(end == null ? "None" : end.Value.ToString())}, not at the end of the package ({Py.Hx(d.N)})");
        if (after && end != null && end > d.N) throw Red($"{label} SPK: the last code area runs past the end of the package ({Py.Hx(end.Value)} > {Py.Hx(d.N)})");
        return o;
    }

    void MtarcShaders(Mem d, string label, List<Sh> o)
    {
        foreach (var (path, m) in MtarcMembers(d, label))
            if (m.StartsWith(MTSPK)) o.AddRange(MtspkShaders(m, $"{label}#{path}"));
    }

    // ---------- Bezel Engine / Falcom ----------
    static readonly byte[] SCNE = Encoding.ASCII.GetBytes("SCNE"), ZSTD_MAGIC = { 0x28, 0xb5, 0x2f, 0xfd };
    const long BIG = 128L << 20;

    IEnumerable<(string path, Mem data)> BeaMembers(Mem d, string label)
    {
        d.Chk(0x20, 16); ulong n = d.RU64(0x20); long arr = (long)d.RU64(0x28);
        bool inline = n != 0 && d.Eq(arr, "ASST"u8);
        for (ulong i = 0; i < n; i++)
        {
            long o = inline ? arr + (long)i * d.U32(arr + 4) : (long)d.U64(arr + 8 * (long)i);
            if (!d.Eq(o, "ASST"u8)) throw Red($"{label}: entry {i} @{Py.Hx(o)} is not an ASST entry");
            long csz, usz, off, nm;
            if (inline) { d.Chk(o + 0x14, 8); csz = d.RU32(o + 0x14); usz = d.RU32(o + 0x18); d.Chk(o + 0x38, 16); off = (long)d.RU64(o + 0x38); nm = (long)d.RU64(o + 0x40); }
            else { d.Chk(o + 0x14, 28); csz = d.RU32(o + 0x14); usz = d.RU32(o + 0x18); off = (long)d.RU64(o + 0x20); nm = (long)d.RU64(o + 0x28); }
            string path = d.Sl(nm + 2, nm + 2 + d.U16(nm)).Utf8Replace();
            Mem data = d.Sl(off, off + csz);
            if (data.StartsWith(ZSTD_MAGIC)) data = Zstd.Decompress(data);
            if (data.N != usz) throw Red($"{label}/{path}: {Py.Hx(data.N)} bytes, the entry says {Py.Hx(usz)}");
            yield return (path, data);
        }
    }

    static List<(string name, long usz, long csz, long off, long fl)> FalcomPkg(Mem d)
    {
        if (d.N < 8 + 0x50) return null;
        long zero = d.RU32(0), n = d.RU32(4);
        if (zero != 0 || n == 0 || 8 + 0x50 * n > d.N) return null;
        if (d.U32(8 + 0x48) != 8 + 0x50 * n) return null;
        var es = new List<(string, long, long, long, long)>();
        for (long o = 8; o < 8 + 0x50 * n; o += 0x50)
        {
            long usz = d.RU32(o + 0x40), csz = d.RU32(o + 0x44), off = d.RU32(o + 0x48), fl = d.RU32(o + 0x4c);
            if (off + csz > d.N) return null;
            es.Add((d.Sl(o, o + 0x40).UntilNul().Utf8Replace(), usz, csz, off, fl));
        }
        return es;
    }

    void FalcomPkgShaders(Mem d, List<(string name, long usz, long csz, long off, long fl)> entries, string label, List<Sh> o)
    {
        var other = new SortedDictionary<long, int>();
        foreach (var (name, usz, csz, off, fl) in entries)
        {
            if (csz == 0) continue;
            Mem m;
            if (fl == 1)
            {
                if (usz > 255 * csz) throw Red($"{label}/{name}: {Py.Hx(usz)} bytes from {Py.Hx(csz)} stored is more than an LZ4 block can hold (255 to 1)");
                try { m = Lz4.Block(d.Sl(off, off + csz), usz); }
                catch (PyExc e) when (e.Name == "LZ4BlockError") { throw Red($"{label}/{name}: its {Py.Hx(csz)} stored bytes are not an LZ4 block ({e.Message})"); }
                if (m.N != usz) throw Red($"{label}/{name}: {Py.Hx(m.N)} bytes, the entry says {Py.Hx(usz)}");
            }
            else if (fl == 0 && csz == usz) m = d.Sl(off, off + csz);
            else { other[fl] = other.GetValueOrDefault(fl) + 1; continue; }
            ScanBlob(m, $"{label}/{name}", o);
        }
        if (other.Count > 0) Log($"[WARN] {label}: {other.Values.Sum()} entries not read, their storage flags (" + string.Join(", ", other.Select(kv => $"{Py.Hx(kv.Key)} × {kv.Value}")) + ") are not ones this reader knows (1 = LZ4, 0 = stored)");
    }

    // ---------- Next Level Games ----------
    static readonly byte[] NLG_DICT = { 0x58, 0x24, 0xf3, 0xa9 }, NLG4 = { 4, 4, 3, 0 };

    static (bool comp, List<(int top, byte[] secs)> recs, List<(long off, long n, long stored, int f)> chunks, List<string> names) NlgDict(Mem d)
    {
        bool comp = d[6] != 0; int nchunk = d[0xc], nrec = d[0xd], nname = d[0xe];
        var recs = new List<(int, byte[])>();
        for (int i = 0; i < nrec; i++) recs.Add((d.U16(0x14 + 0x18 * i), d.Sl(0x18 + 0x18 * i, 0x28 + 0x18 * i).ToArray()));
        long co = 0x10 + 0x18 * nrec;
        var chunks = new List<(long, long, long, int)>();
        for (int i = 0; i < nchunk; i++) { long b = co + 0x10 * i; d.Chk(b, 15); chunks.Add((d.RU32(b), d.RU32(b + 4), d.RU32(b + 8), d.At(b + 14))); }
        var names = new List<string>(); var rest = d.Sl(co + 0x10 * nchunk);
        long p = 0;
        while (names.Count < nname)
        {
            long e = rest.Find(0, p);
            if (e < 0) { names.Add(rest.Sl(p).Latin1()); break; }
            names.Add(rest.Sl(p, e).Latin1()); p = e + 1;
        }
        return (comp, recs, chunks, names);
    }

    static void NlgWalk(byte[] tab, long start, long count, List<long> o)
    {
        for (long i = start; i < start + count; i++)
        {
            if (12 * i + 12 > tab.Length || i < 0) throw PyExc.Struct($"unpack_from requires a buffer of at least {12 * i + 12} bytes for unpacking 12 bytes at offset {12 * i} (actual buffer size is {tab.Length})");
            uint w0 = BitConverter.ToUInt32(tab, (int)(12 * i)), w1 = BitConverter.ToUInt32(tab, (int)(12 * i + 4)), w2 = BitConverter.ToUInt32(tab, (int)(12 * i + 8));
            if ((w0 >> 31) != 0) NlgWalk(tab, w2, w1, o); else o.Add(i);
        }
    }

    static Mem NlgPatchSection(byte[] tab, List<long> order, int s, Mem old, Mem body, long cut, long end, long size)
    {
        // 段缓冲走原生块（段可上百 MB：托管 byte[] 会进大对象堆、手机分堆档下直接 OOM）；尾部超出 old 的部分同 bytearray 补零
        long bn = Math.Max(old.N, size); var a = Mem.Alloc(bn); Span<byte> buf = a.All;
        old.Span.CopyTo(buf); buf[(int)old.N..].Clear();
        Mem keep = end != 0 ? Mem.Copy(old.Sl(cut, end).Span) : Mem.Empty; long cur = 0;
        foreach (long i in order)
        {
            uint w0 = BitConverter.ToUInt32(tab, (int)(12 * i)); long n = BitConverter.ToUInt32(tab, (int)(12 * i + 4)), src = BitConverter.ToUInt32(tab, (int)(12 * i + 8));
            if (((w0 >> 27) & 0xf) != s) continue;
            long al = (w0 & 0x7c00000) != 0 ? 1L << (int)((w0 >> 22) & 0x1f) : 1;
            cur = (cur + al - 1) & -al;
            if (src >= old.N) SetSlice(buf, cur, n, body.Sl(src - old.N, src - old.N + n).Span);
            else if (end != 0 && cut <= src && src < end) SetSlice(buf, cur, n, keep.Sl(src - cut, src - cut + n).Span);
            else if (src != cur) SetSlice(buf, cur, n, Clamp(buf, src, src + n));
            BitConverter.TryWriteBytes(tab.AsSpan((int)(12 * i + 8)), (uint)cur); cur += n;
        }
        GC.KeepAlive(keep.Own);
        return a.M.Sl(0, size);
    }
    /// <summary>buf[a:e]（Python 越界截断）：同一块内的源，SetSlice 的 CopyTo 按 memmove 处理重叠，等价 Python 先取切片再赋值。</summary>
    static ReadOnlySpan<byte> Clamp(Span<byte> b, long a, long e) { a = Math.Clamp(a, 0, b.Length); e = Math.Clamp(e, a, b.Length); return b.Slice((int)a, (int)(e - a)); }
    /// <summary>bytearray 的切片赋值 buf[a:a+n] = v（长度不等时 Python 会伸缩 bytearray；这里按同一规则）。</summary>
    static void SetSlice(Span<byte> buf, long a, long n, ReadOnlySpan<byte> v)
    {
        // nlg_patch_section 里 buf 至少 max(len(old), size) 长、写入都在 size 以内；越界部分 Python 会改变长度，按截断处理（结果只取前 size 字节）
        long lo = Math.Clamp(a, 0, buf.Length), hi = Math.Clamp(a + n, lo, buf.Length);
        int k = (int)Math.Min(hi - lo, v.Length);
        v[..k].CopyTo(buf[(int)lo..]);
    }

    (List<(long off, long stored, long n, long f0, long fc, long fi)> secs, List<(uint k, uint a, uint b)> ents, long ntop, List<(long c, long u)> frames, List<string> names) Nlg4Dict(Mem d, string label)
    {
        d.Chk(0x28, 16); long zlen = d.RU32(0x28), ntop = d.RU32(0x2c), nent = d.RU32(0x30), nfr = d.RU32(0x34); int nsec = d[0x3c];
        if (zlen != d.N - 0x40) throw Red($"{label}: the index says {Py.Hx(zlen)} compressed bytes, the file holds {Py.Hx(d.N - 0x40)}");
        var x = Zstd.Decompress(d.Sl(0x40)); long o = 28L * nsec + 12 * nent;
        var secs = new List<(long, long, long, long, long, long)>();
        for (int i = 0; i < nsec; i++) { long b = 28L * i; x.Chk(b, 28); secs.Add((x.RU32(b), x.RU32(b + 4), x.RU32(b + 8), x.RU32(b + 12), x.RU32(b + 16), x.At(b + 25))); }
        var ents = new List<(uint, uint, uint)>();
        for (long i = 0; i < nent; i++) { long b = 28L * nsec + 12 * i; x.Chk(b, 12); ents.Add((x.RU32(b), x.RU32(b + 4), x.RU32(b + 8))); }
        var frames = new List<(long, long)>();
        for (long i = 0; i < nfr; i++) { long b = o + 8 * ntop + 8 * i; x.Chk(b, 8); frames.Add((x.RU32(b), x.RU32(b + 4))); }
        var tail = x.Sl(o + 8 * ntop + 8 * nfr); var names = SplitNul(tail);
        if (names[^1].N != 0) throw Red($"{label}: the index does not end with its file names");
        for (int s = 0; s < secs.Count; s++)
        {
            var (off, stored, n, f0, fc, _) = secs[s];
            var fr = frames.Skip((int)Math.Min(f0, frames.Count)).Take((int)fc).ToList();
            long sa = fr.Sum(t => t.Item1), sb = fr.Sum(t => t.Item2);
            if (sa != stored || sb != n) throw Red($"{label}: section {s} frames add up to {Py.Hx(sa)} / {Py.Hx(sb)}, the section says {Py.Hx(stored)} / {Py.Hx(n)}");
        }
        return (secs, ents, ntop, frames, names.Take(names.Count - 1).Select(m => m.Latin1()).ToList());
    }
    static List<Mem> SplitNul(Mem m)
    {
        var o = new List<Mem>(); long p = 0;
        while (true) { long e = m.Find(0, p); if (e < 0) { o.Add(m.Sl(p)); return o; } o.Add(m.Sl(p, e)); p = e + 1; }
    }

    (List<(uint k, uint a, uint b)> ents, long ntop, Mem blob) Nlg4Patch(Mem p, int nsec, string label)
    {
        p.Chk(8, 16); long blen = p.RU32(8), ntop = p.RU32(12), nent = p.RU32(16), ns = p.RU32(20);
        if (ns != nsec) throw Red($"{label}: the patch is for {ns} sections, the archive has {nsec}");
        var b = Zstd.Decompress(p.Sl(0x18));
        if (b.N != blen) throw Red($"{label}: the patch body inflates to {Py.Hx(b.N)} bytes, its header says {Py.Hx(blen)}");
        var ents = new List<(uint, uint, uint)>();
        for (long i = 0; i < nent; i++) { b.Chk(12 * i, 12); ents.Add((b.RU32(12 * i), b.RU32(12 * i + 4), b.RU32(12 * i + 8))); }
        return (ents, ntop, b.Sl(12 * nent + 8 * ntop + 20 * ns));
    }

    void Nlg4Shaders(string path, Mem d, string label, List<Sh> o)
    {
        string stem = path.Substring(0, path.Length - ".dict".Length);
        var (secs, ents, ntop, frames, names) = Nlg4Dict(d, label);
        var files = new Dictionary<long, Mem>();
        for (int i = 0; i < names.Count; i++) if (Vfs.Exists($"{stem}.{names[i]}")) files[i + 1] = Vfs.Read($"{stem}.{names[i]}");
        (List<(uint k, uint a, uint b)> ents, long ntop, Mem blob)? patch = Vfs.Exists(stem + ".patch") ? Nlg4Patch(Vfs.Read(stem + ".patch"), secs.Count, label) : null;
        Mem blob = default;
        if (patch != null) (ents, ntop, blob) = patch.Value;
        var cache = new Dictionary<long, Mem?>();
        Mem? Section(long s)
        {
            if (!cache.ContainsKey(s))
            {
                var (off, stored, n, f0, fc, fi) = secs[(int)s];
                if (!files.ContainsKey(fi)) cache[s] = null;
                else
                {
                    var parts = new List<Mem>(); long pp = off;
                    foreach (var (cs, us) in frames.Skip((int)Math.Min(f0, frames.Count)).Take((int)fc)) { parts.Add(Zstd.Decompress(files[fi].Sl(pp, pp + cs))); pp += cs; }
                    var j = Join(parts); cache[s] = j;
                    if (j.N != n) throw Red($"{label}: section {s} inflates to {Py.Hx(j.N)} bytes, the index says {Py.Hx(n)}");
                }
            }
            return cache[s];
        }
        Mem? Data((uint k, uint a, uint b) e)
        {
            long k = e.k, n = e.a, off = e.b; long s = k >> 24; long old = secs[(int)s].n;
            if (patch != null && off >= old) return off == 0xffffffff ? null : blob.Sl(off - old, off - old + n);
            var sec = Section(s); return sec == null ? null : sec.Value.Sl(off, off + n);
        }
        var progs = new List<long>(); var stack = new Stack<(long s0, long n)>(); stack.Push((0, ntop));
        while (stack.Count > 0)
        {
            var (s0, n) = stack.Pop();
            for (long i = s0 + n - 1; i > s0 - 1; i--)
            {
                var (k, a, b) = ents[(int)i];
                if ((k & 0xffffff) == 0x8db400) progs.Add(i);
                else if ((k & 0x800000) != 0) stack.Push((b, a));
            }
        }
        progs.Sort();
        foreach (long i in progs)
        {
            var (k, a, b) = ents[(int)i]; Mem? ctl = null, code = null;
            for (long j = b; j < (long)b + a; j++)
            {
                long t = ents[(int)j].k & 0xffffff; var got = Data(ents[(int)j]);
                if (got == null) continue;
                if (t == 0x0db402 && ctl == null) ctl = got;
                else if (t == 0x0db401 && code == null) code = got;
            }
            if (ctl == null || code == null) throw Red($"{label}: program entry {i} has no shipped control section and code area");
            string st = GlslcStage(ctl.Value, code.Value);
            if (st == null || Check(label, st, ctl.Value, code.Value) != null) throw Red($"{label}: program entry {i}: the control section and code area the list names do not form a shader");
            o.Add(new Sh($"{label}#NLG4@{i}", st, ctl.Value, code.Value));
        }
    }

    void NlgShaders(string path, string label, List<Sh> o)
    {
        var d = Vfs.Read(path); string stem = path.Substring(0, path.Length - ".dict".Length);
        if (d.Sl(4, 8).SeqEq(Mem.Copy(NLG4))) { Nlg4Shaders(path, d, label, o); return; }
        var (comp, recs, chunks, names) = NlgDict(d);
        var files = new Dictionary<int, Mem>();
        for (int i = 0; i < names.Count; i++) if (Vfs.Exists(stem + names[i])) files[i] = Vfs.Read(stem + names[i]);
        Mem? patch = Vfs.Exists(stem + ".patch") ? Vfs.Read(stem + ".patch") : null;
        var cache = new Dictionary<int, Mem>();
        Mem Chunk(int ci)
        {
            if (!cache.TryGetValue(ci, out var v))
            {
                var (off, n, stored, f) = chunks[ci];
                var raw = files[f].Sl(off, off + (comp ? stored : n));
                v = comp ? Inflater.DecompressObj(raw) : raw.Sl(0, n); cache[ci] = v;
                if (v.N != n) throw Red($"{label}: chunk {ci} inflates to {Py.Hx(v.N)} bytes, the index says {Py.Hx(n)}");
            }
            return v;
        }
        ulong mask = 0; Mem body = Mem.Empty; uint[] bsec = null;
        if (patch != null)
        {
            var pt = patch.Value; mask = pt.U64(0); pt.Chk(8, 12); long boff = pt.RU32(8), bstored = pt.RU32(12), bn = pt.RU32(16);
            body = Inflater.Decompress(pt.Sl(boff, boff + bstored));
            if (body.N != bn) throw Red($"{label}: the patch body inflates to {Py.Hx(body.N)} bytes, its header says {Py.Hx(bn)}");
            body.Chk(0, 64); bsec = new uint[16]; for (int i = 0; i < 16; i++) bsec[i] = body.RU32(4 * i);
        }
        for (int v = 0; v < recs.Count; v++)
        {
            var (top, secs) = recs[v];
            var need = new List<int> { v }; foreach (var c in secs) if (c != 0) need.Add(c);
            if (need.Any(ci => !files.ContainsKey(chunks[ci].f))) continue;
            Func<int, Mem> section; List<int> live;
            if ((mask >> v & 1) != 0)
            {
                var pt = patch.Value; long rb = 0x18 + 0xd0 * System.Numerics.BitOperations.PopCount(mask & ((1UL << v) - 1)); pt.Chk(rb, 208);
                var r = new long[52]; for (int i = 0; i < 52; i++) r[i] = pt.RU32(rb + 4 * i);
                var tab = Inflater.Decompress(pt.Sl(r[0], r[0] + r[1])).ToArray();
                if (tab.Length != 12 * r[2]) throw Red($"{label}: variant {v} patch table has {tab.Length} bytes for {r[2]} entries");
                var order = new List<long>(); NlgWalk(tab, 0, r[3] & 0xffff, order);
                var sec = new Dictionary<int, Mem>();
                int vv = v; var secsv = secs;
                section = s =>
                {
                    if (!sec.TryGetValue(s, out var m))
                    {
                        Mem old = secsv[s] != 0 ? Chunk(secsv[s]) : Mem.Empty;
                        m = NlgPatchSection(tab, order, s, old, body.Sl(bsec[s], s < 15 ? bsec[s + 1] : body.N), r[36 + s], r[20 + s], r[4 + s]); sec[s] = m;
                    }
                    return m;
                };
                live = Enumerable.Range(0, 16).Where(s => r[4 + s] != 0).ToList();
            }
            else { var secsv = secs; section = s => Chunk(secsv[s]); live = Enumerable.Range(0, 16).Where(s => secsv[s] != 0).ToList(); }
            foreach (int c in live.Where(s => section(s).StartsWith(CTL_MAGIC)).ToList())
            {
                Mem ctls = section(c); long n = ctls.U32(0x20); bool done = false;
                foreach (int k in live)
                {
                    if (k == c) continue;
                    Mem code = section(k); var found = new List<Sh>(); long p = 0, i = 0; bool bad = false;
                    while (ctls.Sl(i * n, i * n + 4).SeqEq(Mem.Copy(CTL_MAGIC)))
                    {
                        Mem ctl = ctls.Sl(i * n, (i + 1) * n); long ln = ctl.U32(0x704); Mem cd = code.Sl(p, p + ln);
                        string st = GlslcStage(ctl, cd);
                        if (st == null || Check(label, st, ctl, cd) != null) { bad = true; break; }
                        found.Add(new Sh($"{label}#NLG{v}:{c}@{Py.Hx(i * n)}", st, ctl, cd)); p += ln; i++;
                    }
                    if (!bad && found.Count > 0) { o.AddRange(found); done = true; break; }
                }
                if (!done) throw Red($"{label}: variant {v} section {c} holds control sections, but no section of the variant holds their code areas in order");
            }
        }
    }
}
