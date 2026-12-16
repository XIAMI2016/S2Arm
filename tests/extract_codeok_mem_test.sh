#!/bin/bash
# 抽取着色器时判「像不像机器码」不整段复制候选（graphics/tools/shbake/nxsh_extract.py code_ok）：判断规则逐例对、带乱长度的大文件峰值内存 < 8 MB
# 门禁覆盖：graphics/tools/shbake/nxsh_extract.py tests/test_extract_codeok_mem.py
set -u; H=$(cd "$(dirname "$0")/.." && pwd)
exec "${S2A_PY:-$HOME/.s2arm/venv/bin/python3}" "$H/tests/test_extract_codeok_mem.py"
