#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --plain-sampler。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
out="$repo/build/vk-plain-sampler"
mkdir -p "$out"
for shader in samp_at samp_shadow; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader.comp" -o "$out/$shader.comp.spv"
    spirv-val --target-env vulkan1.1 "$out/$shader.comp.spv"
done
# 声明了无格式写能力，指令只采样，无 texel 布局项。
spirv-dis "$out/samp_at.comp.spv" -o "$out/plain.spvasm"
sed '/OpCapability Shader$/a\
               OpCapability StorageImageWriteWithoutFormat
' "$out/plain.spvasm" > "$out/unused-cap.spvasm"
spirv-as --target-env vulkan1.1 "$out/unused-cap.spvasm" -o "$out/samp_unused_cap.comp.spv"
spirv-val --target-env vulkan1.1 "$out/samp_unused_cap.comp.spv"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_plain_sampler.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    src+=("$repo/$f")
done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
    "${inc[@]}" "${src[@]}" -Wl,--gc-sections -Wl,--wrap=vkGetDeviceProcAddr -lvulkan -lpthread -lm -o "$out/test"

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
# 两档都跑：DQ 关（用例缺省）与 DQ 开（生产缺省，描述符更新经录制线程、函数指针走 vkGetDeviceProcAddr，#2718）
for dq in 0 1; do
    rc=0
    if [ "$dq" = 1 ]; then dqenv=(env S2A_TEST_NVK_DQ=1); else dqenv=(env -u S2A_TEST_NVK_DQ); fi   # 用例按 getenv 非空判开：关档要真删掉变量
    "${dqenv[@]}" timeout 180 "$out/test" "$out" > "$out/run-dq$dq.log" 2>&1 || rc=$?
    cat "$out/run-dq$dq.log"
    [ "$rc" = 0 ] && grep -q '^device: llvmpipe' "$out/run-dq$dq.log" &&
        grep -qx 'plain-sampler: failures=0' "$out/run-dq$dq.log" &&
        ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/run-dq$dq.log" || { echo "【红】plain-sampler DQ=$dq"; exit 1; }
done
