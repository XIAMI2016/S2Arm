// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// S2Arm 着色器抽取（NxshExtract.cs）用的解码器：全部按公开格式手写，接受 / 拒绝的规则对齐 Python 版实际用到的库
//   （zlib 的 inflate、liblz4 的 LZ4_decompress_safe、liblzma 的 LZMA1 / LZMA2 / xz、python-lz4 的帧解码），
//   因为抽取结果（哪个起点算「解得开」）取决于这些规则，与原链逐字节相同要求这里同口径。
// zstd 用仓内 ZstdSharp.Port（compat/packages，与 pack/nx_unpack 同一份），见 NxshExtract.cs 的 Zstd 类。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

// ---------- Python 异常族的对应（抽取逻辑按 Python 的 except 子句分别捕获） ----------

static class Checksums
{
    static readonly uint[] Crc32T = MakeCrc32();
    static uint[] MakeCrc32()
    {
        var t = new uint[256 * 4];
        for (uint i = 0; i < 256; i++) { uint c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
        for (int i = 0; i < 256; i++) for (int s = 1; s < 4; s++) t[s * 256 + i] = (t[(s - 1) * 256 + i] >> 8) ^ t[t[(s - 1) * 256 + i] & 0xff];
        return t;
    }
    public static uint Crc32(ReadOnlySpan<byte> d, uint crc = 0)
    {
        uint c = ~crc; int i = 0; var t = Crc32T;
        for (; i + 4 <= d.Length; i += 4)
        {
            c ^= BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i));
            c = t[768 + (c & 0xff)] ^ t[512 + ((c >> 8) & 0xff)] ^ t[256 + ((c >> 16) & 0xff)] ^ t[c >> 24];
        }
        for (; i < d.Length; i++) c = t[(c ^ d[i]) & 0xff] ^ (c >> 8);
        return ~c;
    }
    static readonly ulong[] Crc64T = MakeCrc64();
    static ulong[] MakeCrc64()
    {
        var t = new ulong[256];
        for (ulong i = 0; i < 256; i++) { ulong c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xC96C5795D7870F42UL ^ (c >> 1) : c >> 1; t[i] = c; }
        return t;
    }
    public static ulong Crc64(ReadOnlySpan<byte> d)
    {
        ulong c = ~0UL; foreach (byte b in d) c = Crc64T[(c ^ b) & 0xff] ^ (c >> 8); return ~c;
    }
    public static uint Adler32(ReadOnlySpan<byte> d, uint adler = 1)
    {
        uint a = adler & 0xffff, b = adler >> 16; int i = 0;
        while (i < d.Length)
        {
            int n = Math.Min(5552, d.Length - i);
            for (int k = 0; k < n; k++) { a += d[i + k]; b += a; }
            a %= 65521; b %= 65521; i += n;
        }
        return (b << 16) | a;
    }
    public static uint Xxh32(ReadOnlySpan<byte> d, uint seed = 0)
    {
        const uint P1 = 2654435761u, P2 = 2246822519u, P3 = 3266489917u, P4 = 668265263u, P5 = 374761393u;
        int i = 0; uint h;
        if (d.Length >= 16)
        {
            uint v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
            for (; i + 16 <= d.Length; i += 16)
            {
                v1 = R(v1 + BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i)) * P2, 13) * P1;
                v2 = R(v2 + BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i + 4)) * P2, 13) * P1;
                v3 = R(v3 + BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i + 8)) * P2, 13) * P1;
                v4 = R(v4 + BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i + 12)) * P2, 13) * P1;
            }
            h = R(v1, 1) + R(v2, 7) + R(v3, 12) + R(v4, 18);
        }
        else h = seed + P5;
        h += (uint)d.Length;
        for (; i + 4 <= d.Length; i += 4) h = R(h + BinaryPrimitives.ReadUInt32LittleEndian(d.Slice(i)) * P3, 17) * P4;
        for (; i < d.Length; i++) h = R(h + d[i] * P5, 11) * P1;
        h ^= h >> 15; h *= P2; h ^= h >> 13; h *= P3; h ^= h >> 16;
        return h;
        static uint R(uint x, int r) => (x << r) | (x >> (32 - r));
    }
}

/// <summary>可增长的输出缓冲（解码器共用）。前缀可放预置字典（窗口），Out 只取 [Start, Len)。</summary>
sealed class OutBuf
{
    public byte[] B; public int Len; public int Start;
    public OutBuf(int cap = 4096) { B = new byte[Math.Max(cap, 16)]; }
    public void Ensure(long extra)
    {
        long need = (long)Len + extra;
        if (need <= B.Length) return;
        if (need > Array.MaxLength) throw new OutOfMemoryException("解码输出超过单块上限");
        long cap = Math.Max(need, Math.Min((long)B.Length * 2, Array.MaxLength));
        Array.Resize(ref B, (int)cap);
    }
    public byte[] ToArray() { var r = new byte[Len - Start]; Buffer.BlockCopy(B, Start, r, 0, Len - Start); return r; }
    public int Count => Len - Start;
}

/// <summary>Deflate 解码，对齐 zlib inflate 的接受规则与报错（zlib / 原始 / gzip 外壳，预置字典，输出上限）。
/// Status：1 = 流结束（含外壳校验），0 = 输入用完或输出到上限而没结束，-1 = 错误（Err 为 zlib 的报错原文）。</summary>
unsafe sealed class Inflater
{
    public const int Raw = 0, Zlib = 1, Gzip = 2, Auto = 3;
    public int Status; public string Err; public long Used; public OutBuf Out;
    byte* p; long pos, end; ulong bb; int bc;

    public static Inflater Run(byte* src, long n, int wrap, ReadOnlySpan<byte> dict = default, long maxOut = long.MaxValue)
    {
        var z = new Inflater { p = src, end = n };
        // 输出从一个窗口（32 KB）起、按需翻倍：扫描里绝大多数起点是假的、几字节内就报错，按输入长预分配（曾到 64 MB）让一个 12 MB 音频文件扫下来分配 11 GB
        z.Out = new OutBuf((int)Math.Min(Math.Max(n * 4, 1024), 1 << 15));
        if (!dict.IsEmpty) { z.Out.Ensure(dict.Length); dict.CopyTo(z.Out.B); z.Out.Len = z.Out.Start = dict.Length; }
        z.Status = z.Go(wrap, maxOut);
        z.Used = z.pos - (z.bc >> 3);
        return z;
    }
    public byte[] Result() => Out.ToArray();

    bool Need(int n)
    {
        while (bc < n)
        {
            if (pos + 8 <= end && bc <= 56)
            {
                bb |= *(ulong*)(p + pos) << bc; int k = (63 - bc) >> 3; pos += k; bc += k * 8;
                // 只吃整字节：k 个字节放进位缓冲，其余高位在下一次装载时覆盖（先清掉）
                if (bc < 64) bb &= (1UL << bc) - 1;
            }
            else
            {
                if (pos >= end) return false;
                bb |= (ulong)p[pos++] << bc; bc += 8;
            }
        }
        return true;
    }
    uint Bits(int n) => (uint)(bb & ((1UL << n) - 1));
    void Drop(int n) { bb >>= n; bc -= n; }

