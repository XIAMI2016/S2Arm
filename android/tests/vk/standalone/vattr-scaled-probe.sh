#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --vattr-scaled-probe
# 启动行为探针（android/native/nvn/nvn_vk_vattr_probe.inc）在 Lavapipe + VVL + SyncVal 上的完整闭环：
#   1. 全 16 种 8/16 位 USCALED/SSCALED 顶点属性经 2 条密集管线（16 location，VK_NULL_HANDLE 缓存，属性进 gl_Position，非对齐绑定偏移 + attr.offset=0）16/16 PASS，VVL+SyncVal 0 报错；
#   2. 故障注入负对照：任一格式读回翻转 1 bit → 对应格式清零回退；VK_TIMEOUT → 零销毁并移交 pending 句柄；DEVICE_LOST → 返回 -3；防崩哨兵命中 → 零提交跳过；密集建管线失败 → 自动单格式回退仍 16/16；gl_Position 校验和篡改 → 像素飞出留清屏哨兵；
#   3. 像素逐位对拍：原生密集 USCALED/SSCALED 路径 vs CPU 解码 RGBA32F 路径 16×15=240 像素 IEEE-754 bit-for-bit 一致；
#   4. 变异负控：① 删掉顶点率 memcmp 校验 → 故障注入断言必判红；② VK_TIMEOUT 跳过 pending 移交改走 cleanup → timeout-fault 必判红。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
out="$repo/build/vk-vattr-scaled-probe"
mkdir -p "$out"

inc=(-I "$repo/android/native/nvn" -I "$repo/graphics/nvn/gfx/nvn" -I "$repo/graphics/nvn/gfx/nvn/include" \
     -I "$repo/graphics/nvn/third_party/vulkan-headers/include")
src=("$repo/android/tests/vk/t_vattr_scaled_probe.c" \
     "$repo/android/native/nvn/nvn_vk_format.c" \
     "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c")

cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -pthread \
    "${inc[@]}" "${src[@]}" -lvulkan -lm -o "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_VALIDATE_SYNC=1
. "$repo/android/tests/vk/profile_env.sh"

set +e
timeout 120 "$out/test" > "$out/run.log" 2>&1
rc=$?
set -e
cat "$out/run.log"
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/run.log"; then
    echo '【红】vattr-scaled-probe: VVL / SyncVal 报错' >&2
    exit 1
fi
if [ "$rc" -ne 0 ] || ! grep -q 'RESULT: PASS' "$out/run.log"; then
    echo "【红】vattr-scaled-probe 失败（rc=${rc}）" >&2
    exit 1
fi

# 变异负控：让行校验恒返回 1 → 故障注入用例必须判红
mkdir -p "$out/mut"
python3 - "$repo/android/native/nvn/nvn_vk_vattr_probe.inc" "$out/mut/nvn_vk_vattr_probe.inc" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
a = 'if (memcmp(row_rgba32f + (size_t)v * 4u, exp, sizeof exp) != 0) return 0;'
assert s.count(a) == 1, 'mutation anchor changed'
pathlib.Path(sys.argv[2]).write_text(s.replace(a, '/* mutated: skip memcmp check */'))
PY
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -pthread \
    -I "$out/mut" "${inc[@]}" "${src[@]}" -lvulkan -lm -o "$out/test-mut"

echo '【负对照开始】vattr-scaled-probe：撤掉读回 memcmp 校验，预期故障注入判红 RESULT: FAIL'
set +e
timeout 120 "$out/test-mut" > "$out/mut.log" 2>&1
mut_rc=$?
set -e
cat "$out/mut.log"
echo '【负对照结束】'
if [ "$mut_rc" -eq 0 ] || ! grep -q 'RESULT: FAIL' "$out/mut.log"; then
    echo '【红】vattr-scaled-probe 变异负控（memcmp）没判红' >&2
    exit 1
fi

# 变异负控 2：让 VK_TIMEOUT 分支跳过 pending 移交并改回 goto cleanup（销毁在途对象）→ timeout-fault 断言必判红
mkdir -p "$out/mut-timeout"
python3 - "$repo/android/native/nvn/nvn_vk_vattr_probe.inc" "$out/mut-timeout/nvn_vk_vattr_probe.inc" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
a = 'if (pending_out) *pending_out = res;\n                    memset(&res, 0, sizeof res);\n                    if (pass_mask_out) *pass_mask_out = 0u;\n                    if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;\n                    return (sr == VK_ERROR_DEVICE_LOST) ? NVK_VP_DEVICE_LOST :\n                           (wr == VK_TIMEOUT) ? NVK_VP_TIMEOUT : NVK_VP_ERR;'
assert s.count(a) == 1, 'timeout mutation anchor changed'
pathlib.Path(sys.argv[2]).write_text(s.replace(a, 'ret = NVK_VP_TIMEOUT; goto cleanup; /* mutated: destroy in-flight on timeout */'))
PY
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -pthread \
    -I "$out/mut-timeout" "${inc[@]}" "${src[@]}" -lvulkan -lm -o "$out/test-mut-timeout"

echo '【负对照开始】vattr-scaled-probe：VK_TIMEOUT 改回 goto cleanup 销毁在途对象，预期 timeout-fault 判红 RESULT: FAIL'
set +e
timeout 120 "$out/test-mut-timeout" > "$out/mut-timeout.log" 2>&1
mut2_rc=$?
set -e
cat "$out/mut-timeout.log"
echo '【负对照结束】'
if [ "$mut2_rc" -eq 0 ] || ! grep -q 'RESULT: FAIL' "$out/mut-timeout.log"; then
    echo '【红】vattr-scaled-probe 变异负控（VK_TIMEOUT）没判红' >&2
    exit 1
fi
echo '【绿】vattr-scaled-probe：2 条密集管线 16/16 全绿（pcache=0），故障注入（读回/VK_TIMEOUT pending/DEVICE_LOST/防崩哨兵/单格式回退/gl_Position）全拦截，240/240 像素逐位一致，2 项变异负控均判红，VVL+SyncVal 0 报错'
