#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --pass-overlap。
# 真实 Vulkan 后端 + VVL + SyncVal：验证独立通道片元级重叠（nvk_pass_overlap 0/1/2）与读后写 / 写后写 / 写后读（乒乓：采样过的图下一通道当附件写） / 计算冲突冲清。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-pass-overlap"
mkdir -p "$out/shaders"
build="$out/src"; rm -rf "$build"; mkdir -p "$build"   # 固定目录：生成的源在这里编，随机目录名会进编译缓存的键，每档都重编
trap 'rm -rf "$build"' EXIT
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 Vulkan headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}

cat > "$build/po_fill.frag" <<'GLSL'
#version 450
layout(push_constant) uniform PC { vec4 color; } pc;
layout(location = 0) out vec4 o;
void main() { o = pc.color; }
GLSL
cat > "$build/po_sample.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 o;
void main() { o = texture(tex, vec2(0.5, 0.5)); }
GLSL
cat > "$build/po_read.comp" <<'GLSL'
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(set = 0, binding = 1) buffer Out { uvec4 rgba; } dst;
void main() {
    vec4 c = texture(tex, vec2(0.5, 0.5));
    dst.rgba = uvec4(round(c * 255.0));
}
GLSL

"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
"$glslc" --target-env=vulkan1.1 "$build/po_fill.frag" -o "$out/shaders/po_fill.frag.spv"
"$glslc" --target-env=vulkan1.1 "$build/po_sample.frag" -o "$out/shaders/po_sample.frag.spv"
"$glslc" --target-env=vulkan1.1 "$build/po_read.comp" -o "$out/shaders/po_read.comp.spv"

inc=()
for dir in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
           graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
sources=(android/tests/vk/t_pass_overlap.c graphics/nvn/replay/nvn_unimpl.c
         android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c)

compile_bin() {
    local dst="$1"; shift
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "$@" \
        "${inc[@]}" "${sources[@]/#/$repo/}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$dst"
}
compile_bin "$build/test"

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

validation='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
failed=0
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in disjoint 3d-mode1 3d-mode2 hazards; do
        log="$out/${arm}-dq${dq}.log"
        rc=0
        timeout 90 "$build/test" "$out/shaders" "$arm" > "$log" 2>&1 || rc=$?
        if [ "$rc" -ne 0 ] || grep -qE "$validation" "$log" ||
           ! grep -qx "pass-overlap $arm failures=0" "$log"; then
            cat "$log"
            echo "【红】pass-overlap DQ=${dq} arm=${arm} rc=${rc}"
            failed=1
        else
            grep "^pass-overlap " "$log"
            echo "【绿】pass-overlap DQ=${dq} arm=${arm} VUID=0 SYNC-HAZARD=0"
        fi
    done
done
if [ "$failed" -ne 0 ]; then exit 1; fi

echo '【负对照开始】'
for mut in default-off skip-bind-flush skip-dispatch-flush skip-war-dep skip-drawtex-check 3d-slice-overlap; do
    mdir="$build/mut-$mut"
    mkdir -p "$mdir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$mdir/backend_vulkan.c"
    cp "$repo/android/native/nvn/backend_vulkan_pass_overlap.inc" "$mdir/backend_vulkan_pass_overlap.inc"
    python3 - "$mdir" "$mut" <<'PYM'
from pathlib import Path
import sys
mdir, mut = Path(sys.argv[1]), sys.argv[2]
if mut == "default-off":
    p = mdir / "backend_vulkan.c"
    s = p.read_text()
    old = 'const int po = nvn_plat_flag("nvk_pass_overlap", 2);'
    new = 'const int po = nvn_plat_flag("nvk_pass_overlap", 0);'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "skip-bind-flush":
    p = mdir / "backend_vulkan_pass_overlap.inc"
    s = p.read_text()
    old = 'if (!open_att_binds_conflict(c, p, &reason)) return 1;'
    new = 'if (1 || !open_att_binds_conflict(c, p, &reason)) return 1;'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "skip-war-dep":
    p = mdir / "backend_vulkan_pass_overlap.inc"
    s = p.read_text()
    old = ' || open_rd_att_conflict(c, d)) ? 1u : 0u;'
    new = ') ? 1u : 0u;'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "skip-drawtex-check":
    p = mdir / "backend_vulkan_pass_overlap.inc"
    s = p.read_text()
    old = '    if (k == c->open_att_n) return 1;\n    if (c->pending_pass_on) { open_att_flush(c, PO_STAT_FLUSH_BIND); return 1; }'
    new = '    return 1;\n    if (c->pending_pass_on) { open_att_flush(c, PO_STAT_FLUSH_BIND); return 1; }'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "3d-slice-overlap":
    p = mdir / "backend_vulkan_pass_overlap.inc"
    s = p.read_text()
    old = '    if (as_attachment && v->tex->target == NVN_TEXTURE_TARGET_3D) return 1;'
    new = '    if (as_attachment && v->tex->target == NVN_TEXTURE_TARGET_3D && g.pass_overlap < 2) return 1;'
    old2 = '    e->whole_layers = v->tex->target == NVN_TEXTURE_TARGET_3D ? 1u : 0u;'
    new2 = '    e->whole_layers = (v->tex->target == NVN_TEXTURE_TARGET_3D && g.pass_overlap < 2) ? 1u : 0u;'
    assert s.count(old) == 1 and s.count(old2) == 1, mut
    p.write_text(s.replace(old, new).replace(old2, new2))
elif mut == "skip-dispatch-flush":
    p = mdir / "backend_vulkan.c"
    s = p.read_text()
    old = '    if (c->open_att_n) open_att_flush(c, PO_STAT_FLUSH_OTHER);\n    c->open_att_frag_dirty = 1;'
    new = '    (void)c->open_att_n;\n    c->open_att_frag_dirty = 1;'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
PYM
    mut_sources=()
    for s in "${sources[@]}"; do
        if [ "$s" = "android/native/nvn/backend_vulkan.c" ]; then mut_sources+=("$mdir/backend_vulkan.c")
        else mut_sources+=("$repo/$s"); fi
    done
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -w -ffunction-sections -fdata-sections \
        -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -I "$mdir" "${inc[@]}" "${mut_sources[@]}" \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$mdir/test"
    unset S2A_TEST_NVK_DQ
    arm="hazards"
    if [ "$mut" = "default-off" ]; then arm="disjoint"; fi
    if [ "$mut" = "3d-slice-overlap" ]; then arm="3d-mode2"; fi
    mlog="$out/mut-${mut}.log"
    mrc=0
    timeout 90 "$mdir/test" "$out/shaders" "$arm" > "$mlog" 2>&1 || mrc=$?
    if [ "$mrc" = 0 ] && ! grep -qE "$validation" "$mlog" && grep -qx "pass-overlap $arm failures=0" "$mlog"; then
        echo "【红】负对照未红：${mut}" >&2
        cat "$mlog"
        exit 1
    fi
    hit=$(grep -Em1 '^FAIL |SYNC-HAZARD-|Validation Error' "$mlog" | sed 's/Validation Error/VVL-hit/g; s/SYNC-HAZARD-/SYNC-hit-/g' || true)
    echo "负对照红：${mut}（rc=${mrc} ${hit:-failed}）"
done
echo '【负对照结束】'
echo 'pass-overlap: GREEN'
