#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-dedicated-rt"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_dedicated_rt.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in nvn_plat_flag vkCreateImage vkAllocateMemory vkBindImageMemory vkFreeMemory vkCreateImageView vkCreateFramebuffer vkCmdBeginRenderPass vkUpdateDescriptorSets vkCmdBindDescriptorSets vkCmdDraw vkCmdCopyImage vkGetDeviceProcAddr vkDestroyImageView vkWaitForFences; do wrap+=(-Wl,--wrap="$fn"); done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${src[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
# run.sh 在调用此独立入口之后才开同步校验，不能依赖父进程或本地包装器。
# 同计算写入负控一样同时打开 shader 访问启发式；仅加载 validation 层不够。
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
for preference in default off missing-entry min-kb-0 suballoc; do
    log="$out/preference$preference.log"
    status=0
    timeout 120 "$out/test" "$preference" > "$log" 2>&1 || status=$?
    if [ "$status" != 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
        cat "$log" >&2
        exit 1
    fi
    grep -E '^(dedicated RT:|color |depth|sample |small |large )' "$log"
done

# 负对照：去掉 req.size >= g.dedicated_rt_min_bytes 门槛，suballoc 模式必须精确拦截。
mut_dir="$out/mut"; rm -rf "$mut_dir"; mkdir -p "$mut_dir"   # 固定目录：生成的源在这里编，随机目录名会进编译缓存的键，每档都重编
trap 'rm -rf "$mut_dir"' EXIT
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_dir/backend_vulkan.c" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1]).read_text()
needle = "        req.size >= g.dedicated_rt_min_bytes &&\n"
assert needle in src, "missing dedicated_rt_min_bytes anchor"
pathlib.Path(sys.argv[2]).write_text(src.replace(needle, "", 1))
PY
mut_src=("$repo/android/tests/vk/t_dedicated_rt.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" "$mut_dir/backend_vulkan.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do mut_src+=("$repo/$f"); done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${mut_src[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$mut_dir/test_mut"
echo '【负对照开始】dedicated-rt：去掉 min_kb 门槛，预期 suballoc 拦截'
set +e
timeout 120 "$mut_dir/test_mut" suballoc > "$mut_dir/mut.log" 2>&1
mut_rc=$?
set -e
if [ "$mut_rc" -eq 0 ]; then
    echo '【红】dedicated-rt 负控未拦截' >&2
    cat "$mut_dir/mut.log" >&2
    exit 1
fi
echo "【负对照结束】dedicated-rt 去掉 min_kb 门槛被 suballoc 精确拦截（rc=${mut_rc}）"
echo '【绿】Color / D / DS 专用分配、64 KiB 小 RT 分流 texsub、min_kb=0 回退、强制专用保留与负对照，VVL/SyncVal 0 错'
