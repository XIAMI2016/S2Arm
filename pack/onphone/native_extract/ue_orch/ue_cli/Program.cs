// Mac 对拍控制台（只在 Mac 上用；Mac 上起子进程只为对拍）：
//   ue_cli ue_pak <RomFS 目录> <输出目录> [--main <main>]   进程内跑 C# UePak（同 pack/ue_pak.py 命令行）
//   ue_cli extract <产物根> <输出目录>                       C# 编排；Unreal 存档走 C# UePak，GLSLC 离线编 / 直连抽取 / S2Arm 抽取调原 Python 工具（经 tools/nostall.py，同原版）
//   ue_cli has-ext <目录> <后缀>…                            同 romfs_list.py has-ext
//   ue_cli glslc-need <产物根>                               只跑 GLSLC 那一步的判定（GlslcNeed.Need，手机 PhoneGlslc 的第一步）；
//                                                            要编退 1、不用编退 0、判不了退 1（同 extract 的退出码口径）——Mac 上复现按需 GC 档下 NsoLoad 的 OOM
//   ue_cli ls <romfs.std>                                    同 pack/romfs_img.py ls
// 仓库根：环境变量 S2A_REPO，否则从可执行文件往上找 graphics/tools/direct/extract.py。Python：S2A_PYTHON / S2A_PY / python3。
// 游戏自带解码器：宿主工具模式（DM_OODLE_SERVE 协议，runtime/src/oodle_tool.c），宿主与模块目录按 translator/uepak.py oodle_host_find。
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using S2A.OnPhone.Common;
using S2A.OnPhone.Extract;

static class Cli
{
    static int Main(string[] argv)
    {
        var env = new Dictionary<string, string>();
        foreach (System.Collections.DictionaryEntry kv in Environment.GetEnvironmentVariables()) env[(string)kv.Key] = (string?)kv.Value ?? "";
        var stdout = new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false)) { NewLine = "\n", AutoFlush = false };
        try
        {
            if (argv.Length >= 1 && argv[0] == "ls")
            {
                foreach (var (rel, _, size) in new RomfsImage(argv[1]).Entries()) stdout.Write($"{rel}\t{size}\n");
                return 0;
            }
            if (argv.Length >= 3 && argv[0] == "has-ext") return RomfsFs.HasExt(argv[1], argv[2..]) ? 0 : 1;
            if (argv.Length >= 3 && argv[0] == "pak-rnd") return PakRnd(argv[1], argv[2], argv[3..], env);
            if (argv.Length == 2 && argv[0] == "glslc-need")
            {
                string? mod; string why;
                try { (mod, why) = GlslcNeed.Need(argv[1]); }
                catch (IOException e) { Console.Error.WriteLine($"[RED] 判不了这款要不要 GLSLC 离线编（{e.Message}）"); return 1; }
                if (mod is null) { Console.WriteLine($"GLSLC 离线编：不需要（{why}）"); return 0; }
                Console.WriteLine($"[RED] 这款需要 GLSLC 离线编（{mod} 带游戏自带的 glslcCompile）"); return 1;
            }
            string repo = Repo(env);
            var opt = new UeOptions { Oodle = new MacOodleHost(repo) };
            if (argv.Length >= 1 && argv[0] == "ue_pak") return new UePak(opt).Run(argv[1..], env, stdout, _ => { });
            if (argv.Length == 3 && argv[0] == "extract")
            {
                string py = env.GetValueOrDefault("S2A_PYTHON") is { Length: > 0 } a ? a : env.GetValueOrDefault("S2A_PY") is { Length: > 0 } b ? b : "python3";
                string X = argv[2]; string ns = env.GetValueOrDefault("S2A_NOSTALL_S") is { Length: > 0 } n ? n : "600";
                var nx = new PyTool(py, repo, "graphics/tools/shbake/nxsh_extract.py", X, ns);
                var orch = new ExtractOrch
                {
                    UePak = new UePak(opt),
                    Glslc = new PyTool(py, repo, "translator/glslc_offline.py", X, ns),
                    ShaderSplit = new PyTool(py, repo, "translator/shader_split.py", X, ns),
                    NxshExtract = nx,
                    AbortBackground = nx.Terminate,
                };
                return orch.Run(argv[1..], env, stdout, _ => { });
            }
            Console.Error.WriteLine("用法：ue_cli ue_pak <RomFS> <输出> [--main <main>] | extract <产物根> <输出> | has-ext <目录> <后缀>… | ls <romfs.std>");
            return 2;
        }
        finally { stdout.Flush(); }
    }

    /// <summary>单测用：pak 每个条目整块读一遍，再按一组偏移从随机读取器读，字节与清单写到输出目录。
    /// 清单每行 full 或 win（偏移、长度），字节文件 full.N.bin / at.N.off.len.bin</summary>
    static int PakRnd(string pakPath, string outDir, string[] rest, Dictionary<string, string> env)
    {
        byte[]? key = null;
        for (int i = 0; i < rest.Length; i++)
        {
            if (rest[i] == "--key" && i + 1 < rest.Length) key = Convert.FromHexString(rest[++i]);
            else { Console.Error.WriteLine($"pak-rnd：认不得的参数 {rest[i]}"); return 2; }
        }
        Directory.CreateDirectory(outDir);
        using var pk = new Pak(pakPath, () => Enumerable.Empty<byte[]>(), env, new UeOptions(), key);
        var lines = new List<string>();
        for (int i = 0; i < pk.Files.Count; i++)
        {
            var (name, h) = pk.Files[i];
            var e = pk.Entry(h); var full = pk.Read(h, null);
            File.WriteAllBytes(Path.Combine(outDir, $"full.{i}.bin"), full);
            lines.Add($"full\t{i}\t{name}\t{e.Raw}\t{e.Size}\t{e.Method}\t{(e.Encrypted ? 1 : 0)}\t{Convert.ToHexString(SHA1.HashData(full)).ToLowerInvariant()}");
            var src = pk.Open(h, null);
            foreach (var (off, n) in Windows(e.Raw, e.BlockSize))
            {
                var b = new byte[n]; src.ReadAt(off, b);
                File.WriteAllBytes(Path.Combine(outDir, $"at.{i}.{off}.{n}.bin"), b);
                lines.Add($"win\t{i}\t{off}\t{n}");
            }
        }
        File.WriteAllLines(Path.Combine(outDir, "index.txt"), lines);
        return 0;
    }

    /// <summary>按固定偏移取窗口：覆盖起点 0/1/7/15/16、跨 AES 16 字节边界、跨块边界、末尾、整段</summary>
    static List<(long, int)> Windows(long raw, long bs)
    {
        var w = new List<(long, int)>(); var seen = new HashSet<(long, int)>();
        if (raw <= 0) return w;
        void Add(long off, long n)
        {
            if (off < 0 || off > raw) return;
            n = Math.Min(n, raw - off);
            if (n <= 0 || n > int.MaxValue) return;
            if (seen.Add((off, (int)n))) w.Add((off, (int)n));
        }
        Add(0, 1); Add(0, 16); Add(1, 17); Add(7, 33); Add(15, 18); Add(16, 100);
        if (bs > 0) { Add(bs - 33, 100); Add(bs, 4096); Add(bs - 1, 2); Add(bs * 2 - 17, 200); }
        Add(raw / 2, 5000); Add(raw - 1, 1); Add(raw - 40, 40); Add(0, raw);
        w.Sort((a, b) => a.Item1 != b.Item1 ? a.Item1.CompareTo(b.Item1) : a.Item2.CompareTo(b.Item2));
        return w;
    }

    static string Repo(Dictionary<string, string> env)
    {
        if (env.TryGetValue("S2A_REPO", out var r) && r.Length > 0) return r;
        for (var d = new DirectoryInfo(AppContext.BaseDirectory); d is not null; d = d.Parent)
            if (File.Exists(Path.Combine(d.FullName, "graphics/tools/direct/extract.py"))) return d.FullName;
        throw new InvalidOperationException("找不到仓库根：设 S2A_REPO");
    }
}

