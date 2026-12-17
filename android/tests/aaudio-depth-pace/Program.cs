using System;
using System.Reflection;
using System.Runtime.InteropServices;
using Ryujinx.Audio;
using Ryujinx.Audio.Common;
using Ryujinx.Audio.Integration;
using Ryujinx.Audio.Renderer.Dsp;
using S2A.Audio.AAudio;

static class Program
{
    [DllImport("s2arm_android")] private static extern void test_set_burst(int burst);
    [DllImport("s2arm_android")] private static extern int test_pull(int frames);

    private sealed class VirtualClock : AudioProcessor.IS2AClock
    {
        private readonly int _burstFrames;
        private readonly long _burstPeriodNs;
        private long _nowNs;
        private long _nextPullNs;

        public VirtualClock(int burstFrames, long initialOffsetNs = 0)
        {
            _burstFrames = burstFrames;
            _burstPeriodNs = (long)burstFrames * 1_000_000_000L / 48000L;
            _nowNs = 1_000_000_000L;
            _nextPullNs = _nowNs + initialOffsetNs;
        }

        public long NowNs() => _nowNs;

        public void SleepUntilNs(long untilNs)
        {
            if (untilNs < _nowNs) return;
            while (_nextPullNs <= untilNs)
            {
                _nowNs = _nextPullNs;
                if (test_pull(_burstFrames) != 0) throw new Exception("test_pull failed");
                _nextPullNs += _burstPeriodNs;
            }
            _nowNs = untilNs;
        }

        public void AdvanceNs(long deltaNs) => SleepUntilNs(_nowNs + deltaNs);
    }

    private static void RunBurstScenario(string label, int burstFrames, long initialOffsetNs)
    {
        test_set_burst(burstFrames);
        using var driver = new AAudioHardwareDeviceDriver();
        using var processor = new AudioProcessor();

        // Start processor with inline DSP disabled? No, AudioProcessor.Start defaults to inline, which is what Android uses.
        var clock = new VirtualClock(burstFrames, initialOffsetNs);
        AudioProcessor.S2ATestClock = clock;
        try
        {
            processor.Start(driver);
            var dev = (HardwareDeviceImpl)processor.OutputDevices[0];

            // Simulate AAudio pre-fill on requestStart (2 bursts pulled immediately before steady playback).
            if (test_pull(burstFrames) != 0 || test_pull(burstFrames) != 0)
                throw new Exception($"{label}: prefill pull failed");

            // Retrieve underlying AAudioHardwareDeviceSession via reflection to inspect stats & IS2AOutputDepth.
            var sessionField = typeof(HardwareDeviceImpl).GetField("_session", BindingFlags.Instance | BindingFlags.NonPublic)
                ?? throw new Exception("HardwareDeviceImpl._session not found");
            var session = (AAudioHardwareDeviceSession)sessionField.GetValue(dev)!;

            short[] periodPcm = new short[Constants.TargetSampleCount * 2];
            for (int i = 0; i < periodPcm.Length; i++) periodPcm[i] = 1000;

            // Warmup 12 periods (60 ms) so S2ADepthWait fills the 30 ms ring headroom.
            for (int p = 0; p < 12; p++)
            {
                processor.Wait();
                dev.AppendBuffer(periodPcm, 2);
            }

            var statsBefore = session.GetStats();
            long minDepth = long.MaxValue;
            long maxDepth = long.MinValue;

            // Steady state: 100 periods (500 ms) with one 9 ms render stall at period 20
            // (well within the 30 ms depth headroom, so a depth-paced sink must have ZERO padding).
            for (int p = 0; p < 100; p++)
            {
                if (p == 20)
                {
                    clock.AdvanceNs(9_000_000);
                }
                processor.Wait();
                dev.AppendBuffer(periodPcm, 2);
                long d = dev.S2ABufferedFrames;
                if (d < minDepth) minDepth = d;
                if (d > maxDepth) maxDepth = d;
            }

            var statsAfter = session.GetStats();
            ulong padded = statsAfter.FramesPadded - statsBefore.FramesPadded;
            ulong played = statsAfter.FramesOut - statsBefore.FramesOut;

            Console.WriteLine($"[{label}] played={played} frames, padded={padded} frames, depth=[{minDepth}, {maxDepth}] frames");

            if (played < 20000)
                throw new Exception($"{label}: too few frames played ({played})");
            if (padded != 0)
                throw new Exception($"{label}: ring padded {padded} silent frames in steady state (expected 0)");
            if (minDepth < 240)
                throw new Exception($"{label}: ring headroom collapsed to {minDepth} frames (expected >= 240)");

            processor.Stop();
        }
        finally
        {
            AudioProcessor.S2ATestClock = null;
        }
    }

    static int Main(string[] args)
    {
        string path = args[0];
        IntPtr Resolve(string name, Assembly _, DllImportSearchPath? __) =>
            name == "s2arm_android" ? NativeLibrary.Load(path) : IntPtr.Zero;
        NativeLibrary.SetDllImportResolver(typeof(AAudioSink).Assembly, Resolve);
        NativeLibrary.SetDllImportResolver(typeof(Program).Assembly, Resolve);

        // 1. Bluetooth A2DP: 20 ms (960 frames) callback vs 5 ms (240 frames) renderer
        RunBurstScenario("A2DP-960", 960, initialOffsetNs: 17_000_000);
        // 2. Speaker Legacy FAST: 4 ms (192 frames) callback vs 5 ms (240 frames) renderer
        RunBurstScenario("FAST-192", 192, initialOffsetNs: 1_000_000);

        Console.WriteLine("AAudioDepthPace: PASS");
        return 0;
    }
}
