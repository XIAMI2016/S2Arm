#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 窄子组（< 32 道）上的 warp 32 精确模拟（S2ANarrowWarp）：生产改写 pass 的实际 IR 按工作组逐线程严格执行（含屏障），
#   期望按 Switch 32 道 warp 语义独立算；发散控制流里的交换整支不改、不抛；32 道宿主不改。CPU 检查，不跑 GPU。
# 门禁只看：tests/narrow_warp/* tests/narrow_warp_test.sh compat/tree/src/Ryujinx.Graphics.Shader/Translation/Transforms/S2ANarrowWarp.cs compat/tree/src/Ryujinx.Graphics.Shader/Translation/TranslatorContext.cs
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/verdict.sh"   # need_verdict：退出 0 还要见到收尾行
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
cd "$ROOT/compat/tree"
dotnet build "$ROOT/tests/narrow_warp/NarrowWarp.csproj" -c Release \
  --artifacts-path "$OUT/dotnet" -o "$OUT/tool" \
  -p:UseSharedCompilation=false -m:1 -v minimal
need_verdict '^PASS narrow warp emulation$' dotnet "$OUT/tool/dsh_cmp.dll"
