// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 诊断开关读法（android/native/direct/debug_prop.h）：
//   -D__OHOS__ 编（配 ohos/native/compat_android）：debug.s2a.x 读环境变量 DEBUG_S2A_X，字面名 debug.s2a.x 不认；
//   宿主编：读与开关同名的环境变量。期望值全由本文件 setenv 定。
#include <stdio.h>
#include <stdlib.h>
#include "debug_prop.h"

static int bad;
static void expect(const char *what, int got, int want) {
    if (got != want) { printf("【红】%s：期望 %d，读到 %d\n", what, want, got); bad = 1; }
}

int main(void) {
#if defined(__OHOS__)
    setenv("DEBUG_S2A_T_ZERO", "0", 1);
    setenv("DEBUG_S2A_T_THREE", "3", 1);
    setenv("debug.s2a.t_lit", "5", 1);   // 鸿蒙起局只传 DEBUG_S2A_*：字面名不该被读到
    expect("鸿蒙 没设", s2a_debug_prop_int("debug.s2a.t_unset", 7), 7);
    expect("鸿蒙 DEBUG_S2A_T_ZERO=0", s2a_debug_prop_int("debug.s2a.t_zero", 7), 0);
    expect("鸿蒙 DEBUG_S2A_T_THREE=3", s2a_debug_prop_int("debug.s2a.t_three", 7), 3);
    expect("鸿蒙 只设字面名", s2a_debug_prop_int("debug.s2a.t_lit", 7), 7);
    if (!bad) printf("debug-prop ohos: ok (4 checks)\n");
#else
    setenv("debug.s2a.t_host", "4", 1);
    expect("宿主 同名环境变量=4", s2a_debug_prop_int("debug.s2a.t_host", 7), 4);
    expect("宿主 没设", s2a_debug_prop_int("debug.s2a.t_unset", 7), 7);
    if (!bad) printf("debug-prop host: ok (2 checks)\n");
#endif
    return bad;
}
