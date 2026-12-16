// 直连抽取用到的解压：LZ4 块、zlib / 裸 deflate（自写 inflate，好照 Python zlib 的语义：eof、unused_data、max_length、出错原文）、
//   zstd（ZstdSharp.Port 的底层流式接口，与 graphics/tools/shbake/zstd_lib.py 调 libzstd 的循环一一对应）、Yaz0（graphics/tools/nxfmt.py）。
//   全部纯托管、无反射，NativeAOT 可编（iOS 上不依赖系统库）。
using System;
using System.Collections.Generic;
using System.Linq;
using ZstdSharp.Unsafe;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public static unsafe class Lz4
{
    /// <summary>LZ4_decompress_safe 的托管版：成功返回写出的字节数，出错返回负数（-(出错时的输入位置) - 1，同参考实现）。</summary>
    public static long DecompressSafe(byte* src, long srcLen, byte* dst, long cap)
    {
        long ip = 0, op = 0;
        if (srcLen == 0) return cap == 0 ? 0 : -1;   // 参考实现：空输入只在 cap 为 0 时算成功（且只出 0 字节）
        while (true)
        {
            if (ip >= srcLen) return -ip - 1;
            uint token = src[ip++];
            long lit = token >> 4;
            if (lit == 15)
            {
                uint s;
                do { if (ip >= srcLen) return -ip - 1; s = src[ip++]; lit += s; } while (s == 255);
            }
            if (ip + lit > srcLen || op + lit > cap) return -ip - 1;
            Buffer.MemoryCopy(src + ip, dst + op, cap - op, lit); ip += lit; op += lit;
            if (ip == srcLen) return op;   // 最后一段只有字面量
            if (ip + 2 > srcLen) return -ip - 1;
            long off = src[ip] | (src[ip + 1] << 8); ip += 2;
            if (off == 0 || off > op) return -ip - 1;
            long ml = token & 15;
            if (ml == 15)
            {
                uint s;
                do { if (ip >= srcLen) return -ip - 1; s = src[ip++]; ml += s; } while (s == 255);
            }
            ml += 4;
            if (op + ml > cap) return -ip - 1;
            byte* d = dst + op, m = d - off;
            if (off >= ml) Buffer.MemoryCopy(m, d, ml, ml);
            else for (long k = 0; k < ml; k++) d[k] = m[k];
            op += ml;
        }
    }

    /// <summary>lz4.block.decompress(src, uncompressed_size=n)（pack/onphone/pyshim/lz4 的口径：解出长度必须正好 n，否则 LZ4BlockError）。</summary>
    public static Mem Block(Mem src, long n)
    {
        if (n < 0) throw new PyExc("LZ4BlockError", "替身只支持给定 uncompressed_size、不带字典的块解压");
        var a = Mem.Alloc(n);
        BlockInto(src, a.P, n);
        return a.M;
    }
    /// <summary>同 Block，解到调用方给的 n 字节目的地（NsoImage 按段直接解进镜像，不另开中间缓冲）。</summary>
    public static void BlockInto(Mem src, byte* dst, long n)
    {
        src = src.Solid();
        long r = DecompressSafe(src.P, src.N, dst, n);
        GC.KeepAlive(src.Own);
        if (r != n) throw new PyExc("LZ4BlockError", $"LZ4 块解压失败：返回 {r}，应为 {n}");
    }
}

/// <summary>zlib.decompressobj 的替身：Run 一次喂完整段输入（Python 的用法都是一次 decompress）。</summary>
public sealed unsafe class Inflater
{
    readonly bool zhdr;
    public bool Eof; public long Consumed; public string Err;
    public Inflater(bool zlibHeader) { zhdr = zlibHeader; }

    byte* src; long sn, ip; ulong bitbuf; int bitcnt;
    long max;
    // 历史窗口：输出全留在内存里（Python 的用法都要整份输出），回溯直接读已写出的字节
    NativeMem outBuf; long outLen;

    static PyExc Z(int code, string msg) => new("error", $"Error {code} while decompressing data: {msg}");

