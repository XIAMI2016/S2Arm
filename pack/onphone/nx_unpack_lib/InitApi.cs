#nullable enable
// 出包库的 .NET 运行时初始化入口（ios/nx_pack_gc.c 经 dlsym 调）：宿主先按出包余量选好 GC 上限那组环境变量，
//   再调本函数让这份运行时在它们之下完成初始化，然后宿主把变量还原（游戏局那份运行时已初始化过，不受影响）。
// 为什么需要：同进程两份 NativeAOT 运行时（引擎宿主、本库）都在各自首次初始化时读 DOTNET_GCHeapHardLimit*，
//   游戏局选的是给游戏留 5 GB 的档，出包时没有游戏在跑，按它选会落按需档（SOH 384 / LOH 256 / POH 64 MB），
//   出包的大数组分配（GlslcNeed.NsoLoad 读 64 MB 主程序 + 拼 155 MB 映像）直接 OOM（iPhone18,2 一款大型 3D 游戏，壳 75e19ac91）。
// 空函数是刻意的：唯一作用是「被调一次」——运行时的初始化发生在镜像第一次进入托管代码时（有的运行时在装载时），
//   所以宿主把 dlopen 也放在本调用里（见 ios/nx_pack_gc.c），保证初始化落在宿主设好变量的窗口内。
using System.Runtime.InteropServices;

static class InitApi
{
    [UnmanagedCallersOnly(EntryPoint = "s2a_nx_init")]
    static void Init() { }
}
