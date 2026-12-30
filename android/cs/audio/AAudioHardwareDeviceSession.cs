using Ryujinx.Audio.Backends.Common;
using Ryujinx.Audio.Common;
using Ryujinx.Audio.Integration;
using Ryujinx.Memory;
using System;
using System.Diagnostics;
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
    // PlaybackCredit (same constants as the Apple session): a buffer counts as played one device
    // pull before the callback has taken it, so a guest that refills only on release can queue the
    // next block before a 960-frame Bluetooth pull. Samples count only after they are in the ring.
    public sealed unsafe class AAudioHardwareDeviceSession : HardwareDeviceSessionOutputBase, IS2AOutputDepth
    {
        // More than everything a game keeps queued (witcher3: about 85 ms; the Apple pool takes 32 x 50 ms).
        private const int RingMilliseconds = 1000;
        // Safety nets only: wakeups normally come from the callback or from queueing.
        private const int ArmedTimeoutMilliseconds = 250;
        private const int IdleTimeoutMilliseconds = 1000;
        private const int CreditBurstGapMicroseconds = 2000;
        private const int CreditMaxLeadMilliseconds = 100;
        private const int CreditStallMilliseconds = 40;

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
        private long _fedFrames;   // frames put into the native ring (S2ABufferedFrames in-flight side)
        private ulong _handedSampleCount;   // frames the callback has taken; depth uses this, not the credit lead
        private readonly PlaybackCredit _credit;
        private long _submittedBytes;
        private bool _started;
        private float _volume = 1f;
        private static int _nextIndex;
        private readonly int _index = Interlocked.Increment(ref _nextIndex) - 1;
        private long _levelAt = Environment.TickCount64;
        private ulong _repOut, _repPad;
        private uint _repXruns;
        // Producer pace for the 10 s line: frames/buffers handed to QueueBuffer, buffers whose
        // samples the callback has taken, the low-water queued depth, and frames the ring refused.
        private long _appendedFrames, _appendedBuffers, _releasedBuffers, _shortFrames;
        private long _repAppendedFrames, _repAppendedBuffers, _repReleasedBuffers, _repShortFrames;
        private int _queuedNow, _minQueued = int.MaxValue, _lastBufferFrames;

        public AAudioHardwareDeviceSession(AAudioHardwareDeviceDriver driver, IVirtualMemoryManager memoryManager,
            SampleFormat sampleFormat, uint sampleRate, uint channelCount)
            : base(memoryManager, sampleFormat, sampleRate, channelCount)
        {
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
            _credit = new PlaybackCredit(_bytesPerFrame, (long)_bytesPerFrame * sampleRate,
                (long)_bytesPerFrame * sampleRate * CreditMaxLeadMilliseconds / 1000,
                Stopwatch.Frequency * CreditBurstGapMicroseconds / 1_000_000,
                Stopwatch.Frequency * CreditStallMilliseconds / 1000);
            _feeder = new Thread(FeedLoop) { IsBackground = true, Name = "S2A.AAudio" };
            _feeder.Start();
        }

        /// <summary>Times the feeder thread woke up (diagnostics).</summary>
        public long Wakeups => Interlocked.Read(ref _wakeups);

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

        // S2Arm (11-13 断音): what the renderer paces by (AudioProcessor.S2ADepthWait): queued in _samples
        // plus fed into the native ring and not yet credited as played. Without this the session reported
        // no depth and the renderer ran on the wall clock, dropping whole periods after a stall (audible
        // gaps under load, e.g. video-decode-heavy cutscenes). -1 while not playing (pre-roll / stopped):
        // the wall clock fills the prime floor then, as on the Apple session.
        public long S2ABufferedFrames
        {
            get
            {
                if (!_started || _closing || _sink == 0)
                {
                    return -1;
                }

                long queued = _samples.Length / _bytesPerFrame;
                // Credit releases buffers one pull early. Depth stays the frames the callback has not taken.
                long inFlight = Interlocked.Read(ref _fedFrames) - (long)Interlocked.Read(ref _handedSampleCount);

                return queued + Math.Max(0, inFlight);
            }
        }

        // S2Arm (#2505): a backlog queued while the output could not drain. Drop the oldest queued
        // (not yet fed) samples beyond the keep depth and credit them as played, so their buffers are
        // released in order; samples already in the ring stay (they are at most the ring's own depth and
        // the AAudio buffer plays them out in order). Returns frames dropped.
        public long S2ADropQueuedBeyond(long keepFrames)
        {
            if (!_started || _closing || _sink == 0)
            {
                return 0;
            }

            long excess = S2ABufferedFrames - keepFrames;
            if (excess <= 0)
            {
                return 0;
            }

            long dropBytes = Math.Min(excess * _bytesPerFrame, _samples.Length);
            dropBytes -= dropBytes % _bytesPerFrame;
            if (dropBytes <= 0)
            {
                return 0;
            }

            long dropped = _samples.Skip(dropBytes);
            if (dropped > 0)
            {
                // 丢掉的样本从排队里出去、又按已播记账：同时记成「已入环」，在途（入环 − 已播）不变，深度只少这一次。
                //   不记的话深度被减两遍（丢 51067 帧后深度 28933 而不是保留量 80000，单测 audio-focus-managed）。先加入环再记已播：读者最多短暂多看到一点深度，不会少看
                Interlocked.Add(ref _fedFrames, dropped / _bytesPerFrame);
                Interlocked.Add(ref _handedSampleCount, (ulong)(dropped / _bytesPerFrame));
                ProcessPlayedSamples((ulong)dropped);
            }

            return dropped / _bytesPerFrame;
        }

        private void FeedLoop()
        {
            while (!_closing)
            {
                // The sink outlives this thread (Dispose joins it before closing the sink).
                AAudioSink.s2a_aaudio_wait(_sink, WaitMilliseconds());
                Interlocked.Increment(ref _wakeups);
                if (_closing)
                {
                    return;
                }

                ulong played;
                lock (_lock)
                {
                    if (_sink == 0)
                    {
                        return;
                    }

                    AAudioSink.s2a_aaudio_service(_sink);
                    FeedLocked();
                    AAudioSink.Stats stats;
                    AAudioSink.s2a_aaudio_stats(_sink, &stats);
                    played = stats.FramesOut - _framesAccounted;
                    _framesAccounted = stats.FramesOut;
                    MaybeLogLevelsLocked(stats);
                }

                if (played > 0)
                {
                    Interlocked.Add(ref _handedSampleCount, played);
                    _credit.Returned((int)(played * (ulong)_bytesPerFrame), Stopwatch.GetTimestamp());
                }

                Credit();
                Arm();
            }
        }

        // 10 s window: frames_padded vs write-side peak/clip distinguishes ring underrun padding from
        // damaged PCM. take_levels resets the window; stats() does not, because this feeder
        // already reads stats for FramesOut on every wakeup.
        private void MaybeLogLevelsLocked(in AAudioSink.Stats stats)
        {
            long now = Environment.TickCount64;
            if (now - _levelAt < 10000)
            {
                return;
            }

            LogLevelsLocked(stats, now, "10 秒");
        }

        private void LogLevelsLocked(in AAudioSink.Stats stats, long now, string window)
        {
            ulong peak = 0, clip = 0, nan = 0;
            AAudioSink.s2a_aaudio_take_levels(_sink, &peak, &clip, &nan);
            ulong dout = stats.FramesOut - _repOut;
            ulong dpad = stats.FramesPadded - _repPad;
            uint dx = stats.Xruns >= _repXruns ? stats.Xruns - _repXruns : stats.Xruns;
            double padMs = RequestedSampleRate > 0 ? dpad * 1000.0 / RequestedSampleRate : 0;
            long rendererNan = Interlocked.Read(ref Ryujinx.Audio.Renderer.Dsp.Command.DeviceSinkCommand.S2ANaNSamples);
            long appF = Interlocked.Read(ref _appendedFrames), appB = Interlocked.Read(ref _appendedBuffers);
            long rel = Interlocked.Read(ref _releasedBuffers), sh = Interlocked.Read(ref _shortFrames);
            int minQ = Interlocked.Exchange(ref _minQueued, int.MaxValue);
            int nowQ = Volatile.Read(ref _queuedNow);
            if (minQ == int.MaxValue || nowQ < minQ) minQ = nowQ;
            int last = Volatile.Read(ref _lastBufferFrames);
            Console.Error.WriteLine(
                $"[声] 输出 #{_index} {window}：交设备 {dout} 帧、环形缓冲补零 {dpad} 帧（{padMs:F1} ms）、写入峰值 {peak}（int16 绝对值，s2a_aaudio_write）、写入削波 {clip} 样本、写入 NaN {nan}、渲染 NaN 累计 {rendererNan}、xruns {dx}、追加 {appF - _repAppendedFrames} 帧 / {appB - _repAppendedBuffers} 块、放回 {rel - _repReleasedBuffers} 块、最少在途 {minQ} 块、末块 {last} 帧、写入短少 {sh - _repShortFrames} 帧");
            _repOut = stats.FramesOut;
            _repPad = stats.FramesPadded;
            _repXruns = stats.Xruns;
            _repAppendedFrames = appF;
            _repAppendedBuffers = appB;
            _repReleasedBuffers = rel;
            _repShortFrames = sh;
            _levelAt = now;
        }

        /// <summary>Lifetime producer counters. The 10 s line prints the window deltas of the same counters.</summary>
        public (long AppendedFrames, long AppendedBuffers, long ReleasedBuffers, int Queued, int LastBufferFrames, long ShortFrames) PaceCounters =>
            (Interlocked.Read(ref _appendedFrames), Interlocked.Read(ref _appendedBuffers), Interlocked.Read(ref _releasedBuffers),
             Volatile.Read(ref _queuedNow), Volatile.Read(ref _lastBufferFrames), Interlocked.Read(ref _shortFrames));

        private void NoteQueued(int queued)
        {
            Volatile.Write(ref _queuedNow, queued);
            int seen = Volatile.Read(ref _minQueued);
            while (queued < seen)
            {
                int prev = Interlocked.CompareExchange(ref _minQueued, queued, seen);
                if (prev == seen) return;
                seen = prev;
            }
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
                    ulong filled = ringFrames - AAudioSink.s2a_aaudio_space(_sink) / (ulong)_bytesPerFrame;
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

                uint wrote;
                fixed (byte* p = chunk)
                {
                    wrote = AAudioSink.s2a_aaudio_write(_sink, p, (uint)read);
                }

                Interlocked.Add(ref _fedFrames, wrote / (uint)_bytesPerFrame);

                if (wrote < (uint)read && _bytesPerFrame > 0)
                {
                    Interlocked.Add(ref _shortFrames, (read - (int)wrote) / _bytesPerFrame);
                }

                if (wrote > 0)
                {
                    Interlocked.Add(ref _submittedBytes, wrote);
                }
            }
        }

        // Release what the play head now counts as played: handed back, or submitted and within one pull.
        private void Credit()
        {
            int bytes = _credit.Take(Interlocked.Read(ref _submittedBytes), Stopwatch.GetTimestamp());
            if (bytes > 0)
            {
                ProcessPlayedSamples((ulong)bytes);
            }
        }

        private int WaitMilliseconds()
        {
            if (!_armed)
            {
                return IdleTimeoutMilliseconds;
            }

            long rest;
            lock (_queueLock)
            {
                rest = _queuedCount == 0 ? -1 : (long)(_queued[_queuedHead].SampleCount - _headPlayed) * _bytesPerFrame;
            }

            if (rest < 0)
            {
                return ArmedTimeoutMilliseconds;
            }

            long ticks = _credit.TicksUntil(rest, Interlocked.Read(ref _submittedBytes), Stopwatch.GetTimestamp());
            if (ticks == long.MaxValue)
            {
                return ArmedTimeoutMilliseconds;
            }

            int ms = (int)((ticks * 1000 + Stopwatch.Frequency - 1) / Stopwatch.Frequency);
            if (ms < 1) ms = 1;
            return Math.Min(ms, ArmedTimeoutMilliseconds);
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
                        Interlocked.Increment(ref _releasedBuffers);
                        NoteQueued(_queuedCount);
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
                Interlocked.Add(ref _appendedFrames, (long)sampleCount);
                Interlocked.Increment(ref _appendedBuffers);
                Volatile.Write(ref _lastBufferFrames, sampleCount > int.MaxValue ? int.MaxValue : (int)sampleCount);
                NoteQueued(_queuedCount);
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

                Credit();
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
                    AAudioSink.Stats stats;
                    AAudioSink.s2a_aaudio_stats(_sink, &stats);
                    LogLevelsLocked(stats, Environment.TickCount64, "收局");
                    AAudioSink.s2a_aaudio_close(_sink);
                    _sink = 0;
                }
            }

            _driver.Unregister(this);
        }
    }
}
