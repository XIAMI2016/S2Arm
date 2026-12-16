#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单跑用 --gpl-eds。
# GPL EDS（EDS1/2/3 + rasterizationSamples + DS 6 态）E2E Lavapipe + Khronos VVL + SyncVal 验证：
#   0) --driver-default：llvmpipe 真实 driverID，属性全未设，GPL 仍启用，dynrender/EDS 关闭，校验原路径像素与分库键。
#   1) --gpl-eds-on：llvmpipe 显式开启 dynrender=1 + eds=1 下 10 条管线（覆盖不同顶点布局/stride/prim_restart、
#      cull/frontFace/polygonMode/depthBias/depthClamp/clip_neg1、MSAA 4x、DS 态与格式变化）共享同一 PRE/FS 库
#      （vi=8/2 静态顶点布局+动态 prim_restart，pre=9/1，fs=9/1），真实绘制像素精准（含通道内 masked clear_rect 后重发 EDS），0 VVL / 0 SyncVal；
#   2) --gpl-eds-off（显式关闭零回归）与 --no-gpl（!use_gpl 时即使设 nvk_gpl_eds=1 也不激活）：0 VVL / 0 SyncVal；
#   3) 三条必过负对照：
#      - --neg-skip-cull：绘制前跳过 vkCmdSetCullModeEXT -> VVL 必须报 Validation Error / VUID-；
#      - --neg-skip-ds：绘制前跳过 vkCmdSetDepthTestEnableEXT -> VVL 必须报 Validation Error / VUID-；
#      - --neg-fs-no-ds-ri：撤掉 EDS 首条管线的 GPL_FS part_ri，正测共用的深度和模板格式断言必须单独失败。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-gpl-eds"
rm -rf "$out"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"

glslc_bin=${GLSLC:-glslc}
cat > "$out/shaders/vattr.vert" <<'GLSL'
#version 450
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 0) out vec4 v_col;
void main() {
    gl_Position = vec4(in_pos, 1.0);
    v_col = in_col;
}
GLSL

cat > "$out/shaders/vcol.frag" <<'GLSL'
#version 450
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o;
void main() { o = v_col; }
GLSL

for s in vattr.vert vcol.frag; do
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
src=("$repo/android/tests/vk/t_gpl_eds.c")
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
for mode in --driver-default --gpl-eds-on --gpl-eds-off --no-gpl; do
    log="$out/run${mode}.log"
    timeout 120 "$out/test" "$out/shaders" "$mode" > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE "$diagnostic" "$log"; then
        echo "【红】gpl-eds $mode VVL/SyncVal error:" >&2
        cat "$log" >&2
        exit 1
    fi
    grep -E '^GPL_EDS_|^gpl-eds |nvk gpl stats|vk gpl eds' "$log" || true
    grep -q "gpl-eds ${mode}: failures=0" "$log"
    echo "【绿】gpl-eds ${mode}：0 failures，VVL + SyncVal 0 错 0 告警"
done

echo '【负对照开始】gpl-eds'
# 负对照 1：跳过 vkCmdSetCullModeEXT -> VVL 必须报 Validation Error / VUID-
neg1="$out/run--neg-skip-cull.log"
timeout 120 "$out/test" "$out/shaders" --neg-skip-cull > "$neg1" 2>&1 || true
if ! grep -qE 'Validation Error|VUID-' "$neg1"; then
    echo '【负对照结束】'
    echo "【红】负对照 --neg-skip-cull 未触发 VVL 报错：" >&2
    cat "$neg1" >&2
    exit 1
fi
echo "【绿】负对照 --neg-skip-cull：VVL 如期捕获 $(grep -oE 'VUID-[A-Za-z0-9_-]+' "$neg1" | head -n1)"

# 负对照 2（EDS1 DS）：跳过 vkCmdSetDepthTestEnableEXT -> VVL 必须报 Validation Error / VUID-
neg3="$out/run--neg-skip-ds.log"
timeout 120 "$out/test" "$out/shaders" --neg-skip-ds > "$neg3" 2>&1 || true
if ! grep -qE 'Validation Error|VUID-' "$neg3"; then
    echo '【负对照结束】'
    echo "【红】负对照 --neg-skip-ds 未触发 VVL 报错：" >&2
    cat "$neg3" >&2
    exit 1
fi
echo "【绿】负对照 --neg-skip-ds：VVL 如期捕获 $(grep -oE 'VUID-[A-Za-z0-9_-]+' "$neg3" | head -n1)"

# 仅接受漏挂 FS 渲染信息的那条断言失败。像素差异、其他错误或异常退出都不能代替它。
neg4="$out/run--neg-fs-no-ds-ri.log"
rc4=0
timeout 120 "$out/test" "$out/shaders" --neg-fs-no-ds-ri > "$neg4" 2>&1 || rc4=$?
missing='NEG_FS_NO_DS_RI: GPL_FS missing DS part_ri (depth=0 stencil=0)'
if [ "$rc4" -ne 1 ] || [ "$(grep '^FAIL ' "$neg4" | sed -E 's|^FAIL .*t_gpl_eds[.]c:[0-9]+: ||')" != "$missing" ] ||
   [ "$(grep '^gpl-eds ' "$neg4")" != 'gpl-eds --neg-fs-no-ds-ri: failures=1' ] || grep -qE "$diagnostic" "$neg4"; then
    echo '【负对照结束】'
    echo "【红】负对照 --neg-fs-no-ds-ri 未单独命中 FS 格式断言（rc=${rc4}）" >&2
    cat "$neg4" >&2
    exit 1
fi
echo "【绿】负对照 --neg-fs-no-ds-ri：${missing}，rc=1 failures=1，VVL + SyncVal 0 错 0 告警"
echo '【负对照结束】'
