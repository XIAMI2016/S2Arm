#!/bin/bash
# 门禁手动：要 .NET SDK 与 NuGet 包（dotnet run 编 S2A.ShaderSplit），同 tests/ue_orch_cancel
# 直连抽取 zlib 解码：固定霍夫曼块（距离码表建满 32 个码）。负对照：换回只建 30 个码的旧表必红（空引用）
set -u
R=$(cd "$(dirname "$0")/.." && pwd); DN=${DOTNET:-$HOME/.dotnet/dotnet}; P=$R/tests/split_inflate_fixed
"$DN" run -c Release --project "$P" || { echo "split_inflate_fixed_test：红"; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/pack/onphone" "$T/tests" && rsync -a --exclude obj --exclude bin "$R/pack/onphone/native_extract" "$T/pack/onphone/" && rsync -a --exclude obj --exclude bin "$P" "$T/tests/"
F=$T/pack/onphone/native_extract/split/Codecs.cs
python3 - "$F" <<'PY'
import sys; p = sys.argv[1]; s = open(p, encoding='utf-8').read()
a = 'fixedDist = Build(Enumerable.Repeat((byte)5, 32).ToArray(), 0, 32, false)'; assert s.count(a) == 1
open(p, 'w', encoding='utf-8').write(s.replace(a, 'fixedDist = Build(Enumerable.Repeat((byte)5, 30).ToArray(), 0, 30, true)'))
PY
echo "【负对照开始】"
if "$DN" run -c Release --project "$T/tests/split_inflate_fixed" > "$T/neg.out" 2>&1; then echo "【负对照结束】"; echo "split_inflate_fixed_test：负对照（旧 30 码表）没红，测试测不到缺陷"; exit 1; fi
grep -a "红" "$T/neg.out" | head -1
echo "【负对照结束】"
echo "split_inflate_fixed_test：全过"
