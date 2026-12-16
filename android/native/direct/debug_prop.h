// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 诊断开关 debug.s2a.* 的读法，只此一份：
//   Android：系统属性；鸿蒙：ohos/native/compat_android 的同名头，换成环境变量 DEBUG_S2A_*（鸿蒙编译没有 __ANDROID__，
//   原先落到下面的宿主分支，拿字面名 debug.s2a.x 去 getenv，起局传的 DEBUG_S2A_X 永远读不到）；
//   宿主探针：与开关同名的环境变量。
#pragma once
#include <stdlib.h>
#if defined(__ANDROID__) || defined(__OHOS__)
#include <sys/system_properties.h>
#endif

// 没设返回 def；设了按整数读。
static inline int s2a_debug_prop_int(const char *name, int def) {
#if defined(__ANDROID__) || defined(__OHOS__)
    char b[PROP_VALUE_MAX] = {0};
    return __system_property_get(name, b) > 0 ? atoi(b) : def;
#else
    const char *e = getenv(name);
    return e ? atoi(e) : def;
#endif
}