    int Error(string m) { Err = m; return -1; }

    sealed class Huff
    {
        public short[] Count = new short[16]; public short[] Sym; public int Max; public int Fast = 9;
        public int[] Tab;   // 低 9 位快表：(sym << 4) | len，0 = 不在快表
        public Huff(int n) { Sym = new short[n]; Tab = new int[1 << 9]; }
    }
    // 对齐 zlib inflate_table：超额 → 失败；不完整只在 type != CODES 且最长码长为 1 时允许
    static bool Build(Huff h, ReadOnlySpan<byte> lens, bool codes)
    {
        Array.Clear(h.Count); Array.Clear(h.Tab);
        foreach (var l in lens) h.Count[l]++;
        int max = 15; while (max >= 1 && h.Count[max] == 0) max--;
        h.Max = max;
        if (max == 0) return true;   // 一个码都没有：用到就报错
        int left = 1;
        for (int len = 1; len <= 15; len++) { left <<= 1; left -= h.Count[len]; if (left < 0) return false; }
        if (left > 0 && (codes || max != 1)) return false;
        Span<short> offs = stackalloc short[16];
        offs[1] = 0; for (int len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h.Count[len]);
        for (int s = 0; s < lens.Length; s++) if (lens[s] != 0) h.Sym[offs[lens[s]]++] = (short)s;
        // 快表：规范码逐个铺开
        int code = 0, idx = 0;
        for (int len = 1; len <= 9; len++)
        {
            for (int k = 0; k < h.Count[len]; k++)
            {
                int rev = 0; for (int b = 0; b < len; b++) rev |= ((code >> b) & 1) << (len - 1 - b);
                for (int f = rev; f < 512; f += 1 << len) h.Tab[f] = (h.Sym[idx] << 4) | len;
                code++; idx++;
            }
            code <<= 1;
        }
        return true;
    }
    /// 解一个符号：&gt;= 0 符号；-1 输入不够；-2 无效码
    int Decode(Huff h)
    {
        if (Need(9) || bc > 0)
        {
            if (bc >= 9) { int e = h.Tab[bb & 511]; if (e != 0) { Drop(e & 15); return e >> 4; } }
        }
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; len++)
        {
            if (len > h.Max && len > 1) return -2;
            if (!Need(len)) return -1;
            code |= (int)((bb >> (len - 1)) & 1);
            int count = h.Count[len];
            if (code - count < first) { Drop(len); return h.Sym[index + (code - first)]; }
            index += count; first += count; first <<= 1; code <<= 1;
            if (h.Max == 0) { Drop(len); return -2; }
        }
        return -2;
    }

    static readonly short[] LBase = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static readonly byte[] LExt = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static readonly int[] DBase = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static readonly byte[] DExt = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    static readonly byte[] Order = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    static Huff fixL, fixD;
    static readonly object fixLock = new();
    static void Fixed(out Huff l, out Huff d)
    {
        lock (fixLock)
        {
            if (fixL == null)
            {
                var ll = new byte[288]; int i = 0;
                for (; i < 144; i++) ll[i] = 8; for (; i < 256; i++) ll[i] = 9; for (; i < 280; i++) ll[i] = 7; for (; i < 288; i++) ll[i] = 8;
                var a = new Huff(288); Build(a, ll, false);
                var dl = new byte[32]; for (i = 0; i < 32; i++) dl[i] = 5;
                var b = new Huff(32); Build(b, dl, false);
                fixD = b; fixL = a;
            }
            l = fixL; d = fixD;
        }
    }

    int Go(int wrap, long maxOut)
    {
        bool gz = false; uint gzCrcHead = 0;
        if (wrap == Zlib || wrap == Auto || wrap == Gzip)
        {
            if (!Need(16)) return 0;
            uint h = Bits(16);
            if ((wrap == Gzip || wrap == Auto) && h == 0x8b1f)
            {
                gz = true; Drop(16);
                var hdr = new List<byte> { 0x1f, 0x8b };
                if (!Need(16)) return 0;
                uint fl = Bits(16);
                if ((fl & 0xff) != 8) return Error("unknown compression method");
                if ((fl & 0xe000) != 0) return Error("unknown header flags set");
                hdr.Add((byte)fl); hdr.Add((byte)(fl >> 8)); Drop(16);
                for (int k = 0; k < 6; k++) { if (!Need(8)) return 0; hdr.Add((byte)Bits(8)); Drop(8); }
                uint flags = fl >> 8;
                if ((flags & 4) != 0)
                {
                    if (!Need(16)) return 0; uint xl = Bits(16); hdr.Add((byte)xl); hdr.Add((byte)(xl >> 8)); Drop(16);
                    for (uint k = 0; k < xl; k++) { if (!Need(8)) return 0; hdr.Add((byte)Bits(8)); Drop(8); }
                }
                if ((flags & 8) != 0) for (; ; ) { if (!Need(8)) return 0; byte c = (byte)Bits(8); Drop(8); hdr.Add(c); if (c == 0) break; }
                if ((flags & 16) != 0) for (; ; ) { if (!Need(8)) return 0; byte c = (byte)Bits(8); Drop(8); hdr.Add(c); if (c == 0) break; }
                if ((flags & 2) != 0)
                {
                    if (!Need(16)) return 0; uint hc = Bits(16); Drop(16);
                    if (hc != (Checksums.Crc32(hdr.ToArray()) & 0xffff)) return Error("header crc mismatch");
                }
                gzCrcHead = 0;
            }
            else
            {
                if (wrap == Gzip) return Error("incorrect header check");
                if (((h & 0xff) * 256 + (h >> 8)) % 31 != 0) return Error("incorrect header check");
                if ((h & 0x0f) != 8) return Error("unknown compression method");
                int wb = (int)((h >> 4) & 0x0f) + 8;
                if (wb > 15) return Error("invalid window size");
                if ((h & 0x2000) != 0) { Drop(16); if (!Need(32)) return 0; return Error("need dictionary"); }
                Drop(16);
            }
        }
        int r = Blocks(maxOut);
        if (r != 1) return r;
        if (wrap == Raw) return 1;
        // 外壳尾：先丢到字节边界
        Drop(bc & 7);
        var outSpan = new ReadOnlySpan<byte>(Out.B, Out.Start, Out.Count);
        if (gz)
        {
            if (!Need(32)) return 0; uint crc = Bits(32); Drop(32);
            if (crc != Checksums.Crc32(outSpan, gzCrcHead)) return Error("incorrect data check");
            if (!Need(32)) return 0; uint isz = Bits(32); Drop(32);
            if (isz != (uint)Out.Count) return Error("incorrect length check");
            return 1;
        }
        if (!Need(32)) return 0;
        uint ad = Bits(32); Drop(32);
        ad = BinaryPrimitives.ReverseEndianness(ad);
        if (ad != Checksums.Adler32(outSpan)) return Error("incorrect data check");
        return 1;
    }

    int Blocks(long maxOut)
    {
        var dynL = new Huff(288); var dynD = new Huff(32); var cl = new Huff(19);
        Span<byte> lens = stackalloc byte[320]; var clsBuf = new byte[19];
        // 输出到上限后照 zlib：后续符号只解不写（块尾 / 外壳尾照常处理），遇到要写的就停
        for (; ; )
        {
            if (!Need(3)) return 0;
            uint fin = Bits(1); uint type = (Bits(3) >> 1) & 3; Drop(3);
            Huff L, D;
            if (type == 0)
            {
                Drop(bc & 7);
                if (!Need(32)) return 0;
                uint len = Bits(16), nlen = (uint)((bb >> 16) & 0xffff); Drop(32);
                if (len != (~nlen & 0xffff)) return Error("invalid stored block lengths");
                while (len > 0)
                {
                    long room = maxOut - Out.Count;
                    if (room <= 0) return 0;
                    // 位缓冲里的整字节先用
                    if (bc >= 8)
                    {
                        Out.Ensure(1); Out.B[Out.Len++] = (byte)Bits(8); Drop(8); len--; continue;
                    }
                    long have = end - pos;
                    if (have <= 0) return 0;
                    long take = Math.Min(Math.Min(have, len), room);
                    Out.Ensure(take);
                    new ReadOnlySpan<byte>(p + pos, (int)take).CopyTo(new Span<byte>(Out.B, Out.Len, (int)take));
                    Out.Len += (int)take; pos += take; len -= (uint)take;
                }
                if (fin != 0) return 1;
                continue;
            }
            if (type == 3) return Error("invalid block type");
            if (type == 1) Fixed(out L, out D);
            else
            {
                if (!Need(14)) return 0;
                int nlen = (int)Bits(5) + 257, ndist = (int)((bb >> 5) & 31) + 1, ncode = (int)((bb >> 10) & 15) + 4; Drop(14);
                if (nlen > 286 || ndist > 30) return Error("too many length or distance symbols");
                var cls = clsBuf.AsSpan(); cls.Clear();
                for (int k = 0; k < ncode; k++) { if (!Need(3)) return 0; cls[Order[k]] = (byte)Bits(3); Drop(3); }
                if (!Build(cl, cls, true)) return Error("invalid code lengths set");
                int i = 0; int tot = nlen + ndist; lens.Clear();
                while (i < tot)
                {
                    int s = Decode(cl);
                    if (s == -1) return 0;
                    if (s < 0) return Error("invalid code lengths set");
                    if (s < 16) { lens[i++] = (byte)s; continue; }
                    int rep; byte v = 0;
                    if (s == 16)
                    {
                        if (!Need(2)) return 0;
                        if (i == 0) return Error("invalid bit length repeat");
                        v = lens[i - 1]; rep = 3 + (int)Bits(2); Drop(2);
                    }
                    else if (s == 17) { if (!Need(3)) return 0; rep = 3 + (int)Bits(3); Drop(3); }
                    else { if (!Need(7)) return 0; rep = 11 + (int)Bits(7); Drop(7); }
                    if (i + rep > tot) return Error("invalid bit length repeat");
                    while (rep-- > 0) lens[i++] = v;
                }
                if (lens[256] == 0) return Error("invalid code -- missing end-of-block");
                if (!Build(dynL, lens.Slice(0, nlen), false)) return Error("invalid literal/lengths set");
                if (!Build(dynD, lens.Slice(nlen, ndist), false)) return Error("invalid distances set");
                L = dynL; D = dynD;
            }
            for (; ; )
            {
                int s = Decode(L);
                if (s == -1) return 0;
                if (s == -2) return Error("invalid literal/length code");
                if (s < 256)
                {
                    if (Out.Count >= maxOut) return 0;
                    if (Out.Len >= Out.B.Length) Out.Ensure(1);
                    Out.B[Out.Len++] = (byte)s;
                    continue;
                }
                if (s == 256) break;
                s -= 257;
                if (s >= 29) return Error("invalid literal/length code");
                int e = LExt[s];
                if (!Need(e)) return 0;
                int len = LBase[s] + (int)Bits(e); Drop(e);
                // zlib：长度、距离分几步读；输入不够时这一对不写
                int ds = Decode(D);
                if (ds == -1) return 0;
                if (ds == -2 || ds >= 30) return Error("invalid distance code");
                int de = DExt[ds];
                if (!Need(de)) return 0;
                int dist = DBase[ds] + (int)Bits(de); Drop(de);
                if (Out.Count >= maxOut) return 0;
                if (dist > Out.Len) return Error("invalid distance too far back");
                long room = maxOut - Out.Count; int cp = (int)Math.Min(len, room);
                Out.Ensure(cp);
                var B = Out.B; int o = Out.Len, from = o - dist;
                if (dist >= cp) Buffer.BlockCopy(B, from, B, o, cp);
                else for (int k = 0; k < cp; k++) B[o + k] = B[from + k];
                Out.Len += cp;
                if (cp < len) return 0;
            }
            if (fin != 0) return 1;
        }
    }

    // ---------- Python zlib 接口的几种用法 ----------
    /// zlib.decompress(b, wbits)：必须完整结束；外壳后的多余字节忽略
    public static byte[] Decompress(ReadOnlySpan<byte> b, int wrap)
    {
        fixed (byte* q = b)
        {
            var z = Run(q, b.Length, wrap);
            if (z.Status < 0) throw new ZlibError("Error -3 while decompressing data: " + z.Err);
            if (z.Status == 0) throw new ZlibError("Error -5 while decompressing data: incomplete or truncated stream");
            return z.Result();
        }
    }
    /// decompressobj(wbits).decompress(b, max)：不要求结束，错误抛 zlib.error
    public static byte[] DecompressObj(ReadOnlySpan<byte> b, int wrap, long max = long.MaxValue)
    {
        fixed (byte* q = b)
        {
            var z = Run(q, b.Length, wrap, default, max);
            if (z.Status < 0) throw new ZlibError("Error -3 while decompressing data: " + z.Err);
            return z.Result();
        }
    }
}

