// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 共用底层（一）：对一段只读字节（托管数组 / 文件映射）的不复制视图，与几种持有点。
//   从 nxsh/NxshRomfs.cs 原样搬来：Mem 数组形态不钉住（数组随最后一个引用回收）、映射形态由 Keep 保住映射；
//   NativeBuf 直接向系统要匿名页（macOS 的 malloc 把 free 掉的大块留在进程里备用，足迹照算）。
// 三个抽取器共用这一份；split 另有自己的 Mem（钉住的托管数组 + 指针语义，避免改动直连抽取那 300 处调用点）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Threading;
using System.Text;

namespace S2A.OnPhone.Common;

/// <summary>按码位比较字符串（Python str 排序 = UTF-8 字节序）</summary>
public sealed class CodePointComparer : IComparer<string>
{
    public static readonly CodePointComparer I = new();
    public int Compare(string a, string b)
    {
        if (ReferenceEquals(a, b)) return 0;
        int n = Math.Min(a.Length, b.Length);
        for (int i = 0; i < n; i++)
        {
            char x = a[i], y = b[i];
            if (x == y) continue;
            // 代理对（码位 ≥ 0x10000）在 UTF-16 里排在 0xE000–0xFFFF 之前，码位序里排在之后：修正
            bool sx = char.IsSurrogate(x), sy = char.IsSurrogate(y);
            if (sx != sy) return sx ? 1 : -1;
            return x < y ? -1 : 1;
        }
        return a.Length.CompareTo(b.Length);
    }
}

/// <summary>Python os.path 的几样字符串操作（POSIX）</summary>
public static class PyPath
{
    public static string Join(string a, string b)
    {
        if (b.StartsWith('/')) return b;
        if (a.Length == 0 || a.EndsWith('/')) return a + b;
        return a + "/" + b;
    }
    public static string Join(string a, params string[] parts) { foreach (var p in parts) a = Join(a, p); return a; }
    public static string Basename(string p) { int i = p.LastIndexOf('/'); return i < 0 ? p : p.Substring(i + 1); }
    public static string Dirname(string p)
    {
        int i = p.LastIndexOf('/') + 1;
        string head = p.Substring(0, i);
        if (head.Length > 0 && head.Trim('/').Length > 0) head = head.TrimEnd('/');
        return head;
    }
    public static (string head, string tail) Split(string p)
    {
        int i = p.LastIndexOf('/') + 1;
        string head = p.Substring(0, i), tail = p.Substring(i);
        if (head.Length > 0 && head.Trim('/').Length > 0) head = head.TrimEnd('/');
        return (head, tail);
    }
    public static string NormPath(string p)
    {
        if (p.Length == 0) return ".";
        int initial = p.StartsWith('/') ? (p.StartsWith("//") && !p.StartsWith("///") ? 2 : 1) : 0;
        var comps = new List<string>();
        foreach (var c in p.Split('/'))
        {
            if (c.Length == 0 || c == ".") continue;
            if (c != ".." || (initial == 0 && comps.Count == 0) || (comps.Count > 0 && comps[^1] == "..")) comps.Add(c);
            else if (comps.Count > 0) comps.RemoveAt(comps.Count - 1);
        }
        string r = string.Join("/", comps);
        if (initial > 0) r = new string('/', initial) + r;
        return r.Length == 0 ? "." : r;
    }
    public static string Abs(string p) => NormPath(p.StartsWith('/') ? p : Join(Directory.GetCurrentDirectory(), p));
    /// os.path.relpath(p, start)
    public static string RelPath(string p, string start)
    {
        var a = Abs(start).Split('/', StringSplitOptions.RemoveEmptyEntries);
        var b = Abs(p).Split('/', StringSplitOptions.RemoveEmptyEntries);
        int i = 0; while (i < a.Length && i < b.Length && a[i] == b[i]) i++;
        var parts = new List<string>();
        for (int k = i; k < a.Length; k++) parts.Add("..");
        for (int k = i; k < b.Length; k++) parts.Add(b[k]);
        return parts.Count == 0 ? "." : string.Join("/", parts);
    }
}

