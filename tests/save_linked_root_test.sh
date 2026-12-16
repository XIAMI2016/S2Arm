#!/bin/bash
# 门禁覆盖：services/S2A.Services/SaveTransfer*.cs tests/save_transfer/
# 存档路径上有链接（游戏库挪到外置盘再链回来、/tmp 系统链接）照常做，只拦解开后跑出存档目录的（诊断 D-R52E）
set -euo pipefail
cd "$(dirname "$0")/.."
dotnet="${DOTNET:-$HOME/.dotnet/dotnet}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
# 编译输出进文件、失败时打出来（12-10：门禁机上编译偶发失败，原先 >/dev/null 吞掉，门禁只见 rc=1、红步全文 0 字节，查不出原因）
"$dotnet" build tests/save_transfer/SaveTransferTest.csproj -c Release --nologo -v q --artifacts-path "$T/artifacts" -p:GeneratePackageOnBuild=false > "$T/build.log" 2>&1 \
  || { echo "【红】编译 SaveTransferTest 失败（末 40 行）："; tail -40 "$T/build.log"; exit 1; }
"$dotnet" "$T/artifacts/bin/SaveTransferTest/release/SaveTransferTest.dll" --linked-root
