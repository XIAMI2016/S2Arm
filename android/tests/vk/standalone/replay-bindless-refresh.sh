#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档执行 standalone/*.sh，定向用 --replay-bindless-refresh。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-bindless-refresh"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/pool_table.comp" -o "$out/shaders/pool_table.comp.spv"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=()
for f in android/tests/vk/t_replay_bindless_refresh.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c \
         graphics/nvn/gfx/nvn/nvn_dirty.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c \
         android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c \
         android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/tex/nvn_deswizzle.c; do
    src+=("$repo/$f")
done
compile() {
    local res=$1 binary=$2
    "${CC:-cc}" -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" "$res" \
        -Wl,--gc-sections -Wl,--wrap=nvn_gpu_pool_create -Wl,--wrap=nvn_gpu_pool_update -lvulkan -lpthread -lm -o "$binary"
}
res="$repo/graphics/nvn/replay/rp_res.c"
compile "$res" "$out/test"

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in 0 1; do
        log="$out/dq$dq-arm$arm.log"
        if ! timeout 90 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 ||
           ! grep -q "bindless-refresh Vulkan enabled=$arm failures=0" "$log" ||
           grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
            cat "$log"
            exit 1
        fi
        grep '^bindless-refresh ' "$log"
    done
    log="$out/dq$dq-upload-recovery.log"
    if ! timeout 90 "$out/test" "$out/shaders" 1 --upload-recovery > "$log" 2>&1 ||
       ! grep -q 'bindless-refresh Vulkan enabled=1 failures=0' "$log" ||
       grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        cat "$log"
        exit 1
    fi
    grep '^bindless-refresh ' "$log"
done

# 编译单独的撤回版本，每轮只撤掉一处生产守卫。
python3 - "$res" "$repo/graphics/nvn/replay/rp_tex_bytes.inc" "$out" <<'PYTHON'
from pathlib import Path
import sys

src, byte_inc, out = map(Path, sys.argv[1:])
core = src.read_text()
for old, new in (
    ("if (old > 0 && n > 0) {",
     'if (old > 0 && n > 0 && !getenv("S2A_TEST_WITHDRAW_POOL_GROW")) {'),
    ("if (g_pool_delta_on == 1) pool_image_wake_locked(x->g);",
     'if (g_pool_delta_on == 1 && !getenv("S2A_TEST_WITHDRAW_POOL_WAKE")) pool_image_wake_locked(x->g);'),
    ('    atomic_fetch_add_explicit(&g_pool_backing_gen, 1, memory_order_relaxed);',
     '    if (!getenv("S2A_TEST_WITHDRAW_POOL_ABORT")) atomic_fetch_add_explicit(&g_pool_backing_gen, 1, memory_order_relaxed);'),
):
    if core.count(old) != 1:
        raise SystemExit(f"bindless-refresh mutation anchor changed: {old}")
    core = core.replace(old, new)
# _GNU_SOURCE 要在一切系统头之前（rp_res.c 首行定义它；先插的 stdlib.h 会把 glibc 特性锁成非 GNU，经 rp_tex_pre.inc → rp_cpu_peek.h 的 process_vm_readv 就成隐式声明）
(out / "rp_res_withdrawn.c").write_text("#define _GNU_SOURCE 1\n#include <stdlib.h>\n" + core)
byte_src = byte_inc.read_text()
publish = '    atomic_fetch_add_explicit(&g_pool_backing_gen, 1, memory_order_release);'
if byte_src.count(publish) != 1:
    raise SystemExit("bindless-refresh async failure mutation anchor changed")
(out / byte_inc.name).write_text(byte_src.replace(publish, '    if (!getenv("S2A_TEST_WITHDRAW_POOL_ASYNC")) ' + publish.lstrip()))
PYTHON
compile "$out/rp_res_withdrawn.c" "$out/test-withdrawn"
unset S2A_TEST_NVK_DQ
for guard in GROW WAKE; do
    rc=0
    log="$out/withdraw-$guard.log"
    env "S2A_TEST_WITHDRAW_POOL_$guard=1" timeout 90 "$out/test-withdrawn" "$out/shaders" 1 > "$log" 2>&1 || rc=$?
    case "$guard" in
        GROW) finding='unrelated-grow pixels=7/7 image-builds=2 image-patches=0'; assertion='unrelated pool growth';;
        WAKE) finding='cpu-write pixels=5/7 image-builds=1 image-patches=0'; assertion='CPU-written slot';;
    esac
    if [ "$rc" -ne 1 ] ||
       ! grep -qF "bindless-refresh $finding" "$log" ||
       ! grep -qE "^FAIL .*${assertion}" "$log" ||
       grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        cat "$log"
        exit 1
    fi
    echo "撤回 $guard 负控实测：$finding"
done
for guard in ABORT ASYNC; do
    case "$guard" in
        ABORT) label=pre-abort-recovery;;
        ASYNC) label=async-failure-recovery;;
    esac
    rc=0
    log="$out/withdraw-$guard.log"
    env "S2A_TEST_WITHDRAW_POOL_$guard=1" timeout 90 "$out/test-withdrawn" "$out/shaders" 1 --upload-recovery > "$log" 2>&1 || rc=$?
    if [ "$rc" -ne 1 ] ||
       ! grep -qF "bindless-refresh $label pixels=5/7" "$log" ||
       ! grep -qE "^FAIL .*${label} must re-upload" "$log" ||
       grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        cat "$log"
        exit 1
    fi
    echo "撤回 $guard 负控实测：$label 只读对 5/7 像素"
done
echo '【绿】整池窗口按范围增量、CPU 写后实际采样、首次读取与撤回负控，DQ 两档 VVL/SyncVal 0'
