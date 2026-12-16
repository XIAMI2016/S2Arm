// 直连抽取（translator/shader_split.py 的 C# 移植）的字节视图与 Python 语义小件。
//   Mem：一段只读字节（指针 + 64 位长度 + 持有者），对应 Python 里的 bytes / mmap：切片按 Python 规则截断（不拷贝、共享底层），
//   struct.unpack_from 的越界按 Python 报同样的 struct.error 原文（文件读坏时原文进 degrade.tsv，要与 Python 版逐字节相同）。
//   底层只有两种：原生内存块（NativeMem，不进 GC 堆）与文件映射视图；持有者保证切片活着时底层不被回收
//   （经本结构的方法读指针时，持有者至少活到这次读完：底层由终结器释放，持有者一死就 munmap，不能只靠调用方的局部变量）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

/// <summary>sys.exit('[RED] ' + msg) 的替身（Message 不带 [RED] 前缀）。</summary>
public sealed class RedExit : Exception { public RedExit(string m) : base(m) { } }

/// <summary>文件映射视图（包 common 的 Mapped，不另开映射；Ptr / Len 在 Dispose 前有效）。</summary>
public sealed unsafe class MappedView : IDisposable
{
    readonly Mapped m;
    public readonly byte* Ptr; public readonly long Len; public FileWindows Win => m.Win;   // Win 有值 = 地址空间放不下整份映射，按窗口读（Ptr 为空）
    public MappedView(Mapped m) { this.m = m; Ptr = m.Ptr; Len = m.Len; }
    public void Dispose() => m.Dispose();
}

/// <summary>原生内存块：Mem 的持有者，不进 GC 堆（出包分堆档的 SOH / LOH / POH 上限管不到它）。
///   小块走 NativeMemory；不小于 BigAt 的直接向系统要匿名页（自带清零），munmap 当场还系统（macOS malloc 会把 free 掉的大块留在进程里照算足迹，见 common NativeBuf）。
///   释放：无人引用后由终结器放（切片 Mem 带着本对象，切片活着就不放）；占用量记进 GC 内存压力，GC 按原生用量来回收，不会因托管堆小而迟迟不收。</summary>
public sealed unsafe class NativeMem
{
    [DllImport("libc", SetLastError = true)] static extern nint mmap(nint addr, nuint len, int prot, int flags, int fd, nint off);
    [DllImport("libc")] static extern int munmap(nint addr, nuint len);
    const int PROT_RW = 3, MAP_PRIVATE = 2;
    static readonly int MAP_ANON = OperatingSystem.IsLinux() || OperatingSystem.IsAndroid() ? 0x20 : 0x1000;
    static readonly long Page = Environment.SystemPageSize;
    public const long BigAt = 1L << 20;

    public byte* P { get; private set; }
    public long N { get; private set; }
    long cap; bool paged;

    public NativeMem(long n, bool zero = false)
    {
        Check(n);
        var (p, c, pg) = Get(n, zero);
        P = (byte*)p; cap = c; paged = pg; N = n;
        GC.AddMemoryPressure(cap);
    }
    static void Check(long n)
    {
        if (n < 0) throw new ArgumentOutOfRangeException(nameof(n));
        if (n > Array.MaxLength) throw new PyExc("MemoryError", "");
    }
    static (nint p, long cap, bool paged) Get(long n, bool zero)
    {
        if (n >= BigAt)
        {
            nint p = mmap(0, (nuint)n, PROT_RW, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == -1) throw new OutOfMemoryException($"mmap {n} 字节失败（errno {Marshal.GetLastPInvokeError()}）");
            return (p, n, true);
        }
        nuint m = (nuint)Math.Max(n, 1);
        return ((nint)(zero ? NativeMemory.AllocZeroed(m) : NativeMemory.Alloc(m)), (long)m, false);
    }

    /// <summary>改长度（解码器边解边长、解完截到实长）：保留前 min(旧, 新) 字节，P 可能变；只在还没切出 Mem 之前用。</summary>
    public void Resize(long n)
    {
        Check(n);
        if (n == N) return;
        if (paged && n <= cap)
        {
            long keep = Math.Max(Page, (n + Page - 1) / Page * Page);
            if (keep < cap) { munmap((nint)(P + keep), (nuint)(cap - keep)); GC.RemoveMemoryPressure(cap - keep); cap = keep; }
            N = n; return;
        }
        if (!paged && n < BigAt)
        {
            long c = Math.Max(n, 1);
            P = (byte*)NativeMemory.Realloc(P, (nuint)c);
            if (c > cap) GC.AddMemoryPressure(c - cap); else if (c < cap) GC.RemoveMemoryPressure(cap - c);
            cap = c; N = n; return;
        }
        var (q, qc, qp) = Get(n, false);
        Buffer.MemoryCopy(P, (byte*)q, qc, Math.Min(N, n));
        Free();
        P = (byte*)q; cap = qc; paged = qp; N = n;
        GC.AddMemoryPressure(cap);
    }

