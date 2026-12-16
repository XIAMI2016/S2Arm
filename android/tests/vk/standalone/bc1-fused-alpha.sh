#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单跑用 --bc1-fused-alpha。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
out="$repo/build/vk-bc1-fused-alpha"
mkdir -p "$out"
build="$out/src"; rm -rf "$build"; mkdir -p "$build"   # 固定目录：生成的源在这里编，随机目录名会进编译缓存的键，每档都重编
trap 'rm -rf "$build"' EXIT

"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/samp_at.comp" -o "$build/samp_at.comp.spv"
spirv-val --target-env vulkan1.1 "$build/samp_at.comp.spv"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
sources=("$repo/android/tests/vk/t_bc1_fused_alpha.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    sources+=("$repo/$f")
done
compile() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
        "${inc[@]}" "${sources[@]}" "$1" -Wl,--gc-sections -Wl,--wrap=nvn_deswizzle \
        -lvulkan -lpthread -lm -o "$build/test"
}

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
export S2A_VK_BC_DECODE=force
run() {
    local dq="$1"
    shift
    if [ "$dq" = 0 ]; then
        env -u S2A_TEST_NVK_DQ timeout 180 "$build/test" "$build" "$@"
    else
        S2A_TEST_NVK_DQ=1 timeout 180 "$build/test" "$build" "$@"
    fi
}
no_validation_errors() {
    grep -q '^device: llvmpipe' "$1" && ! grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$1"
}

backend="$repo/android/native/nvn/backend_vulkan.c"
compile "${S2A_BC1_FUSED_BASELINE:-$backend}"
if [ -n "${S2A_BC1_FUSED_BASELINE:-}" ]; then
    rc=0
    run 0 > "$out/baseline.log" 2>&1 || rc=$?
    cat "$out/baseline.log"
    exit "$rc"
fi
for dq in 0 1; do
    for mode in default off; do
        opt=()
        [ "$mode" = default ] || opt+=(--off)
        log="$out/dq-$dq-$mode.log"
        rc=0
        run "$dq" "${opt[@]}" > "$log" 2>&1 || rc=$?
        if [ "$rc" != 0 ] || ! no_validation_errors "$log" || ! grep -qx 'bc1-fused-alpha: failures=0' "$log"; then
            cat "$log"; exit 1
        fi
        grep -E '^device:|^BC1 fused |^bc1-fused-alpha:' "$log"
        echo "【绿】BC1 融合搬运与透明判定 DQ=$dq ${mode}，VVL/SyncVal 0 错"
    done
done

cp "$backend" "$build/backend_vulkan.c"
for mutation in skip-second equal-is-opaque; do
    python3 - "$backend" "$build" "$mutation" <<'PYM'
from pathlib import Path
import sys

backend, out, mutation = sys.argv[1:]
name, old, new = {
    "skip-second": (
        "backend_vulkan_bc1_snapshot.inc",
        "(!full || bc1_astc_block_opaque(block[2], block[3]))",
        "1",
    ),
    "equal-is-opaque": (
        "backend_vulkan_bc1_astc.inc",
        "return (endpoints & 0xffffu) > (endpoints >> 16) ||",
        "return (endpoints & 0xffffu) >= (endpoints >> 16) ||",
    ),
}[mutation]
text = Path(backend).with_name(name).read_text()
assert text.count(old) == 1, mutation
(Path(out) / name).write_text(text.replace(old, new))
PYM
    compile "$build/backend_vulkan.c"
    log="$out/$mutation.log"
    rc=0
    run 1 > "$log" 2>&1 || rc=$?
    if [ "$mutation" = skip-second ]; then
        assertion='alpha classification mismatch: second'
    else
        assertion='alpha classification mismatch: half-tail'
    fi
    if [ "$rc" != 1 ] || ! no_validation_errors "$log" || ! grep -q "$assertion" "$log"; then
        cat "$log"; exit 1
    fi
    echo "【负对照开始】${mutation}"
    grep -m 1 "$assertion" "$log"
    echo '【负对照结束】'
    rm -f "$build/backend_vulkan_bc1_snapshot.inc" "$build/backend_vulkan_bc1_astc.inc"
done
