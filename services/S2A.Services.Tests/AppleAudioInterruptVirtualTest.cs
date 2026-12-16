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
    // D-J7ZC 巫师3 iPad 中止：iOS 音频中断期间系统停了输出队列、设备不交还，游戏约 1 秒收不到交还就自己关掉音频输出重开，
    //   巫师3 的重开路径没先销毁上一个 SystemEvent，OpenDefaultAudioOut 中止。修法：中断期间改走无设备播放，按采样率照常交还（AppleHardwareDeviceSession._virtual）。
    //   真声卡（本机 AudioQueue），测试钩子 S2A_AUDIO_TEST_NOTE_AT=1:2500：开播后第 1 秒投递 began、暂停队列（同系统停播），2.5 秒后投递 ended。期望按语义手算：
    // ① 钩子到点生效（一行「测试钩子…模拟中断…2500 ms 后投递 ended」）
    // ② 看门狗（每 250 ms 一拍）1 秒内见 began，改走无设备播放（一行「系统通知：中断开始 … 改走无设备播放」）
    // ③ 中断期间游戏照常收到交还、按采样率：钩子后 0.5–1.5 秒这 1 秒里播完 38400–57600 帧（48000 × 0.8–1.2；排着 8 秒声音，不缺数据）
    //   负控：撤掉进入无设备播放（watchdog 的 began 分支与兜底分支），③ 只剩在途收回的零头、远小于 38400
    // ④ ended 后 1 秒内回到设备：一行「系统通知：中断结束 … 结束无设备播放 … 重新开播 rc=0」
    // ⑤ 回到设备后照常播：之后播完涨到 ≥ 24000 帧（11-22 门禁偶发红：负载高时墙钟 1.5 秒里只播完 22479 帧；判的是「回到设备后在播」，
    //   按条件等播完帧数，10 秒为卡死上限，队列没播起来照样红）
    static class AppleAudioInterruptVirtualTest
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

        [SoloTest("--apple-audio-interrupt-virtual")]
        private static int Check() => Run("1:2500", null);

        // 钩子之前先出过一次别的兜底（12-11 门禁满载红：开播头一秒设备回调晚，「157 ms 没有回调」兜底先进无设备播放、616 ms 后试回设备，之后中断钩子才到；
        //   原先 ②④ 取日志里第一条「改走无设备播放」「结束无设备播放」，取到的是兜底那两行，产品行为是对的、单测判错）。确定性复现：开播后第 1 秒外部暂停队列
        //   （S2A_AUDIO_TEST_STALL_AT=1，只能靠「没回调」兜底接 → 无设备播放 → 约 0.6 秒后试回设备），第 2 秒才模拟中断。期望同上 ①–⑤，且只认钩子之后的日志；
        //   ①b 钩子之前确有一次别的兜底（证明这一项测到了要测的先后）。负对照：②④ 改回取全日志第一条，这一项红
        [SoloTest("--apple-audio-interrupt-virtual-after-stall")]
        private static int CheckAfterStall() => Run("2:2500", "1");

        private static int Run(string note, string externalStall)
        {
            if (!AppleHardwareDeviceDriver.IsSupported)   // 平台例外：苹果音频后端单测，只在 macOS 跑
            {
                Console.WriteLine("✗ 苹果音频中断无设备播放：本机没有可用的苹果音频后端");
                return 1;
            }

            Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_NOTE_AT", note);   // 会话类首次用到前设好（钩子是静态只读字段）
            if (externalStall != null) Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_STALL_AT", externalStall);
            var log = new StringWriter(); TextWriter err = Console.Error;
            Console.SetError(TextWriter.Synchronized(log));

            int bad = 0;
            void Row(string name, string expect, string actual, bool ok)
            {
                bad += ok ? 0 : 1;
                Console.WriteLine($"{(ok ? "✓" : "✗")} 苹果音频中断无设备播放 {name}：{expect} → {actual}");
            }
            // ②–⑤ 只认中断钩子那一行之后的日志：钩子之前设备可能因别的原因（满载回调晚）进出过一次无设备播放，那两行不是这次中断的
            int from = 0;
            string Tail() { string all = log.ToString(); return from < all.Length ? all.Substring(from) : ""; }
            bool WaitLog(string s, int ms) { var sw = Stopwatch.StartNew(); while (sw.ElapsedMilliseconds < ms) { if (Tail().Contains(s)) return true; Thread.Sleep(10); } return Tail().Contains(s); }
            string Line(string s) { foreach (string l in Tail().Split('\n')) if (l.Contains(s)) return l.Trim(); return "—"; }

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
            // 全程供数（同 --apple-audio-enqueue-stuck）：原先只排 8 秒，钩子之前多一段无设备播放（按采样率当作播完）时，⑤ 回到设备那会儿已经没东西可播（0 帧）
            bool feeding = true;
            var feeder = new Thread(() => { while (Volatile.Read(ref feeding)) { while ((ulong)queued * 4800 < session.GetPlayedSampleCount() + 384000) Feed(); Thread.Sleep(50); } }) { IsBackground = true };
            feeder.Start();

            bool hook = WaitLog("模拟中断", 4000);
            var sinceHook = Stopwatch.StartNew();
            string hookLine = Line("模拟中断");
            Row("① 钩子到点生效", "4 秒内一行「模拟中断…2500 ms 后投递 ended」", hook ? hookLine : "没生效", hook && hookLine.Contains("2500 ms 后投递 ended"));
            { string all = log.ToString(); int at = all.IndexOf("模拟中断", StringComparison.Ordinal); if (at >= 0) from = at; }
            if (externalStall != null)
            {
                string before = log.ToString().Substring(0, from);
                bool stalled = before.Contains("兜底：设备") && before.Contains("改走无设备播放");
                Row("①b 钩子之前已有一次别的兜底", "钩子之前一行「兜底：设备…没有回调…改走无设备播放」", stalled ? "有" : "没有（没测到要测的先后）", stalled);
            }

            bool virt = WaitLog("改走无设备播放", 1000);
            string vl = Line("改走无设备播放");
            Row("② 见 began 改走无设备播放", "1 秒内、因「系统通知：中断开始」", virt ? vl : "没改", virt && vl.Contains("系统通知：中断开始"));

            while (sinceHook.ElapsedMilliseconds < 500) Thread.Sleep(5);
            ulong p0 = session.GetPlayedSampleCount();
            long t0 = sinceHook.ElapsedMilliseconds;
            while (sinceHook.ElapsedMilliseconds < t0 + 1000) Thread.Sleep(5);
            ulong during = session.GetPlayedSampleCount() - p0;
            Row("③ 中断期间按采样率交还", "1 秒播完 38400–57600 帧", $"{during} 帧", during >= 38400 && during <= 57600);

            bool back = WaitLog("结束无设备播放", 3000);
            string bl = Line("结束无设备播放");
            Row("④ ended 后回到设备", "一行「系统通知：中断结束…结束无设备播放…重新开播 rc=0」", back ? bl : "没回", back && bl.Contains("系统通知：中断结束") && bl.Contains("重新开播 rc=0"));

            ulong p1 = session.GetPlayedSampleCount(), after = 0;
            var sw5 = Stopwatch.StartNew();
            while ((after = session.GetPlayedSampleCount() - p1) < 24000 && sw5.ElapsedMilliseconds < 10000) Thread.Sleep(20);
            Row("⑤ 回到设备后照常播", "10 秒内播完涨到 ≥ 24000 帧", $"{after} 帧（{sw5.ElapsedMilliseconds} ms）", after >= 24000);

            Volatile.Write(ref feeding, false); feeder.Join(2000);
            session.Dispose(); driver.Dispose();
            Console.SetError(err);
            if (bad != 0)   // 红时整段「[声]」日志打出来，先后一眼看清（12-11 门禁满载红只留了取错的那两行）
            {
                foreach (string l in log.ToString().Split('\n')) if (l.Contains("[声]")) Console.WriteLine("  | " + l.Trim());
            }
            return bad == 0 ? 0 : 1;
        }
    }
}
