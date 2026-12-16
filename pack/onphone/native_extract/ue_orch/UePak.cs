// Unreal 着色器存档抽取：pack/ue_pak.py（命令行与着色器存档部分）+ graphics/tools/shbake/unreal_pak.py（pak 尾部 / 索引 / 条目 / 解块）
//   + graphics/tools/shbake/pak_crypto.py（嵌入密钥查找、AES）+ translator/uepak.py 里 IoStore 那一段（Toc / io_archive / io_library_name / city64）的 C# 移植。
// 输出 ue_shaders/*.ushaderbytecode 与 Python 版逐字节相同；日志行与 Python 版同文。
// 并行（J 路，缺省本机核数）：存档里逐支解压、pak 多块条目逐块解压、内嵌布局逐资源扫描、全镜像找密钥；结果一律按原顺序拼回，与路数无关。
// 解压：Zlib / Gzip（System.IO.Compression）、LZ4 块（本文件 Lz4，语义同 LZ4_decompress_safe：输入必须恰好用完、输出不超过原长）在这里解；
//   Zstd 与游戏自带解码器（Oodle / LZ5）由调用方经 UeOptions 接进来（Mac 对拍：ue_cli 起宿主工具模式；手机上另定），没接时碰到才照实报红。
// 格式说明见 Python 原文件头注释，这里不重复。
using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

/// <summary>Python ValueError 的对应</summary>
public class UeValueError(string msg) : Exception(msg);
/// <summary>unreal_pak.Unsupported（是 ValueError）</summary>
public class Unsupported(string msg) : UeValueError(msg);
/// <summary>unreal_pak.Corrupt（是 Unsupported）</summary>
public sealed class Corrupt(string msg) : Unsupported(msg);

/// <summary>游戏自带解码器（Oodle / LZ5）的一个实例：Decode(压缩字节, 原长) → 原文；解码器拒绝或长度不符抛 UeValueError（消息带宿主输出）</summary>
public interface IOodleBackend : IDisposable
{
    byte[] Decode(byte[] comp, int raw);
}

/// <summary>找 / 起游戏自带解码器（Python：uepak.oodle_host_find + OodleHost）。手机上的进程内解码器也从这里接</summary>
public interface IOodleHostFactory
{
    /// <summary>→ (宿主, 模块目录, 找不到的原因)；找不到时前两项为 null</summary>
    (string? Host, string? Modules, string Why) Find(string romfs, IDictionary<string, string> env);
    IOodleBackend Start(string host, string modules, IDictionary<string, string> env);
}

/// <summary>本平台没有游戏自带解码器：用不到就无所谓，真碰到 Oodle / LZ5 块才报红</summary>
public sealed class NoOodleHost : IOodleHostFactory
{
    public (string? Host, string? Modules, string Why) Find(string romfs, IDictionary<string, string> env) => (null, null, "本平台没有接游戏自带解码器");
    public IOodleBackend Start(string host, string modules, IDictionary<string, string> env) => throw new IOException("本平台没有接游戏自带解码器");
}

public sealed class UeOptions
{
    public IOodleHostFactory Oodle = new NoOodleHost();
    /// <summary>Zstd 解压（帧里不记原长也要能解、多帧首尾相接照解）；null = 没接，碰到 Zstd 块报红</summary>
    public Func<byte[], byte[]>? Zstd;
}

static class Le
{
    public static uint U32(ReadOnlySpan<byte> b, int o) => BinaryPrimitives.ReadUInt32LittleEndian(b[o..]);
    public static int I32(ReadOnlySpan<byte> b, int o) => BinaryPrimitives.ReadInt32LittleEndian(b[o..]);
    public static ulong U64(ReadOnlySpan<byte> b, int o) => BinaryPrimitives.ReadUInt64LittleEndian(b[o..]);
    public static long I64(ReadOnlySpan<byte> b, int o) => BinaryPrimitives.ReadInt64LittleEndian(b[o..]);
    public static void Put(List<byte[]> parts, params uint[] v) { var b = new byte[4 * v.Length]; for (int i = 0; i < v.Length; i++) BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(4 * i), v[i]); parts.Add(b); }
    public static byte[] Ent(ulong off, uint size, uint raw, byte fr)
    {
        var b = new byte[17]; BinaryPrimitives.WriteUInt64LittleEndian(b, off); BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(8), size);
        BinaryPrimitives.WriteUInt32LittleEndian(b.AsSpan(12), raw); b[16] = fr; return b;
    }
    public static bool Same(ReadOnlySpan<byte> a, ReadOnlySpan<byte> b) => a.SequenceEqual(b);
}

/// <summary>小端读游标；越界 / 结构错误抛 Corrupt（unreal_pak._B）</summary>
sealed class PakReader(byte[] b, int o = 0)
{
    public readonly byte[] B = b; public int O = o;
    void Need(int n) { if (n < 0 || O + (long)n > B.Length) throw new Corrupt("PAK 索引越界"); }
    public int I32() { Need(4); int v = Le.I32(B, O); O += 4; return v; }
    public uint U32() { Need(4); uint v = Le.U32(B, O); O += 4; return v; }
    public long I64() { Need(8); long v = Le.I64(B, O); O += 8; return v; }
    public ulong U64() { Need(8); ulong v = Le.U64(B, O); O += 8; return v; }
    public byte U8() { Need(1); return B[O++]; }
    public byte[] Raw(long n) { if (n < 0 || O + n > B.Length) throw new Corrupt("PAK 索引越界"); var v = B.AsSpan(O, (int)n).ToArray(); O += (int)n; return v; }
    static readonly UnicodeEncoding Utf16Strict = new(false, false, true);
    public string FStr()
    {
        int n = I32();
        if (n == 0) return "";
        long size = n < 0 ? -2L * n : n;
        if (size > B.Length - O) throw new Corrupt("PAK 字符串越界");
        var b = Raw(size);
        try
        {
            if (n < 0) { var s = Utf16Strict.GetString(b); return Str.Head(s, Math.Max(0, CpLen(s) - 1)); }
            return Encoding.Latin1.GetString(b, 0, b.Length - 1);
        }
        catch (ArgumentException) { throw new Corrupt("PAK 字符串编码无效"); }
    }
    static int CpLen(string s) { int k = 0; for (int i = 0; i < s.Length; i++) { if (char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1])) i++; k++; } return k; }
}

public static class Inflate
{
    /// <summary>zlib.decompress(b, 15 + 32)：zlib / gzip 头自动分；解完第一个流就停（流后剩余忽略），流不完整抛 InvalidDataException</summary>
    public static byte[] Auto(byte[] b) => b.Length >= 2 && b[0] == 0x1f && b[1] == 0x8b ? Gzip(b) : Zlib(b);
    public static byte[] Zlib(byte[] b)
    {
        using var z = new ZLibStream(new MemoryStream(b), CompressionMode.Decompress);
        return ReadAll(z);
    }
    public static byte[] Gzip(byte[] b)
    {
        using var z = new GZipStream(new MemoryStream(b), CompressionMode.Decompress);
        return ReadAll(z);
    }
    static byte[] ReadAll(Stream s) { var ms = new MemoryStream(); s.CopyTo(ms); return ms.ToArray(); }
}

public static class Jobs
{
    /// <summary>tools/pool_workers.env_jobs：按 keys 取环境里的正整数，都没有 → 本机核数（S2A_NCPU 覆盖）</summary>
    public static int Get(IDictionary<string, string> env, params string[] keys)
    {
        foreach (var k in keys) if (env.TryGetValue(k, out var s) && int.TryParse(s.Trim(), out var n) && n > 0) return n;
        return Cores(env);
    }
    public static int Cores(IDictionary<string, string> env) =>
        env.TryGetValue("S2A_NCPU", out var s) && int.TryParse(s.Trim(), out var n) && n > 0 ? n : Math.Max(1, Environment.ProcessorCount);

    /// <summary>[0, n) 并行算，结果按下标；有异常时抛下标最小的那个（与顺序执行先碰到的同一处）</summary>
    public static T[] Map<T>(int n, int jobs, Func<int, T> f)
    {
        var res = new T[n];
        if (jobs <= 1 || n <= 1) { for (int i = 0; i < n; i++) res[i] = f(i); return res; }
        var errs = new Exception?[n]; int firstErr = int.MaxValue;
        Parallel.For(0, n, new ParallelOptions { MaxDegreeOfParallelism = jobs }, i =>
        {
            if (i > Volatile.Read(ref firstErr)) return;
            try { res[i] = f(i); }
            catch (Exception e) { errs[i] = e; int cur; while (i < (cur = Volatile.Read(ref firstErr)) && Interlocked.CompareExchange(ref firstErr, i, cur) != cur) { } }
        });
        if (firstErr != int.MaxValue) System.Runtime.ExceptionServices.ExceptionDispatchInfo.Throw(errs[firstErr]!);
        return res;
    }
}

/// <summary>pak 条目（unreal_pak.Pak.entry 的 dict）</summary>
public sealed record PakEntry(long Off, long Raw, long Size, string Method, bool Encrypted, long BlockSize, List<(long Start, long Size)> Blocks, long Head);

public delegate byte[] BlockDecode(byte[] comp, int raw);

/// <summary>按偏移随机读的字节源：着色器存档改写只按需读表头与单支代码（整块 683 MB 不进内存）</summary>
public interface IByteSource
{
    /// <summary>源的总长（原长，不是压缩后的存储长）</summary>
    long Length { get; }
    /// <summary>读 [off, off+dst.Length) 填满 dst；越界抛 ArgumentOutOfRangeException</summary>
    void ReadAt(long off, Span<byte> dst);
}

public static class ByteSourceExt
{
    /// <summary>读满一段（越界由源抛）</summary>
    public static byte[] ReadRange(this IByteSource s, long off, long n)
    {
        if (n > Array.MaxLength) throw new IOException($"一次读 {n} 字节超过单个数组上限");
        var b = new byte[n];
        s.ReadAt(off, b);
        return b;
    }
}

