#!/bin/bash
# 门禁覆盖：compat/tree/src/Ryujinx.Memory/Range/MultiRange.cs compat/tree/src/Ryujinx.Graphics.Gpu/Image/TextureGroup.cs tests/multirange/*
# MultiRange.SliceOverlapsWith 单测（compat/tree/src/Ryujinx.Memory/Range/MultiRange.cs + Ryujinx.Graphics.Gpu/Image/TextureGroup.cs 的 ClearModified 用它）：
#   与 Slice(...).OverlapsWith(...) 逐例等价；多段时 1 万次零分配、旧写法有分配（反证）。约 20 秒：bash tests/multirange_test.sh
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d)
. "$H/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出判红）
need_verdict '^等价：比 [1-9][0-9]* 例.*不等 0 例' env MSBUILDDISABLENODEREUSE=1 timeout 300 dotnet run -c Release --project "$H/tests/multirange/MultiRangeTest.csproj" --artifacts-path "$T/art" > "$T/out.log"; rc=$?; tail -4 "$T/out.log"
rm -rf "$T"; exit $rc
