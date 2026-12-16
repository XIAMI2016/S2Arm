#!/bin/bash
# 门禁覆盖：services/S2A.Services/Host.cs tests/host_boot_failure/
# Real filesystem failures through Host.Boot; no fake native layer or renderer.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/verdict.sh"   # need_verdict：退出 0 还要见到收尾行
cd "$(dirname "$0")/.."
DOTNET=${DOTNET:-$HOME/.dotnet/dotnet}; [ -x "$DOTNET" ] || DOTNET=$(command -v dotnet || true)
[ -n "$DOTNET" ] || { echo "host_boot_failure：没有 .NET SDK，没跑（环境未就绪，审计 P1-158）" >&2; exit 75; }
"$DOTNET" build tests/host_boot_failure/HostBootFailure.csproj -c Release --nologo
need_verdict '^Host\.Boot failure admission: 2/2 passed$' "$DOTNET" tests/host_boot_failure/bin/Release/net10.0/HostBootFailure.dll
