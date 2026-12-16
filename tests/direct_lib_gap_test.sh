#!/bin/bash
# 门禁覆盖：graphics/tools/direct/direct_lib.py graphics/tools/direct/runtime_only_lib.sh graphics/tools/direct/runtime_only_lib.py pack/stage_direct_cpso.sh tools/quicktest/one_game.sh tests/direct_lib_gap_test.sh
# 直连库现场抽取退 3（内容缺口）→ 运行时现编空直连库（11-06 Windows 出包机疯狂兔子 / 马力欧高尔夫：Windows 出包机链 pack/orch/oneclick_win.py 直接调 direct_lib.py，
#   不走 Mac 链 pack/stage_extract.sh + pack/stage_direct.sh 的兜底，整单红）：bash tests/direct_lib_gap_test.sh（假仓库 + 桩，约 1 秒）
#   extract.py 换成桩：打「直连库失败：直连抽取 0 支着色器（缺口：桩）」退 3。期望手写（同 tests/stage_direct_test.sh 空库那项）：
#   ① 退 0、末行 🟡「离线 0 支、运行时首遇现编」带原因；输出目录 b-v1/lib.idx 48 字节、头「S2ALIB」版本 1、0 条 0 分片、链号 v1；
#      b-v1/inputs.tsv 有 game 0100AAAA00000000、inputs runtime-only-x<11 位>；shader_map.tsv / keys.tsv 在且空；runtime_only.txt 带原因；game.tsv 拷自配置档
#      shader_facts.tsv / shader_pairs.tsv 在、只有注释行（宿主兜底现编载表要它们，空表 = 全部按缺省答；11-06 疯狂兔子缺表「no answer table」整支失败）
#   ② 输出目录里原有的旧库文件（b-old/old.pak）被换走（原子换进，不留旧链产物）
#   ⑤ 12-10 桩退 4（直连用的工具自己出错）、出 iOS 库 → 同退 3：退 0、🟡 离线 0 支、出空库（11-05 维护者定 Apple 目标照出包）
#   ⑥ 桩退 4、出安卓库（S2A_DIRECT_TARGETS=android）→ 同 Apple 退 0、出空库，留一行 🔴「直连抽取工具出错…不拦出包」（#2584：原先整单失败，Unreal + Oodle 款安卓出包全失败）；
#      桩退 3 出安卓库 🟡 空库、没有红行（合法缺口与工具出错分得开）
#   ③ 反证：桩退 1（基础设施错）→ 照旧退 1、🔴 抽取失败、输出目录不动（旧文件还在）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0; trap 'rm -rf "$T"' EXIT
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
P=$T/repo; mkdir -p $P/graphics/tools/direct $P/graphics/nvn/tools $P/translator $P/graphics/nvn/games $P/pack $P/tools $T/prof
cp "$H/graphics/tools/direct/direct_lib.py" "$H/graphics/tools/direct/runtime_only_lib.sh" "$H/graphics/tools/direct/runtime_only_lib.py" $P/graphics/tools/direct/
cp "$H/tools/progress.py" "$H/tools/pool_workers.py" "$H/tools/clonedir.py" "$H/tools/nostall.py" $P/tools/; cp "$H/graphics/nvn/tools/romfs_list.py" $P/graphics/nvn/tools/
printf 'print("nvn\\t桩")\n' > $P/graphics/nvn/tools/gfx_api.py
printf 'import sys\nprint("%s")\n' "$T/prof" > $P/graphics/nvn/games/game.py; : > $P/graphics/nvn/games/zero_skip.tsv
printf 'def version(): return "v1"\n' > $P/translator/dmsh_chain.py
printf 'game\t0100AAAA00000000\n' > $T/prof/game.tsv
G=$T/root; mkdir -p $G/romfs $G/exefs; echo main > $G/exefs/main; printf 'title_id\t0100aaaa00000000\n' > $G/unpack.tsv
dl() { printf 'print("[直连抽取] 直连库失败：直连抽取 0 支着色器（缺口：桩）")\nraise SystemExit(%s)\n' "$1" > $P/graphics/tools/direct/extract.py
  rm -rf $T/out $T/cache; mkdir -p $T/out/b-old; echo old > $T/out/b-old/old.pak
  env S2A_PY="$(command -v python3)" S2A_DIRECT_CACHE=$T/cache S2A_DIRECT_TARGETS=${2:-ios} S2A_DIRECT_PUBLISH=${2:-ios} J=1 python3 $P/graphics/tools/direct/direct_lib.py $G $T/out > $T/log 2>&1; echo $?; }