/// <summary>unreal_pak.Pak：Unreal .pak 只读（尾部 / 索引 v1–11 / 冻结索引 / 加密 / 解块）</summary>
public sealed class Pak : IDisposable
{
    public const uint Magic = 0x5A6F12E1;
    static readonly Dictionary<int, string> LegacyMethods = new() { [1] = "Zlib", [2] = "Gzip", [3] = "LZ5", [4] = "Oodle" };

    public sealed record Footer(int Version, int Back, int Enc, long Off, long Size, byte[] Digest, string[]? Methods, int Frozen, bool MethodU8);

    readonly RomFile f; readonly IDictionary<string, string> env; readonly UeOptions opt;
    public string PathName { get; }
    public int Version { get; private set; }
    public bool Legacy { get; private set; }
    public bool Encrypted { get; private set; }
    public byte[]? Key { get; private set; }
    public string Mount { get; private set; } = "";
    public string[] Methods { get; private set; } = Array.Empty<string>();
    public List<string> Names { get; private set; } = new();
    public List<int> Handles { get; private set; } = new();
    public List<(string Name, int Handle)> Files { get; private set; } = new();
    byte[] enc = Array.Empty<byte>();
    List<(long Off, long Raw, long Size, long Fl, long Enc, long Bs, List<(long A, long B)> Blocks, long Head)> ents = new();
    public long FileSize => f.Size;

    public static Footer? ReadFooter(RomFile f)
    {
        long size = f.Size;
        foreach (int back in new[] { 0x2c, 0xcc, 0xc8, 0xac, 0xcd })
        {
            if (size < back + 1) continue;
            var t = new byte[back + 1];
            if (f.ReadAt(size - back - 1, t) != back + 1 || Le.U32(t, 1) != Magic) continue;
            uint v = Le.U32(t, 5); long off = (long)Le.U64(t, 9), isz = (long)Le.U64(t, 17);
            if (back == 0x2c && !(1 <= v && v <= 7)) continue;
            if ((back is 0xcc or 0xc8) && v < 8 || back == 0xac && v != 8 || back == 0xcd && v != 9) continue;
            int n0 = back == 0xcd ? 46 : 45;
            string[]? names = null;
            if (back != 0x2c)
            {
                int cnt = (back - (n0 - 1) + 31) / 32; names = new string[cnt];
                for (int i = 0; i < cnt; i++)
                {
                    int a = Math.Min(t.Length, n0 + 32 * i), b = Math.Min(t.Length, n0 + 32 + 32 * i);
                    var seg = t.AsSpan(a, b - a); int z = seg.IndexOf((byte)0);
                    names[i] = Encoding.Latin1.GetString(z >= 0 ? seg[..z] : seg);
                }
            }
            return new Footer((int)v, back, v >= 4 ? t[0] : 0, off, isz, t[25..45], names, back == 0xcd ? t[45] : 0, back == 0xac);
        }
        return null;
    }

    public static bool IsPak(string path)
    {
        try { using var f = RomfsFs.OpenFile(path); return ReadFooter(f) is not null; }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }

    public Pak(string path, Func<IEnumerable<byte[]>> images, IDictionary<string, string> env, UeOptions opt, byte[]? key = null)
    {
        PathName = path; this.env = env; this.opt = opt; Key = key;
        f = RomfsFs.OpenFile(path);
        try
        {
            var ft = ReadFooter(f) ?? throw new Corrupt("PAK 文件尾无效（没有魔数或截断）");
            Version = ft.Version; Encrypted = ft.Enc != 0; Legacy = Version <= 9;
            if (ft.Frozen != 0 && Encrypted) throw new Unsupported("pak 版本 9 的冻结索引且加密（文件尾不记索引 SHA-1，找不到能核的密钥）");
            var idx = Index(ft.Off, ft.Size, Encrypted, ft.Digest, images);
            if (ft.Frozen != 0) LoadFrozen(idx, ft.Methods!);
            else if (Legacy) LoadLegacy(idx, ft.Methods, ft.MethodU8);
            else
            {
                if (Version is not (10 or 11)) throw new Unsupported($"pak 版本 {Version}");
                Methods = ft.Methods!; LoadV10(idx, images);
            }
        }
        catch (Exception e) when (e is IndexOutOfRangeException or ArgumentException)
        {
            f.Dispose(); throw new Corrupt($"PAK 索引结构或加密数据无效（{e.Message}）");
        }
        catch { f.Dispose(); throw; }
        Files = Names.Zip(Handles).ToList();
    }

    public void Dispose() => f.Dispose();

    byte[] ReadRange(long off, long size)
    {
        if (off < 0 || size < 0 || off + size > f.Size) throw new Corrupt("PAK 数据范围越界");
        var d = new byte[size];
        if (f.ReadAt(off, d) != size) throw new Corrupt("PAK 数据截断");
        return d;
    }

    byte[] Index(long off, long size, bool encrypted, byte[] digest, Func<IEnumerable<byte[]>> images)
    {
        var data = ReadRange(off, size);
        if (!encrypted) return data;
        if (size < 16 || size % 16 != 0) throw new Corrupt("加密索引长度无效");
        byte[] plain;
        try
        {
            if (Key is null)
                foreach (var image in images())
                {
                    Key = PakCrypto.FindKey(image, data, digest, Jobs.Get(env, "S2A_KEYSCAN_J"));
                    if (Key is not null) break;
                }
            if (Key is null) throw new Unsupported("索引加密");
            plain = PakCrypto.AesEcb(Key, data);
        }
        catch (Unsupported) { throw; }
        catch (PyValueError e) { throw new Corrupt(e.Message); }
        if (!SHA1.HashData(plain).AsSpan().SequenceEqual(digest)) throw new Corrupt("加密索引 SHA-1 不符");
        return plain;
    }

    void LoadV10(byte[] idx, Func<IEnumerable<byte[]>> images)
    {
        var r = new PakReader(idx); Mount = r.FStr(); int n = r.I32(); r.U64();
        if (r.I32() != 0) { r.U64(); r.U64(); r.Raw(20); }
        if (r.I32() == 0) throw new Unsupported("没有完整目录索引");
        long fdo = r.I64(), fds = r.I64(); var fdHash = r.Raw(20);
        enc = r.Raw(r.I32());
        var fd = Index(fdo, fds, Encrypted, fdHash, images); var d = new PakReader(fd);
        Names = new(); Handles = new();
        for (int i = 0, nd = d.I32(); i < nd; i++)
        {
            string dn = d.FStr();
            for (int j = 0, nf = d.I32(); j < nf; j++)
            {
                string fn = d.FStr(); int eo = d.I32();
                if (eo >= 0) { Names.Add(dn + fn); Handles.Add(eo); }
            }
        }
        if (Encrypted && (n < 0 || Names.Count != n)) throw new Corrupt("加密索引条目计数不符");
    }

    delegate (long, long, long, long, long, long, List<(long, long)>, long) Layout(PakReader r, int ver, bool methodU8);

    static (long, long, long, long, long, long, List<(long, long)>, long) LegacyStd(PakReader r, int ver, bool methodU8)
    {
        long off = r.I64(), size = r.I64(), raw = r.I64(), fl = methodU8 ? r.U8() : r.I32();
        if (ver == 1) r.I64();
        r.Raw(20); long head = 24 + (methodU8 ? 1 : 4) + (ver == 1 ? 8 : 0) + 20; var blocks = new List<(long, long)>(); long enc = 0, bs = 65536;
        if (ver >= 3)
        {
            if (fl != 0)
            {
                int nb = r.I32(); head += 4 + 16L * nb;
                if (nb < 0) throw new Corrupt("PAK 块数无效");
                for (int i = 0; i < nb; i++) blocks.Add((r.I64(), r.I64()));
            }
            enc = r.U8(); bs = r.U32(); head += 5;
        }
        else if (fl != 0) throw new Unsupported($"pak 版本 {ver} 的压缩条目");
        return (off, raw, size, fl, enc, bs, blocks, head);
    }

    static (long, long, long, long, long, long, List<(long, long)>, long) LegacyCompact(PakReader r, int ver, bool methodU8)
    {
        long off = (long)r.U64(), size = r.U32(), raw = r.U32(), fl = r.U8(); var blocks = new List<(long, long)>();
        if (fl != 0) { uint nb = r.U32(); for (uint i = 0; i < nb; i++) blocks.Add((r.I64(), r.I64())); }
        long enc = r.U8();
        return (off, raw, size, fl, enc, 65536, blocks, 8 + 4 + 4 + 1 + (fl != 0 ? 4 + 16 * blocks.Count : 0) + 1);
    }

    void LoadLegacy(byte[] idx, string[]? methods, bool methodU8)
    {
        Methods = Version >= 8 ? methods! : Enumerable.Range(1, 7).Select(i => LegacyMethods.TryGetValue(i, out var m) ? m : $"标志 {i}").ToArray();
        var why = new List<string>();
        var layouts = Version < 8 ? new (string, Layout)[] { ("legacy_std", LegacyStd), ("legacy_compact", LegacyCompact) } : new (string, Layout)[] { ("legacy_std", LegacyStd) };
        foreach (var (lname, layout) in layouts)
        {
            var r = new PakReader(idx); string mount; var names = new List<string>(); var es = new List<(long, long, long, long, long, long, List<(long, long)>, long)>();
            try
            {
                mount = r.FStr();
                for (int i = 0, n = r.I32(); i < n; i++) { names.Add(r.FStr()); es.Add(layout(r, Version, methodU8)); }
            }
            catch (Corrupt e) { why.Add($"{lname}：{e.Message}"); continue; }
            int tl = idx.Length - r.O; var tail = idx.AsSpan(r.O);
            if (tl < 16 && (tail.SequenceEqual(idx.AsSpan(0, tl)) || !tail.ContainsAnyExcept((byte)0)))
            {
                Mount = mount; Names = names; Handles = Enumerable.Range(0, names.Count).ToList(); ents = es; return;
            }
            why.Add($"{lname}：读完条目还剩 {tl} 字节");
        }
        throw new Corrupt($"旧版 pak（版本 {Version}）索引的条目布局认不出：" + string.Join("；", why));
    }

