#!/bin/bash
# 门禁覆盖：tools/dotnet_lock.c
# 门禁 dotnet 包装不起常驻 Roslyn 编译服务（12-15）：假 dotnet 记下看到的 UseSharedCompilation。期望手写——
#   ① build / publish 没给 → 真 dotnet 看到 false；② 调用方给了 true → 原样 true（不覆盖）；③ 非编译子命令（dotnet x.dll）不加（对照）
#   反证：改前 ① 看到空
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(cd "$(mktemp -d)" && pwd -P); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
cc -O2 -o "$T/dotnet" "${DOTNET_LOCK_C:-$H/tools/dotnet_lock.c}" || { echo "不通 编译 tools/dotnet_lock.c"; exit 1; }
printf '#!/bin/sh\necho "$1 usc=${UseSharedCompilation-<无>}" >> "$LOGF"\n' > "$T/fake"; chmod +x "$T/fake"
export S2A_DOTNET_REAL=$T/fake LOGF=$T/log; unset S2A_DOTNET_LOCK UseSharedCompilation
"$T/dotnet" build x.csproj; "$T/dotnet" publish x.csproj; UseSharedCompilation=true "$T/dotnet" build y.csproj; "$T/dotnet" x.dll
ck "① build / publish 没给 → false（实：$(grep -c "usc=false" $T/log) 行）" '[ "$(grep -cE "^(build|publish) usc=false$" $T/log)" = 2 ]'
ck "② 调用方给 true → 原样 true" 'grep -qx "build usc=true" $T/log'
ck "③ dotnet x.dll 不加（对照）" 'grep -qx "x.dll usc=<无>" $T/log'
[ $bad = 0 ] && echo "dotnet 包装不起常驻编译服务单测全过" || { cat $T/log; exit 1; }
