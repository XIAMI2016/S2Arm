#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑
# 计算着色器「barrier 前提前 return」改写（android/native/nvn/nvn_vk_cs_exit_barrier.h）的静态核对：编 8 个合成计算模块，
# 核对改写前后的审计数、改写处数、改写结果过 spirv-val、不改写的保持原字节，另有 3 个截断输入。不建设备。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
args=(--cc "${CC:-cc}")
if [ -n "${GLSLC:-}" ] && [ -x "$GLSLC" ]; then args+=(--shader-tools "$(dirname "$GLSLC")"); fi
python3 "$repo/android/tests/cs_exit_barrier_test.py" "${args[@]}"
