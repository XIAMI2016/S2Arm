#!/usr/bin/env bash
# 门禁覆盖：android/tests/save_transfer/shared-export/* services/S2A.Services/SaveTransferExports.cs
# 存档导出共用边界夹具（android/tests/save_transfer/README.md「额外共用导出边界夹具」）：直接编实际 SaveTransferExports.cs，Host/SaveTransfer 为替身，
#   7 项核调用时持有 HostGate、HostStarted/Device 拒绝、空 / 过长 / 非法 UTF-8 与正常响应。
#   12-15 接线：工程在 tests/ 下、自带 7 项判据，却没有门禁步编跑（接线扫描原先只认 tests/ 的直接子文件）。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); . "$H/tests/lib/verdict.sh"
DN=${DOTNET:-$HOME/.dotnet/dotnet}; [ -x "$DN" ] || DN=$(command -v dotnet || true)
[ -n "$DN" ] && "$DN" --list-sdks 2> /dev/null | grep -q '^10\.' || { echo "缺 .NET 10 SDK，没跑（环境未就绪）"; exit 75; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
need_verdict '^PASS 7 shared export ABI boundary checks' env MSBUILDDISABLENODEREUSE=1 S2A_DOTNET_TIMEOUT_S=600 \
  "$DN" run -c Release --project "$H/android/tests/save_transfer/shared-export/Probe.csproj" --artifacts-path "$T/art" -p:UseSharedCompilation=false