    void LoadFrozen(byte[] idx, string[] methods)
    {
        int L = idx.Length;
        int? Ptr(int o)
        {
            ulong p = Le.U64(idx, o);
            if (p == 0) return null;
            if ((p & 1) == 0 || !(0 <= (long)(o + (long)(p >> 1)) && o + (long)(p >> 1) <= L)) throw new Corrupt($"冻结索引 0x{o:x} 处不是有效的冻结偏移（0x{p:x}）");
            return (int)(o + (long)(p >> 1));
        }
        (int? A, int N) Arr(int o)
        {
            int n = Le.I32(idx, o + 8), m = Le.I32(idx, o + 12);
            if (n < 0 || m < n) throw new Corrupt($"冻结索引 0x{o:x} 处数组 Num {n} / Max {m} 无效");
            var a = Ptr(o);
            if (n != 0 && a is null) throw new Corrupt($"冻结索引 0x{o:x} 处数组非空却没有数据");
            return (a, n);
        }
        string FStr(int o)
        {
            var (a, n) = Arr(o);
            if (n == 0) return "";
            if (a + 2L * n > L) throw new Corrupt($"冻结索引 0x{o:x} 处字符串越界");
            string t = Encoding.Unicode.GetString(idx, a!.Value, 2 * n);
            if (t[^1] != '\0') throw new Corrupt($"冻结索引 0x{o:x} 处字符串没有结尾 0");
            return t[..^1];
        }
        List<int> Sparse(int o, int elem)
        {
            var (a, n) = Arr(o); var (fa, fn) = Arr(o + 16);
            if (fn != n || (n != 0 && fa + (n + 7) / 8 > L) || (n != 0 && a + (long)elem * n > L)) throw new Corrupt($"冻结索引 0x{o:x} 处稀疏数组越界或位数不符");
            var res = new List<int>();
            for (int i = 0; i < n; i++) if ((idx[fa!.Value + (i >> 3)] >> (i & 7) & 1) != 0) res.Add(a!.Value + elem * i);
            return res;
        }
        Methods = methods; Mount = FStr(0);
        var (ea, en) = Arr(16);
        if (en != 0 && ea + 80L * en > L) throw new Corrupt("冻结索引条目数组越界");
        var es = new List<(long, long, long, long, long, long, List<(long, long)>, long)>();
        for (int i = 0; i < en; i++)
        {
            int o = ea!.Value + 80 * i;
            long off = Le.I64(idx, o), size = Le.I64(idx, o + 8), raw = Le.I64(idx, o + 16); var (ba, nb) = Arr(o + 48);
            long bs = Le.U32(idx, o + 64), meth = Le.U32(idx, o + 68), flags = idx[o + 72];
            if (nb != 0 && ba + 16L * nb > L) throw new Corrupt($"冻结索引条目 {i} 块表越界");
            var blocks = new List<(long, long)>();
            for (int k = 0; k < nb; k++) blocks.Add((Le.I64(idx, ba!.Value + 16 * k), Le.I64(idx, ba.Value + 16 * k + 8)));
            es.Add((off, raw, size, meth, flags, bs, blocks, 53 + (meth != 0 ? 4 + 16 * nb : 0)));
        }
        var names = new string?[en];
        foreach (int d in Sparse(32, 80))
        {
            string dn = FStr(d);
            if (Arr(d + 16).N == 0) continue;
            foreach (int e in Sparse(d + 16, 32))
            {
                int k = Le.I32(idx, e + 16);
                if (!(0 <= k && k < en) || names[k] is not null) throw new Corrupt($"冻结索引目录 {dn} 里的条目号 {k} 越界或重复");
                names[k] = dn + FStr(e);
            }
        }
        int miss = names.Count(x => x is null);
        if (miss > 0) throw new Corrupt($"冻结索引有 {miss} 个条目没有名字");
        Names = names.Select(x => x!).ToList(); Handles = Enumerable.Range(0, en).ToList(); ents = es;
    }

    public PakEntry Entry(int h)
    {
        if (Legacy)
        {
            var (off, raw, size, fl, encf, bs, blocks, head) = ents[h];
            var bl = blocks.Select(x => Version < 5 ? (x.A - off, x.B - x.A) : (x.A, x.B - x.A)).ToList();
            string m = fl > 0 && fl <= Methods.Length && Methods[(int)fl - 1].Length > 0 ? Methods[(int)fl - 1] : (fl != 0 ? $"标志 {fl}" : "");
            return new PakEntry(off, raw, size, m, (encf & 1) != 0, bs, bl, head);
        }
        var r = new PakReader(enc, h); uint v = r.U32();
        long bsz = (v & 0x3f) << 11;
        if ((v & 0x3f) == 0x3f) bsz = r.U32();
        long nblk = v >> 6 & 0xffff; bool encr = (v >> 22 & 1) != 0; int meth = (int)(v >> 23 & 0x3f);
        long o = (v >> 31 & 1) != 0 ? r.U32() : (long)r.U64(); long rw = (v >> 30 & 1) != 0 ? r.U32() : (long)r.U64();
        long sz = meth != 0 ? ((v >> 29 & 1) != 0 ? r.U32() : (long)r.U64()) : rw;
        long hd = 53 + (meth != 0 ? 4 + 16 * nblk : 0); var blks = new List<(long, long)>();
        if (meth != 0)
        {
            if (nblk == 1) bsz = Math.Max(bsz, rw);
            if (nblk == 1 && !encr) blks.Add((hd, sz));
            else
            {
                long a = hd;
                for (long i = 0; i < nblk; i++) { long n = r.U32(); blks.Add((a, n)); a += encr ? (n + 15) & ~15L : n; }
            }
        }
        string mname = meth != 0 ? (meth <= Methods.Length ? Methods[meth - 1] : $"方式 {meth}") : "";
        return new PakEntry(o, rw, sz, mname, encr, bsz, blks, hd);
    }

    /// <summary>pak 一个条目的随机读取器：ReadAt 读出的字节与整块 Read 同一段切片逐字节相同。
    /// 未压缩直接按偏移读（加密按 16 字节对齐取窗口解）；分块压缩按块解、只缓存最近用到的几块。
    /// 多线程可并发读：缓存加锁，块解码在锁外。</summary>
    public sealed class Source : IByteSource
    {
        const int CacheBlocks = 8;
        readonly Pak p; readonly PakEntry e; readonly BlockDecode? dec; readonly bool compressed;
        readonly long[] ks = Array.Empty<long>(); readonly long[] at = { 0L };
        readonly object gate = new();
        readonly long[] cidx = new long[CacheBlocks]; readonly byte[]?[] cbuf = new byte[CacheBlocks][];
        int cnum, cnext;

        internal Source(Pak pak, int h, BlockDecode? decode)
        {
            p = pak; e = pak.Entry(h); dec = decode; compressed = e.Method.Length != 0;
            if (!compressed) return;
            if (e.BlockSize <= 0) throw new Corrupt("PAK 条目的块大小无效");
            ks = new long[e.Blocks.Count]; at = new long[ks.Length + 1]; long left = e.Raw;
            for (int i = 0; i < ks.Length; i++) { ks[i] = Math.Min(left, e.BlockSize); left -= ks[i]; at[i + 1] = at[i] + ks[i]; }
            if (ks.Length == 0 || at[ks.Length] != e.Raw) throw new Corrupt($"条目解压长度 {at[ks.Length]} 与索引原长 {e.Raw} 不符");
        }

        public long Length => e.Raw;
        /// <summary>索引里的存储长（压缩后的字节数）</summary>
        public long Stored => e.Size;

        public void ReadAt(long off, Span<byte> dst)
        {
            if (off < 0 || off > e.Raw || dst.Length > e.Raw - off) throw new ArgumentOutOfRangeException(nameof(off), "读取超出条目范围");
            if (dst.Length == 0) return;
            if (!compressed) { ReadStored(off, dst, e.Size); return; }
            int b = (int)(off / e.BlockSize), done = 0;
            while (done < dst.Length)
            {
                if (b >= ks.Length) throw new Corrupt($"条目解压长度 {at[ks.Length]} 与索引原长 {e.Raw} 不符");
                var blk = Block(b);
                long s = off - at[b];
                int n = (int)Math.Min(dst.Length - done, ks[b] - s);
                blk.AsSpan((int)s, n).CopyTo(dst[done..]);
                done += n; off += n; b++;
            }
        }

        /// <summary>整段读出（整块调用方照用）：压缩条目多块且 jobs &gt; 1 时按块并行解，总长与错误消息同原先的 Pak.Read</summary>
        public byte[] ReadAll(int jobs = 1)
        {
            if (!compressed) { var b = new byte[e.Raw]; ReadAt(0, b); return b; }
            if (jobs > 1 && ks.Length >= 4)
            {
                var outs = Jobs.Map(ks.Length, jobs, Decode);
                long tot = outs.Sum(x => (long)x.Length);
                if (tot != e.Raw) throw new Corrupt($"条目解压长度 {tot} 与索引原长 {e.Raw} 不符");
                var data = new byte[tot]; long a = 0;
                foreach (var o in outs) { o.CopyTo(data, a); a += o.Length; }
                return data;
            }
            var all = new byte[e.Raw]; ReadAt(0, all); return all;
        }

        void ReadStored(long off, Span<byte> dst, long stored)
        {
            if (off < 0 || off + dst.Length > stored) throw new Corrupt("PAK 数据截断");
            if (!e.Encrypted)
            {
                if (p.f.ReadAt(e.Off + e.Head + off, dst) != dst.Length) throw new Corrupt("PAK 数据截断");
                return;
            }
            if (p.Key is null) throw new Unsupported("条目加密");
            long a0 = off & ~15L, a1 = Math.Min((off + dst.Length + 15) & ~15L, (stored + 15) & ~15L);
            var data = p.ReadRange(e.Off + e.Head + a0, a1 - a0);
            PakCrypto.AesEcb(p.Key, data).AsSpan((int)(off - a0), dst.Length).CopyTo(dst);
        }

