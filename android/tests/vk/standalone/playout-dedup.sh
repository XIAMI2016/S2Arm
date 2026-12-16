#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 的 standalone/*.sh 默认档。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-playout-dedup"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
test -f "$repo/build/c883-ndk/vulkan/vulkan_core.h"

glslc_bin=${GLSLC:-glslc}
cat > "$out/shaders/fs_tri.vert" <<'GLSL'
#version 450
void main() {
    vec2 p = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
GLSL
cat > "$out/shaders/ubo0_pc16.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform U0 { vec4 col; } u0;
layout(push_constant) uniform PC { vec4 mul; } pc;
layout(location = 0) out vec4 o;
void main() { o = u0.col * pc.mul; }
GLSL
cat > "$out/shaders/s0u_s1b.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform U0 { vec4 col; } u0;
layout(set = 1, binding = 0) readonly buffer S1 { vec4 add; } s1;
layout(push_constant) uniform PC { vec4 mul; } pc;
layout(location = 0) out vec4 o;
void main() { o = u0.col * pc.mul + s1.add; }
GLSL
cat > "$out/shaders/s0u_s1u.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform U0 { vec4 col; } u0;
layout(set = 1, binding = 0) uniform U1 { vec4 add; } u1;
layout(push_constant) uniform PC { vec4 mul; } pc;
layout(location = 0) out vec4 o;
void main() { o = u0.col * pc.mul + u1.add; }
GLSL
cat > "$out/shaders/s0u_s1u_pc32.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform U0 { vec4 col; } u0;
layout(set = 1, binding = 0) uniform U1 { vec4 add; } u1;
layout(push_constant) uniform PC { vec4 mul; vec4 bias; } pc;
layout(location = 0) out vec4 o;
void main() { o = u0.col * pc.mul + u1.add + pc.bias; }
GLSL
cat > "$out/shaders/cs_fill.comp" <<'GLSL'
#version 450
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) buffer Out { uint v[]; } outb;
layout(push_constant) uniform PC { uint val; } pc;
void main() { outb.v[gl_GlobalInvocationID.x] = pc.val; }
GLSL
cat > "$out/shaders/solid_red.frag" <<'GLSL'
#version 450
layout(location = 0) out vec4 o;
void main() { o = vec4(1.0, 0.0, 0.0, 1.0); }
GLSL
cat > "$out/shaders/tbuf_ro.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform samplerBuffer tb;
layout(location = 0) out vec4 o;
void main() { o = texelFetch(tb, 0); }
GLSL
cat > "$out/shaders/tbuf_img.comp" <<'GLSL'
#version 450
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, rgba8) uniform imageBuffer ib;
void main() { imageStore(ib, 0, vec4(1.0, 0.0, 0.0, 1.0)); }
GLSL

for s in fs_tri.vert ubo0_pc16.frag s0u_s1b.frag s0u_s1u.frag s0u_s1u_pc32.frag cs_fill.comp solid_red.frag tbuf_ro.frag tbuf_img.comp; do
    "$glslc_bin" --target-env=vulkan1.1 "$out/shaders/$s" -o "$out/shaders/$s.spv"
done

inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_playout_dedup.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c \
         graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c; do
    src+=("$repo/$f")
done

build() {
    local bin=$1 backend=$2
    printf '#include "%s"\n' "$backend" > "$bin.c"
    cat >> "$bin.c" <<'C'
VkPipelineLayout fixture_pipe_layout(nvn_gpu_pipe p) { return p ? p->layout : VK_NULL_HANDLE; }
int fixture_pipe_texel_binds(nvn_gpu_pipe p) { return p ? (int)p->texel_binds : 0; }
int fixture_test_playout_reordered_pr(void) {
    VkPushConstantRange pr_a[2] = {
        {VK_SHADER_STAGE_VERTEX_BIT, 0, 16},
        {VK_SHADER_STAGE_FRAGMENT_BIT, 16, 16},
    };
    VkPushConstantRange pr_b[2] = {
        {VK_SHADER_STAGE_FRAGMENT_BIT, 16, 16},
        {VK_SHADER_STAGE_VERTEX_BIT, 0, 16},
    };
    VkResult vr1 = VK_SUCCESS, vr2 = VK_SUCCESS;
    struct pipe_lay *la = playout_get(0, 0, NULL, 2, pr_a, &vr1);
    struct pipe_lay *lb = playout_get(0, 0, NULL, 2, pr_b, &vr2);
    return la && lb && vr1 == VK_SUCCESS && vr2 == VK_SUCCESS && la == lb && la->layout == lb->layout;
}
C
    cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "$bin.c" "${src[@]}" \
        -Wl,--gc-sections \
        -Wl,--wrap=vkCreatePipelineLayout \
        -Wl,--wrap=vkDestroyPipelineLayout \
        -Wl,--wrap=vkGetDeviceProcAddr \
        -lvulkan -lpthread -lm -o "$bin"
}

build "$out/test" "$repo/android/native/nvn/backend_vulkan.c"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'

