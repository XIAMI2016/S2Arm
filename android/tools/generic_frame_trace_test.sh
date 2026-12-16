#!/usr/bin/env bash
set -euo pipefail
android=$(cd "$(dirname "$0")/.." && pwd)
. "$android/../tests/lib/verdict.sh"   # 12-15 门禁洞：退出 0 还要见到测试程序自己的收尾行（0 用例 / Main 前退出原先判绿）
out=$(mktemp -d "${S2A_HOST_OUT_ROOT:-${TMPDIR:-/tmp}}/frame-trace.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
"${CC:-cc}" -shared -fPIC "$android/tests/frame-trace-managed/stub.c" -o "$out/libs2a-frame-test.so"
need_verdict '^frame trace managed gate: pass$' env S2A_FRAME_TEST_LIB="$out/libs2a-frame-test.so" "${DOTNET:-dotnet}" run --project "$android/tests/frame-trace-managed/FrameTrace.csproj" --artifacts-path "$out/artifacts"
