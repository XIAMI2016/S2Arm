#!/bin/sh
# PipelineStatePreference 宿主单测：旧无状态记录 vs 新有状态记录的合并，含 has=0 负控。
set -eu
DOTNET=${DOTNET:-dotnet}
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$HERE/../../../.."
"$DOTNET" build graphics/tools/shbake/tests/state/S2A.StateTest.csproj -c Release --nologo -v:q
o=$("$DOTNET" graphics/tools/shbake/tests/state/bin/Release/net10.0/S2A.StateTest.dll 2>&1) || { printf '%s\n' "$o"; exit 1; }
printf '%s\n' "$o"
# 12-15 门禁洞：退出 0 还要见到收尾行「N 通过 / 0 失败」（N > 0），0 用例 / Main 前退出原先判绿
printf '%s\n' "$o" | grep -Eq '^期望 → 真结果：[1-9][0-9]* 通过 / 0 失败$' || { echo "【红】退出 0 但没有收尾行「期望 → 真结果：N 通过 / 0 失败」——用例没跑到或提前退出"; exit 1; }
