using Ryujinx.Common.Logging;
using Ryujinx.Horizon.Common;
using Ryujinx.Horizon.Sdk.Sf;
using Ryujinx.Horizon.Sdk.Sf.Hipc;
using System;
using System.Buffers.Binary;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;

namespace Ryujinx.Horizon.Sdk.Codec.Detail
{
    // S2Arm：解码走 libopus（Xiph 参考实现，静态链进宿主，services/opus：libopus + C 垫片 s2a_opus.c），不用 Concentus 托管实现：
    // Concentus 每包托管分配 18–100 KB（单测：48 kHz 立体声 20 ms 25.9 KB、5.1 声道 101.6 KB；怪猎村子 22.7 KB / 包、200 秒 6736 包 149 MB；
    // 暗黑3 稳态每秒 40 多包），iOS NativeAOT 的 gen0 / gen1 回收是阻塞式的。
    // 解码在 C 侧完成，输入输出直接是游戏缓冲（Span 钉住传指针），每包零托管分配。
    unsafe partial class HardwareOpusDecoder : IHardwareOpusDecoder, IDisposable
    {
        private const string Lib = "s2a_opus";

        // libopus 错误码（opus_defines.h）
        private const int OpusBadArg = -1;
        private const int OpusBufferTooSmall = -2;
        private const int OpusInvalidPacket = -4;

        [LibraryImport(Lib)] private static partial nint s2a_opus_open(int rate, int channels, int streams, int coupled, byte* mapping, int* err);
        [LibraryImport(Lib)] private static partial int s2a_opus_decode(nint h, byte* data, int len, short* pcm, int frameSize);
        [LibraryImport(Lib)] private static partial void s2a_opus_reset(nint h);
        [LibraryImport(Lib)] private static partial void s2a_opus_close(nint h);
        [LibraryImport(Lib)] private static partial int s2a_opus_packet_samples(byte* data, int len, int rate);

        [StructLayout(LayoutKind.Sequential)]
        private struct OpusPacketHeader
        {
            public uint Length;
            public uint FinalRange;

            public static OpusPacketHeader FromSpan(ReadOnlySpan<byte> data)
            {
                return new()
                {
                    Length = BinaryPrimitives.ReadUInt32BigEndian(data),
                    FinalRange = BinaryPrimitives.ReadUInt32BigEndian(data[sizeof(uint)..]),
                };
            }
        }

        // 单流（mapping 为空）/ 多流解码器，句柄归 libopus（垫片里统一成一个句柄）
        private sealed class NativeDecoder : IDisposable
        {
            private nint _handle;

            public int SampleRate { get; }
            public int ChannelsCount { get; }
            public string Layout { get; }   // 诊断用：单流 / 多流 流数+双声道流数

            public NativeDecoder(int sampleRate, int channelsCount, int streams, int coupledStreams, byte[] mapping)
            {
                int err;

                fixed (byte* m = mapping)
                {
                    _handle = s2a_opus_open(sampleRate, channelsCount, streams, coupledStreams, m, &err);
                }

                if (_handle == 0)
                {
                    throw new ArgumentException($"libopus: decoder create failed ({err}): {sampleRate} Hz, {channelsCount} ch, {streams} streams, {coupledStreams} coupled");
                }

                SampleRate = sampleRate;
                ChannelsCount = channelsCount;
                Layout = mapping == null ? "单流" : $"多流 {streams} 流（双声道 {coupledStreams}）";
            }

            // 返回每声道解出的样本数，或 libopus 负错误码
            public int Decode(ReadOnlySpan<byte> inData, Span<short> outPcm, int frameSize)
            {
                fixed (byte* src = inData)
                fixed (short* dst = outPcm)
                {
                    return s2a_opus_decode(_handle, src, inData.Length, dst, frameSize);
                }
            }

            public void ResetState() => s2a_opus_reset(_handle);

            public void Dispose()
            {
                s2a_opus_close(_handle);
                _handle = 0;
            }
        }

        private readonly NativeDecoder _decoder;
        private int _workBufferHandle;

        private HardwareOpusDecoder(int workBufferHandle)
        {
            _workBufferHandle = workBufferHandle;
        }

