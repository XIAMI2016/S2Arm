// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 共用底层（二）：标准 RomFS 镜像 + 按路径读（graphics/nvn/tools/romfs_list.py + pack/romfs_img.py 的同口径移植）。
//   目录形态照读目录；目录不在、旁边有 <目录>.std 就从标准 RomFS 镜像读（出包不落散文件）。
//   盘点顺序、walk 顺序、文件路径拼法与 Python 版相同（抽取结果里来源路径、「首个来源」都取决于它们）。
// 三份旧实现合成这一份：镜像取 nxsh（mmap + SafeFileHandle + RTree，内存改造后峰值 0.7 GB 以内）；
//   RomFile 取 ue_orch 的并发随机读形态（ReadAt 不共享读写位置），并入 nxsh 的顺位读（Seek/Read(n)/ReadInto/ReadAll）。
using System;
using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace S2A.OnPhone.Common;

/// <summary>标准 RomFS 镜像（pack/romfs_img.py）</summary>
public sealed class RomfsImage : IDisposable
{
    public readonly string Path;
    readonly Dictionary<string, (long off, long size)> files = new();
    readonly List<string> dirs;
    readonly List<(string rel, long off, long size)> sorted;
    public readonly SafeFileHandle Handle;
    MemoryMappedFile mmf; readonly object mlock = new();

    public RomfsImage(string path, long baseOff = 0)
    {
        Path = path;
        Handle = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read);
        var h = new byte[0x50];
        if (RandomAccess.Read(Handle, h, baseOff) != 0x50) throw new PyValueError($"不是标准 RomFS（头不全）：{path}@{baseOff}");
        long hs = (long)BinaryPrimitives.ReadUInt64LittleEndian(h), dmo = (long)BinaryPrimitives.ReadUInt64LittleEndian(h.AsSpan(24)), dms = (long)BinaryPrimitives.ReadUInt64LittleEndian(h.AsSpan(32)),
            fmo = (long)BinaryPrimitives.ReadUInt64LittleEndian(h.AsSpan(56)), fms = (long)BinaryPrimitives.ReadUInt64LittleEndian(h.AsSpan(64)), data = (long)BinaryPrimitives.ReadUInt64LittleEndian(h.AsSpan(72));
        if (hs != 0x50) throw new PyValueError($"不是标准 RomFS（头长 {hs:x}，应为 0x50）：{path}@{baseOff}");
        var dmeta = new byte[dms]; var fmeta = new byte[fms];
        if (RandomAccess.Read(Handle, dmeta, baseOff + dmo) != dms || RandomAccess.Read(Handle, fmeta, baseOff + fmo) != fms) throw new PyValueError($"标准 RomFS 元数据不全：{path}@{baseOff}");
        var dl = new List<string>(); var todo = new Stack<(int off, string parent)>(); todo.Push((0, ""));
        while (todo.Count > 0)
        {
            var (off, parent) = todo.Pop();
            int child = (int)BinaryPrimitives.ReadUInt32LittleEndian(dmeta.AsSpan(off + 8)), first = (int)BinaryPrimitives.ReadUInt32LittleEndian(dmeta.AsSpan(off + 12));
            int nl = (int)BinaryPrimitives.ReadUInt32LittleEndian(dmeta.AsSpan(off + 20));
            string name = Encoding.UTF8.GetString(dmeta, off + 24, nl);
            string here = name.Length > 0 ? (parent + "/" + name).TrimStart('/') : parent;
            dl.Add(here);
            uint fo = (uint)first;
            while (fo != 0xFFFFFFFF)
            {
                int f = (int)fo;
                uint sib = BinaryPrimitives.ReadUInt32LittleEndian(fmeta.AsSpan(f + 4));
                long foff = (long)BinaryPrimitives.ReadUInt64LittleEndian(fmeta.AsSpan(f + 8)), size = (long)BinaryPrimitives.ReadUInt64LittleEndian(fmeta.AsSpan(f + 16));
                int fnl = (int)BinaryPrimitives.ReadUInt32LittleEndian(fmeta.AsSpan(f + 28));
                string rel = (here + "/" + Encoding.UTF8.GetString(fmeta, f + 32, fnl)).TrimStart('/');
                files[rel] = (baseOff + data + foff, size);
                fo = sib;
            }
            uint c = (uint)child;
            while (c != 0xFFFFFFFF) { todo.Push(((int)c, here)); c = BinaryPrimitives.ReadUInt32LittleEndian(dmeta.AsSpan((int)c + 4)); }
        }
        var ds = new SortedSet<string>(dl, CodePointComparer.I);
        dirs = new List<string>(ds);
        sorted = new List<(string, long, long)>();
        foreach (var kv in files) sorted.Add((kv.Key, kv.Value.off, kv.Value.size));
        sorted.Sort((x, y) => CodePointComparer.I.Compare(x.rel, y.rel));
    }
    public List<(string rel, long off, long size)> Entries() => sorted;
    public List<string> Dirs() => dirs;
    HashSet<string> dirSet;
    public bool HasDir(string d) { dirSet ??= new HashSet<string>(dirs); return dirSet.Contains(d); }
    public bool Contains(string rel) => files.ContainsKey(rel);
    public (long off, long size) Span(string rel) => files.TryGetValue(rel, out var v) ? v : throw new FileNotFoundException($"RomFS 里没有 {rel}：{Path}");
    public long Size(string rel) => Span(rel).size;
    /// <summary>镜像里一个文件的随机读句柄（与镜像共用文件句柄，不另开）</summary>
    public RomFile Open(string rel) { var (o, s) = Span(rel); return new RomFile(PyPath.Join(Path, rel), Handle, o, s, own: false); }
    public byte[] Read(string rel) { using var f = Open(rel); return f.Read(0, f.Size); }
    public MemoryMappedFile Mmf()
    {
        lock (mlock) return mmf ??= MemoryMappedFile.CreateFromFile(Handle, null, 0, MemoryMappedFileAccess.Read, HandleInheritability.None, true);
    }
    public void Dispose()
    {
        lock (mlock) { mmf?.Dispose(); mmf = null; }
        Handle.Dispose();
    }
}

