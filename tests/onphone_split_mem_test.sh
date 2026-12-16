#!/bin/bash
# 门禁覆盖：pack/onphone/native_extract/common/* pack/onphone/native_extract/split/* tests/onphone_split_mem/* tests/onphone_split_mem_test.sh
# 抽取库大缓冲不进 GC 堆：手机出包分堆档（无前缀十六进制 SOH=60000000 LOH=20000000 POH=8000000，即 1536/512/128 MiB）下，
#   约 150 MiB 的 NSO 镜像与 200 MiB 段读 / 210 MiB 整读都通过（期望字节按构造公式另算）。
#   每个用例先核 GC 自报可用上限 = 0x60000000+0x20000000+0x8000000（防档位没生效空转）。
# 负对照：split 源码拷一份，把 NativeMem 的分配改回钉住托管数组（进 POH），同一用例必须 OutOfMemoryException。
set -u
H=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$H/.." && pwd)
DN=${DOTNET:-$HOME/.dotnet/dotnet}
OUT=$ROOT/build/onphone_split_mem_test; mkdir -p "$OUT"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
bad=0
WANT_AVAIL=2281701376

build() {  # <名> [SplitDir]
  local extra=(); [ -n "${2:-}" ] && extra=(-p:SplitDir="$2")
  "$DN" build "$H/onphone_split_mem/SplitMemTest.csproj" -c Release -nodeReuse:false -p:UseSharedCompilation=false \
    --artifacts-path "$OUT/art-$1" ${extra[@]+"${extra[@]}"} -v quiet -nologo > "$OUT/build-$1.log" 2>&1 \
    || { tail -30 "$OUT/build-$1.log"; echo "不通 编译 $1（期望编过）"; exit 1; }
  find "$OUT/art-$1/bin" -name SplitMemTest.dll | head -1
}
run() {  # <dll> <用例> <日志>：分堆档下跑，返回退出码
  local d="$T/$2-$RANDOM"; mkdir -p "$d"
  env DOTNET_GCSegmentSize=2000000 DOTNET_GCHeapHardLimitSOH=60000000 DOTNET_GCHeapHardLimitLOH=20000000 DOTNET_GCHeapHardLimitPOH=8000000 \
    timeout 300 "$DN" "$1" "$2" "$d" > "$3" 2>&1
  local rc=$?; rm -rf "$d"; return $rc
}

GOOD=$(build good)
# 负对照副本
NEG=$T/split-neg; cp -R "$ROOT/pack/onphone/native_extract/split" "$NEG"; rm -rf "$NEG/split_cli"
python3 - "$NEG/Mem.cs" <<'PY' || { echo "不通 负对照改写（期望命中各 1 处）"; exit 1; }
import sys
p = sys.argv[1]; s = open(p, encoding='utf-8').read()
def rep(o, n):
    global s
    assert s.count(o) == 1, o
    s = s.replace(o, n)
rep('    long cap; bool paged;', '    long cap; bool paged; byte[] keep;\n    static byte[] Pin(long n) => GC.AllocateArray<byte>((int)Math.Max(n, 1), pinned: true);')
rep('        var (p, c, pg) = Get(n, zero);', '        keep = Pin(n); var (p, c, pg) = ((nint)Marshal.UnsafeAddrOfPinnedArrayElement(keep, 0), Math.Max(n, 1), false);')
rep('        if (n == N) return;', '        if (n == N) return;\n        if (keep != null) { var k2 = Pin(n); Buffer.MemoryCopy(P, (byte*)Marshal.UnsafeAddrOfPinnedArrayElement(k2, 0), k2.Length, Math.Min(N, n)); keep = k2; P = (byte*)Marshal.UnsafeAddrOfPinnedArrayElement(k2, 0); N = n; return; }')
rep('        if (P == null) return;', '        if (P == null) return;\n        if (keep != null) { keep = null; P = null; return; }')
open(p, 'w', encoding='utf-8').write(s)
PY
BAD=$(build neg "$NEG")

for c in nso read; do
  run "$GOOD" $c "$OUT/good-$c.log"; rc=$?
  av=$(sed -n 's/^avail=//p' "$OUT/good-$c.log" | head -1)
  if [ "$av" = "$WANT_AVAIL" ]; then echo "通 $c 分堆档生效（avail=${av}）"; else echo "不通 $c 分堆档没生效（avail=${av}，期望 ${WANT_AVAIL}）"; bad=1; fi
  if [ $rc -eq 0 ] && grep -q '^全通' "$OUT/good-$c.log"; then echo "通 $c 根修版 rc=0"; else echo "不通 $c 根修版 rc=${rc}（期望 0）"; sed -n '1,30p' "$OUT/good-$c.log"; bad=1; fi
  echo "【负对照开始】"
  run "$BAD" $c "$OUT/neg-$c.log"; rc=$?
  if [ $rc -ne 0 ] && grep -q 'OutOfMemoryException' "$OUT/neg-$c.log"; then echo "通 $c 负对照 OOM（rc=${rc}）：$(grep -m1 'OutOfMemoryException' "$OUT/neg-$c.log")"; else echo "不通 $c 负对照没 OOM（rc=${rc}）"; sed -n '1,20p' "$OUT/neg-$c.log"; bad=1; fi
  echo "【负对照结束】"
done
# 大文件：同一份只映射一次；地址空间放不下（S2A_MAP_MAX=1 当作放不下）时按窗口读，内容相同
for c in map win; do
  d="$T/$c"; mkdir -p "$d"; [ $c = win ] && mx=1 || mx=
  S2A_MAP_MAX=$mx S2A_MAP_LOG="$d/maps.txt" timeout 300 "$DN" "$GOOD" $c "$d" > "$OUT/good-$c.log" 2>&1; rc=$?; rm -rf "$d"
  if [ $rc -eq 0 ] && grep -q '^全通' "$OUT/good-$c.log"; then echo "通 大文件 ${c}：$(grep -c '^通' "$OUT/good-$c.log") 项"; else echo "不通 大文件 ${c} rc=${rc}"; sed -n '1,20p' "$OUT/good-$c.log"; bad=1; fi
done
[ $bad -eq 0 ] && echo "全通" || echo "有不通"
exit $bad
