#!/bin/bash
# 门禁覆盖：runtime/fix/match/01001B300B9BE000.tsv pack/fn_match.py runtime/rewriter/rewriter.c
# 01001B300B9BE000 任务环与原子小函数的内存屏障修补表（#3143）单测外壳：python3 tests/fix_jobring_barrier_test.py（合成 NSO，不带游戏原件）
set -u
cd "$(dirname "$0")/.." || exit 1
REW=${REW:-$(python3 pack/rewriter.py c-path 2>/dev/null | tail -1)}; [ -x "$REW" ] || { echo "不通 取不到 C 改写器（python3 pack/rewriter.py c-path）"; exit 1; }
export REW
exec "${S2A_PY:-python3}" -B tests/fix_jobring_barrier_test.py
