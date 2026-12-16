#!/bin/bash
# Production helper IR arithmetic only; never initializes a GPU or a window.
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Shader/SupportBuffer.cs compat/tree/src/Ryujinx.Graphics.Shader/Translation/HelperFunctionManager.cs compat/tree/src/Ryujinx.Graphics.Shader/Translation/Transforms/TexturePass.cs tests/direct_resolution_shader/*
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出判红）
dotnet build "$ROOT/tests/direct_resolution_shader/DirectResolutionShaderTest.csproj" -c Release -p:NuGetAudit=false -m:2 -v minimal "$@"
need_verdict '^Direct resolution production helper IR: [1-9][0-9]* checks passed' dotnet "$ROOT/tests/direct_resolution_shader/bin/Release/net10.0/DirectResolutionShaderTest.dll"