rc=$(dl 3); D=$T/out
hdr=$(python3 -c 'import struct,sys; b=open(sys.argv[1],"rb").read(); print(len(b), b[:6]==b"S2ALIB", *struct.unpack_from("<III", b, 8), b[24:36].rstrip(b"\0").decode())' $D/b-v1/lib.idx 2>/dev/null)
ck "① 退 0（真 ${rc}）、🟡 运行时首遇现编带原因、空容器头「${hdr}」、inputs / 空表 / 原因 / game.tsv 都在" \
  '[ "$rc" = 0 ] && tail -1 $T/log | grep -q "🟡 0100AAAA00000000 离线 0 支、运行时首遇现编（直连库失败：直连抽取 0 支着色器" && [ "$hdr" = "48 True 1 0 0 v1" ] && grep -qx "game	0100AAAA00000000" $D/b-v1/inputs.tsv && grep -qE "^inputs	runtime-only-x[0-9a-f]{11}$" $D/b-v1/inputs.tsv && [ -f $D/shader_map.tsv ] && [ ! -s $D/shader_map.tsv ] && [ -f $D/keys.tsv ] && [ ! -s $D/keys.tsv ] && grep -q "直连抽取 0 支着色器" $D/runtime_only.txt && [ -f $D/game.tsv ] && [ -f $D/shader_facts.tsv ] && [ -f $D/shader_pairs.tsv ] && ! grep -qv "^#" $D/shader_facts.tsv $D/shader_pairs.tsv'
ck "② 旧库文件被换走" '[ ! -e $D/b-old ]'
rc=$(dl 4); ck "⑤ 工具出错出 iOS 库 → 退 0（真 ${rc}）、🟡 空库、旧文件换走" '[ "$rc" = 0 ] && tail -1 $T/log | grep -q "🟡.*离线 0 支" && [ -f $D/b-v1/lib.idx ] && [ ! -e $D/b-old ]'
rc=$(dl 4 android); ck "⑥ 工具出错出安卓库 → 包照出：退 0（真 ${rc}）、红行在（🔴 直连抽取工具出错…不拦出包）、🟡 离线 0 支、出空库" '[ "$rc" = 0 ] && grep -q "🔴.*直连抽取工具出错.*不拦出包" $T/log && tail -1 $T/log | grep -q "🟡.*直连抽取工具出错.*离线 0 支" && [ -f $D/b-v1/lib.idx ]'
rc=$(dl 3 android); ck "⑥ 合法缺口出安卓库 → 退 0（真 ${rc}）、🟡 离线 0 支、没有红行、不带「工具出错」" '[ "$rc" = 0 ] && tail -1 $T/log | grep -q "🟡.*离线 0 支" && ! grep -q "🔴" $T/log && ! grep -q "工具出错" $T/log'
rc=$(dl 1); ck "③ 反证：桩退 1 → 退 1（真 ${rc}）、🔴 抽取失败、旧文件还在" '[ "$rc" = 1 ] && grep -q "🔴 抽取失败" $T/log && [ -f $D/b-old/old.pak ]'
# ④ 兜底不靠再起子进程（v0.3.0 Windows 8 GB 机：抽取 MemoryError 后兜底里 bash 起 rm 时 cygwin fork 失败 Win32 299，兜底一起倒）：
#   runtime_only_lib.py 在 PATH 清空的环境里也做得完（不调任何外部命令）——清目录、出空库、换进位、拷日志；direct_lib.py 退 3 那段只起这一个 Python、不做别的文件操作
Q=$T/q; mkdir -p $Q/w $Q/c/logs $Q/out/b-old; echo old > $Q/out/b-old/old.pak; echo '[直连抽取] 直连库失败：桩缺口' > $Q/w/extract.log; echo log > $Q/w/a.log; mkdir -p $Q/os/junk
env -i PATH= "$(command -v python3)" "$H/graphics/tools/direct/runtime_only_lib.py" $Q/os v1 0100AAAA00000000 auto $Q/w/gap.txt --gap-from $Q/w/extract.log --swap-to $Q/out --logs-from $Q/w --logs-to $Q/c > $Q/py.log 2>&1; qrc=$?
blk=$(python3 - "$H/graphics/tools/direct/direct_lib.py" <<'PY'
import re, sys
s = open(sys.argv[1], encoding='utf-8').read()
b = s[s.index('if xrc == 3:'):s.index('if xrc != 0:')]
b = '\n'.join(l for l in b.splitlines() if not l.strip().startswith('#'))
bad = [w for w in ('subprocess', 'rmtree', 'shutil', 'os.', 'copy', 'Popen') if w in b]
if b.count('run(') != 1: bad.append(f'run( {b.count("run(")} 次')
print(' '.join(bad))
PY
)
ck "④ 兜底一个进程做完：PATH 清空也退 0（真 ${qrc}）、空库与原因在、旧库换走、日志拷进缓存；direct_lib.py 退 3 那段只起这一个进程（多出的：${blk:-无}）" \
  '[ "$qrc" = 0 ] && [ -f $Q/out/b-v1/lib.idx ] && grep -q "直连库失败：桩缺口" $Q/out/runtime_only.txt && [ ! -e $Q/out/b-old ] && [ -f $Q/c/logs/a.log ] && [ -z "$blk" ]'
