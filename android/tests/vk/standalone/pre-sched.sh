#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑。跨局预建共用层自身（调度轮转、旧格式清单、落盘重读、预算取还），不建 Vulkan 对象
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-pre-sched"
rm -rf "$out"; mkdir -p "$out/work"
vk_inc="$repo/build/c883-ndk"   # 只用 Vulkan 头的类型（设备指纹），NDK 头没解出来时用系统头
[ -f "$vk_inc/vulkan/vulkan_core.h" ] || vk_inc=/usr/include
[ -f "$vk_inc/vulkan/vulkan_core.h" ] || { echo 'Vulkan headers missing' >&2; exit 2; }
cc -D_POSIX_C_SOURCE=200809L -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function \
    -I "$vk_inc" -I "$repo/android/native/nvn" -I "$repo/runtime/include" \
    "$repo/android/tests/vk/t_pre_sched.c" -lpthread -o "$out/t_pre_sched"
"$out/t_pre_sched" "$out/work"
