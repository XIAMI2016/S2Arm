// 抽取编排：graphics/tools/direct/extract.py 的 C# 移植（手机上起不了子进程，各抽取器在进程内经 IExtractor 调）。
//   extract <产物根（含 romfs/ 或 romfs.std、exefs/main，可有 aoc/）> <输出目录>
// 输出与 Python 版相同：roms.lst / mains.lst、ue_shaders/ + ue_pak.log、glslc_capture/ + glslc.log、pkg/ + split/*.tsv + split.log、s2x/ + s2x.log、ok（全部成功才写）。
// 顺序同 Python：S2Arm 抽取（nxsh_extract）开头就在后台线程起、与其余三步并行；三步依次是 Unreal 着色器存档（UePak）→ GLSLC 离线编（可替换钩子）→ 直连抽取（shader_split）。
// 路数：J 路（J / S2A_CPU_BAKE / S2A_JOBS，都没给 = 本机核数；给了 S2A_CPU_BAKE 就不超过它）；S2Arm 抽取分 JX = ⌈J/2⌉，其余分 JR = max(1, J − JX)，经各抽取器的 env["J"] 传。
// 进度：出包进度协议（tools/progress.py Ticker，阶段「抽取」第几步 / 4 步，写 S2A_PROGRESS）+ Run 的 progress 回调（0..1）。
// 退出码：0 = 都出成；3 = 只给直连用的几份出不来（打「🔴 直连库失败：<原因>」，调用方只出通用包）；1 = 其余。
//   机器上跑不下去（内存不足、读写文件失败）不是游戏内容缺口：退 1、这次出包当场失败。退 3 会照样出一个着色器一支都没有的包，还报出好了（D-FC72）。
using System.Text;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

/// <summary>进程内抽取器：args 同原 Python 工具的命令行参数（不含解释器与脚本名），env 是它看到的环境（不读进程环境），
/// log 是它的标准输出 + 标准错误（原 Python 版重定向到的 .log），progress 报 0..1。返回退出码</summary>
public interface IExtractor { int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress); }

/// <summary>能在后台那一路内部停下的抽取器（进程内实现）：置取消标志，任务在文件 / 条目边界尽快返回。
/// 编排在某一步失败时先调它、再调 AbortBackground——没有它（手机上的 S2Arm 抽取原来就没接）finally 里的 Wait
/// 只能等后台整个跑完，界面看不到失败（壳 75e19ac91 一款大型 3D 游戏 卡在 25%，s2x.log 0 字节）。</summary>
public interface ICancellableExtractor { void Cancel(); }

/// <summary>出包进度协议写端（tools/progress.py Ticker）：时刻&lt;TAB&gt;阶段&lt;TAB&gt;已完成&lt;TAB&gt;总数，LF；没给进度文件就不写</summary>
public sealed class Ticker
{
    readonly string stage; readonly int total; readonly double every; readonly string? path; int done; double last;
    public Ticker(string stage, int total, IDictionary<string, string> env, double every = 1.0, int done = 0)
    {
        this.stage = stage; this.total = Math.Max(total, 0); this.every = every; this.done = Math.Min(this.total, Math.Max(done, 0));
        path = env.TryGetValue("S2A_PROGRESS", out var p) && p.Length > 0 ? p : null;
        Write(true);
    }
    public int Done => done;
    public void Step(int n = 1) { done = Math.Min(total, done + n); Write(done >= total); }
    void Write(bool force)
    {
        double now = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds() / 1000.0;
        if (path is null || total == 0 || (!force && now - last < every)) return;
        last = now;
        File.AppendAllText(path, $"{(long)now}\t{stage}\t{done}\t{total}\n", new UTF8Encoding(false));
    }
}

public sealed class ExtractOrch : IExtractor
{
    sealed class ExitCode(int code) : Exception { public readonly int Code = code; }