    /// <summary>zlib.decompress(data)：整段解，截断报 -5，结尾多出的字节不管（同 CPython）。</summary>
    public static Mem Decompress(Mem data, bool zlib = true)
    {
        var z = new Inflater(zlib);
        var o = z.Run(data, 0);
        if (z.Err != null) throw Z(-3, z.Err);
        if (!z.Eof) throw Z(-5, "incomplete or truncated stream");
        return o;
    }
    /// <summary>zlib.decompressobj(wbits).decompress(data, max_length)：截断不报错（给出解到的部分），坏数据报 -3。</summary>
    public static Mem DecompressObj(Mem data, long maxLength = 0, bool zlib = true)
    {
        var z = new Inflater(zlib);
        var o = z.Run(data, maxLength);
        if (z.Err != null) throw Z(-3, z.Err);
        return o;
    }

    bool Need(int n)
    {
        while (bitcnt < n)
        {
            if (ip >= sn) return false;
            bitbuf |= (ulong)src[ip++] << bitcnt; bitcnt += 8;
        }
        return true;
    }
    uint Bits(int n) { uint v = (uint)(bitbuf & ((1UL << n) - 1)); bitbuf >>= n; bitcnt -= n; return v; }

    void Put(byte b)
    {
        if (outLen == outBuf.N) Grow(outLen + 1);
        outBuf.P[outLen++] = b;
    }
    void Grow(long need)
    {
        long n = Math.Max(need, Math.Max(outBuf.N * 2L, 1 << 16));
        if (n > Array.MaxLength) n = Math.Max(need, Array.MaxLength);
        if (need > Array.MaxLength) throw new PyExc("MemoryError", "");
        outBuf.Resize(n);
    }

    sealed class Huff
    {
        public ushort[] Fast;   // 低 9 位查表：值 = (长度 << 12) | 符号，长度 0 = 走慢路
        public short[] Count = new short[16]; public short[] Sym;
        public int MaxSym;
    }
    const int FastBits = 9;
    static readonly ushort[] LenBase = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static readonly byte[] LenExtra = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static readonly ushort[] DistBase = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static readonly byte[] DistExtra = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    static readonly byte[] ClOrder = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

    /// <summary>按码长建表；返回 null 表示码长集合不合法（over-subscribed，或 incomplete 且不止一个码）。</summary>
    static Huff Build(byte[] lens, int off, int n, bool allowIncomplete)
    {
        var h = new Huff { Sym = new short[n], MaxSym = n };
        for (int i = 0; i < n; i++) h.Count[lens[off + i]]++;
        h.Count[0] = 0;
        int left = 1;
        for (int l = 1; l < 16; l++) { left <<= 1; left -= h.Count[l]; if (left < 0) return null; }
        var offs = new short[16];
        for (int l = 1; l < 15; l++) offs[l + 1] = (short)(offs[l] + h.Count[l]);
        for (int i = 0; i < n; i++) if (lens[off + i] != 0) h.Sym[offs[lens[off + i]]++] = (short)i;
        if (left > 0)
        {
            // zlib inflate_table：不完整的码只在「只有一个码长为 1 的码」时允许（距离码表），文字 / 长度码表不完整报错
            //   （zlib inflate_table：left > 0 且 (type == CODES 或 max != 1) → 不完整；一个码都没有时允许）
            int maxl = 0; for (int l = 1; l < 16; l++) if (h.Count[l] > 0) maxl = l;
            if (maxl != 0 && (!allowIncomplete || maxl != 1)) return null;
        }
        // 快表：枚举所有 ≤ FastBits 的码
        h.Fast = new ushort[1 << FastBits];
        int code = 0, k = 0;
        for (int l = 1; l <= 15; l++)
        {
            for (int c = 0; c < h.Count[l]; c++)
            {
                if (l <= FastBits)
                {
                    int rev = Rev(code, l);
                    for (int f = rev; f < (1 << FastBits); f += 1 << l) h.Fast[f] = (ushort)((l << 12) | h.Sym[k]);
                }
                code++; k++;
            }
            code <<= 1;
        }
        return h;
    }
    static int Rev(int c, int l) { int r = 0; for (int i = 0; i < l; i++) { r = (r << 1) | (c & 1); c >>= 1; } return r; }

