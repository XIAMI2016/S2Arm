// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Ryujinx.Audio.Backends.Apple;   // 平台例外：苹果音频后端单测（真 AudioQueue），只在 macOS 跑
using Ryujinx.Audio.Backends.Common;
using Ryujinx.Audio.Common;
using Ryujinx.Audio.Integration;
using System;
using System.Diagnostics;
using System.IO;
using System.Threading;

namespace S2A.Services.Tests
{
    // D-GJCX / D-4T8M 宝可梦剑中止：设备不回调而不是系统中断（路由切换、失焦未冻结……）时，游戏约 0.8–1 秒收不到交还就关掉音频输出重开，
    //   重开路径不销毁上一个 SystemEvent，OpenDefaultAudioOut 中止。修法：交还永不停——任何原因设备超过 VirtualAfterMs（200 ms）不回调就改走
    //   无设备播放、按采样率交还，不在系统中断里 VirtualProbeMs（500 ms）后试回设备（AppleHardwareDeviceSession）。
    //   真声卡（本机 AudioQueue），钩子 S2A_AUDIO_TEST_STALL_AT=1：开播后第 1 秒外部暂停队列、不发任何通知（同系统悄悄停播）。期望按语义手算：
    // ① 钩子到点生效（一行「测试钩子…外部暂停输出队列」）
    // ② 看门狗（判停回调每 25 ms 一拍）1 秒内因「设备 … ms 没有回调」改走无设备播放（不是系统中断）
    // ③ 游戏侧交还不停：钩子后 2 秒里每 10 ms 取一次播完帧数，相邻两次增长之间最长间隔 ≤ 150 ms
    //   （D-VTR4：游戏的重开阈值约四分之一秒，同局停回调 208–223 ms 接住的没事、227 ms 起中止。改后：交还额度停回调 40 ms 起按采样率放到
    //   已交设备为止，150 ms + 一拍 25 ms 内进无设备播放：空档约 175 ms −（40 ms + 在途放完的时长），在途为 0 时最长约 135 ms）。
    //   负控：0.6.10–0.6.12 的代码（200 ms + 看门狗 250 ms 一拍、额度只到交还 + 一拉）上跑，③ 最长间隔 ≥ 180 ms
    //   （进无设备播放在停回调后 200–450 ms，减去一拉的提前量约 21 ms）；更早（只靠 1000 ms 兜底重启）约 1 秒（11-23 实测 973 ms）
    //   量的是墙钟：机器过载时本进程自己醒得晚（取样线程、看门狗都在内，产品按设计把整体停顿排除在判停之外），这段晚醒会原样算进空档（12-01 门禁负载 28.8 / 12 核，
    //   179 ms 红，同提交复跑 3 次绿）。另起一条 10 ms 一拍的心跳，每段空档扣掉同一段里心跳最晚那拍的晚醒量再比；机器不忙时扣的约等于 0、判据不变
    // ④ 2 秒内试回设备：一行「试回设备 … 结束无设备播放 … 重新开播 rc=0」
    // ⑤ 回到设备后照常播：10 秒内播完再涨 ≥ 24000 帧
    static class AppleAudioStallVirtualTest
    {
        private sealed class ToneReader : HardwareDeviceSessionOutputBase
        {
            public ToneReader() : base(null, SampleFormat.PcmInt16, 48000, 2) { }

            public override void ReadSamples(AudioBuffer buffer, ulong offset, Span<byte> destination) => destination.Fill(0x10);
            public override void Dispose() { }
            public override void PrepareToClose() { }
            public override void QueueBuffer(AudioBuffer buffer) => throw new NotSupportedException();
            public override void SetVolume(float volume) { }
            public override float GetVolume() => 1f;
            public override void Start() { }
            public override void Stop() { }
            public override ulong GetPlayedSampleCount() => 0;
            public override bool WasBufferFullyConsumed(AudioBuffer buffer) => false;
        }