for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for mode in enabled off; do
        args=("$out/shaders")
        if [ "$mode" = off ]; then args+=(--off); fi
        log="$out/dq-$dq-$mode.log"
        timeout 120 "$out/test" "${args[@]}" > "$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE "$diagnostic" "$log"; then cat "$log"; exit 1; fi
        grep -E '^PLAYOUT |^playout dedup fixture' "$log"
        echo "【绿】playout dedup DQ=${dq} ${mode}，VVL + SyncVal 0 错 0 告警"
    done
done

echo '【负对照开始】'
for mutation in neg-disable-playout-dedup neg-disable-prefix-compat neg-disable-bound-skip neg-tensor-kernel-invalidate; do
    dir="$out/$mutation"
    mkdir -p "$dir"
    if [ "$mutation" = "neg-tensor-kernel-invalidate" ]; then
        cp "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c"
        python3 - "$repo/android/native/nvn/backend_vulkan_easu.inc" "$dir/backend_vulkan_easu.inc" <<'PYM'
from pathlib import Path
import sys

src, dst = sys.argv[1:]
old = '    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); cmd_desc_invalidate(c, 3); c->desc_point = 0;   // 绑定 / 推常量被这一核改过：下一笔绘制 / 派发全部重发'
new = '    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); c->desc_point = 0;   // 绑定 / 推常量被这一核改过：下一笔绘制 / 派发全部重发'
s = Path(src).read_text(encoding="utf-8")
assert s.count(old) == 1, f"neg-tensor-kernel-invalidate: anchor count={s.count(old)}"
Path(dst).write_text(s.replace(old, new, 1), encoding="utf-8")
PYM
    else
        python3 - "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c" "$mutation" <<'PYM'
from pathlib import Path
import sys

src, dst, mutation = sys.argv[1:]
old, new = {
    "neg-disable-playout-dedup": (
        '    g.playout_dedup = nvn_plat_flag("nvk_playout_dedup", 1) != 0;',
        '    g.playout_dedup = 0;',
    ),
    "neg-disable-prefix-compat": (
        '        if (a->dsl[s] != b->dsl[s]) break;\n        mask |= 1u << s;',
        '        (void)s; break;',
    ),
    "neg-disable-bound-skip": (
        '        const uint32_t need_mask = all_mask & ~match_mask;\n        if (!need_mask) {',
        '        const uint32_t raw_need_ = all_mask & ~match_mask;\n        const uint32_t need_mask = raw_need_ ? raw_need_ : all_mask;\n        if (!need_mask) {',
    ),
}[mutation]
s = Path(src).read_text(encoding="utf-8")
assert s.count(old) == 1, f"{mutation}: anchor count={s.count(old)}"
Path(dst).write_text(s.replace(old, new, 1), encoding="utf-8")
PYM
    fi
    build "$dir/test" "$dir/backend_vulkan.c"
    rc=0
    S2A_TEST_NVK_DQ=1 timeout 120 "$dir/test" "$out/shaders" > "$dir/run.log" 2>&1 || rc=$?
    if [ "$mutation" = "neg-tensor-kernel-invalidate" ]; then
        if ! grep -Fq 'VUID-vkCmdDispatch-None-08600' "$dir/run.log"; then
            echo "expected target VUID-vkCmdDispatch-None-08600 on $mutation" >&2
            cat "$dir/run.log"
            exit 1
        fi
        if grep -qE 'SYNC-HAZARD-' "$dir/run.log"; then
            echo "unexpected SyncVal error on $mutation" >&2
            cat "$dir/run.log"
            exit 1
        fi
        bad_vuid=$(grep -oE 'VUID-[A-Za-z0-9_-]+' "$dir/run.log" | grep -Fv 'VUID-vkCmdDispatch-None-08600' | head -n 1 || true)
        if [ -n "$bad_vuid" ]; then
            echo "unexpected non-target VUID [$bad_vuid] on $mutation" >&2
            cat "$dir/run.log"
            exit 1
        fi
    else
        if grep -qE "$diagnostic" "$dir/run.log"; then cat "$dir/run.log"; exit 1; fi
    fi
    case "$mutation" in
        neg-disable-playout-dedup) expected='^FAIL .*shared pipeline layout deduplicated' ;;
        neg-disable-prefix-compat) expected='^FAIL .*prefix compatibility bound only suffix set 1' ;;
        neg-disable-bound-skip) expected='^FAIL .*bound-skip preserved graphics across compute' ;;
        neg-tensor-kernel-invalidate) expected='^FAIL .*tensor_domain invalidated compute bound descriptor cache' ;;
    esac
    first_fail=$(grep -m 1 '^FAIL ' "$dir/run.log" || true)
    if [ "$rc" -ne 1 ] || ! printf '%s\n' "$first_fail" | grep -qE "$expected"; then
        echo "unexpected negative control result for $mutation (rc=$rc, first_fail=$first_fail)" >&2
        cat "$dir/run.log"
        exit 1
    fi
    echo "【绿】playout dedup $mutation 负控命中: $first_fail"
done
echo '【负对照结束】'
