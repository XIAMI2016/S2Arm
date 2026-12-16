#!/bin/bash
set -euo pipefail
[ "$(uname -s)" = Darwin ] && command -v xcrun > /dev/null || { echo "ios_layer：iOS 层编链要 macOS + Xcode，本机 $(uname -s) 没跑（环境未就绪）"; exit 75; }
R=$(cd "$(dirname "$0")/.." && pwd -P)
. "$R/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
DN=${DOTNET:-$HOME/.dotnet/dotnet}; [ -x "$DN" ] || DN=$(command -v dotnet)
clang -dynamiclib "$R/tests/ios_layer/fixture.c" -o "$T/libios_attach_fixture.dylib"
printf '%s\n' '<configuration><packageSources><clear /></packageSources></configuration>' > "$T/nuget.config"
"$DN" build "$R/tests/ios_layer/AttachTest.csproj" -c Release -v quiet \
  --configfile "$T/nuget.config" -p:BaseIntermediateOutputPath="$T/obj/" -p:OutputPath="$T/bin/"
need_verdict '^PASS iOS attach: typed failure, caught failure \+ shell notification, stack log, success$' "$DN" "$T/bin/AttachTest.dll" "$T/libios_attach_fixture.dylib"