/// <summary>只读字节视图，N 字节。数组形态（A 自 O 起）不钉住：数组随最后一个引用回收（钉住句柄靠终结器放时，每个数组要多活一轮 GC、被抬进 2 代，峰值堆的大半是这类待放数组）；映射形态（P 起）由 Keep 保住映射；
/// 窗口形态（A、P 都空，Keep 是 FileWindows，自 O 起）：地址空间放不下整份映射的大文件，取哪段读哪段</summary>
public readonly unsafe struct Mem
{
    readonly byte[] A; readonly long O; readonly byte* P; public readonly long N; readonly object Keep;
    Mem(byte[] a, long o, byte* p, long n, object keep) { A = a; O = o; P = p; N = n; Keep = keep; }
    internal Mem(byte* p, long n, object keep) : this(null, 0, p, n, keep) { }
    internal Mem(FileWindows w, long o, long n) : this(null, o, null, n, w) { }
    public static Mem Of(byte[] a) => new Mem(a, 0, null, a?.Length ?? 0, null);
    // 取 [o, o+n) 的只读视图；映射形态每次取数读一下 Keep：结构体字段被拆开跟踪时，指针还在用、Keep 先判死被回收会读到已释放的内存
    ReadOnlySpan<byte> S(long o, int n) { GC.KeepAlive(Keep); if (P == null && Keep is FileWindows w) return w.Span(O + o, n); return A != null ? new ReadOnlySpan<byte>(A, (int)(O + o), n) : new ReadOnlySpan<byte>(P + o, n); }
    public long Length => N;
    public byte this[long i] => (ulong)i < (ulong)N ? S(i, 1)[0] : throw new PyIndexError();
    /// Python 切片 data[a:b]（a、b 非负；越界截短）→ 不复制的子视图
    public Mem Sub(long a, long b)
    {
        if (a < 0) a = 0; if (b > N) b = N; if (a > N) a = N; if (b < a) b = a;
        return new Mem(A, O + a, P == null ? null : P + a, b - a, Keep);
    }
    public Mem Sub(long a) => Sub(a, N);
    /// Python 切片复制出 bytes
    public byte[] Bytes(long a, long b)
    {
        var s = Sub(a, b);
        if (s.N > int.MaxValue) throw new OutOfMemoryException("切片过大");
        return s.N == 0 ? Array.Empty<byte>() : s.S(0, (int)s.N).ToArray();
    }
    public byte[] ToArray() => Bytes(0, N);
    public ReadOnlySpan<byte> Span(long a, long b)
    {
        var s = Sub(a, b);
        if (s.N > int.MaxValue) throw new OutOfMemoryException("切片过大");
        return s.S(0, (int)s.N);
    }
    public ReadOnlySpan<byte> All => Span(0, N);
    void Chk(long o, int n) { if (o < 0 || o + n > N) throw new PyStructError($"unpack_from requires a buffer of at least {o + n} bytes"); }
    public uint U32(long o) { Chk(o, 4); return BinaryPrimitives.ReadUInt32LittleEndian(S(o, 4)); }
    public int I32(long o) { Chk(o, 4); return BinaryPrimitives.ReadInt32LittleEndian(S(o, 4)); }
    public ushort U16(long o) { Chk(o, 2); return BinaryPrimitives.ReadUInt16LittleEndian(S(o, 2)); }
    public short I16(long o) { Chk(o, 2); return BinaryPrimitives.ReadInt16LittleEndian(S(o, 2)); }
    public ulong U64(long o) { Chk(o, 8); return BinaryPrimitives.ReadUInt64LittleEndian(S(o, 8)); }
    public long I64(long o) { Chk(o, 8); return BinaryPrimitives.ReadInt64LittleEndian(S(o, 8)); }
    public byte U8(long o) { Chk(o, 1); return S(o, 1)[0]; }
    public uint U32BE(long o) { Chk(o, 4); return BinaryPrimitives.ReadUInt32BigEndian(S(o, 4)); }
    public ushort U16BE(long o) { Chk(o, 2); return BinaryPrimitives.ReadUInt16BigEndian(S(o, 2)); }
    public ulong U64BE(long o) { Chk(o, 8); return BinaryPrimitives.ReadUInt64BigEndian(S(o, 8)); }
    /// data[o:o+len(pat)] == pat
    public bool Eq(long o, ReadOnlySpan<byte> pat) => o >= 0 && o + pat.Length <= N && S(o, pat.Length).SequenceEqual(pat);
    /// bytes.find(pat, start, end)
    public long Find(ReadOnlySpan<byte> pat, long start = 0, long end = long.MaxValue)
    {
        if (start < 0) start = 0; if (end > N) end = N;
        long CH = P == null && Keep is FileWindows ? FileWindows.Size : 1L << 30;
        long s = start;
        while (s + pat.Length <= end)
        {
            long e = Math.Min(end, s + CH + pat.Length - 1);
            int k = S(s, (int)(e - s)).IndexOf(pat);
            if (k >= 0) return s + k;
            if (e >= end) return -1;
            s = e - pat.Length + 1;
        }
        return -1;
    }
    public bool Contains(ReadOnlySpan<byte> pat) => Find(pat) >= 0;
    /// re.finditer(字面量)：不重叠的匹配起点
    public List<long> FindAll(ReadOnlySpan<byte> pat, long start = 0, long end = long.MaxValue)
    {
        var r = new List<long>();
        long i = start;
        for (; ; ) { long k = Find(pat, i, end); if (k < 0) break; r.Add(k); i = k + pat.Length; }
        return r;
    }
    /// 原生解码器要裸指针：数组形态在 using 作用域里临时钉住、出作用域即放；映射形态直接给映射指针
    public MemPin Pin() => Pin(0, N);
    /// 只钉 [a, b)：返回的 P 指向 a。大文件里试解一段时用它，窗口形态只读进这一段
    public MemPin Pin(long a, long b)
    {
        if (P == null && Keep is FileWindows w)
        {
            if (b - a > Array.MaxLength) throw new PyValueError("要一次取的数据过大");
            var (arr, at) = w.Get(O + a, (int)(b - a)); var g = GCHandle.Alloc(arr, GCHandleType.Pinned);
            return new MemPin(g, (byte*)g.AddrOfPinnedObject() + at, null);
        }
        if (A == null) return new MemPin(default, P + a, Keep);
        var h = GCHandle.Alloc(A, GCHandleType.Pinned);
        return new MemPin(h, (byte*)h.AddrOfPinnedObject() + O + a, null);
    }
}