        byte[] Block(int i)
        {
            lock (gate) for (int k = 0; k < cnum; k++) if (cidx[k] == i) return cbuf[k]!;
            var b = Decode(i);
            lock (gate) { cidx[cnext] = i; cbuf[cnext] = b; cnext = (cnext + 1) % CacheBlocks; if (cnum < CacheBlocks) cnum++; }
            return b;
        }

        byte[] Decode(int i)
        {
            var (start, size) = e.Blocks[i];
            var comp = p.BlockBytes(e.Off + start, size, e.Encrypted);
            BlockDecode d;
            if (e.Method is "Zlib" or "Gzip") d = (b, k) => Inflate.Auto(b);
            else if (e.Method == "Zstd") d = (b, k) => (p.opt.Zstd ?? throw new Unsupported("压缩方式 Zstd（本平台没有接 zstd 解码器）"))(b);
            else if (dec is not null) d = dec;
            else throw new Unsupported($"压缩方式 {e.Method}");
            var o = d(comp, (int)ks[i]);
            if (o.Length != ks[i]) throw new Corrupt($"条目第 {i} 块解压长度 {o.Length} 与索引 {ks[i]} 不符");
            return o;
        }
    }

    /// <summary>读一个条目整块（解块并拼回）；jobs &gt; 1 时多块并行解（按块序拼）</summary>
    public byte[] Read(int h, BlockDecode? decode, int jobs = 1) => Open(h, decode).ReadAll(jobs);

    /// <summary>打开一个条目的随机读取器（着色器存档按需读，不整块进内存）</summary>
    public Source Open(int h, BlockDecode? decode) => new(this, h, decode);

    byte[] BlockBytes(long start, long size, bool encr)
    {
        if (encr && Key is null) throw new Unsupported("条目加密");
        var data = ReadRange(start, encr ? (size + 15) & ~15L : size);
        return encr ? PakCrypto.AesEcb(Key!, data).AsSpan(0, (int)size).ToArray() : data;
    }
}

/// <summary>pack/ue_pak.py OodleDecoder：首次真用到才找宿主、起宿主；多线程共用一个宿主（串行进出）</summary>
public sealed class OodleDecoder(string romfs, IOodleHostFactory factory, IDictionary<string, string> env) : IDisposable
{
    bool resolved; string? host, mods; string why = ""; IOodleBackend? p;
    long n, nbytes;
    public long N => Interlocked.Read(ref n);
    public long NBytes => Interlocked.Read(ref nbytes);
    public string? Host => host;
    readonly object gate = new();

    public byte[] Decode(byte[] comp, int raw)
    {
        byte[] output;
        lock (gate)
        {
            if (!resolved) { (host, mods, why) = factory.Find(romfs, env); resolved = true; }
            if (host is null) throw new Unsupported($"Oodle / LZ5 块只有游戏自带解码器能解（宿主工具模式），但没有宿主：{why}");
            if (p is null)
            {
                try { p = factory.Start(host, mods!, env); }
                catch (Exception e) when (e is IOException or System.ComponentModel.Win32Exception) { throw new Unsupported($"起不了 Oodle 宿主 {host}：{e.Message}"); }
            }
            try { output = p.Decode(comp, raw); }
            catch (UeValueError e) when (e is not Unsupported) { throw new Unsupported($"游戏解码器失败（宿主 {host}，模块 {mods}）：{e.Message}"); }
        }
        Interlocked.Increment(ref n); Interlocked.Add(ref nbytes, output.Length);
        return output;
    }

    public void Dispose() { lock (gate) p?.Dispose(); }
}

/// <summary>着色器代码存档：写盘时按片段顺序写（不拼成一个大数组）。懒片段（每支着色器的解压）在写盘时按批并行算、按序落盘，峰值内存只多一批</summary>
public sealed class ArchiveParts
{
    readonly List<(ReadOnlyMemory<byte> Fixed, int Count, Func<int, ReadOnlyMemory<byte>>? Lazy)> parts = new();
    public int Shaders, Compressed, Jobs = 1;
    public void Add(ReadOnlyMemory<byte> b) => parts.Add((b, 0, null));
    public void Add(byte[] b) => parts.Add((b, 0, null));
    public void AddLazy(int count, Func<int, ReadOnlyMemory<byte>> f) => parts.Add((default, count, f));
    void Emit(Action<ReadOnlySpan<byte>> w)
    {
        foreach (var (fx, count, lazy) in parts)
        {
            if (lazy is null) { w(fx.Span); continue; }
            int batch = Math.Max(64, Jobs * 16);
            for (int s = 0; s < count; s += batch)
                foreach (var b in S2A.OnPhone.Extract.Jobs.Map(Math.Min(batch, count - s), Jobs, i => lazy(s + i))) w(b.Span);
        }
    }
    /// <summary>写到 dst（先写 dst.tmp 再换名；中途出错删掉临时文件、异常照抛）</summary>
    public void Write(string dst)
    {
        string tmp = dst + ".tmp";
        try
        {
            using (var fs = new FileStream(tmp, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20)) Emit(b => fs.Write(b));
        }
        catch { try { File.Delete(tmp); } catch (IOException) { } throw; }
        File.Move(tmp, dst, overwrite: true);
    }
    public byte[] ToArray() { var ms = new MemoryStream(); Emit(b => ms.Write(b)); return ms.ToArray(); }
}

/// <summary>按内容比较的字节数组（内嵌布局去重用）</summary>
sealed class BytesEq : IEqualityComparer<byte[]>
{
    public static readonly BytesEq I = new();
    public bool Equals(byte[]? a, byte[]? b) => ReferenceEquals(a, b) || a is not null && b is not null && a.AsSpan().SequenceEqual(b);
    public int GetHashCode(byte[] b) { var h = new HashCode(); h.AddBytes(b); return h.ToHashCode(); }
}

/// <summary>着色器代码存档本身：逐支解压、版本 1 / 旧布局转版本 2、内嵌布局合成、版本 2 构造（ue_pak.py + unreal_pak.py 的存档部分）</summary>
public static class ShaderArchive
{
    public static readonly byte[][] OodleHeads = { new byte[] { 0x8c, 0x0a }, new byte[] { 0x8c, 0x06 }, new byte[] { 0x8c, 0x0c }, new byte[] { 0x8c, 0x05 } };
    static bool IsOodleHead(ReadOnlySpan<byte> b) => b.Length >= 2 && b[0] == 0x8c && b[1] is 0x0a or 0x06 or 0x0c or 0x05;
    static readonly Dictionary<string, byte> LslgFreq = new() { ["SV"] = 0, ["SH"] = 1, ["SD"] = 2, ["SP"] = 3, ["SG"] = 4, ["SC"] = 5 };
    static bool IsLslg(ReadOnlySpan<byte> b) => b.Length >= 4 && b[0] == 'L' && b[1] == 'S' && b[2] == 'L' && b[3] == 'G';

    /// <summary>unreal_pak.unpack_shader：Oodle 块头交游戏解码器，其余试 LZ4 块、zlib</summary>
    public static byte[] UnpackShader(byte[] b, int raw, OodleDecoder? oodle)
    {
        if (IsOodleHead(b))
        {
            if (oodle is null) throw new Unsupported("着色器是 Oodle 压缩（只有游戏自带解码器能解）");
            b = oodle.Decode(b, raw);
        }
        else
        {
            try { b = Lz4.Decompress(b, raw); }
            catch (Exception)
            {
                try { b = Inflate.Zlib(b); }
                catch (Exception) { throw new Unsupported("着色器压缩格式认不出（不是 LZ4 / zlib）"); }
            }
        }
        if (b.Length != raw) throw new Unsupported($"解压后长 {b.Length} ≠ 原长 {raw}");
        return b;
    }

    /// <summary>unreal_pak.oodle_frames：n 字节是不是一条恰好 raw 字节的 Oodle 流（新 LZ 格式的块结构）</summary>
    public static bool OodleFrames(ReadOnlySpan<byte> d, int at, int n, long raw)
    {
        long p = at, end = at + (long)n, left = raw; int kind = -1;
        while (left > 0)
        {
            if (p + 2 > end) return false;
            int b0 = d[(int)p], b1 = d[(int)p + 1];
            if ((b0 & 0xf) != 0xc || (b0 & 0x30) != 0 || (kind != -1 && kind != (b1 & 0x7f))) return false;
            kind = b1 & 0x7f; int ck = b1 >> 7; p += 2; long blk = Math.Min(left, 0x40000);
            if ((b0 & 0x40) != 0) p += blk;
            else
            {
                if (p + 3 > end) return false;
                int v = d[(int)p] << 16 | d[(int)p + 1] << 8 | d[(int)p + 2];
                if ((v & 0x3ffff) == 0x3ffff)
                {
                    if (v >> 18 != 1) return false;
                    p += 4;
                }
                else
                {
                    long c = (v & 0x3ffff) + 1;
                    if (c > blk) return false;
                    p += 3 + 3 * ck + c;
                }
            }
            left -= blk;
        }
        return p == end;
    }

    /// <summary>无版本号旧布局 → (代码区起点, [(偏移, 存储长, 原长)])；不是 → null</summary>
    public static (long Base, List<(long Off, long Size, long Raw)> Ents)? LegacyLayout(IByteSource d)
    {
        if (d.Length < 4) return null;
        long n = Le.U32(d.ReadRange(0, 4), 0), bas = 4 + 32 * n;
        if (n == 0 || bas > d.Length) return null;
        var t = d.ReadRange(4, 32 * n);
        var ents = new List<(long, long, long)>(); long at = 0;
        for (int i = 0; i < n; i++) ents.Add((Le.U32(t, 32 * i + 20), Le.U32(t, 32 * i + 24), Le.U32(t, 32 * i + 28)));
        foreach (var (off, size, raw) in ents) { if (off != at || size == 0 || size > raw) return null; at += size; }
        return bas + at == d.Length ? (bas, ents) : null;
    }

