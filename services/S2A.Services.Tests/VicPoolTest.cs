using System;
using System.Reflection;

namespace S2A.Services.Tests
{
    public static partial class Program
    {
        // 视频合成缓冲池（Ryujinx.Graphics.Vic.Image.BufferPool<byte>）：上限原是 2048 × 2048 = 4194304 个元素，1080p 视频输出写出要 1920 × 1080 × 4 = 8294400 字节、
        //   转块线性要 1920 × 1152 × 4 = 8847360 字节（高按 16 个 GOB × 8 行 = 128 对齐），两块都超上限、每帧各新建一次（12-11 真机分段计：写出段每帧 17144880 B）。
        //   期望手算（按一帧租两块、用完还回去模拟 SurfaceWriter 一帧）：
        //   ① 预热一帧后再跑 10 帧：本线程分配 < 10 × 64 KB（反射调用自身的小分配另算）；修前每帧 ≥ 8294400 + 8847360 字节
        //   ② 上限还在：要 4096 × 4096 + 1 个元素的块，连租 3 次每次都新建（分配 ≥ 3 × 16777217 字节），用完不进池
        //   ③ 小块照旧复用：租 1000 → 还 → 再租 800，拿到的是同一个数组
        [SoloTest("--vic-pool")]
        private static int VicPoolTest()
        {
            int failed = 0;
            void Check(bool ok, string what) { Console.WriteLine($"{(ok ? "✓" : "✗")} {what}"); if (!ok) failed++; }
            Type t = typeof(Ryujinx.Graphics.Vic.VicDevice).Assembly.GetType("Ryujinx.Graphics.Vic.Image.BufferPool`1", true).MakeGenericType(typeof(byte));
            object pool = Activator.CreateInstance(t, true);
            MethodInfo rent = t.GetMethod("RentMinimum"), ret = t.GetMethod("Return");
            (int, byte[]) Rent(object p, int n) { object[] a = { n, null }; int i = (int)rent.Invoke(p, a); return (i, (byte[])a[1]); }
            void Frame() { var (i1, _) = Rent(pool, 8294400); var (i2, _) = Rent(pool, 8847360); ret.Invoke(pool, new object[] { i1 }); ret.Invoke(pool, new object[] { i2 }); }

            Frame();
            long a0 = GC.GetAllocatedBytesForCurrentThread();
            for (int f = 0; f < 10; f++) Frame();
            long perTen = GC.GetAllocatedBytesForCurrentThread() - a0;
            Check(perTen < 10 * 64 * 1024, $"① 1080p 写出两块（8294400 + 8847360 字节）预热后 10 帧本线程分配 {perTen} B（期望 < {10 * 64 * 1024}；修前 ≥ {10L * (8294400 + 8847360)}）");

            object big = Activator.CreateInstance(t, true);
            long b0 = GC.GetAllocatedBytesForCurrentThread(); int bigIdx = 0;
            for (int k = 0; k < 3; k++) { var (i, _) = Rent(big, 4096 * 4096 + 1); bigIdx |= i; if (i >= 0) ret.Invoke(big, new object[] { i }); }
            long bigBytes = GC.GetAllocatedBytesForCurrentThread() - b0;
            Check(bigBytes >= 3L * (4096 * 4096 + 1) && bigIdx == -1, $"② 超上限 4096×4096+1 连租 3 次分配 {bigBytes} B（期望 ≥ {3L * (4096 * 4096 + 1)}）、下标 {bigIdx}（期望 −1：不进池）");

            object small = Activator.CreateInstance(t, true);
            var (s1, arr1) = Rent(small, 1000); ret.Invoke(small, new object[] { s1 }); var (_, arr2) = Rent(small, 800);
            Check(ReferenceEquals(arr1, arr2), "③ 小块：租 1000 还回后再租 800，拿到同一个数组");
            Console.WriteLine(failed == 0 ? "✓ 视频合成缓冲池：全过" : $"✗ 视频合成缓冲池：{failed} 项不通");
            return failed == 0 ? 0 : 1;
        }
    }
}
