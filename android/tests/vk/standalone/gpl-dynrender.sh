#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单跑用 --gpl-dynrender。
# VK_KHR_dynamic_rendering E2E Lavapipe + Khronos VVL + SyncVal 验证：
#   1) --dynrender-on / --dynrender-on-no-overlap：nvk_gpl_dynrender=1 下 PRE/FS 跨 RGBA8/SRGB+D32F/RGBA16F+D32FS8
#      复用同一库（pre_hit=2, fs_hit=2, out_miss=3），并覆盖深度测试、MSAA 4x resolve、通道内清屏（clear.inc）、
#      DrawTexture（draw_tex.inc）、零附件通道（noatt）、延迟 pending_pass + 局部区重开、附件反馈快照、跨通道 RAW，
#      全部像素精准、0 VVL / 0 SyncVal；
#   2) --dynrender-off（默认 0 零回归）与 --no-gpl（Stock !use_gpl 即使设 dynrender=1 也不激活）：0 VVL / 0 SyncVal；
#   3) 两条必过负对照：
#      - --neg-no-dep-barrier：去掉 nvk_pass_overlap=0 的 pass_deps 等价屏障，SyncVal 必须报 SYNC-HAZARD-；
#      - --neg-pre-viewmask：PRE 库注入不同 viewMask=1（OUT 为 0），VVL 必须报 Validation Error / VUID-。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-gpl-dynrender"
rm -rf "$out"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"

glslc_bin=${GLSLC:-glslc}
cat > "$out/shaders/tri.vert" <<'GLSL'
#version 450
void main() {
    vec2 p = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.5, 1.0);
}
GLSL

cat > "$out/shaders/const.frag" <<'GLSL'
#version 450
layout(push_constant) uniform PC { vec4 col; } pc;
layout(location = 0) out vec4 o;
void main() { o = pc.col; }
GLSL

cat > "$out/shaders/sample.frag" <<'GLSL'
#version 450
layout(set = 0, binding = 0) uniform sampler2D tex_s;
layout(push_constant) uniform PC { vec4 add; } pc;
layout(location = 0) out vec4 o;
void main() {
    vec4 t = texture(tex_s, vec2(0.5, 0.5));
    o = vec4(clamp(t.rgb + pc.add.rgb, 0.0, 1.0), 1.0);
}
GLSL

for s in tri.vert const.frag sample.frag; do
    "$glslc_bin" --target-env=vulkan1.1 "$out/shaders/$s" -o "$out/shaders/$s.spv"
done

inc=()
if [ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ]; then
    inc+=(-I "$repo/build/c883-ndk")
fi
for d in android/tests/vkhost graphics/nvn/third_party/vulkan-headers/include graphics/nvn graphics/nvn/replay \
         graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_gpl_dynrender.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c \
         graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c; do
    src+=("$repo/$f")
done

printf '#include "%s"\n' "$repo/android/native/nvn/backend_vulkan.c" > "$out/backend_wrap.c"

cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_NVK_BACKEND_HOST_TEST=1 \
    "${inc[@]}" "$out/backend_wrap.c" "${src[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
for mode in --dynrender-on --dynrender-on-no-overlap --dynrender-off --no-gpl; do
    log="$out/run${mode}.log"
    timeout 120 "$out/test" "$out/shaders" "$mode" > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE "$diagnostic" "$log"; then
        echo "【红】gpl-dynrender $mode VVL/SyncVal error:" >&2
        cat "$log" >&2
        exit 1
    fi
    grep -E '^GPL_DYNRENDER_|^gpl-dynrender |nvk gpl stats|vk dynamic rendering' "$log" || true
    grep -q "gpl-dynrender ${mode}: failures=0" "$log"
    echo "【绿】gpl-dynrender ${mode}：0 failures，VVL + SyncVal 0 错 0 告警"
done

echo '【负对照开始】gpl-dynrender'
# 负对照 1：去掉 pass_deps 等价屏障 -> SyncVal 必须报 SYNC-HAZARD-
neg1="$out/run--neg-no-dep-barrier.log"
timeout 120 "$out/test" "$out/shaders" --neg-no-dep-barrier > "$neg1" 2>&1 || true
if ! grep -qE 'SYNC-HAZARD-' "$neg1"; then
    echo '【负对照结束】'
    echo "【红】负对照 --neg-no-dep-barrier 未触发 SyncVal SYNC-HAZARD-：" >&2
    cat "$neg1" >&2
    exit 1
fi
echo "【绿】负对照 --neg-no-dep-barrier：SyncVal 如期捕获 $(grep -oE 'SYNC-HAZARD-[A-Z0-9_-]+' "$neg1" | head -n1)"

# 负对照 2：PRE 库带 viewMask=1（OUT 为 0）-> VVL 必须报 Validation Error / VUID-
neg2="$out/run--neg-pre-viewmask.log"
timeout 120 "$out/test" "$out/shaders" --neg-pre-viewmask > "$neg2" 2>&1 || true
if ! grep -qE 'Validation Error|VUID-' "$neg2"; then
    echo '【负对照结束】'
    echo "【红】负对照 --neg-pre-viewmask 未触发 VVL 报错：" >&2
    cat "$neg2" >&2
    exit 1
fi
echo "【绿】负对照 --neg-pre-viewmask：VVL 如期捕获 $(grep -oE 'VUID-[A-Za-z0-9_-]+' "$neg2" | head -n1)"
echo '【负对照结束】'