    /// <summary>版本 1 → (代码区起点, [(偏移, 存储长, 原长, 阶段)])；不是 → null</summary>
    public static (long Base, List<(long Off, long Size, long Raw, byte Fr)> Ents)? V1Layout(IByteSource d)
    {
        if (d.Length < 8) return null;
        var h = d.ReadRange(0, 8);
        if (Le.U32(h, 0) != 1) return null;
        long n = Le.U32(h, 4), bas = 8 + 37 * n;
        if (n == 0 || bas > d.Length) return null;
        var t = d.ReadRange(8, 37 * n);
        var ents = new List<(long, long, long, byte)>(); long at = 0;
        for (int i = 0; i < n; i++) { int o = 37 * i + 20; ents.Add(((long)Le.U64(t, o), Le.U32(t, o + 8), Le.U32(t, o + 12), t[o + 16])); }
        foreach (var (off, size, raw, fr) in ents) { if (off != at || size == 0 || size > raw || fr > 5) return null; at += size; }
        return bas + at == d.Length ? (bas, ents) : null;
    }

    /// <summary>ue_pak.archive_rewrite：版本 2 / 1 / 旧布局 → 每支解压后的版本 2（存储长 = 原长）。
    /// 输入是随机读取器：表头与条目表照读（表本身小），每支代码在写盘时按批从读取器取</summary>
    public static ArchiveParts Rewrite(IByteSource d, OodleDecoder? oodle, int jobs)
    {
        var lg = LegacyLayout(d);
        if (lg is { } l)
        {
            var (bas, ents) = l;
            var dec = Jobs.Map(ents.Count, jobs, i =>
            {
                var (off, size, raw) = ents[i]; var b = d.ReadRange(bas + off, size);
                if (size != raw) b = UnpackShader(b, (int)raw, oodle);
                if (!(IsLslg(b) && b.Length >= 6 && LslgFreq.ContainsKey(Encoding.Latin1.GetString(b, 4, 2))))
                    throw new Unsupported($"旧布局存档第 {i} 支不是认得的 LSLG 记录（头 {Convert.ToHexString(b.AsSpan(0, Math.Min(6, b.Length))).ToLowerInvariant()}）");
                return (Fr: LslgFreq[Encoding.Latin1.GetString(b, 4, 2)], B: b);
            });
            var a = Build(dec.Select(x => (x.Fr, x.B)).ToList(), jobs); a.Shaders = ents.Count; a.Compressed = ents.Count(e => e.Size != e.Raw); return a;
        }
        var v1 = V1Layout(d);
        if (v1 is { } w)
        {
            var (bas, ents) = w;
            var dec = Jobs.Map(ents.Count, jobs, i =>
            {
                var (off, size, raw, fr) = ents[i]; var b = d.ReadRange(bas + off, size);
                if (size != raw) b = UnpackShader(b, (int)raw, oodle);
                if (!IsLslg(b)) throw new Unsupported($"版本 1 存档第 {i} 支解出来不是 LSLG 记录（头 {Convert.ToHexString(b.AsSpan(0, Math.Min(6, b.Length))).ToLowerInvariant()}）");
                return (fr, b);
            });
            var a = Build(dec.ToList(), jobs); a.Shaders = ents.Count; a.Compressed = ents.Count(e => e.Size != e.Raw); return a;
        }
        var h0 = d.ReadRange(0, 4);
        uint ver = Le.U32(h0, 0);
        if (ver != 2) throw new Unsupported($"着色器代码存档版本 {ver}（只认 2、版本 1 与无版本号的旧布局）");
        long o = 4;
        int Arr(int elem)
        {
            uint n = Le.U32(d.ReadRange(o, 4), 0); o += 4;
            checked { o += (int)(n * (long)elem); }
            if (o > d.Length) throw new UeValueError("struct.error: unpack_from requires a buffer");
            return (int)n;
        }
        Arr(20); Arr(20); Arr(16);
        int cnt = (int)Le.U32(d.ReadRange(o, 4), 0); o += 4; long entAt = o;
        var et = d.ReadRange(entAt, 17L * cnt);
        var es = new (ulong Off, uint Size, uint Raw, byte Fr)[cnt];
        for (int i = 0; i < cnt; i++) { int q = 17 * i; es[i] = (Le.U64(et, q), Le.U32(et, q + 8), Le.U32(et, q + 12), et[q + 16]); }
        o += 17L * cnt;
        Arr(16); Arr(4); long code = o;
        // 新条目表只依赖各支原长（解出必须恰好原长，否则 UnpackShader 抛错），可以先写；代码区写盘时逐批解
        var res = new ArchiveParts { Shaders = cnt, Compressed = es.Count(e => e.Size != e.Raw), Jobs = jobs };
        res.Add(d.ReadRange(0, entAt - 4));
        var head = new List<byte[]>(); Le.Put(head, (uint)cnt); res.Add(head[0]);
        var eb = new byte[17 * cnt]; ulong at = 0;
        for (int i = 0; i < cnt; i++) { Le.Ent(at, es[i].Raw, es[i].Raw, es[i].Fr).CopyTo(eb, 17 * i); at += es[i].Raw; }
        res.Add(eb); res.Add(d.ReadRange(entAt + 17L * cnt, code - (entAt + 17L * cnt)));
        res.AddLazy(cnt, i =>
        {
            var (off, size, raw, fr) = es[i];
            if (size == raw) return d.ReadRange(code + (long)off, size);
            return UnpackShader(d.ReadRange(code + (long)off, size), (int)raw, oodle);
        });
        return res;
    }

    /// <summary>ue_pak.archive_build：[(阶段, 记录)] → 版本 2（一张图含全部、无预载、不压缩）</summary>
    public static ArchiveParts Build(List<(byte Fr, byte[] B)> shaders, int jobs)
    {
        int n = shaders.Count;
        var hs = Jobs.Map(n, n >= 64 ? jobs : 1, i => SHA1.HashData(shaders[i].B));
        var all = new byte[20 * n]; for (int i = 0; i < n; i++) hs[i].CopyTo(all, 20 * i);
        var a = new ArchiveParts(); var p = new List<byte[]>();
        Le.Put(p, 2, 1); p.Add(SHA1.HashData(all)); Le.Put(p, (uint)n); p.Add(all); Le.Put(p, 1, 0, (uint)n, 0, 0); Le.Put(p, (uint)n);
        var ents = new byte[17 * n]; ulong at = 0;
        for (int i = 0; i < n; i++) { Le.Ent(at, (uint)shaders[i].B.Length, (uint)shaders[i].B.Length, shaders[i].Fr).CopyTo(ents, 17 * i); at += (ulong)shaders[i].B.Length; }
        p.Add(ents); Le.Put(p, 0); Le.Put(p, (uint)n);
        var idx = new byte[4 * n]; for (int i = 0; i < n; i++) BinaryPrimitives.WriteUInt32LittleEndian(idx.AsSpan(4 * i), (uint)i);
        p.Add(idx);
        foreach (var b in p) a.Add(b);
        foreach (var s in shaders) a.Add(s.B);
        a.Shaders = n;
        return a;
    }

    static readonly byte[] Lslgs = "LSLGS"u8.ToArray();

    /// <summary>ue_pak.inline_entries：资源里的 FShaderMapResourceCode 条目 [i32 存储长 n][n 字节][i32 原长 u][u8 阶段]，以 LSLGS 为锚 → [(阶段, 解开的记录)]</summary>
    public static List<(byte Fr, byte[] B)> InlineEntries(byte[] data, OodleDecoder? oodle)
    {
        var res = new List<(byte, byte[])>(); int L = data.Length; int p = data.AsSpan().IndexOf(Lslgs);
        while (p >= 0)
        {
            for (int i = p - 4; i > Math.Max(-1, p - 28); i--)
            {
                int n = Le.I32(data, i);
                if (!(16 <= n && n < 16 << 20) || (long)i + 9 + n > L) continue;
                int u = Le.I32(data, i + 4 + n); byte fr = data[i + 8 + n];
                if (fr > 5 || !(n <= u && u < 64 << 20)) continue;
                var b = data.AsSpan(i + 4, n).ToArray();
                if (n != u)
                {
                    if (IsOodleHead(b) && !OodleFrames(b, 0, n, u)) continue;
                    try { b = UnpackShader(b, u, oodle); }
                    catch (Unsupported) { continue; }
                }
                if (b.Length != u || !IsLslg(b)) continue;
                res.Add((fr, b)); p = i + 9 + n - 1; break;
            }
            int q = p + 1 <= L ? data.AsSpan(p + 1).IndexOf(Lslgs) : -1;
            p = q < 0 ? -1 : p + 1 + q;
        }
        return res;
    }

    /// <summary>uepak.archive(b)["shaders"] 的支数</summary>
    public static int ShaderCount(byte[] b)
    {
        if (Le.U32(b, 0) != 2) throw new UeValueError("not a version 2 shader code archive");
        int o = 4; o += 4 + 20 * (int)Le.U32(b, o); o += 4 + 20 * (int)Le.U32(b, o); o += 4 + 16 * (int)Le.U32(b, o);
        return (int)Le.U32(b, o);
    }
}

/// <summary>translator/uepak.py 的 IoStore 部分：Toc、io_priority、io_archive、io_library_name、archive_names、city64</summary>
public sealed class Toc : IDisposable
{
    public const int IoShaderLibrary = 8;
    static readonly byte[] TocMagic = "-==--==--==--==-"u8.ToArray();
    public readonly string Path; readonly byte[]? key; public readonly int Version; readonly long blockSize; readonly bool encrypted; readonly ulong partSize;
    public readonly List<byte[]> Ids = new(); readonly List<(long Off, long Len)> ranges = new();
    readonly List<(long At, int Size, int Raw, int M)> blocks = new(); readonly string[] methods;
    public readonly Dictionary<string, int> Index = new(StringComparer.Ordinal);
    readonly Dictionary<long, RomFile> files = new();

