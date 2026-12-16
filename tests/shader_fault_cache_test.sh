#!/bin/bash
# 门禁覆盖：#723 P1 着色器取码失败负缓存（compat/tree/src/Ryujinx.Graphics.Gpu/Shader/S2AShaderFaultCache.cs + tests/shader_fault_cache/*）
# 纯逻辑单测（不引 Ryujinx 工程、不起游戏）：失效三条件、上限淘汰、同键重记不泄漏、第二次派发不调解码器。约 10 秒：bash tests/shader_fault_cache_test.sh
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d)
. "$H/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
need_verdict '^负缓存单测：[1-9][0-9]* 项，失败 0 项$' env MSBUILDDISABLENODEREUSE=1 timeout 300 dotnet run -c Release --project "$H/tests/shader_fault_cache/S2A.ShaderFaultCacheTest.csproj" --artifacts-path "$T/art" > "$T/out.log"; rc=$?; tail -40 "$T/out.log"
rm -rf "$T"; exit $rc
