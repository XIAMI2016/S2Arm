// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// nvk_sync_lag 缺省按平台（nvk_sync_lag.h NVK_SYNC_LAG_DEFAULT）：
//   不带 S2A_TEST_ANDROID_SPLIT（非安卓）为 1；带上（安卓）也为 1；
//   显式设 debug.s2a.nvk_sync_lag 时返回设的值（nvn_plat_flag 返回显式值）。
// 编译期核缺省，运行时各起一个进程核缺省 / 回退；期望写反必须编不过（负对照）。
#include "nvk_sync_lag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef T_EXPECT_LAG
#error "需要 -DT_EXPECT_LAG=<期望缺省>"
#endif
_Static_assert(NVK_SYNC_LAG_DEFAULT == T_EXPECT_LAG, "sync lag 缺省值与期望不符");
static int g_flag = -1;   // -1 = 属性没设，返回调用方给的缺省
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_sync_lag") && g_flag >= 0) return g_flag;
    return dflt;
}
int main(int argc, char **argv) {
    if (argc > 1) g_flag = atoi(argv[1]);
    const int want = argc > 1 ? g_flag : T_EXPECT_LAG;
    const int got = nvk_sync_lag();
    if (got != want) {
        fprintf(stderr, "sync lag: got %d, want %d (flag %d)\n", got, want, g_flag);
        return 1;
    }
    printf("sync lag: %d (expect %d, flag %d)\n", got, want, g_flag);
    return 0;
}