    /// <summary>解一个符号：-1 = 输入不够，-2 = 无效码。</summary>
    int Decode(Huff h)
    {
        Need(15);
        if (bitcnt >= FastBits || bitcnt > 0)
        {
            int f = h.Fast[(int)(bitbuf & ((1 << FastBits) - 1))];
            int l = f >> 12;
            if (l != 0 && l <= bitcnt) { bitbuf >>= l; bitcnt -= l; return f & 0xfff; }
        }
        // 慢路：逐位走（canonical 解码，puff.c 的做法）
        int code = 0, first = 0, index = 0; ulong bb = bitbuf; int bc = bitcnt;
        for (int len = 1; len <= 15; len++)
        {
            if (bc == 0) return -1;
            code |= (int)(bb & 1); bb >>= 1; bc--;
            int count = h.Count[len];
            if (code - count < first) { bitbuf = bb; bitcnt = bc; return h.Sym[index + (code - first)]; }
            index += count; first += count; first <<= 1; code <<= 1;
        }
        return -2;
    }

    // 固定霍夫曼表（同 zlib inflate.c fixedtables）：距离码建满 32 个 5 位码（30 / 31 号在 Codes 里判 invalid distance code）。
    //   原先只建 30 个：不完整、Build 判不合法返回 null，凡是带长度 / 距离对的固定块都空引用（12-09 手机直连抽取扫旧版 pak 内联着色器，51 个作业因此整份跳过）；
    //   静态只读初始化：多线程首次用时不再有半初始化的竞争
    static readonly Huff fixedLit = FixedLit(), fixedDist = Build(Enumerable.Repeat((byte)5, 32).ToArray(), 0, 32, false);
    static Huff FixedLit()
    {
        var l = new byte[288];
        for (int i = 0; i < 144; i++) l[i] = 8;
        for (int i = 144; i < 256; i++) l[i] = 9;
        for (int i = 256; i < 280; i++) l[i] = 7;
        for (int i = 280; i < 288; i++) l[i] = 8;
        return Build(l, 0, 288, false);
    }

    public Mem Run(Mem input, long maxLength)
    {
        input = input.Solid(); src = input.P; sn = input.N; ip = 0; bitbuf = 0; bitcnt = 0; max = maxLength;
        outBuf = Mem.Alloc(Math.Min(Math.Min(Math.Max(input.N * 4, 1024), 1 << 22), maxLength > 0 ? maxLength + 258 : int.MaxValue / 2)); outLen = 0;
        Eof = false; Err = null;
        try { Go(); } catch (StopOut) { }
        Consumed = ip - bitcnt / 8;
        long n = max > 0 ? Math.Min(outLen, max) : outLen;
        var a = outBuf; outBuf = null; a.Resize(n);
        GC.KeepAlive(input.Own);
        return a.M;
    }
    sealed class StopOut : Exception { }

