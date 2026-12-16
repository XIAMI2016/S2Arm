// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// nvk_lwb_readwait 缺省按平台（nvk_sync_lag.h NVK_LWB_READWAIT_DEFAULT）：
//   不带 S2A_TEST_ANDROID_SPLIT（非安卓）为 0（关）；带上（安卓）为 128（目标长度上限字节）。
// 编译期核缺省；期望写反必须编不过（负对照）。运行时行为（武装 ≤128、超长改成放行前等）由 t_nvn_replay --lrw-readwait 核。
#include "nvk_sync_lag.h"
#include <stdio.h>
#ifndef T_EXPECT_READWAIT
#error "需要 -DT_EXPECT_READWAIT=<期望缺省>"
#endif
_Static_assert(NVK_LWB_READWAIT_DEFAULT == T_EXPECT_READWAIT, "readwait 缺省值与期望不符");
int main(void) {
    printf("readwait default: %d (expect %d)\n", NVK_LWB_READWAIT_DEFAULT, T_EXPECT_READWAIT);
    return 0;
}