/// <summary>LZ4 块解码：对齐 liblz4 LZ4_decompress_safe（/ _usingDict）的边界检查；返回写出字节数，坏数据返回 -1</summary>
static unsafe class Lz4
{
    public static int DecodeSafe(byte* src, int srcSize, byte* dst, int cap, byte* dict = null, int dictSize = 0)
    {
        if (cap == 0) return (srcSize == 1 && src[0] == 0) ? 0 : -1;
        if (srcSize == 0) return -1;
        byte* ip = src, iend = src + srcSize, op = dst, oend = dst + cap;
        const int MFLIMIT = 12, LASTLIT = 5;
        for (; ; )
        {
            if (ip >= iend) return -1;
            uint token = *ip++;
            long length = token >> 4;
            if (length == 15)
            {
                if (ip >= iend - 15) return -1;
                uint s;
                do { s = *ip++; length += s; if (ip >= iend - 15) return -1; } while (s == 255);
            }
            byte* cpy = op + length;
            if (length > oend - op - MFLIMIT || length > (iend - ip) - (2 + 1 + LASTLIT))
            {
                if (ip + length != iend || length > oend - op) return -1;
                Buffer.MemoryCopy(ip, op, length, length);
                op += length;
                break;
            }
            Buffer.MemoryCopy(ip, op, length, length);
            ip += length; op = cpy;
            int offset = ip[0] | (ip[1] << 8); ip += 2;
            long ml = token & 15;
            if (ml == 15)
            {
                uint s;
                do { if (ip >= iend) return -1; s = *ip++; ml += s; if (ip >= iend - LASTLIT + 1) return -1; } while (s == 255);
            }
            ml += 4;
            long back = op - dst;   // 输出里可回指的字节数
            if (offset > back + dictSize) return -1;
            if (ml > oend - op - LASTLIT) return -1;
            if (offset > back)
            {
                // 回指进外部字典
                long inDict = offset - back;
                byte* m = dict + dictSize - inDict;
                if (ml <= inDict) { Buffer.MemoryCopy(m, op, ml, ml); op += ml; continue; }
                Buffer.MemoryCopy(m, op, inDict, inDict); op += inDict; ml -= inDict;
                byte* s2 = dst;
                for (long k = 0; k < ml; k++) op[k] = s2[k];
                op += ml; continue;
            }
            byte* mm = op - offset;
            if (offset == 0) return -1;
            if (offset >= ml) Buffer.MemoryCopy(mm, op, ml, ml);
            else for (long k = 0; k < ml; k++) op[k] = mm[k];
            op += ml;
        }
        return (int)(op - dst);
    }
    /// lz4.block.decompress(src, uncompressed_size=n[, dict])：解出长度必须正好 n
    public static byte[] Block(ReadOnlySpan<byte> src, long n, ReadOnlySpan<byte> dict = default)
    {
        if (n < 0 || n > int.MaxValue) throw new Lz4Error("LZ4 块原长无效");
        var dst = new byte[n]; BlockInto(src, dst, dict); return dst;
    }
    /// 解进 dst（原长 = dst.Length），判据同 Block
    public static void BlockInto(ReadOnlySpan<byte> src, Span<byte> dst, ReadOnlySpan<byte> dict = default)
    {
        int n = dst.Length, r;
        fixed (byte* s = src) fixed (byte* d = dst) fixed (byte* dd = dict)
            r = DecodeSafe(s, src.Length, d, n, dd, dict.Length);
        if (r != n) throw new Lz4Error($"LZ4 块解压失败：返回 {r}，应为 {n}");
    }
}

