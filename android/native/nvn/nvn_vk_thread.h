// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
// 会进驱动着色器编译器（vkCreate*Pipelines 当场编着色器）的宿主线程统一用这个建。
// 驱动编译器递归多深由驱动决定，安卓缺省线程栈（bionic 约 1 MiB）不够：一台 Adreno 830（驱动编译器 E031.47）
// 编一对着色器时把录制 / 建管线线程的栈用穿到保护页，信号 11、出错地址与 sp 都落在栈底 ---p 页里。
// 8 MiB 同游戏主线程（runtime.c）；只占虚拟地址，真碰到的页才提交。
#include <pthread.h>

#define NVK_DRIVER_THREAD_STACK (8u << 20)

static inline int nvk_driver_thread_create(pthread_t *thread, void *(*fn)(void *), void *arg, int detached) {
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) return rc;
    rc = pthread_attr_setstacksize(&attr, NVK_DRIVER_THREAD_STACK);
    if (!rc && detached) rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!rc) rc = pthread_create(thread, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}
