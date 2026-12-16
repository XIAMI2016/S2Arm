#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# Isolated entry: bash android/tests/vk/run.sh --feedback-dirty-mask
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --feedback-dirty-mask
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-feedback-dirty-mask"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/feedback-dirty-mask.frag" -o "$out/shaders/feedback-dirty-mask.frag.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_feedback_dirty_mask.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in vkCreateImageView vkCreateFramebuffer vkCmdBeginRenderPass vkUpdateDescriptorSets vkCmdBindDescriptorSets vkCmdDraw vkCmdCopyImage vkGetDeviceProcAddr vkDestroyImageView vkWaitForFences; do wrap+=(-Wl,--wrap="$fn"); done
build() {   # build <输出> [backend_vulkan.c 所在目录]
    local o=$1 dir=${2:-} s=()
    for f in "${src[@]}"; do [ -n "$dir" ] && [ "$f" = "$repo/android/native/nvn/backend_vulkan.c" ] && f="$dir/backend_vulkan.c"; s+=("$f"); done
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" ${dir:+-I "$dir"} "${s[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$o"
}
build "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
printf 'feedback-dirty validation: %s sync=1 shader_accesses_heuristic=1\n' "$VK_LAYER_PATH"

build "$out/test"
failed=0
for dq in 0 1; do
    log="$out/dq$dq.log"
    if ! timeout 90 "$out/test" "$out/shaders" "$dq" 2>&1 | tee "$log" ||
       grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-' "$log" ||
       ! grep -Fq "feedback-dirty dq=$dq draws=9 copies=3 write-bad=0 pixel-bad=0/80" "$log"; then
        failed=1
    fi
done
[ "$failed" -eq 0 ] || exit "$failed"

# Corrupt only the restoration of set 0 when the next draw drops its snapshot.
# The stale view is valid Vulkan, so require exact pixel failures with VVL clean.
mut="$out/mut"
mkdir -p "$mut"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c" <<'PYMUT'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
anchor = 'if (!next) dirty |= old->sets;'
if source.count(anchor) != 1:
    raise SystemExit('feedback dirty-mask mutation anchor changed')
Path(sys.argv[2]).write_text(source.replace(anchor, 'if (!next) dirty |= old->sets & ~1u;'))
PYMUT
build "$out/test-mut" "$mut"
for dq in 0 1; do
    log="$out/negative-dq$dq.log"
    rc=0
    timeout 90 "$out/test-mut" "$out/shaders" "$dq" > "$log" 2>&1 || rc=$?
    if [ "$rc" -ne 1 ] ||
       grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-' "$log" ||
       ! grep -Eq "^feedback-dirty dq=$dq image=single-restore .* bad=16/16$" "$log" ||
       ! grep -Eq "^feedback-dirty dq=$dq image=blend-restore .* bad=16/16$" "$log" ||
       ! grep -Fq "feedback-dirty dq=$dq step=same-set0 writes=0/0 bad=0" "$log" ||
       ! grep -Fq "feedback-dirty dq=$dq step=same-set1 writes=0/0 bad=0" "$log"; then
        echo "feedback-dirty DQ=$dq: omitted set 0 restoration did not hit the expected pixel failures (rc=$rc)" >&2
        cat "$log" >&2
        failed=1
    else
        grep -E 'image=(single-restore|blend-restore)' "$log"
        echo "feedback-dirty DQ=$dq negative: PASS (omitting set 0 restoration corrupts both 4×4 readbacks)"
    fi
done
exit "$failed"
