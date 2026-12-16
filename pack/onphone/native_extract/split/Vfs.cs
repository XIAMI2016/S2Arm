// RomFS 按路径读（graphics/nvn/tools/romfs_list.py walk / open_file / file_size / exists / map_file 与 pack/romfs_img.py 的同一口径）：
//   实现在 native_extract/common/S2A.NxCommon.csproj（RomfsList / RomfsImage / RomFile，三份旧实现合成一份）。
//   这里只剩直连抽取用到的形状转换：读进原生内存（split 的 Mem / NativeMem，不进 GC 堆）、映射包成 MappedView。
using System;
using System.Collections.Generic;
using System.IO;
using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public static class Vfs
{
    /// <summary>romfs_list.image_of：目录不在、旁边有 &lt;top&gt;.std 文件 → 镜像路径。</summary>
    public static string ImageOf(string top) => RomfsList.ImageOf(top);

    public static bool IsFile(string p) => RomfsList.IsFile(p);
    public static bool IsDir(string p) => RomfsList.IsDir(p);
    public static bool Exists(string p) => RomfsList.Exists(p);

    public static long Size(string p)
    {
        try { return RomfsList.FileSize(p); }
        catch (FileNotFoundException) { throw new FileNotFoundException(p); }
    }
    /// <summary>open_file(p).read()（off / n：读其中一段，同 seek + read）。
    ///   整个文件且不小于 NativeMem.BigAt 的走映射（零拷贝，页按需从文件来，映射随返回的 Mem 活）；其余读进原生内存。</summary>
    public static Mem Read(string p, long off = 0, long n = -1)
    {
        RomFile f;
        try { f = RomfsList.OpenFile(p); }
        catch (FileNotFoundException) { throw new FileNotFoundException($"[Errno 2] No such file or directory: '{p}'"); }
        using (f)
        {
            long size = f.Size;
            if (n < 0) n = size - off;
            n = Math.Max(0, Math.Min(n, size - off));
            if (off == 0 && n == size && size >= NativeMem.BigAt) return Mem.FromView(Map(p));
            var a = Mem.Alloc(n); f.Seek(off);
            a.Resize(f.ReadInto(a.All));
            return a.M;
        }
    }
    /// <summary>map_file / map_big：文件映射（零拷贝），用完 Dispose。</summary>
    public static MappedView Map(string p)
    {
        try { return new MappedView(RomfsList.MapFile(p)); }
        catch (FileNotFoundException) { throw new FileNotFoundException($"[Errno 2] No such file or directory: '{p}'"); }
    }

    /// <summary>os.listdir（只给存在性判断用到的场合：镜像里的一层）。</summary>
    public static List<string> ListDir(string top) => RomfsList.ListDir(top);

    /// <summary>[(os.path.join(dp, f)) for dp, _, fs in romfs_list.walk(top) for f in fs]：全部「非目录」条目的路径（顺序不定，调用方排序）。</summary>
    public static List<string> WalkFiles(string top)
    {
        var o = new List<string>();
        foreach (var (dp, _, fn) in RomfsList.Walk(top)) foreach (var f in fn) o.Add(PyPath.Join(dp, f));
        return o;
    }
}
