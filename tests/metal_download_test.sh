#!/bin/bash
# 门禁覆盖：pack/metal/toolchain.py tests/metal_download_test.py
# metal_download_test.py 的门禁壳（门禁只自动收 tests/*_test.sh）
H=$(cd "$(dirname "$0")/.." && pwd)
exec "${S2A_PY:-python3}" -B "$H/tests/metal_download_test.py"
