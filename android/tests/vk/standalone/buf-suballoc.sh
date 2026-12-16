#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 --buf-suballoc。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-buf-suballoc"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_buf_suballoc.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c \
         android/native/nvn/nvn_vk_driver_cache.c android/native/nvn/nvn_vk_bcdec.c runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
wrap=()
for fn in vkGetDeviceProcAddr vkAllocateMemory vkMapMemory vkUnmapMemory vkFreeMemory vkBindBufferMemory vkDestroyBuffer; do
    wrap+=(-Wl,--wrap="$fn")
done
build() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" "${src[@]}" "$1" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$2"
}
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1

backend="$repo/android/native/nvn/backend_vulkan.c"
if [ -n "${S2A_BUFSUB_BASELINE:-}" ]; then
    build "$S2A_BUFSUB_BASELINE" "$out/baseline"
    rc=0
    timeout 30 "$out/baseline" > "$out/baseline.log" 2>&1 || rc=$?
    cat "$out/baseline.log"
    test "$rc" -eq 1
    grep -qx 'FAIL cold allocation/map count' "$out/baseline.log"
    exit 0
fi
build "$backend" "$out/test"
for dq in 0 1; do
    unset S2A_TEST_NVK_DQ
    if [ "$dq" -eq 1 ]; then export S2A_TEST_NVK_DQ=1; fi
    for option in off on; do
        log="$out/dq$dq-$option.log"
        rc=0
        timeout 60 "$out/test" "$option" > "$log" 2>&1 || rc=$?
        cat "$log"
        if [ "$rc" != 0 ] || grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"; then exit 1; fi
        printf '【绿】bufsub DQ=%s %s VVL+SyncVal=0\n' "$dq" "$option"
    done
done

python3 - "$backend" "$out" <<'PY'
from pathlib import Path
import sys

backend, out = map(Path, sys.argv[1:])
source = backend.read_text()
pool = backend.with_name("backend_vulkan_buf_suballoc.inc").read_text()
for name, old, new in (
    ("no-return", "s2a_sub_free(&g_bufsub, block, b->sub_off, b->sub_len);",
     "if (0) s2a_sub_free(&g_bufsub, block, b->sub_off, b->sub_len);"),
    ("unmap-borrowed", "if (b->sub_block1) {", "if (0 && b->sub_block1) {"),
):
    assert pool.count(old) == 1
    (out / f"{name}.inc").write_text(pool.replace(old, new, 1))
    (out / f"{name}.c").write_text(source.replace('"backend_vulkan_buf_suballoc.inc"', f'"{name}.inc"', 1))
PY
unset S2A_TEST_NVK_DQ
for mutation in no-return unmap-borrowed; do
    build "$out/$mutation.c" "$out/$mutation"
    expected='hole reuse after bind rollback'
    if [ "$mutation" = unmap-borrowed ]; then expected='unmap while a slab buffer remains bound'; fi
    rc=0
    timeout 30 "$out/$mutation" > "$out/$mutation.log" 2>&1 || rc=$?
    echo '【负对照开始】'
    cat "$out/$mutation.log"
    echo '【负对照结束】'
    test "$rc" -eq 1
    grep -qx "FAIL $expected" "$out/$mutation.log"
    printf '【绿】bufsub mutation %s caught\n' "$mutation"
done
