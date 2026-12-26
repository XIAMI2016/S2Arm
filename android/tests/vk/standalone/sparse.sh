#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认执行 standalone/*.sh。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-sparse"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
test -f "$repo/build/c883-ndk/vulkan/vulkan_core.h"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
cat > "$out/observer.c" <<'C'
#include "backend_vulkan.c"
VkImage sparse_test_pending(nvn_gpu_tex t) {
    VkImage image = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < g_newimg_n; i++) if (g_newimg[i] == t) image = t->image;
    pthread_mutex_unlock(&g_mu);
    return image;
}
void sparse_test_budget(unsigned blocks) {
    pthread_mutex_lock(&sp_mu);
    sp.max_blocks = blocks;
    pthread_mutex_unlock(&sp_mu);
}
unsigned sparse_test_pages(unsigned *blocks) {
    pthread_mutex_lock(&sp_mu);
    *blocks = sp.blocks;
    unsigned n = sp.live;
    pthread_mutex_lock(&g_ma_mu);
    if (g_ma_cur[NVK_MA_SPARSE] != (uint64_t)sp.blocks * SP_PAGES * SP_PAGE) abort();
    pthread_mutex_unlock(&g_ma_mu);
    pthread_mutex_unlock(&sp_mu);
    return n;
}
C
src=("$repo/android/tests/vk/t_sparse.c" "$out/observer.c")
for f in graphics/nvn/replay/nvn_unimpl.c graphics/nvn/gfx/nvn/nvn_tex.c android/native/nvn/nvn_pipe_flight.c \
         android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c \
         android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c \
         android/native/nvn/nvn_vk_driver_cache.c android/native/nvn/nvn_vk_bcdec.c runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--wrap=vkGetPhysicalDeviceProperties,--wrap=vkCmdPipelineBarrier \
    -Wl,--wrap=vkCreateImage,--wrap=vkQueueSubmit,--wrap=vkQueueBindSparse,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
modes=(normal fault noalias)
if [ "${S2A_SIM_TIER:-}" = no_sparse ]; then modes=(hidden); fi
for async in 0 1; do
    for mode in "${modes[@]}"; do
        log="$out/$mode-$async.log"
        timeout 120 "$out/test" "$async" "$mode" >"$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
        grep -E '^sparse (PASS |Lavapipe |WSI |noalias )' "$log"
    done
done
