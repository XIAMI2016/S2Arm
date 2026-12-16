using LibHac;
using LibHac.Common;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.Tools.FsSystem;
using LibHac.Tools.FsSystem.RomFs;
using System;
using System.Threading;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Runtime.InteropServices;
using Path = System.IO.Path;

namespace S2A.Services
{
    // 预建 RomFS 索引（出包时生成，起局直接读）：解开的 romfs/ 目录要现建 RomFS 镜像，就得枚举十几万个文件、逐个取长度、再由 LibHac 建目录表——
    // 01006F8002326000 Mac 暖局 450 ms、iPhone 约 2.7 秒，占 S2A_Init 八成。索引记下 LibHac 建出的镜像布局：每个文件在镜像里的偏移 / 长度 / 相对路径，
    // 以及文件数据以外的全部字节（头、目录 / 文件哈希与元数据表；全零的对齐填充不存）。起局读这一个文件即可拼出同一镜像，文件读到时才打开。
    //
    // 格式（小端）："S2ARFS01" | i64 镜像长 | i32 文件数 | 文件数 × {i64 偏移, i64 长度, i32 路径偏移, i32 路径长} | i32 路径区长 | 路径区（UTF-8，相对 romfs/，/ 分隔）
    //              | i32 段数 | 段数 × {i64 偏移, i32 长度} | 各段字节依次
    public static class RomFsIndex
    {
        public const string FileName = "romfs.s2aidx";
        public const string ImageName = "romfs.img";
        public const string ImageMapName = "romfs.imgmap";
        public const string ImageOverlayDir = "romfs_overlay";
        private static ReadOnlySpan<byte> ImageMagic => "S2ARIM01"u8;
        private static ReadOnlySpan<byte> Magic => "S2ARFS01"u8;

        public static void Write(string romfsDir, string outPath) => Write(romfsDir, outPath, null);

        // listPath：出包期 RomFS 清单（graphics/nvn/tools/romfs_list.py sizes 写出：每行「字节数\t相对路径」，普通文件、/ 分隔）。
        //   给了就不再枚举目录、逐个打开取长度（火纹 27 万文件约 20 秒）：仓库里 RomFS 目录遍历只在 romfs_list.py 一处（tools/romfs_walk_lint.py 守）。
        //   清单与目录同一时刻盘点（产物根里没有软链，roots.sh 拒收），集合与长度同 EnumerateFiles + OpenRead().Length；没给照旧现枚举（运行期 / 单测）。
        public static void Write(string romfsDir, string outPath, string listPath)
        {
            string root = Path.GetFullPath(romfsDir);
            List<string> rel = new();
            List<long> size = new();
            Dictionary<string, long> listed = null;

            if (listPath != null)
            {
                listed = new(StringComparer.Ordinal);

                foreach (string line in File.ReadLines(listPath, Encoding.UTF8))
                {
                    int tab = line.IndexOf('\t');

                    if (tab <= 0 || !long.TryParse(line.AsSpan(0, tab), out long n) || n < 0 || !listed.TryAdd(line[(tab + 1)..], n))
                    {
                        throw new InvalidDataException($"RomFS 索引：清单行不认识：{line}");
                    }
                }

                rel.AddRange(listed.Keys);
            }
            else
            {
                foreach (string f in Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories))
                {
                    if (IsHostJunk(f)) continue;
                    rel.Add(Path.GetRelativePath(root, f).Replace('\\', '/'));
                }
            }

            rel.Sort(StringComparer.Ordinal);
            RomFsBuilder builder = new();

            foreach (string r in rel)
            {
                long n;

                if (listed != null)
                {
                    n = listed[r];
                }
                else
                {
                    // Measure the same target that IndexedStorage/LazyHostFile reads.
                    using FileStream content = File.OpenRead(Path.Combine(root, r));
                    n = content.Length;
                }

                size.Add(n);
                builder.AddFile("/" + r, new SizeOnlyFile(n));
            }

            IStorage image = builder.Build();
            image.GetSize(out long total).ThrowIfFailure();
            RomFsFileSystem fs = new(image);
            long dataOffset = fs.Header.DataOffset;

            List<(long Off, long Len, int Idx)> files = new(rel.Count);

            for (int i = 0; i < rel.Count; i++)
            {
                if (!fs.FileTable.TryOpenFile("/" + rel[i], out RomFileInfo info) || info.Length != size[i])
                {
                    throw new InvalidDataException($"RomFS 索引：建出的镜像里找不到 /{rel[i]} 或长度不符");
                }

                // 零长度文件没有数据可读，不进区间表（它的偏移与下一个文件相同）
                if (info.Length > 0)
                {
                    files.Add((dataOffset + info.Offset, info.Length, i));
                }
            }

            files.Sort((a, b) => a.Off.CompareTo(b.Off));

            // 文件数据以外的区间：从镜像里读出（文件是只给长度的空文件，这些区间不含文件数据），全零的不存
            List<(long Off, byte[] Data)> segs = new();
            long pos = 0;

            void Gap(long from, long to)
            {
                const int Chunk = 1 << 20;

                for (long o = from; o < to; o += Chunk)
                {
                    byte[] b = new byte[(int)Math.Min(Chunk, to - o)];
                    image.Read(o, b).ThrowIfFailure();

                    if (Array.Exists(b, x => x != 0))
                    {
                        segs.Add((o, b));
                    }
                }
            }

            foreach ((long off, long len, _) in files)
            {
                if (off < pos)
                {
                    throw new InvalidDataException("RomFS 索引：文件区间重叠");
                }

                Gap(pos, off);
                pos = off + len;
            }

            Gap(pos, total);

            using BinaryWriter w = new(File.Create(outPath + ".tmp"));
            w.Write(Magic);
            w.Write(total);
            w.Write(files.Count);
            MemoryStream paths = new();

            foreach ((long off, long len, int idx) in files)
            {
                byte[] p = Encoding.UTF8.GetBytes(rel[idx]);
                w.Write(off);
                w.Write(len);
                w.Write((int)paths.Length);
                w.Write(p.Length);
                paths.Write(p);
            }

            w.Write((int)paths.Length);
            w.Write(paths.GetBuffer(), 0, (int)paths.Length);
            w.Write(segs.Count);

            foreach ((long off, byte[] data) in segs)
            {
                w.Write(off);
                w.Write(data.Length);
            }

