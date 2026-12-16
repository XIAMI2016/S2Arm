#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 通道中间交段（活动遮挡查询跨段自然收槽 + 借用反馈快照阻断）夹具 t_split_cut.c：
# lavapipe + VVL + SyncVal（含着色器启发式），DQ=0/1 全跑，并配 2 项负控（每项断言替换锚点唯一）。
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-split-cut"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/feedback.frag" -o "$out/shaders/feedback.frag.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_split_cut.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
build() {   # build <输出> [backend_vulkan.c 所在变异目录]
    local o=$1 dir=${2:-} s=()
    for f in "${src[@]}"; do
        [ -n "$dir" ] && [ "$f" = "$repo/android/native/nvn/backend_vulkan.c" ] && f="$dir/backend_vulkan.c"
        s+=("$f")
    done
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" ${dir:+-I "$dir"} "${s[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$o"
}
build "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
failed=0
for dq in 0 1; do
    set +e
    timeout 120 "$out/test" "$out/shaders" "$dq" 2>&1 | tee "$out/dq$dq.log"
    rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/dq$dq.log" || ! grep -q 'split-cut cases=4 failures=0' "$out/dq$dq.log"; then
        echo "【红】split-cut DQ=$dq rc=$rc 或校验报错 / 案例不符" >&2; failed=1
    fi
done

# 负控 1：撤掉 nvn_gpu_pass_end 处活动遮挡查询收尾 → 切段时未结束查询就 EndRenderPass，DQ=0/1 VVL 必须变红
mut1="$out/mut-occl-no-end"; mkdir -p "$mut1"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut1/backend_vulkan.c" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
old = 'if (c->q_active >= 0) { vkCmdEndQuery(c->cb, c->q_active_pool, c->q_active_idx); c->q_active = -1; }'
assert s.count(old) == 1, 'anchor missing: occl-no-end'
s = s.replace(old, 'if (c->q_active >= 0) { c->q_active = -1; }')
pathlib.Path(sys.argv[2]).write_text(s)
PY
build "$out/test-mut1" "$mut1"
for dq in 0 1; do
    set +e
    timeout 120 "$out/test-mut1" "$out/shaders" "$dq" --occl-cut > "$out/neg1-dq${dq}.log" 2>&1
    set -e
    if grep -qE 'Validation Error|VUID-' "$out/neg1-dq${dq}.log"; then
        echo "split-cut negative 1 (occl-no-end DQ=${dq}): PASS（pass_end 漏收活动查询触发 VVL 报错）"
    else
        echo "【红】split-cut 负控 1（occl-no-end DQ=${dq}）未触发 VVL 报错" >&2; tail -n 25 "$out/neg1-dq${dq}.log" >&2; failed=1
    fi
done

# 负控 2：撤掉借用反馈快照阻断位 → fb-borrow-block 必须报红且 0 校验报错
mut2="$out/mut-fb-no-block"; mkdir -p "$mut2"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut2/backend_vulkan.c" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
old = 'if (c->feedback_borrowed) w |= NVK_CUT_FB_BORROW;   // 借用反馈快照阻断锚点'
assert s.count(old) == 1, 'anchor missing: fb-no-block'
s = s.replace(old, '(void)NVK_CUT_FB_BORROW;')
pathlib.Path(sys.argv[2]).write_text(s)
PY
build "$out/test-mut2" "$mut2"
for dq in 0 1; do
    set +e
    timeout 120 "$out/test-mut2" "$out/shaders" "$dq" --fb-borrow-block > "$out/neg2-dq${dq}.log" 2>&1
    rc2=$?
    set -e
    if [ "$rc2" -eq 1 ] && grep -q 'fb-borrow-block 笔 2 借用' "$out/neg2-dq${dq}.log" && ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$out/neg2-dq${dq}.log"; then
        echo "split-cut negative 2 (fb-no-block DQ=${dq}): PASS（撤掉借快照阻断位命中断言红）"
    else
        echo "【红】split-cut 负控 2（fb-no-block DQ=${dq}）结果不符 rc=${rc2}" >&2; tail -n 25 "$out/neg2-dq${dq}.log" >&2; failed=1
    fi
done

exit "$failed"