    public Toc(string path, byte[]? key)
    {
        var b = RomfsFs.ReadFile(path);
        if (b.Length < 16 || !b.AsSpan(0, 16).SequenceEqual(TocMagic)) throw new UeValueError($"{path}: not an IoStore TOC");
        Path = path; this.key = key; Version = b[16];
        int hsz = (int)Le.U32(b, 20), n = (int)Le.U32(b, 24), nblk = (int)Le.U32(b, 28), bsz = (int)Le.U32(b, 32), nmeth = (int)Le.U32(b, 36), mlen = (int)Le.U32(b, 40);
        blockSize = Le.U32(b, 44); int nparts = (int)Le.U32(b, 52);
        if (bsz != 12) throw new UeValueError($"{path}: compression block entries of {bsz} bytes");
        encrypted = (b[80] >> 1 & 1) != 0;
        int nseeds = Version >= 4 ? (int)Le.U32(b, 84) : 0;
        partSize = Version >= 3 && nparts > 1 ? Le.U64(b, 88) : 0;   // 0 = 不分区（Python：1 << 64）
        int nover = Version >= 5 ? (int)Le.U32(b, 96) : 0;
        if (encrypted && (key is null || key.Length == 0)) throw new UeValueError($"{path}: the container is encrypted and no key was given");
        int o = hsz;
        for (int i = 0; i < n; i++) Ids.Add(b.AsSpan(o + 12 * i, 12).ToArray());
        o += 12 * n;
        for (int i = 0; i < n; i++) ranges.Add((BE5(b, o + 10 * i), BE5(b, o + 10 * i + 5)));
        o += 10 * n + 4 * nseeds + 4 * nover;
        for (int i = 0; i < nblk; i++)
        {
            int q = o + 12 * i;
            long at = 0; for (int k = 4; k >= 0; k--) at = at << 8 | b[q + k];
            blocks.Add((at, b[q + 5] | b[q + 6] << 8 | b[q + 7] << 16, b[q + 8] | b[q + 9] << 8 | b[q + 10] << 16, b[q + 11]));
        }
        o += 12 * nblk;
        methods = new string[nmeth];
        for (int i = 0; i < nmeth; i++) methods[i] = Encoding.Latin1.GetString(b.AsSpan(o + mlen * i, mlen).TrimEnd((byte)0));
        for (int i = 0; i < Ids.Count; i++) Index[Convert.ToHexString(Ids[i])] = i;
    }

    static long BE5(byte[] b, int o) { long v = 0; for (int k = 0; k < 5; k++) v = v << 8 | b[o + k]; return v; }

    public List<int> OfType(int t) => Version >= 4 ? Enumerable.Range(0, Ids.Count).Where(i => Ids[i][11] == t).ToList() : new();

    RomFile Ucas(long part)
    {
        lock (files)
        {
            if (!files.TryGetValue(part, out var f)) files[part] = f = RomfsFs.OpenFile(Path[..^5] + (part == 0 ? ".ucas" : $"_s{part}.ucas"));
            return f;
        }
    }

    /// <summary>chunk i 的字节；Oodle 块要 decode</summary>
    public byte[] Read(int i, BlockDecode? decode)
    {
        var (off, ln) = ranges[i]; long first = off / blockSize; var outs = new MemoryStream();
        long last = ln != 0 ? (off + ln - 1) / blockSize + 1 : first;
        for (long k = first; k < last; k++)
        {
            var (at, size, raw, m) = blocks[(int)k];
            long part = partSize != 0 ? at / (long)partSize : 0, pos = partSize != 0 ? at % (long)partSize : at;
            var f = Ucas(part); int want = encrypted ? (size + 15) & ~15 : size;
            var d = new byte[want]; int got = f.ReadAt(pos, d); if (got < want) d = d.AsSpan(0, got).ToArray();
            if (encrypted) d = PakCrypto.AesEcb(key!, d).AsSpan(0, Math.Min(size, d.Length)).ToArray();
            string meth = m != 0 ? methods[m - 1] : "";
            if (meth.Length == 0) outs.Write(d.AsSpan(0, Math.Min(raw, d.Length)));
            else if (meth == "Oodle")
            {
                if (decode is null) throw new UeValueError($"{Path}: chunk {i} is Oodle-compressed and no decoder was given");
                outs.Write(decode(d, raw));
            }
            else if (meth == "Zlib") outs.Write(Inflate.Zlib(d));
            else if (meth == "LZ4") outs.Write(Lz4.Decompress(d, raw));
            else throw new UeValueError($"{Path}: compression method {meth} is not read");
        }
        var all = outs.GetBuffer(); long s = off - first * blockSize; long len = outs.Length;
        long a = Math.Min(s, len), e = Math.Min(s + ln, len);
        return all.AsSpan((int)a, (int)Math.Max(0, e - a)).ToArray();
    }

    public void Dispose() { lock (files) foreach (var f in files.Values) f.Dispose(); }

    // ---- 静态：IoStore 的几样辅助 ----
    const ulong K0 = 0xc3a5c85c97cb3127, K1 = 0xb492b66fbe98f273, K2 = 0x9ae16a3b2f90404f;
    static ulong Rot(ulong v, int s) => s != 0 ? v >> s | v << (64 - s) : v;
    static ulong F64(byte[] s, int i) => Le.U64(s, i);
    static ulong Bswap(ulong v) => BinaryPrimitives.ReverseEndianness(v);
    static ulong H16(ulong u, ulong v, ulong mul = 0x9ddfea08eb382d69)
    {
        ulong a = (u ^ v) * mul; a ^= a >> 47; ulong b = (v ^ a) * mul; b ^= b >> 47; return b * mul;
    }
    static (ulong, ulong) Weak(byte[] s, int i, ulong a, ulong b)
    {
        ulong w = F64(s, i), x = F64(s, i + 8), y = F64(s, i + 16), z = F64(s, i + 24);
        a += w; b = Rot(b + a + z, 21); ulong c = a; a += x + y; b += Rot(a, 44);
        return (a + z, b + c);
    }

    /// <summary>CityHash64（CityHash 1.1，Unreal Core 链接的那份）</summary>
    public static ulong City64(byte[] s)
    {
        int n = s.Length; ulong N = (ulong)n;
        if (n <= 16)
        {
            if (n >= 8)
            {
                ulong mul = K2 + N * 2, a = F64(s, 0) + K2, b = F64(s, n - 8);
                return H16(Rot(b, 37) * mul + a, (Rot(a, 25) + b) * mul, mul);
            }
            if (n >= 4)
            {
                ulong mul = K2 + N * 2;
                return H16(N + ((ulong)Le.U32(s, 0) << 3), Le.U32(s, n - 4), mul);
            }
            if (n > 0)
            {
                ulong y = s[0] + ((ulong)s[n >> 1] << 8), z = N + ((ulong)s[n - 1] << 2), v = y * K2 ^ z * K0;
                return (v ^ v >> 47) * K2;
            }
            return K2;
        }
        {
            ulong mul = K2 + N * 2;
            if (n <= 32)
            {
                ulong a = F64(s, 0) * K1, b = F64(s, 8), c = F64(s, n - 8) * mul, d = F64(s, n - 16) * K2;
                return H16(Rot(a + b, 43) + Rot(c, 30) + d, a + Rot(b + K2, 18) + c, mul);
            }
            if (n <= 64)
            {
                ulong a = F64(s, 0) * K2, b = F64(s, 8), c = F64(s, n - 24), d = F64(s, n - 32);
                ulong e = F64(s, 16) * K2, f = F64(s, 24) * 9, g = F64(s, n - 8), h = F64(s, n - 16) * mul;
                ulong u = Rot(a + g, 43) + (Rot(b, 30) + c) * 9, v = ((a + g) ^ d) + f + 1;
                ulong w = Bswap((u + v) * mul) + h, x = Rot(e + f, 42) + c;
                ulong y = (Bswap((v + w) * mul) + g) * mul, z = e + f + c;
                a = Bswap((x + z) * mul + y) + b; b = (z + a) * mul + d + h; b = (b ^ b >> 47) * mul;
                return b + x;
            }
        }
        {
            ulong x = F64(s, n - 40), y = F64(s, n - 16) + F64(s, n - 56), z = H16(F64(s, n - 48) + N, F64(s, n - 24));
            var v = Weak(s, n - 64, N, z); var w = Weak(s, n - 32, y + K1, x); x = x * K1 + F64(s, 0);
            int left = (n - 1) & ~63, i = 0;
            while (left != 0)
            {
                x = Rot(x + y + v.Item1 + F64(s, i + 8), 37) * K1;
                y = Rot(y + v.Item2 + F64(s, i + 48), 42) * K1;
                x ^= w.Item2; y += v.Item1 + F64(s, i + 40); z = Rot(z + w.Item1, 33) * K1;
                v = Weak(s, i, v.Item2 * K1, x + w.Item1); w = Weak(s, i + 32, z + w.Item2, y + F64(s, i + 16));
                (z, x) = (x, z); i += 64; left -= 64;
            }
            return H16(H16(v.Item1, w.Item1) + (y ^ y >> 47) * K1 + z, H16(v.Item2, w.Item2) + x);
        }
    }

    static readonly Regex PatchRe = new(@"(?:_(\d+))?_P$", RegexOptions.CultureInvariant);

    /// <summary>uepak.io_priority：补丁容器（_P、_&lt;n&gt;_P，n 大的后打）在前</summary>
    public static List<string> IoPriority(IEnumerable<string> paths)
    {
        (int, long, string) K(string p)
        {
            var m = PatchRe.Match(System.IO.Path.GetFileNameWithoutExtension(p));
            return m.Success ? (0, -(m.Groups[1].Success ? long.Parse(m.Groups[1].Value) : 0), p) : (1, 0, p);
        }
        return paths.OrderBy(K, Comparer<(int, long, string)>.Create((a, b) =>
            a.Item1 != b.Item1 ? a.Item1.CompareTo(b.Item1) : a.Item2 != b.Item2 ? a.Item2.CompareTo(b.Item2) : Str.CodePointCompare(a.Item3, b.Item3))).ToList();
    }

