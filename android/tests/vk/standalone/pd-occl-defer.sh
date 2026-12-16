#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑。
# 核对缺省、关闭、续段预留失败与漏开续段。
# 复用 feedback-read 的编译、VVL/SyncVal 环境与 shader；单独跑用 android/tests/vk/run.sh --pd-occl-defer。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
exec bash "$repo/android/tests/vk/standalone/feedback-read.sh" --pd-occl-defer
