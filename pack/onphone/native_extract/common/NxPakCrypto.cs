// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 共用底层（四）：UE pak 的 AES-256-ECB、NSO 段映射、嵌入密钥查找（pack/onphone 的 pak_crypto 口径）。
//   nxsh/NxshUe.cs 与 ue_orch/UePak.cs 原先各有一份；这里取 ue_orch 那份（KeyFits / 并行 Scan / 对向量寄存器与符号扩展更全），
//   补 nxsh 的 3 参 FindKey 重载（并行度取本机核数）。两份都能认下的密钥唯一（要过整份索引的 SHA-1），并行度不影响选中哪把。
// 另带 LZ4 块解码：NSO 段解压要用，随 PakCrypto 一起搬来（ue_orch 原样；nxsh 另有自己的 Lz4，各用各的）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;

namespace S2A.OnPhone.Common;

/// <summary>LZ4 块解码（语义同 LZ4_decompress_safe：dst 容量 = cap，输入必须恰好用完；返回实际解出的字节）</summary>
public static class Lz4
{
    public static byte[] Decompress(ReadOnlySpan<byte> src, int cap)
    {
        var dst = new byte[cap];
        int n = Decode(src, dst);
        return n == cap ? dst : dst.AsSpan(0, n).ToArray();
    }

    const int MinMatch = 4, LastLiterals = 5, MfLimit = 12, MatchSafeguard = 12;
    static Exception Bad() => new InvalidDataException("LZ4 解压失败：输入损坏或目标容量不够");

    public static int Decode(ReadOnlySpan<byte> src, Span<byte> dst)
    {
        int ip = 0, op = 0, iend = src.Length, oend = dst.Length;
        if (iend == 0) throw Bad();
        if (oend == 0) return iend == 1 && src[0] == 0 ? 0 : throw Bad();
        while (true)
        {
            int token = src[ip++]; long length = token >> 4;
            if (length == 15)
            {
                int s;
                if (ip >= iend - 15) throw Bad();
                do { s = src[ip++]; length += s; if (ip > iend - 15 || length > int.MaxValue) throw Bad(); } while (s == 255);
            }
            long cpy = op + length;
            if (cpy > oend - MfLimit || ip + length > iend - (2 + 1 + LastLiterals))
            {
                if (ip + length != iend || cpy > oend) throw Bad();
                src.Slice(ip, (int)length).CopyTo(dst[op..]);
                op += (int)length;
                return op;
            }
            src.Slice(ip, (int)length).CopyTo(dst[op..]); ip += (int)length; op = (int)cpy;
            int offset = src[ip] | src[ip + 1] << 8; ip += 2;
            long mlen = token & 15;
            if (mlen == 15)
            {
                int s;
                do { s = src[ip++]; mlen += s; if (ip > iend - LastLiterals + 1 || mlen > int.MaxValue) throw Bad(); } while (s == 255);
            }
            mlen += MinMatch;
            if (offset > op) throw Bad();
            long mend = op + mlen;
            if (mend > oend - MatchSafeguard && mend > oend - LastLiterals) throw Bad();
            int m = op - offset;
            if (offset >= mlen) dst.Slice(m, (int)mlen).CopyTo(dst[op..]);   // 不重叠：整段拷
            else for (int k = 0; k < mlen; k++) dst[op + k] = dst[m + k];   // 重叠（offset < 长度）：逐字节，同 LZ4 语义
            op = (int)mend;
        }
    }
}

/// <summary>pak_crypto.py：AES-256-ECB（不去填充）、NSO 段映射、嵌入密钥查找（索引 SHA-1 全符才算）</summary>
public static class PakCrypto
{
    [ThreadStatic] static Aes tAes;
    public static byte[] AesEcb(byte[] key, ReadOnlySpan<byte> data)
    {
        if (key.Length != 32 || data.Length % 16 != 0) throw new PyValueError("AES 密钥长度或块长度无效");
        var a = tAes ??= Aes.Create();
        a.Key = key;
        return a.DecryptEcb(data, PaddingMode.None);
    }

    static readonly List<byte[]> Found = new();   // 本进程已验证通过的密钥

    public static bool KeyFits(byte[] key, byte[] index, byte[] hash)
    {
        long n = BinaryPrimitives.ReadInt32LittleEndian(AesEcb(key, index.AsSpan(0, 16)));
        return 0 < Math.Abs(n) && Math.Abs(n) <= 65536 && SHA1.HashData(AesEcb(key, index)).AsSpan().SequenceEqual(hash);
    }

