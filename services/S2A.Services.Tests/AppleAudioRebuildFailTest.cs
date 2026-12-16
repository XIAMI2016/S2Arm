// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Ryujinx.Audio.Backends.Apple;   // 平台例外：苹果音频后端单测（真 AudioQueue），只在 macOS 跑
using Ryujinx.Audio.Backends.Common;
using Ryujinx.Audio.Common;
using Ryujinx.Audio.Integration;
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Threading;

namespace S2A.Services.Tests
{
    // D-YWK3 iPad 一款大型开放世界游戏 SIGSEGV（DynamicRingBuffer.Read → Memmove 写野地址 0xed1c7）：回前台时媒体服务重置，重建输出队列——旧队列连同缓冲已释放，
    //   新队列建不起来（rc=561210739），槽仍指旧缓冲；无设备播放照样经泵往槽里写，读释放掉的缓冲头取数据地址，写到野地址。
    //   真声卡（本机 AudioQueue），测试钩子 S2A_AUDIO_TEST_RESET_AT=1（开播后第 1 秒投递媒体服务重置）+ S2A_AUDIO_TEST_REBUILD_FAIL=1（第 1 次重建在释放旧队列后按新建失败处理）。
    //   期望按语义手算：
    // ① 两个钩子到点生效（「模拟媒体服务重置」「第 1 次重建队列按失败处理」各一行）
    // ② 重建失败后，32 个槽全部指向本会话的备用缓冲（第 i 个 = 备用区起点 + i × 缓冲头大小）——根因本身，不靠崩不崩判
    //   负控：撤掉 S2AUseSpareBuffers 的调用，② 一个都不在备用区（还是旧队列释放掉的地址）
    //   （不按「不等于旧地址」判：旧缓冲释放后分配器会把同一块内存再发给备用区或新队列，地址相同不说明还指着旧缓冲）
    // ③ 队列建不起来期间照样按采样率交还：失败后 1 秒播完 38400–57600 帧（48000 × 0.8–1.2；排着 8 秒声音，不缺数据）
    // ④ 之后重试重建成功（无设备播放里每 2 秒试一次）：10 秒内一行「新建队列 rc=0」
    // ⑤ 重建成功后槽全换成新队列的缓冲（不是备用缓冲、不空），并照常播：播完涨到 ≥ 24000 帧（10 秒卡死上限）
    static class AppleAudioRebuildFailTest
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

