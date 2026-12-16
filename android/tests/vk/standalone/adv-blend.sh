#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个运行，单跑用 --adv-blend。
# 安卓 NVN 高级混合（片元自算，graphics/tools/direct/compiler/DirectAdvancedBlend.cs）在 lavapipe 上真画（t_adv_blend.c）：
#   料（真编译器出的片元 SPIR-V 与参照期望）由宿主在 run.sh 里出到 build/adv-blend（要 dotnet，容器里没有）。
#   期望（不跑被测实现即可算）：8 种模式 / 重叠 / 预乘组合每份 16 个像素都等于 nv_blend_advanced_ref.py 的结果（|差| < 1e-5），Vulkan 校验 0 条；
#   反证：不带事实的片元（原样写源色）与 OVERLAY 的期望不等（退出 0 = 抓到了）
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
ndk_headers="$repo/build/c883-ndk"
[ -f "$ndk_headers/vulkan/vulkan_core.h" ] || { echo 'NDK 29 Vulkan headers not staged' >&2; exit 2; }
mat="$repo/build/adv-blend"
[ -f "$mat/fs_17.spv" ] && [ -f "$mat/fs_17.want" ] || { echo "【红】缺 ${mat}（宿主 run.sh 出料：DirectCompiler.Tests --emit-adv + adv_blend_want.py）" >&2; exit 1; }
out="$repo/build/vk-adv-blend"
mkdir -p "$out/shaders"
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
inc=(-I "$ndk_headers")
for dir in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex \
           graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
sources=(android/tests/vk/t_adv_blend.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c
         android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c
         android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c android/native/nvn/nvn_vk_bcdec.c
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c
         graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c)
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
    -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${sources[@]/#/$repo/}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
. "$repo/android/tests/vk/profile_env.sh"
log="$out/run.log"; : > "$log"; rc=0; n=0
for spv in "$mat"/fs_*.spv; do
    tag=$(basename "$spv" .spv); tag=${tag#fs_}
    [ "$tag" = 0 ] && continue
    timeout 60 "$out/test" "$out/shaders" "$mat" "$tag" >> "$log" 2>&1 || rc=1
    n=$((n + 1))
done
timeout 60 "$out/test" "$out/shaders" "$mat" neg >> "$log" 2>&1 || rc=1
cat "$log"
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then echo '【红】Vulkan 校验报错' >&2; exit 1; fi
[ "$rc" = 0 ] && [ "$(grep -c '^adv-blend .* -> PASS' "$log")" = $((n + 1)) ] || { echo "【红】高级混合 lavapipe：${n} 份 + 反证，未全过" >&2; exit 1; }
echo "【绿】高级混合 lavapipe：${n} 份逐像素对参照、反证抓到，Vulkan 校验 0 条"
