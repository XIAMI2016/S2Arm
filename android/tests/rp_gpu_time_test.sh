#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 回放层逐帧 GPU 时间（graphics/nvn/replay/rp_gpu_time.h，#48 P8）宿主单测 + 六个变异反证：每个变异只改一处判断，用例必须报红、且红在对应那一条。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$repo/build/rp-gpu-time"
out=$(mktemp -d "$repo/build/rp-gpu-time/run.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
inc=()
for d in graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex graphics/nvn/replay android/native/nvn; do inc+=(-I "$repo/$d"); done
cc -std=c11 -O1 -g -Wall -Wextra -Werror -I "$out" "${inc[@]}" "$repo/android/tests/rp_gpu_time_test.c" -o "$out/test"
"$out/test"

# 变异：$1 名，$2 原文，$3 改成，$4 期望出现的 FAIL 行片段
mut() {
    mkdir -p "$out/$1"
    local header=${5:-graphics/nvn/replay/rp_gpu_time.h}
    python3 - "$repo/$header" "$out/$1/${header##*/}" "$2" "$3" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text(encoding='utf-8'); a, b = sys.argv[3], sys.argv[4]
assert s.count(a) == 1, a
pathlib.Path(sys.argv[2]).write_text(s.replace(a, b), encoding='utf-8')
PY
    cc -std=c11 -O1 -g -Wall -Wextra -Werror -I "$out/$1" "${inc[@]}" "$repo/android/tests/rp_gpu_time_test.c" -o "$out/$1/test"
    if "$out/$1/test" > "$out/$1/log" 2>&1; then echo "FAIL: negative control escaped ($1)" >&2; exit 1; fi
    if ! grep -q -- "$4" "$out/$1/log"; then cat "$out/$1/log" >&2; echo "FAIL: negative control $1 red at the wrong check" >&2; exit 1; fi
    echo "PASS: negative control $1"
}
echo '【负对照开始】'   # 变异按设计红出的输出不进门禁红步摘要（真失败在 mut 里 cat 日志并退出）
mut partial-sum '|| atomic_load(&r->missing) ' '' 'FAIL: ③'
mut in-flight '|| atomic_load(&r->pending) ' '' 'FAIL: ② 还有一段在途'
mut zero-for-none '!atomic_load(&r->timed)) return -1;' '!atomic_load(&r->timed)) return 0;' 'FAIL: ①'
mut stale-frame 'if (atomic_load(&r->frame) != f) return;   // 环已经转过去' 'if (0) return;   // 环已经转过去' 'FAIL: ⑥'
mut overflow ' && !atomic_load(&r->untagged)' '' 'FAIL: 标签溢出整帧停扣'
mut no-calibration 'return calibrated && requested;' '(void)calibrated; return requested;' 'FAIL: 无校准回落 开关=1' android/native/nvn/nvn_vk_gpu_time.h
echo '【负对照结束】'
echo 'PASS: rp_gpu_time host test + 6 negative controls'
