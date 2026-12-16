#!/bin/bash
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Shader/Translation/ResourceManager.cs compat/tree/src/Ryujinx.Graphics.Shader/Translation/Transforms/TexturePass.cs tests/shader_txq/*
set -eu
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/verdict.sh"   # need_verdict：退出 0 还要见到收尾行
H=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
project="$H/tests/shader_txq/ShaderTxqTest.csproj"
dotnet restore "$project" --configfile "$H/tests/shader_txq/NuGet.Config" -p:BaseIntermediateOutputPath="$T/obj/" >/dev/null
dotnet build "$project" --no-restore -o "$T/bin" -p:BaseIntermediateOutputPath="$T/obj/" >/dev/null
need_verdict '^PASS indexed TXQ preserves source, sampler and OOB descriptor$' dotnet "$T/bin/ShaderTxqTest.dll"
