#!/usr/bin/env bash
# 门禁手动：需要 dotnet（tests/gc_env_read/ 要先 dotnet build）；本机没有 dotnet 时在装了 dotnet 的 Mac 上手动跑。
# GC 上限读回：分三档设 DOTNET_GC* 变量（无 0x 前缀，gclimit.c 口径），
# 读 GCMemoryInfo.TotalAvailableMemoryBytes，断言等于手算期望值。
# 负对照：同档变量加 0x 前缀，读回不得等于期望（证明 0x 前缀确实被忽略）。
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/verdict.sh"   # need_verdict：退出 0 还要见到收尾行
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PROJ="$ROOT/tests/gc_env_read/GcLimitRead.csproj"
BUILD_OUT="$ROOT/build/gc_env_read"

echo "── 构建 GcLimitRead（NativeAOT）──"
dotnet publish "$PROJ" -r osx-arm64 -o "$BUILD_OUT" -c Release --nologo -v q

BIN="$BUILD_OUT/GcLimitRead"

echo ""
echo "── 正对照 ──"

# 总上限档：DOTNET_GCHeapHardLimit=80000000（按十六进制解析）= 2147483648
echo "总上限档："
need_verdict '→ 2147483648  绿$' env DOTNET_GCHeapHardLimit=80000000 "$BIN" --expect 2147483648

# 分堆档：SOH=0x60000000 + LOH=0x20000000 + POH=0x8000000 = 1610612736+536870912+134217728 = 2281701376
echo "分堆档："
need_verdict '→ 2281701376  绿$' env DOTNET_GCHeapHardLimitSOH=60000000 DOTNET_GCHeapHardLimitLOH=20000000 \
DOTNET_GCHeapHardLimitPOH=8000000 "$BIN" --expect 2281701376

# 按需档：SOH=0x18000000 + LOH=0x10000000 + POH=0x4000000 = 402653184+268435456+67108864 = 738197504
echo "按需档："
need_verdict '→ 738197504  绿$' env DOTNET_GCHeapHardLimitSOH=18000000 DOTNET_GCHeapHardLimitLOH=10000000 \
DOTNET_GCHeapHardLimitPOH=4000000 "$BIN" --expect 738197504

echo ""
echo "── 负对照（0x 前缀应被忽略，读回不等于期望）──"
echo "【负对照开始】"

# 总上限加 0x 前缀 → 变量被忽略 → 读回 ≠ 2147483648
echo "总上限-0x："
need_verdict '期望不等于 2147483648 → 实际 [0-9]+  绿$' env DOTNET_GCHeapHardLimit=0x80000000 "$BIN" --not 2147483648

# 分堆加 0x 前缀 → 变量被忽略 → 读回 ≠ 2281701376
echo "分堆-0x："
need_verdict '期望不等于 2281701376 → 实际 [0-9]+  绿$' env DOTNET_GCHeapHardLimitSOH=0x60000000 DOTNET_GCHeapHardLimitLOH=0x20000000 \
DOTNET_GCHeapHardLimitPOH=0x8000000 "$BIN" --not 2281701376

echo "【负对照结束】"
echo ""
echo "全部通过"