        // S2Arm：同时存活的解码器上限（0100A00019DE0000 存档后 Break 2010-0011）。游戏 SDK 的 hwopus 客户端只给 16 个解码器对象留了位置，
        //   开第 17 个时客户端建代理失败（ResultSfCmifProxyAllocationFailed）直接中止；真机服务端在这之前就回 0x3026F，SDK 转成「资源不足」交给游戏、游戏自己退让。
        //   真机实测这款同时最多开 16 个、开关成对（11-10 诊断包 632b71271）。单流 / 多流 / Ex 各入口共用这一个名额池。
        internal const int MaxLive = 16;
        private static int s_live;
        private bool _reserved;

        internal static int LiveCount => Volatile.Read(ref s_live);

        internal static bool TryReserve()
        {
            if (Interlocked.Increment(ref s_live) <= MaxLive)
            {
                return true;
            }

            Interlocked.Decrement(ref s_live);
            Logger.Info?.Print(LogClass.ServiceAudio, $"[S2A hwopus] 同时存活的解码器已到上限 {MaxLive}，这次回「资源不足」（0x3026F），游戏自己退让");

            return false;
        }

        // 名额由 TryReserve 先占好：构造成功后挂到这个解码器上（Dispose 时还），构造失败由调用方 ReleaseReservation 还回去
        internal HardwareOpusDecoder MarkReserved()
        {
            _reserved = true;

            return this;
        }

        internal static void ReleaseReservation() => Interlocked.Decrement(ref s_live);

        public HardwareOpusDecoder(int sampleRate, int channelsCount, int workBufferHandle) : this(workBufferHandle)
        {
            _decoder = new NativeDecoder(sampleRate, channelsCount, 0, 0, null);
        }

        public HardwareOpusDecoder(int sampleRate, int channelsCount, int streams, int coupledStreams, byte[] mapping, int workBufferHandle) : this(workBufferHandle)
        {
            _decoder = new NativeDecoder(sampleRate, channelsCount, streams, coupledStreams, mapping);
        }

        // hwacod（Switch 2 硬件音频编解码会话，HardwareAudioCodec.cs）的实例借这里的 libopus 解码：实例数由管理会话定，不占 MaxLive 名额，没有工作缓冲句柄
        internal static HardwareOpusDecoder CreateForAudioCodec(int sampleRate, int channelsCount, int streams, int coupledStreams, byte[] mapping)
        {
            return mapping == null
                ? new HardwareOpusDecoder(sampleRate, channelsCount, workBufferHandle: 0)
                : new HardwareOpusDecoder(sampleRate, channelsCount, streams, coupledStreams, mapping, workBufferHandle: 0);
        }

        // 调用方已核过包头长度（input = 8 字节包头 + 包）。坏包先在这里如实回错：DecodeInterleaved 取样本数失败时回 Success、0 样本（上游原样，旧 hwopus 入口仍是）
        internal Result DecodeForAudioCodec(ReadOnlySpan<byte> input, Span<byte> output, bool reset, out int outSamples)
        {
            outSamples = 0;
            ReadOnlySpan<byte> packet = input.Slice(8, (int)BinaryPrimitives.ReadUInt32BigEndian(input));
            Result result = GetPacketNumSamples(_decoder, out int numSamples, packet);

            if (result.IsFailure)
            {
                LogBadPacket(_decoder, result, packet, input.Length, numSamples, "hwacod 坏包 2111-0036");
            }

            return result.IsFailure ? result : DecodeInterleavedInternal(out _, out outSamples, out _, output, input, reset, withPerf: false);
        }

        [CmifCommand(0)]
        public Result DecodeInterleavedOld(
            out int outConsumed,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out _, output, input, reset: false, withPerf: false);
        }

        [CmifCommand(1)]
        public Result SetContext(ReadOnlySpan<byte> context)
        {
            Logger.Stub?.PrintStub(LogClass.ServiceAudio);

            return Result.Success;
        }

