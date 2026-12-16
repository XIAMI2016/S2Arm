// 单测：抽取编排「前一步失败 + 后台那一路在跑」时的返回行为（12-08 手机出包；壳 75e19ac91 一款大型 3D 游戏：GLSLC OOM 后界面卡 25%）。
// 判据（期望值按设计手算，不跑被测实现）：
//   ① 后台支持协作式取消（ICancellableExtractor）→ Run 返回 3、在阈值 3 秒内返回、日志写出具名失败原因、后台确实收到取消；
//   ② 同一后台不接取消（改前的行为：ExtractOrch 只能 AbortBackground，手机那一路没接）→ 要等后台自己跑完（8 秒）才返回，
//      即「没有取消就只能等满」——这一条是①的负对照：阈值若形同虚设，它也会「秒回」，测试立刻红。
//   ③ 某一步抛「内存不足 / 读写失败」→ 返回 1（出包失败）、日志一行【红】写清哪一步与原因；游戏里缺文件、抽取器自己报红 → 仍返回 3（D-FC72）。
using System.Diagnostics;
using S2A.OnPhone.Extract;

static class Test
{
    static int bad;

    static void Ck(bool ok, string what) { Console.WriteLine($"{(ok ? "通" : "不通")} {what}"); if (!ok) bad = 1; }

    /// <summary>假的后台 S2Arm 抽取：不取消就慢慢跑到 secs 秒（模拟真抽取跑很久），收到取消在下一个 10 ms 检查点返回 2</summary>
    sealed class SlowNx(int secs) : IExtractor, ICancellableExtractor
    {
        public volatile bool Canceled;
        public void Cancel() => Canceled = true;
        public int Run(string[] a, IDictionary<string, string> env, TextWriter log, Action<double> p)
        {
            for (int i = 0; i < secs * 100; i++) { if (Canceled) { log.WriteLine("【黄】假后台：收到取消，停在检查点"); return 2; } Thread.Sleep(10); }
            log.WriteLine("假后台：跑完（没收到取消）"); return 0;
        }
    }

    /// <summary>同一个后台，但不实现取消接口 = 改前那次的行为（编排无从通知它）</summary>
    sealed class SlowNxNoCancel(int secs) : IExtractor
    {
        public volatile bool Canceled;
        public int Run(string[] a, IDictionary<string, string> env, TextWriter log, Action<double> p)
        {
            for (int i = 0; i < secs * 100; i++) { if (Canceled) { log.WriteLine("【黄】假后台：收到取消，停在检查点"); return 2; } Thread.Sleep(10); }
            log.WriteLine("假后台：跑完（没收到取消）"); return 0;
        }
    }

    /// <summary>第一步（Unreal 着色器存档）直接失败：编排应报直连库失败、退 3</summary>
    sealed class FailUePak : IExtractor
    {
        public int Run(string[] a, IDictionary<string, string> env, TextWriter log, Action<double> p)
        { log.WriteLine("[RED] 单测造的前一步失败"); return 1; }
    }

    /// <summary>抛给定异常的一步</summary>
    sealed class Throws(Func<Exception> make) : IExtractor
    {
        public int Run(string[] a, IDictionary<string, string> env, TextWriter log, Action<double> p) => throw make();
    }
    sealed class Good : IExtractor { public int Run(string[] a, IDictionary<string, string> env, TextWriter log, Action<double> p) { log.WriteLine("成"); return 0; } }

    static (int rc, double secs, string log, bool canceled) RunOne(IExtractor nx, int limitSecs, IExtractor? ue = null, IExtractor? glslc = null, IExtractor? split = null)
    {
        string T = Directory.CreateTempSubdirectory("ue_orch_cancel-").FullName;
        string R = Path.Combine(T, "root"), X = Path.Combine(T, "out");
        Directory.CreateDirectory(Path.Combine(R, "romfs")); File.WriteAllBytes(Path.Combine(R, "romfs", "a.pak"), new byte[4]);   // HasExt 认到 .pak 才走 UePak 那步
        Directory.CreateDirectory(Path.Combine(R, "exefs")); File.WriteAllBytes(Path.Combine(R, "exefs", "main"), new byte[4]);
        var logPath = Path.Combine(T, "orchestrator.log");
        var env = new Dictionary<string, string> { ["J"] = "1" };
        var orch = new ExtractOrch { UePak = ue ?? new FailUePak(), NxshExtract = nx, Glslc = glslc, ShaderSplit = split };   // 手机上的接法：不设 AbortBackground
        int rc; double secs;
        using (var w = new StreamWriter(logPath, false, new System.Text.UTF8Encoding(false)) { AutoFlush = true })
        {
            var sw = Stopwatch.StartNew();
            rc = orch.Run(new[] { R, X }, env, w, _ => { });
            sw.Stop(); secs = sw.Elapsed.TotalSeconds;
        }
        var log = File.ReadAllText(logPath);
        try { Directory.Delete(T, true); } catch (IOException) { }
        return (rc, secs, log, nx is SlowNx s && s.Canceled);
    }

