// 卡带镜像（xci / xcz）的安全分区自己解 HFS0，不经 LibHac 的 Xci.OpenPartition（Sha256PartitionFileSystem 读文件时核 HFS0 记的「前段哈希」，对不上就整份读不了）。
//   11-01 生死格斗沙滩排球3 绯红 整合版：安全分区 120 个文件里 30 个（整合进来的 DLC，成对的 .cnmt.nca + 内容 .nca）前段哈希与 HFS0 表不符，文件本身完整
//   （头声明的末端 = 文件长度），c1029c / 盘点都报 2002-4643 解不开。前段哈希只覆盖每个文件开头 hashTargetSize 字节（NCA 头），内容的完整性另有 NCA 分段哈希把关；
//   对不上的由调用方改核 NCA 头签名（Index）。布局：XCI 头 0x130 u64 根 HFS0 位置；HFS0 = 'HFS0'、u32 文件数、u32 串表长、4 字节；每项 0x40 字节：
//   u64 偏移（相对数据区）、u64 大小、u32 名字在串表的偏移、u32 前段哈希长度、8 字节、32 字节 SHA-256；数据区紧跟串表。
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using LibHac;
using LibHac.Fs;
using Microsoft.Win32.SafeHandles;

static partial class P {
    sealed record HfsEntry(string Name, long Offset, long Size, bool HashOk);

    static byte[] ReadAt(FileStream fh, long off, int n) {
        if (off < 0 || n < 0 || off + n > fh.Length) throw new InvalidDataException($"HFS0 读越界：{off:x} + {n:x} > 文件长 {fh.Length:x}");
        byte[] b = new byte[n]; fh.Position = off; fh.ReadExactly(b); return b;
    }

    static List<HfsEntry> ParseHfs0(FileStream fh, long off, bool verify) {
        byte[] h = ReadAt(fh, off, 16);
        if (h[0] != 'H' || h[1] != 'F' || h[2] != 'S' || h[3] != '0') throw new InvalidDataException($"{off:x} 处不是 HFS0");
        int n = BitConverter.ToInt32(h, 4), strsz = BitConverter.ToInt32(h, 8);
        if (n < 0 || n > 65536 || strsz < 0 || strsz > (1 << 24)) throw new InvalidDataException($"HFS0 表头不合理：文件 {n} 个、串表 {strsz} 字节");
        byte[] ents = ReadAt(fh, off + 16, n * 0x40), strs = ReadAt(fh, off + 16 + n * 0x40L, strsz);
        long data = off + 16 + n * 0x40L + strsz; var outl = new List<HfsEntry>();
        for (int i = 0; i < n; i++) {
            int e = i * 0x40; long o = BitConverter.ToInt64(ents, e), sz = BitConverter.ToInt64(ents, e + 8);
            int so = BitConverter.ToInt32(ents, e + 0x10), hts = BitConverter.ToInt32(ents, e + 0x14);
            if (so < 0 || so >= strsz) throw new InvalidDataException($"HFS0 第 {i} 项名字偏移 {so} 超出串表");
            int z = Array.IndexOf(strs, (byte)0, so); string name = Encoding.UTF8.GetString(strs, so, (z < 0 ? strsz : z) - so);
            bool ok = true;
            if (verify && hts > 0) ok = data + o + hts <= fh.Length && SHA256.HashData(ReadAt(fh, data + o, hts)).AsSpan().SequenceEqual(ents.AsSpan(e + 0x20, 32));
            outl.Add(new HfsEntry(name, data + o, sz, ok));
        }
        return outl;
    }

    // → 安全分区里每个文件：名字、在镜像里的绝对偏移、大小、前段哈希对不对
    static List<HfsEntry> SecureEntries(string src) {
        using var fh = SourceSlice.OpenStream(src);
        long root = BitConverter.ToInt64(ReadAt(fh, 0x130, 8), 0);
        var sec = ParseHfs0(fh, root, false).Find(e => e.Name == "secure") ?? throw new InvalidDataException("根 HFS0 里没有 secure 分区");
        return ParseHfs0(fh, sec.Offset, true);
    }
}

