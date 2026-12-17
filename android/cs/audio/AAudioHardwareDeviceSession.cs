using Ryujinx.Audio.Backends.Common;
using Ryujinx.Audio.Common;
using Ryujinx.Audio.Integration;
using Ryujinx.Audio.Renderer.Dsp;
using Ryujinx.Audio.Renderer.Dsp.Command;
using Ryujinx.Memory;
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

namespace S2A.Audio.AAudio
{
    // Queue accounting as in Ryujinx.Audio.Backends.Apple's session (S2Arm): queued buffers as
    // (identifier, sample count), only the head partly played, the update event set when one
    // finishes. The device side differs: AAudio pulls from a native ring in its real-time C
    // callback (native/aaudio_sink.c) and never waits for managed code. Samples go into the ring
    // as soon as they are queued, from the queueing thread or the feeder thread, which also
    // turns the frames the callback took into played samples. A GC pause of the feeder delays
    // that bookkeeping; playback continues from the ring.
    // The feeder sleeps until the callback reports that the head buffer finished (the frame
    // position it arms), like the Apple session's per-buffer hand-back: while paused or with
    // nothing queued it does not wake, except for an idle timeout.
    // Implements IS2AOutputDepth so AudioProcessor.S2ADepthWait maintains ~30 ms of headroom in
    // the ring instead of falling back to wall-clock pacing at near-zero depth (which causes
    // periodic zero-padding silence clicks on 4 ms FAST and 20 ms Bluetooth A2DP bursts).
    public sealed unsafe class AAudioHardwareDeviceSession : HardwareDeviceSessionOutputBase, IS2AOutputDepth
    {
        // More than everything a game keeps queued (witcher3: about 85 ms; the Apple pool takes 32 x 50 ms).
        private const int RingMilliseconds = 1000;
        // Safety nets only: wakeups normally come from the callback or from queueing.
        private const int ArmedTimeoutMilliseconds = 250;
        private const int IdleTimeoutMilliseconds = 1000;

        private static int s_nextSessionIndex;
        private readonly int _sessionIndex;
        private readonly AAudioHardwareDeviceDriver _driver;
        private readonly AudioSampleQueue _samples;
        private readonly int _bytesPerFrame;
        private readonly Lock _lock = new();   // ring writer, sink lifetime
        private nint _sink;

        private (ulong DriverIdentifier, ulong SampleCount)[] _queued = new (ulong, ulong)[16];
        private int _queuedHead;
        private int _queuedCount;
        private ulong _headPlayed;
        private readonly Lock _queueLock = new();

        private readonly Thread _feeder;
        private volatile bool _closing;
        private bool _armed;
        private long _wakeups;
        private ulong _framesAccounted;
        private ulong _playedSampleCount;
        private bool _started;
        private float _volume = 1f;
        private long _diagLastTick = Stopwatch.GetTimestamp();
        private ulong _diagLastOut;
        private ulong _diagLastPadded;
        private uint _diagLastXruns;
        private uint _diagLastReopens;
        private uint _diagMinInRing = uint.MaxValue;
        private uint _diagMaxInRing;
        private int _diagPeak;
        private int _diagMaxStep;
        private long _diagClips;
        private long _diagNonZero;
        private readonly int[] _diagPrevSamples = new int[8];

        public AAudioHardwareDeviceSession(AAudioHardwareDeviceDriver driver, IVirtualMemoryManager memoryManager,
            SampleFormat sampleFormat, uint sampleRate, uint channelCount)
            : base(memoryManager, sampleFormat, sampleRate, channelCount)
        {
            _sessionIndex = Interlocked.Increment(ref s_nextSessionIndex) - 1;
            _driver = driver;
            int format = sampleFormat switch
            {
                SampleFormat.PcmInt16 => AAudioSink.FormatI16,
                SampleFormat.PcmFloat => AAudioSink.FormatF32,
                _ => throw new ArgumentException($"Unsupported sample format {sampleFormat}"),
            };
            _bytesPerFrame = BackendHelper.GetSampleSize(sampleFormat) * (int)channelCount;
            _samples = new AudioSampleQueue((int)sampleRate * _bytesPerFrame);   // renderer output: at most 1 s

            nint sink;
            int result = AAudioSink.s2a_aaudio_open(format, (int)sampleRate, (int)channelCount, RingMilliseconds, &sink);
            if (result != 0)
            {
                throw new InvalidOperationException($"AAudio output stream could not be opened: {result}");
            }

            _sink = sink;
            _feeder = new Thread(FeedLoop) { IsBackground = true, Name = "S2A.AAudio" };
            _feeder.Start();
        }