    static readonly Regex ArchiveNameRe = new(@"(ShaderArchive-[\w-]+?)\.ushaderbytecode", RegexOptions.CultureInvariant);

    /// <summary>uepak.archive_names：RomFS 根下 Manifest_*.txt 里列的着色器存档名</summary>
    public static List<string> ArchiveNames(string romfs)
    {
        var names = new HashSet<string>(StringComparer.Ordinal);
        foreach (var f in RomfsFs.ListDir(romfs))
            if (f.StartsWith("Manifest_", StringComparison.Ordinal) && f.EndsWith(".txt", StringComparison.Ordinal))
                foreach (Match m in ArchiveNameRe.Matches(Encoding.UTF8.GetString(RomfsFs.ReadFile(System.IO.Path.Combine(romfs, f))))) names.Add(m.Groups[1].Value);
        return names.OrderBy(x => x, Str.CodePoint).ToList();
    }

    /// <summary>uepak.io_library_name：库 chunk 号 = CityHash64("&lt;库&gt;-&lt;格式&gt;" 小写、UTF-16)</summary>
    public string LibraryName(int i, List<string> names)
    {
        ulong h = Le.U64(Ids[i], 0);
        foreach (var n in names)
            if (City64(Encoding.Unicode.GetBytes(n["ShaderArchive-".Length..].ToLowerInvariant())) == h) return n;
        return $"ShaderArchive-IoStore-{Convert.ToHexString(Ids[i], 0, 8).ToLowerInvariant()}";
    }

    /// <summary>uepak.io_archive：IoStore 着色器库 → 每支解开的版本 2 存档；pool = 全部容器按优先级（组 chunk 取最高的那份）</summary>
    public ArchiveParts IoArchive(int i, BlockDecode decode, List<Toc> pool)
    {
        var b = Read(i, decode); int o = 0;
        uint U() { uint v = Le.U32(b, o); o += 4; return v; }
        if (U() != 1) throw new UeValueError($"{Path}: shader library chunk {i} is not version 1");
        int nm = (int)U(); var maph = b.AsMemory(o, 20 * nm); o += 20 * nm;
        int nsh = (int)U(); var shh = b.AsMemory(o, 20 * nsh); o += 20 * nsh;
        int ng = (int)U(); var gids = new List<string>(); for (int k = 0; k < ng; k++) { gids.Add(Convert.ToHexString(b, o, 12)); o += 12; }
        int nmaps = (int)U(); var maps = new List<(uint, uint)>(); for (int k = 0; k < nmaps; k++) { maps.Add((Le.U32(b, o), Le.U32(b, o + 4))); o += 8; }
        int n = (int)U(); var ents = new ulong[n]; for (int k = 0; k < n; k++) { ents[k] = Le.U64(b, o); o += 8; }
        int ngr = (int)U(); var groups = new List<(uint First, uint Cnt, uint Raw, uint Stored)>();
        for (int k = 0; k < ngr; k++) { groups.Add((Le.U32(b, o), Le.U32(b, o + 4), Le.U32(b, o + 8), Le.U32(b, o + 12))); o += 16; }
        int kk = (int)U(); var idx = new uint[kk]; for (int k = 0; k < kk; k++) { idx[k] = Le.U32(b, o); o += 4; }
        if (o != b.Length || n != nsh || gids.Count != groups.Count) throw new UeValueError($"{Path}: shader library chunk {i} does not parse");
        var code = new byte[]?[n];
        var src = pool.Count > 0 ? pool : new List<Toc> { this };
        for (int g = 0; g < gids.Count; g++)
        {
            var (first, cnt, raw, stored) = groups[g];
            var at = src.FirstOrDefault(t => t.Index.ContainsKey(gids[g])) ?? throw new UeValueError($"{Path}: shader group {g} has no chunk (in none of the {(pool.Count > 0 ? pool.Count : 1)} containers)");
            var d = at.Read(at.Index[gids[g]], decode);
            if (d.Length != stored) throw new UeValueError($"{Path}: shader group {g} is {d.Length} bytes, its entry says {stored}");
            if (stored < raw) d = decode(d, (int)raw);
            var mine = idx.Skip((int)first).Take((int)cnt).Select(s => (At: ents[s] >> 34, S: (int)s)).OrderBy(x => x.At).ThenBy(x => x.S).ToList();
            for (int q = 0; q < mine.Count; q++)
            {
                var (a0, s) = mine[q]; ulong nxt = q + 1 < mine.Count ? mine[q + 1].At : raw;
                if ((int)((ents[s] >> 4) & 0x3FFFFFFF) != g) throw new UeValueError($"{Path}: shader {s} is listed in group {g} but names another");
                long a = Math.Min((long)a0, d.Length), e = Math.Min((long)nxt, d.Length);
                code[s] = d.AsSpan((int)a, (int)Math.Max(0, e - a)).ToArray();
            }
        }
        int none = code.Count(c => c is null);
        if (none > 0) throw new UeValueError($"{Path}: {none} shaders in no group");
        var res = new ArchiveParts { Shaders = n }; var p = new List<byte[]>();
        Le.Put(p, 2, (uint)(maph.Length / 20)); p.Add(maph.ToArray()); Le.Put(p, (uint)n); p.Add(shh.ToArray()); Le.Put(p, (uint)maps.Count);
        foreach (var (a, c) in maps) Le.Put(p, a, c, 0, 0);
        Le.Put(p, (uint)n);
        var eb = new byte[17 * n]; ulong off = 0;
        for (int s = 0; s < n; s++) { Le.Ent(off, (uint)code[s]!.Length, (uint)code[s]!.Length, (byte)(ents[s] & 0xF)).CopyTo(eb, 17 * s); off += (ulong)code[s]!.Length; }
        p.Add(eb); Le.Put(p, 0); Le.Put(p, (uint)idx.Length); var ib = new byte[4 * idx.Length]; for (int s = 0; s < idx.Length; s++) BinaryPrimitives.WriteUInt32LittleEndian(ib.AsSpan(4 * s), idx[s]); p.Add(ib);
        foreach (var x in p) res.Add(x);
        foreach (var c in code) res.Add(c!);
        return res;
    }
}

/// <summary>pack/ue_pak.py 主流程：ue_pak &lt;RomFS 目录&gt; &lt;输出目录&gt; [--main &lt;main 已解压镜像&gt;]；退 0 = 输出目录里是解好的存档（可能 0 个），1 = 解不了</summary>
public sealed class UePak(UeOptions? options = null) : IExtractor
{
    readonly UeOptions opt = options ?? new UeOptions();
    static readonly string[] InlineExt = { ".uexp", ".bin", ".ushadercode", ".uasset" };

    sealed class Red(string msg) : Exception(msg);

    public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
    {
        string? romfs = null, outDir = null, mainImage = null;
        for (int i = 0; i < args.Length; i++)
        {
            if (args[i] == "--main" && i + 1 < args.Length) mainImage = args[++i];
            else if (args[i].StartsWith("--main=", StringComparison.Ordinal)) mainImage = args[i][7..];
            else if (romfs is null) romfs = args[i];
            else if (outDir is null) outDir = args[i];
            else { log.WriteLine($"ue_pak: error: unrecognized arguments: {args[i]}"); return 2; }
        }
        if (romfs is null || outDir is null) { log.WriteLine("ue_pak: error: the following arguments are required: romfs, out"); return 2; }
        try { Main(romfs, outDir, mainImage, env, log, progress); log.Flush(); return 0; }
        catch (Red e) { log.WriteLine($"【红】ue_pak：{e.Message}"); log.Flush(); return 1; }
    }

    static string Rel(string p, string romfs) => System.IO.Path.GetRelativePath(romfs, p);

    static string PyRepr(string s)
    {
        char q = s.Contains('\'') && !s.Contains('"') ? '"' : '\'';
        var b = new StringBuilder().Append(q);
        foreach (char c in s)
        {
            if (c == q || c == '\\') b.Append('\\').Append(c);
            else if (c == '\t') b.Append("\\t");
            else if (c == '\n') b.Append("\\n");
            else if (c == '\r') b.Append("\\r");
            else if (c < 0x20 || (c >= 0x7f && c <= 0xa0) || c == 0xad) b.Append($"\\x{(int)c:x2}");
            else b.Append(c);
        }
        return b.Append(q).ToString();
    }