// 源文件（xci / nsp）的读视图：一个源文件全进程只开一个句柄，各份内容都是它上面的切片，按偏移读（pread，多线程同时读安全、不加锁）。
//   12-04 普查：13.0.1 补丁 + 99 个 DLC 的整合 xci 导入检查崩在「Too many open files」——原先每打开一份内容就 new LocalStorage 新开一个句柄、从不关，
//   索引的截断核对一份一个、导入检查每份清单 / 内容又各一个，两百多个撞上 macOS 缺省每进程 256 个的上限（启动器从 Finder 起也是 256）。
//   句柄数现在只随源文件个数涨，与内容个数、打开次数无关；并行抽取各线程照旧各拿一份视图，同一句柄上按偏移读互不干扰。
//   Windows：同步句柄上的读由系统按文件对象串行（一个文件对象一次只走一个同步 I/O），32 路读线程退成一路。改成每个读线程各开一个同步句柄
//   （各自的文件对象，彼此不排队）。12-05 曾改用一个重叠 I/O 句柄（FileOptions.Asynchronous）+ 同步 RandomAccess.Read：0.7.2 玩家解包
//   随机崩在「'overlapped' has already been freed」（ThreadPoolBoundHandle.OnNativeIOCompleted，退出码 0xC0000409），被报成「文件结构校验没通过」
//   （12-06 D-TK5G 等三台）。同步读不碰重叠 I/O 与完成端口；句柄数 = 读线程数 × 源文件数，只在 Windows、只随线程涨。Mac / Linux 的 pread 本来就并发，仍全进程一个句柄
sealed class SourceSlice : IStorage {
    static readonly ConcurrentDictionary<string, Lazy<SafeFileHandle>> Handles = new();
    [ThreadStatic] static Dictionary<string, SafeFileHandle> perThread;   // Windows：本线程的句柄（路径 → 句柄），进程退出时由系统收
    readonly SafeFileHandle handle; readonly string path; readonly long start, size;
    SourceSlice(string path, long start, long size) { this.path = path; handle = Open(path); this.start = start; this.size = size; }
    // 读原件一律这样开：别的程序带着写 / 删除权限开着它（下载、网盘、做种软件）也照读。只许别人同时读时 Windows 直接拒绝打开，
    //   而 Windows 上每个读线程各开一次，出包中途被别的程序打开也会断（诊断#f5eae9 / D-NHMT）。内容真被改动由哈希校验认
    internal const FileShare Share = FileShare.ReadWrite | FileShare.Delete;
    internal static FileStream OpenStream(string p, int buffer = 4096) => new(p, FileMode.Open, FileAccess.Read, Share, buffer);
    static SafeFileHandle OpenSync(string p) => File.OpenHandle(p, FileMode.Open, FileAccess.Read, Share, FileOptions.None);
    internal static SafeFileHandle Open(string path) =>
        Handles.GetOrAdd(System.IO.Path.GetFullPath(path), p => new Lazy<SafeFileHandle>(() => OpenSync(p))).Value;
    SafeFileHandle Mine()
    {
        if (!OperatingSystem.IsWindows()) return handle;
        perThread ??= new(StringComparer.Ordinal);
        if (!perThread.TryGetValue(path, out var h)) perThread[path] = h = OpenSync(path);
        return h;
    }
    internal static IStorage Of(string path, long start, long size) => new SourceSlice(System.IO.Path.GetFullPath(path), start, size);
    internal static IStorage Whole(string path) { var p = System.IO.Path.GetFullPath(path); return new SourceSlice(p, 0, RandomAccess.GetLength(Open(p))); }
    // 越界与 LocalStorage 同口径报 OutOfRange：索引的截断核对（读声明的最后一个字节）靠它认出被截断的内容
    public override Result Read(long offset, Span<byte> destination) {
        if (offset < 0 || offset + destination.Length > size) return ResultFs.OutOfRange.Log();
        long at = start + offset; int done = 0; var h = Mine();
        while (done < destination.Length) {
            int got = RandomAccess.Read(h, destination[done..], at + done);
            if (got <= 0) return ResultFs.OutOfRange.Log();
            done += got;
        }
        return Result.Success;
    }
    public override Result Write(long offset, ReadOnlySpan<byte> source) => ResultFs.UnsupportedOperation.Log();
    public override Result Flush() => Result.Success;
    public override Result SetSize(long size) => ResultFs.UnsupportedOperation.Log();
    public override Result GetSize(out long size) { size = this.size; return Result.Success; }
    public override Result OperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer) => ResultFs.UnsupportedOperation.Log();
}
