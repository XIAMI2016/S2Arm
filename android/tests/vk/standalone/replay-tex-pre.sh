#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配逐个执行。
# run.sh --replay-tex-pre：真实 Vulkan 后端（DQ=0/1）+ nvn_dirty + VVL/SyncVal 验证跨局贴图预上传与撤回负控。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-tex-pre"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_tex_pre.c")
for f in graphics/nvn/replay/rp_res.c graphics/nvn/replay/rp_entry.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c graphics/nvn/gfx/nvn/nvn_dirty.c \
         android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c \
         runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/tex/nvn_deswizzle.c; do
    src+=("$repo/$f")
done
cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in 1 0; do
        cdir="$out/cache-dq$dq-arm$arm"
        rm -rf "$cdir" && mkdir -p "$cdir"
        log="$out/dq$dq-arm$arm.log"
        if ! timeout 90 "$out/test" "$cdir" "$arm" "$arm" > "$log" 2>&1 ||
           grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log" ||
           ! grep -q "replay-tex-pre Vulkan mode=$arm expect=$arm failures=0" "$log"; then
            cat "$log"
            exit 1
        fi
        echo "PASS replay-tex-pre Vulkan DQ=$dq mode=$arm VUID=0 SYNC-HAZARD=0"
    done
done
# 撤回负对照：关闭 nvk_tex_pre=0 但期望预上传生效，像素仍全对但预上传两项断言必红
echo '【负对照开始】'
cdir="$out/cache-withdrawn"
rm -rf "$cdir" && mkdir -p "$cdir"
set +e
unset S2A_TEST_NVK_DQ
timeout 90 "$out/test" "$cdir" 0 1 > "$out/withdrawn.log" 2>&1
rc=$?
set -e
echo '【负对照结束】'
if [ "$rc" -ne 1 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/withdrawn.log" ||
   ! grep -q 'preupload behavior mode=0 expect=1 pre_n=0' "$out/withdrawn.log" ||
   ! grep -q 'first-use upload skip mode=0 expect=1 delta=1' "$out/withdrawn.log" ||
   ! grep -q 'replay-tex-pre Vulkan mode=0 expect=1 failures=2' "$out/withdrawn.log"; then
    cat "$out/withdrawn.log"
    exit 1
fi
echo '【绿】跨局贴图预上传（replay-tex-pre）：DQ=0/1 预上传+脏重传像素全对、撤回负控命中、VVL+SyncVal 零错误'
