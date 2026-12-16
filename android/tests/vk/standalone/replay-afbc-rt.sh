#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认逐个执行 standalone/*.sh，也可用 --replay-afbc-rt 单跑。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-afbc-rt"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
"${GLSLC:-glslc}" --target-env=vulkan1.1 -DRGBA2D "$repo/android/tests/vk/shaders/alias_sample.comp" -o "$out/shaders/afbc_sample.comp.spv"
for shader in afbc_uint_sample.comp afbc_storage.comp afbc_storage.frag libpack_full.vert; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
src=(
    android/tests/vk/t_replay_afbc_rt.c
    graphics/nvn/replay/{rp_buf,rp_clear_tex,rp_draw,rp_entry,rp_pass,rp_res,rp_state,nvn_unimpl}.c
    graphics/nvn/gfx/nvn/{nvn_dirty,nvn_fmt_expand,nvn_tex}.c
    graphics/nvn/gfx/tex/nvn_deswizzle.c
    android/native/nvn/{backend_vulkan,nvn_pipe_flight,nvn_vk_pipe_once,nvn_vk_format,nvn_vk_bcdec,nvn_vk_driver_cache}.c
    android/native/direct/{vk_device,gs_path}.c runtime/src/s2a_sha256.c
    android/native/capprobe/capprobe_host.c
)
sanitizer=()
if [ "${S2A_TEST_AFBC_SANITIZE:-0}" = 1 ]; then
    sanitizer=(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
fi
cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${sanitizer[@]}" "${inc[@]}" "${src[@]/#/$repo/}" -Wl,--gc-sections \
    -Wl,--wrap=nvn_plat_flag,--wrap=vkCreateImage,--wrap=nvn_gpu_tex_copy_storage -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
printf '%s\n' 'khronos_validation.validate_sync = true' 'khronos_validation.syncval_shader_accesses_heuristic = true' > "$out/vk_layer_settings.txt"
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
failed=0
for dq in 0 1; do
    log="$out/dq$dq.log"
    rc=0
    S2A_TEST_NVK_DQ="$dq" timeout 90 "$out/test" "$out/shaders" > "$log" 2>&1 || rc=$?
    cat "$log"
    if [ "$rc" -ne 0 ] || ! grep -q '^device: llvmpipe' "$log" ||
       ! grep -qxF 'AFBC_RESULT failures=0' "$log" ||
       grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        echo "【红】AFBC 渲染目标 DQ=$dq rc=$rc" >&2
        failed=1
    else
        echo "PASS AFBC DQ=$dq VUID=0 SYNC-HAZARD=0"
    fi
done
negative="$out/lose-pixels.log"
rc=0
S2A_TEST_NVK_DQ=0 S2A_TEST_AFBC_LOSE_PIXELS=1 timeout 90 "$out/test" "$out/shaders" > "$negative" 2>&1 || rc=$?
if [ "$rc" -ne 1 ] ||
   ! grep -qxF 'AFBC_VIEW creates=1 exact=0' "$negative" ||
   ! grep -qxF 'AFBC_PARKED_VIEW creates=2 exact=0' "$negative" ||
   ! grep -qxF 'AFBC_STORAGE stage=CS round=1 premarked=0 upgrades=1 texels=0/60' "$negative" ||
   ! grep -qxF 'AFBC_STORAGE stage=FS round=1 premarked=0 upgrades=1 texels=0/60' "$negative" ||
   grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:' "$negative"; then
    cat "$negative"
    echo "【红】AFBC 丢失换底内容的负对照 rc=$rc" >&2
    failed=1
else
    echo '【负对照开始】撤掉换底复制后的纹素读回'
    grep -E '^AFBC_STORAGE.*round=1|^AFBC_(VIEW|PARKED_VIEW)' "$negative"
    echo 'AFBC 负对照：丢失换底内容时，两阶段、异格式和待折清除的逐位判据均报红'
    echo '【负对照结束】'
fi
if [ "$failed" -eq 0 ]; then echo 'PASS: AFBC deferred storage / mutable format'; fi
exit "$failed"