/// <summary>按路径读到的一个文件：并发安全的随机读（ReadAt，不共享读写位置）+ 带位置的顺序读（seek / Read(n)）</summary>
public sealed class RomFile : IDisposable
{
    readonly SafeFileHandle h; readonly bool own; readonly long baseOff;
    public string Path { get; }
    public readonly long Size;
    public long Pos;
    public RomFile(string path, SafeFileHandle handle, long baseOff, long size, bool own)
    { Path = path; this.h = handle; this.baseOff = baseOff; Size = size; this.own = own; }

    public void Seek(long p) { Pos = Math.Max(0, p); }
    /// <summary>从 off 起读满 dst（越过文件尾就读到尾），返回读到的字节数</summary>
    public int ReadAt(long off, Span<byte> dst)
    {
        if (off < 0) throw new ArgumentOutOfRangeException(nameof(off));
        long n = Math.Min(dst.Length, Math.Max(0, Size - off)); int got = 0;
        while (got < n)
        {
            int k = RandomAccess.Read(h, dst[got..(int)n], baseOff + off + got);
            if (k <= 0) break;
            got += k;
        }
        return got;
    }
    /// <summary>[off, off+n) 整段；读短抛 IOException</summary>
    public byte[] Read(long off, long n)
    {
        if (n > Array.MaxLength) throw new IOException($"{Path}：一次读 {n} 字节超过单个数组上限");
        var b = new byte[n];
        if (ReadAt(off, b) != n) throw new IOException($"{Path}：读短了（{off} 起 {n} 字节）");
        return b;
    }
    /// <summary>从当前位置读 n 字节（同 Python f.read(n)，文件不够就少读）</summary>
    public byte[] Read(long n)
    {
        long k = Math.Max(0, Math.Min(n, Size - Pos));
        var b = new byte[k];
        int got = 0;
        while (got < k) { int r = RandomAccess.Read(h, b.AsSpan(got), baseOff + Pos + got); if (r <= 0) break; got += r; }
        Pos += got;
        return got == k ? b : b.AsSpan(0, got).ToArray();
    }
    public byte[] ReadAll() => Read(Size - Pos);
    /// <summary>从当前位置读满 dst（文件不够就少读），返回读到的字节数</summary>
    public long ReadInto(Span<byte> dst)
    {
        long k = Math.Max(0, Math.Min(dst.Length, Size - Pos)); int got = 0;
        while (got < k) { int r = RandomAccess.Read(h, dst.Slice(got, (int)(k - got)), baseOff + Pos + got); if (r <= 0) break; got += r; }
        Pos += got; return got;
    }
    public Stream OpenStream() => new SliceStream(this);
    public void Dispose() { if (own) h.Dispose(); }

