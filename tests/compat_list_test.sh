#!/bin/bash
# 门禁覆盖：tools/compat_list.py tests/compat_list_test.py docs/名单_真机验证.tsv docs/兼容性清单.md
# 兼容性清单生成单测（约 1 秒）：bash tests/compat_list_test.sh
#   期望按规则手写：同款同平台留最近一局、没出现的平台不出列、非截图判据 / 坏程序号 / 坏平台 / 坏表头拒绝；仓库里的清单要和数据表生成结果一致
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
python3 "$ROOT/tests/compat_list_test.py"
