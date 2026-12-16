// 内存看门狗的上限（hle_nvn.c 每 300 帧读进程物理足迹，超了自己退出 86）：只认环境变量 DM_MEM_CAP_GB，没设 = 0 = 不设上限。
//   玩家包一律不设（iOS 与 Mac 同一条规则：系统杀之前自己退出没有意义，只多一类崩溃；Mac 上超了系统只会换页变慢。#3005 24 GB 的 Mac
//   跑一款大型 3D 游戏被原先编进 Mac 宿主的缺省 24 GB 连杀 10 次）。开发机 / 测试链路要防宿主失控把整机拖进内核崩溃，
//   就在起局环境里显式设（runtime/run_mac.sh 缺省给 24），不靠编译缺省
#pragma once
#include <stdlib.h>
static inline long dm_mem_cap_gb(const char *env) { return env && *env ? atol(env) : 0; }
static inline int dm_mem_over(unsigned long long footprint_mb, long cap_gb) { return cap_gb > 0 && footprint_mb > (unsigned long long)cap_gb * 1024; }