    sealed class SliceStream(RomFile f) : Stream
    {
        long pos;
        public override bool CanRead => true; public override bool CanSeek => true; public override bool CanWrite => false;
        public override long Length => f.Size;
        public override long Position { get => pos; set => pos = Math.Max(0, value); }
        public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));
        public override int Read(Span<byte> buffer) { int k = f.ReadAt(pos, buffer); pos += k; return k; }
        public override long Seek(long offset, SeekOrigin origin) => pos = Math.Max(0, origin switch { SeekOrigin.Begin => offset, SeekOrigin.Current => pos + offset, _ => f.Size + offset });
        public override void Flush() { }
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        protected override void Dispose(bool disposing) { if (disposing) f.Dispose(); base.Dispose(disposing); }
    }
}

public sealed class REntry
{
    public string Rel, Name, Path; public int Kind; public RomfsImage Image; public string ImageRel;
    public long Size = -1; public byte[] Head; public Exception Error;
    public bool File => (Kind & 4) != 0; public bool WalkDir => (Kind & 8) != 0; public bool Symlink => (Kind & 1) != 0;
}

public sealed class RTree
{
    public string Top; public List<REntry> Entries = new(); public Dictionary<string, List<REntry>> Children = new(); public Dictionary<string, Exception> Errors = new();
    public RomfsImage Image; public bool Complete;
    public List<REntry> Files() { var r = new List<REntry>(); foreach (var e in Entries) if (e.File) r.Add(e); return r; }
    /// 同 os.walk(top)（topdown，不跟随软链目录）
    public IEnumerable<(string dp, List<string> dn, List<string> fn)> Walk()
    {
        var stack = new Stack<(string top, string rel)>(); stack.Push((Top, ""));
        while (stack.Count > 0)
        {
            var (top, rel) = stack.Pop();
            if (Errors.ContainsKey(rel)) continue;
            Children.TryGetValue(rel, out var kids); kids ??= new List<REntry>();
            var dirs = new List<string>(); var nondirs = new List<string>();
            foreach (var e in kids) (e.WalkDir ? dirs : nondirs).Add(e.Name);
            yield return (top, dirs, nondirs);
            var byname = new Dictionary<string, REntry>(); foreach (var e in kids) byname[e.Name] = e;
            string prefix = rel.Length > 0 ? rel + "/" : "";
            for (int i = dirs.Count - 1; i >= 0; i--)
                if (byname.TryGetValue(dirs[i], out var e) && !e.Symlink) stack.Push((PyPath.Join(top, dirs[i]), prefix + dirs[i]));
        }
    }
}

public static class RomfsList
{
    static readonly ConcurrentDictionary<string, (string sig, RomfsImage im)> images = new();
    static readonly object ilock = new();

    public static RomfsImage Image(string path)
    {
        var fi = new FileInfo(path);
        string sig = $"{fi.Length}:{fi.LastWriteTimeUtc.Ticks}";
        if (images.TryGetValue(path, out var hit) && hit.sig == sig) return hit.im;
        lock (ilock)
        {
            if (images.TryGetValue(path, out hit) && hit.sig == sig) return hit.im;
            var im = new RomfsImage(path); images[path] = (sig, im); return im;
        }
    }

    public static string ImageOf(string top)
    {
        if (Directory.Exists(top)) return null;
        string img = top.TrimEnd('/') + ".std";
        return System.IO.File.Exists(img) ? img : null;
    }
    static bool LExists(string p) => System.IO.File.Exists(p) || Directory.Exists(p) || new FileInfo(p).LinkTarget != null;

    /// (该上级, 镜像路径, p 在镜像里的相对路径)
    static (string cur, string img, string rel)? ImageParent(string p)
    {
        var rel = new List<string>(); string cur = p.TrimEnd('/');
        while (cur.Length > 0 && ImageOf(cur) == null)
        {
            var (up, name) = PyPath.Split(cur);
            if (name.Length == 0 || up == cur) return null;
            rel.Insert(0, name); cur = up;
        }
        if (cur.Length == 0) return null;
        return (cur, ImageOf(cur), string.Join("/", rel));
    }
    static (RomfsImage im, string rel)? InImage(string p)
    {
        var hit = ImageParent(p);
        if (hit == null || hit.Value.rel.Length == 0) return null;
        return (Image(hit.Value.img), hit.Value.rel);
    }

