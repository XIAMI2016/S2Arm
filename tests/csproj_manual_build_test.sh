#!/usr/bin/env bash
# 门禁层：合入后
# 门禁预算：1500
# 手动 C# 测试工程只编不跑（12-15 门禁洞：文件头写「门禁手动」的工程要私有游戏数据 / 真 GPU / 设备，门禁不跑，于是也从来没人编——
#   引用的生产代码改了签名，它们编不过也没人知道，等到要手动跑那天才发现）。
#   分母 = tools/gate_decl.py manual 列出的 .csproj（门禁手动声明唯一来源）；逐个 dotnet build，一个编不过即红；编过的个数须等于分母且 > 0。
#   负对照：临时工程里一行 #error，同一编法须判编不过。合入后层跑：手动工程编不过的根因多在它引用的生产代码，路由按工程目录认不出改动。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); cd "$H" || exit 1
DN=${DOTNET:-$HOME/.dotnet/dotnet}; [ -x "$DN" ] || DN=$(command -v dotnet || true)
[ -n "$DN" ] && "$DN" --list-sdks 2> /dev/null | grep -q '^10\.' || { echo "缺 .NET 10 SDK，没跑（环境未就绪）"; exit 75; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
build() {   # <工程> <输出目录>：编过回 0；编不过打末尾 20 行、回 1
    MSBUILDDISABLENODEREUSE=1 S2A_DOTNET_TIMEOUT_S=900 "$DN" build "$1" -c Release --artifacts-path "$2" -p:UseSharedCompilation=false -m:2 -nologo -v q > "$2.log" 2>&1 && return 0
    tail -20 "$2.log"; return 1
}
P=(); while IFS= read -r p; do P+=("$p"); done < <(python3 tools/gate_decl.py manual "$H" | cut -f1 | grep '\.csproj$' | sort -u)
n=${#P[@]}; [ "$n" -gt 0 ] || { echo "【红】门禁手动的 C# 工程一个都没收到（gate_decl manual 输出空）"; exit 1; }
ok=0; bad=0; i=0
for p in "${P[@]}"; do i=$((i + 1))
    if build "$p" "$T/b$i"; then ok=$((ok + 1)); echo "通 编过 $p"; else bad=$((bad + 1)); echo "【红】编不过 $p"; fi
done
echo '【负对照开始】'
mkdir -p "$T/neg"; printf '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType><TargetFramework>net10.0</TargetFramework></PropertyGroup></Project>\n' > "$T/neg/Neg.csproj"
printf 'System.Console.WriteLine(1);\n#error s2a_manual_build_negctl\n' > "$T/neg/Program.cs"
if build "$T/neg/Neg.csproj" "$T/bneg" > /dev/null; then echo "不通 负对照：带 #error 的工程竟判编过"; bad=$((bad + 1)); else echo "通 负对照：带 #error 的工程判编不过"; fi
echo '【负对照结束】'
echo "门禁手动 C# 工程：分母 ${n}，编过 ${ok}，编不过 ${bad}（期望 编过 = 分母、编不过 0）"
[ "$bad" = 0 ] && [ "$ok" = "$n" ]
