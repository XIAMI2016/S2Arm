#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -eu
root=${S2A_TEST_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
host="$root/ios/tv_host.m"
build="$root/runtime/build.mk"
check() { grep -q "$1" "$2" || { printf 'missing tvOS input contract: %s\n' "$1" >&2; exit 1; }; }

check 's2a_controller_attach(root,' "$host"
check 'TVOS_EXCLUDE := ios/vpad.m' "$build"
check 'visibility("default"), used)) uint32_t s2a_vpad_read(int32_t \*sticks)' "$host"
check 'return s2a_pad_read(sticks, &source);' "$host"
check 'visibility("default"), used)) void s2a_vpad_read_ex(s2a_pad_snapshot \*out)' "$host"
check 's2a_pad_read_ex(out);' "$host"
echo 'tvOS controller input exports: PASS'