    public IExtractor UePak = new UePak();
    /// <summary>GLSLC 离线编钩子（args = [产物根, 输出目录/glslc_capture]）；手机上的做法另定，Mac 对拍接原 Python translator/glslc_offline.py</summary>
    public IExtractor? Glslc;
    /// <summary>直连抽取（args 同 translator/shader_split.py）</summary>
    public IExtractor? ShaderSplit;
    /// <summary>S2Arm 抽取（args 同 graphics/tools/shbake/nxsh_extract.py）</summary>
    public IExtractor? NxshExtract;
    /// <summary>前三步出错提前退出时停掉后台那一路的外部手段（Python 版 sxp.terminate()，Mac 上是给子进程发 TERM）；
    /// 进程内实现用 <see cref="ICancellableExtractor.Cancel"/>（不再需要这里）。不设 = 没有外部手段，等后台在检查点返回</summary>
    public Action? AbortBackground;
    /// <summary>检查点（进程内宿主用；返回 true = 取消）：每步开工前调一次。暂停由调用方在回调里阻塞。
    /// 取消时 Run 返回 2，并等后台那一路返回（进程内停不了线程，不等就会在调用方删工作目录后继续写盘）</summary>
    public Func<bool>? Check;

    void Gate() { if (Check?.Invoke() == true) throw new ExitCode(2); }

    static readonly UTF8Encoding Utf8 = new(false);

    public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
    {
        if (args.Length != 2) { log.WriteLine("用法：extract <产物根（含 romfs/ exefs/main，可有 aoc/）> <输出目录>"); return 1; }
        try { Main(args[0], args[1], new Dictionary<string, string>(env), log, progress); return 0; }
        catch (ExitCode e) { return e.Code; }
        finally { log.Flush(); }
    }

    static List<string>? LinesOf(string p)
    {
        string t;
        try { t = Encoding.UTF8.GetString(File.ReadAllBytes(p)); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return null; }
        if (t.EndsWith('\n')) t = t[..^1];
        return t.Length > 0 ? t.Split('\n').ToList() : new List<string>();
    }

    static string LastLine(string p) { var ls = LinesOf(p); return ls is { Count: > 0 } ? ls[^1] : ""; }

    static string Why(string p)   // 失败原因：红行优先，没有取末行（非空）
    {
        var ls = LinesOf(p) ?? new();
        var red = ls.Where(l => l.Contains("[RED]") || l.Contains("【红】")).ToList();
        string w = red.Count > 0 ? red[^1] : ls.AsEnumerable().Reverse().FirstOrDefault(l => l.Length > 0) ?? "";
        return Str.Head(System.Text.RegularExpressions.Regex.Replace(w, @"^\[RED\] *", ""), 200);
    }

    static void RmTree(string p)
    {
        var fi = new FileInfo(p);
        if (Directory.Exists(p) && fi.LinkTarget is null)
        {
            foreach (var f in new DirectoryInfo(p).EnumerateFileSystemInfos("*", SearchOption.AllDirectories))
                if (f is FileInfo && f.Attributes.HasFlag(FileAttributes.ReadOnly)) f.Attributes &= ~FileAttributes.ReadOnly;
            Directory.Delete(p, true);
        }
        else if (fi.Exists || fi.LinkTarget is not null) File.Delete(p);
    }

    /// <summary>os.path.realpath：逐段解软链</summary>
    public static string RealPath(string p)
    {
        string full = Path.GetFullPath(p); var parts = full.Split('/', StringSplitOptions.RemoveEmptyEntries); string cur = "/";
        for (int i = 0, hops = 0; i < parts.Length; i++)
        {
            string next = Path.Combine(cur, parts[i]);
            FileSystemInfo fsi = Directory.Exists(next) ? new DirectoryInfo(next) : new FileInfo(next);
            if (fsi.LinkTarget is { } t && hops++ < 40)
            {
                string tgt = Path.GetFullPath(Path.IsPathRooted(t) ? t : Path.Combine(cur, t));
                var rest = parts.Skip(i + 1);
                parts = tgt.Split('/', StringSplitOptions.RemoveEmptyEntries).Concat(rest).ToArray(); cur = "/"; i = -1; continue;
            }
            cur = next;
        }
        return cur;
    }