        private const int BeatMs = 10;
        // 一段空档 [from, to] 扣掉同一段里心跳最晚那拍的晚醒量（相邻两拍间隔 − 一拍，只算落在这段里的那部分）
        internal static long NetGap(long from, long to, System.Collections.Generic.IReadOnlyList<long> beats)
        {
            long late = 0;
            for (int i = 1; i < beats.Count; i++)
            {
                long overlap = Math.Min(to, beats[i]) - Math.Max(from, beats[i - 1]);
                late = Math.Max(late, overlap - BeatMs);
            }
            return to - from - late;
        }

        [SoloTest("--apple-audio-stall-netgap")]
        private static int NetGapCheck()
        {
            int bad = 0;
            void Row(string n, long e, long a) { bool ok = e == a; if (!ok) bad++; Console.WriteLine($"{(ok ? "✓" : "✗")} 空档扣晚醒 {n}：{e} → {a}"); }
            var even = new System.Collections.Generic.List<long>(); for (long t = 0; t <= 400; t += 10) even.Add(t);
            Row("心跳准时：一点不扣（265 ms 的真停照红）", 265, NetGap(100, 365, even));
            Row("同一段里心跳停了 90 ms：扣 80", 99, NetGap(100, 279, new long[] { 0, 100, 110, 200, 210, 220, 230, 240, 250, 260, 270, 280 }));
            Row("心跳晚醒在别的段：不扣", 179, NetGap(300, 479, new long[] { 0, 10, 200, 210, 300, 310, 320, 330, 340, 350, 360, 370, 380, 390, 400, 410, 420, 430, 440, 450, 460, 470, 480 }));
            Row("晚醒只有一截落在这段里：只扣那截（60 − 10）", 129, NetGap(300, 479, new long[] { 0, 100, 200, 260, 360, 370, 380, 390, 400, 410, 420, 430, 440, 450, 460, 470, 480 }));
            Row("两拍都晚：只扣最晚的一拍（不累加）", 200 - 40, NetGap(0, 200, new long[] { 0, 50, 60, 100, 110, 120, 130, 140, 150, 160, 170, 180, 190, 200 }));
            return bad == 0 ? 0 : 1;
        }