        /// <summary>Times the feeder thread woke up (diagnostics).</summary>
        public long Wakeups => Interlocked.Read(ref _wakeups);

        public long S2ABufferedFrames
        {
            get
            {
                lock (_lock)
                {
                    if (!_started || _closing || _sink == 0)
                    {
                        return -1;
                    }

                    return (long)AAudioSink.s2a_aaudio_buffered_frames(_sink) + _samples.Length / _bytesPerFrame;
                }
            }
        }

        public long S2ADropQueuedBeyond(long keepFrames)
        {
            long droppedBytes = 0;
            lock (_lock)
            {
                if (!_started || _closing || _sink == 0)
                {
                    return 0;
                }

                long keep = Math.Max(0, keepFrames);
                long inRing = AAudioSink.s2a_aaudio_buffered_frames(_sink);
                long allowInQueueBytes = Math.Max(0, keep - inRing) * _bytesPerFrame;
                int excessBytes = (_samples.Length - (int)Math.Min(allowInQueueBytes, int.MaxValue)) / _bytesPerFrame * _bytesPerFrame;
                if (excessBytes <= 0)
                {
                    return 0;
                }

                Span<byte> discard = stackalloc byte[4096];
                int remaining = excessBytes;
                while (remaining > 0)
                {
                    int n = Math.Min(remaining, discard.Length) / _bytesPerFrame * _bytesPerFrame;
                    if (n == 0)
                    {
                        break;
                    }

                    int read = _samples.Read(discard[..n]);
                    if (read <= 0)
                    {
                        break;
                    }

                    droppedBytes += read;
                    remaining -= read;
                }
            }

            if (droppedBytes > 0)
            {
                ProcessPlayedSamples((ulong)droppedBytes);
            }

            return droppedBytes / _bytesPerFrame;
        }

        public AAudioSink.Stats GetStats()
        {
            AAudioSink.Stats stats = default;
            lock (_lock)
            {
                if (_sink != 0)
                {
                    AAudioSink.s2a_aaudio_stats(_sink, &stats);
                }
            }

            return stats;
        }

        private void FeedLoop()
        {
            while (!_closing)
            {
                // The sink outlives this thread (Dispose joins it before closing the sink).
                AAudioSink.s2a_aaudio_wait(_sink, _armed ? ArmedTimeoutMilliseconds : IdleTimeoutMilliseconds);
                Interlocked.Increment(ref _wakeups);
                if (_closing)
                {
                    return;
                }

                ulong played;
                AAudioSink.Stats stats;
                uint inRing;
                int peak = 0, maxStep = 0;
                long clips = 0, nonZero = 0;
                uint minRing = 0, maxRing = 0;
                bool logNow = false;
                long now = Stopwatch.GetTimestamp();

                lock (_lock)
                {
                    if (_sink == 0)
                    {
                        return;
                    }

                    AAudioSink.s2a_aaudio_service(_sink);
                    FeedLocked();
                    AAudioSink.s2a_aaudio_stats(_sink, &stats);
                    inRing = AAudioSink.s2a_aaudio_buffered_frames(_sink);
                    if (inRing < _diagMinInRing) _diagMinInRing = inRing;
                    if (inRing > _diagMaxInRing) _diagMaxInRing = inRing;
                    played = stats.FramesOut - _framesAccounted;
                    _framesAccounted = stats.FramesOut;

                    if (now - _diagLastTick >= 10 * Stopwatch.Frequency)
                    {
                        _diagLastTick = now;
                        logNow = true;
                        peak = _diagPeak;
                        maxStep = _diagMaxStep;
                        clips = _diagClips;
                        nonZero = _diagNonZero;
                        minRing = _diagMinInRing == uint.MaxValue ? inRing : _diagMinInRing;
                        maxRing = _diagMaxInRing;
                        _diagPeak = 0;
                        _diagMaxStep = 0;
                        _diagClips = 0;
                        _diagNonZero = 0;
                        _diagMinInRing = uint.MaxValue;
                        _diagMaxInRing = 0;
                    }
                }

                if (logNow)
                {
                    LogDiagWindow(in stats, minRing, maxRing, peak, clips, maxStep, nonZero);
                }

                if (played > 0)
                {
                    ProcessPlayedSamples(played * (ulong)_bytesPerFrame);
                }

                Arm();
            }
        }