    /// <summary>在 path 上跑一个抽取器：标准输出 + 标准错误进 log 文件；抽取器抛异常按退出码 1、异常写进日志</summary>
    static int RunTo(IExtractor x, string[] args, IDictionary<string, string> env, string logPath, Action<double> progress)
    {
        using var w = new StreamWriter(new FileStream(logPath, FileMode.Create, FileAccess.Write, FileShare.Read), Utf8) { NewLine = "\n" };
        try { return x.Run(args, env, w, progress); }
        catch (Exception e)   // 调用栈先写（定位用，OutOfMemory 等要知道是哪一处分配），类型 + 消息那行留在末行：Why 取末行当界面原因
        { w.WriteLine(e.ToString()); w.WriteLine($"{x.GetType().Name}: {e.GetType().Name}: {e.Message}"); return IsMachine(e) ? Machine : 1; }
    }

    const int Machine = 75;   // RunTo 的返回值：机器上跑不下去（同 sysexits 的 EX_TEMPFAIL，各抽取器自己不用这个码）
    static bool IsMachine(Exception e) => e switch
    {
        AggregateException a => a.Flatten().InnerExceptions.Any(IsMachine),
        FileNotFoundException or DirectoryNotFoundException => false,   // 游戏里缺文件：内容问题
        OutOfMemoryException or IOException or UnauthorizedAccessException => true,   // 映射失败（ENOMEM）在 .NET 里是 IOException
        _ => e.InnerException is { } i && IsMachine(i),
    };