        [CmifCommand(2)] // 3.0.0+
        public Result DecodeInterleavedForMultiStreamOld(
            out int outConsumed,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out _, output, input, reset: false, withPerf: false);
        }

        [CmifCommand(3)] // 3.0.0+
        public Result SetContextForMultiStream(ReadOnlySpan<byte> arg0)
        {
            Logger.Stub?.PrintStub(LogClass.ServiceAudio);

            return Result.Success;
        }

        [CmifCommand(4)] // 4.0.0+
        public Result DecodeInterleavedWithPerfOld(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset: false, withPerf: true);
        }

        [CmifCommand(5)] // 4.0.0+
        public Result DecodeInterleavedForMultiStreamWithPerfOld(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset: false, withPerf: true);
        }

        [CmifCommand(6)] // 6.0.0+
        public Result DecodeInterleavedWithPerfAndResetOld(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input,
            bool reset)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset, withPerf: true);
        }

        [CmifCommand(7)] // 6.0.0+
        public Result DecodeInterleavedForMultiStreamWithPerfAndResetOld(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias)] ReadOnlySpan<byte> input,
            bool reset)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset, withPerf: true);
        }

        [CmifCommand(8)] // 7.0.0+
        public Result DecodeInterleaved(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] ReadOnlySpan<byte> input,
            bool reset)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset, withPerf: true);
        }

        [CmifCommand(9)] // 7.0.0+
        public Result DecodeInterleavedForMultiStream(
            out int outConsumed,
            out long timeTaken,
            out int outSamples,
            [Buffer(HipcBufferFlags.Out | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] Span<byte> output,
            [Buffer(HipcBufferFlags.In | HipcBufferFlags.MapAlias | HipcBufferFlags.MapTransferAllowsNonSecure)] ReadOnlySpan<byte> input,
            bool reset)
        {
            return DecodeInterleavedInternal(out outConsumed, out outSamples, out timeTaken, output, input, reset, withPerf: true);
        }

        private Result DecodeInterleavedInternal(
            out int outConsumed,
            out int outSamples,
            out long timeTaken,
            Span<byte> output,
            ReadOnlySpan<byte> input,
            bool reset,
            bool withPerf)
        {
            timeTaken = 0;

            Span<short> outPcmSpace = MemoryMarshal.Cast<byte, short>(output);
            Result result = DecodeInterleaved(_decoder, reset, input, outPcmSpace, output.Length, out outConsumed, out outSamples);

            if (result == CodecResult.OpusInvalidPacket)
            {
                NoteInvalidPacket(input, output.Length);
            }

            if (withPerf)
            {
                // This is the time the DSP took to process the request, TODO: fill this.
                timeTaken = 0;
            }

            return result;
        }

        // S2Arm：libopus 判坏包时游戏多半直接 abort（0x10A6F / 2111-0133，#3237 开局约 1 秒退出），诊断里只剩结果码。
        //   每局前 3 次把解码器参数和包头 + 前 16 字节原样写进日志，下一份诊断能直接看出是哪种包、哪里不对。
        private static int s_invalidNoted;

        private void NoteInvalidPacket(ReadOnlySpan<byte> input, int outputSize)
        {
            int n = Interlocked.Increment(ref s_invalidNoted);
            if (n > 3)
            {
                return;
            }

            int headerSize = Unsafe.SizeOf<OpusPacketHeader>();
            string len = input.Length >= headerSize ? OpusPacketHeader.FromSpan(input).Length.ToString() : "-";
            string head = Convert.ToHexString(input[..Math.Min(input.Length, headerSize + 16)]);
            Logger.Warning?.Print(LogClass.ServiceAudio,
                $"[S2A hwopus] libopus 判坏包（第 {n} 次）：{_decoder.SampleRate} Hz {_decoder.ChannelsCount} 声道，输入 {input.Length} 字节、包头长度 {len}、输出缓冲 {outputSize} 字节；开头 {head}");
        }

        private static Result GetPacketNumSamples(NativeDecoder decoder, out int numSamples, ReadOnlySpan<byte> packet)
        {
            int result;

            fixed (byte* p = packet)
            {
                result = s2a_opus_packet_samples(p, packet.Length, decoder.SampleRate);
            }

            numSamples = result;

            if (result == OpusInvalidPacket)
            {
                return CodecResult.OpusInvalidPacket;
            }
            else if (result == OpusBadArg)
            {
                return CodecResult.OpusBadArg;
            }

            return Result.Success;
        }

        // S2Arm：解码失败回给游戏的结果多半让游戏当场中止（D-RF77 / D-4NKD：0100A00019DE0000 1.0.141667 开局 2111-0133），
        //   手边没有那一版、复现不了时只能靠玩家诊断里这一行：包长、TOC 字节、前 32 字节、解码器参数。每进程只记前 4 次
        private static int s_badPacketLogs;

        private static void LogBadPacket(NativeDecoder decoder, Result result, ReadOnlySpan<byte> packet, int streamSize, int detail, string toGame)
        {
            if (Interlocked.Increment(ref s_badPacketLogs) > 4)
            {
                return;
            }

            string head = Convert.ToHexString(packet[..Math.Min(packet.Length, 32)]);
            string toc = packet.Length > 0 ? $"0x{packet[0]:X2}" : "无";

            Logger.Warning?.Print(LogClass.ServiceAudio, $"[S2A hwopus] 坏包 {2000 + result.Module}-{result.Description:D4}（libopus {detail}，回游戏 {toGame}）：包长 {packet.Length}、调用给的输入 {streamSize} 字节、TOC {toc}、" +
                $"解码器 {decoder.SampleRate} Hz {decoder.ChannelsCount} 声道 {decoder.Layout}、前 {Math.Min(packet.Length, 32)} 字节 {head}");
        }

        private static Result DecodeInterleaved(
            NativeDecoder decoder,
            bool reset,
            ReadOnlySpan<byte> input,
            Span<short> outPcmData,
            int outputSize,
            out int outConsumed,
            out int outSamples)
        {
            outConsumed = 0;
            outSamples = 0;

            int streamSize = input.Length;

            if (streamSize < Unsafe.SizeOf<OpusPacketHeader>())
            {
                return CodecResult.InvalidLength;
            }

            OpusPacketHeader header = OpusPacketHeader.FromSpan(input);
            int headerSize = Unsafe.SizeOf<OpusPacketHeader>();
            uint totalSize = header.Length + (uint)headerSize;

            if (totalSize > streamSize)
            {
                return CodecResult.InvalidLength;
            }

            ReadOnlySpan<byte> opusData = input.Slice(headerSize, (int)header.Length);

            Result result = GetPacketNumSamples(decoder, out int numSamples, opusData);

            if (result.IsFailure)
            {
                LogBadPacket(decoder, result, opusData, streamSize, numSamples, "成功、0 样本（上游原样）");
            }

            if (result.IsSuccess)
            {
                if ((uint)numSamples * (uint)decoder.ChannelsCount * sizeof(short) > outputSize)
                {
                    return CodecResult.InvalidLength;
                }

                if (reset)
                {
                    decoder.ResetState();
                }

                int decoded = decoder.Decode(opusData, outPcmData, numSamples);

                // 错误码对应同上游（Concentus 抛 OpusException 时的分支）
                if (decoded < 0)
                {
                    LogBadPacket(decoder, decoded switch
                    {
                        OpusBadArg => CodecResult.OpusBadArg,
                        OpusInvalidPacket => CodecResult.OpusInvalidPacket,
                        _ => CodecResult.InvalidLength,
                    }, opusData, streamSize, decoded, "这个结果");
                }

                switch (decoded)
                {
                    case OpusBufferTooSmall:
                        return CodecResult.InvalidLength;
                    case OpusBadArg:
                        return CodecResult.OpusBadArg;
                    case OpusInvalidPacket:
                        return CodecResult.OpusInvalidPacket;
                    case < 0:
                        return CodecResult.InvalidLength;
                }

                outSamples = decoded;
                outConsumed = (int)totalSize;
            }

            return Result.Success;
        }

        protected virtual void Dispose(bool disposing)
        {
            if (disposing)
            {
                if (_workBufferHandle != 0)
                {
                    HorizonStatic.Syscall.CloseHandle(_workBufferHandle);

                    _workBufferHandle = 0;
                }

                _decoder?.Dispose();

                if (_reserved)
                {
                    _reserved = false;
                    Interlocked.Decrement(ref s_live);
                }
            }
        }

        public void Dispose()
        {
            Dispose(disposing: true);
            GC.SuppressFinalize(this);
        }
    }
}
