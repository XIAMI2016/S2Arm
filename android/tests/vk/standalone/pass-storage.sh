#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，可单跑 --pass-storage。
# 真实 Vulkan 后端，跨遍图形存储写 → 读取。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-pass-storage"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 Vulkan headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
for shader in pass_store_write.frag pass_store_write_color.frag pass_store_write_ind.frag pass_store_read.vert pass_store_read.frag pass_store_read.comp solid_green.frag; do
    "$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
inc=()
for dir in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
sources=(android/tests/vk/t_pass_storage.c graphics/nvn/replay/nvn_unimpl.c
         android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c)
compile_bin() {
    local dst="$1"
    local override_bk="${2:-}"
    local extra_inc=()
    local srcs=()
    if [ -n "$override_bk" ]; then
        extra_inc=(-I "$(dirname "$override_bk")")
    fi
    for src in "${sources[@]}"; do
        if [ -n "$override_bk" ] && [ "$src" = "android/native/nvn/backend_vulkan.c" ]; then
            srcs+=("$override_bk")
        else
            srcs+=("$repo/$src")
        fi
    done
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${extra_inc[@]}" "${inc[@]}" "${srcs[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$dst"
}
compile_bin "$out/test"

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
failed=0
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in vs indirect fs copy cs-noatt-po2 cs-noatt-po0 cs-att-po2 cs-att-po0 cs-ind-att-po2 cs-interleave-po2; do
        log="$out/$arm-dq$dq.log"
        status=0
        timeout 60 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 || status=$?
        if [ "$status" -ne 0 ] || grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log" ||
           ! grep -q "^pass-storage $arm bad=0/[0-9]* failures=0$" "$log"; then
            cat "$log"
            echo "【红】pass-storage DQ=$dq arm=$arm rc=$status"
            failed=1
        else
            grep "^pass-storage $arm " "$log"
            echo "【绿】pass-storage DQ=$dq arm=$arm VUID=0 SYNC-HAZARD=0"
        fi
    done
done
if [ "$failed" -ne 0 ]; then exit 1; fi

echo '【负对照开始】'
run_mut() {
    local name="$1" old="$2" new="$3"
    local mdir="$out/mut-$name"
    mkdir -p "$mdir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$mdir/backend_vulkan.c"
    python3 - "$mdir/backend_vulkan.c" "$old" "$new" <<'PYM'
from pathlib import Path
import sys
p, old, new = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
s = p.read_text()
assert s.count(old) == 1, f'expected 1 match for {old!r}, got {s.count(old)}'
p.write_text(s.replace(old, new))
PYM
    compile_bin "$mdir/test" "$mdir/backend_vulkan.c"
}

unset S2A_TEST_NVK_DQ
run_mut skip-gstore-cs-bar \
    '    } else if (c->gstore_cs_dirty) {' \
    '    } else if (0 && c->gstore_cs_dirty) {'
for arm in cs-noatt-po2 cs-att-po2 cs-att-po0 cs-interleave-po2; do
    mlog="$out/mut-skip-gstore-cs-bar/$arm.log"
    mrc=0
    timeout 60 "$out/mut-skip-gstore-cs-bar/test" "$out/shaders" "$arm" > "$mlog" 2>&1 || mrc=$?
    if [ "$mrc" -lt 124 ] &&
       grep -qE 'Validation Error: \[ SYNC-HAZARD-READ-AFTER-WRITE \]' "$mlog" &&
       grep -q 'VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT' "$mlog"; then
        echo "【绿】负对照 skip-gstore-cs-bar arm=$arm 命中 SyncVal CS RAW（rc=${mrc}）"
    else
        cat "$mlog"
        echo "【红】负对照 skip-gstore-cs-bar arm=$arm 未命中 SyncVal CS RAW（rc=${mrc}）"
        failed=1
    fi
done

run_mut drop-cs-ind-stage \
    '                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,' \
    '                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,'
mlog="$out/mut-drop-cs-ind-stage/cs-ind-att-po2.log"
mrc=0
timeout 60 "$out/mut-drop-cs-ind-stage/test" "$out/shaders" cs-ind-att-po2 > "$mlog" 2>&1 || mrc=$?
if [ "$mrc" -lt 124 ] &&
   grep -qE 'Validation Error: \[ SYNC-HAZARD-READ-AFTER-WRITE \]' "$mlog" &&
   grep -q 'vkCmdDispatchIndirect()' "$mlog" &&
   grep -q 'VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT' "$mlog"; then
    echo "【绿】负对照 drop-cs-ind-stage arm=cs-ind-att-po2 命中 SyncVal INDIRECT RAW（rc=${mrc}）"
else
    cat "$mlog"
    echo "【红】负对照 drop-cs-ind-stage arm=cs-ind-att-po2 未命中 SyncVal INDIRECT RAW（rc=${mrc}）"
    failed=1
fi
exit "$failed"