/// <summary>原 Python 抽取器（对拍用）：PY tools/nostall.py --watch X NS -- PY 脚本 参数…，标准输出与标准错误合进同一个管道（同原版 stdout=f, stderr=STDOUT 的写入顺序）</summary>
sealed class PyTool(string py, string repo, string script, string watch, string nostallS) : IExtractor
{
    Process? proc;
    [DllImport("libc", EntryPoint = "kill")] static extern int Kill(int pid, int sig);

    public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
    {
        var psi = new ProcessStartInfo("/bin/sh") { RedirectStandardOutput = true, UseShellExecute = false };
        foreach (var a in new[] { "-c", "exec \"$@\" 2>&1", "sh", py, Path.Combine(repo, "tools/nostall.py"), "--watch", watch, nostallS, "--", py, Path.Combine(repo, script) }) psi.ArgumentList.Add(a);
        foreach (var a in args) psi.ArgumentList.Add(a);
        psi.Environment.Clear();
        foreach (var kv in env) psi.Environment[kv.Key] = kv.Value;
        log.Flush();
        using var p = Process.Start(psi)!; proc = p;
        var sink = log is StreamWriter sw ? sw.BaseStream : null;
        var buf = new byte[1 << 16]; var src = p.StandardOutput.BaseStream; int k;
        while ((k = src.Read(buf)) > 0)
        {
            if (sink is not null) sink.Write(buf, 0, k); else log.Write(Encoding.UTF8.GetString(buf, 0, k));
        }
        p.WaitForExit(); proc = null;
        return p.ExitCode;
    }

    /// <summary>同 Popen.terminate()：给 nostall 发 TERM（它转给整棵树）</summary>
    public void Terminate() { var p = proc; if (p is not null && !p.HasExited) Kill(p.Id, 15); }
}

