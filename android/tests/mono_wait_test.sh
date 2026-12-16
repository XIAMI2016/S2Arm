#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# ① mono_wait.h 行为：墙钟前跳不提前醒（带负对照）。只在 Linux 跑（--wrap 与 pthread_cond_clockwait；macOS 走宿主兜底分支，不在此验）。
# ② 源码检查：android/native 生产代码不许再按墙钟算等待截止时刻（clock_gettime(CLOCK_REALTIME…)），白名单是苹果宿主分支与取时间写日志。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
python3 - "$repo" <<'PY'
import pathlib, re, subprocess, sys
repo = pathlib.Path(sys.argv[1])
allow = {   # (文件, 行内片段)：不是等待截止时刻
    ("android/native/direct/compile_worker.c", "clock_gettime(CLOCK_REALTIME, ts);"),          # 苹果宿主分支（#else）
    ("android/native/gpu_turbo.c", "localtime_r"),                                            # 取时间写日志
    ("android/native/gpu_turbo.c", "cv_clock = CLOCK_REALTIME;"),                             # macOS 宿主分支
    ("android/native/nvn/compat/CoreFoundation/CoreFoundation.h", "clock_gettime(CLOCK_REALTIME, &t);"),   # 兼容层取当前时间
    ("android/native/nvn/mutex_timedlock.h", "CLOCK_REALTIME"),                               # 苹果适配层 mutex，生产无调用方
    ("android/native/nvn/nvn_vsync_android.c", "VS_WAIT_CLOCK CLOCK_REALTIME"),               # macOS 宿主分支
}
bad = []
files = subprocess.run(["git", "-C", str(repo), "ls-files", "android/native"], capture_output=True, text=True, check=True).stdout.split()
for f in files:
    if "/tests/" in f or f.endswith("_test.c") or not f.endswith((".c", ".h", ".inc", ".cpp")): continue
    for i, line in enumerate((repo / f).read_text(errors="replace").splitlines(), 1):
        code = line.split("//", 1)[0]
        if "CLOCK_REALTIME" in code and not any(f == af and frag in line for af, frag in allow):
            bad.append(f"{f}:{i}: {line.strip()[:120]}")
if bad:
    print("【红】android/native 生产代码按墙钟取时（等待截止请用 runtime/include/s2a_mono_wait.h；不是等待的加进白名单并写明理由）：")
    print("\n".join(bad)); sys.exit(1)
print(f"PASS: android/native 生产代码 {len(files)} 个文件里没有按墙钟算的等待截止时刻（白名单 {len(allow)} 项）")
PY
if [ "$(uname -s)" != Linux ]; then echo "本机跳过行为用例（只在 Linux 跑）"; exit 0; fi
cc -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -Wl,--wrap=clock_gettime -o "$out/t" "$repo/android/tests/mono_wait_test.c" -lpthread
echo "【负对照开始】老写法（墙钟截止 + 缺省条件变量）在墙钟前跳下应立刻醒：证明模拟复现了缺陷"
"$out/t" neg
echo "【负对照结束】"
"$out/t"
