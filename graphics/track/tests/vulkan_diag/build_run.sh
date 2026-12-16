#!/bin/bash
# Actual Vulkan timing helpers and the cache-generation counter, with no GPU.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
OUT=${1:-"$ROOT/build/tests/vulkan-diag"}
mkdir -p "$OUT"
cat > "$OUT/NuGet.Config" <<'XML'
<configuration><packageSources><clear /></packageSources></configuration>
XML
bash "$ROOT/tools/cs_cache.sh" "$OUT/art" "$HERE/VulkanDiag.csproj" -- bash -c 'dotnet restore "$1" --configfile "$2" --artifacts-path "$3" -p:NuGetAudit=false${4:+ -p:S2AConsumer=$4} && dotnet build "$1" -c Release --no-restore --artifacts-path "$3"${4:+ -p:S2AConsumer=$4}' _ "$HERE/VulkanDiag.csproj" "$OUT/NuGet.Config" "$OUT/art" > "$OUT/build.log" 2>&1   # restore + build（树外缓存 tools/cs_cache.sh；下面 Runtime.Tests 构建时 Exec cc 编 asset_fixture.c，不走缓存）
DLL="$OUT/art/bin/VulkanDiag/release/VulkanDiag.dll"
need_verdict '^PASS Vulkan diagnostic default and cache generation$' env -u S2A_SHADER_CACHE_DIAG dotnet "$DLL"
need_verdict '^PASS Vulkan diagnostic default and cache generation$' env S2A_SHADER_CACHE_DIAG=1 dotnet "$DLL"
# MountShaderPack runs with a frozen production profile and the optional APK asset absent (fixture: graphics/vulkan/runtime/tests/asset_fixture.c).
RUNTIME="$ROOT/graphics/vulkan/runtime/tests/Runtime.Tests.csproj"
dotnet restore "$RUNTIME" --configfile "$OUT/NuGet.Config" --artifacts-path "$OUT/runtime-art" -p:NuGetAudit=false >> "$OUT/build.log" 2>&1
dotnet build "$RUNTIME" -c Release --no-restore --artifacts-path "$OUT/runtime-art" >> "$OUT/build.log" 2>&1
RUNTIME_BIN="$OUT/runtime-art/bin/Runtime.Tests/release"
# APK 资产边界的替身 libs2arm_android 由 Runtime.Tests.csproj 构建时从 asset_fixture.c 生成（缺省 -2 = 资产不存在，带 s2a_test_asset_result）；
#   这里不再另编一份覆盖它（10-30：旧替身 missing_asset.c 没有 s2a_test_asset_result，覆盖后 ShaderPackFallbackChecks 抛 EntryPointNotFound → SIGABRT 134）
need_verdict '^PASS: [1-9][0-9]* production maintenance feature checks' dotnet "$RUNTIME_BIN/Runtime.Tests.dll"