/// <summary>原生内存块：用完 Dispose 当场还系统（同 Python 大 bytes 引用归零即放）；M 视图只在 Dispose 前有效。
/// 直接向系统要匿名页（mmap / munmap），不走 malloc：macOS 的 malloc 把 free 掉的大块留在进程里备用（vmmap「Malloc Large (empty)」，实测峰值时 974 MB 脏页），足迹照算</summary>
public sealed unsafe class NativeBuf : IDisposable
{
    [DllImport("libc", SetLastError = true)] static extern nint mmap(nint addr, nuint len, int prot, int flags, int fd, nint off);
    [DllImport("libc")] static extern int munmap(nint addr, nuint len);
    const int PROT_RW = 3, MAP_PRIVATE = 2;
    static readonly int MAP_ANON = OperatingSystem.IsLinux() || OperatingSystem.IsAndroid() ? 0x20 : 0x1000;
    public byte* P { get; private set; } public readonly long N; readonly nuint len;
    public NativeBuf(long n)
    {
        N = n; len = (nuint)Math.Max(n, 1);
        nint p = mmap(0, len, PROT_RW, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == -1) throw new OutOfMemoryException($"mmap {n} 字节失败（errno {Marshal.GetLastPInvokeError()}）");
        P = (byte*)p;
    }
    public Mem M => new Mem(P, N, this);
    public Span<byte> Span(long o, int n) => new Span<byte>(P + o, n);
    public void Dispose() { if (P != null) { munmap((nint)P, len); P = null; } GC.SuppressFinalize(this); }
    ~NativeBuf() { if (P != null) munmap((nint)P, len); }
}

public unsafe ref struct MemPin
{
    GCHandle h; readonly object keep; public readonly byte* P;
    internal MemPin(GCHandle h, byte* p, object keep) { this.h = h; P = p; this.keep = keep; }
    public void Dispose() { GC.KeepAlive(keep); if (h.IsAllocated) h.Free(); }
}

