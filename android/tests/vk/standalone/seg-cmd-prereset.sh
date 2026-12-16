#!/usr/bin/env bash
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，可单跑 --seg-cmd-prereset。
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="${S2A_SEG_CMD_PRERESET_OUT:-$repo/build/vk-seg-cmd-prereset}"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=(
    "$repo/android/tests/vk/t_seg_cmd_prereset.c"
    "$repo/graphics/nvn/replay/nvn_unimpl.c"
    "$repo/android/native/nvn/nvn_pipe_flight.c"
    "$repo/android/native/nvn/nvn_vk_pipe_once.c"
    "$repo/android/native/direct/vk_device.c"
    "$repo/android/native/direct/gs_path.c"
    "$repo/android/native/capprobe/capprobe_host.c"
    "$repo/android/native/nvn/nvn_vk_format.c"
    "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c"
    "$repo/android/native/nvn/nvn_vk_bcdec.c"
    "$repo/android/native/nvn/nvn_vk_driver_cache.c"
    "$repo/runtime/src/s2a_sha256.c"
)

build_bin() {
    local backend_c=$1 bin=$2
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" "$backend_c" "${common_src[@]}" \
        -Wl,--wrap=vkBeginCommandBuffer -Wl,--wrap=vkResetCommandPool \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
}

build_bin "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

for dq in 0 1; do
    for mode in on off; do
        log="$out/${mode}-dq${dq}.log"
        timeout 90 "$out/test" "$mode" "$dq" > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
        if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
            cat "$log" >&2
            exit 1
        fi
        grep '^seg-cmd-prereset ' "$log"
    done
done

log="$out/abort-dq1.log"
timeout 90 "$out/test" abort 1 > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
    cat "$log" >&2
    exit 1
fi
grep '^seg-cmd-prereset ' "$log"

mut_dir=$(mktemp -d)
trap 'rm -rf "$mut_dir"' EXIT

# 负对照 1：撤掉 seg_give_cmd 预重置，预期 on dq=1 精确拦截
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_dir/m1.c" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1]).read_text()
needle = "if (reuse_cmd && g_seg_cmd_prereset) {"
assert needle in src, "missing m1 anchor"
pathlib.Path(sys.argv[2]).write_text(src.replace(needle, "if (0 && reuse_cmd && g_seg_cmd_prereset) {", 1))
PY
build_bin "$mut_dir/m1.c" "$mut_dir/test_m1"
echo '【负对照开始】seg-cmd-prereset M1：撤掉完成线程预重置，预期 on dq=1 拦截'
set +e
timeout 90 "$mut_dir/test_m1" on 1 > "$mut_dir/m1.log" 2>&1
rc1=$?
set -e
if [ "$rc1" -eq 0 ]; then
    echo '【红】M1 负控未拦截' >&2
    cat "$mut_dir/m1.log" >&2
    exit 1
fi
echo "【负对照结束】seg-cmd-prereset M1 被精准拦截（rc=${rc1}）"

# 负对照 2：撤掉 finish_cmd(executed=1) raw_retire 直调销毁，预期 on dq=1 零 drain 断言拦截
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_dir/m2.c" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1]).read_text()
needle = "const int raw_retire = executed && g_seg_cmd_prereset;"
assert needle in src, "missing m2 anchor"
pathlib.Path(sys.argv[2]).write_text(src.replace(needle, "const int raw_retire = 0;", 1))
PY
build_bin "$mut_dir/m2.c" "$mut_dir/test_m2"
echo '【负对照开始】seg-cmd-prereset M2：撤掉 finish_cmd raw_retire，预期 on dq=1 拦截'
set +e
timeout 90 "$mut_dir/test_m2" on 1 > "$mut_dir/m2.log" 2>&1
rc2=$?
set -e
if [ "$rc2" -eq 0 ]; then
    echo '【红】M2 负控未拦截' >&2
    cat "$mut_dir/m2.log" >&2
    exit 1
fi
echo "【负对照结束】seg-cmd-prereset M2 被精准拦截（rc=${rc2}）"

echo '【绿】seg-cmd-prereset 全套（双 DQ 预重置、RELEASE_RESOURCES_BIT、零误 drain、回退、abort 与双负控），VVL/SyncVal 0 错'