/// <summary>LZMA1 / LZMA2 / xz 解码（对齐 liblzma 的检查：范围编码首字节 0、距离有效、结束标记后范围码归零、xz 各段 CRC）</summary>
unsafe sealed class LzmaDec
{
    // 输入
    byte* ip; long ipos, iend;
    uint range, code; bool rcInit;
    // 状态
    int lc, lp, pb; uint dictLimit;
    ushort[] probs = Array.Empty<ushort>();
    int state; uint rep0, rep1, rep2, rep3;
    public OutBuf Out;
    long dictStart;   // 字典重置处（输出下标）
    public bool Eopm;

    const int kNumStates = 12, kNumPosBitsMax = 4, kEndPosModelIndex = 14, kNumFullDistances = 128, kNumAlignBits = 4, kMatchMinLen = 2;
    // 概率表布局
    const int IsMatch = 0, IsRep = IsMatch + (kNumStates << kNumPosBitsMax), IsRepG0 = IsRep + kNumStates, IsRepG1 = IsRepG0 + kNumStates,
        IsRepG2 = IsRepG1 + kNumStates, IsRep0Long = IsRepG2 + kNumStates, PosSlot = IsRep0Long + (kNumStates << kNumPosBitsMax),
        SpecPos = PosSlot + (4 << 6), Align = SpecPos + kNumFullDistances - kEndPosModelIndex, LenCoder = Align + (1 << kNumAlignBits),
        RepLenCoder = LenCoder + 514, Literal = RepLenCoder + 514;

    public LzmaDec(OutBuf o) { Out = o; }
    public void SetProps(int lc_, int lp_, int pb_)
    {
        lc = lc_; lp = lp_; pb = pb_;
        int n = Literal + (0x300 << (lc + lp));
        if (probs.Length != n) probs = new ushort[n];
    }
    public void SetDict(uint size) { dictLimit = Math.Max(4096u, (uint)((size + 15L) & ~15L)); }
    public void ResetState()
    {
        Array.Fill(probs, (ushort)1024);
        state = 0; rep0 = rep1 = rep2 = rep3 = 0; rcInit = false;
    }
    public void ResetDict() { dictStart = Out.Len; }
    public void SetInput(byte* p, long n) { ip = p; ipos = 0; iend = n; }
    public long Consumed => ipos;

    bool Norm()
    {
        if (range < (1u << 24))
        {
            if (ipos >= iend) return false;
            range <<= 8; code = (code << 8) | ip[ipos++];
        }
        return true;
    }
    // -1 = 输入不够
    int Bit(int i)
    {
        if (!Norm()) return -1;
        uint pr = probs[i]; uint bound = (range >> 11) * pr;
        if (code < bound) { range = bound; probs[i] = (ushort)(pr + ((2048 - pr) >> 5)); return 0; }
        range -= bound; code -= bound; probs[i] = (ushort)(pr - (pr >> 5)); return 1;
    }
    int Direct(int n, out uint v)
    {
        v = 0;
        for (int k = 0; k < n; k++)
        {
            if (!Norm()) return -1;
            range >>= 1; uint t = (code - range) >> 31; code -= range & (t - 1); v = (v << 1) | (1 - t);
        }
        return 0;
    }
    int Tree(int b, int nbits, out uint v)
    {
        uint m = 1;
        for (int k = 0; k < nbits; k++) { int r = Bit(b + (int)m); if (r < 0) { v = 0; return -1; } m = (m << 1) | (uint)r; }
        v = m - (1u << nbits); return 0;
    }
    int RevTree(int b, int nbits, out uint v)
    {
        uint m = 1; v = 0;
        for (int k = 0; k < nbits; k++) { int r = Bit(b + (int)m); if (r < 0) return -1; m = (m << 1) | (uint)r; v |= (uint)r << k; }
        return 0;
    }
    int Len(int b, int posState, out uint len)
    {
        len = 0; int r = Bit(b);
        if (r < 0) return -1;
        if (r == 0) { if (Tree(b + 2 + (posState << 3), 3, out len) < 0) return -1; return 0; }
        r = Bit(b + 1); if (r < 0) return -1;
        if (r == 0) { if (Tree(b + 2 + 128 + (posState << 3), 3, out len) < 0) return -1; len += 8; return 0; }
        if (Tree(b + 2 + 256, 8, out len) < 0) return -1; len += 16; return 0;
    }

    /// 范围编码初始化（5 字节，首字节必须 0）：1 成功，0 输入不够，-1 错误
    int RcInit()
    {
        if (iend - ipos < 5) return 0;
        if (ip[ipos] != 0) return -1;
        code = BinaryPrimitives.ReadUInt32BigEndian(new ReadOnlySpan<byte>(ip + ipos + 1, 4)); ipos += 5; range = 0xFFFFFFFF; rcInit = true;
        return 1;
    }
    public bool RcFinished => code == 0;