    void Main(string root0, string x0, Dictionary<string, string> env, TextWriter log, Action<double> progress)
    {
        var t0 = System.Diagnostics.Stopwatch.StartNew();
        int Secs() => (int)t0.Elapsed.TotalSeconds;
        void Say(string msg) { log.WriteLine($"[抽取] {msg}"); log.Flush(); }
        if (!Directory.Exists(root0)) { Say($"🔴 {root0}：产物根不是目录"); throw new ExitCode(1); }
        string ROOT = RealPath(root0), X = x0;
        int J = Jobs.Get(env, "J", "S2A_CPU_BAKE", "S2A_JOBS");
        if (env.TryGetValue("S2A_CPU_BAKE", out var cap) && cap.Length > 0 && cap.All(char.IsAsciiDigit) && int.Parse(cap) >= 1 && J > int.Parse(cap)) J = int.Parse(cap);
        env["J"] = J.ToString();
        Ticker? tk = null; int ps = 0;
        void Prog(string msg)
        {
            Gate();   // 检查点：暂停由调用方阻塞在回调里，取消在这里抛
            ps++; Say($"第 {ps}/4 步 {msg}");
            if (tk is null) tk = new Ticker("抽取", 4, env, every: 0); else tk.Step();
            progress(Math.Min(1.0, (ps - 1) / 4.0));
        }
        if (!((Directory.Exists(ROOT + "/romfs") || File.Exists(ROOT + "/romfs.std")) && File.Exists(ROOT + "/exefs/main")))
        { Say($"🔴 {ROOT} 缺 romfs/（或镜像 romfs.std）或 exefs/main"); throw new ExitCode(1); }
        try { RmTree(X); Directory.CreateDirectory(X + "/split"); Directory.CreateDirectory(X + "/pkg"); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { log.WriteLine(e.Message); throw new ExitCode(1); }
        // 追加内容：<根>/aoc/ 下的子目录（glob 不收点开头的），按名排
        var aocs = new List<string>();
        if (Directory.Exists(ROOT + "/aoc"))
            foreach (var d in new DirectoryInfo(ROOT + "/aoc").EnumerateFileSystemInfos())
                if (!d.Name.StartsWith('.') && Directory.Exists(d.FullName)) aocs.Add(ROOT + "/aoc/" + d.Name);
        aocs.Sort(Str.CodePoint);
        var dirs = new List<string> { ROOT + "/romfs" }; dirs.AddRange(aocs);
        File.WriteAllText(X + "/roms.lst", string.Concat(dirs.Select(d => d + "\n")), Utf8);
        File.WriteAllText(X + "/mains.lst", string.Concat(dirs.Select(_ => ROOT + "/exefs/main\n")), Utf8);
        int JT = J, JX = (JT + 1) / 2, JR = Math.Max(1, JT - JX);
        int sx = Secs();
        var nx = NxshExtract ?? throw new InvalidOperationException("没有接 S2Arm 抽取（NxshExtract）");
        var sxEnv = new Dictionary<string, string>(env) { ["J"] = JX.ToString() };
        var sxp = Task.Factory.StartNew(() => RunTo(nx, new[] { X + "/s2x", "@" + X + "/roms.lst", "--nso", ROOT + "/exefs/main" }, sxEnv, X + "/s2x.log", _ => { }),
            CancellationToken.None, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        int tu, tg, ts, sxrc, rc = 0; bool waited = false;
        void Broken(string step, string lg) { if (rc == Machine) { Say($"【红】着色器抽取中途失败，这次没有出包（{step}：{Why($"{X}/{lg}.log")}）"); throw new ExitCode(1); } }
        try
        {
            env["J"] = JR.ToString();
            int s = Secs();
            Prog("Unreal 着色器存档");
            if (RomfsFs.HasExt(ROOT + "/romfs", ".pak", ".utoc"))
            {
                if ((rc = RunTo(UePak, new[] { ROOT + "/romfs", X + "/ue_shaders" }, env, X + "/ue_pak.log", progress)) != 0)
                { Broken("Unreal 着色器存档", "ue_pak"); Say($"🔴 直连库失败：Unreal 着色器存档抽不出（{Why(X + "/ue_pak.log")}；{X}/ue_pak.log）"); throw new ExitCode(3); }
                Say(LastLine(X + "/ue_pak.log"));
            }
            tu = Secs() - s; s = Secs();
            if (env.TryGetValue("S2A_GLSLC_RUNTIME_ONLY", out var rto) && rto == "1")
            {
                Prog("GLSLC 离线编（本平台跳过）"); Say("GLSLC 离线编：本平台跳过，运行时现编"); Directory.CreateDirectory(X + "/glslc_capture");
            }
            else
            {
                Prog($"GLSLC 离线编（{JR} 路）");
                var g = Glslc ?? throw new InvalidOperationException("没有接 GLSLC 离线编钩子（Glslc）；本平台不编就设 S2A_GLSLC_RUNTIME_ONLY=1");
                if ((rc = RunTo(g, new[] { ROOT, X + "/glslc_capture" }, env, X + "/glslc.log", _ => { })) != 0)
                { Broken("GLSLC 离线编", "glslc"); Say($"🔴 直连库失败：GLSLC 离线编失败（{Why(X + "/glslc.log")}；{X}/glslc.log）"); throw new ExitCode(3); }
                Say(LastLine(X + "/glslc.log"));
            }
            var senv = new Dictionary<string, string>(env) { ["DM_UE_SHADERS"] = X + "/ue_shaders", ["DM_OODLE_LOG_DIR"] = X };
            if (Directory.Exists(X + "/glslc_capture") && Directory.EnumerateFiles(X + "/glslc_capture", "*.glslc").Any(f => !Path.GetFileName(f).StartsWith('.')))
                senv["DM_GLSLC_CAPTURE"] = X + "/glslc_capture";   // 编出了才指给直连抽取
            tg = Secs() - s; s = Secs();
            Prog($"抽取着色器（直连抽取，{JR} 路）");
            var sp = ShaderSplit ?? throw new InvalidOperationException("没有接直连抽取（ShaderSplit）");
            if ((rc = RunTo(sp, new[] { "@" + X + "/roms.lst", "@" + X + "/mains.lst", X + "/pkg", X + "/split/shader_map.tsv", X + "/split/shader_facts.tsv", X + "/split/shader_pairs.tsv" },
                      senv, X + "/split.log", _ => { })) != 0)
            {
                Broken("直连抽取", "split");
                Say($"🔴 直连库失败：直连抽取失败（{Why(X + "/split.log")}；{X}/split.log）"); Tail(X + "/split.log", 3); throw new ExitCode(3);
            }
            ts = Secs() - s;
            Prog($"抽取着色器（S2Arm，{JX} 路，开头已在后台起）");
            sxrc = sxp.Result; waited = true;
        }
        finally
        {
            if (!waited && !sxp.IsCompleted)
            {
                (nx as ICancellableExtractor)?.Cancel();   // 进程内：置取消标志，后台在文件 / 条目边界返回（有它 Wait 才会在有限步内返回）
                AbortBackground?.Invoke();                 // 外部手段（Mac 上 Python 子进程发 TERM）；手机上没有
                try { sxp.Wait(); } catch (AggregateException) { }   // 进程内停不了线程：等它返回再让调用方删目录
            }
        }
        void Tail(string p, int n) { foreach (var l in (LinesOf(p) ?? new()).TakeLast(n)) log.WriteLine(l); log.Flush(); }
        // S2Arm 抽取没跑成：只用直连抽取的结果往下走，S2Arm 那份置空、记一笔
        if (sxrc != 0)
        {
            var ls = LinesOf(X + "/s2x.log") ?? new();
            var red = ls.Where(l => l.Contains("[RED]") || l.Contains("【红】") || l.Contains("Error")).ToList();
            string sw = red.Count > 0 ? Str.Head(red[^1], 200) : Str.Head(ls.AsEnumerable().Reverse().FirstOrDefault(l => l.Length > 0) ?? "", 200);
            if (sw.Length == 0) sw = $"退出码 {sxrc}";
            Say($"🟡 S2Arm 抽取没跑成（{sw}；{X}/s2x.log），只用直连抽取的结果"); Tail(X + "/s2x.log", 3);
            try
            {
                Directory.CreateDirectory(X + "/s2x/src");
                File.WriteAllText(X + "/s2x/rows.tsv", "# 键\t阶段\t来源\t变体号\n", Utf8);
                File.WriteAllText(X + "/s2x/index.tsv", "# 键\t阶段\t首个来源\t变体号\n", Utf8);
                File.WriteAllText(X + "/s2x/degrade.tsv", $"extract\ts2x_failed\t1\t\tS2Arm 抽取没跑成（{sw}），只用直连抽取的结果\n", Utf8);
            }
            catch (IOException e) { log.WriteLine(e.Message); throw new ExitCode(1); }
        }
        int tx = Secs() - sx;
        // 两边合起来 0 支：本款这次出不了直连库，按内容缺口退 3
        int nsp = (LinesOf(X + "/split/shader_map.tsv") ?? new()).Count(l => !(l.StartsWith('#') || l.StartsWith("package\t", StringComparison.Ordinal)));
        int nsx = (LinesOf(X + "/s2x/rows.tsv") ?? new()).Count(l => !l.StartsWith('#'));
        if (nsp == 0 && nsx == 0)
        {
            var red = (LinesOf(X + "/split.log") ?? new()).Where(l => l.StartsWith("[RED]", StringComparison.Ordinal)).ToList();
            string w = red.Count > 0 ? Str.Head(System.Text.RegularExpressions.Regex.Replace(red[^1], @"^\[RED\] *", ""), 200) : "";
            Say($"🔴 直连库失败：直连抽取 0 支着色器（缺口：{(w.Length > 0 ? w : "游戏文件里没有认得出的着色器容器")}；{X}/split.log）"); throw new ExitCode(3);
        }
        tk ??= new Ticker("抽取", 4, env, every: 0);
        tk.Step(4);
        File.WriteAllText(X + "/ok", $"ue\t{tu}\nglslc\t{tg}\nsplit\t{ts}\ns2a_extract\t{tx}\njobs\t{JT}\n", Utf8);
        progress(1.0);
        Say($"🟢 {JT} 路（S2Arm {JX} + 其余 {JR}）：Unreal 存档 {tu} 秒、GLSLC 离线编 {tg} 秒、直连抽取 {ts} 秒、S2Arm {tx} 秒；追加内容 {aocs.Count} 份");
    }
}
