#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ "$#" -eq 0 ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
headers="$repo/build/c883-ndk"
[ -f "$headers/vulkan/vulkan_core.h" ] || { echo 'NDK Vulkan headers not staged' >&2; exit 2; }
out="$repo/build/vk-fp16-store-rebind"
mkdir -p "$out"
spirv-as --target-env vulkan1.1 "$repo/android/tests/vk/shaders/fp16_store_rebind.spvasm" -o "$out/fp16_store_rebind.spv"
spirv-val --target-env vulkan1.1 "$out/fp16_store_rebind.spv"
inc=(-I "$headers")
for dir in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex \
           graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
sources=(android/tests/vk/t_fp16_store_rebind.c android/native/nvn/backend_vulkan.c
         android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c
         android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c
         android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c
         graphics/nvn/replay/nvn_unimpl.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/nvn/nvn_tex.c
         graphics/nvn/gfx/tex/nvn_deswizzle.c)
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
    -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${sources[@]/#/$repo/}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
. "$repo/android/tests/vk/profile_env.sh"
log="$out/run.log"
rc=0
timeout 120 "$out/test" "$out" > "$log" 2>&1 || rc=$?
cat "$log"
[ "$rc" -eq 0 ] && grep -q '^device: llvmpipe' "$log" &&
    grep -qx 'fp16-store-rebind: failures=0 variants=3' "$log" &&
    ! grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"