/// <summary>一个文件的按窗口读：取 [o, o+n) 时若不在最近几个窗口里，就从文件读一段进托管数组。返回的视图自己保住那段数组，窗口换掉也不失效。可多线程同时用。</summary>
public sealed class FileWindows
{
    public const int Size = 16 << 20;
    sealed record Win(long Off, byte[] B);
    readonly RomFile f; readonly Win[] recent = new Win[3]; int turn;
    internal FileWindows(RomFile f) { this.f = f; }
    public (byte[] arr, int at) Get(long o, int n)
    {
        foreach (var w in recent) if (w != null && o >= w.Off && o + n <= w.Off + w.B.Length) return (w.B, (int)(o - w.Off));
        if (o < 0 || o + n > f.Size) throw new PyIndexError();
        // 要的段比窗口大时多读一倍：在一个位置试解不成、挪几个字节再试时不用整段重读
        long len = Math.Min(f.Size - o, Math.Max(Size, Math.Min(2L * n, Array.MaxLength)));
        var b = GC.AllocateUninitializedArray<byte>((int)len);
        if (f.ReadAt(o, b) != b.Length) throw new IOException($"读不满：{f.Path} 自 {o} 起 {len} 字节");
        recent[(uint)Interlocked.Increment(ref turn) % (uint)recent.Length] = new Win(o, b);
        return (b, 0);
    }
    public ReadOnlySpan<byte> Span(long o, int n) { if (n == 0) return default; var (b, at) = Get(o, n); return new ReadOnlySpan<byte>(b, at, n); }
}

/// <summary>文件映射视图（with map_file(...) as d）。同一段文件全进程只映射一份，按引用数放：几路并行各映射一遍十几 GB 的文件，
///   手机的地址空间放不下（「Cannot allocate memory」，整份漏抽）。一份也放不下时退成按窗口读（Win），内容相同</summary>
public sealed unsafe class Mapped : IDisposable
{
    sealed class Share { public MemoryMappedViewAccessor Acc; public MemoryMappedFile Own; public byte* P; public int Refs; }
    static readonly Dictionary<(object file, long off, long size), Share> Live = new();
    readonly (object, long, long) key; Share sh;
    public Mem M { get; private set; }
    /// 裸指针与长度（split 的 MappedView 包这一层，不另开映射）；窗口形态 Ptr 为空、Win 有值
    public readonly byte* Ptr; public readonly long Len; public readonly FileWindows Win;
    /// <summary>超过这么多字节就当映射不下（单测用，环境变量 S2A_MAP_MAX；不设 = 不限）</summary>
    static readonly long Max = long.TryParse(Environment.GetEnvironmentVariable("S2A_MAP_MAX"), out var v) && v > 0 ? v : long.MaxValue;
    /// file：认「同一个文件」的键；open：真要映射时才开；win：映射不下时开随机读句柄；mapped：真映射了一份时回调（计数）
    internal Mapped(object file, long off, long size, Func<(MemoryMappedFile mmf, bool own)> open, Func<RomFile> win, Action mapped)
    {
        if (size == 0) throw new PyValueError("cannot mmap an empty file");
        key = (file, off, size); Len = size;
        for (int round = 0; ; round++)
        {
            lock (Live)
            {
                if (Live.TryGetValue(key, out sh)) { sh.Refs++; break; }
                if (size <= Max) try { sh = Open(off, size, open); Live[key] = sh; mapped(); break; } catch (IOException) { sh = null; }
            }
            if (round == 0 && size <= Max) { GC.Collect(); GC.WaitForPendingFinalizers(); continue; }   // 没人用、等终结器放的旧映射先还回去（终结器也要 Live 这把锁，等的时候不能拿着）
            Win = new FileWindows(win()); M = new Mem(Win, 0, size); GC.SuppressFinalize(this);
            return;
        }
        Ptr = sh.P; M = new Mem(Ptr, size, this);
    }
    static Share Open(long off, long size, Func<(MemoryMappedFile mmf, bool own)> open)
    {
        var (mmf, own) = open(); MemoryMappedViewAccessor acc;
        try { acc = mmf.CreateViewAccessor(off, size, MemoryMappedFileAccess.Read); } catch { if (own) mmf.Dispose(); throw; }
        byte* p = null; acc.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
        return new Share { Acc = acc, Own = own ? mmf : null, P = p + acc.PointerOffset, Refs = 1 };
    }
    void Drop()
    {
        lock (Live)
        {
            if (sh == null) return;
            var s = sh; sh = null;
            if (--s.Refs > 0) return;
            Live.Remove(key); s.Acc.SafeMemoryMappedViewHandle.ReleasePointer(); s.Acc.Dispose(); s.Own?.Dispose();
        }
    }
    public void Dispose() { Drop(); GC.SuppressFinalize(this); }
    ~Mapped() { try { Drop(); } catch { } }
}