# ⑥ 拷日志删不掉旧 logs（D-DCSC，windows/0.6.13 一款走缺口兜底的体育游戏：Windows 上刚删的文件还被别的进程拿着，rmtree 报 WinError 145、紧接着改名报 183，空库已出好却整单失败）。
#   本进程里把 shutil.rmtree 换成遇到 …/logs 或 …/logs.old.* 就报 OSError(145)（门禁机可能以 root 跑，改权限拦不住，所以不用 chmod；不往产品代码加钩子）。
#   期望（手写）：退 0、空库在、新日志 a.log 就位、旧日志 old.log 不在新 logs 里（旧的改名挪开留成 logs.old.<进程号>）、标准错误没有【黄】（拷成了）
Q6=$T/q6; mkdir -p $Q6/w $Q6/c/logs; echo old > $Q6/c/logs/old.log; echo '[直连抽取] 直连库失败：桩缺口' > $Q6/w/extract.log; echo log > $Q6/w/a.log
python3 - "$H/graphics/tools/direct" $Q6 > $Q6/py.log 2>&1 <<'PY'; q6=$?
import os, shutil, sys
sys.path.insert(0, sys.argv[1]); import runtime_only_lib as m; Q = sys.argv[2]; real = shutil.rmtree
def stuck(p, *a, **k):
    if os.path.basename(p) == 'logs' or os.path.basename(p).startswith('logs.old.'): raise OSError(145, '目录不是空的', p)
    return real(p, *a, **k)
shutil.rmtree = stuck
m.main([f'{Q}/os', 'v1', '0100AAAA00000000', 'auto', f'{Q}/w/gap.txt', '--gap-from', f'{Q}/w/extract.log', '--swap-to', f'{Q}/out', '--logs-from', f'{Q}/w', '--logs-to', f'{Q}/c'])
PY
ck "⑥ 旧 logs 删不掉：退 0（真 ${q6}）、空库在、新日志就位、旧日志挪开没混进来、没报【黄】" \
  '[ "$q6" = 0 ] && [ -f $Q6/out/b-v1/lib.idx ] && [ -f $Q6/c/logs/a.log ] && [ ! -e $Q6/c/logs/old.log ] && ls -d $Q6/c/logs.old.* > /dev/null 2>&1 && ! grep -q "【黄】" $Q6/py.log'
