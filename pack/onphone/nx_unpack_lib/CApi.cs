// nx_unpack 的进程内 C 入口（App 内出包实验，pack/onphone）：参数与命令行完全相同（不含程序名），返回值 = 命令行退出码。
//   out_path / err_path：本次调用的标准输出 / 标准错误写进这两个文件（覆盖写；两者同路径 = 合进一个文件；NULL = 照旧写进程的 Console）。
//   不能靠调用方 dup2 1 / 2 号描述符收输出：.NET 第一次用 Console 时就把 1 / 2 号 dup 了一份留着，之后调用方怎么换描述符它都写老地方。
//   一个进程里会被调很多次（每个原件 --inspect 一次、再完整解包一次）：入口先把各静态集合清空，免得上一次的索引 / 降级记录串到这一次。
//   不可并发调用（静态状态是进程级的）。
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

static partial class P {
    [UnmanagedCallersOnly(EntryPoint = "s2a_nx_unpack_main")]
    static unsafe int CMain(int argc, byte** argv, byte* outPath, byte* errPath) {
        var a = new string[argc];
        for (int i = 0; i < argc; i++) a[i] = Marshal.PtrToStringUTF8((IntPtr)argv[i]);
        string op = outPath == null ? null : Marshal.PtrToStringUTF8((IntPtr)outPath);
        string ep = errPath == null ? null : Marshal.PtrToStringUTF8((IntPtr)errPath);
        LenientIds.Clear(); ResetForRetry(); TitleKeyFrom.Clear();
        Ks = null; Stage = "建索引"; OutDir = null; StageIds = Array.Empty<string>();
        TextWriter so = Console.Out, se = Console.Error, o = null, e = null;
        try {
            if (op != null) { o = new StreamWriter(op, false, new UTF8Encoding(false)) { AutoFlush = true }; Console.SetOut(o); }
            if (ep != null) { e = ep == op ? o : new StreamWriter(ep, false, new UTF8Encoding(false)) { AutoFlush = true }; Console.SetError(e); }
            return Main(a);
        } finally {
            Console.Out.Flush(); Console.Error.Flush();
            Console.SetOut(so); Console.SetError(se);
            if (e != null && e != o) e.Dispose();
            o?.Dispose();
        }
    }

    // 段间归还内存（手机出包每段结束调，pack/onphone/inproc.py settle）：整堆压实回收（含大对象堆）并按 Aggressive 把空闲段还给系统 → 回收后托管堆字节数。
    //   不调的话 GC 留着上一段的空闲段备用，手机上前一段的峰值会一直算在 App 的内存账上（12-09 苹果真机：着色器抽取段末仍 2.1 GB）
    [UnmanagedCallersOnly(EntryPoint = "s2a_nx_gc_trim")]
    static long GcTrim() {
        System.Runtime.GCSettings.LargeObjectHeapCompactionMode = System.Runtime.GCLargeObjectHeapCompactionMode.CompactOnce;
        GC.Collect(GC.MaxGeneration, GCCollectionMode.Aggressive, blocking: true, compacting: true);
        GC.WaitForPendingFinalizers();
        return GC.GetGCMemoryInfo().HeapSizeBytes;
    }
}
