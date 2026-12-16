#!/bin/bash
# 门禁覆盖：services/S2A.Services/SaveTransfer*.cs tests/save_transfer/ android/cs/savecommit/AndroidDirectoryTransaction.cs android/native/s2a_savecommit.c
# #3245：数据根里存档以外的缓存 / 日志不进存档的数量 / 大小上限（导出不再被它拦），上限对存档范围照旧。造的存档根，不要私有数据
set -euo pipefail
cd "$(dirname "$0")/.."
dotnet="${DOTNET:-$HOME/.dotnet/dotnet}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
"$dotnet" build tests/save_transfer/SaveTransferTest.csproj -c Release --nologo -v q --artifacts-path "$T/artifacts" -p:GeneratePackageOnBuild=false >/dev/null
B="$T/artifacts/bin/SaveTransferTest/release"
# Linux 走安卓的目录原语（Program.cs 开头），它的原生库就是这一份 C 源，现编到程序旁
if [ "$(uname -s)" = Linux ]; then "${CC:-cc}" -std=c11 -O2 -fPIC -shared android/native/s2a_savecommit.c -o "$B/libs2a_native.so"; fi
"$dotnet" "$B/SaveTransferTest.dll" --cache-scope
