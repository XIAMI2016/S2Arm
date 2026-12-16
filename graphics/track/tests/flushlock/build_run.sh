#!/bin/bash
# 回写锁顺序单测（见 Program.cs 头）：编 FlushLock 跑一次。产物进 <仓库根>/build/flushlock（不进仓）。退出码 0 = 全过；死锁时进程 3 秒后自己判失败退出
set -e
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../../.." && pwd); OUT=$ROOT/build/flushlock
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
mkdir -p "$OUT"
env S2A_DOTNET_TIMEOUT_S=900 dotnet build "$HERE/FlushLock.csproj" -c Release -o "$OUT/bin" -v quiet -nologo ${RYU_TREE:+-p:RyuTree=$RYU_TREE} > "$OUT/build.log" 2>&1 || { tail -30 "$OUT/build.log"; exit 2; }
cd "$OUT/bin"
need_verdict '^flushlock：[1-9][0-9]* 项，失败 0$' timeout 60 dotnet FlushLock.dll
