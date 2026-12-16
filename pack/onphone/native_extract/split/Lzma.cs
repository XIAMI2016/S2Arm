// LZMA1 原始流解码（UnityFS 压缩类型 1：5 字节属性 + 原始流；同 Python lzma.LZMADecompressor(FORMAT_RAW, FILTER_LZMA1).decompress(raw, size)）。
//   解到 size 字节或输入用完为止（输入不够时返回已解出的部分，同 Python 的 max_length 读法）；坏数据报 LZMAError。
using System;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public static class Lzma
{
    sealed class Rc
    {
        readonly Mem m; long p; public uint Range = 0xFFFFFFFF, Code; public bool Eof;
        public Rc(Mem src)
        {
            m = src;
            if (m.N < 5) { Eof = true; return; }
            if (m.At(0) != 0) throw Corrupt();
            for (int i = 1; i < 5; i++) Code = (Code << 8) | m.At(i);
            p = 5;
            if (Code == Range) throw Corrupt();
        }
        byte Next() { if (p >= m.N) { Eof = true; return 0; } return m.At(p++); }
        void Norm() { if (Range < (1u << 24)) { Range <<= 8; Code = (Code << 8) | Next(); } }
        public int Bit(ref ushort prob)
        {
            uint bound = (Range >> 11) * prob; int b;
            if (Code < bound) { Range = bound; prob += (ushort)((2048 - prob) >> 5); b = 0; }
            else { Range -= bound; Code -= bound; prob -= (ushort)(prob >> 5); b = 1; }
            Norm(); return b;
        }
        public uint Direct(int n)
        {
            uint r = 0;
            for (int i = 0; i < n; i++)
            {
                Range >>= 1; Code -= Range; uint t = 0u - (Code >> 31); Code += Range & t;
                if (Code == Range) throw Corrupt();
                Norm(); r = (r << 1) + t + 1;
            }
            return r;
        }
        public int Tree(ushort[] probs, int off, int bits)
        {
            int m2 = 1;
            for (int i = 0; i < bits; i++) m2 = (m2 << 1) + Bit(ref probs[off + m2]);
            return m2 - (1 << bits);
        }
        public int RevTree(ushort[] probs, int off, int bits)
        {
            int m2 = 1, sym = 0;
            for (int i = 0; i < bits; i++) { int b = Bit(ref probs[off + m2]); m2 = (m2 << 1) + b; sym |= b << i; }
            return sym;
        }
    }
    static PyExc Corrupt() => new("LZMAError", "Corrupt input data");

    sealed class LenDec
    {
        ushort choice = 1024, choice2 = 1024; readonly ushort[] low = Init(16 << 3), mid = Init(16 << 3), high = Init(256);
        public int Decode(Rc rc, int pos)
        {
            if (rc.Bit(ref choice) == 0) return rc.Tree(low, pos << 3, 3);
            if (rc.Bit(ref choice2) == 0) return 8 + rc.Tree(mid, pos << 3, 3);
            return 16 + rc.Tree(high, 0, 8);
        }
    }
    static ushort[] Init(int n) { var a = new ushort[n]; Array.Fill(a, (ushort)1024); return a; }

    public static unsafe Mem Decode(Mem src, long size, int lc, int lp, int pb, uint dictSize)
    {
        if (lc > 8 || lp > 4 || pb > 4) throw new PyExc("LZMAError", "Invalid or unsupported options");
        if (size < 0 || size > int.MaxValue) throw PyExc.Value("LZMA output too large");
        var ob = Mem.Alloc(size); byte* outb = ob.P; long n = 0;
        var rc = new Rc(src);
        if (rc.Eof) return ob.M.Sl(0, 0);
        var lit = Init(0x300 << (lc + lp));
        var isMatch = Init(12 << 4); var isRep = Init(12); var isRepG0 = Init(12); var isRepG1 = Init(12); var isRepG2 = Init(12); var isRep0Long = Init(12 << 4);
        var posSlot = Init(4 << 6); var posDec = Init(115); var align = Init(16);
        var lenDec = new LenDec(); var repLenDec = new LenDec();
        uint rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0; int state = 0;
        int pbMask = (1 << pb) - 1, lpMask = (1 << lp) - 1;
        while (n < size)
        {
            if (rc.Eof) break;
            int ps = (int)n & pbMask;
            if (rc.Bit(ref isMatch[(state << 4) + ps]) == 0)
            {
                int prev = n > 0 ? outb[n - 1] : 0;
                int baseI = 0x300 * ((((int)n & lpMask) << lc) + (prev >> (8 - lc)));
                int sym = 1;
                if (state >= 7)
                {
                    int mb = outb[n - rep0 - 1];
                    do
                    {
                        int matchBit = (mb >> 7) & 1; mb <<= 1;
                        int b = rc.Bit(ref lit[baseI + ((1 + matchBit) << 8) + sym]); sym = (sym << 1) | b;
                        if (matchBit != b) break;
                    } while (sym < 0x100);
                }
                while (sym < 0x100) sym = (sym << 1) | rc.Bit(ref lit[baseI + sym]);
                if (rc.Eof) break;
                outb[n++] = (byte)sym;
                state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
                continue;
            }
            int len;
            if (rc.Bit(ref isRep[state]) != 0)
            {
                if (n == 0) throw Corrupt();
                if (rc.Bit(ref isRepG0[state]) == 0)
                {
                    if (rc.Bit(ref isRep0Long[(state << 4) + ps]) == 0)
                    {
                        if (rc.Eof) break;
                        state = state < 7 ? 9 : 11; outb[n] = outb[n - rep0 - 1]; n++; continue;
                    }
                }
                else
                {
                    uint dist;
                    if (rc.Bit(ref isRepG1[state]) == 0) dist = rep1;
                    else
                    {
                        if (rc.Bit(ref isRepG2[state]) == 0) dist = rep2; else { dist = rep3; rep3 = rep2; }
                        rep2 = rep1;
                    }
                    rep1 = rep0; rep0 = dist;
                }
                len = repLenDec.Decode(rc, ps); state = state < 7 ? 8 : 11;
            }
            else
            {
                rep3 = rep2; rep2 = rep1; rep1 = rep0;
                len = lenDec.Decode(rc, ps); state = state < 7 ? 7 : 10;
                int lstate = Math.Min(len, 3);
                int slot = rc.Tree(posSlot, lstate << 6, 6);
                if (slot < 4) rep0 = (uint)slot;
                else
                {
                    int nb = (slot >> 1) - 1; uint dist = (uint)((2 | (slot & 1)) << nb);
                    if (slot < 14) dist += (uint)rc.RevTree(posDec, (int)dist - slot - 1, nb);
                    else { dist += rc.Direct(nb - 4) << 4; dist += (uint)rc.RevTree(align, 0, 4); }
                    rep0 = dist;
                    if (rep0 == 0xFFFFFFFF) break;   // 结束标记
                }
            }
            if (rc.Eof) break;
            len += 2;
            if (rep0 >= n) throw Corrupt();
            for (int i = 0; i < len && n < size; i++) { outb[n] = outb[n - rep0 - 1]; n++; }
        }
        ob.Resize(n);
        return ob.M;
    }
}
