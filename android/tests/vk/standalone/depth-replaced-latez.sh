#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 门禁间接：android/tests/vk/run.sh 默认档跑 standalone/*.sh；单独运行 --depth-replaced-latez
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-depth-replaced-latez"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ]
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.spv"
sed 's/, 0.0, 1.0)/, 0.5, 1.0)/' "$repo/android/native/nvn/blit_shaders/fullscreen.vert" > "$out/equal.vert"
"$glslc" --target-env=vulkan1.1 "$out/equal.vert" -o "$out/shaders/equal.spv"
sed 's/, 0.0, 1.0)/, 0.75, 1.0)/' "$repo/android/native/nvn/blit_shaders/fullscreen.vert" > "$out/far.vert"
"$glslc" --target-env=vulkan1.1 "$out/far.vert" -o "$out/shaders/far.spv"
cat > "$out/writer.frag" <<'GLSL'
#version 450
void main() { gl_FragDepth = 0.5; }
GLSL
cat > "$out/consumer.frag" <<'GLSL'
#version 450
layout(location=0) out vec4 color;
void main() { color = vec4(1); }
GLSL
cat > "$out/early.frag" <<'GLSL'
#version 450
layout(early_fragment_tests) in;
layout(location=0) out vec4 color;
void main() { color = vec4(1); }
GLSL
cat > "$out/effects.frag" <<'GLSL'
#version 450
layout(set=0,binding=0,std430) buffer Counter { uint n; };
layout(location=0) out vec4 color;
void main() { atomicAdd(n, 1); color = vec4(1); }
GLSL
for shader in writer consumer early effects; do
    "$glslc" --target-env=vulkan1.1 "$out/$shader.frag" -o "$out/shaders/$shader.spv"
done
field=0
if grep -q 'uint8_t late_depth;' "$repo/graphics/nvn/gfx/nvn/nvn_backend.h"; then field=1; fi
build() {
    local binary=$1 backend=$2
    local inc=(-I "$backend")
    for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
    local src=("$repo/android/tests/vk/t_depth_replaced_latez.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" "$backend/backend_vulkan.c")
    for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_TEST_DEPTH_LATEZ_FIELD="$field" \
        "${inc[@]}" "${src[@]}" -Wl,--wrap=vkCreateShaderModule -Wl,--wrap=vkCreateGraphicsPipelines \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/$binary"
}
build test "$repo/android/native/nvn"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_VALIDATE_SYNC=1
failed=0
for dq in 0 1; do
    set +e
    timeout 120 "$out/test" "$out/shaders" "$dq" 2>&1 | tee "$out/dq$dq.log"
    rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || grep -qE 'Validation Error|VUID-' "$out/dq$dq.log" || ! grep -q 'failures=0' "$out/dq$dq.log"; then
        echo "【红】depth-replaced-latez DQ=$dq rc=$rc 或有验证错误" >&2
        failed=1
    fi
done
set +e
timeout 120 "$out/test" "$out/shaders" 0 1 2>&1 | tee "$out/diag.log"
rc=${PIPESTATUS[0]}
set -e
if [ "$rc" -ne 0 ] || grep -qE 'Validation Error|VUID-' "$out/diag.log" || ! grep -q 'failures=0' "$out/diag.log"; then
    echo "【红】depth-replaced-latez diag=1 rc=$rc 或有验证错误" >&2
    failed=1
fi
# Each mutant keeps the Vulkan commands valid but breaks one policy guarantee.
if [ "$field" = 1 ] && [ "$failed" = 0 ]; then
    mutate() {
        local name=$1 file=$2 old=$3 new=$4 expected=$5 diag_arg=${6:-0}
        local dir="$out/mut/$name"
        mkdir -p "$dir"
        cp "$repo/android/native/nvn/"backend_vulkan*.{c,inc,h} "$dir/"
        python3 - "$dir/$file" "$old" "$new" <<'PYM'
import sys
from pathlib import Path
p, old, new = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
data = p.read_text()
if data.count(old) != 1:
    sys.exit(f"mutation anchor must match once: {old}")
p.write_text(data.replace(old, new))
PYM
        build "mut-$name" "$dir"
        echo "【负对照开始】$name"
        set +e
        timeout 120 "$out/mut-$name" "$out/shaders" 0 "$diag_arg" > "$out/mut-$name.log" 2>&1
        local rc=$?
        set -e
        [ "$rc" -ne 1 ] || grep -Fx "FAIL $expected" "$out/mut-$name.log" || true
        echo "【负对照结束】"
        if [ "$rc" -ne 1 ] || grep -qE 'Validation Error|VUID-' "$out/mut-$name.log" ||
            ! grep -Fxq "FAIL $expected" "$out/mut-$name.log"; then
            tail -n 30 "$out/mut-$name.log"
            echo "【红】depth-replaced-latez negative $name rc=$rc 或红点错误" >&2
            failed=1
        else
            echo "PASS: depth-replaced-latez 负对照 $name 命中 $expected"
        fi
    }
    mutate writer backend_vulkan_late_depth.inc \
        '(fs->late_depth_facts & NVK_FS_WRITES_DEPTH))' \
        '!(fs->late_depth_facts & NVK_FS_WRITES_DEPTH))' \
        'pending producer selects consumer variant'
    mutate publish backend_vulkan.c \
        $'\n                late_depth_publish(c);' \
        $'\n                (void)late_depth_publish;' \
        'submitted producer selects consumer variant'
    mutate full-clear backend_vulkan_late_depth.inc \
        'if (area.extent.width == (mw ? mw : 1) && area.extent.height == (mh ? mh : 1))' \
        'if (area.extent.width > mw && area.extent.height > mh)' \
        'whole render-pass clear removes mark'
    mutate partial-clear backend_vulkan_late_depth.inc \
        'if (area.extent.width == (mw ? mw : 1) && area.extent.height == (mh ? mh : 1))' \
        'if (area.extent.width <= mw && area.extent.height <= mh)' \
        'partial clear keeps mark'
    mutate shader backend_vulkan_late_depth.inc \
        'if (!fs || !fs->late_depth_safe)' \
        'if (!fs)' \
        'storage side effects exempt'
    mutate depth-blit backend_vulkan_depth_blit.inc \
        '    vkCmdPushConstants(c->cb, g_dsb.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36, &push); vkCmdDraw(c->cb, 3, 1, 0, 0);
    late_depth_record(c, d, dv->base_level, 1, dv->base_layer, 1, 1);' \
        '    vkCmdPushConstants(c->cb, g_dsb.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36, &push); vkCmdDraw(c->cb, 3, 1, 0, 0);' \
        'pending depth_blit selects consumer variant'
    mutate depth-resolve-msaa backend_vulkan_depth_blit.inc \
        '    vkCmdPushConstants(c->cb, g_dsb.ms_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36, &push);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    late_depth_record(c, d, dv->base_level, 1, dv->base_layer, 1, 1);' \
        '    vkCmdPushConstants(c->cb, g_dsb.ms_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36, &push);
    vkCmdDraw(c->cb, 3, 1, 0, 0);' \
        'pending depth_resolve_msaa selects consumer variant'
    mutate skip-state-mask backend_vulkan_late_depth.inc \
        '            if (ds->st) mask |= NVN_GPU_LATEZ_SKIP_STENCIL;' \
        '            (void)0;' \
        'diag skip_state_mask stencil bit' \
        1
fi
[ "$failed" -ne 0 ] || echo '【绿】depth-replaced-latez DQ 两臂、diag 诊断及八项变异验证通过'
exit "$failed"
