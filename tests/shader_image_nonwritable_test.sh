#!/bin/bash
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Shader/CodeGen/Spirv/Declarations.cs compat/tree/src/Ryujinx.Graphics.Shader/Translation/ResourceManager.cs tests/shader_image_nonwritable/*
# #1165：没被写过的存储图像 / 存储 texel buffer 带 NonWritable（安卓 Mali 顶点阶段直连门槛），写过 / 原子的不带
set -eu
H=$(cd "$(dirname "$0")/.." && pwd)
. "$H/tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出判红）
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
project="$H/tests/shader_image_nonwritable/ShaderImageNonWritable.csproj"
dotnet restore "$project" --configfile "$H/tests/shader_image_nonwritable/NuGet.Config" -p:BaseIntermediateOutputPath="$T/obj/" >/dev/null
dotnet build "$project" --no-restore -o "$T/bin" -p:BaseIntermediateOutputPath="$T/obj/" >/dev/null
need_verdict '^共 [1-9][0-9]* 项，失败 0 项$' dotnet "$T/bin/ShaderImageNonWritable.dll"