        private void LogDiagWindow(in AAudioSink.Stats stats, uint minRing, uint maxRing, int peak, long clips, int maxStep, long nonZero)
        {
            ulong outDelta = stats.FramesOut - _diagLastOut;
            ulong padDelta = stats.FramesPadded - _diagLastPadded;
            uint xrunDelta = stats.Xruns - _diagLastXruns;
            uint reopenDelta = stats.Reopens - _diagLastReopens;
            _diagLastOut = stats.FramesOut;
            _diagLastPadded = stats.FramesPadded;
            _diagLastXruns = stats.Xruns;
            _diagLastReopens = stats.Reopens;

            if (outDelta == 0 && padDelta == 0 && xrunDelta == 0 && reopenDelta == 0 && nonZero == 0)
            {
                return;
            }

            long nanSamples = Interlocked.Exchange(ref DeviceSinkCommand.S2ANaNSamples, 0);
            long skipped = Interlocked.Exchange(ref AudioProcessor.S2ASkippedPeriods, 0);
            long catchUps = Interlocked.Exchange(ref AudioProcessor.S2ACatchUps, 0);
            long dropped = Interlocked.Exchange(ref AudioProcessor.S2ADroppedFrames, 0);
            long maxLateNs = Interlocked.Exchange(ref AudioProcessor.S2AMaxLateNs, 0);

            Console.Error.WriteLine(
                $"[声] AAudio #{_sessionIndex} 10秒({RequestedSampleRate}Hz/{RequestedChannelCount}ch/{RequestedSampleFormat} sharing={stats.Sharing} burst={stats.BurstFrames} buf={stats.BufferFrames})：" +
                $"出 {outDelta} 帧、补零 {padDelta} 帧、xrun {xrunDelta}、重开 {reopenDelta}、在途 [{minRing}..{maxRing}] 帧；" +
                $"峰值 {peak}、削波 {clips}、最大跳变 {maxStep}、非零 {nonZero}；" +
                $"渲染 NaN={nanSamples} 丢拍={skipped} 追拍={catchUps} 丢积压={dropped} 最晚={maxLateNs / 1e6:F1}ms");
        }

        // Ask the callback to wake this thread when the head buffer has played, or when the
        // ring has drained to half if queued samples are still waiting for room in it.
        private void Arm()
        {
            ulong at = ulong.MaxValue;
            lock (_queueLock)
            {
                if (_started && _queuedCount > 0)
                {
                    at = _framesAccounted + (_queued[_queuedHead].SampleCount - _headPlayed);
                }
            }

            lock (_lock)
            {
                if (_sink == 0)
                {
                    return;
                }

                if (_started && _samples.Length > 0)
                {
                    ulong ringFrames = (ulong)(RingMilliseconds * RequestedSampleRate / 1000);
                    ulong filled = AAudioSink.s2a_aaudio_buffered_frames(_sink);
                    at = Math.Min(at, _framesAccounted + (filled > ringFrames / 2 ? filled - ringFrames / 2 : 0));
                }

                _armed = at != ulong.MaxValue;
                AAudioSink.s2a_aaudio_notify_at(_sink, at);
            }
        }

        // The ring applies its volume when the callback reads (native/pcm_ring.c), so it is set before
        // every write: samples a game queues go out at the volume chosen when they were queued.
        // Game volume (S2Arm, per game, as on iOS): runtime/src/game_volume.c holds 0-100, set from
        // S2A_AUDIO_VOLUME at start and by S2A_AudioSetVolume from the in-game menu. 100 is a factor of
        // exactly 1, and the ring skips scaling at 1, so the output is unchanged when it was never set.
        private void ApplyVolumeLocked()
        {
            AAudioSink.s2a_aaudio_set_volume(_sink, Math.Clamp(_volume * _driver.Volume * GameVolume(), 0f, 1f));
        }

