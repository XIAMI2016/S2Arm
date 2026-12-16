#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配逐个运行。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-clear-transfer"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
for shader in tri3.vert solid_green.frag; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
inc=(-I "$repo" -I "$repo/build/c883-ndk")
for d in android/tests/vkhost android/tests/vk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_clear_transfer.c")
for f in graphics/nvn/replay/{rp_exec,rp_split,rp_entry,rp_pass,rp_res,rp_buf,rp_draw,rp_present,rp_copy_t2b,rp_draw_tex,rp_clear_tex}.c graphics/nvn/gfx/nvn/nvn_dirty.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c; do
    src+=("$repo/$f")
done
build() {
    local binary=$1
    shift
    cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "$@" \
        -Wl,--gc-sections -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=nvn_gpu_format_caps -lvulkan -lpthread -lm -o "$binary"
}
build "$out/test" "${src[@]}"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in default no-delay no-cap 00 10 01 11; do
        log="$out/dq-$dq-arm-$arm.log"
        if ! timeout 90 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 ||
           grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log" ||
           ! grep -q '^clear-xfer pixels=13312 bad=0 .*unimpl=0' "$log"; then
            cat "$log"
            exit 1
        fi
        grep '^clear-xfer ' "$log"
        echo "PASS clear-xfer DQ=$dq arm=$arm VUID=0 SYNC-HAZARD=0"
    done
done
# 像素可能恰好保留后写值；移除同底图检查，必须由同步校验抓到两笔清除的写后写。
backend="$repo/android/native/nvn/backend_vulkan.c"
mutant="$out/backend-no-image-check.c"
python3 - "$backend" "$mutant" <<'MUTATE'
from pathlib import Path
import sys

source, target = map(Path, sys.argv[1:])
text = source.read_text()
guard = "if (items[j].view->tex->image == v->tex->image) batch = 0;"
assert text.count(guard) == 1
target.write_text(text.replace(guard, "if (items[j].view->tex->image == v->tex->image) break;"))
MUTATE
build "$out/test-no-image-check" "${src[@]/$backend/$mutant}"
log="$out/no-image-check.log"
unset S2A_TEST_NVK_DQ
if ! timeout 90 "$out/test-no-image-check" "$out/shaders" 11 > "$log" 2>&1 ||
   ! grep -Fq 'SYNC-HAZARD-WRITE-AFTER-WRITE' "$log" ||
   ! grep -Eq 'vkCmdClearColorImage.*previously written by another vkCmdClearColorImage' "$log"; then
    cat "$log"
    exit 1
fi
echo '【负对照开始】'
grep -Fo -m1 'SYNC-HAZARD-WRITE-AFTER-WRITE' "$log"
echo '【负对照结束】'
echo 'PASS clear-xfer 同 VkImage 防重负控命中 vkCmdClearColorImage 写后写'
