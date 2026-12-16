// 出包库（s2a_nx_unpack）的 .NET 运行时单独选 GC 档：出包控制线程上、任何 s2a_nx_* 调用之前调一次（实现在 ios/nx_pack_gc.m）。
// 游戏局那份运行时与出包库各自首次初始化时读同一组 DOTNET_GCHeapHardLimit*，游戏局那组给游戏留 5 GB，出包时没有游戏在跑，
// 按它选会落按需档（SOH 384 / LOH 256 / POH 64 MB），出包的大数组分配直接 OOM。详见 runtime/src/gclimit.c 的 s2a_gc_limit_for_pack。
void s2a_nx_pack_gc_init(void);