    void Main(string romfs, string outDir, string? mainImage, IDictionary<string, string> env, TextWriter log, Action<double> progress)
    {
        int jobs = Jobs.Get(env, "J");
        string mainPath = mainImage ?? System.IO.Path.Combine(System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(romfs).TrimEnd('/'))!, "exefs/main");
        var paks = RomfsFs.Walk(romfs).SelectMany(w => w.Files.Where(n => n.ToLowerInvariant().EndsWith(".pak", StringComparison.Ordinal)).Select(n => System.IO.Path.Combine(w.Dir, n)))
            .OrderBy(x => x, Str.CodePoint).ToList();
        Directory.CreateDirectory(outDir); int got = 0; byte[]? key = null;
        using var oodle = new OodleDecoder(romfs, opt.Oodle, env);
        byte[]? mainImg = null;
        IEnumerable<byte[]> Images()
        {
            if (mainImg is null && File.Exists(mainPath)) mainImg = File.ReadAllBytes(mainPath);
            if (mainImg is not null) yield return mainImg;
        }
        int pi = 0;
        foreach (var p in paks)
        {
            progress((double)pi++ / Math.Max(1, paks.Count + 1));
            string rel = Rel(p, romfs);
            if (!Pak.IsPak(p)) { log.WriteLine($"{rel}：不是 Unreal pak（尾部没有魔数），跳过"); continue; }
            Pak pk;
            try { pk = new Pak(p, Images, env, opt); }
            catch (Unsupported e)
            {
                if (e.Message == "索引加密")
                    throw new Red(File.Exists(mainPath) ? $"{rel} 索引加密，main 里找不到通过索引 SHA-1 校验的嵌入密钥" : $"{rel} 索引加密，要给 --main <main 已解压镜像> 找游戏自带密钥");
                throw new Red($"{rel}：{e.Message}");
            }
            key ??= pk.Key;
            using (pk)
            {
                try
                {
                    var ents = new Dictionary<string, int>(StringComparer.Ordinal); var order = new List<string>();
                    foreach (var (n, h) in pk.Files)
                    {
                        string k = (pk.Mount + n).Replace("../../../", "");
                        if (!ents.ContainsKey(k)) order.Add(k);
                        ents[k] = h;
                    }
                    byte[] Rd(int h)
                    {
                        string m = pk.Entry(h).Method;
                        return pk.Read(h, (b, k) => Decompress(m, b, k, oodle), jobs);
                    }
                    var arcs = order.Where(k => k.EndsWith(".ushaderbytecode", StringComparison.Ordinal)).OrderBy(x => x, Str.CodePoint).ToList();
                    string methods = !pk.Legacy || pk.Version >= 8 ? "[" + string.Join(", ", pk.Methods.Select(PyRepr)) + "]" : "旧版标志";
                    log.WriteLine($"{rel}：版本 {pk.Version}，索引{(pk.Encrypted ? "加密" : "未加密")}，压缩方法 {methods}，{ents.Count} 个文件，着色器代码存档 {arcs.Count} 个");
                    foreach (var k in arcs)
                    {
                        int h = ents[k]; string m = pk.Entry(h).Method;
                        long n0 = oodle.N;
                        // 着色器存档按支从读取器取（整块 683 MB 不进内存）；其它整块调用方仍走 Rd
                        var a = ShaderArchive.Rewrite(pk.Open(h, (b, n) => Decompress(m, b, n, oodle)), oodle, jobs);
                        string dst = System.IO.Path.Combine(outDir, System.IO.Path.GetFileName(k));
                        a.Write(dst); got++;
                        string extra = oodle.N > n0 ? $"，其中 {oodle.N - n0} 支由游戏解码器解出" : "";
                        log.WriteLine($"  {k}：{a.Shaders} 支着色器（原压缩 {a.Compressed} 支，已解{extra}）→ {dst}");
                    }
                    if (arcs.Count == 0 && !pk.Legacy)
                    {
                        var res = order.Where(e => InlineExt.Any(x => e.ToLowerInvariant().EndsWith(x, StringComparison.Ordinal))).OrderBy(x => x, Str.CodePoint).ToList();
                        var (seen, nf) = ScanInline(res.Count, jobs, i => ShaderArchive.InlineEntries(Rd(ents[res[i]]), oodle));
                        if (seen.Count > 0)
                        {
                            string dst = System.IO.Path.Combine(outDir, $"ShaderArchive-Inline-{System.IO.Path.GetFileNameWithoutExtension(p)}.ushaderbytecode");
                            ShaderArchive.Build(seen, jobs).Write(dst); got++;
                            log.WriteLine($"  内嵌布局：{nf} 个资源里共 {seen.Count} 支不同的着色器 → {dst}");
                        }
                    }
                }
                catch (Unsupported e) { throw new Red($"{rel}：{e.Message}"); }
            }
        }
        progress((double)paks.Count / Math.Max(1, paks.Count + 1));
        var (ntoc, notes, iogot) = IoStoreArchives(romfs, outDir, oodle, key, got == 0, env, jobs, log);
        foreach (var n in notes) log.WriteLine(n);
        string tailMsg = oodle.N > 0 ? $"；游戏解码器（{oodle.Host}）解出 Oodle / LZ5 块 {oodle.N} 个、{oodle.NBytes} 字节" : "";
        log.WriteLine($"ue_pak：{paks.Count} 个 pak + {ntoc} 个 IoStore 容器，写出着色器代码存档 {got + iogot} 个（{outDir}）{tailMsg}");
        progress(1.0);
    }

    /// <summary>逐个资源找内嵌条目：分批并行、按资源顺序合并去重（同 seen.setdefault：先见到的阶段为准，插入序）</summary>
    static (List<(byte, byte[])> Seen, int Nf) ScanInline(int count, int jobs, Func<int, List<(byte Fr, byte[] B)>> scan)
    {
        var seen = new Dictionary<byte[], int>(BytesEq.I); var list = new List<(byte, byte[])>(); int nf = 0; int batch = Math.Max(1, jobs * 4);
        for (int s = 0; s < count; s += batch)
        {
            int m = Math.Min(batch, count - s);
            var got = Jobs.Map(m, jobs, i => scan(s + i));
            foreach (var g in got)
            {
                if (g.Count > 0) nf++;
                foreach (var (fr, b) in g) if (!seen.ContainsKey(b)) { seen[b] = list.Count; list.Add((fr, b)); }
            }
        }
        return (list, nf);
    }

    /// <summary>ue_pak.decompress：pak 块的 LZ4 / Oodle / LZ5（Zlib / Gzip / Zstd 在 Pak.Read 里先解）</summary>
    static byte[] Decompress(string method, byte[] data, int raw, OodleDecoder oodle)
    {
        string m = method.ToLowerInvariant();
        if (m is "zlib") return Inflate.Zlib(data);
        if (m is "gzip") return Inflate.Gzip(data);
        if (m == "lz4") return Lz4.Decompress(data, raw);
        if (m is "oodle" or "lz5") return oodle.Decode(data, raw);
        throw new Unsupported($"压缩方法 {(method.Length > 0 ? method : "?")}（只有游戏自带解码器能解）");
    }

    /// <summary>ue_pak.iostore_archives：IoStore 容器里的着色器代码库（或内嵌在导出数据里的着色器）→ 同格式存档</summary>
    (int, List<string>, int) IoStoreArchives(string romfs, string outDir, OodleDecoder oodle, byte[]? key, bool scanInline, IDictionary<string, string> env, int jobs, TextWriter log)
    {
        var tocs = RomfsFs.Walk(romfs).SelectMany(w => w.Files.Where(n => n.ToLowerInvariant().EndsWith(".utoc", StringComparison.Ordinal)).Select(n => System.IO.Path.Combine(w.Dir, n)))
            .OrderBy(x => x, Str.CodePoint).ToList();
        var notes = new List<string>();
        if (tocs.Count == 0) return (0, notes, 0);
        var names = Toc.ArchiveNames(romfs); int got = 0; var opened = new List<Toc>();
        BlockDecode dec = (c, r) => oodle.Decode(c, r);
        try
        {
            foreach (var p in Toc.IoPriority(tocs))
            {
                string rel = Rel(p, romfs);
                try { opened.Add(new Toc(p, key)); }
                catch (Exception e) when (e is IOException or UeValueError or IndexOutOfRangeException or ArgumentOutOfRangeException)
                {
                    if (key is null && e.Message.Contains("encrypted and no key")) throw new Red($"{rel}：IoStore 容器加密，同包 pak 里没找到游戏密钥（.utoc 自己不带能验证密钥的加密索引）");
                    notes.Add($"{rel}：不是 IoStore 容器（{e.Message}），跳过");
                }
            }
            var done = new HashSet<string>(StringComparer.Ordinal);
            foreach (var t in opened)
            {
                string p = t.Path, rel = Rel(p, romfs), bn = System.IO.Path.GetFileName(p);
                var libs = t.OfType(Toc.IoShaderLibrary);
                if (libs.Count == 0 && scanInline)
                {
                    int exp = t.Version >= 4 ? 1 : 2;
                    var chunks = Enumerable.Range(0, t.Ids.Count).Where(i => t.Ids[i][11] == exp).ToList();
                    var (seen, nf) = ScanInline(chunks.Count, jobs, k =>
                    {
                        int i = chunks[k]; byte[] d;
                        try { d = t.Read(i, dec); }
                        catch (UeValueError e) { throw new Red($"iostore:{bn}@{Convert.ToHexString(t.Ids[i]).ToLowerInvariant()}：{e.Message}"); }
                        if (d.AsSpan().IndexOf("LSLGS"u8) < 0) return new List<(byte, byte[])>();
                        return ShaderArchive.InlineEntries(d, oodle);
                    });
                    if (seen.Count > 0)
                    {
                        string dst = System.IO.Path.Combine(outDir, $"ShaderArchive-IoStoreInline-{System.IO.Path.GetFileNameWithoutExtension(p)}.ushaderbytecode");
                        ShaderArchive.Build(seen, jobs).Write(dst); got++;
                        log.WriteLine($"  {rel}：内嵌布局：{nf} 个导出里共 {seen.Count} 支不同的着色器 → {dst}");
                        continue;
                    }
                }
                if (libs.Count == 0)
                {
                    notes.Add($"{rel}：IoStore 版本 {t.Version}（{t.Ids.Count} 个 chunk）没有着色器代码库" + (t.Version < 4 ? "（版本 < 4 没有这套 chunk 编号，UE 4.27 的着色器存档在 pak 里）" : ""));
                    continue;
                }
                foreach (int i in libs)
                {
                    string hex = Convert.ToHexString(t.Ids[i]); string src = $"iostore:{bn}@{hex.ToLowerInvariant()}";
                    if (done.Contains(hex)) { log.WriteLine($"  {src}：同一着色器库在更高优先级的容器（补丁）里，以那份为准"); continue; }
                    done.Add(hex);
                    ArchiveParts b;
                    try { b = t.IoArchive(i, dec, opened); }
                    catch (UeValueError e) { throw new Red($"{src}：{e.Message}"); }
                    string dst = System.IO.Path.Combine(outDir, t.LibraryName(i, names) + ".ushaderbytecode");
                    b.Write(dst); got++;
                    log.WriteLine($"  {src}：{b.Shaders} 支着色器 → {dst}");
                }
            }
        }
        finally { foreach (var t in opened) t.Dispose(); }
        return (tocs.Count, notes, got);
    }
}