# ⑤ 缓存落哪（12-01，同 pack/orch/oneclick_win.py）：S2A_DIRECT_CACHE（整条路径）> S2A_DIRECT_CACHE_ROOT/<程序号大写> > <运行根>/s2arm/cache/direct/<程序号大写>；
#   三处读它的（direct_lib.py、pack/stage_direct_cpso.sh、tools/quicktest/one_game.sh）同一口径。根建不出来 → 退非 0、日志点名那条路径、输出目录不动
where() { printf 'print("[直连抽取] 直连库失败：直连抽取 0 支着色器（缺口：桩）")\nraise SystemExit(3)\n' > $P/graphics/tools/direct/extract.py
  rm -rf $T/out $T/x; mkdir -p $T/out/b-old $T/x/home; echo old > $T/out/b-old/old.pak
  env -u S2A_DIRECT_CACHE -u S2A_DIRECT_CACHE_ROOT -u S2A_RUN_ROOT HOME=$T/x/home S2A_PY="$(command -v python3)" S2A_DIRECT_TARGETS=ios J=1 "$@" python3 $P/graphics/tools/direct/direct_lib.py $G $T/out > $T/log5 2>&1; echo $? > $T/r5
  (cd $T/x && find . -type d -name logs | sed 's|/logs$||' | sort | tr '\n' ' '); }
I=0100AAAA00000000
w=$(where S2A_RUN_ROOT=$T/x/run); ck "⑤ 都不设 → 运行根下（真 ${w}）" '[ "$w" = "./run/s2arm/cache/direct/$I " ]'
w=$(where S2A_RUN_ROOT=$T/x/run S2A_DIRECT_CACHE_ROOT=$T/x/ext); ck "⑤ 设根 → 根/程序号，运行根下不建（真 ${w}）" '[ "$w" = "./ext/$I " ]'
w=$(where S2A_RUN_ROOT=$T/x/run S2A_DIRECT_CACHE_ROOT=$T/x/ext S2A_DIRECT_CACHE=$T/x/one); ck "⑤ 整条路径优先（真 ${w}）" '[ "$w" = "./one " ]'
w=$(where S2A_RUN_ROOT=$T/x/run S2A_DIRECT_CACHE_ROOT=); ck "⑤ 空串等于没设（真 ${w}）" '[ "$w" = "./run/s2arm/cache/direct/$I " ]'
: > $T/ro; where S2A_DIRECT_CACHE_ROOT=$T/ro/gone/direct > /dev/null; r5=$(cat $T/r5)   # 父路径是个普通文件：以 root 跑的门禁机也建不出来（只去写权限拦不住 root）
ck "⑤ 根建不出来 → 退非 0（真 ${r5}）、点名路径、旧库不动" '[ "$r5" != 0 ] && grep -q "$T/ro/gone" $T/log5 && [ -f $T/out/b-old/old.pak ]'
sh3=$(for f in pack/stage_direct_cpso.sh tools/quicktest/one_game.sh; do l=$(grep -m1 -E '^ *(C|DCL)=\$\{S2A_DIRECT_CACHE:-' "$H/$f"); env -u S2A_DIRECT_CACHE S2A_DIRECT_CACHE_ROOT=/ext HOME=/h TID=$I PID=$I bash -c "$l"'; echo "${C:-$DCL}"'; env -u S2A_DIRECT_CACHE -u S2A_DIRECT_CACHE_ROOT -u S2A_RUN_ROOT HOME=/h TID=$I PID=$I bash -c "$l"'; echo "${C:-$DCL}"'; done | sed 's|/logs/direct_fail.log$||' | tr '\n' ' ')
ck "⑤ 两个脚本同口径（真 ${sh3}）" '[ "$sh3" = "/ext/$I /h/.s2arm/run/s2arm/cache/direct/$I /ext/$I /h/.s2arm/run/s2arm/cache/direct/$I " ]'
[ $bad = 0 ] && echo "🟢 直连库抽取缺口单测全通" || { echo "直连库抽取缺口单测：有不通"; tail -5 $T/log; exit 1; }
