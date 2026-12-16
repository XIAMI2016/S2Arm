#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配逐个执行。
# 顶点存储拆分（rp_draw.c vac_dispatch）的真后端夹具：计算版按回放同形的布局与 rp_vac.h 的 vb_info / 组数 / 顺序索引派发，
#   读回客体存储缓冲逐字比手算值；负对照不派发 → 保持初值。要 lavapipe 与校验层（本机 macOS 没有 Vulkan 驱动，不在本机跑）。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-vertex-store-split"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/vertex_store_split.comp" -o "$out/shaders/vertex_store_split.spv"
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/vertex_store_split_atomic.comp" -o "$out/shaders/vertex_store_split_atomic.spv"
"${GLSLC:-glslc}" --target-env=vulkan1.1 -DNO_GUARD=1 "$repo/android/tests/vk/shaders/vertex_store_split_atomic.comp" -o "$out/shaders/vertex_store_split_atomic_noguard.spv"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_vertex_store_split.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c; do
    src+=("$repo/$f")
done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_VALIDATE_SYNC=1
unset VK_LAYER_ENABLES
# 模拟档（sim_tiers.sh）叠在校验层之上；不引就只在基线档跑
. "$repo/android/tests/vk/profile_env.sh"
timeout 90 "$out/test" "$out/shaders" 2>&1 | tee "$out/run.log"
grep -q 'device: llvmpipe' "$out/run.log"
grep -q 'vertex store split case=sequential indexed=0 dispatch=1 bad_vec4=0' "$out/run.log"
grep -q 'vertex store split case=indexed indexed=1 dispatch=1 bad_vec4=0' "$out/run.log"
grep -q 'vertex store split case=no_dispatch indexed=0 dispatch=0 bad_vec4=0' "$out/run.log"
grep -q 'vertex store split atomic case=points_40x3 count=40 instances=3 got=120 want=120' "$out/run.log"
grep -q 'vertex store split cases=8 failures=0' "$out/run.log"
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/run.log"; then exit 1; fi
echo '【负对照开始】'; grep 'case=no_dispatch' "$out/run.log"; echo '【负对照结束】'   # 不派发那一档：客体缓冲保持初值（证明上面写对的值是派发写的）
echo '【负对照开始】'; grep 'atomic case=neg_' "$out/run.log"; echo '【负对照结束】'   # 少派一组漏计、去掉越界保护多计
echo '【绿】顶点存储拆分真后端：顺序 / 带索引两档按手算值写对，原子计数 = 顶点数 × 实例数，不派发的负对照保持初值，校验层 0 报错'
