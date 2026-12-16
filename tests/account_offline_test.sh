#!/usr/bin/env bash
# 门禁覆盖：compat/tree/src/Ryujinx.HLE/HOS/Services/Account/ tests/account_offline/ tests/account_offline_test.sh
# Production account command handlers and async execution with a synthetic host transport/kernel event.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
. "$H/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出判红）
P="$H/tests/account_offline/AccountOffline.csproj"
export MSBUILDDISABLENODEREUSE=1
dotnet restore "$P" -m:1 --configfile "$H/tests/account_offline/nuget.config" -p:NuGetAudit=false --nologo
dotnet build "$P" -c Release -m:1 --no-restore --nologo
need_verdict '^PASS all [1-9][0-9]* checks$' dotnet "$H/tests/account_offline/bin/Release/net10.0/AccountOffline.dll"
