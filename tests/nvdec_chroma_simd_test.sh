#!/usr/bin/env bash
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Nvdec/Image/SurfaceReader.cs compat/tree/src/Ryujinx.Graphics.Nvdec/Image/SurfaceWriter.cs tests/nvdec_chroma_simd/*
# Nvdec 色度平面与块线性客体内存互转（ARM64 走 AdvSimd ZIP 快路径）必须与按 OffsetCalculator 逐像素摆放的结果逐字节一致
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib/verdict.sh"   # need_verdict：退出 0 还要见到收尾行
H=$(cd "$(dirname "$0")/.." && pwd -P)
P="$H/tests/nvdec_chroma_simd/NvdecChromaSimd.csproj"
export MSBUILDDISABLENODEREUSE=1
command -v dotnet >/dev/null || { echo 'missing .NET SDK' >&2; exit 75; }
cd "$H/compat/tree"
dotnet build "$P" -c Release -m:1 -p:UseSharedCompilation=false --nologo -v q
need_verdict '^nvdec_chroma_simd: all green \([1-9][0-9]* cases\)$' dotnet "$H/tests/nvdec_chroma_simd/bin/Release/net10.0/NvdecChromaSimd.dll"
