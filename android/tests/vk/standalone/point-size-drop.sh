#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑
# 鸿蒙「顶点只在按点光栅化时带点大小」改写（android/native/nvn/nvn_vk_point_size.h）的静态核对：编 5 个合成模块，
# 鸿蒙编译按策略改写 / 不改写、改写结果过 spirv-val 且只少 PointSize；安卓编译任何组合逐字节不变（标记段由 .py 打）。不建设备。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
args=(--cc "${CC:-cc}")
if [ -n "${GLSLC:-}" ] && [ -x "$GLSLC" ]; then args+=(--shader-tools "$(dirname "$GLSLC")"); fi
python3 "$repo/android/tests/point_size_drop_test.py" "${args[@]}"