/// <summary>宿主工具模式（Mac）：translator/uepak.py oodle_host_find + OodleHost</summary>
sealed class MacOodleHost(string repo) : IOodleHostFactory
{
    public (string? Host, string? Modules, string Why) Find(string near, IDictionary<string, string> env)
    {
        string? host = env.TryGetValue("DM_OODLE_HOST", out var hv) ? hv : null;
        if (string.IsNullOrEmpty(host))
        {
            string cand = Path.Combine(repo, "build", "s2arm-host");
            host = File.Exists(cand) ? Path.GetFullPath(cand) : null;
        }
        string need = host is not null && Path.GetFileName(host).ToLowerInvariant().StartsWith("gamedec") ? Path.Combine("exefs", "main") : "main.fixups.tsv";
        string? mods = env.TryGetValue("DM_OODLE_MODULES", out var mv) ? mv : null;
        if (string.IsNullOrEmpty(mods) && near.Length > 0)
        {
            string parent = Path.GetDirectoryName(Path.GetFullPath(near).TrimEnd('/'))!;
            if (File.Exists(Path.Combine(parent, need))) mods = parent;
        }
        var why = new List<string>();
        if (host is null) why.Add("没有 Mac 宿主：设 DM_OODLE_HOST=<build/s2arm-host>（make host 编出）");
        else if (!File.Exists(host)) why.Add($"DM_OODLE_HOST={host} 不存在");
        if (string.IsNullOrEmpty(mods)) why.Add($"没有{(need != "main.fixups.tsv" ? "产物根" : "改写模块目录")}：设 DM_OODLE_MODULES=<{need} 所在目录>" + (near.Length > 0 ? $"（{near} 的父目录里没有 {need}）" : ""));
        else if (!File.Exists(Path.Combine(mods, need))) why.Add($"DM_OODLE_MODULES={mods} 里没有 {need}");
        return why.Count > 0 ? (null, null, string.Join("；", why)) : (host, mods, "");
    }

    public IOodleBackend Start(string host, string modules, IDictionary<string, string> env) => new Backend(host, modules, env);

    sealed class Backend : IOodleBackend
    {
        readonly Process p; readonly string priv; readonly StringBuilder err = new(); readonly Stream inp, outp;
        public Backend(string host, string modules, IDictionary<string, string> env)
        {
            priv = Directory.CreateTempSubdirectory("oodle-host-").FullName;
            var psi = new ProcessStartInfo(host) { RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false };
            psi.ArgumentList.Add(modules);
            psi.Environment.Clear();
            foreach (var kv in env) psi.Environment[kv.Key] = kv.Value;
            psi.Environment["DM_OODLE_SERVE"] = "1"; psi.Environment["S2A_AUTOPLAY"] = "0"; psi.Environment["S2A_DOCS"] = priv;
            psi.Environment["S2A_RYU_DATA"] = Path.Combine(priv, "ryu"); psi.Environment["NXGAL_SHADER_CACHE_DIR"] = Path.Combine(priv, "gal");
            if (!psi.Environment.ContainsKey("S2A_GAME_DATA")) psi.Environment["S2A_GAME_DATA"] = modules;
            try { p = Process.Start(psi)!; }
            catch (System.ComponentModel.Win32Exception e) { throw new IOException(e.Message); }
            p.ErrorDataReceived += (_, e) => { if (e.Data is not null) lock (err) err.Append(e.Data).Append('\n'); };
            p.BeginErrorReadLine();
            inp = p.StandardInput.BaseStream; outp = p.StandardOutput.BaseStream;
        }

        string Output() { lock (err) { var s = err.ToString(); return s.Length > 3000 ? s[^3000..] : s; } }

        public byte[] Decode(byte[] comp, int raw)
        {
            ulong got;
            try
            {
                var h = new byte[16]; BitConverter.TryWriteBytes(h.AsSpan(0, 8), (ulong)comp.Length); BitConverter.TryWriteBytes(h.AsSpan(8), (ulong)raw);
                inp.Write(h); inp.Write(comp); inp.Flush();
                var g = new byte[8]; outp.ReadExactly(g); got = BitConverter.ToUInt64(g);
            }
            catch (IOException) { got = ulong.MaxValue; }   // 宿主已退（含读到 EOF）
            if (got == 0 && raw != 0) throw new UeValueError($"the game's decoder in the Mac host rejected a {comp.Length} → {raw} byte stream; ---- host output ----\n" + Output());
            if (got != (ulong)raw) throw new UeValueError($"the game's decoder in the Mac host failed on a {comp.Length} → {raw} byte stream; ---- host output ----\n" + Output());
            var o = new byte[raw]; outp.ReadExactly(o);
            return o;
        }

        public void Dispose()
        {
            try { inp.Close(); } catch (IOException) { }
            if (!p.WaitForExit(10000)) p.Kill();
            try { Directory.Delete(priv, true); } catch (IOException) { }
        }
    }
}