    /// 解码直到输出达到 outLimit（输出下标）或遇到结束标记 / 输入用完。返回 1 = 到上限或结束标记，0 = 输入用完，-1 = 数据错误。
    /// allowEopm：允许结束标记（LZMA2 块内不允许）
    public int Decode(long outLimit, bool allowEopm)
    {
        if (!rcInit) { int ri = RcInit(); if (ri <= 0) return ri; }
        uint pbMask = (1u << pb) - 1, lpMask = (1u << lp) - 1;
        while (Out.Len < outLimit)
        {
            // 每个符号从这里起：输入不够时回滚到符号起点（liblzma 保存半个符号的状态；对完整输入两者一样）
            long sp = ipos; uint sr = range, sc = code; int sst = state; uint s0 = rep0, s1 = rep1, s2 = rep2, s3 = rep3;
            int res = One(pbMask, lpMask, allowEopm);
            if (res == 1) continue;
            if (res == 2) { Eopm = true; return 1; }
            if (res == -1) { ipos = sp; range = sr; code = sc; state = sst; rep0 = s0; rep1 = s1; rep2 = s2; rep3 = s3; return 0; }
            return -1;
        }
        return 1;
    }
    // 概率在回滚时没有复原：只有输入截断时才回滚，此后不再解码，结果只用已写出的字节
    long Full => Math.Min(Out.Len - dictStart, (long)dictLimit);
    int One(uint pbMask, uint lpMask, bool allowEopm)
    {
        long pos = Out.Len - dictStart;
        uint posState = (uint)pos & pbMask;
        int r = Bit(IsMatch + (state << 4) + (int)posState);
        if (r < 0) return -1;
        if (r == 0)
        {
            byte prev = Out.Len > dictStart ? Out.B[Out.Len - 1] : (byte)0;
            int lit = Literal + 0x300 * (int)((((uint)pos & lpMask) << lc) + ((uint)prev >> (8 - lc)));
            uint sym = 1;
            if (state >= 7)
            {
                if ((long)rep0 + 1 > Full) return -3;
                uint mb = Out.B[Out.Len - 1 - rep0];
                do
                {
                    uint bit = (mb >> 7) & 1; mb <<= 1;
                    int b = Bit(lit + (int)(((1 + bit) << 8) + sym));
                    if (b < 0) return -1;
                    sym = (sym << 1) | (uint)b;
                    if (bit != (uint)b) break;
                } while (sym < 0x100);
            }
            while (sym < 0x100) { int b = Bit(lit + (int)sym); if (b < 0) return -1; sym = (sym << 1) | (uint)b; }
            Out.Ensure(1); Out.B[Out.Len++] = (byte)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            return 1;
        }
        uint len;
        r = Bit(IsRep + state); if (r < 0) return -1;
        if (r != 0)
        {
            if (Full == 0) return -3;
            r = Bit(IsRepG0 + state); if (r < 0) return -1;
            if (r == 0)
            {
                r = Bit(IsRep0Long + (state << 4) + (int)posState); if (r < 0) return -1;
                if (r == 0)
                {
                    if ((long)rep0 + 1 > Full) return -3;
                    state = state < 7 ? 9 : 11;
                    Out.Ensure(1); Out.B[Out.Len] = Out.B[Out.Len - 1 - rep0]; Out.Len++;
                    return 1;
                }
            }
            else
            {
                uint dist;
                r = Bit(IsRepG1 + state); if (r < 0) return -1;
                if (r == 0) dist = rep1;
                else
                {
                    r = Bit(IsRepG2 + state); if (r < 0) return -1;
                    if (r == 0) dist = rep2; else { dist = rep3; rep3 = rep2; }
                    rep2 = rep1;
                }
                rep1 = rep0; rep0 = dist;
            }
            if (Len(RepLenCoder, (int)posState, out len) < 0) return -1;
            state = state < 7 ? 8 : 11;
        }
        else
        {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            if (Len(LenCoder, (int)posState, out len) < 0) return -1;
            state = state < 7 ? 7 : 10;
            uint lenState = Math.Min(len, 3u);
            if (Tree(PosSlot + ((int)lenState << 6), 6, out uint slot) < 0) return -1;
            if (slot < 4) rep0 = slot;
            else
            {
                int nd = (int)(slot >> 1) - 1;
                uint dist = (2 | (slot & 1)) << nd;
                if (slot < kEndPosModelIndex)
                {
                    if (RevTree(SpecPos + (int)dist - (int)slot - 1, nd, out uint v) < 0) return -1;
                    dist += v;
                }
                else
                {
                    if (Direct(nd - kNumAlignBits, out uint v) < 0) return -1;
                    dist += v << kNumAlignBits;
                    if (RevTree(Align, kNumAlignBits, out uint a) < 0) return -1;
                    dist += a;
                    if (dist == 0xFFFFFFFF)
                    {
                        if (!allowEopm) return -3;
                        if (!Norm()) return -1;
                        return code == 0 ? 2 : -3;
                    }
                }
                rep0 = dist;
            }
            if ((long)rep0 + 1 > Full) return -3;
        }
        int n = (int)len + kMatchMinLen;
        Out.Ensure(n);
        var B = Out.B; int o = Out.Len; int from = o - 1 - (int)rep0;
        // 匹配可越过本块上限：liblzma 按块原长截（LZMA2 块尾 / 已知原长时剩余部分算错），这里交调用方核长度
        for (int k = 0; k < n; k++) B[o + k] = B[from + k];
        Out.Len += n;
        return 1;
    }

    // ---------- Python lzma 模块的几种用法 ----------
    static bool LcLpPb(int prop, out int lc, out int lp, out int pb)
    {
        lc = prop % 9; lp = (prop / 9) % 5; pb = prop / 45;
        return prop < 225;
    }

    /// FORMAT_RAW LZMA1（Unity 块）：decompress(data, max_length)；→ (输出, eof, 用掉的输入)
    public static byte[] Raw1(ReadOnlySpan<byte> data, int lc, int lp, int pb, uint dict, long maxLen, out bool eof, out long used)
    {
        if (lc + lp > 4 || pb > 4) throw new LzmaError("Invalid or unsupported options");
        var o = new OutBuf((int)Math.Min(maxLen + 64, 1 << 26));
        var d = new LzmaDec(o); d.SetProps(lc, lp, pb); d.SetDict(dict); d.ResetState(); d.ResetDict();
        int r;
        fixed (byte* p = data) { d.SetInput(p, data.Length); r = d.Decode(maxLen, true); }
        if (r < 0) throw new LzmaError("Corrupt input data");
        eof = d.Eopm; used = d.Consumed;
        if (o.Len > maxLen) o.Len = (int)maxLen;
        return o.ToArray();
    }

