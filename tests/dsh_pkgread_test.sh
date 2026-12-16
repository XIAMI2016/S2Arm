#!/bin/bash
# 门禁覆盖：graphics/tools/direct/dsh/batch/PkgRead.cs tests/dsh_pkgread/* tests/dsh_pkgread_test.sh
# 着色器包读法：① 手拼的包各种块长切出的记录逐字节等于手写期望；② 200 MB 的包在 64 MiB 堆上限下建索引、取记录都通，
#   同一上限下整包读一次必须内存不足（上限确实生效）。手机档 GC 上限下整包读近 500 MB 的 ps 包即内存不足（12-09 沙盒档段 7）。
# 负对照：PkgRead.cs 拷一份，块间不留尾巴（跨块的分隔符找不到），① 必须不通。
set -u
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/.." && pwd)
DN=${DOTNET:-$HOME/.dotnet/dotnet}
OUT=$ROOT/build/dsh_pkgread_test; mkdir -p "$OUT"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
bad=0

build() {  # <名> [PkgDir]
  local extra=(); [ -n "${2:-}" ] && extra=(-p:PkgDir="$2")
  "$DN" build "$H/dsh_pkgread/PkgReadTest.csproj" -c Release -nodeReuse:false -p:UseSharedCompilation=false \
    --artifacts-path "$OUT/art-$1" ${extra[@]+"${extra[@]}"} -v quiet -nologo > "$OUT/build-$1.log" 2>&1 \
    || { tail -30 "$OUT/build-$1.log"; echo "不通 编译 $1（期望编过）"; exit 1; }
  find "$OUT/art-$1/bin" -name PkgReadTest.dll | head -1
}

GOOD=$(build good)
mkdir -p "$T/neg"; cp "$ROOT/graphics/tools/direct/dsh/batch/PkgRead.cs" "$T/neg/"
python3 - "$T/neg/PkgRead.cs" <<'PY' || { echo "不通 负对照改写（期望命中 1 处）"; exit 1; }
import sys
p = sys.argv[1]; s = open(p, encoding='utf-8').read()
o = 'keep = Math.Min(total, Sep.Length - 1);'
assert s.count(o) == 1, o
open(p, 'w', encoding='utf-8').write(s.replace(o, 'keep = 0;'))
PY
BAD=$(build neg "$T/neg")

mkdir -p "$T/s1" "$T/s2"
timeout 120 "$DN" "$GOOD" small "$T/s1" > "$OUT/small.log" 2>&1; rc=$?
if [ $rc -eq 0 ] && grep -q '^全通 small' "$OUT/small.log"; then echo "通 手拼包逐字节"; else echo "不通 手拼包 rc=${rc}（期望 0）"; sed -n '1,20p' "$OUT/small.log"; bad=1; fi
echo "【负对照开始】"
timeout 120 "$DN" "$BAD" small "$T/s2" > "$OUT/neg.log" 2>&1; rc=$?
if [ $rc -eq 1 ] && grep -q '^不通 mixed 块 ' "$OUT/neg.log"; then echo "通 负对照不通（$(grep -c '^不通' "$OUT/neg.log") 处）"; else echo "不通 负对照没红（rc=${rc}）"; sed -n '1,20p' "$OUT/neg.log"; bad=1; fi
echo "【负对照结束】"

timeout 120 "$DN" "$GOOD" make "$T/big.bin" || { echo "不通 造 200 MB 包"; exit 1; }
# 堆上限 DOTNET_GCHeapHardLimit=4000000：十六进制、不带 0x，64 MiB（直接写 env：外层 timeout 后不跟数组展开，tests/dotnet_lock_test.sh ⑭）
timeout 120 env DOTNET_GCHeapHardLimit=4000000 "$DN" "$GOOD" big "$T/big.bin" > "$OUT/big.log" 2>&1; rc=$?
if [ $rc -eq 0 ] && grep -q '^全通 big' "$OUT/big.log"; then echo "通 $(cat "$OUT/big.log")"; else echo "不通 大包 rc=${rc}（期望 0）"; sed -n '1,20p' "$OUT/big.log"; bad=1; fi
timeout 120 env DOTNET_GCHeapHardLimit=4000000 "$DN" "$GOOD" readall "$T/big.bin" > "$OUT/readall.log" 2>&1; rc=$?
if [ $rc -eq 2 ]; then echo "通 同一上限下整包读内存不足（上限生效）"; else echo "不通 整包读没撞上限 rc=${rc}（期望 2）"; sed -n '1,5p' "$OUT/readall.log"; bad=1; fi
[ $bad -eq 0 ] && echo "全通" || echo "有不通"
exit $bad
