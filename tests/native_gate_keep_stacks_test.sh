#!/bin/bash
# 原生层门禁挂死组的整份调用栈留进本树（runtime/gate.sh，临时仓库 + 假 make / 假看门狗，约 1 秒）：bash tests/native_gate_keep_stacks_test.sh
# 期望（按规则手写）：组 zz 被看门狗判挂死（假 tools/nostall.py：往 --watch 目录写一份 3 KB 的 nostall_stacks.<号>.log、末行「尾部标记」，退 124）→
#   ① build/tests/gate_red/ 里有 zz.<时刻>.<号>.stacks.log，内容是整份（含尾部标记，细节摘录只给前 2 KB 截不到它）
#   ② 门禁输出写明「整份调用栈：<路径>」且路径就是 ① 那份 ③ 整份输出 zz.*.out 照旧留着
#   ④ 再挂 6 次 → .stacks.log 只留最近 5 份
# 反证：改前的 runtime/gate.sh 栈只在临时目录里、门禁一退就删，① 不通（12-15 nvn_vppack 挂死：4 个进程的栈只看到 3 个）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
G=${S2A_NATIVE_GATE_SH:-$H/runtime/gate.sh}
R=$T/repo; mkdir -p "$R/runtime/tests/mk" "$R/tools" "$T/bin"; cp "$G" "$R/runtime/gate.sh"; : > "$R/runtime/tests/mk/zz.mk"
cat > "$R/tools/nostall.py" <<'PY'
import os, sys
a = sys.argv[1:]; d = a[1] if a[:1] == ['--watch'] else None
if d:
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, f'nostall_stacks.{os.getpid()}.log'), 'w') as f:
        f.write('== 进程 1（make）\n' + '    + 811 __wait4\n' * 150 + '尾部标记\n')
print('【红】无进展看门狗：假的，判挂死', file=sys.stderr); sys.exit(124)
PY
printf '#!/bin/bash\necho 不该跑到这里\n' > "$T/bin/make"
printf '#!/bin/bash\nwhile [ $# -gt 0 ]; do case $1 in -k) shift 2;; [0-9]*) shift;; *) break;; esac; done; exec "$@"\n' > "$T/bin/timeout"; chmod +x "$T/bin/make" "$T/bin/timeout"
run() { (cd "$R" && env -u GATE_SKIP -u GATE_CHANGED -u GATE_HOOK_ONLY PATH="$T/bin:$PATH" S2A_CCACHE_BIN=x GATE_ONLY=zz S2A_NATIVE_GATE_TIMES="$T/times" bash runtime/gate.sh > "$T/out" 2>&1); }
run; r=$?
K=$(ls "$R/build/tests/gate_red"/zz.*.stacks.log 2> /dev/null | head -1)
ck "门禁判红（rc=${r}，非 0）" '[ $r != 0 ]'
ck "① 整份栈留在本树：${K:-没有}" '[ -n "$K" ] && grep -q "尾部标记" "$K"'
ck "② 输出写明整份调用栈路径" '[ -n "$K" ] && grep -qF "整份调用栈：$K" "$T/out"'
ck "③ 整份输出照旧留着" 'ls "$R/build/tests/gate_red"/zz.*.out > /dev/null 2>&1'
for i in 1 2 3 4 5 6; do sleep 1; run; done
N=$(ls "$R/build/tests/gate_red"/zz.*.stacks.log | wc -l | tr -d ' ')
ck "④ 再挂 6 次后只留最近 5 份（${N}）" '[ "$N" = 5 ]'
[ $bad = 0 ] && echo "native_gate_keep_stacks 单测全过" || { echo "native_gate_keep_stacks 单测有不通"; sed 's/^/    /' "$T/out" | tail -15; exit 1; }
