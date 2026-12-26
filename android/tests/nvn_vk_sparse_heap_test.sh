#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build
out=$(mktemp -d build/nvn-vk-sparse.XXXXXXXX)
trap 'rm -rf "$out"' EXIT
link=(-Wl,--gc-sections)
if [ "$(uname -s)" = Darwin ]; then link=(-Wl,-dead_strip); fi
# TSan 运行时要求关地址随机化：有 setarch 就只对这个进程关（不动系统设置），没有才直接跑
norand=()
if command -v setarch >/dev/null && setarch "$(uname -m)" -R true 2>/dev/null; then norand=(setarch "$(uname -m)" -R); fi
for mode in plain asan tsan; do
    flags=(-O1); run=()
    [ "$mode" = tsan ] && run=(${norand[@]+"${norand[@]}"})
    case $mode in
        asan) flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all) ;;
        tsan) flags+=(-fsanitize=thread) ;;
    esac
    echo "nvn_vk_sparse_heap $mode"
    "${CC:-cc}" -std=c11 -g -Wall -Wextra -Werror -fno-omit-frame-pointer -pthread \
        -Iandroid/tests/vkhost -Iandroid/native/nvn -Iandroid/native/direct -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include \
        -Igraphics/nvn/third_party/vulkan-headers/include "${flags[@]}" android/tests/nvn_vk_sparse_heap_test.c -o "$out/$mode"
    ${run[@]+"${run[@]}"} "$out/$mode"
    echo "nvn_vk_sparse_core $mode"
    # 只链接后端的建图、绑定与提交接缝。GCC ASan 会保留未用的驱动表，先交 LTO 裁掉。
    if [ "$mode" = asan ] && [ "$(uname -s)" = Linux ] && ! "${CC:-cc}" --version | grep -qi clang; then
        flags+=(-flto -fwhole-program)
    fi
    "${CC:-cc}" -std=c11 -D_DEFAULT_SOURCE -g -Wall -Wextra -Werror -Wno-unused-parameter -fno-omit-frame-pointer -pthread \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -Iandroid/tests/vkhost -Iandroid/native/nvn -Iandroid/native/direct -Iandroid/native -Igraphics/nvn/gfx/nvn \
        -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/replay -Iruntime/include -Igraphics/nvn/third_party/vulkan-headers/include \
        "${flags[@]}" android/tests/nvn_vk_sparse_core_test.c "${link[@]}" -lm -o "$out/core-$mode"
    ${run[@]+"${run[@]}"} "$out/core-$mode"
done
