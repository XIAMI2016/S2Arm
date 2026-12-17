#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 宿主单测：AAudioHardwareDeviceSession 接入 IS2AOutputDepth 后，在 4 ms (FAST burst=192) 与
# 20 ms (蓝牙 A2DP burst=960) 消费节拍下，AudioProcessor.S2ADepthWait 维持 ~30 ms 深度且稳态补零 frames_padded == 0。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
dotnet_bin="${DOTNET:-$(command -v dotnet || echo /usr/lib/dotnet/dotnet)}"
test -x "$dotnet_bin"
. "$repo/android/tools/ndk_toolchain.sh"
inc_flags=()
if ndk=$(s2a_ndk_resolve 2>/dev/null) && [ -n "$ndk" ]; then
    tag=$(s2a_ndk_prebuilt_tag "$ndk")
    inc="$ndk/toolchains/llvm/prebuilt/$tag/sysroot/usr/include"
    if [ -f "$inc/aaudio/AAudio.h" ]; then
        inc_flags=(-idirafter "$inc" -I "$repo/android/tests/aaudio_stubs")
    fi
fi
if [ "${#inc_flags[@]}" -eq 0 ]; then
    inc_flags=(-I "$repo/android/tests/capacity/fake")
fi
out=$(mktemp -d "${S2A_CONTRIB_TMP:-${S2A_HOST_OUT_ROOT:-${TMPDIR:-/tmp}}}/s2a-aaudio-depth-pace.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
ext=so
[ "$(uname -s)" = Darwin ] && ext=dylib
"${CC:-cc}" -std=c11 -O1 -shared -fPIC -Wall -Wextra -Werror -UNDEBUG \
    "${inc_flags[@]}" -I "$repo/android/native" \
    "$repo/android/tests/aaudio-depth-pace/fake_aaudio.c" \
    "$repo/android/native/aaudio_sink.c" "$repo/android/native/pcm_ring.c" \
    -o "$out/libs2arm_android.$ext" -lm -pthread
"$dotnet_bin" run --project "$repo/android/tests/aaudio-depth-pace/AAudioDepthPace.Tests.csproj" \
    -c Release -- "$out/libs2arm_android.$ext"
