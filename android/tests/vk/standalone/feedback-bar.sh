#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 反馈快照「到屏障才重拍」夹具 t_feedback_bar.c：同步校验全开、零报错；另测强制同桶与移除拒借条件的变异。
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-feedback-bar"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/feedback.frag" -o "$out/shaders/feedback.frag.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
"$glslc" --target-env=vulkan1.1 -DSECOND_SOURCE "$repo/android/tests/vk/shaders/feedback.frag" -o "$out/shaders/two.frag.spv"
"$glslc" --target-env=vulkan1.1 -DDEPTH_SOURCE "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/depth.frag.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/img_rgba8.comp" -o "$out/shaders/write.comp.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_feedback_bar.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in vkCreateImageView vkCreateFramebuffer vkCmdBeginRenderPass vkUpdateDescriptorSets vkCmdBindDescriptorSets vkCmdDraw vkCmdCopyImage vkGetDeviceProcAddr vkDestroyImageView vkWaitForFences; do wrap+=(-Wl,--wrap="$fn"); done
build() {   # build <输出> [backend_vulkan.c 所在目录]
    local o=$1 dir=${2:-} s=()
    for f in "${src[@]}"; do [ -n "$dir" ] && [ "$f" = "$repo/android/native/nvn/backend_vulkan.c" ] && f="$dir/backend_vulkan.c"; s+=("$f"); done
    local flags=()
    if [ "${3:-}" = collisions ]; then flags+=(-DS2A_TEST_FBW_ONE_BUCKET); fi
    cc "${flags[@]}" -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" ${dir:+-I "$dir"} "${s[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$o"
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
    if [ "$rc" -ne 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/dq$dq.log" || ! grep -q 'feedback-bar cases=15 failures=0' "$out/dq$dq.log"; then
        echo "【红】feedback-bar DQ=$dq rc=$rc 或校验报错 / 案例不符" >&2; failed=1
    fi
done
# 相同的图像和 Vulkan 命令，只强制它们进入同一个写序号桶。
build "$out/test-collisions" "" collisions
for dq in 0 1; do
    log="$out/collisions-dq$dq.log"
    if ! timeout 120 "$out/test-collisions" "$out/shaders" "$dq" --collisions > "$log" 2>&1; then failed=1; fi
    cat "$log"
    if grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-' "$log" || ! grep -q 'feedback-bar cases=4 failures=0' "$log"; then failed=1; fi
done
# 变异只移除游戏屏障、计算写和图像写三项拒借条件。核对每个用例的像素。
mut="$out/mut"; mkdir -p "$mut"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_feedback.inc" "$mut/backend_vulkan_feedback.inc" <<'PYMUT'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
for a in ('return FBB_BARRIER;', 'return FBB_COMPUTE;', 'return FBB_DIRTY;'):
    if s.count(a) != 1: raise SystemExit('feedback-bar mutation anchor changed: ' + a)
    s = s.replace(a, '(void)0;')
pathlib.Path(sys.argv[2]).write_text(s)
PYMUT
build "$out/test-mut" "$mut"
set +e
timeout 120 "$out/test-mut" "$out/shaders" 0 > "$out/neg.log" 2>&1
mut_rc=$?
set -e
neg_ok=1
[ "$mut_rc" -eq 1 ] || neg_ok=0
grep -qE '^feedback-bar cases=15 failures=[1-9][0-9]*$' "$out/neg.log" || neg_ok=0
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$out/neg.log"; then neg_ok=0; fi
for c in barrier clear xclear load-clear partial-clear mixed-clear depth-clear compute-write snap-recopy stencil-clear; do grep -qE "case=$c .* pixel-bad=[1-9]" "$out/neg.log" || neg_ok=0; done
for c in borrow three repass clear-other invalid-clear; do grep -qE "case=$c .* pixel-bad=0 copy-bad=0 begins-bad=0 overlap-bad=0" "$out/neg.log" || neg_ok=0; done
if [ "$neg_ok" -ne 1 ]; then
    echo '【红】feedback-bar 负控：移除拒借条件后，像素反证、对照组或校验层结果不符' >&2; grep 'feedback-bar dq' "$out/neg.log" >&2 || tail -n 20 "$out/neg.log" >&2; failed=1
else
    echo 'feedback-bar negative: PASS（移除三项拒借条件，10 项像素断言命中，5 项对照通过）'
fi
exit "$failed"