        private static bool _gameVolumeMissing;

        private static float GameVolume()
        {
            if (_gameVolumeMissing)
            {
                return 1f;
            }

            try
            {
                return Math.Clamp(AAudioSink.s2a_audio_volume(), 0, 100) / 100f;
            }
            catch (EntryPointNotFoundException)
            {
                _gameVolumeMissing = true;   // a host library without game_volume.c (the single library links it)
                return 1f;
            }
        }

        // Move queued samples into the ring while it has room (whole frames only).
        private void FeedLocked()
        {
            ApplyVolumeLocked();
            Span<byte> chunk = stackalloc byte[4096];
            while (true)
            {
                int room = (int)Math.Min(AAudioSink.s2a_aaudio_space(_sink), (uint)chunk.Length);
                int n = Math.Min(room, _samples.Length) / _bytesPerFrame * _bytesPerFrame;
                if (n == 0)
                {
                    return;
                }

                int read = _samples.Read(chunk[..n]);
                if (read <= 0)
                {
                    return;
                }

                uint beforeRing = AAudioSink.s2a_aaudio_buffered_frames(_sink);
                if (beforeRing < _diagMinInRing) _diagMinInRing = beforeRing;

                uint written;
                fixed (byte* p = chunk)
                {
                    written = AAudioSink.s2a_aaudio_write(_sink, p, (uint)read);
                }

                uint afterRing = AAudioSink.s2a_aaudio_buffered_frames(_sink);
                if (afterRing > _diagMaxInRing) _diagMaxInRing = afterRing;

                if (written > 0)
                {
                    InspectPcmLocked(chunk[..(int)written]);
                }
            }
        }

        private void InspectPcmLocked(ReadOnlySpan<byte> pcm)
        {
            int ch = Math.Clamp((int)RequestedChannelCount, 1, _diagPrevSamples.Length);
            if (RequestedSampleFormat == SampleFormat.PcmInt16)
            {
                ReadOnlySpan<short> samples = MemoryMarshal.Cast<byte, short>(pcm);
                int peak = _diagPeak;
                int maxStep = _diagMaxStep;
                long clips = _diagClips;
                long nonZero = _diagNonZero;
                int c = 0;

                for (int i = 0; i < samples.Length; i++)
                {
                    int v = samples[i];
                    if (v != 0) nonZero++;
                    int mag = v < 0 ? -v : v;
                    if (mag > peak) peak = mag;
                    if (v >= 32767 || v <= -32768) clips++;
                    int diff = v - _diagPrevSamples[c];
                    int adiff = diff < 0 ? -diff : diff;
                    if (adiff > maxStep) maxStep = adiff;
                    _diagPrevSamples[c] = v;
                    if (++c == ch) c = 0;
                }

                _diagPeak = peak;
                _diagMaxStep = maxStep;
                _diagClips = clips;
                _diagNonZero = nonZero;
            }
            else if (RequestedSampleFormat == SampleFormat.PcmFloat)
            {
                ReadOnlySpan<float> samples = MemoryMarshal.Cast<byte, float>(pcm);
                int peak = _diagPeak;
                int maxStep = _diagMaxStep;
                long clips = _diagClips;
                long nonZero = _diagNonZero;
                int c = 0;

                for (int i = 0; i < samples.Length; i++)
                {
                    float f = samples[i];
                    if (!float.IsFinite(f))
                    {
                        clips++;
                        continue;
                    }
                    if (f != 0f) nonZero++;
                    int v = (int)Math.Clamp(f * 32767f, -32768f, 32767f);
                    int mag = v < 0 ? -v : v;
                    if (mag > peak) peak = mag;
                    if (f >= 1.0f || f <= -1.0f) clips++;
                    int diff = v - _diagPrevSamples[c];
                    int adiff = diff < 0 ? -diff : diff;
                    if (adiff > maxStep) maxStep = adiff;
                    _diagPrevSamples[c] = v;
                    if (++c == ch) c = 0;
                }

                _diagPeak = peak;
                _diagMaxStep = maxStep;
                _diagClips = clips;
                _diagNonZero = nonZero;
            }
        }