            foreach ((_, byte[] data) in segs)
            {
                w.Write(data);
            }

            w.Close();
            File.Move(outPath + ".tmp", outPath, overwrite: true);
        }

        // IMG v1 的 RomFS 段（单一 IMG 方案，v0.3.0）：把 romfsDir 的真实文件建成 Switch 标准 RomFS（LibHac RomFsBuilder，与 hactool / nxdumptool 的 romfs.bin 同一种布局），
        //   写进 outPath 的 offset 处（文件须已存在；不落临时副本）。→ 写入的字节数。文件集合与排序同 Write（清单给了就不枚举目录）
        /// <summary>consume：边写边释放原件——某个文件的数据读到末尾（标准 RomFS 段按顺序整读、每个文件只读一遍）就关句柄、删掉它（#746：
        ///   v0.3.0 起写 game.img 时解包出来的 RomFS 和 IMG 同时在盘上，峰值多一整份游戏大小，256 GB 的 Mac 出不了 40 GB 级的游戏）。
        ///   只有出包写 IMG 用（pack/img.py convert --consume）；写到一半失败，原件已经删了一部分，调用方负责让这款下次重新解包</summary>
        public static long WriteStandard(string romfsDir, string listPath, string outPath, long offset, bool consume = false)
        {
            string root = Path.GetFullPath(romfsDir);
            List<string> rel = new();
            if (listPath != null)
            {
                foreach (string line in File.ReadLines(listPath, Encoding.UTF8))
                {
                    int tab = line.IndexOf('\t');
                    if (tab <= 0) throw new InvalidDataException($"RomFS 清单行不认识：{line}");
                    rel.Add(line[(tab + 1)..]);
                }
            }
            else
            {
                foreach (string f in Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories))
                    if (!IsHostJunk(f)) rel.Add(Path.GetRelativePath(root, f).Replace('\\', '/'));
            }
            rel.Sort(StringComparer.Ordinal);
            RomFsBuilder builder = new();
            // LazyHostFile：按需打开、句柄缓存（最多同时开 128 个）——9.9 万文件的游戏一次全开会超出文件句柄上限
            foreach (string r in rel)
            {
                string full = Path.Combine(root, r);
                long length = new FileInfo(full).Length;
                LazyHostFile file = new(full, length);
                builder.AddFile("/" + r, consume ? new ConsumingFile(file, full, length) : file);
            }
            IStorage image = builder.Build();
            image.GetSize(out long total).ThrowIfFailure();
            using (FileStream o = new(outPath, FileMode.Open, FileAccess.Write, FileShare.None, 1 << 20))
            {
                o.Position = offset;
                byte[] buf = new byte[1 << 22];
                for (long pos = 0; pos < total;)
                {
                    int n = (int)Math.Min(buf.Length, total - pos);
                    image.Read(pos, buf.AsSpan(0, n)).ThrowIfFailure();
                    o.Write(buf, 0, n); pos += n;
                }
            }
            LazyHostFile.CloseAll();
            return total;
        }

        /// <summary>consume 时删不掉的文件数与第一个的原因（#793 / #796：游戏库在 Xbox App 管的文件夹等删不了文件的地方，删除异常从读取里抛出、整段写失败）</summary>
        public static int ConsumeSkipped;
        public static string ConsumeFirstError;

        /// <summary>WriteStandard consume 用：读到文件末尾就关句柄、去掉只读属性、删掉（长度 0 的文件不会被读到，留着，几乎不占空间）。
        /// 删只是提前腾空间（出包收尾本来就清）：删不掉就留着、记一笔，照常写完，不让优化把出包弄失败</summary>
        private sealed class ConsumingFile : IFile
        {
            private readonly LazyHostFile _inner;
            private readonly string _path;
            private readonly long _size;
            private bool _gone;

            public ConsumingFile(LazyHostFile inner, string path, long size)
            {
                _inner = inner;
                _path = path;
                _size = size;
            }

            protected override Result DoRead(out long bytesRead, long offset, Span<byte> destination, in ReadOption option)
            {
                Result rc = _inner.Read(out bytesRead, offset, destination, option);
                if (rc.IsSuccess() && !_gone && offset + bytesRead >= _size)
                {
                    _gone = true;
                    _inner.Release();
                    try
                    {
                        File.SetAttributes(_path, FileAttributes.Normal);
                        File.Delete(_path);
                    }
                    catch (Exception e) when (e is IOException or UnauthorizedAccessException)
                    {
                        if (Interlocked.Increment(ref ConsumeSkipped) == 1) ConsumeFirstError = $"{_path}：{e.GetType().Name}：{e.Message}";
                    }
                }

                return rc;
            }

            protected override Result DoGetSize(out long size)
            {
                size = _size;
                return Result.Success;
            }

            protected override Result DoWrite(long offset, ReadOnlySpan<byte> source, in WriteOption option) => ResultFs.WriteUnpermitted.Value;
            protected override Result DoFlush() => Result.Success;
            protected override Result DoSetSize(long size) => ResultFs.WriteUnpermitted.Value;

            protected override Result DoOperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer)
                => ResultFs.NotImplemented.Value;
        }

        public static IStorage Open(string romfsDir, string indexPath, string overlayDir = null) =>
            new IndexedStorage(Path.GetFullPath(romfsDir), File.ReadAllBytes(indexPath), indexPath, OverlayFiles(overlayDir), null, null);

        // 单文件镜像（pack/romfs_image.py）：romfs.img + romfs.imgmap + 索引齐全且镜像长度对得上才用；没有或长度不符（推到一半）→ null，调用方退回目录布局或报红
        public static IStorage OpenImage(string programDir)
        {
            string image = Path.Combine(programDir, ImageName), map = Path.Combine(programDir, ImageMapName), index = Path.Combine(programDir, FileName);
            if (!File.Exists(image) || !File.Exists(map) || !File.Exists(index)) return null;
            byte[] raw = File.ReadAllBytes(map);
            if (raw.Length < 20 || !raw.AsSpan(0, 8).SequenceEqual(ImageMagic)) throw new InvalidDataException($"RomFS 镜像对照表格式不对：{map}");
            long length = BitConverter.ToInt64(raw, 8);
            int count = BitConverter.ToInt32(raw, 16);
            if (raw.Length != 20 + count * 8L) throw new InvalidDataException($"RomFS 镜像对照表长度不对：{map}");
            var handle = File.OpenHandle(image, FileMode.Open, FileAccess.Read, FileShare.Read, FileOptions.RandomAccess);
            if (RandomAccess.GetLength(handle) != length)
            {
                handle.Dispose();
                return null;
            }
            long[] offsets = new long[count];
            Buffer.BlockCopy(raw, 20, offsets, 0, count * 8);
            return new IndexedStorage(Path.GetFullPath(Path.Combine(programDir, "romfs")), File.ReadAllBytes(index), index,
                OverlayFiles(Path.Combine(programDir, ImageOverlayDir)), handle, offsets);
        }

        // 单一 IMG v1（pack/img.py，v0.3.0）：<程序目录>/game.img。头：0 "S2AIMG01" | 8 u32 格式号 | 96/104 RomFS 段偏移 / 长 | 112/120 目录表偏移 / 长 | 128 整个文件长。
        //   RomFS 段是 Switch 标准 RomFS，LibHac 原生读。没有界面覆盖层 → 直接交这段（零额外开销）；有覆盖层 → 按目录表里的 romfs.list 重建虚拟 RomFS，
        //   被覆盖的文件读覆盖层（同旧镜像的覆盖层语义）。文件不在 → null；长度不等于头里的整个文件长（推到一半）→ 旁边有 romfs/ 时 null（调用方退回读目录），
        //   没有就抛（资源没传完，起局失败、宿主说「请重新装到 iPhone」；审计 P1-170）；
        //   魔数 / 格式号不认识 → 抛（起局失败、说清原因，不读坏数据）。格式号只在布局真变时加一，新壳必须保留读旧号的分支
        public const string ImgName = "game.img";
        // IMG 旁的派生偏移表（pack/img.py convert 写）：格式同 romfs.imgmap（"S2ARIM01" | i64 镜像长 = game.img 整个文件长 | i32 条数 | 条数 × i64），
        //   按 romfs.s2aidx 的文件顺序给每个文件在 game.img 里的绝对偏移，-1 = 读界面覆盖层。和 romfs.s2aidx 一起在就走单文件镜像同一条预建路径（IndexedStorage），
        //   起局不重建 RomFS 目录表（11-11 真机对比：有覆盖层时 RomFsBuilder 重建约 10 万条目 138.6 ms，预建路径 7.9 ms）
        public const string ImgMapName = "game.imgmap";
        // 一款一份资源（0.6.0）：Mac 运行目录 image/mac 不再放 romfs.std，放一个 game.img——它是 iPhone 资源包 .pack/game.img 的硬链接（同一个文件）。
        //   Mac 目录不放偏移表 / 索引：起局走下面现建那条（同原先 romfs.std 的 OpenStd：没有覆盖层直接交 RomFS 段，有覆盖层按 IMG 目录表里的 romfs.list 现建），
        //   起局耗时与原先一致；Mac 的界面覆盖层在 ui_overlay/romfs，由调用方传进来
        private static ReadOnlySpan<byte> ImgMagic => "S2AIMG01"u8;

        public static IStorage OpenImg(string programDir) => OpenImg(programDir, null);

        /// <summary>overlayDir：界面覆盖层目录（Mac = ui_overlay/romfs）；null = 本目录的 romfs_overlay（iPhone 资源包）</summary>
        public static IStorage OpenImg(string programDir, string overlayDir)
        {
            string path = Path.Combine(programDir, ImgName);
            if (!File.Exists(path)) return null;
            var h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read, FileOptions.RandomAccess);
            byte[] hdr = new byte[136];
            if (RandomAccess.Read(h, hdr, 0) != hdr.Length || !hdr.AsSpan(0, 8).SequenceEqual(ImgMagic)) { h.Dispose(); throw new InvalidDataException($"不是 S2Arm 资源包 IMG：{path}"); }
            uint fmt = BitConverter.ToUInt32(hdr, 8);
            if (fmt != 1) Red.Waive($"资源包 IMG 格式号 {fmt}，这个 S2Arm 只认 1，按 1 照常读（出问题先更新 S2Arm）", path);   // 11-17 维护者：校验不过不整个拒，黄字照常继续
            long ro = BitConverter.ToInt64(hdr, 96), rl = BitConverter.ToInt64(hdr, 104), to = BitConverter.ToInt64(hdr, 112), tl = BitConverter.ToInt64(hdr, 120), total = BitConverter.ToInt64(hdr, 128);
            if (RandomAccess.GetLength(h) != total || rl <= 0)
            {
                long have = RandomAccess.GetLength(h); h.Dispose();
                // 推到一半（审计 P1-170）：旁边还有旧形态的 romfs/ 目录就退回读它（同单文件镜像不完整时）；没有就是资源确实没传完，
                //   物理上起不了：抛错让会话失败，宿主按事实归到「游戏文件缺失，请在电脑上重新装到 iPhone」（init_fail.c），不再报「缺 romfs/」后照样起空数据
                if (Directory.Exists(Path.Combine(programDir, "romfs"))) { Red.Report($"资源包 IMG 不完整（{have} / {total} 字节，多半推到一半），这局改读 romfs/ 目录", path); return null; }
                throw new InvalidDataException($"资源包 IMG 没传完（{have} / {total} 字节）：请在电脑上的 S2Arm 里对这款游戏重新「推到 iPhone」（{path}）");
            }
            Dictionary<string, string> overlay = OverlayFiles(overlayDir ?? Path.Combine(programDir, ImageOverlayDir));
            string map = Path.Combine(programDir, ImgMapName), index = Path.Combine(programDir, FileName);
            if (File.Exists(map) && File.Exists(index))
            {
                byte[] raw = File.ReadAllBytes(map);
                int count = raw.Length >= 20 ? BitConverter.ToInt32(raw, 16) : -1;
                if (count >= 0 && raw.AsSpan(0, 8).SequenceEqual(ImageMagic) && BitConverter.ToInt64(raw, 8) == total && raw.Length == 20 + count * 8L)
                {
                    long[] offsets = new long[count];
                    Buffer.BlockCopy(raw, 20, offsets, 0, count * 8);
                    return new IndexedStorage(Path.GetFullPath(Path.Combine(programDir, "romfs")), File.ReadAllBytes(index), index, overlay, h, offsets);
                }
                // 偏移表和这份 IMG 对不上（换过 IMG 没换表）：照下面现建，慢但对
            }
            IStorage romfs = new HandleRange(h, ro, rl);
            if (overlay == null) return romfs;
            byte[] list = ImgEntry(h, to, tl, "romfs.list") ?? throw new InvalidDataException($"资源包 IMG 缺 romfs.list，叠不了界面覆盖层：{path}");
            RomFsFileSystem fs = new(romfs);
            long data = fs.Header.DataOffset;
            RomFsBuilder builder = new();
            foreach (string rel in Encoding.UTF8.GetString(list).Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                if (overlay.TryGetValue(rel, out string over)) { builder.AddFile("/" + rel, new LazyHostFile(over, new FileInfo(over).Length)); continue; }
                if (!fs.FileTable.TryOpenFile("/" + rel, out RomFileInfo info)) throw new InvalidDataException($"资源包 IMG 的 RomFS 段里找不到 /{rel}（romfs.list 与段不符）：{path}");
                builder.AddFile("/" + rel, new RangeFile(romfs, data + info.Offset, info.Length));
            }
            return builder.Build();
        }

        // 标准 RomFS 镜像（产物根里与 romfs/ 同级的 romfs.std、DLC 的 aoc/<idx>.std：LibHac RomFsBuilder 建的 Switch 标准 RomFS，同 IMG 里那段）。
        //   约定同 graphics/nvn/tools/romfs_list.py：目录 <top> 在就照旧读目录；目录不在、旁边有 <top>.std 才读镜像（StdOf）。
        //   没有界面覆盖层 → 整个文件直接交给游戏（不建表、不枚举）；有覆盖层 → 按镜像自己的文件表重建虚拟 RomFS，同路径的读覆盖层那份（同 OpenImg 的覆盖层语义）
        public const string StdSuffix = ".std";

        /// <summary>目录 dir 不在、dir.std 是文件 → dir.std 的完整路径；否则 null（目录在照旧读目录）</summary>
        public static string StdOf(string dir)
        {
            if (Directory.Exists(dir)) return null;
            string std = Path.TrimEndingDirectorySeparator(dir) + StdSuffix;
            return File.Exists(std) ? std : null;
        }

        public static IStorage OpenStd(string path, string overlayDir = null)
        {
            var h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read, FileOptions.RandomAccess);
            IStorage romfs = new HandleRange(h, 0, RandomAccess.GetLength(h));
            Dictionary<string, string> overlay = OverlayFiles(overlayDir);
            if (overlay == null) return romfs;
            RomFsFileSystem fs = new(romfs);
            long data = fs.Header.DataOffset;
            List<string> files = new();
            ListFiles(fs.FileTable, "", files);
            files.Sort(StringComparer.Ordinal);   // 同目录现建 / 预建索引的加入顺序（RomFsFromDirectory）：同一份文件建出同一布局
            RomFsBuilder builder = new();
            foreach (string rel in files)
            {
                if (overlay.TryGetValue(rel, out string over)) { builder.AddFile("/" + rel, new LazyHostFile(over, new FileInfo(over).Length)); continue; }
                fs.FileTable.TryOpenFile("/" + rel, out RomFileInfo info);
                builder.AddFile("/" + rel, new RangeFile(romfs, data + info.Offset, info.Length));
            }
            return builder.Build();
        }

        // 镜像文件表里的全部文件（相对路径、/ 分隔、无前导 /）
        internal static void ListFiles(HierarchicalRomFileTable<RomFileInfo> table, string dir, List<string> into)
        {
            if (!table.TryOpenDirectory(dir.Length == 0 ? "/" : "/" + dir, out FindPosition start))
                throw new InvalidDataException($"RomFS 文件表里打不开目录 /{dir}");
            FindPosition p = start;
            while (table.FindNextFile(ref p, out RomFileInfo _, out string n)) into.Add(dir.Length == 0 ? n : dir + "/" + n);
            p = start;
            while (table.FindNextDirectory(ref p, out string n)) ListFiles(table, dir.Length == 0 ? n : dir + "/" + n, into);
        }

        // 诊断（缺省关）：S2A_ROMFS_READLOG=<文件> 时，交给游戏的每份 RomFS（本体、DLC）每次读完记一行
        //   「起局后毫秒 \t 来源 \t RomFS 内路径 \t 文件内偏移 \t 长度 \t 读到字节的 sha256」；一次读跨几个文件按文件拆开，落在文件数据以外（头 / 文件表 / 填充）的
        //   记 <元数据> 与镜像内偏移。按 RomFS 内路径记、不按镜像偏移：目录形态与镜像形态（romfs.std）读到的同一个文件逐行可比。只作对拍手段，不得变成产品行为
        private static readonly string ReadLogPath = Environment.GetEnvironmentVariable("S2A_ROMFS_READLOG");
        public static IStorage ReadLog(IStorage storage, string source) => ReadLog(storage, source, ReadLogPath);
        internal static IStorage ReadLog(IStorage storage, string source, string logPath) =>
            storage == null || string.IsNullOrEmpty(logPath) ? storage : new LoggedStorage(storage, source, logPath);

        private sealed class LoggedStorage : IStorage
        {
            private static readonly object Gate = new();
            private static readonly Dictionary<string, StreamWriter> Outs = new(StringComparer.Ordinal);   // 同一记录文件多份 RomFS（本体 + DLC）共用一个写入器
            private readonly StreamWriter _out;
            private static readonly long T0 = System.Diagnostics.Stopwatch.GetTimestamp();
            private readonly IStorage _s;
            private readonly string _source;
            private readonly long[] _start, _len;   // 非空文件的数据区间（镜像内偏移），按起点升序
            private readonly string[] _path;

            public LoggedStorage(IStorage s, string source, string logPath)
            {
                _s = s; _source = source;
                RomFsFileSystem fs = new(s);
                List<string> files = new();
                ListFiles(fs.FileTable, "", files);
                List<(long Start, long Len, string Path)> spans = new(files.Count);
                foreach (string rel in files)
                    if (fs.FileTable.TryOpenFile("/" + rel, out RomFileInfo info) && info.Length > 0) spans.Add((fs.Header.DataOffset + info.Offset, info.Length, rel));
                spans.Sort((a, b) => a.Start.CompareTo(b.Start));
                _start = spans.ConvertAll(x => x.Start).ToArray(); _len = spans.ConvertAll(x => x.Len).ToArray(); _path = spans.ConvertAll(x => x.Path).ToArray();
                lock (Gate)
                {
                    if (!Outs.TryGetValue(logPath, out _out)) Outs[logPath] = _out = new StreamWriter(logPath, append: true, new UTF8Encoding(false)) { AutoFlush = true };
                }
                Console.Error.WriteLine($"[S2A RomFS] 读记录已开：{source} {spans.Count} 个文件 → {logPath}（S2A_ROMFS_READLOG，诊断）");
            }

            public override Result Read(long offset, Span<byte> destination)
            {
                Result r = _s.Read(offset, destination);
                if (r.IsFailure() || destination.IsEmpty) return r;
                long ms = (long)System.Diagnostics.Stopwatch.GetElapsedTime(T0).TotalMilliseconds;
                StringBuilder sb = new();
                for (long at = offset, end = offset + destination.Length; at < end;)
                {
                    int i = Array.BinarySearch(_start, at);
                    if (i < 0) i = ~i - 1;   // 起点 ≤ at 的最后一个文件
                    long stop; string what; long inner;
                    if (i >= 0 && at < _start[i] + _len[i]) { stop = Math.Min(end, _start[i] + _len[i]); what = _path[i]; inner = at - _start[i]; }
                    else { stop = i + 1 < _start.Length ? Math.Min(end, _start[i + 1]) : end; what = "<元数据>"; inner = at; }
                    ReadOnlySpan<byte> part = destination.Slice((int)(at - offset), (int)(stop - at));
                    sb.Append(ms).Append('\t').Append(_source).Append('\t').Append(what).Append('\t').Append(inner).Append('\t').Append(part.Length).Append('\t')
                      .Append(Convert.ToHexStringLower(System.Security.Cryptography.SHA256.HashData(part))).Append('\n');
                    at = stop;
                }
                lock (Gate) _out.Write(sb.ToString());
                return r;
            }

            public override Result GetSize(out long size) => _s.GetSize(out size);
            public override Result Write(long offset, ReadOnlySpan<byte> source) => _s.Write(offset, source);
            public override Result Flush() => _s.Flush();
            public override Result SetSize(long size) => _s.SetSize(size);
            public override Result OperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer) =>
                _s.OperateRange(outBuffer, operationId, offset, size, inBuffer);
            public override void Dispose() { _s.Dispose(); base.Dispose(); }
        }

        // IMG 目录表里按名取一条（目录表只在起局时读一次、条目少，线性扫即可；按路径 O(1) 查的算法见 pack/img.py find）
        private static byte[] ImgEntry(Microsoft.Win32.SafeHandles.SafeFileHandle h, long to, long tl, string name)
        {
            byte[] t = new byte[tl]; RandomAccess.Read(h, t, to);
            int slots = BitConverter.ToInt32(t, 0), slot = 32, pbase = 8 + slots * slot;
            byte[] want = Encoding.UTF8.GetBytes(name);
            for (int i = 0; i < slots; i++)
            {
                int o = 8 + i * slot;
                if (BitConverter.ToUInt64(t, o) == 0) continue;
                long off = BitConverter.ToInt64(t, o + 8), len = BitConverter.ToInt64(t, o + 16);
                int po = BitConverter.ToInt32(t, o + 24), pl = BitConverter.ToInt32(t, o + 28);
                if (t.AsSpan(pbase + po, pl).SequenceEqual(want)) { byte[] b = new byte[len]; RandomAccess.Read(h, b, off); return b; }
            }
            return null;
        }

        // 文件句柄上的一段只读区间：RandomAccess 按偏移读，多线程安全、不经 FileStream 读位置（同 IndexedStorage 读镜像的做法）
        // 外部游戏来源（11-22，iOS 游戏库设置里加的来源文件夹，如外接硬盘）：game.img 是指向外部文件的软链接，玩到一半拔盘 → 读盘抛 IOException（不是 EFAULT）。
        //   不把读失败交回游戏（游戏拿着读失败往下跑会崩成乱象）：交宿主停局页（ios/app.m s2a_ios_game_data_lost：冻游戏线程、说清原因、存档在 App 里不受影响），
        //   这条读线程停在这里不再返回（本局已终止，玩家从后台划掉再开）。宿主没有这个入口（Mac、单测）→ 回读失败，同原先
        private static int _sourceLost;
        internal static unsafe Result SourceLost(IOException e, string what)
        {
            if (Interlocked.Exchange(ref _sourceLost, 1) == 0) Console.Error.WriteLine($"[S2A RomFS] 【红】{what}读不到了（{e.Message}）：游戏数据所在的盘断开或文件被挪走");
            if (NativeLibrary.TryGetExport(NativeLibrary.GetMainProgramHandle(), "s2a_ios_game_data_lost", out nint p))   // 平台例外：只有 iOS 壳（ios/app.m）有停局页，Mac 与单测没有这个导出
            {
                fixed (byte* m = Encoding.UTF8.GetBytes(e.Message + "\0")) ((delegate* unmanaged<byte*, void>)p)(m);
                Thread.Sleep(Timeout.Infinite);
            }
            return ResultFs.HostFileDataCorrupted.Value;
        }

        // 镜像文件里一段（IMG 的 RomFS 段 / 整个 .std）。≤ 64 KB 且不跨 128 KB 块的读先把整块读进 64 个槽之一（按块号取模，最多 8 MB，用到才分配）再拷：
        //   安卓 .std 在共享存储（FUSE）上，每次读一趟进程间往返，游戏成串的小读改成一块一趟（#3038）。跨块或更大的读照原样直读进目标。
        //   拷进目标前按游戏地址报一次写（同 Application.ReadViaBounce：目标页可能被写跟踪保护，读盘直写会 EFAULT，这里改成用户态拷贝，先报写再拷）。
        //   单测 --romfs-read-cache
        private sealed class HandleRange : IStorage
        {
            private const int BlkShift = 17;              // 128 KB aligned read-ahead blocks
            private const int BlkSize = 1 << BlkShift;
            private const int BlkMask = BlkSize - 1;
            private const int Slots = 64;                 // 64 x 128 KB = 8 MB max (lazily allocated)
            private const int SlotMask = Slots - 1;
            private const int CacheMaxRead = 65536;       // cache small/medium reads <= 64 KB to slash Android FUSE IPC

            private readonly Microsoft.Win32.SafeHandles.SafeFileHandle _h; private readonly long _off, _len;
            private readonly object[] _locks = new object[Slots];
            private readonly long[] _slotBlk = new long[Slots];
            private readonly int[] _slotLen = new int[Slots];
            private readonly byte[][] _slotBuf = new byte[Slots][];

            public HandleRange(Microsoft.Win32.SafeHandles.SafeFileHandle h, long off, long len)
            {
                _h = h; _off = off; _len = len;
                for (int i = 0; i < Slots; i++) { _locks[i] = new object(); _slotBlk[i] = -1; }
            }

            private static unsafe void NotifyGuestWrite(Span<byte> destination)
            {
                if (GuestMemory.WriteHook != null && !destination.IsEmpty)
                {
                    ulong host = (ulong)System.Runtime.CompilerServices.Unsafe.AsPointer(ref System.Runtime.InteropServices.MemoryMarshal.GetReference(destination));
                    if (GuestMemory.TryGuestAddress(host, (ulong)destination.Length, out ulong va))
                        GuestMemory.WriteHook(va, (ulong)destination.Length);
                }
            }

            public override Result Read(long offset, Span<byte> destination)
            {
                if (offset < 0 || offset + destination.Length > _len) return ResultFs.OutOfRange.Value;
                int len = destination.Length;
                if (len == 0) return Result.Success;
                long abs = _off + offset;
                int inBlk = (int)(abs & BlkMask);
                if (len <= CacheMaxRead && inBlk + len <= BlkSize)
                {
                    long blk = abs >> BlkShift;
                    int slot = (int)(blk & SlotMask);
                    lock (_locks[slot])
                    {
                        byte[] buf = _slotBuf[slot];
                        if (_slotBlk[slot] != blk || buf == null)
                        {
                            buf ??= (_slotBuf[slot] = new byte[BlkSize]);
                            long blkFileOff = blk << BlkShift;
                            long avail = (_off + _len) - blkFileOff;
                            int want = (int)Math.Min(BlkSize, avail);
                            int got = 0;
                            while (got < want)
                            {
                                int n;
                                try { n = RandomAccess.Read(_h, buf.AsSpan(got, want - got), blkFileOff + got); }
                                catch (IOException e) { _slotBlk[slot] = -1; return SourceLost(e, "RomFS 镜像"); }
                                if (n <= 0) break;
                                got += n;
                            }
                            if (got < inBlk + len) { _slotBlk[slot] = -1; return ResultFs.OutOfRange.Value; }
                            _slotBlk[slot] = blk;
                            _slotLen[slot] = got;
                        }
                        else if (_slotLen[slot] < inBlk + len)
                        {
                            return ResultFs.OutOfRange.Value;
                        }
                        NotifyGuestWrite(destination);
                        buf.AsSpan(inBlk, len).CopyTo(destination);
                        return Result.Success;
                    }
                }
                for (int got = 0; got < len;)
                {
                    int n;
                    try { n = RandomAccess.Read(_h, destination[got..], abs + got); }
                    catch (IOException e) when (e.HResult == LazyHostFile.EFault)
                    {
                        // 目标是游戏内存、读盘期间页被写保护（#602，同 IndexedStorage 读镜像那条）：剩下的部分经宿主中转缓冲读、报一次写再拷
                        Span<byte> left = destination[got..];
                        return LazyHostFile.ReadViaBounce(_h, left, abs + got, "RomFS 镜像", out long bounced) && bounced == left.Length
                            ? Result.Success : ResultFs.HostFileDataCorrupted.Value;
                    }
                    catch (IOException e) { return SourceLost(e, "RomFS 镜像"); }
                    if (n <= 0) return ResultFs.OutOfRange.Value;
                    got += n;
                }
                return Result.Success;
            }
            public override Result GetSize(out long size) { size = _len; return Result.Success; }
            public override Result Write(long offset, ReadOnlySpan<byte> source) => ResultFs.WriteUnpermitted.Value;
            public override Result Flush() => Result.Success;
            public override Result SetSize(long size) => ResultFs.WriteUnpermitted.Value;
            public override Result OperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer) => ResultFs.NotImplemented.Value;
        }

        // 存储上的一段当成只读文件（重建虚拟 RomFS 时，IMG 里没被覆盖的文件）
        private sealed class RangeFile : IFile
        {
            private readonly IStorage _s; private readonly long _off, _len;
            public RangeFile(IStorage s, long off, long len) { _s = s; _off = off; _len = len; }
            protected override Result DoRead(out long bytesRead, long offset, Span<byte> destination, in ReadOption option)
            {
                int n = (int)Math.Max(0, Math.Min(destination.Length, _len - offset));
                bytesRead = n;
                return n == 0 ? Result.Success : _s.Read(_off + offset, destination[..n]);
            }
            protected override Result DoGetSize(out long size) { size = _len; return Result.Success; }
            protected override Result DoWrite(long offset, ReadOnlySpan<byte> source, in WriteOption option) => ResultFs.WriteUnpermitted.Value;
            protected override Result DoFlush() => Result.Success;
            protected override Result DoSetSize(long size) => ResultFs.WriteUnpermitted.Value;
            protected override Result DoOperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer) => ResultFs.NotImplemented.Value;
        }

        public enum Source { Image, Directory, Missing }

        // 起局读哪份 RomFS（审计 P1-151）：镜像可用 → 镜像；镜像文件在却用不了（长度与对照表不符 = 推到一半，或对照表 / 索引缺）且没有 romfs/ 可退 →
        //   起局失败（与对照表魔数不对同一条：抛 InvalidDataException，会话回失败），不再只报红后带着空的游戏数据开局；有 romfs/ → 退回目录（调用方报红说明没用这份镜像）
        public static Source Decide(bool imageOpened, bool imageFileExists, bool romfsDirExists, string programDir)
        {
            if (imageOpened) return Source.Image;
            if (imageFileExists && !romfsDirExists)   // 11-17 维护者：不整个拒——黄字记下、照常开局，游戏读不到文件时按原因报（报红带上这条）
                Red.Waive("RomFS 单文件镜像不完整（长度与对照表不符或缺对照表 / 索引，多半推到一半），也没有 romfs/ 可退，照常开局（可能缺文件或闪退，重新装到 iPhone 可解）", programDir);
            return romfsDirExists ? Source.Directory : Source.Missing;
        }

        // macOS 垃圾（同 pack/pack.py、graphics/nvn/tools/romfs_list.py）：不进资源包，也就不能进镜像，否则游戏枚举到就读不到
        internal static bool IsHostJunk(string path)
        {
            string name = Path.GetFileName(path);
            return name == ".DS_Store" || name.StartsWith("._", StringComparison.Ordinal);
        }

        // 界面布局覆盖层 <产物根>/ui_overlay/romfs/（Windows 编排 uilayout，pack/orch/stages.py）：读方覆盖层优先——
        //   同相对路径的文件读覆盖层那份（索引里的长度本就按覆盖层算）。只有几十个文件，起局一次盘点成表；没有覆盖层 → null
        internal static Dictionary<string, string> OverlayFiles(string overlayDir)
        {
            if (string.IsNullOrEmpty(overlayDir) || !Directory.Exists(overlayDir)) return null;
            string full = Path.GetFullPath(overlayDir);
            Dictionary<string, string> map = new(StringComparer.Ordinal);
            foreach (string f in Directory.EnumerateFiles(full, "*", SearchOption.AllDirectories))
            {
                if (IsHostJunk(f)) continue;
                map[Path.GetRelativePath(full, f).Replace('\\', '/')] = f;
            }
            return map.Count == 0 ? null : map;
        }

        // 镜像 = 有序区间表（文件 / 元数据段），区间之间是全零填充
        private sealed class IndexedStorage : IStorage
        {
            private readonly string _root;
            private readonly byte[] _idx;
            private readonly long _size;
            private readonly long[] _start;     // 各区间起点（升序）
            private readonly long[] _len;
            private readonly int[] _ref;        // ≥ 0：文件号；< 0：~段号
            private readonly int[] _pathOff, _pathLen;
            private readonly int _pathBase;
            private readonly int[] _segData;    // 段字节在 _idx 里的位置
            private readonly LazyHostFile[] _files;
            private readonly long[] _fileLen;

            private readonly Dictionary<string, string> _overlay;   // RomFS 相对路径 → 覆盖层文件（OverlayFiles），null = 无覆盖层
            private readonly Microsoft.Win32.SafeHandles.SafeFileHandle _image;   // 单文件镜像；null = 目录布局
            private readonly long[] _imageOffset;   // 文件号 → 镜像偏移，-1 = 在覆盖层

            public IndexedStorage(string root, byte[] idx, string where, Dictionary<string, string> overlay, Microsoft.Win32.SafeHandles.SafeFileHandle image, long[] imageOffset)
            {
                _root = root;
                _overlay = overlay;
                _image = image;
                _imageOffset = imageOffset;
                _idx = idx;

                if (idx.Length < 24 || !idx.AsSpan(0, 8).SequenceEqual(Magic))
                {
                    throw new InvalidDataException($"RomFS 索引格式不对：{where}");
                }

                int p = 8;
                _size = BitConverter.ToInt64(idx, p); p += 8;
                int nf = BitConverter.ToInt32(idx, p); p += 4;
                long[] fOff = new long[nf], fLen = new long[nf];
                _pathOff = new int[nf];
                _pathLen = new int[nf];

                for (int i = 0; i < nf; i++)
                {
                    fOff[i] = BitConverter.ToInt64(idx, p);
                    fLen[i] = BitConverter.ToInt64(idx, p + 8);
                    _pathOff[i] = BitConverter.ToInt32(idx, p + 16);
                    _pathLen[i] = BitConverter.ToInt32(idx, p + 20);
                    p += 24;
                }

                int pathBytes = BitConverter.ToInt32(idx, p); p += 4;
                _pathBase = p;
                p += pathBytes;
                int ns = BitConverter.ToInt32(idx, p); p += 4;
                long[] sOff = new long[ns];
                int[] sLen = new int[ns];

                for (int i = 0; i < ns; i++)
                {
                    sOff[i] = BitConverter.ToInt64(idx, p);
                    sLen[i] = BitConverter.ToInt32(idx, p + 8);
                    p += 12;
                }

                _segData = new int[ns];

                for (int i = 0; i < ns; i++)
                {
                    _segData[i] = p;
                    p += sLen[i];
                }

                // 合并成一张升序区间表（文件与段互不重叠，两表各自已升序）
                int n = nf + ns;
                _start = new long[n];
                _len = new long[n];
                _ref = new int[n];

                for (int i = 0, a = 0, b = 0; i < n; i++)
                {
                    if (b >= ns || (a < nf && fOff[a] < sOff[b]))
                    {
                        (_start[i], _len[i], _ref[i]) = (fOff[a], fLen[a], a);
                        a++;
                    }
                    else
                    {
                        (_start[i], _len[i], _ref[i]) = (sOff[b], sLen[b], ~b);
                        b++;
                    }
                }

                _files = new LazyHostFile[nf];
                _fileLen = fLen;

                if (imageOffset != null && imageOffset.Length != nf)
                {
                    throw new InvalidDataException($"RomFS 镜像对照表 {imageOffset.Length} 项，索引 {nf} 个文件：{where}");
                }
            }

            // 诊断（缺省关）：S2A_ROMFS_STATS=1 时记每次读的耗时，约每 2 秒往 host.log 打一行累计（次数 / 字节 / 合计 / 单次 p50 p99 最大）。
            //   单文件镜像与单一 IMG 都经这里读，用来比两种形态的读取本身（11-11 IMG 真机对比：游戏自身加载差 110 ms，要分清是读取还是管线现编的噪声）；不是产品行为
            private static readonly bool Stats = Environment.GetEnvironmentVariable("S2A_ROMFS_STATS") == "1";
            private static readonly object StatsLock = new();
            private static readonly List<int> StatsUs = new();
            private static long _statsBytes, _statsLast;

            public override Result Read(long offset, Span<byte> destination)
            {
                if (!Stats) return ReadCore(offset, destination);
                long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
                Result r = ReadCore(offset, destination);
                long now = System.Diagnostics.Stopwatch.GetTimestamp();
                int us = (int)Math.Min(int.MaxValue, (now - t0) * 1_000_000 / System.Diagnostics.Stopwatch.Frequency);
                lock (StatsLock)
                {
                    StatsUs.Add(us); _statsBytes += destination.Length;
                    if (now - _statsLast >= 2 * System.Diagnostics.Stopwatch.Frequency)
                    {
                        _statsLast = now;
                        int[] v = StatsUs.ToArray(); Array.Sort(v); long sum = 0; foreach (int x in v) sum += x;
                        Console.Error.WriteLine($"[S2A RomFS] 读取统计：{v.Length} 次、{_statsBytes / 1048576.0:0.0} MB、合计 {sum / 1000.0:0.0} ms、单次 p50 {v[v.Length / 2]} µs / p99 {v[(int)(v.Length * 0.99)]} µs / 最大 {v[^1]} µs");
                    }
                }
                return r;
            }

            private Result ReadCore(long offset, Span<byte> destination)
            {
                if (offset < 0 || offset + destination.Length > _size)
                {
                    return ResultFs.OutOfRange.Value;
                }

                // 第一个可能相交的区间：起点 ≤ offset 的最后一个
                int i = Array.BinarySearch(_start, offset);
                i = i >= 0 ? i : Math.Max(0, ~i - 1);

                while (!destination.IsEmpty)
                {
                    if (i >= _start.Length || offset < _start[i])
                    {
                        // 区间之前（或之间）的填充
                        long next = i < _start.Length ? _start[i] : _size;
                        int z = (int)Math.Min(destination.Length, next - offset);
                        destination[..z].Clear();
                        destination = destination[z..];
                        offset += z;
                        continue;
                    }

                    long end = _start[i] + _len[i];

                    if (offset >= end)
                    {
                        i++;
                        continue;
                    }

                    int count = (int)Math.Min(destination.Length, end - offset);
                    long inner = offset - _start[i];

                    if (_ref[i] >= 0 && _image != null && _imageOffset[_ref[i]] >= 0)
                    {
                        // 读不满就是镜像被截短，回失败，不补零当完整（同下面目录布局）
                        long at = _imageOffset[_ref[i]] + inner;
                        Span<byte> left = destination[..count];

                        try
                        {
                            while (!left.IsEmpty)
                            {
                                int got = RandomAccess.Read(_image, left, at);
                                if (got <= 0) return ResultFs.HostFileDataCorrupted.Value;
                                left = left[got..];
                                at += got;
                            }
                        }
                        catch (IOException e) when (e.HResult == LazyHostFile.EFault)
                        {
                            // 目标是游戏内存、读盘期间页被写保护：内核往里写直接 EFAULT（#602：iPad 读 romfs.img「Bad address」→ 游戏 Break 退出）。
                            //   同目录布局（LazyHostFile）那条：剩下的部分先读进宿主中转缓冲、报一次写再拷
                            if (!LazyHostFile.ReadViaBounce(_image, left, at, "RomFS 镜像", out long got) || got != left.Length)
                                return ResultFs.HostFileDataCorrupted.Value;
                        }
                        catch (IOException e) { return SourceLost(e, "RomFS 镜像"); }
                    }
                    else if (_ref[i] >= 0)
                    {
                        Result r = File(_ref[i], out LazyHostFile file);

                        if (r.IsSuccess())
                        {
                            r = file.Read(out long got, inner, destination[..count], ReadOption.None);

                            // 区间按索引长度划定：读不满就是宿主文件与镜像对不上（审计 #1534 P1-6），回失败，不补零当完整
                            if (r.IsSuccess() && got != count)
                            {
                                r = ResultFs.HostFileDataCorrupted.Value;
                            }
                        }

                        if (r.IsFailure())
                        {
                            return r;
                        }
                    }
                    else
                    {
                        _idx.AsSpan(_segData[~_ref[i]] + (int)inner, count).CopyTo(destination);
                    }

                    destination = destination[count..];
                    offset += count;
                    i++;
                }

                return Result.Success;
            }

            private Result File(int f, out LazyHostFile h)
            {
                h = _files[f];

                if (h == null)
                {
                    // 多个 IStorage 会话并发读（各自加锁，HleTarget）：只让一个新建的进表，输的那份丢掉（还没打开过，无句柄）
                    string rel = Encoding.UTF8.GetString(_idx, _pathBase + _pathOff[f], _pathLen[f]);
                    string full = Path.GetFullPath(Path.Combine(_root, rel));

                    // 拼完必须仍在 romfs/ 下（审计 #1534 P1-5）：索引被改成 ../ 或绝对路径就拒绝这次打开，
                    //   码同 LibHac 路径规范化里 .. 越过根（DirectoryUnobtainable）
                    if (!full.StartsWith(Path.TrimEndingDirectorySeparator(_root) + Path.DirectorySeparatorChar, StringComparison.Ordinal))
                    {
                        Red.Report("RomFS 索引里的路径走出游戏 romfs/，拒绝打开", $"{rel} → {full}");
                        return ResultFs.DirectoryUnobtainable.Value;
                    }

                    if (_overlay != null && _overlay.TryGetValue(rel, out string over)) full = over;

                    h = System.Threading.Interlocked.CompareExchange(ref _files[f], new LazyHostFile(full, _fileLen[f]), null) ?? _files[f];
                }

                return Result.Success;
            }

            public override void Dispose()
            {
                _image?.Dispose();
                base.Dispose();
            }

            public override Result GetSize(out long size)
            {
                size = _size;
                return Result.Success;
            }

            public override Result Write(long offset, ReadOnlySpan<byte> source) => ResultFs.WriteUnpermitted.Value;
            public override Result Flush() => Result.Success;
            public override Result SetSize(long size) => ResultFs.WriteUnpermitted.Value;

            public override Result OperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer)
                => ResultFs.NotImplemented.Value;
        }

        // 只给长度的文件（建镜像布局用，读出全零）
        private sealed class SizeOnlyFile : IFile
        {
            private readonly long _size;

            public SizeOnlyFile(long size) => _size = size;

            protected override Result DoRead(out long bytesRead, long offset, Span<byte> destination, in ReadOption option)
            {
                int n = (int)Math.Max(0, Math.Min(destination.Length, _size - offset));
                destination[..n].Clear();
                bytesRead = n;
                return Result.Success;
            }

            protected override Result DoGetSize(out long size)
            {
                size = _size;
                return Result.Success;
            }

            protected override Result DoWrite(long offset, ReadOnlySpan<byte> source, in WriteOption option) => ResultFs.WriteUnpermitted.Value;
            protected override Result DoFlush() => Result.Success;
            protected override Result DoSetSize(long size) => ResultFs.WriteUnpermitted.Value;
            protected override Result DoOperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size, ReadOnlySpan<byte> inBuffer)
                => ResultFs.NotImplemented.Value;
        }
    }
}
