#!/bin/bash
# 门禁覆盖：pack/onphone/native_extract/nxsh/* tests/onphone_nxsh_blobs/* tests/onphone_nxsh_blobs_test.sh
# nxsh 着色器包同键多份取舍确定：30 轮随机到达顺序，p0.pk 每轮都逐字节等于手拼的期望（同键取字节序最小）。
# 负对照：nxsh 源码拷一份，把 Blobs.Put 的取最小改回删掉的 Set 的「同键后到覆盖」，同一用例必须不通。
set -u
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/.." && pwd)
DN=${DOTNET:-$HOME/.dotnet/dotnet}
OUT=$ROOT/build/onphone_nxsh_blobs_test; mkdir -p "$OUT"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
bad=0

build() {  # <名> [NxshDir]
  local extra=(); [ -n "${2:-}" ] && extra=(-p:NxshDir="$2")
  "$DN" build "$H/onphone_nxsh_blobs/NxshBlobsTest.csproj" -c Release -nodeReuse:false -p:UseSharedCompilation=false \
    --artifacts-path "$OUT/art-$1" ${extra[@]+"${extra[@]}"} -v quiet -nologo > "$OUT/build-$1.log" 2>&1 \
    || { tail -30 "$OUT/build-$1.log"; echo "不通 编译 $1（期望编过）"; exit 1; }
  find "$OUT/art-$1/bin" -name NxshBlobsTest.dll | head -1
}

GOOD=$(build good)
NEG=$T/nxsh-neg; cp -R "$ROOT/pack/onphone/native_extract/nxsh" "$NEG"; rm -rf "$NEG/nxsh_cli"
python3 - "$NEG/NxshExtract.cs" <<'PY' || { echo "不通 负对照改写（期望命中 1 处）"; exit 1; }
import sys
p = sys.argv[1]; s = open(p, encoding='utf-8').read()
o = '            if (NxshExtract.SrcWriter.CmpRec(ctl, code, octl, ocode) >= 0) return;\n'
assert s.count(o) == 1, o
s = s.replace(o, '')
open(p, 'w', encoding='utf-8').write(s)
PY
BAD=$(build neg "$NEG")

mkdir -p "$T/good" "$T/neg"
timeout 300 "$DN" "$GOOD" "$T/good" 30 > "$OUT/good.log" 2>&1; rc=$?
if [ $rc -eq 0 ] && grep -q '^全通' "$OUT/good.log"; then echo "通 根修版 $(grep '^轮数=' "$OUT/good.log")"; else echo "不通 根修版 rc=${rc}（期望 0）"; sed -n '1,20p' "$OUT/good.log"; bad=1; fi
echo "【负对照开始】"
timeout 300 "$DN" "$BAD" "$T/neg" 30 > "$OUT/neg.log" 2>&1; rc=$?
if [ $rc -ne 0 ] && grep -q '^轮数=' "$OUT/neg.log" && ! grep -q '^全通' "$OUT/neg.log"; then echo "通 负对照不通（rc=${rc}）：$(grep '^轮数=' "$OUT/neg.log")"; else echo "不通 负对照没红（rc=${rc}）"; sed -n '1,20p' "$OUT/neg.log"; bad=1; fi
echo "【负对照结束】"
[ $bad -eq 0 ] && echo "全通" || echo "有不通"
exit $bad