    static RTree ScanImage(string top, string path, string sub = "")
    {
        var t = new RTree { Top = top };
        var im = t.Image = Image(path);
        string prefix = sub.Length > 0 ? sub + "/" : "";
        if (sub.Length > 0 && !im.HasDir(sub)) { t.Errors[""] = new FileNotFoundException(top); return t; }
        var dirs = new List<string>();
        foreach (var d in im.Dirs()) if (d == sub || d.StartsWith(prefix, StringComparison.Ordinal)) dirs.Add(d != sub ? d.Substring(prefix.Length) : "");
        foreach (var d in dirs) t.Children[d] = new List<REntry>();
        var rows = new List<(string rel, int kind)>();
        foreach (var d in dirs) if (d.Length > 0) rows.Add((d, 2 | 8));
        foreach (var (rel, _, _) in im.Entries()) if (rel.StartsWith(prefix, StringComparison.Ordinal)) rows.Add((rel.Substring(prefix.Length), 4));
        rows.Sort((x, y) => CodePointComparer.I.Compare(x.rel, y.rel));
        foreach (var (rel, kind) in rows)
        {
            int k = rel.LastIndexOf('/'); string parent = k < 0 ? "" : rel.Substring(0, k), name = rel.Substring(k + 1);
            var e = new REntry { Rel = rel, Name = name, Path = PyPath.Join(t.Top, rel.Split('/')), Kind = kind, Image = im, ImageRel = prefix + rel };
            t.Children[parent].Add(e); t.Entries.Add(e);
        }
        return t;
    }

    public static RTree Scan(string top)
    {
        string img = ImageOf(top);
        if (img != null) return ScanImage(top, img);
        if (!LExists(top))
        {
            var hit = ImageParent(top);
            if (hit != null && hit.Value.rel.Length > 0) return ScanImage(top, hit.Value.img, hit.Value.rel);
        }
        var t = new RTree { Top = top };
        var pending = new Stack<(string folder, string rel)>(); pending.Push((top, ""));
        while (pending.Count > 0)
        {
            var (folder, rel) = pending.Pop();
            List<FileSystemInfo> kids;
            try { kids = new List<FileSystemInfo>(new DirectoryInfo(folder).EnumerateFileSystemInfos()); if (!Directory.Exists(folder)) throw new DirectoryNotFoundException(folder); }
            catch (Exception ex) { t.Errors[rel] = ex; continue; }
            string prefix = rel.Length > 0 ? rel + "/" : "";
            var outl = t.Children[rel] = new List<REntry>();
            foreach (var c in kids)
            {
                int kind = 0;
                bool link = c.LinkTarget != null;
                if (link) kind |= 1;
                if (!link && (c.Attributes & FileAttributes.Directory) != 0) kind |= 2;
                bool isDir = Directory.Exists(c.FullName), isFile = System.IO.File.Exists(c.FullName);
                if (isDir) kind |= 8;
                if (isFile) kind |= 4;
                if ((kind & 2) == 0 && (c.Name == ".DS_Store" || c.Name.StartsWith("._"))) continue;
                var e = new REntry { Rel = prefix + c.Name, Name = c.Name, Path = PyPath.Join(folder, c.Name), Kind = kind };
                outl.Add(e); t.Entries.Add(e);
                if ((kind & 2) != 0) pending.Push((e.Path, e.Rel));
            }
        }
        return t;
    }
    public static IEnumerable<(string dp, List<string> dn, List<string> fn)> Walk(string top) => Scan(top).Walk();

    public static List<string> ListDir(string top)
    {
        if (Directory.Exists(top)) { var r = new List<string>(); foreach (var e in new DirectoryInfo(top).EnumerateFileSystemInfos()) r.Add(e.Name); return r; }
        var hit = ImageParent(top);
        if (hit == null) throw new DirectoryNotFoundException(top);
        var t = ScanImage(hit.Value.cur, hit.Value.img);
        if (!t.Children.TryGetValue(hit.Value.rel, out var kids)) throw new DirectoryNotFoundException(top);
        var names = new List<string>(); foreach (var e in kids) names.Add(e.Name); return names;
    }

