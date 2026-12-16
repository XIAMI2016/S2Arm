#!/bin/bash
# 门禁覆盖：android/tools/gate_step.sh
# 安卓门禁失败子项摘要按字符截（12-15）：汉字恰好落在第 200 个字符上——
#   ① 「✗ 子项」行：命令 = 「bash -c」前缀凑够、第 200 个字符是「汉」→ 摘要行恰好前 200 个字符、以「汉」结尾、整份摘要是合法 UTF-8；
#   ② 子项自己的红行同样按字符截到 200（第 200 个字符是「字」）；③ 短行原样（对照）。C 区域设置下跑（原先 cut -c 在这里按字节截）。
#   期望按构造手写。反证：改前 gate_step.sh 截成半个字，①② 不通
set -u
H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ok() { echo "通 $1"; }; no() { echo "不通 $1"; bad=1; }
GS=${CUTC_TEST_GATE_STEP:-$H/android/tools/gate_step.sh}
cat > "$T/agg.sh" <<'SH'
set -uo pipefail
source "$1"
s2a_gate_init
s2a_gate_step bash -c "$2" || true
s2a_gate_step bash -c 'echo "FAIL: 短行原样"; exit 1' || true
s2a_gate_finish 1
SH
# 字符数在 UTF-8 下算：「✗ 子项 bash -c 」之后补 n 个 a，使第 200 个字符正好是「汉」；红行「FAIL: 」之后补 m 个 b，使第 200 个字符正好是「字」
n=$(LC_ALL=en_US.UTF-8 bash -c 'p="✗ 子项 bash -c "; echo $(( 199 - ${#p} ))'); m=$((199 - 6))
A=$(printf 'a%.0s' $(seq "$n")); B=$(printf 'b%.0s' $(seq "$m"))
cmd="${A}汉字后面还有=1; echo 'FAIL: ${B}字后面还有'; exit 1"
LC_ALL=C bash "$T/agg.sh" "$GS" "$cmd" > "$T/out.log" 2>&1
sec=$(awk '/【失败子项摘要开始】/ {f = 1; next} /【失败子项摘要结束】/ {f = 0} f' "$T/out.log")
want1="✗ 子项 bash -c ${A}汉"
want2="FAIL: ${B}字"
python3 -c 'import sys; open(sys.argv[1], encoding="utf-8").read()' "$T/out.log" 2> /dev/null && ok "整份输出是合法 UTF-8" || no "输出里有坏字节（截在半个字上）"
grep -qxF -- "$want1" <<< "$sec" && ok "① 「✗ 子项」行恰好前 200 个字符、以「汉」结尾" || no "① 「✗ 子项」行不对：$(grep '^✗ 子项 bash -c a' <<< "$sec" | tail -c 40 | od -An -c | tr -s ' ' | tail -c 60)"
grep -qxF -- "$want2" <<< "$sec" && ok "② 子项红行恰好前 200 个字符、以「字」结尾" || no "② 子项红行不对"
grep -qxF -- "FAIL: 短行原样" <<< "$sec" && ok "③ 短行原样（对照）" || no "③ 短行变了"
[ $bad = 0 ] && echo "安卓门禁摘要按字符截单测全过" || { echo "--- 摘要段 ---"; printf '%s\n' "$sec" | head -8 | cut -c1-120; exit 1; }