    /// FORMAT_ALONE：decompress(b, max)（不要求结束）
    public static byte[] Alone(ReadOnlySpan<byte> b, long max)
    {
        if (b.Length < 13) return Array.Empty<byte>();
        if (!LcLpPb(b[0], out int lc, out int lp, out int pb) || lc + lp > 4) throw new LzmaError("Invalid or unsupported options");
        uint dict = BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(1));
        ulong usz = BinaryPrimitives.ReadUInt64LittleEndian(b.Slice(5));
        long lim = usz == ulong.MaxValue ? max : (long)Math.Min(usz, (ulong)max);
        var o = new OutBuf((int)Math.Min(lim + 64, 1 << 26));
        var d = new LzmaDec(o); d.SetProps(lc, lp, pb); d.SetDict(dict); d.ResetState(); d.ResetDict();
        int r;
        fixed (byte* p = b) { d.SetInput(p + 13, b.Length - 13); r = d.Decode(lim, true); }
        if (r < 0) throw new LzmaError("Corrupt input data");
        if (d.Eopm && usz != ulong.MaxValue && (ulong)o.Len != usz) throw new LzmaError("Corrupt input data");
        if (o.Len > lim) o.Len = (int)lim;
        return o.ToArray();
    }

    /// LZMA2 一段（xz 块内）：返回 1 = 正常结束（控制字节 0），0 = 输入不够，-1 = 错误；consumed = 用掉的输入
    public static int Lzma2(byte* p, long n, uint dictSize, OutBuf o, long maxOut, out long consumed)
    {
        var d = new LzmaDec(o); d.SetDict(dictSize);
        // 同 liblzma lzma2_decoder：字典重置（0xE0+ / 0x01）要求下一个 LZMA 块带新属性；0xC0+ 带属性并重置状态，0xA0+ 只重置状态
        long q = 0; bool needDict = true, needProps = true; consumed = 0;
        for (; ; )
        {
            if (q >= n) return 0;
            int c = p[q];
            if (c == 0) { consumed = q + 1; return 1; }
            if (c >= 0xE0 || c == 1) { needProps = true; needDict = true; }
            else if (needDict) return -1;
            if (c >= 0x80)
            {
                if (n - q < 5) return 0;
                long usz = ((long)(c & 0x1F) << 16) + (p[q + 1] << 8) + p[q + 2] + 1;
                long csz = (p[q + 3] << 8) + p[q + 4] + 1;
                q += 5;
                if (c >= 0xC0)
                {
                    if (q >= n) return 0;
                    if (!LcLpPb(p[q], out int lc, out int lp, out int pb) || lc + lp > 4) return -1;
                    d.SetProps(lc, lp, pb); q++; needProps = false; d.ResetState();
                }
                else if (needProps) return -1;
                else if (c >= 0xA0) d.ResetState();
                else d.rcInit = false;
                if (needDict) { needDict = false; d.ResetDict(); }
                if (n - q < csz) return 0;
                long start = o.Len;
                d.SetInput(p + q, csz);
                int r = d.Decode(start + usz, false);
                if (r != 1 || o.Len != start + usz || d.Consumed != csz || !d.RcFinished) return -1;
                if (o.Len - o.Start > maxOut) return -1;
                q += csz;
            }
            else if (c == 1 || c == 2)
            {
                if (n - q < 3) return 0;
                long usz = (p[q + 1] << 8) + p[q + 2] + 1; q += 3;
                if (needDict) { needDict = false; d.ResetDict(); }
                if (n - q < usz) return 0;
                o.Ensure(usz);
                new ReadOnlySpan<byte>(p + q, (int)usz).CopyTo(new Span<byte>(o.B, o.Len, (int)usz));
                o.Len += (int)usz; q += usz;
                d.rcInit = false;
            }
            else return -1;
        }
    }

    static int Vli(ReadOnlySpan<byte> b, ref int i, out ulong v)
    {
        v = 0;
        for (int k = 0; k < 9; k++)
        {
            if (i >= b.Length) return 0;
            byte x = b[i++];
            v |= (ulong)(x & 0x7f) << (7 * k);
            if ((x & 0x80) == 0) { if (x == 0 && k > 0) return -1; return 1; }
        }
        return -1;
    }

    /// FORMAT_XZ 单条流：decompress(b, max)；→ (输出, eof, 用掉的输入)。只支持 LZMA2 过滤器（其余过滤器按错误处理）
    public static byte[] Xz(ReadOnlySpan<byte> b, long max, out bool eof, out long used)
    {
        eof = false; used = 0;
        if (b.Length < 12) return Array.Empty<byte>();
        if (!b.Slice(0, 6).SequenceEqual(new byte[] { 0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00 })) throw new LzmaError("Input format not supported by decoder");
        if (Checksums.Crc32(b.Slice(6, 2)) != BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(8))) throw new LzmaError("Corrupt input data");
        if (b[6] != 0 || (b[7] & 0xF0) != 0) throw new LzmaError("Input format not supported by decoder");
        int check = b[7] & 0x0F;
        int checkSize = check == 0 ? 0 : 4 << ((check - 1) / 3);
        var o = new OutBuf(1 << 16);
        int i = 12;
        var recs = new List<(ulong unpadded, ulong usz)>();
        for (; ; )
        {
            if (i >= b.Length) return o.ToArray();
            int hs = b[i];
            if (hs == 0) break;   // 索引
            int hlen = (hs + 1) * 4;
            if (i + hlen > b.Length) return o.ToArray();
            var h = b.Slice(i, hlen);
            if (Checksums.Crc32(h.Slice(0, hlen - 4)) != BinaryPrimitives.ReadUInt32LittleEndian(h.Slice(hlen - 4))) throw new LzmaError("Corrupt input data");
            int fl = h[1];
            if ((fl & 0x3C) != 0) throw new LzmaError("Input format not supported by decoder");
            int nf = (fl & 3) + 1; int k = 2;
            ulong csz = ulong.MaxValue, usz = ulong.MaxValue;
            if ((fl & 0x40) != 0 && Vli(h.Slice(0, hlen - 4), ref k, out csz) != 1) throw new LzmaError("Corrupt input data");
            if ((fl & 0x80) != 0 && Vli(h.Slice(0, hlen - 4), ref k, out usz) != 1) throw new LzmaError("Corrupt input data");
            uint dictSize = 0;
            for (int f = 0; f < nf; f++)
            {
                if (Vli(h.Slice(0, hlen - 4), ref k, out ulong id) != 1 || Vli(h.Slice(0, hlen - 4), ref k, out ulong ps) != 1) throw new LzmaError("Corrupt input data");
                if (k + (int)ps > hlen - 4) throw new LzmaError("Corrupt input data");
                if (id != 0x21 || f != nf - 1 || ps != 1) throw new LzmaError("Input format not supported by decoder");
                int dc = h[k];
                if (dc > 40) throw new LzmaError("Corrupt input data");
                dictSize = dc == 40 ? 0xFFFFFFFF : (uint)((2 | (dc & 1)) << (dc / 2 + 11));
                k += (int)ps;
            }
            for (; k < hlen - 4; k++) if (h[k] != 0) throw new LzmaError("Corrupt input data");
            i += hlen;
            long before = o.Len;
            int r; long cons;
            fixed (byte* p = b) r = Lzma2(p + i, b.Length - i, dictSize, o, max, out cons);
            if (r < 0) throw new LzmaError("Corrupt input data");
            if (r == 0) { if (o.Len > max) o.Len = (int)max; return o.ToArray(); }
            if (csz != ulong.MaxValue && (ulong)cons != csz) throw new LzmaError("Corrupt input data");
            if (usz != ulong.MaxValue && (ulong)(o.Len - before) != usz) throw new LzmaError("Corrupt input data");
            i += (int)cons;
            ulong unpadded = (ulong)hlen + (ulong)cons + (ulong)checkSize;
            while (((long)cons & 3) != 0) { if (i >= b.Length) return o.ToArray(); if (b[i] != 0) throw new LzmaError("Corrupt input data"); i++; cons++; }
            if (i + checkSize > b.Length) return o.ToArray();
            var blockOut = new ReadOnlySpan<byte>(o.B, (int)before, (int)(o.Len - before));
            if (check == 1 && Checksums.Crc32(blockOut) != BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(i))) throw new LzmaError("Corrupt input data");
            if (check == 4 && Checksums.Crc64(blockOut) != BinaryPrimitives.ReadUInt64LittleEndian(b.Slice(i))) throw new LzmaError("Corrupt input data");
            if (check == 10 && !System.Security.Cryptography.SHA256.HashData(blockOut).AsSpan().SequenceEqual(b.Slice(i, 32))) throw new LzmaError("Corrupt input data");
            i += checkSize;
            recs.Add((unpadded, (ulong)(o.Len - before)));
            if (o.Count > max) { o.Len = o.Start + (int)max; return o.ToArray(); }
        }
        // 索引
        int ix = i; i++;
        var bb = b;
        if (Vli(bb, ref i, out ulong nrec) != 1) return o.ToArray();
        if (nrec != (ulong)recs.Count) throw new LzmaError("Corrupt input data");
        for (int k = 0; k < recs.Count; k++)
        {
            if (Vli(bb, ref i, out ulong up) != 1 || Vli(bb, ref i, out ulong us) != 1) return o.ToArray();
            if (up != recs[k].unpadded || us != recs[k].usz) throw new LzmaError("Corrupt input data");
        }
        while (((i - ix) & 3) != 0) { if (i >= b.Length) return o.ToArray(); if (b[i] != 0) throw new LzmaError("Corrupt input data"); i++; }
        if (i + 4 > b.Length) return o.ToArray();
        if (Checksums.Crc32(b.Slice(ix, i - ix)) != BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(i))) throw new LzmaError("Corrupt input data");
        i += 4;
        int isz = i - ix;
        if (i + 12 > b.Length) return o.ToArray();
        var ft = b.Slice(i, 12);
        if (ft[10] != 0x59 || ft[11] != 0x5A) throw new LzmaError("Corrupt input data");
        if (Checksums.Crc32(ft.Slice(4, 6)) != BinaryPrimitives.ReadUInt32LittleEndian(ft)) throw new LzmaError("Corrupt input data");
        if (((long)BinaryPrimitives.ReadUInt32LittleEndian(ft.Slice(4)) + 1) * 4 != isz) throw new LzmaError("Corrupt input data");
        if (ft[8] != b[6] || ft[9] != b[7]) throw new LzmaError("Corrupt input data");
        i += 12;
        eof = true; used = i;
        if (o.Count > max) o.Len = o.Start + (int)max;
        return o.ToArray();
    }
}