        [SoloTest("--apple-audio-rebuild-fail")]
        private static int Check()
        {
            if (!AppleHardwareDeviceDriver.IsSupported)   // 平台例外：苹果音频后端单测，只在 macOS 跑
            {
                Console.WriteLine("✗ 苹果音频重建失败：本机没有可用的苹果音频后端");
                return 1;
            }

            Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_RESET_AT", "1");   // 会话类首次用到前设好（钩子是静态只读字段）
            Environment.SetEnvironmentVariable("S2A_AUDIO_TEST_REBUILD_FAIL", "1");
            var log = new StringWriter(); TextWriter err = Console.Error;
            Console.SetError(TextWriter.Synchronized(log));

            int bad = 0;
            void Row(string name, string expect, string actual, bool ok)
            {
                bad += ok ? 0 : 1;
                Console.WriteLine($"{(ok ? "✓" : "✗")} 苹果音频重建失败 {name}：{expect} → {actual}");
            }
            bool WaitLog(string s, int ms) { var sw = Stopwatch.StartNew(); while (sw.ElapsedMilliseconds < ms) { if (log.ToString().Contains(s)) return true; Thread.Sleep(10); } return log.ToString().Contains(s); }
            string Line(string s) { foreach (string l in log.ToString().Split('\n')) if (l.Contains(s)) return l.Trim(); return "—"; }

            var reader = new ToneReader();
            var driver = new AppleHardwareDeviceDriver();   // 平台例外：苹果音频后端单测（真 AudioQueue），只在 macOS 跑
            IHardwareDeviceSession session = driver.OpenDeviceSession(IHardwareDeviceDriver.Direction.Output, null, SampleFormat.PcmInt16, 48000, 2);
            FieldInfo slotsField = session.GetType().GetField("_audioQueueBuffers", BindingFlags.NonPublic | BindingFlags.Instance)
                ?? throw new InvalidOperationException("找不到 AppleHardwareDeviceSession._audioQueueBuffers");   // 平台例外：苹果音频后端单测，只在 macOS 跑
            nint[] Slots() => (nint[])((nint[])slotsField.GetValue(session)).Clone();
            FieldInfo spareField = session.GetType().GetField("_spareBuffers", BindingFlags.NonPublic | BindingFlags.Instance)
                ?? throw new InvalidOperationException("找不到 AppleHardwareDeviceSession._spareBuffers");   // 平台例外：苹果音频后端单测，只在 macOS 跑
            // AudioQueueBuffer 头按字段手算：uint 容量(0) + 对齐(4) + nint 数据(8) + uint 字节数(16) + 对齐 + nint 用户(24) + uint 包描述容量(32) + 对齐 + nint 包描述(40) + uint 包数(48) + 尾对齐 = 56
            const int head = 56;
            var old = new HashSet<nint>(Slots());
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

            bool reset = WaitLog("模拟媒体服务重置", 3000), failed = WaitLog("第 1 次重建队列按失败处理", 2000);
            Row("① 钩子到点生效", "「模拟媒体服务重置」「第 1 次重建队列按失败处理」各一行", $"{(reset ? "重置 有" : "重置 无")}、{(failed ? "重建失败 有" : "重建失败 无")}", reset && failed);

            WaitLog("新建队列 rc=561210739", 1000);
            var sinceFail = Stopwatch.StartNew();
            nint[] dead = Slots();
            nint spare = (nint)spareField.GetValue(session);
            int onSpare = 0;
            for (int i = 0; i < dead.Length; i++) onSpare += spare != 0 && dead[i] == spare + i * head ? 1 : 0;
            Row("② 重建失败后槽全指备用缓冲", $"32 个槽第 i 个 = 备用区 + i × {head}（重置前 {old.Count} 个旧地址）", $"{onSpare} 个在备用区（备用区 {(spare == 0 ? "没分配" : "已分配")}）", old.Count == 32 && dead.Length == 32 && onSpare == 32);

            while (sinceFail.ElapsedMilliseconds < 200) Thread.Sleep(5);
            ulong p0 = session.GetPlayedSampleCount();
            long t0 = sinceFail.ElapsedMilliseconds;
            while (sinceFail.ElapsedMilliseconds < t0 + 1000) Thread.Sleep(5);
            ulong during = session.GetPlayedSampleCount() - p0;
            Row("③ 队列建不起来期间按采样率交还", "1 秒播完 38400–57600 帧", $"{during} 帧", during >= 38400 && during <= 57600);

            bool rebuilt = WaitLog("新建队列 rc=0", 10000);
            Row("④ 重试重建成功", "10 秒内一行「新建队列 rc=0」", rebuilt ? Line("新建队列 rc=0") : "没重建成", rebuilt);

            var deadSet = new HashSet<nint>(dead);
            int reused = 0;
            foreach (nint p in Slots()) reused += deadSet.Contains(p) || p == 0 ? 1 : 0;
            ulong p1 = session.GetPlayedSampleCount(), after = 0;
            var sw5 = Stopwatch.StartNew();
            while ((after = session.GetPlayedSampleCount() - p1) < 24000 && sw5.ElapsedMilliseconds < 10000) Thread.Sleep(20);
            Row("⑤ 重建成功后换成新缓冲并照常播", "槽指备用缓冲 / 空 0 个；10 秒内播完涨到 ≥ 24000 帧", $"{reused} 个；{after} 帧（{sw5.ElapsedMilliseconds} ms）", reused == 0 && after >= 24000);

            Volatile.Write(ref feeding, false); feeder.Join(2000);
            session.Dispose(); driver.Dispose();
            Console.SetError(err);
            if (bad != 0)
            {
                Console.WriteLine(log.ToString());
            }

            return bad == 0 ? 0 : 1;
        }
    }
}
