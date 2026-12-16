#!/usr/bin/env bash
# tests/lib/verdict.sh 的 need_verdict：退出 0 且有收尾行才过；退出 0 没收尾行（0 用例 / 提前退出）红；退出非 0 原样返回。期望手写
set -u; H=$(cd "$(dirname "$0")/.." && pwd); . "$H/tests/lib/verdict.sh"; bad=0
ck() { if [ "$2" = "$3" ]; then echo "通 $1（期望 rc=$2 → 实 rc=$3）"; else echo "不通 $1（期望 rc=$2 → 实 rc=$3）"; bad=1; fi; }
need_verdict '^x: [1-9][0-9]* passed, 0 failed$' bash -c 'echo "x: 3 passed, 0 failed"' > /dev/null; ck "退出 0、有收尾行 → 过" 0 $?
echo '【负对照开始】'
o=$(need_verdict '^x: [1-9][0-9]* passed, 0 failed$' bash -c 'exit 0'); r=$?; ck "退出 0、没输出（0 用例）→ 红" 1 $r
grep -q '【红】退出 0 但输出里没有收尾行' <<< "$o" || { echo "不通 红因行没打"; bad=1; }
need_verdict '^x: [1-9][0-9]* passed, 0 failed$' bash -c 'echo "x: 0 passed, 0 failed"' > /dev/null; ck "退出 0、计数为 0 → 红" 1 $?
need_verdict '^x: [1-9][0-9]* passed, 0 failed$' bash -c 'echo "x: 3 passed, 0 failed"; exit 7' > /dev/null; ck "退出 7、有收尾行 → 原样 7" 7 $?
need_verdict 'ok$' env S2A_VT=1 bash -c '[ "$S2A_VT" = 1 ] && echo ok' > /dev/null; ck "env 前缀照传" 0 $?
o=$(set -e; need_verdict 'ok$' bash -c 'echo 现场行; exit 3'; echo 不该到这); r=$?
ck "调用方 set -e、命令退 3 → 打出输出后返回 3" 3 $r; grep -q 现场行 <<< "$o" || { echo "不通 set -e 下输出没打出"; bad=1; }
echo '【负对照结束】'
exit $bad