    void Go()
    {
        if (zhdr)
        {
            if (!Need(16)) return;
            uint cmf = Bits(8), flg = Bits(8);
            if (((cmf << 8) | flg) % 31 != 0) { Err = "incorrect header check"; return; }
            if ((cmf & 15) != 8) { Err = "unknown compression method"; return; }
            if ((cmf >> 4) + 8 > 15) { Err = "invalid window size"; return; }
            if ((flg & 0x20) != 0) { Err = "need dictionary"; return; }
        }
        while (true)
        {
            if (!Need(3)) return;
            uint last = Bits(1), type = Bits(2);
            if (type == 0)
            {
                Bits(bitcnt & 7);
                if (!Need(32)) return;
                uint len = Bits(16), nlen = Bits(16);
                if ((len ^ 0xffff) != nlen) { Err = "invalid stored block lengths"; return; }
                for (uint i = 0; i < len; i++)
                {
                    if (!Need(8)) return;
                    Put((byte)Bits(8)); if (max > 0 && outLen >= max) throw new StopOut();
                }
            }
            else if (type == 1) { if (!Codes(fixedLit, fixedDist)) return; }
            else if (type == 2)
            {
                if (!Need(14)) return;
                int nlen = (int)Bits(5) + 257, ndist = (int)Bits(5) + 1, ncode = (int)Bits(4) + 4;
                if (nlen > 286 || ndist > 30) { Err = "too many length or distance symbols"; return; }
                var lens = new byte[320];
                for (int i = 0; i < ncode; i++) { if (!Need(3)) return; lens[ClOrder[i]] = (byte)Bits(3); }
                var cl = Build(lens, 0, 19, false);
                if (cl == null) { Err = "invalid code lengths set"; return; }
                var ll = new byte[320]; int idx = 0;
                while (idx < nlen + ndist)
                {
                    int sym = Decode(cl);
                    if (sym == -1) return;
                    if (sym < 0) { Err = "invalid code lengths set"; return; }
                    if (sym < 16) ll[idx++] = (byte)sym;
                    else
                    {
                        byte v = 0; int rep;
                        if (sym == 16)
                        {
                            if (idx == 0) { Err = "invalid bit length repeat"; return; }
                            v = ll[idx - 1]; if (!Need(2)) return; rep = 3 + (int)Bits(2);
                        }
                        else if (sym == 17) { if (!Need(3)) return; rep = 3 + (int)Bits(3); }
                        else { if (!Need(7)) return; rep = 11 + (int)Bits(7); }
                        if (idx + rep > nlen + ndist) { Err = "invalid bit length repeat"; return; }
                        while (rep-- > 0) ll[idx++] = v;
                    }
                }
                if (ll[256] == 0) { Err = "invalid code -- missing end-of-block"; return; }
                var lit = Build(ll, 0, nlen, true);
                if (lit == null) { Err = "invalid literal/lengths set"; return; }
                var dist = Build(ll, nlen, ndist, true);
                if (dist == null) { Err = "invalid distances set"; return; }
                if (!Codes(lit, dist)) return;
            }
            else { Err = "invalid block type"; return; }
            if (last != 0) break;
        }
        if (zhdr)
        {
            Bits(bitcnt & 7);
            if (!Need(32)) return;
            uint want = (Bits(8) << 24) | (Bits(8) << 16) | (Bits(8) << 8) | Bits(8);
            if (Adler(outBuf.P, outLen) != want) { Err = "incorrect data check"; return; }
        }
        Eof = true;
    }

    bool Codes(Huff lit, Huff dist)
    {
        while (true)
        {
            int sym = Decode(lit);
            if (sym == -1) return false;
            if (sym < 0) { Err = "invalid literal/length code"; return false; }
            if (sym < 256) { Put((byte)sym); if (max > 0 && outLen >= max) throw new StopOut(); continue; }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) { Err = "invalid literal/length code"; return false; }
            if (!Need(LenExtra[sym])) return false;
            int len = LenBase[sym] + (int)Bits(LenExtra[sym]);
            int ds = Decode(dist);
            if (ds == -1) return false;
            if (ds < 0 || ds >= 30) { Err = "invalid distance code"; return false; }
            if (!Need(DistExtra[ds])) return false;
            long d = DistBase[ds] + Bits(DistExtra[ds]);
            if (d > outLen) { Err = "invalid distance too far back"; return false; }
            if (outLen + len > outBuf.N) Grow(outLen + len);
            long from = outLen - d;
            byte* ob = outBuf.P; for (int k = 0; k < len; k++) ob[outLen++] = ob[from + k];
            if (max > 0 && outLen >= max) throw new StopOut();
        }
    }

    static uint Adler(byte* b, long n)
    {
        uint a = 1, s = 0; long i = 0;
        while (i < n)
        {
            long end = Math.Min(n, i + 5552);
            for (; i < end; i++) { a += b[i]; s += a; }
            a %= 65521; s %= 65521;
        }
        return (s << 16) | a;
    }
}

/// <summary>zstd 解压（graphics/tools/shbake/zstd_lib.py decompress 的同一循环；ZstdSharp.Port 是 libzstd 的逐行 C# 移植）。</summary>
public static unsafe class Zstd
{
    static readonly Dictionary<byte[], IntPtr> DDicts = new(ReferenceEqualityComparer.Instance);
    static readonly object DLock = new();

    static string Name(nuint r) => Methods.ZSTD_getErrorName(r);

