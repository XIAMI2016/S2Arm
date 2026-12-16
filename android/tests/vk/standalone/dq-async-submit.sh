#!/usr/bin/env bash
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，可单跑 --dq-async-submit。
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="${S2A_DQ_ASYNC_SUBMIT_OUT:-$repo/build/vk-dq-async-submit}"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=(
    "$repo/android/tests/vk/t_dq_async_submit.c"
    "$repo/graphics/nvn/replay/nvn_unimpl.c"
    "$repo/android/native/nvn/backend_vulkan.c"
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
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${src[@]}" \
    -Wl,--wrap=vkQueueSubmit \
    -Wl,--wrap=vkBeginCommandBuffer \
    -Wl,--wrap=vkResetCommandPool \
    -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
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
        timeout 60 "$out/test" "$mode" "$dq" > "$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
            cat "$log"
            exit 1
        fi
        grep '^dq-async-submit ' "$log"
    done
done

for mode in fault fault-lost; do
    log="$out/${mode}-dq1.log"
    timeout 60 "$out/test" "$mode" 1 > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        cat "$log"
        exit 1
    fi
    grep '^dq-async-submit ' "$log"
done

# 并发 g_mu <-> vk_dq_drain() AB-BA 死锁压测（15 秒严格限时）
log="$out/abba-dq1.log"
timeout 15 "$out/test" abba 1 > "$log" 2>&1 || { cat "$log"; exit 1; }
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|drain waits over' "$log"; then
    cat "$log"
    exit 1
fi
grep '^dq-async-submit ' "$log"

# 负对照（撤退验证）：nvk_dq_async_submit=0 却按异步启用期望验收，必须报红退出非零
log="$out/withdraw-dq1.log"
echo "【负对照开始】"
set +e
timeout 60 "$out/test" withdraw 1 > "$log" 2>&1
rc=$?
set -e
grep '^dq-async-submit \|【红】' "$log" || true
echo "【负对照结束】"
if [ "$rc" -eq 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
    cat "$log"
    echo "【红】withdraw negative control unexpectedly succeeded or triggered VVL (rc=$rc)" >&2
    exit 1
fi
echo "【绿】dq-async-submit 全套（双 DQ + 故障终态 + AB-BA 压测 + 撤回负控 rc=${rc}），VVL/SyncVal 零错"
