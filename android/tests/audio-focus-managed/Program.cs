using System;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using Ryujinx.Audio.Common;
using S2A.Audio.AAudio;

static class Program
{
    [DllImport("s2arm_android")] private static extern void s2a_aaudio_set_output_allowed(int allowed);
    [DllImport("s2arm_android")] private static extern int test_emit_frame();
    static int Main(string[] args)
    {
        string path = args[0];
        IntPtr Resolve(string name, Assembly _, DllImportSearchPath? __) =>
            name == "s2arm_android" ? NativeLibrary.Load(path) : IntPtr.Zero;
        NativeLibrary.SetDllImportResolver(typeof(AAudioSink).Assembly, Resolve);
        NativeLibrary.SetDllImportResolver(typeof(Program).Assembly, Resolve);
        using var driver = new AAudioHardwareDeviceDriver();
        using var session = new AAudioHardwareDeviceSession(driver, null, SampleFormat.PcmInt16, 48000, 2);
        session.Start();
        var buffer = new AudioBuffer { DataPointer = 123, DataSize = 4, Data = new byte[] { 0x12, 0x34, 0x56, 0x78 } };
        session.QueueBuffer(buffer);
        var queued = session.PaceCounters;
        if (queued.AppendedFrames != 1 || queued.AppendedBuffers != 1 || queued.ReleasedBuffers != 0 || queued.Queued != 1 || queued.LastBufferFrames != 1 || queued.ShortFrames != 0)
            throw new Exception($"pace after queue: frames {queued.AppendedFrames} buffers {queued.AppendedBuffers} released {queued.ReleasedBuffers} queued {queued.Queued} last {queued.LastBufferFrames} short {queued.ShortFrames}");
        if (session.WasBufferFullyConsumed(buffer)) throw new Exception("buffer returned before consumption");
        s2a_aaudio_set_output_allowed(0);
        if (test_emit_frame() != 1) throw new Exception("focus-lost callback was not silent");
        if (!SpinWait.SpinUntil(() => session.WasBufferFullyConsumed(buffer), 3000))
            throw new Exception("focus-lost buffer was not returned by the managed session");
        if (session.GetPlayedSampleCount() != 1) throw new Exception("played frame count incorrect");
        var released = session.PaceCounters;
        if (released.ReleasedBuffers != 1 || released.Queued != 0 || released.AppendedFrames != 1)
            throw new Exception($"pace after release: released {released.ReleasedBuffers} queued {released.Queued} frames {released.AppendedFrames}");
        Console.WriteLine("AAudio focus loss: silent output, production managed session returned the buffer");

        // #2946 在途深度（IS2AOutputDepth）：深度 = 排队未入环 + 已入环未出环；丢积压后深度恰为保留量，之后照常随出环减少。
        //   期望手算：环 1000 ms × 48 kHz × 4 字节 = 192000 字节，按 2 的幂取整为 262144 字节 = 65536 帧。
        //   排两段各 65536 帧（共 131072），出 5 帧 → 深度 131067；保留 80000 → 丢 51067（未入环的有 65531，够丢）、深度 80000、已播 1 + 5 + 51067；再出 3 帧 → 79997。
        s2a_aaudio_set_output_allowed(1);
        const int big = 65536 * 4;
        var b1 = new AudioBuffer { DataPointer = 1001, DataSize = big, Data = new byte[big] };
        var b2 = new AudioBuffer { DataPointer = 1002, DataSize = big, Data = new byte[big] };
        session.QueueBuffer(b1); session.QueueBuffer(b2);
        for (int i = 0; i < 5; i++) if (test_emit_frame() < 0) throw new Exception("no callback");
        if (!SpinWait.SpinUntil(() => session.S2ABufferedFrames == 131067 && session.GetPlayedSampleCount() == 6, 3000))
            throw new Exception($"depth before drop {session.S2ABufferedFrames}, want 131067 (played {session.GetPlayedSampleCount()})");
        long dropped = session.S2ADropQueuedBeyond(80000);
        if (dropped != 51067) throw new Exception($"dropped {dropped}, want 51067");
        if (session.S2ABufferedFrames != 80000) throw new Exception($"depth after drop {session.S2ABufferedFrames}, want 80000");
        if (session.GetPlayedSampleCount() != 6 + 51067) throw new Exception($"played after drop {session.GetPlayedSampleCount()}, want 51073");
        for (int i = 0; i < 3; i++) test_emit_frame();
        if (!SpinWait.SpinUntil(() => session.S2ABufferedFrames == 79997, 3000))
            throw new Exception($"depth after 3 more frames {session.S2ABufferedFrames}, want 79997");
        Console.WriteLine("AAudio output depth: queued + in ring, exact after dropping a backlog");
        return 0;
    }
}