/// <summary>LZ4 帧（python-lz4 LZ4FrameDecompressor 口径：头校验、块校验 / 内容校验、原长）</summary>
static unsafe class Lz4Frame
{
    /// → (内容, 用掉的字节)；不是完整帧 / 校验不过 → null
    public static (byte[] data, long used)? Decode(ReadOnlySpan<byte> b, long max)
    {
        if (b.Length < 7 || BinaryPrimitives.ReadUInt32LittleEndian(b) != 0x184D2204) return null;
        int flg = b[4], bd = b[5];
        if ((flg >> 6) != 1 || (flg & 0x02) != 0 || (bd & 0x8F) != 0) return null;
        int bmax = (bd >> 4) & 7; if (bmax < 4) return null;
        int blockMax = 1 << (8 + 2 * bmax);
        bool indep = (flg & 0x20) != 0, bsum = (flg & 0x10) != 0, csize = (flg & 0x08) != 0, csum = (flg & 0x04) != 0, did = (flg & 0x01) != 0;
        int hl = 6 + (csize ? 8 : 0) + (did ? 4 : 0);
        if (b.Length < hl + 1) return null;
        if (((Checksums.Xxh32(b.Slice(4, hl - 4)) >> 8) & 0xff) != b[hl]) return null;
        if (did) return null;   // 需要字典：python-lz4 没给字典解不了
        ulong contentSize = csize ? BinaryPrimitives.ReadUInt64LittleEndian(b.Slice(6)) : 0;
        int i = hl + 1;
        var o = new OutBuf(1 << 16);
        for (; ; )
        {
            if (i + 4 > b.Length) return null;
            uint w = BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(i)); i += 4;
            if (w == 0) break;
            bool raw = (w & 0x80000000) != 0; int n = (int)(w & 0x7fffffff);
            if (n > blockMax) return null;
            if (i + n + (bsum ? 4 : 0) > b.Length) return null;
            var blk = b.Slice(i, n);
            if (bsum && Checksums.Xxh32(blk) != BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(i + n))) return null;
            if (raw) { o.Ensure(n); blk.CopyTo(new Span<byte>(o.B, o.Len, n)); o.Len += n; }
            else
            {
                o.Ensure(blockMax);
                int dictN = indep ? 0 : Math.Min(o.Len, 65536);
                int r;
                fixed (byte* s = blk) fixed (byte* ob = o.B)
                    r = Lz4.DecodeSafe(s, n, ob + o.Len, blockMax, ob + o.Len - dictN, dictN);
                if (r < 0) return null;
                o.Len += r;
            }
            i += n + (bsum ? 4 : 0);
            if (o.Len > max) return null;
        }
        if (csum)
        {
            if (i + 4 > b.Length) return null;
            if (Checksums.Xxh32(new ReadOnlySpan<byte>(o.B, 0, o.Len)) != BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(i))) return null;
            i += 4;
        }
        if (csize && (ulong)o.Len != contentSize) return null;
        return (o.ToArray(), i);
    }
}

