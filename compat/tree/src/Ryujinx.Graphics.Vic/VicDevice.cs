using Ryujinx.Common.Memory;
using Ryujinx.Graphics.Device;
using Ryujinx.Graphics.Vic.Image;
using Ryujinx.Graphics.Vic.Types;
using System;
using System.Collections.Generic;

namespace Ryujinx.Graphics.Vic
{
    public class VicDevice : IDeviceState
    {
        private readonly DeviceMemoryManager _mm;
        private readonly ResourceManager _rm;
        private readonly DeviceState<VicRegisters> _state;

        public VicDevice(DeviceMemoryManager mm)
        {
            _mm = mm;
            _rm = new ResourceManager(mm, new BufferPool<Pixel>(), new BufferPool<byte>());
            _state = new DeviceState<VicRegisters>(new Dictionary<string, RwCallback>
            {
                { nameof(VicRegisters.Execute), new RwCallback(Execute, null) },
            });
        }

        public int Read(int offset) => _state.Read(offset);
        public void Write(int offset, int data) => _state.Write(offset, data);

        private void Execute(int data)
        {
            bool s2aOn = Ryujinx.Common.S2AThreadAlloc.On;   // S2A：放视频时这条线程的分配按段记（S2A_ALLOC_TRACE=1；12-11 真机每圈 1.56 MB）
            long s2a0 = s2aOn ? GC.GetAllocatedBytesForCurrentThread() : 0, s2aT = s2a0;
            void S2APart(string n) { if (!s2aOn) return; long t = GC.GetAllocatedBytesForCurrentThread(); Ryujinx.Common.S2AThreadAlloc.Part(n, t - s2aT); s2aT = t; }

            ConfigStruct config = ReadIndirect<ConfigStruct>(_state.State.SetConfigStructOffset);
            S2APart("视频合成·读配置");

            using Surface output = new(
                _rm.SurfacePool,
                config.OutputSurfaceConfig.OutSurfaceWidth + 1,
                config.OutputSurfaceConfig.OutSurfaceHeight + 1);

            Span<SlotStruct> slotStructSpan = config.SlotStruct.AsSpan();
            Span<Array8<PlaneOffsets>> setSurfacexSlotxSpan = _state.State.SetSurfacexSlotx.AsSpan();

            for (int i = 0; i < slotStructSpan.Length; i++)
            {
                ref SlotStruct slot = ref slotStructSpan[i];

                if (!slot.SlotConfig.SlotEnable)
                {
                    continue;
                }

                Span<PlaneOffsets> offsets = setSurfacexSlotxSpan[i].AsSpan();

                S2APart("视频合成·输出面");
                using Surface src = SurfaceReader.Read(_rm, ref slot.SlotConfig, ref slot.SlotSurfaceConfig, offsets);
                S2APart($"视频合成·读帧 {slot.SlotSurfaceConfig.SlotLumaWidth + 1}x{slot.SlotSurfaceConfig.SlotLumaHeight + 1}");

                int x1 = config.OutputConfig.TargetRectLeft;
                int y1 = config.OutputConfig.TargetRectTop;
                int x2 = config.OutputConfig.TargetRectRight + 1;
                int y2 = config.OutputConfig.TargetRectBottom + 1;

                int targetX = Math.Min(x1, x2);
                int targetY = Math.Min(y1, y2);
                int targetW = Math.Min(output.Width - targetX, Math.Abs(x2 - x1));
                int targetH = Math.Min(output.Height - targetY, Math.Abs(y2 - y1));

                Rectangle targetRect = new(targetX, targetY, targetW, targetH);

                Blender.BlendOne(output, src, ref slot, targetRect);
                S2APart("视频合成·混合");
            }

            S2APart("视频合成·输出面");
            SurfaceWriter.Write(_rm, output, ref config.OutputSurfaceConfig, ref _state.State.SetOutputSurface);
            S2APart($"视频合成·写出 {config.OutputSurfaceConfig.OutPixelFormat} {output.Width}x{output.Height}");
            if (s2aOn) Ryujinx.Common.S2AThreadAlloc.Part("视频合成·一帧", GC.GetAllocatedBytesForCurrentThread() - s2a0);
        }

        private T ReadIndirect<T>(uint offset) where T : unmanaged
        {
            return _mm.Read<T>((ulong)offset << 8);
        }
    }
}