    static int Main()
    {
        var a = RunOne(new SlowNx(8), 8);
        Ck(a.rc == 3, $"① 前一步失败：返回码应 3，实 {a.rc}");
        Ck(a.secs < 3.0, $"① 后台支持取消：应在 3 秒内返回（改前无期限等），实 {a.secs:F1} 秒");
        Ck(a.canceled, "① 后台应收到取消");
        Ck(a.log.Contains("直连库失败：Unreal 着色器存档抽不出"), "① 日志应写出具名失败原因（直连库失败：Unreal 着色器存档抽不出…）");
        Ck(a.log.Contains("抽不出（单测造的前一步失败"), "① 日志应把前一步的失败原因带进具名原因（Why 去掉 [RED] 前缀后嵌在括号里）");

        var b = RunOne(new SlowNxNoCancel(8), 8);
        Ck(b.rc == 3, $"② 负对照（后台不接取消）：返回码应 3，实 {b.rc}");
        Ck(b.secs >= 7.0, $"② 负对照（后台不接取消 = 改前行为）：要等后台自己跑满 8 秒才返回，实 {b.secs:F1} 秒");
        Ck(!b.canceled, "② 负对照：后台不该收到取消");

        var good = new Good();
        (string name, IExtractor ue, IExtractor glslc, IExtractor split, int want, string say)[] cs =
        {
            ("直连抽取映射失败（IOException：Cannot allocate memory）", good, good, new Throws(() => new IOException("Cannot allocate memory")), 1, "【红】着色器抽取中途失败，这次没有出包（直连抽取：Throws: IOException: Cannot allocate memory）"),
            ("直连抽取 OutOfMemoryException（包在并行异常里）", good, good, new Throws(() => new AggregateException(new OutOfMemoryException("mmap 失败"))), 1, "【红】着色器抽取中途失败，这次没有出包（直连抽取："),
            ("Unreal 着色器存档内存不足", new Throws(() => new OutOfMemoryException("mmap 失败")), good, good, 1, "（Unreal 着色器存档：Throws: OutOfMemoryException: mmap 失败）"),
            ("GLSLC 离线编内存不足", good, new Throws(() => new OutOfMemoryException("mmap 失败")), good, 1, "（GLSLC 离线编：Throws: OutOfMemoryException: mmap 失败）"),
            ("反例：游戏里缺文件仍是内容缺口", good, good, new Throws(() => new FileNotFoundException("没有这个文件")), 3, "直连库失败：直连抽取失败（Throws: FileNotFoundException"),
            ("反例：抽取器认不出格式仍是内容缺口", good, good, new Throws(() => new InvalidDataException("认不出")), 3, "直连库失败：直连抽取失败（Throws: InvalidDataException"),
        };
        foreach (var c in cs)
        {
            var r = RunOne(new SlowNx(8), 8, c.ue, c.glslc, c.split);
            Ck(r.rc == c.want, $"③ {c.name}：返回码应 {c.want}，实 {r.rc}"); Ck(r.log.Contains(c.say), $"③ {c.name}：日志应有「{c.say}」"); Ck(r.secs < 3.0, $"③ {c.name}：应在 3 秒内返回，实 {r.secs:F1} 秒");
        }

        Console.WriteLine($"{(bad == 0 ? "✓" : "✗")} t_ue_orch_cancel：{(bad == 0 ? "0" : bad.ToString())} 处不符");
        return bad;
    }
}