/// <summary>任天堂 / CRI 的几种 LZ（公开格式）</summary>
static class NxLz
{
    /// nxfmt.yaz0_decompress：坏数据抛 ValueError
    public static byte[] Yaz0(ReadOnlySpan<byte> buf)
    {
        if (buf.Length < 16 || buf[0] != (byte)'Y' || buf[1] != (byte)'a' || buf[2] != (byte)'z' || buf[3] != (byte)'0') throw new PyValueError("不是 Yaz0");
        uint n = BinaryPrimitives.ReadUInt32BigEndian(buf.Slice(4));
        if (n > 0x7FFFFFFF) throw new PyValueError("Yaz0 解压后过长");
        var o = new byte[n]; int op = 0, i = 16;
        try
        {
            while (op < n)
            {
                int flags = buf[i++];
                for (int k = 0; k < 8; k++)
                {
                    if (op >= n) break;
                    if ((flags & 0x80) != 0) o[op++] = buf[i++];
                    else
                    {
                        int b1 = buf[i], b2 = buf[i + 1]; i += 2;
                        int dist = (((b1 & 0xF) << 8) | b2) + 1; int ln = b1 >> 4;
                        if (ln == 0) ln = buf[i++] + 0x12; else ln += 2;
                        if (dist > op || op + ln > n) throw new PyValueError("Yaz0 回溯越界");
                        int s = op - dist;
                        for (int c = 0; c < ln; c++) o[op + c] = o[s + c];
                        op += ln;
                    }
                    flags = (flags << 1) & 0xff;
                }
            }
        }
        catch (IndexOutOfRangeException) { throw new PyValueError("Yaz0 截断"); }
        return o;
    }
    public const int MaxOut = 512 << 20;
    public static byte[] Yay0(ReadOnlySpan<byte> b)
    {
        if (b.Length < 16 || !b.Slice(0, 4).SequenceEqual("Yay0"u8)) return null;
        uint usz = BinaryPrimitives.ReadUInt32BigEndian(b.Slice(4)); long lo = BinaryPrimitives.ReadUInt32BigEndian(b.Slice(8)), co = BinaryPrimitives.ReadUInt32BigEndian(b.Slice(12));
        if (usz > MaxOut || !(16 <= lo && lo <= co && co <= b.Length)) return null;
        var o = new List<byte>((int)Math.Min(usz, 1 << 24)); long mp = 16; uint bits = 0; int nb = 0;
        try
        {
            while (o.Count < usz)
            {
                if (nb == 0) { if (mp + 4 > b.Length) return null; bits = BinaryPrimitives.ReadUInt32BigEndian(b.Slice((int)mp)); mp += 4; nb = 32; }
                if ((bits & 0x80000000) != 0) o.Add(b[(int)co++]);
                else
                {
                    if (lo + 2 > b.Length) return null;
                    int v = BinaryPrimitives.ReadUInt16BigEndian(b.Slice((int)lo)); lo += 2; int dist = (v & 0xfff) + 1; int n = v >> 12;
                    if (n == 0) n = b[(int)co++] + 18; else n += 2;
                    if (dist > o.Count) return null;
                    for (int k = 0; k < n; k++) o.Add(o[o.Count - dist]);
                }
                bits <<= 1; nb--;
            }
        }
        catch (IndexOutOfRangeException) { return null; }
        var r = o.ToArray(); return r.Length > usz ? r.AsSpan(0, (int)usz).ToArray() : r;
    }
    public static byte[] Lz1x(ReadOnlySpan<byte> b)
    {
        if (b.Length < 8 || (b[0] != 0x10 && b[0] != 0x11)) return null;
        int t = b[0]; long usz = b[1] | (b[2] << 8) | (b[3] << 16); int p = 4;
        if (usz == 0) { usz = BinaryPrimitives.ReadUInt32LittleEndian(b.Slice(4)); p = 8; }
        if (usz == 0 || usz > MaxOut || usz > (long)b.Length * 9) return null;
        var o = new byte[usz]; long op = 0;
        try
        {
            while (op < usz)
            {
                int flags = b[p++];
                for (int k = 0; k < 8; k++)
                {
                    if (op >= usz) break;
                    if ((flags & (0x80 >> k)) == 0) { o[op++] = b[p++]; continue; }
                    int n, d;
                    if (t == 0x10) { int v = (b[p] << 8) | b[p + 1]; p += 2; n = (v >> 12) + 3; d = (v & 0xfff) + 1; }
                    else
                    {
                        int x = b[p] >> 4;
                        if (x == 0) { n = (((b[p] & 0xf) << 4) | (b[p + 1] >> 4)) + 0x11; d = (((b[p + 1] & 0xf) << 8) | b[p + 2]) + 1; p += 3; }
                        else if (x == 1) { n = (((b[p] & 0xf) << 12) | (b[p + 1] << 4) | (b[p + 2] >> 4)) + 0x111; d = (((b[p + 2] & 0xf) << 8) | b[p + 3]) + 1; p += 4; }
                        else { n = x + 1; d = (((b[p] & 0xf) << 8) | b[p + 1]) + 1; p += 2; }
                    }
                    if (d > op) return null;
                    // Python 版逐字节 append 不截在原长处：超出原长的部分照写，最后按长度判
                    for (int c = 0; c < n; c++)
                    {
                        if (op >= usz) { op++; continue; }
                        o[op] = o[op - d]; op++;
                    }
                }
            }
        }
        catch (IndexOutOfRangeException) { return null; }
        if (op != usz || b.Length - p > 3) return null;
        return o;
    }
    /// crilayla.c 同算法：→ 写出字节数，出错 -1
    public static long Crilayla(ReadOnlySpan<byte> inp, byte[] outb)
    {
        long n = inp.Length, cap = outb.Length;
        if (n < 0x110 || !inp.Slice(0, 8).SequenceEqual("CRILAYLA"u8)) return -1;
        uint us = BinaryPrimitives.ReadUInt32LittleEndian(inp.Slice(8)), ho = BinaryPrimitives.ReadUInt32LittleEndian(inp.Slice(12));
        if ((long)us + 0x100 > cap || (long)ho + 0x10 + 0x100 > n) return -1;
        inp.Slice((int)ho + 0x10, 0x100).CopyTo(outb);
        ReadOnlySpan<int> vle = stackalloc int[] { 2, 3, 5, 8 };
        long off = n - 0x100 - 1; int pool = 0, left = 0;
        long oend = 0x100 + (long)us - 1, done = 0;
        int Nb(ReadOnlySpan<byte> src, int k)
        {
            uint outv = 0; int got = 0;
            while (got < k)
            {
                if (left == 0) { if (off < 0) return -1; pool = src[(int)off--]; left = 8; }
                int t = left < k - got ? left : k - got;
                outv = (outv << t) | (uint)((pool >> (left - t)) & ((1 << t) - 1));
                left -= t; got += t;
            }
            return (int)outv;
        }
        while (done < us)
        {
            int f = Nb(inp, 1); if (f < 0) return -1;
            if (f != 0)
            {
                int r = Nb(inp, 13); if (r < 0) return -1;
                long src = oend - done + r + 3; long len = 3; int lv;
                for (lv = 0; lv < 4; lv++) { int t = Nb(inp, vle[lv]); if (t < 0) return -1; len += t; if (t != (1 << vle[lv]) - 1) break; }
                if (lv == 4) { int t; do { t = Nb(inp, 8); if (t < 0) return -1; len += t; } while (t == 255); }
                for (long k = 0; k < len && done < us; k++) { if (src > oend || src < 0) return -1; outb[oend - done] = outb[src--]; done++; }
            }
            else { int v = Nb(inp, 8); if (v < 0) return -1; outb[oend - done] = (byte)v; done++; }
        }
        return 0x100 + (long)us;
    }
}
