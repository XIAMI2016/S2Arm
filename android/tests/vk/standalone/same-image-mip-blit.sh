#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 执行，也可单跑 --same-image-mip-blit。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ "$#" = 0 ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
out="$repo/build/vk-same-image-mip-blit"
mkdir -p "$out"
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
src=(
    android/tests/vk/t_same_image_mip_blit.c
    graphics/nvn/replay/{rp_buf,rp_clear_tex,rp_entry,rp_pass,rp_res,rp_state,nvn_unimpl}.c
    graphics/nvn/gfx/nvn/{nvn_dirty,nvn_fmt_expand,nvn_tex}.c
    graphics/nvn/gfx/tex/nvn_deswizzle.c
    android/native/nvn/{backend_vulkan,nvn_pipe_flight,nvn_vk_pipe_once,nvn_vk_format,nvn_vk_bcdec,nvn_vk_driver_cache}.c
    android/native/direct/{vk_device,gs_path}.c runtime/src/s2a_sha256.c
    android/native/capprobe/capprobe_host.c
)
cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${src[@]/#/$repo/}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
printf '%s\n' 'khronos_validation.validate_sync = true' 'khronos_validation.syncval_shader_accesses_heuristic = true' > "$out/vk_layer_settings.txt"
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

check_run() {
    local log=$1 rc=0
    shift
    timeout 120 "$out/test" "$@" > "$log" 2>&1 || rc=$?
    cat "$log"
    [ "$rc" = 0 ] && grep -q '^device: llvmpipe' "$log" &&
        ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log" &&
        grep -qx 'same-image-mip-blit: failures=0' "$log"
}

for dq in 0 1; do
    unset S2A_TEST_NVK_DQ
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; fi
    log="$out/dq-$dq.log"
    check_run "$log"
    grep -qx 'SAME-IMAGE different-image source=64/64 inside=4/4 outside=12/12' "$log"
    grep -qx 'SAME-IMAGE different-mip source=64/64 inside=4/4 outside=12/12' "$log"
    grep -qx 'SAME-IMAGE different-layer source=64/64 inside=4/4 outside=60/60' "$log"
    check_run "$out/reject-dq-$dq.log" --reject-overlap
    grep -q '^SAME-IMAGE same-subresource rc=-1002 .*同子资源' "$out/reject-dq-$dq.log"
done
echo '【绿】同图不同 mip / 层、异图对照：DQ 0/1 各 288 像素全对，同子资源具名拒绝，VUID/SyncVal 0 条'
