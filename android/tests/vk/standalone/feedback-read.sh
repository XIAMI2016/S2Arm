#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-feedback-read"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/read_color.frag.spv"
"$glslc" --target-env=vulkan1.1 -DREAD_ONLY_COLOR=1 "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/read_only_color.frag.spv"
"$glslc" --target-env=vulkan1.1 -DDEPTH_SOURCE=1 "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/read_depth.frag.spv"
"$glslc" --target-env=vulkan1.1 -DNO_SAMPLE=1 "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/write_color.frag.spv"
"$glslc" --target-env=vulkan1.1 -DNO_SAMPLE=1 -DDEPTH_SOURCE=1 "$repo/android/tests/vk/shaders/feedback_read.frag" -o "$out/shaders/write_depth.frag.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
shaders="$repo/android/tests/vk/shaders"
"$glslc" --target-env=vulkan1.1 "$shaders/prefrag_depth.vert" -o "$out/shaders/prefrag_depth.vert.spv"
"$glslc" --target-env=vulkan1.1 "$shaders/solid_green.frag" -o "$out/shaders/solid_green.frag.spv"
"$glslc" --target-env=vulkan1.1 -DWRITE_RAMP "$shaders/prefrag_depth.frag" -o "$out/shaders/prefrag-ramp.frag.spv"
"$glslc" --target-env=vulkan1.1 -DSAMPLE_IN_FS "$shaders/prefrag_depth.frag" -o "$out/shaders/prefrag-read.frag.spv"
"$glslc" --target-env=vulkan1.1 "$shaders/prefrag_depth.frag" -o "$out/shaders/prefrag-pass.frag.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_feedback_read.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in vkCmdSetStencilWriteMask vkCreatePipelineLayout vkCreateGraphicsPipelines vkCmdBindPipeline vkCreateRenderPass vkCreateDevice vkEnumerateDeviceExtensionProperties vkCreateImageView vkCreateFramebuffer vkCmdBeginRenderPass vkUpdateDescriptorSets vkCmdBindDescriptorSets vkCmdDraw vkCmdCopyImage vkGetDeviceProcAddr vkDestroyImageView vkWaitForFences; do wrap+=(-Wl,--wrap="$fn"); done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${src[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
# 观察器要从一个 VkGraphicsPipelineCreateInfo 读取附件写掩码与着色阶段。
env_gpl=('debug.s2a.nvk_pipe_gpl=0')
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
# run.sh 在调用此独立入口之后才开同步校验，不能依赖父进程或本地包装器。
# 同计算写入负控一样同时打开 shader 访问启发式；仅加载 validation 层不够。
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
printf 'feedback validation: sync=1 shader_accesses_heuristic=1 settings=%s\n' "$VK_LAYER_SETTINGS_PATH"
if [ "${1:-}" = --pd-occl-defer ]; then
    for pd_mode in off default fail; do
        case "$pd_mode" in
            off) pd_arg=--pd-occl-defer-off ;;
            default) pd_arg=--pd-occl-defer ;;
            fail) pd_arg=--pd-occl-defer-fail ;;
        esac
        log="$out/pd-occl-defer-$pd_mode.log"
        rc=0
        env "${env_gpl[@]}" timeout 120 "$out/test" "$out/shaders" 1 1 0 "$pd_arg" > "$log" 2>&1 || rc=$?
        cat "$log"
        if [ "$rc" -ne 0 ] || grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$log"; then
            echo "【红】pd-occl-defer ${pd_mode}：VVL/SyncVal 或夹具断言失败" >&2
            exit 1
        fi
    done

    # 故意漏开第一个续段，正向夹具必须准确报出样本和不符。
    echo '【负对照开始】'
    log="$out/pd-occl-defer-skip-begin.log"
    rc=0
    env "${env_gpl[@]}" timeout 120 "$out/test" "$out/shaders" 1 1 0 --pd-occl-defer-skip-begin > "$log" 2>&1 || rc=$?
    cat "$log"
    echo '【负对照结束】'
    if [ "$rc" -ne 2 ] || ! grep -Fq 'result.samples == 32' "$log" ||
       grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        echo '【红】pd-occl-defer：漏开续段未命中样本和断言' >&2
        exit 1
    fi
    echo '【绿】pd-occl-defer：缺省、关闭、预留失败三档通过，漏开续段命中断言，VVL/SyncVal 零错误'
    exit 0
fi
if [ "${1:-}" = --mask-repro ]; then
    # 独立诊断入口：同 shader 两笔 mask=0。任何 VVL 错误仍返回红，不能当正常绿测。
    log="$out/mask-repro.log"
    set +e
    env "${env_gpl[@]}" timeout 120 "$out/test" "$out/shaders" 1 1 0 --mask-repro > "$log" 2>&1
    result=$?
    set -e
    cat "$log"
    if [ "$result" -ne 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$log"; then exit 1; fi
    exit 0
fi
failed=0
for stage in fs vs; do
    for arm in direct0 direct1 detached; do
        direct=1
        args=("--prefrag-$stage")
        case "$arm" in
            direct0) direct=0 ;;
            detached) args+=(--detached) ;;
        esac
        log="$out/prefrag-$stage-$arm.log"
        if ! env "${env_gpl[@]}" timeout 120 "$out/test" "$out/shaders" 1 "$direct" 0 "${args[@]}" > "$log" 2>&1; then failed=1; fi
        cat "$log"
        if grep -Eq 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$log" || ! grep -q 'bad_pixels=0/16' "$log"; then failed=1; fi
    done
done
configs=('0 -1 0' '1 -1 0' '1 1 0' '1 0 0' '1 -1 1' '1 1 1')
for config in "${configs[@]}"; do
    read -r dq ro hidden <<< "$config"
    log="$out/dq$dq-read$ro-hide$hidden.log"
    set +e
    env "${env_gpl[@]}" timeout 120 "$out/test" "$out/shaders" "$dq" "$ro" "$hidden" > "$log" 2>&1
    result=$?
    set -e
    cat "$log"
    if [ "$result" -ne 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|fixture failed' "$log" ||
       ! grep -q 'feedback-read cases=20 failures=0' "$log"; then
        echo "feedback-read config=$config rc=$result FAIL"; failed=1
    fi
done
exit "$failed"
