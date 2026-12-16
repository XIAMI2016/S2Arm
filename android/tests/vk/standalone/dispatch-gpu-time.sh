#!/usr/bin/env bash
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，可单跑 --dispatch-gpu-time。
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 逐计算派发 GPU 时间（#2774，nvk_diag 的 GPUTIME 位）：真后端每次 vkCmdDispatch 前后打时间戳，每 400 段按派发归拢出一行读数。
#   lavapipe + VVL + SyncVal，DQ=0/1：on 按 t_dispatch_gpu_time.c 头注释的手算次数验；off（nvk_diag 0）不出这一行。
#   负对照：后端去掉「记一次派发后计数加一」（c->ntsd++），同一夹具按 on 验收必须报红。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="${S2A_DISPATCH_GPU_TIME_OUT:-$repo/build/vk-dispatch-gpu-time}"
mkdir -p "$out/shaders" "$out/neg"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/comp.comp" -o "$out/shaders/comp.comp.spv"

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
others=(
    "$repo/graphics/nvn/replay/nvn_unimpl.c"
    "$repo/android/native/nvn/nvn_pipe_flight.c"
    "$repo/android/native/nvn/nvn_vk_pipe_once.c"
    "$repo/android/native/direct/vk_device.c"
    "$repo/android/native/direct/gs_path.c"
    "$repo/android/native/capprobe/capprobe_host.c"
    "$repo/android/native/nvn/nvn_vk_format.c"
    "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c"
    "$repo/android/native/nvn/nvn_vk_bcdec.c"
    "$repo/android/native/nvn/nvn_vk_driver_cache.c"
    "$repo/runtime/src/s2a_sha256.c"
)
build() {   # build <后端源文件> <输出>
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -I "$repo/android/native/nvn" "${inc[@]}" "$repo/android/tests/vk/t_dispatch_gpu_time.c" "$1" "${others[@]}" \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$2"
}
build "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

for dq in 0 1; do
    for mode in on off; do
        log="$out/${mode}-dq${dq}.log"
        timeout 120 "$out/test" "$out/shaders" "$mode" "$dq" > "$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
        grep -E '^dispatch-gpu-time ' "$log"
    done
done

# 负对照：后端副本里去掉派发计数加一，按 on 验收必须红在「按计算派发」那条
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$out/neg/backend_vulkan.c" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text(encoding='utf-8'); a = '        c->ntsd++;\n'
assert s.count(a) == 1, a
pathlib.Path(sys.argv[2]).write_text(s.replace(a, ''), encoding='utf-8')
PY
build "$out/neg/backend_vulkan.c" "$out/neg/test"
set +e
timeout 120 "$out/neg/test" "$out/shaders" on 0 > "$out/neg/on.log" 2>&1
rc=$?
set -e
if [ "$rc" -ne 1 ] || ! grep -q '【红】按计算派发' "$out/neg/on.log"; then
    cat "$out/neg/on.log"
    echo 'FAIL: dispatch-gpu-time negative control did not go red as expected' >&2
    exit 1
fi
echo '【负对照开始】'
grep -E '^dispatch-gpu-time |【红】' "$out/neg/on.log" || true
echo "PASS: dispatch-gpu-time negative control rejected as expected (rc=$rc)"
echo '【负对照结束】'
echo '【绿】逐计算派发 GPU 时间：lavapipe 400 段共 1325 次（单段上限 128 截断）、按尺寸 798 / 399 / 128 次、总时长 > 0；nvk_diag 关时不出读数；双 DQ，VVL + SyncVal 零错误；去掉派发计数的负对照报红'
