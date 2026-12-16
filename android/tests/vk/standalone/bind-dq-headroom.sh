#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bind-dq-headroom"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=()
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do
    common_src+=("$repo/$f")
done

build_bin() {
    local inc_dir=$1 backend_c=$2 bin=$3
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_STG_HEADROOM_TEST=1 \
        -I "$inc_dir" "${inc[@]}" \
        "$repo/android/tests/vk/t_bind_dq_headroom_vk.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
}

build_bin "$repo/android/native/nvn" "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
validation_diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'

failed=0
set +e
timeout 120 "$out/test" 2>&1 | tee "$out/pos.log"
pos_rc=${PIPESTATUS[0]}
set -e
if [ "$pos_rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$out/pos.log" ||
   ! grep -Fxq 'bind-dq-headroom cases=6 failures=0' "$out/pos.log"; then
    echo "【红】bind-dq-headroom 正控失败（rc=${pos_rc}）" >&2
    failed=1
else
    echo "bind-dq-headroom 正控 PASS（Lavapipe + VVL + SyncVal 0 错，6/6 绿）"
fi

run_mut() {
    local id=$1 file=$2 old=$3 new=$4 expect=$5
    local mdir="$out/mut-${id}"
    mkdir -p "$mdir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$mdir/backend_vulkan.c"
    cp "$repo/android/native/nvn/nvn_vk_dq.inc" "$mdir/nvn_vk_dq.inc"
    cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mdir/backend_vulkan_tex_pool.inc"
    python3 - "$mdir/$file" "$old" "$new" <<'PY'
import sys
p, old, new = sys.argv[1], sys.argv[2], sys.argv[3]
src = open(p, 'r', encoding='utf-8').read()
assert src.count(old) == 1, f'anchor count={src.count(old)} in {p}'
open(p, 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
    build_bin "$mdir" "$mdir/backend_vulkan.c" "$mdir/test"
    echo "【负对照开始】bind-dq-headroom ${id}（预期断言 ${expect} 拦截）"
    set +e
    (timeout 120 "$mdir/test" > "$mdir/run.log" 2>&1) 2>/dev/null
    local mrc=$?
    set -e
    if [ "$mrc" -eq 0 ] || ! grep -q "$expect" "$mdir/run.log" || grep -qE "$validation_diagnostic" "$mdir/run.log"; then
        echo "【红】bind-dq-headroom 负控 ${id} 未按预期拦截（rc=${mrc}）" >&2
        cat "$mdir/run.log" >&2
        failed=1
    else
        echo "bind-dq-headroom 负控 ${id} PASS（rc=${mrc}，命中 ${expect}）"
    fi
    echo "【负对照结束】"
}

run_mut M1-prewarm-32 backend_vulkan.c \
    'enum { SEGPOOL_STG_BIG_N = 256, SEG_PREWARM_STG_HEADROOM_N = 192, SEGPOOL_Q_N = 24, REPORT_TS_PREWARM_N = 2 };' \
    'enum { SEGPOOL_STG_BIG_N = 256, SEG_PREWARM_STG_HEADROOM_N = 32, SEGPOOL_Q_N = 24, REPORT_TS_PREWARM_N = 2 };' \
    'c1 default prewarm want 192/192'

run_mut M2-drop-budget-guard backend_vulkan.c \
    'if (avail < need_bytes * 3ull) {' \
    'if (0 && avail < need_bytes * 3ull) {' \
    'c4 budget 18MiB clamp want 24/24'

run_mut M3-fill-tab-1024 nvn_vk_dq.inc \
    'g_fill_mask = nvn_plat_flag("nvk_bind_dq_headroom", 1) ? (FILL_TAB - 1) : (FILL_TAB_BASE - 1);' \
    'g_fill_mask = FILL_TAB_BASE - 1;' \
    'c1 default FILL_TAB want 2048'

run_mut M4-drop-dq-timed nvn_vk_dq.inc \
    'if (h->op < OP_N) {' \
    'if (0 && h->op < OP_N) { (void)dt;' \
    'c6b top3 missing fill OP'

exit "$failed"
