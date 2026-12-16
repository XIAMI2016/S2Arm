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
    // #1598 Mac 无声：输出队列卡死时，一次交设备（AudioQueueEnqueueBuffer）卡几百毫秒到几秒，渲染一拍里的「DSP」跟着拖到 2–7 秒、随后停流全无声；
    //   原兜底只看「设备 1 秒没回调且在途有数据」，生产方被交设备拖住时接不住，只有切窗口走解冻路径重启队列才恢复。
    //   真声卡（本机 AudioQueue），测试钩子 S2A_AUDIO_TEST_ENQ_STALL_AT=1:600 让开播后第 1 秒的一次交设备在计时窗口里睡 600 ms。期望按语义手算：
    // ① 钩子到点生效（打一行「测试钩子…交设备卡 600 ms」）
    // ② 看门狗（每 250 ms 一拍）在钩子后 3 秒内按「交设备卡了 ≥ 250 ms」重启输出队列：打「兜底：一次交设备…卡了 6xx ms」，重新开播 rc=0
    // ③ 重启后设备照常播：之后播完的帧数涨到 ≥ 24000（0.5 秒声音；全程供数，队列不跑空）
    //   等法（11-22 门禁偶发红：本机负载高时 1.5 秒里只播完 19165 帧，负载 40 时 33.6k、空闲时更多）：按条件等「播完涨到 24000」，
    //   10 秒为卡死上限——判的是「重启后在播」，不是「1.5 秒内播多快」。队列卡死不播时计数不涨，10 秒后照样红。
    //   ①② 的 3 秒同理放宽到 10 秒（看门狗线程被晚调度只会晚，不会让没发生的重启发生）
    //   负控：同一单测带 S2A_AUDIO_HEAL=0（自愈关）跑，② 红——证明 ② 测的是这条自愈
    static class AppleAudioEnqueueStuckTest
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

        [SoloTest("--apple-audio-enqueue-stuck")]
        private static int Check() => Run("1:600", null);

        // 退避期里的交设备卡死不丢（12-11 门禁满载红在 ②「没重启」：设备回调晚，「150 ms 没回调」兜底先重启一次，2 秒退避正好盖住随后 600 ms 的卡死；
        //   原先看门狗每拍先把卡死读数取走清零，退避那一拍不能动手，读数就丢了）。确定性复现：开播后第 1 秒外部暂停队列（S2A_AUDIO_TEST_STALL_AT=1，
        //   只能靠「没回调」兜底接住 → 一次重启、开始 2 秒退避），第 2 秒一次交设备卡 600 ms（落在退避期里）。期望手算：
        //   ① 钩子到点；①b 卡死之前已有一次别的兜底重启（证明卡死落在退避期里，不是空过）；② 退避一过照样按交设备卡死重启；③ 重启后照常播
        //   负对照：修前（读数每拍清零）② 红「没重启」
        [SoloTest("--apple-audio-enqueue-stuck-backoff")]
        private static int CheckBackoff() => Run("2:600", "1");

        private static int Run(string enqStall, string externalStall)
        {
            if (!AppleHardwareDeviceDriver.IsSupported)   // 平台例外：苹果音频后端单测，只在 macOS 跑
            {
                Console.WriteLine("✗ 苹果音频交设备卡死自愈：本机没有可用的苹果音频后端");
                return 1;
            }

            Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_ENQ_STALL_AT", enqStall);   // 会话类首次用到前设好（钩子是静态只读字段）
            if (externalStall != null) Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_STALL_AT", externalStall);
            var log = new StringWriter(); TextWriter err = Console.Error;
            Console.SetError(TextWriter.Synchronized(log));

            int bad = 0;
            void Row(string name, string expect, string actual, bool ok)
            {
                bad += ok ? 0 : 1;
                Console.WriteLine($"{(ok ? "✓" : "✗")} 苹果音频交设备卡死自愈 {name}：{expect} → {actual}");
            }
            bool WaitLog(string s, int ms) { var sw = Stopwatch.StartNew(); while (sw.ElapsedMilliseconds < ms) { if (log.ToString().Contains(s)) return true; Thread.Sleep(20); } return log.ToString().Contains(s); }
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

            for (int i = 0; i < 40; i++) Feed();

            // 全程供数：没播的不到 3 秒就补，队列不跑空。原先只有开头 4 秒，满载时读数前就播完了，读到的 0 帧是没东西可播（11-30 满载门禁；
            //   人为在重启与读数之间睡 5 秒必现「0 帧（10003 ms）」）。也不能跑空后再补：空转过的队列续播时一交就算播完（22 ms 记 96000 帧），没在播也会过
            bool feeding = true;
            var feeder = new Thread(() => { while (Volatile.Read(ref feeding)) { while ((ulong)queued * 4800 < session.GetPlayedSampleCount() + 144000) Feed(); Thread.Sleep(50); } }) { IsBackground = true };
            feeder.Start();

            bool hook = WaitLog("一次交设备卡", 10000);
            string hookLine = Line("一次交设备卡");
            Row("① 钩子到点生效", "10 秒内一行「交设备卡 600 ms」", hook ? hookLine : "没生效", hook && hookLine.Contains("卡 600 ms"));
            if (externalStall != null)
            {
                // 交设备卡死那行之前，日志里已有一行别的「兜底」重启（外部停队列 → 设备没回调）
                string all = log.ToString(); int at = all.IndexOf("一次交设备卡", StringComparison.Ordinal), heal = all.IndexOf("兜底", StringComparison.Ordinal);
                bool before = WaitLog("一次交设备卡", 10000) && heal >= 0 && heal < at;
                Row("①b 卡死之前已有一次别的兜底重启", "日志里「兜底」先于「交设备卡」", before ? Line("兜底") : "没有（卡死没落在退避期里，这一项测不到要测的）", before);
            }

            bool healed = WaitLog("一次交设备（AudioQueueEnqueueBuffer）卡了", 10000);
            string hl = Line("一次交设备（AudioQueueEnqueueBuffer）卡了");
            Row("② 看门狗按交设备卡死重启输出队列", "10 秒内、重新开播 rc=0", healed ? hl : "没重启", healed && hl.Contains("重新开播 rc=0"));

            ulong p0 = session.GetPlayedSampleCount(), played = 0;
            var sw3 = Stopwatch.StartNew();
            while ((played = session.GetPlayedSampleCount() - p0) < 24000 && sw3.ElapsedMilliseconds < 10000) Thread.Sleep(20);
            Row("③ 重启后设备照常播", "10 秒内播完涨到 ≥ 24000 帧", $"{played} 帧（{sw3.ElapsedMilliseconds} ms）", played >= 24000);

            Volatile.Write(ref feeding, false); feeder.Join(2000);
            session.Dispose(); driver.Dispose();
            Console.SetError(err);
            if (bad != 0)   // 红时整段「[声]」日志打出来：先后（别的兜底先重启了没有、退避、卡死读数）一眼看清，不靠猜（12-11 门禁满载红只留了 ① 一行）
            {
                foreach (string l in log.ToString().Split('\n')) if (l.Contains("[声]")) Console.WriteLine("  | " + l.Trim());
            }
            return bad == 0 ? 0 : 1;
        }
    }
}
