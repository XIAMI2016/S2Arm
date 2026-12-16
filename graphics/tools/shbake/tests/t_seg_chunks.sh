#!/bin/bash
# 免解读缓存分块存储单测（Ryujinx 补丁 seg-chunks，10-24 帧率能耗线）：编 tests/segchunks（S2A.SegChunksTest）并跑；产物与中间件在 <仓库根>/build/segchunks_test。退出 0 = 全过
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../../.." && pwd); OUT=$ROOT/build/segchunks_test
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
mkdir -p "$OUT"
env S2A_DOTNET_TIMEOUT_S=500 bash "$ROOT/tools/cs_cache.sh" "$OUT/art" "$HERE/segchunks/S2A.SegChunksTest.csproj" -- dotnet build "$HERE/segchunks/S2A.SegChunksTest.csproj" -c Release --artifacts-path "$OUT/art" -v quiet -nologo > "$OUT/build.log" 2>&1 || { tail -30 "$OUT/build.log"; echo "期望 编过 → 真结果 编译失败 ✗"; exit 2; }
B=$(find "$OUT/art/bin/S2A.SegChunksTest" -name S2A.SegChunksTest.dll | head -1)
[ -n "$B" ] || { echo "期望 有 S2A.SegChunksTest.dll → 真结果 没找到 ✗"; exit 2; }
need_verdict '^✓ S2A.SegChunksTest：[1-9][0-9]* 项，失败 0' timeout 60 dotnet "$B"
