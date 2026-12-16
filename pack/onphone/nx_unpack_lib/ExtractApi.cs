#nullable enable
// 手机出包的进程内着色器抽取入口（ios/onphone_pack.m 的 S2A_OPP_SHADER_EXTRACT 段经 dlsym 调）：
//   s2a_nx_extract_main(argc, argv, log_path, progress, check, ctx)
//   argv 同 graphics/tools/direct/extract.py 的两个参数（不含程序名）：<产物根> <输出目录>；返回它的退出码（0 成功 / 1 失败 / 3 只直连用的几份出不来）。
//   本入口多返回 2 = 取消（check 返回非 0，停在步与步之间；正在跑的那一路抽取不打断，等它返回）。
// 编排与三个抽取器都是 C# 实现（ExtractOrch + UePak / ShaderSplit / NxshExtract），不起子进程、不再起第二份 .NET 运行时。
// 手机上没有的两样东西在这里具名挡住，不影响不需要它们的款：
//   GLSLC 离线编：按 glslc_offline.py 的同一判据判要不要（GlslcNeed），要的写 [RED] 退 1（编排报「直连库失败」、整段失败）；
//   游戏自带的 Oodle 解码器：Unreal 存档里真碰到 Oodle 压缩块时才报（PhoneOodle），没碰到照常。
extern alias orch;
extern alias nxsh;
extern alias spl;

using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

static unsafe class ExtractApi
{
    /// <summary>抽取器看到的环境：进程环境（调用方在调本入口前设好 DM_GAME / DM_GAMES_DIR / J 等）。</summary>
    static Dictionary<string, string> Env()
    {
        var d = new Dictionary<string, string>();
        foreach (DictionaryEntry kv in Environment.GetEnvironmentVariables()) d[(string)kv.Key] = (string?)kv.Value ?? "";
        return d;
    }

    [UnmanagedCallersOnly(EntryPoint = "s2a_nx_extract_main")]
    static int CMain(int argc, byte** argv, byte* logPath, delegate* unmanaged<double, void*, void> progress, delegate* unmanaged<void*, int> check, void* ctx)
    {
        var a = new string[argc];
        for (int i = 0; i < argc; i++) a[i] = Marshal.PtrToStringUTF8((IntPtr)argv[i]) ?? "";
        string? lp = logPath == null ? null : Marshal.PtrToStringUTF8((IntPtr)logPath);
        TextWriter log = lp == null
            ? TextWriter.Null
            : new StreamWriter(new FileStream(lp, FileMode.Create, FileAccess.Write, FileShare.Read), new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" };
        try
        {
            var o = new orch::S2A.OnPhone.Extract.ExtractOrch
            {
                UePak = new orch::S2A.OnPhone.Extract.UePak(new orch::S2A.OnPhone.Extract.UeOptions { Oodle = new PhoneOodle() }),
                Glslc = new PhoneGlslc(),
                ShaderSplit = new SplitAdapter(),
                NxshExtract = new NxshAdapter(),
            };
            if (check != null) o.Check = () => check(ctx) != 0;
            Action<double> p = progress == null ? _ => { } : f => progress(f, ctx);
            return o.Run(a, Env(), log, p);
        }
        finally
        {
            log.Flush();
            if (log is IDisposable d) d.Dispose();
        }
    }

    /// <summary>直连抽取（translator/shader_split.py）：参数 / 环境变量语义同 Python 版，环境取本入口传进去的那份（不读进程环境）。</summary>
    sealed class SplitAdapter : orch::S2A.OnPhone.Extract.IExtractor
    {
        public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
            => spl::S2A.OnPhone.Extract.ShaderSplit.Run(args, env, log, progress);
    }

    /// <summary>S2Arm 抽取（graphics/tools/shbake/nxsh_extract.py）：它按进程环境取 J / NXSH_*，这里在调用期间把本次的环境设进去、返回时还原。
    /// 段是顺序跑的（同一时刻只有这一处在读这些键），并行的那三步读的是传进去的字典，不受影响。</summary>
    sealed class NxshAdapter : orch::S2A.OnPhone.Extract.IExtractor, orch::S2A.OnPhone.Extract.ICancellableExtractor
    {
        /// <summary>编排里某一步失败时调：后台在文件 / 条目边界尽快返回（进程内没有 terminate，只能协作式停）</summary>
        public void Cancel() => nxsh::S2A.OnPhone.Extract.NxshExtract.Cancel();

        static readonly string[] Keys = { "J", "NXSH_THREADS", "NXSH_IO_J", "NXSH_ZSDICT", "NXSH_WWISE_AUDIT", "NXSH_UNDECODED", "S2A_SHAD_MSB" };

        public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
        {
            var old = new Dictionary<string, string?>();
            foreach (var k in Keys)
            {
                old[k] = Environment.GetEnvironmentVariable(k);
                Environment.SetEnvironmentVariable(k, env.TryGetValue(k, out var v) ? v : null);
            }
            try { return nxsh::S2A.OnPhone.Extract.NxshExtract.Run(args, log, progress); }
            finally { foreach (var kv in old) Environment.SetEnvironmentVariable(kv.Key, kv.Value); }
        }
    }

    /// <summary>GLSLC 离线编：手机上没有这个能力。先按 Python 版的同一判据判要不要，不要的照常过（输出目录照样建），要的具名挡住。</summary>
    sealed class PhoneGlslc : orch::S2A.OnPhone.Extract.IExtractor
    {
        public int Run(string[] args, IDictionary<string, string> env, TextWriter log, Action<double> progress)
        {
            Directory.CreateDirectory(args[1]);
            string? mod; string why;
            try { (mod, why) = orch::S2A.OnPhone.Extract.GlslcNeed.Need(args[0]); }
            catch (IOException e)
            {
                log.WriteLine($"[RED] 判不了这款要不要 GLSLC 离线编（{e.Message}）；手机出包暂不支持 GLSLC 离线编，判不了不改判成不用");
                return 1;
            }
            if (mod is null) { log.WriteLine($"GLSLC 离线编：不需要（{why}）"); return 0; }
            log.WriteLine($"[RED] 这款需要 GLSLC 离线编（{mod} 带游戏自带的 glslcCompile），手机出包暂不支持；直连库这次出不了");
            return 1;
        }
    }

    /// <summary>手机上没有游戏自带的 Oodle 解码器：Unreal 存档里真碰到 Oodle 压缩块才会问到它，找不到就具名报错。</summary>
    sealed class PhoneOodle : orch::S2A.OnPhone.Extract.IOodleHostFactory
    {
        const string Why = "这款的 Unreal 着色器存档要用游戏自带的 Oodle 解码器解，手机出包暂不支持";

        public (string? Host, string? Modules, string Why) Find(string romfs, IDictionary<string, string> env) => (null, null, Why);
        public orch::S2A.OnPhone.Extract.IOodleBackend Start(string host, string modules, IDictionary<string, string> env) => throw new IOException(Why);
    }
}
