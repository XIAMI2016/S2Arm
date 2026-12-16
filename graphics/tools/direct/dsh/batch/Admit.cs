// 翻译与收尾的内存准入（12-12）：开一个键之前按它的输入大小估它要的托管内存，「在途估计之和 + 此刻小对象堆已用」不超过「小对象堆上限 − 余量」才放行，
//   否则等在途的键做完再放。峰值从构造上有界，不靠撞顶后重试。
// 为什么：手机出包那份 .NET 运行时只能用分堆上限（runtime/src/gclimit.c：总上限要一次保留约 5 倍连续低区，手机放不下），出包比例 SOH 1024 / LOH 1024 MB；
//   iPhone 实机一款 2.8 万着色器的大型 3D 游戏翻译与收尾到 70% 时 2 代 1008 MB 贴着 SOH 顶，整份出库失败。翻译固定 NJ×2 路并发，
//   碰上大键扎堆就超。Mac / Windows 出包不设小对象堆上限：准入不启用，照旧全速。
// 放行规则：没有在途的键时一定放行（一个键再大也要做完，不会卡死）；有在途时按估计判。估计偏大只会少放几路（变慢），偏小才可能超——所以估计取高分位再乘余量。
// 估计（NeedModel）：need = 余量 × max(已完成键实际分配的 p90, 已完成键「实际分配 / 输入字节」的 p90 × 本键输入字节)；实际分配按本线程分配字节计（含随后可回收的，偏大）。
//   样本不足时按起步值（单键 64 MB）——起步阶段只会多等、不会超。
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;

sealed class HeapAdmit
{
    readonly long budget; readonly Func<long> used; readonly object m = new(); long inflight; int n;
    public long PeakInflight { get; private set; }   // 在途估计的最高值（单测 / 汇总行读）
    public long Waits { get; private set; }          // 因超额等过的次数
    public int MaxLanes { get; private set; }        // 同时在途的最多键数
    public int Blocked { get { lock (m) return blocked; } }   // 此刻被挡住在等的键数（单测按它判全体到稳态）
    int blocked;
    /// <param name="budget">小对象堆上限 − 余量（字节）；≤ 0 = 不启用（没有小对象堆上限）</param>
    /// <param name="used">此刻小对象堆已用（字节；生产取上次 GC 后 0–2 代存活之和）</param>
    public HeapAdmit(long budget, Func<long> used) { this.budget = budget; this.used = used; }
    public bool On => budget > 0;
    /// <summary>估计这个键要 need 字节：在途为空或放得下才返回，否则等</summary>
    public void Enter(long need)
    {
        if (!On) return;
        lock (m)
        {
            while (n > 0 && used() + inflight + need > budget) { Waits++; blocked++; Monitor.Wait(m); blocked--; }
            inflight += need; n++;
            if (inflight > PeakInflight) PeakInflight = inflight;
            if (n > MaxLanes) MaxLanes = n;
        }
    }
    public void Exit(long need)
    {
        if (!On) return;
        lock (m) { inflight -= need; n--; Monitor.PulseAll(m); }
    }
}

sealed class NeedModel
{
    readonly object m = new(); readonly List<long> alloc = new(); readonly List<double> ratio = new();
    const long Start = 64L << 20; const int MinSamples = 16; const double Margin = 1.25;
    /// <summary>一个键做完：输入字节、实际分配字节</summary>
    public void Record(long input, long allocated)
    {
        lock (m) { alloc.Add(allocated); if (input > 0) ratio.Add((double)allocated / input); }
    }
    public long Need(long input)
    {
        lock (m)
        {
            if (alloc.Count < MinSamples) return Start;
            long a = Pct(alloc, 5); double r = ratio.Count >= MinSamples ? Pct(ratio, 9) : 0;
            return (long)(Margin * Math.Max(a, r * input));
        }
    }
    static T Pct<T>(List<T> v, int tenths) { var s = new List<T>(v); s.Sort(); return s[Math.Min(s.Count - 1, s.Count * tenths / 10)]; }
}

static class AdmitSim
{
    /// <summary>单测入口：dsh_batch --admit-sim &lt;预算 MB&gt; &lt;已用 MB&gt; &lt;路数&gt; &lt;各键估计 MB…&gt;：路数条专用线程按序领键，
    /// 打印「peak &lt;在途估计最高 MB&gt; lanes &lt;同时在途最多键数&gt; done &lt;完成数&gt; over &lt;在途估计 + 已用超过预算的次数（有在途时）&gt;」。
    /// 确定性（12-12 门禁机满载时假红：原先每键睡 5 ms，线程没排满、同时在途到不了期望）：放行的键一直持有，直到每条领了键的线程都到稳态
    /// （要么在途、要么被准入挡住在等；准入不启用时以模拟自己的在途计数为准），才放；键按序申请（第 k 个等前 k 个都在途 / 被挡 / 做完）——
    /// 同时在途 / 最高只由准入规则与键序定，与调度快慢无关。兜底每次至多等 10 秒</summary>
    public static int Cli(string[] a)
    {
        long mb(string x) => long.Parse(x, CultureInfo.InvariantCulture) << 20;
        long budget = mb(a[0]), used = mb(a[1]); int lanes = int.Parse(a[2], CultureInfo.InvariantCulture);
        var needs = a.Skip(3).Select(mb).ToList();
        var ad = new HeapAdmit(budget, () => used); int done = 0, over = 0, next = 0, active = 0, n = 0, fin = 0; long cur = 0; object g = new();
        bool Steady() => (active == lanes || next >= needs.Count) && n + ad.Blocked == active;   // 线程都领到了键（或键发完），且每个领了键的都在途或被挡
        var ts = Enumerable.Range(0, lanes).Select(_ => new Thread(() =>
        {
            for (;;)
            {
                long need;
                lock (g)
                {
                    if (next >= needs.Count) return; int k = next; need = needs[next++]; active++;
                    var t1 = Environment.TickCount64;   // 按序申请：前 k 个键都已在途、被挡或做完，第 k 个才申请（谁先到不看调度）
                    while (n + ad.Blocked + fin < k && Environment.TickCount64 - t1 < 10000) Monitor.Wait(g, 20);
                }
                ad.Enter(need);
                lock (g)
                {
                    cur += need; n++; if (n > 1 && used + cur > budget) over++;
                    Monitor.PulseAll(g);
                    var t0 = Environment.TickCount64;
                    while (!Steady() && Environment.TickCount64 - t0 < 10000) Monitor.Wait(g, 20);
                    cur -= need; n--; active--; fin++;
                }
                ad.Exit(need); Interlocked.Increment(ref done);
                lock (g) Monitor.PulseAll(g);
            }
        })).ToList();
        foreach (var t in ts) t.Start();
        foreach (var t in ts) t.Join();
        Console.WriteLine($"peak {ad.PeakInflight >> 20} lanes {ad.MaxLanes} done {done} over {over}");
        return 0;
    }
}
