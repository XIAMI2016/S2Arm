#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --dref-arr
# 显式 LOD 2D 阵列深度比较改写（android/native/nvn/nvn_vk_dref_arr.h）的等价对拍：lavapipe 上原指令与改写后逐样本比
#   （比较函数 8 × 寻址 4，LINEAR 必须在硬件双线性权重精度内相等；NEAREST 档必须看得见差别，证明对拍不是空跑），validation 0 报错。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
out="$repo/build/vk-dref-arr"; mkdir -p "$out"
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/dref_arr.comp" -o "$out/dref_arr.spv"
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -I "$repo/android/native/nvn" \
    "$repo/android/tests/vk/t_dref_arr.c" -lvulkan -lm -o "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
set +e
timeout 300 "$out/test" "$out/dref_arr.spv" > "$out/run.log" 2>&1
rc=$?
set -e
cat "$out/run.log"
if grep -qE 'Validation Error|VUID-' "$out/run.log"; then echo '【红】dref-arr: validation 报错' >&2; exit 1; fi
if [ "$rc" -ne 0 ] || ! grep -q 'RESULT: PASS' "$out/run.log"; then echo "【红】dref-arr 对拍（rc=${rc}）" >&2; exit 1; fi
# 变异负控：权重行对调（j0 行与 j1 行互换），对拍必须判红
mkdir -p "$out/mut"
python3 - "$repo/android/native/nvn/nvn_vk_dref_arr.h" "$out/mut/nvn_vk_dref_arr.h" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
a = 'NVK_DA_FMIX, top, bot, fy'
assert s.count(a) == 1, 'dref-arr mutation anchor changed'
pathlib.Path(sys.argv[2]).write_text(s.replace(a, 'NVK_DA_FMIX, bot, top, fy'))
PY
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -I "$out/mut" \
    "$repo/android/tests/vk/t_dref_arr.c" -lvulkan -lm -o "$out/test-mut"
if timeout 300 "$out/test-mut" "$out/dref_arr.spv" > "$out/mut.log" 2>&1 || ! grep -q 'RESULT: FAIL' "$out/mut.log"; then
    cat "$out/mut.log"; echo '【红】dref-arr 变异负控没判红' >&2; exit 1
fi
echo '【绿】dref-arr：改写与原指令 LINEAR 32 组逐样本相等（双线性权重精度内），NEAREST 反证看得见差别，权重行对调变异判红，validation 0 报错'