        [SoloTest("--apple-audio-stall-virtual")]
        private static int Check()
        {
            if (!AppleHardwareDeviceDriver.IsSupported)   // 平台例外：苹果音频后端单测，只在 macOS 跑
            {
                Console.WriteLine("✗ 苹果音频停交还无设备播放：本机没有可用的苹果音频后端");
                return 1;
            }

            Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_STALL_AT", "1");   // 会话类首次用到前设好（钩子是静态只读字段）
            var log = new StringWriter(); TextWriter err = Console.Error;
            Console.SetError(TextWriter.Synchronized(log));

            int bad = 0;
            void Row(string name, string expect, string actual, bool ok)
            {
                bad += ok ? 0 : 1;
                Console.WriteLine($"{(ok ? "✓" : "✗")} 苹果音频停交还无设备播放 {name}：{expect} → {actual}");
            }
            bool WaitLog(string s, int ms) { var sw = Stopwatch.StartNew(); while (sw.ElapsedMilliseconds < ms) { if (log.ToString().Contains(s)) return true; Thread.Sleep(5); } return log.ToString().Contains(s); }
            string Line(string s) { foreach (string l in log.ToString().Split('\n')) if (l.Contains(s)) return l.Trim(); return "—"; }

            var reader = new ToneReader();
            var driver = new AppleHardwareDeviceDriver();   // 平台例外：苹果音频后端单测（真 AudioQueue），只在 macOS 跑
            IHardwareDeviceSession session = driver.OpenDeviceSession(IHardwareDeviceDriver.Direction.Output, null, SampleFormat.PcmInt16, 48000, 2);
            session.Start();

            const ulong Bytes = 4800 * 4;   // 100 ms
            int queued = 0;
            void Feed()
            {
                var b = new AudioBuffer { DataPointer = 0x100000UL + (ulong)queued * Bytes, DataSize = Bytes, BufferTag = (ulong)queued, SampleReader = reader };
                queued++;
                session.RegisterBuffer(b);
                session.QueueBuffer(b);
            }
            for (int i = 0; i < 80; i++) Feed();
            // 全程供数（同 --apple-audio-enqueue-stuck）：原先只排 8 秒；无设备播放按采样率当作播完，满载时恢复晚，最后「照常播」那项已经没东西可播
            //   （12-11 门禁满载红：重建成功后 10 秒 0 帧，试回设备时在途只剩 16800 帧）
            bool feeding = true;
            var feeder = new Thread(() => { while (Volatile.Read(ref feeding)) { while ((ulong)queued * 4800 < session.GetPlayedSampleCount() + 384000) Feed(); Thread.Sleep(50); } }) { IsBackground = true };
            feeder.Start();

            bool hook = WaitLog("外部暂停输出队列", 3000);
            var sinceHook = Stopwatch.StartNew();
            Row("① 钩子到点生效", "3 秒内一行「外部暂停输出队列」", hook ? Line("外部暂停输出队列") : "没生效", hook);

            // ③ 先采样（② ④ 看日志，事后判）：钩子后 2 秒，每 10 ms 一次
            var beats = new System.Collections.Generic.List<long> { sinceHook.ElapsedMilliseconds }; bool beatStop = false;
            var beat = new Thread(() => { while (!Volatile.Read(ref beatStop)) { Thread.Sleep(BeatMs); beats.Add(sinceHook.ElapsedMilliseconds); } }) { IsBackground = true };
            beat.Start();
            var gaps = new System.Collections.Generic.List<(long From, long To)>();
            ulong last = session.GetPlayedSampleCount(); long lastInc = 0;
            while (sinceHook.ElapsedMilliseconds < 2000)
            {
                Thread.Sleep(10);
                ulong p = session.GetPlayedSampleCount(); long t = sinceHook.ElapsedMilliseconds;
                if (p != last) { gaps.Add((lastInc, t)); lastInc = t; last = p; }
            }
            gaps.Add((lastInc, sinceHook.ElapsedMilliseconds));
            Volatile.Write(ref beatStop, true); beat.Join();
            long maxGap = 0, rawGap = 0;
            foreach (var (from, to) in gaps) { rawGap = Math.Max(rawGap, to - from); maxGap = Math.Max(maxGap, NetGap(from, to, beats)); }

            string vl = Line("改走无设备播放");
            Row("② 设备不回调就改走无设备播放", "钩子后 1 秒内、因「没有回调」（不是系统中断）", vl, vl.Contains("没有回调") && !vl.Contains("中断开始"));
            Row("③ 游戏侧交还不停", "钩子后 2 秒内相邻交还最长间隔 ≤ 150 ms", $"{maxGap} ms（没扣晚醒 {rawGap} ms）", maxGap <= 150);

            bool back = WaitLog("试回设备", 2000);
            string bl = Line("试回设备");
            Row("④ 试回设备", "一行「试回设备…结束无设备播放…重新开播 rc=0」", back ? bl : "没回", back && bl.Contains("结束无设备播放") && bl.Contains("重新开播 rc=0"));

            ulong p1 = session.GetPlayedSampleCount(), after = 0;
            var sw5 = Stopwatch.StartNew();
            while ((after = session.GetPlayedSampleCount() - p1) < 24000 && sw5.ElapsedMilliseconds < 10000) Thread.Sleep(20);
            Row("⑤ 回到设备后照常播", "10 秒内播完涨到 ≥ 24000 帧", $"{after} 帧（{sw5.ElapsedMilliseconds} ms）", after >= 24000);

            Volatile.Write(ref feeding, false); feeder.Join(2000);
            session.Dispose(); driver.Dispose();
            Console.SetError(err);
            return bad == 0 ? 0 : 1;
        }
    }
}
