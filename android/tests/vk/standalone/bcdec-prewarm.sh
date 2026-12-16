#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bcdec-prewarm"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ]
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_bcdec_prewarm.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
build_test() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" "$1" "$2" \
        -Wl,--gc-sections -Wl,--wrap=vkCreateComputePipelines -Wl,--wrap=vkCreatePipelineCache \
        -Wl,--wrap=vkGetPipelineCacheData -Wl,--wrap=vkDestroyPipelineCache \
        -Wl,--wrap=pthread_create -Wl,--wrap=pthread_join -Wl,--wrap=pthread_cond_wait \
        -lvulkan -lpthread -lm -o "$3"
}
backend="$repo/android/native/nvn/backend_vulkan.c"
bcdec="$repo/android/native/nvn/nvn_vk_bcdec.c"
build_test "$backend" "$bcdec" "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
validation_diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
cachedir=$(mktemp -d "$out/cache.XXXXXX")
trap 'rm -rf "$cachedir"' EXIT
rc=0
timeout 90 "$out/test" "$cachedir" > "$out/run.log" 2>&1 || rc=$?
if [ "$rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$out/run.log"; then
    cat "$out/run.log"
    exit 1
fi
grep -E 'BCDEC prewarm failures=0|BC 解码预热' "$out/run.log"
echo '【绿】BC 解码缓存透传、后台首用等待、失败延期、关会话保活，VVL/SyncVal 0'

check_negative() {
    local bin=$1 log=$2 expected=$3
    local rc=0
    timeout 90 "$bin" "$cachedir" > "$log" 2>&1 || rc=$?
    echo '【负对照开始】'
    cat "$log"
    echo '【负对照结束】'
    [ "$rc" -eq 1 ]
    grep -Fq "$expected" "$log"
    ! grep -qE "$validation_diagnostic" "$log"
}

# 负对照：恢复 BC 创建绕过缓存的旧参数，保留预热线程与真驱动。
anchor='vkCreateComputePipelines(d->device, cache,'
[ "$(grep -Fc "$anchor" "$bcdec")" -eq 1 ]
sed "s/$anchor/vkCreateComputePipelines(d->device, VK_NULL_HANDLE,/" "$bcdec" > "$out/bcdec-no-cache.c"
build_test "$backend" "$out/bcdec-no-cache.c" "$out/test-no-cache"
check_negative "$out/test-no-cache" "$out/neg-cache.log" \
    'BC variants compile once with session cache: calls=11 uncached=11'
echo '【绿】负对照准确拦截 BC 绕过会话缓存'

# 负对照：只关闭缺省后台预热。显式关闭的首用路径仍可正常解码。
anchor='nvn_plat_flag("nvk_bcdec_prewarm", 1)'
[ "$(grep -Fc "$anchor" "$backend")" -eq 1 ]
sed 's/nvn_plat_flag("nvk_bcdec_prewarm", 1)/nvn_plat_flag("nvk_bcdec_prewarm", 0)/' \
    "$backend" > "$out/backend-no-prewarm.c"
build_test "$out/backend-no-prewarm.c" "$bcdec" "$out/test-no-prewarm"
check_negative "$out/test-no-prewarm" "$out/neg-prewarm.log" \
    'BC compile must start before any upload'
echo '【绿】负对照准确拦截缺省后台预热关闭'