    public static RomFile OpenFile(string p)
    {
        if (System.IO.File.Exists(p))
        {
            var h = System.IO.File.OpenHandle(p, FileMode.Open, FileAccess.Read, FileShare.Read);
            return new RomFile(p, h, 0, RandomAccess.GetLength(h), true);
        }
        var hit = InImage(p);
        if (hit == null || !hit.Value.im.Contains(hit.Value.rel)) throw new FileNotFoundException(p);
        return hit.Value.im.Open(hit.Value.rel);
    }
    public static byte[] ReadFile(string p) { using var f = OpenFile(p); return f.ReadAll(); }
    /// 同 ReadFile，读进原生内存（调用方用完即放；内容与截短同 ReadFile）
    public static NativeBuf ReadNative(string p)
    {
        using var f = OpenFile(p);
        long n = Math.Max(0, f.Size - f.Pos);
        if (n > Array.MaxLength) throw new OutOfMemoryException("文件过大");
        var nb = new NativeBuf(n); long got;
        try { got = f.ReadInto(nb.Span(0, (int)n)); } catch { nb.Dispose(); throw; }
        if (got == n) return nb;
        var t = new NativeBuf(got); nb.Span(0, (int)got).CopyTo(t.Span(0, (int)got)); nb.Dispose(); return t;
    }
    public static long FileSize(string p)
    {
        if (System.IO.File.Exists(p)) return new FileInfo(p).Length;
        var hit = InImage(p);
        if (hit == null || !hit.Value.im.Contains(hit.Value.rel)) throw new FileNotFoundException(p);
        return hit.Value.im.Size(hit.Value.rel);
    }
    public static bool IsFile(string p)
    {
        if (System.IO.File.Exists(p)) return true;
        if (LExists(p)) return false;
        var hit = InImage(p); return hit != null && hit.Value.im.Contains(hit.Value.rel);
    }
    public static bool IsDir(string p)
    {
        if (Directory.Exists(p)) return true;
        if (LExists(p)) return false;
        if (ImageOf(p) != null) return true;
        var hit = InImage(p); return hit != null && hit.Value.im.HasDir(hit.Value.rel);
    }
    public static bool Exists(string p) => System.IO.File.Exists(p) || Directory.Exists(p) || IsFile(p) || IsDir(p);
    /// <summary>映射计数：环境变量 S2A_MAP_LOG 指到文件时，每次真映射一份追加一行「路径\t这次映射的字节数」（共用已有映射不记）
    /// （Unix 上 CreateViewAccessor 按窗口 mmap，映射的就是这个文件的长度；不设就不记）</summary>
    static void LogMap(string path, long n)
    {
        string? log = Environment.GetEnvironmentVariable("S2A_MAP_LOG");
        if (string.IsNullOrEmpty(log)) return;
        lock (mapLogLock) { try { System.IO.File.AppendAllText(log, $"{path}\t{n}\n"); } catch (IOException) { } }
    }
    static readonly object mapLogLock = new();

    public static Mapped MapFile(string p)
    {
        if (System.IO.File.Exists(p))
        {
            long n = new FileInfo(p).Length;
            if (n == 0) throw new PyValueError("cannot mmap an empty file");
            return new Mapped((System.IO.Path.GetFullPath(p), System.IO.File.GetLastWriteTimeUtc(p)), 0, n,
                () => (MemoryMappedFile.CreateFromFile(p, FileMode.Open, null, 0, MemoryMappedFileAccess.Read), true), () => OpenFile(p), () => LogMap(p, n));
        }
        var hit = InImage(p);
        if (hit == null || !hit.Value.im.Contains(hit.Value.rel)) throw new FileNotFoundException(p);
        var (off, size) = hit.Value.im.Span(hit.Value.rel);
        return new Mapped(hit.Value.im, off, size, () => (hit.Value.im.Mmf(), false), () => OpenFile(p), () => LogMap(p, size));
    }

    /// heads()：每个普通文件的（大小、前 32 字节）。不落清单（Python 版的清单只是提速，内容与现读相同）
    public static RTree Heads(RTree t)
    {
        if (t.Complete) return t;
        var files = t.Files();
        if (t.Image != null)
        {
            var spans = new List<(long off, long size, REntry e)>();
            foreach (var e in files) { var (o, s) = t.Image.Span(e.ImageRel); spans.Add((o, s, e)); }
            spans.Sort((a, b) => a.off.CompareTo(b.off));
            foreach (var (o, s, e) in spans)
            {
                var hb = new byte[Math.Min(32, s)];
                int got = 0; while (got < hb.Length) { int r = RandomAccess.Read(t.Image.Handle, hb.AsSpan(got), o + got); if (r <= 0) break; got += r; }
                e.Head = got == hb.Length ? hb : hb.AsSpan(0, got).ToArray(); e.Size = s;
            }
        }
        else
        {
            System.Threading.Tasks.Parallel.ForEach(files, new System.Threading.Tasks.ParallelOptions { MaxDegreeOfParallelism = 16 }, e =>
            {
                try
                {
                    using var h = System.IO.File.OpenHandle(e.Path, FileMode.Open, FileAccess.Read, FileShare.Read);
                    var hb = new byte[32]; int got = RandomAccess.Read(h, hb, 0);
                    e.Head = hb.AsSpan(0, got).ToArray(); e.Size = RandomAccess.GetLength(h);
                }
                catch (Exception ex) { e.Error = ex; }
            });
        }
        t.Complete = true;
        return t;
    }
}
