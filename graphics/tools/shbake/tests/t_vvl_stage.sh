#!/bin/bash
# VVL 着色器资源阶段布局与 Metal 能力表宿主回归。
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../../.." && pwd); OUT=$ROOT/build/vvl_stage_test
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
mkdir -p "$OUT"
env S2A_DOTNET_TIMEOUT_S=400 bash "$ROOT/tools/cs_cache.sh" "$OUT/art" "$HERE/vvl-stage/S2A.VvlStageTest.csproj" -- dotnet build "$HERE/vvl-stage/S2A.VvlStageTest.csproj" -c Release --artifacts-path "$OUT/art" -v quiet -nologo > "$OUT/build.log" 2>&1 || { tail -30 "$OUT/build.log"; exit 2; }
B=$(find "$OUT/art/bin/S2A.VvlStageTest" -name S2A.VvlStageTest.dll | head -1)
[ -n "$B" ] || exit 2
need_verdict '^期望 → 真结果：全过$' timeout 60 dotnet "$B"
