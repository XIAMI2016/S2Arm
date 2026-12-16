#!/bin/bash
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
. "$R/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
PROJECT=$R/tests/frame_pacing/FramePacingTest.csproj
ARTIFACTS=$R/build/frame-pacing-dotnet
bash "$R/tools/cs_cache.sh" "$ARTIFACTS" "$PROJECT" -- dotnet build "$PROJECT" -c Release --artifacts-path "$ARTIFACTS"
need_verdict '^Frame pacing policy and SurfaceFlinger swap interval behavior passed\.$' dotnet run --project "$PROJECT" -c Release --artifacts-path "$ARTIFACTS" --no-build
