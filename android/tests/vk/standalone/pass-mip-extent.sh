#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 的 standalone/*.sh 默认档。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-pass-mip-extent"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
test -f "$repo/build/c883-ndk/vulkan/vulkan_core.h"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_pass_mip_extent.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c; do
    src+=("$repo/$f")
done
build() {   # build <输出> <backend_vulkan.c 路径>
    local bin=$1 backend=$2 s=() f
    for f in "${src[@]}"; do [ "$f" = "$repo/android/native/nvn/backend_vulkan.c" ] && s+=("$backend") || s+=("$f"); done
    cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${s[@]}" \
        -Wl,--gc-sections -Wl,--wrap=clock_gettime -lvulkan -lpthread -lm -o "$bin"
}
build "$out/test" "$repo/android/native/nvn/backend_vulkan.c"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
. "$repo/android/tests/vk/profile_env.sh"
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for profile in 0 1; do
        log="$out/dq$dq-prof$profile.log"
        S2A_TEST_PASS_PROF="$profile" timeout 120 "$out/test" >"$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
        grep -Fx "pass profile=$profile cases=12 clocks=$((profile * 27))" "$log"
        grep -Fx 'pass-mip-extent cases=12 failures=0' "$log"
    done
done
# 负对照：开通道计时只在第一阶段取钟 / 不累计成统计行，关→开→关用例必须红在各自的断言上。
# 变异副本放在 build 下，相对包含经 -I android/native/nvn 解析，源码树不动。
mutant() {   # mutant <名> <原文> <替换> <期望红行>
    local name=$1 old=$2 new=$3 want=$4 mdir="$out/mut-$1"
    mkdir -p "$mdir"
    local text rest
    text=$(<"$repo/android/native/nvn/backend_vulkan.c")
    rest=${text//"$old"/}
    [ $(( (${#text} - ${#rest}) / ${#old} )) = 1 ] || { echo "【红】变异锚点不唯一或缺失：$old"; exit 1; }
    printf '%s\n' "${text/"$old"/"$new"}" >"$mdir/backend_vulkan.c"
    build "$mdir/test" "$mdir/backend_vulkan.c"
    unset S2A_TEST_NVK_DQ
    if S2A_TEST_PASS_PROF=0 timeout 120 "$mdir/test" >"$mdir/run.log" 2>&1; then
        echo "【红】负对照 $name 没红"; cat "$mdir/run.log"; exit 1
    fi
    grep -F "$want" "$mdir/run.log" || { echo "【红】负对照 $name 没红在：$want"; cat "$mdir/run.log"; exit 1; }
}
echo '【负对照开始】'
mutant step-first-only '#define PBP_STEP(i) do { if (pbp_on) {' '#define PBP_STEP(i) do { if (pbp_on && (i) == 0) {' \
    'pass profile toggle segment=2 prof=1 expected clocks=3072 got=1024'
mutant no-finish '    if (pbp_on) pass_prof_finish();' '    if (pbp_on && 0) pass_prof_finish();' \
    'pass profile toggle segment=2 expected stat lines=1 got=0'
echo '【负对照结束】'
