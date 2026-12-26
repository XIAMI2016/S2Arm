#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单跑用 --desw-batch。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-desw-batch"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=()
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    common_src+=("$repo/$f")
done

build_bin() {
    local inc_dir=$1 backend_c=$2 bin=$3
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -I "$inc_dir" "${inc[@]}" \
        "$repo/android/tests/vk/t_desw_batch.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--wrap=vkGetDeviceProcAddr -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
}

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

build_bin "$repo/android/native/nvn" "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

failed=0
run_cfg() {
    local bin=$1 dq=$2 mode=$3 tag=$4 cases=${5:-5}
    local log="$out/${tag}.log"
    set +e
    S2A_TEST_NVK_DQ="$dq" timeout 180 "$bin" "$mode" 2>&1 | tee "$log"
    local rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || ! grep -q '^device: llvmpipe' "$log" ||
       grep -qE "$validation_diagnostic" "$log" ||
       ! grep -q "desw-batch mode=${mode} dq=${dq} cases=${cases} failures=0" "$log"; then
        echo "【红】desw-batch ${tag}: rc=${rc} or validation/assertion failure" >&2
        failed=1
    fi
}

run_cfg "$out/test" 0 default "dq0-default"
run_cfg "$out/test" 1 default "dq1-default"
run_cfg "$out/test" 1 0 "dq1-off"
run_cfg "$out/test" 1 1 "dq1-on"
for dq in 0 1; do
    for pool in 0 1; do
        run_cfg "$out/test" "$dq" "release-$pool" "dq$dq-release-pool$pool" 3
    done
done

if [ "${S2A_DESW_BATCH_SKIP_MUTATIONS:-0}" != 1 ]; then
    # Mutation 1: drop COMPUTE->TRANSFER barrier in desw_batch_flush -> SyncVal RAW hazard must fire
    echo "【负对照开始】desw-batch mut1: drop COMPUTE->TRANSFER barrier"
    m1="$out/mut1"; mkdir -p "$m1"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$m1/backend_vulkan.c"
    python3 - "$repo/android/native/nvn/backend_vulkan_deswizzle.inc" "$m1/backend_vulkan_deswizzle.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &c2x, 0, NULL);'
assert src.count(old) == 1, 'mut1 anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, '/* mut1 dropped c2x */ (void)c2x;', 1))
PY
    build_bin "$m1" "$m1/backend_vulkan.c" "$m1/test"
    set +e
    (S2A_TEST_NVK_DQ=1 timeout 120 "$m1/test" 1 > "$m1/run.log" 2>&1) 2>/dev/null
    m1_rc=$?
    set -e
    m1_sync=$(grep -c 'SYNC-HAZARD-' "$m1/run.log" || true)
    m1_fail=$(grep -c 'FAIL ' "$m1/run.log" || true)
    if [ "$m1_sync" -eq 0 ] && [ "$m1_fail" -eq 0 ]; then
        echo "【红】mut1 未拦截 (rc=$m1_rc sync=$m1_sync fail=$m1_fail)" >&2
        failed=1
    else
        echo "desw-batch mut1 PASS (rc=$m1_rc sync=$m1_sync fail=$m1_fail)"
    fi
    echo "【负对照结束】"

    # Mutation 2: drop tex_batch_emit_copies before batch_reuse_barrier -> SyncVal WAR / pixel corruption in case4
    echo "【负对照开始】desw-batch mut2: drop tex_batch_emit_copies before scratch reuse"
    m2="$out/mut2"; mkdir -p "$m2"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$m2/backend_vulkan.c"
    python3 - "$repo/android/native/nvn/backend_vulkan_deswizzle.inc" "$m2/backend_vulkan_deswizzle.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'if (c->tb_active && c->tb_n) tex_batch_emit_copies(c);'
assert src.count(old) == 1, 'mut2 anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, '/* mut2 dropped emit */', 1))
PY
    build_bin "$m2" "$m2/backend_vulkan.c" "$m2/test"
    set +e
    (S2A_TEST_NVK_DQ=1 timeout 120 "$m2/test" 1 > "$m2/run.log" 2>&1) 2>/dev/null
    m2_rc=$?
    set -e
    m2_sync=$(grep -c 'SYNC-HAZARD-' "$m2/run.log" || true)
    m2_fail=$(grep -c 'FAIL ' "$m2/run.log" || true)
    if [ "$m2_sync" -eq 0 ] && [ "$m2_fail" -eq 0 ]; then
        echo "【红】mut2 未拦截 (rc=$m2_rc sync=$m2_sync fail=$m2_fail)" >&2
        failed=1
    else
        echo "desw-batch mut2 PASS (rc=$m2_rc sync=$m2_sync fail=$m2_fail)"
    fi
    echo "【负对照结束】"

    # Mutation 3: drop desw_batch_flush in copy_buf_tex_impl -> case5b ordering mismatch must fail
    echo "【负对照开始】desw-batch mut3: drop desw_batch_flush in copy_buf_tex_impl"
    m3="$out/mut3"; mkdir -p "$m3"
    cp "$repo/android/native/nvn/backend_vulkan_deswizzle.inc" "$m3/backend_vulkan_deswizzle.inc"
    python3 - "$repo/android/native/nvn/backend_vulkan.c" "$m3/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'if (!desw && c->desw_n) desw_batch_flush(c);'
assert src.count(old) == 1, 'mut3 anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, '/* mut3 dropped flush */', 1))
PY
    build_bin "$m3" "$m3/backend_vulkan.c" "$m3/test"
    set +e
    (S2A_TEST_NVK_DQ=1 timeout 120 "$m3/test" 1 > "$m3/run.log" 2>&1) 2>/dev/null
    m3_rc=$?
    set -e
    m3_fail=$(grep -c 'case5b:' "$m3/run.log" || true)
    if [ "$m3_rc" -eq 0 ] || [ "$m3_fail" -eq 0 ]; then
        echo "【红】mut3 未拦截 case5b (rc=$m3_rc case5b_fail=$m3_fail)" >&2
        failed=1
    else
        echo "desw-batch mut3 PASS (rc=$m3_rc case5b_fail=$m3_fail)"
    fi
    echo "【负对照结束】"
fi

exit "$failed"