    public Mem M => new(P, N, this);
    /// <summary>可写视图 [off, off + n)。</summary>
    public Span<byte> W(long off, long n)
    {
        if ((ulong)off > (ulong)N || (ulong)n > (ulong)(N - off)) throw new ArgumentOutOfRangeException(nameof(off));
        return new Span<byte>(P + off, checked((int)n));
    }
    public Span<byte> All => W(0, N);

    /// <summary>当场放掉（持有者确定没有别的切片还在用时；例：Sh.Own 拷出的独占副本落盘之后）。</summary>
    public void Release() { Free(); GC.SuppressFinalize(this); }

    void Free()
    {
        if (P == null) return;
        if (paged) munmap((nint)P, (nuint)cap); else NativeMemory.Free(P);
        GC.RemoveMemoryPressure(cap); P = null;
    }
    ~NativeMem() => Free();
}

public unsafe readonly struct Mem
{
    public readonly byte* P; public readonly long N; public readonly object Own;
    readonly long O;   // 窗口形态（P 空、Own 是 FileWindows）在文件里的起点
    public Mem(byte* p, long n, object own) { P = p; N = n; Own = own; }
    Mem(FileWindows w, long o, long n) { P = null; N = n; Own = w; O = o; }
    ReadOnlySpan<byte> R(long off, int n) => P == null && Own is FileWindows w ? w.Span(O + off, n) : new ReadOnlySpan<byte>(P + off, n);
    /// <summary>原生解码器要裸指针时用：窗口形态读进原生块，其余原样。</summary>
    public Mem Solid()
    {
        if (P != null || Own is not FileWindows w) return this;
        var a = Alloc(N); R(0, (int)N).CopyTo(a.All); return a.M;
    }
    public static readonly Mem Empty = new(null, 0, null);
    /// <summary>读完再放持有者：返回值算出之后才读 Own，持有者活过这次指针读。</summary>
    T K<T>(T v) { GC.KeepAlive(Own); return v; }

    /// <summary>新的原生块（未清零；zero 时清零）。抽取里一切新字节都从这里来。</summary>
    public static NativeMem Alloc(long n, bool zero = false) => new(n, zero);
    /// <summary>任意字节 → 原生拷贝。</summary>
    public static Mem Copy(ReadOnlySpan<byte> s) { var a = Alloc(s.Length); s.CopyTo(a.All); return a.M; }
    public static Mem FromView(MappedView v) => v.Win != null ? new(v.Win, 0, v.Len) : new(v.Ptr, v.Len, v);

    public long Length => N;
    public byte this[long i]
    {
        get
        {
            if (i < 0) i += N;
            if ((ulong)i >= (ulong)N) throw PyExc.Index();
            return K(R(i, 1)[0]);
        }
    }
    /// <summary>不检查的读（调用方已核界）。</summary>
    public byte At(long i) => K(R(i, 1)[0]);

    /// <summary>Python 切片 d[a:b]（负数从尾算、越界截断）：共享底层、不拷贝。</summary>
    public Mem Sl(long a, long b)
    {
        if (a < 0) { a += N; if (a < 0) a = 0; } else if (a > N) a = N;
        if (b < 0) { b += N; if (b < 0) b = 0; } else if (b > N) b = N;
        if (b < a) b = a;
        return P == null && Own is FileWindows w ? new Mem(w, O + a, b - a) : new Mem(P + a, b - a, Own);
    }
    public Mem Sl(long a) => Sl(a, N);

    public ReadOnlySpan<byte> Span
    {
        get { if (N > int.MaxValue) throw new PyExc("OverflowError", "view too large"); return R(0, (int)N); }
    }
    public ReadOnlySpan<byte> SpanAt(long off, int n) => R(off, n);
    public byte[] ToArray() => K(Span.ToArray());

    // ---- struct.unpack_from ----
    /// <summary>struct.unpack_from 的界检查：size = 整个格式的 calcsize；返回规整后的偏移。越界抛 struct.error（Python 原文）。</summary>
    public long Chk(long off, int size)
    {
        if (off < 0)
        {
            if (-off > N) throw PyExc.Struct($"offset {off} out of range for {N}-byte buffer");
            long o = off + N;
            if (o + size > N) throw PyExc.Struct($"not enough data to unpack {size} bytes at offset {off}");
            return o;
        }
        if (off + size > N) throw PyExc.Struct($"unpack_from requires a buffer of at least {off + size} bytes for unpacking {size} bytes at offset {off} (actual buffer size is {N})");
        return off;
    }
    public uint U32(long off) { off = Chk(off, 4); return K(BinaryPrimitives.ReadUInt32LittleEndian(R(off, 4))); }
    public int I32(long off) { off = Chk(off, 4); return K(BinaryPrimitives.ReadInt32LittleEndian(R(off, 4))); }
    public ushort U16(long off) { off = Chk(off, 2); return K(BinaryPrimitives.ReadUInt16LittleEndian(R(off, 2))); }
    public ulong U64(long off) { off = Chk(off, 8); return K(BinaryPrimitives.ReadUInt64LittleEndian(R(off, 8))); }
    public long I64(long off) { off = Chk(off, 8); return K(BinaryPrimitives.ReadInt64LittleEndian(R(off, 8))); }
    // 不检查的读（同一次 unpack_from 里 Chk 过整个格式之后取各字段）
    public uint RU32(long off) => K(BinaryPrimitives.ReadUInt32LittleEndian(R(off, 4)));
    public int RI32(long off) => K(BinaryPrimitives.ReadInt32LittleEndian(R(off, 4)));
    public ushort RU16(long off) => K(BinaryPrimitives.ReadUInt16LittleEndian(R(off, 2)));
    public short RI16(long off) => K(BinaryPrimitives.ReadInt16LittleEndian(R(off, 2)));
    public ulong RU64(long off) => K(BinaryPrimitives.ReadUInt64LittleEndian(R(off, 8)));
    public long RI64(long off) => K(BinaryPrimitives.ReadInt64LittleEndian(R(off, 8)));
    public uint RU32BE(long off) => K(BinaryPrimitives.ReadUInt32BigEndian(R(off, 4)));
    public int RI32BE(long off) => K(BinaryPrimitives.ReadInt32BigEndian(R(off, 4)));
    public ushort RU16BE(long off) => K(BinaryPrimitives.ReadUInt16BigEndian(R(off, 2)));
    public long RI64BE(long off) => K(BinaryPrimitives.ReadInt64BigEndian(R(off, 8)));

    // ---- 比较 / 查找 ----
    /// <summary>d[a:a+len(pat)] == pat（Python 切片语义：越界即不等）。</summary>
    public bool Eq(long a, ReadOnlySpan<byte> pat)
    {
        if (a >= 0 && a + pat.Length <= N) return K(R(a, pat.Length).SequenceEqual(pat));
        var s = Sl(a, a + pat.Length);
        return s.N == pat.Length && s.Span.SequenceEqual(pat);
    }
    public bool StartsWith(ReadOnlySpan<byte> pat) => Eq(0, pat);
    public bool SeqEq(Mem o) { bool r = N == o.N && (N == 0 || R(0, (int)N).SequenceEqual(o.R(0, (int)o.N))); GC.KeepAlive(o.Own); return K(r); }

    /// <summary>bytes.find(pat, start, end)（start / end 按 Python 切片规整）。</summary>
    public long Find(ReadOnlySpan<byte> pat, long start = 0, long end = long.MaxValue)
    {
        if (start < 0) { start += N; if (start < 0) start = 0; }
        if (end == long.MaxValue || end > N) end = N; else if (end < 0) { end += N; if (end < 0) end = 0; }
        if (end - start < pat.Length) return pat.Length == 0 && start <= end ? start : -1;
        if (pat.Length == 0) return start;
        long Chunk = P == null && Own is FileWindows ? FileWindows.Size / 2 : 1L << 30;
        long pos = start;
        while (pos < end)
        {
            long lim = Math.Min(end, pos + Chunk + pat.Length - 1);
            if (lim - pos < pat.Length) break;
            int r = R(pos, (int)(lim - pos)).IndexOf(pat);
            if (r >= 0) return K(pos + r);
            pos += Chunk;
        }
        return -1;
    }
    public long Find(byte b, long start = 0, long end = long.MaxValue)
    {
        Span<byte> one = stackalloc byte[1]; one[0] = b; return Find(one, start, end);
    }
    public bool Contains(ReadOnlySpan<byte> pat) => Find(pat) >= 0;

    /// <summary>re.finditer(re.escape(pat), d, pos)：不重叠的字面量匹配起点。</summary>
    public IEnumerable<long> FindAll(byte[] pat, long pos = 0)
    {
        var self = this;
        long i = self.Find(pat, pos);
        while (i >= 0)
        {
            yield return i;
            i = self.Find(pat, i + Math.Max(1, pat.Length));
        }
    }
    /// <summary>bytes.count(pat)（不重叠）是否大于 0 的场合用 Contains；这里给计数。</summary>
    public int Count(byte[] pat) { int n = 0; foreach (var _ in FindAll(pat)) n++; return n; }

    /// <summary>bytes.index(b'\0', p)：找不到抛 ValueError（Python 原文 subsection not found）。</summary>
    public long Index(byte b, long start)
    {
        long r = Find(b, start);
        if (r < 0) throw PyExc.Value("subsection not found");
        return r;
    }

    /// <summary>d.split(b'\0')[0]（从头到第一个 0）。</summary>
    public Mem UntilNul() { long e = Find(0); return e < 0 ? this : Sl(0, e); }
    public string Latin1() { var sb = new StringBuilder((int)N); for (long i = 0; i < N; i++) sb.Append((char)At(i)); GC.KeepAlive(Own); return sb.ToString(); }
    public string Utf8Replace() => K(Py.DecodeUtf8Replace(Span));
}
