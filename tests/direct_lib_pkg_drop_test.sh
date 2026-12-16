#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：graphics/tools/direct/direct_lib.py graphics/tools/direct/dsh/batch/Build.cs
# 出库读完包记录即放抽取输入（direct_lib.pkg_dropper，Windows 出 iOS 峰值）：用例与期望见 tests/direct_lib_pkg_drop.py 文件头
set -euo pipefail
exec python3 "$(cd "$(dirname "$0")" && pwd)/direct_lib_pkg_drop.py"