    /// <summary>decompress(数据, dict_bytes=None, max_length=None)；出错抛 ZstdError（ValueError 子类，type 名 ZstdError）。</summary>
    public static Mem Decompress(Mem data, byte[] dict = null, long maxLength = -1)
    {
        ZSTD_DCtx_s* dc = Methods.ZSTD_createDCtx();
        if (dc == null) throw new PyExc("ZstdError", "ZSTD_createDCtx 失败");
        try
        {
            if (dict != null)
            {
                IntPtr dd;
                lock (DLock)
                {
                    if (!DDicts.TryGetValue(dict, out dd))
                    {
                        fixed (byte* p = dict) dd = (IntPtr)Methods.ZSTD_createDDict(p, (nuint)dict.Length);
                        if (dd == IntPtr.Zero) throw new PyExc("ZstdError", "zstd 字典无效");
                        DDicts[dict] = dd;
                    }
                }
                nuint r0 = Methods.ZSTD_DCtx_refDDict(dc, (ZSTD_DDict_s*)dd);
                if (Methods.ZSTD_isError(r0)) throw new PyExc("ZstdError", Name(r0));
            }
            data = data.Solid();
            var inb = new ZSTD_inBuffer_s { src = data.P, size = (nuint)data.N, pos = 0 };
            nuint step = Methods.ZSTD_DStreamOutSize();
            // 输出：帧头记了原长就一次分配到位，否则按块增长
            ulong fcs = data.N >= 18 ? Methods.ZSTD_getFrameContentSize(data.P, (nuint)Math.Min(data.N, 18)) : ulong.MaxValue;
            long cap = fcs < (ulong)Array.MaxLength ? (long)fcs + (long)step : Math.Max((long)step, data.N * 4);
            if (maxLength >= 0) cap = Math.Min(cap, maxLength + (long)step);
            var o = Mem.Alloc(Math.Min(cap, Array.MaxLength)); long total = 0; nuint r = 1;
            while (true)
            {
                if (o.N - total < (long)step)
                {
                    long n = Math.Max(o.N * 2L, total + (long)step);
                    if (total + (long)step > Array.MaxLength) throw new PyExc("MemoryError", "");
                    o.Resize(Math.Min(n, Array.MaxLength));
                }
                nuint got;
                byte* op = o.P;
                {
                    var outb = new ZSTD_outBuffer_s { dst = op + total, size = step, pos = 0 };
                    r = Methods.ZSTD_decompressStream(dc, &outb, &inb);
                    if (Methods.ZSTD_isError(r)) throw new PyExc("ZstdError", Name(r));
                    got = outb.pos;
                }
                total += (long)got;
                if (maxLength >= 0 && total >= maxLength) { total = maxLength; break; }
                if (r == 0 && inb.pos == inb.size) break;
                if (inb.pos == inb.size && got < step) break;
            }
            if (r != 0 && !(maxLength >= 0 && total >= maxLength)) throw new PyExc("ZstdError", "zstd 数据截断（最后一帧没收尾）");
            o.Resize(total);
            GC.KeepAlive(data.Own);
            return o.M;
        }
        finally { Methods.ZSTD_freeDCtx(dc); }
    }
}

public static class Yaz0
{
    /// <summary>graphics/tools/nxfmt.py yaz0_decompress_py 的同一规则。</summary>
    public static Mem Decompress(Mem buf)
    {
        if (buf.N < 16 || !buf.StartsWith("Yaz0"u8)) throw PyExc.Value("不是 Yaz0");
        long n = (long)buf.RU32BE(4);
        if (n > 0x7FFFFFFF) throw PyExc.Value("Yaz0 解压后过长");
        var o = Mem.Alloc(n); var w = o.All; long ol = 0; long i = 16;
        try
        {
            while (ol < n)
            {
                int flags = buf[i]; i++;
                for (int k = 0; k < 8; k++)
                {
                    if (ol >= n) break;
                    if ((flags & 0x80) != 0) { w[(int)ol++] = buf[i]; i++; }
                    else
                    {
                        int b1 = buf[i], b2 = buf[i + 1]; i += 2;
                        long dist = (((b1 & 0xF) << 8) | b2) + 1;
                        long ln = b1 >> 4;
                        if (ln == 0) { ln = buf[i] + 0x12; i++; } else ln += 2;
                        if (dist > ol || ol + ln > n) throw PyExc.Value("Yaz0 回溯越界");
                        long st = ol - dist;
                        for (long q = 0; q < ln; q++) w[(int)(ol + q)] = w[(int)(st + q)];
                        ol += ln;
                    }
                    flags = (flags << 1) & 0xFF;
                }
            }
        }
        catch (PyExc e) when (e.Name == "IndexError") { throw PyExc.Value("Yaz0 截断"); }
        return o.M;
    }
}