    public static (byte[] Image, int TextSize) ModuleImage(byte[] data)
    {
        if (data.Length < 4 || data[0] != 'N' || data[1] != 'S' || data[2] != 'O' || data[3] != '0') return (data, 0);
        var image = new MemoryStream(); int textSize = 0;
        for (int i = 0; i < 3; i++)
        {
            int off = 0x10 + 0x10 * i;
            long fo = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(off)), mo = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(off + 4)),
                 size = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(off + 8)), packed = BinaryPrimitives.ReadUInt32LittleEndian(data.AsSpan(0x60 + 4 * i));
            if (fo + packed > data.Length || mo + size > 1 << 30) throw new PyValueError("NSO 段范围无效");
            byte[] raw = data.AsSpan((int)fo, (int)packed).ToArray();
            if ((data[12] >> i & 1) != 0)
            {
                try { raw = Lz4.Decompress(raw, (int)size); }
                catch (InvalidDataException) { throw new PyValueError("NSO 段解压失败"); }
            }
            if (raw.Length != size) throw new PyValueError("NSO 段长度不符");
            if (image.Length < mo + size) image.SetLength(mo + size);
            image.Position = mo; image.Write(raw);
            if (i == 0) { if (mo != 0) throw new PyValueError("NSO text 起点无效"); textSize = (int)size; }
        }
        return (image.ToArray(), textSize);
    }

    /// <summary>直线 ARM64 常量序列存进内存的 32 字节候选（MOVZ/N/K、ADR(P)、ADD 立即数、字面量 / 无符号偏移 / 成对的读写，含 Q 寄存器）；候选只是候选，SHA-1 才算数</summary>
    public static IEnumerable<byte[]> ConstructedKeys(byte[] image, int textSize)
    {
        var regs = new Int128?[32]; var vectors = new byte[32][]; var stores = new Dictionary<int, Dictionary<long, byte>>();
        var seen = new HashSet<string>(); long last = -1024; long L = image.Length;
        for (long pc = 0; pc < textSize - 3; pc += 4)
        {
            uint ins = BinaryPrimitives.ReadUInt32LittleEndian(image.AsSpan((int)pc));
            bool wide = (ins & 0x1f800000) == 0x12800000, adr = (ins & 0x1f000000) == 0x10000000, add = (ins & 0x7f000000) == 0x11000000;
            bool literal = (ins & 0x3b000000) == 0x18000000, unsigned = (ins & 0x3b000000) == 0x39000000, pair = (ins & 0x3a000000) == 0x28000000;
            bool branch = (ins & 0x7c000000) == 0x14000000 || (ins & 0xfe000000) == 0xd6000000;
            if (!(wide || adr || add || literal || unsigned || pair || branch)) continue;
            if (branch || pc - last > 512) { Array.Clear(regs); Array.Clear(vectors); stores.Clear(); }
            last = pc;
            if (branch) continue;
            int rd = (int)(ins & 31), bas = (int)(ins >> 5 & 31);
            if (adr)
            {
                long imm = (ins >> 5 & 0x7ffff) << 2 | (ins >> 29 & 3);
                if ((imm & 1 << 20) != 0) imm -= 1 << 21;
                regs[rd] = (ins >> 31) != 0 ? (pc & ~4095L) + (imm << 12) : pc + imm;
                continue;
            }
            if (add)
            {
                long imm = (ins >> 10 & 4095) << ((ins & 1 << 22) != 0 ? 12 : 0);
                regs[rd] = regs[bas] is { } r ? r + imm : null;
                continue;
            }
            if (wide)
            {
                int shift = (int)(ins >> 21 & 3) * 16; UInt128 imm = (UInt128)(ins >> 5 & 65535) << shift;
                uint op = ins >> 29 & 3; UInt128 mask = (ins >> 31) != 0 ? ulong.MaxValue : uint.MaxValue;
                if (op == 2) regs[rd] = (Int128)imm;
                else if (op == 0) regs[rd] = (Int128)(~imm & mask);
                else if (op == 3 && regs[rd] is { } r) regs[rd] = (Int128)(((UInt128)r & ~((UInt128)65535 << shift) | imm) & mask);
                continue;
            }
            bool vector = (ins & 1 << 26) != 0;
            void Load(int reg, Int128? address, int size)
            {
                bool ok = address is { } a && a >= 0 && a <= L - size;
                if (vector) vectors[reg] = ok ? image.AsSpan((int)address!.Value, size).ToArray() : null;
                else
                {
                    if (!ok) { regs[reg] = null; return; }
                    UInt128 v = 0; int at = (int)address!.Value;
                    for (int j = size - 1; j >= 0; j--) v = v << 8 | image[at + j];
                    regs[reg] = (Int128)v;
                }
            }
            if (literal)
            {
                long imm = ins >> 5 & 0x7ffff;
                if ((imm & 1 << 18) != 0) imm -= 1 << 19;
                int opc = (int)(ins >> 30); int size = vector ? 4 << opc : (opc == 1 ? 8 : 4);
                Load(rd, pc + imm * 4, size); continue;
            }
            var fields = new List<(long Off, int Reg, int Size)>();
            if (unsigned)
            {
                int size = vector && (ins & 1 << 23) != 0 ? 16 : 1 << (int)(ins >> 30);
                fields.Add(((ins >> 10 & 4095) * (long)size, rd, size));
            }
            else
            {
                int size = vector ? 4 << (int)(ins >> 30) : ((ins >> 31) != 0 ? 8 : 4);
                long off = ins >> 15 & 127; off = (off >= 64 ? off - 128 : off) * size;
                fields.Add((off, rd, size)); fields.Add((off + size, (int)(ins >> 10 & 31), size));
            }
            if ((ins & 1 << 22) != 0)
            {
                foreach (var (off, reg, size) in fields) Load(reg, regs[bas] is { } r ? r + off : null, size);
                continue;
            }
            if (!stores.TryGetValue(bas, out var slots)) stores[bas] = slots = new();
            foreach (var (off, reg, size) in fields)
            {
                byte[] raw = new byte[size];
                if (vector) { if (vectors[reg] is not { } vb) continue; vb.AsSpan(0, Math.Min(size, vb.Length)).CopyTo(raw); }
                else
                {
                    if (regs[reg] is not { } r) continue;
                    UInt128 u = (UInt128)r;
                    for (int j = 0; j < size && j < 16; j++) raw[j] = (byte)(u >> (8 * j));
                    if (r < 0) for (int j = 16; j < size; j++) raw[j] = 0xff;
                }
                for (int j = 0; j < size; j++) slots[off + j] = raw[j];
                foreach (long start in new[] { off, off + size - 32 })
                {
                    bool all = true;
                    for (int j = 0; j < 32 && all; j++) all = slots.ContainsKey(start + j);
                    if (!all) continue;
                    var key = new byte[32];
                    for (int j = 0; j < 32; j++) key[j] = slots[start + j];
                    if (seen.Add(Convert.ToHexString(key))) yield return key;
                }
            }
        }
    }

    /// <summary>nxsh 的调用形态：并行度取本机核数</summary>
    public static byte[] FindKey(byte[] image, byte[] index, byte[] hash) => FindKey(image, index, hash, Math.Max(1, Environment.ProcessorCount));

    public static byte[] FindKey(byte[] image, byte[] index, byte[] hash, int workers)
    {
        if (index.Length < 16 || index.Length % 16 != 0) throw new PyValueError("加密索引长度不是 AES 块的整数倍");
        lock (Found) foreach (var k in Found) if (KeyFits(k, index, hash)) return k;
        var (img, textSize) = ModuleImage(image);
        var key = Scan(img, index, hash, workers, textSize > 0 ? ConstructedKeys(img, textSize) : Array.Empty<byte[]>());
        if (key is not null) lock (Found) Found.Add(key);
        return key;
    }

    /// <summary>全镜像回退扫描（4 字节对齐的每个 32 字节窗口）与代码构造候选同时试，谁先命中算谁；能命中的必过整份索引 SHA-1，正常只有一把</summary>
    static byte[] Scan(byte[] image, byte[] index, byte[] hash, int workers, IEnumerable<byte[]> first)
    {
        long end = Math.Max(0, image.Length - 31);
        using var cts = new CancellationTokenSource(); byte[] hit = null;
        var cand = Task.Run(() =>
        {
            foreach (var k in first) { if (cts.IsCancellationRequested) return; if (KeyFits(k, index, hash)) { Interlocked.CompareExchange(ref hit, k, null); cts.Cancel(); return; } }
        });
        long step = end > 0 ? Math.Max(4096, (end + workers * 8 - 1) / (workers * 8) / 4 * 4) : 4096;
        var spans = new List<(long A, long B)>();
        for (long a = 0; a < end; a += step) spans.Add((a, Math.Min(a + step, end)));
        try
        {
            Parallel.ForEach(spans, new ParallelOptions { MaxDegreeOfParallelism = Math.Max(1, workers), CancellationToken = cts.Token }, (sp, st) =>
            {
                byte[] prev = null;
                for (long off = sp.A; off < sp.B; off += 4)
                {
                    if (cts.IsCancellationRequested) { st.Stop(); return; }
                    var key = image.AsSpan((int)off, 32).ToArray();
                    if (prev is not null && key.AsSpan().SequenceEqual(prev)) continue;
                    if (KeyFits(key, index, hash)) { Interlocked.CompareExchange(ref hit, key, null); cts.Cancel(); st.Stop(); return; }
                    prev = key;
                }
            });
        }
        catch (OperationCanceledException) { }
        cand.Wait();
        return hit;
    }
}
