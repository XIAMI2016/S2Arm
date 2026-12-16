#!/bin/bash
# 门禁覆盖：graphics/tools/direct/dsh/*.cs graphics/tools/direct/tests/dsh_cmp/* graphics/tools/direct/tests/dshfn.py graphics/tools/direct/tests/t_dsh_fma.py tests/msl_nocontraction/* graphics/third_party/spirv_cross/spirv_msl.cpp
# 门禁显卡：共享
set -eu
[ "$(uname -s)" = Darwin ] || { echo "dsh_fma：需 macOS + Xcode"; exit 75; }
for t in glslangValidator xcrun; do command -v "$t" > /dev/null || { echo "dsh_fma：缺 $t"; exit 75; }; done
H=$(cd "$(dirname "$0")/.." && pwd)
PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}
PYTHONDONTWRITEBYTECODE=1 "$PY" "$H/graphics/tools/direct/tests/t_dsh_fma.py"
