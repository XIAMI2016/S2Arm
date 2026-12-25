#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 只借 NDK 的 Vulkan 头，编译和运行都在宿主。可追加 -fsanitize=address,undefined 等编译参数。
set -euo pipefail
cd "$(dirname "$0")/../.."
ndk=$(python3 -B - <<'PY'
import sys
sys.path.insert(0, "android/core-link")
from link_symbols import find_ndk
ndk = find_ndk()
if not ndk:
    sys.exit("需要 NDK 29 的 Vulkan 头文件")
print(ndk)
PY
)
case "$(uname -s)" in
    Darwin) host=darwin-x86_64 ;;
    Linux) host=linux-x86_64 ;;
    *) exit 1 ;;
esac
mkdir -p build
out=$(mktemp -d build/nvk-memacct.XXXXXXXX)
trap 'rm -rf "$out"' EXIT
for dir in vulkan vk_video; do
    ln -s "$ndk/toolchains/llvm/prebuilt/$host/sysroot/usr/include/$dir" "$out/$dir"
done
"${CC:-cc}" -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -pthread \
    -I"$out" -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/replay -Iandroid/native/nvn \
    "$@" android/tests/vk/t_memacct.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c -o "$out/test"
"$out/test"