        private void ProcessPlayedSamples(ulong bytesPlayed)
        {
            ulong remaining = GetSampleCount((int)Math.Min(bytesPlayed, int.MaxValue));
            bool needUpdate = false;

            lock (_queueLock)
            {
                while (remaining > 0 && _queuedCount > 0)
                {
                    ulong sampleCount = _queued[_queuedHead].SampleCount;
                    ulong take = Math.Min(sampleCount - _headPlayed, remaining);

                    _headPlayed += take;
                    remaining -= take;

                    if (_headPlayed == sampleCount)
                    {
                        _queuedHead = (_queuedHead + 1) % _queued.Length;
                        _queuedCount--;
                        _headPlayed = 0;
                        needUpdate = true;
                    }

                    Interlocked.Add(ref _playedSampleCount, take);
                }
            }

            if (needUpdate)
            {
                _driver.GetUpdateRequiredEvent().Set();
            }
        }

        public override void QueueBuffer(AudioBuffer buffer)
        {
            // Register before the samples become visible to the feeder: once they are in _samples another
            // thread can push them into the ring, and a played-bytes callback that finds no record would drop
            // that accounting and never release the buffer (same order as the Apple and OpenHarmony sessions).
            ulong sampleCount = GetSampleCount(buffer);
            bool wasEmpty;

            lock (_queueLock)
            {
                wasEmpty = _queuedCount == 0;
                if (_queuedCount == _queued.Length)
                {
                    var grown = new (ulong, ulong)[_queued.Length * 2];
                    for (int i = 0; i < _queuedCount; i++)
                    {
                        grown[i] = _queued[(_queuedHead + i) % _queued.Length];
                    }

                    _queued = grown;
                    _queuedHead = 0;
                }

                _queued[(_queuedHead + _queuedCount) % _queued.Length] = (buffer.DataPointer, sampleCount);
                _queuedCount++;
            }

            _samples.Enqueue(buffer);

            if (_started)
            {
                lock (_lock)
                {
                    if (_sink != 0)
                    {
                        FeedLocked();
                        if (wasEmpty)
                        {
                            AAudioSink.s2a_aaudio_wake(_sink);   // nothing was armed: let the feeder arm this buffer
                        }
                    }
                }
            }
        }

        public override void Start()
        {
            lock (_lock)
            {
                if (_started || _sink == 0)
                {
                    return;
                }

                _started = true;
                FeedLocked();
                AAudioSink.s2a_aaudio_start(_sink);
                AAudioSink.s2a_aaudio_wake(_sink);
            }
        }

        public override void Stop()
        {
            lock (_lock)
            {
                if (!_started)
                {
                    return;
                }

                _started = false;
                if (_sink != 0)
                {
                    AAudioSink.s2a_aaudio_pause(_sink);
                    AAudioSink.s2a_aaudio_notify_at(_sink, ulong.MaxValue);
                }
            }
        }

        public override ulong GetPlayedSampleCount() => Interlocked.Read(ref _playedSampleCount);
        public override float GetVolume() => _volume;
        public override void SetVolume(float volume) => _volume = volume;

        public override bool WasBufferFullyConsumed(AudioBuffer buffer)
        {
            lock (_queueLock)
            {
                return _queuedCount == 0 || _queued[_queuedHead].DriverIdentifier != buffer.DataPointer;
            }
        }

        public override void PrepareToClose() { }

        // The buffer goes back to the game (Stop / FlushBuffers / Dispose) possibly before it was played: keep what it held.
        public override void UnregisterBuffer(AudioBuffer buffer) => _samples.Release(buffer);

        // Both the driver and the audio system may dispose a session.
        public override void Dispose()
        {
            if (_closing)
            {
                return;
            }

            Stop();
            _closing = true;
            lock (_lock)
            {
                if (_sink != 0)
                {
                    AAudioSink.s2a_aaudio_wake(_sink);
                }
            }

            _feeder.Join();
            lock (_lock)
            {
                if (_sink != 0)
                {
                    AAudioSink.s2a_aaudio_close(_sink);
                    _sink = 0;
                }
            }

            _driver.Unregister(this);
        }
    }
}
