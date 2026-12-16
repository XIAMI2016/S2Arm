#!/bin/bash
# Production IR/Analyze/reflection and Metal compilation; never executes GPU work.
# 门禁覆盖：graphics/tools/direct/dsh/Dsh.cs translator/dmsh_xlate/Program.cs tests/direct_resolution_assets/*
set -euo pipefail
# 要编出 Metal 库：spirv-cross 命令行出 MSL、xcrun metal / metallib 编译，只有装了 Xcode 的 Mac 上有。缺了就退 75（环境未就绪，不当绿）；
#   Linux 门禁按 tools/contrib_tools.tsv 交 Mac 门禁，不在本机选它
for t in spirv-val spirv-cross xcrun; do command -v "$t" > /dev/null || { echo "— 本机没有 ${t}（要 Mac + Xcode），跳过 direct_resolution_assets_test"; exit 75; }; done
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出判红）
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
dotnet build "$ROOT/tests/direct_resolution_assets/DirectResolutionAssets.csproj" -c Release \
  --artifacts-path "$OUT/dotnet" -o "$OUT/tool" -p:NuGetAudit=false -p:UseSharedCompilation=false -m:2 -v minimal
need_verdict '^[1-9][0-9]* authored IR → production ABI2 ' dotnet "$OUT/tool/dsh_cmp.dll" "$OUT/assets"
