#!/bin/bash
# 门禁覆盖：translator/dsh_batch.py translator/xlock.py graphics/tools/direct/tests/dshfn.py tests/dsh_build_content_test.sh
# dsh_batch 构建按源内容判重编、不信时间戳（约 3 秒，假 dotnet 记参数，不真编）：bash tests/dsh_build_content_test.sh
#   11-02 合入线：gate-host 时钟被手设慢 16 小时，旧 obj 时间戳落在将来，dotnet 增量把新源码当成旧的不重编，nxgal_fp_test 跑到不认 --lib-fp 的旧 dll。
#   期望（按需求手写）：源内容（工程闭包 + 单列文件 + 属性引用文件）和上次编出产物时不同 → 带 --no-incremental；内容没变、只动时间戳或 bin/obj → 不带（产物在就不调 dotnet build，11-06）；编失败不记戳。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
R=$T/repo; mkdir -p $R/translator $R/graphics/nvn/gfx/nvn $R/graphics/tools/direct $R/graphics/metal $R/compat/tree/src
cp "$H/translator/dsh_batch.py" "$H/translator/xlock.py" $R/translator/; cp -R "$H/translator/dmsh_xlate" $R/translator/; cp "$H/graphics/nvn/gfx/nvn/dmsh_chain.h" $R/graphics/nvn/gfx/nvn/   # xlock.py：dsh_batch.py 的跨平台文件锁（#1100 W6）
cp -R "$H/graphics/tools/direct/dsh" "$H/graphics/tools/direct/compiler" $R/graphics/tools/direct/; cp -R "$H/graphics/widen" $R/graphics/; mkdir -p $R/graphics/dsx && cp "$H"/graphics/dsx/gal_spvx.* $R/graphics/dsx/
cp "$H/compat/tree/Directory.Build.props" $R/compat/tree/; for p in Ryujinx.Graphics.Shader Spv.Generator Ryujinx.Common; do cp -R "$H/compat/tree/src/$p" $R/compat/tree/src/; done
rm -rf $R/graphics/tools/direct/dsh/bin $R/graphics/tools/direct/dsh/obj $R/build
# 假 dotnet：build 记一行参数、按 FAKE_RC 退出并放一个 dll；<dll> --xfp 打 16 位十六进制
cat > $T/dotnet <<'EOF'
#!/bin/bash
if [ "$1" = build ]; then echo "$*" >> "$FAKE_LOG"; o=; while [ $# -gt 0 ]; do [ "$1" = -o ] && o=$2; shift; done; [ -n "$o" ] && : > "$o/dsh_batch.dll"; exit "${FAKE_RC:-0}"; fi
[ "${2:-}" = --xfp ] && echo 0123456789abcdef
EOF
chmod +x $T/dotnet
B() { : > $T/log; DOTNET=$T/dotnet FAKE_LOG=$T/log FAKE_RC=${1:-0} python3 -c "import sys; sys.path.insert(0, '$R/translator'); import dsh_batch; dsh_batch.build()" > /dev/null 2>&1; }
full() { grep -q -- --no-incremental $T/log; }
B; ck "① 首编（没有戳）→ 全量重编、记戳" 'full && [ -s $R/build/dsh_batch/.src_digest ]'
B; ck "② 再编、内容没变、产物在 → 不调 dotnet build（11-06 出包速度线：无改动的增量编也要起 MSBuild 几秒）" '[ ! -s $T/log ]'
rm -f $R/build/dsh_batch/dsh_batch.dll; B; ck "②b 内容没变但产物丢了 → 照常编（增量）、不跳过" '! full && [ -s $T/log ]'
mkdir -p $R/graphics/tools/direct/dsh/obj; touch -t 203001010000 $R/graphics/tools/direct/dsh/obj/x.dll $R/build/dsh_batch/dsh_batch.dll; touch $R/graphics/tools/direct/dsh/batch/Program.cs
B; ck "③ 只动时间戳（产物在将来、源码刚 touch）→ 不全量" '! full'
echo x > $R/graphics/tools/direct/dsh/obj/y.cache; B; ck "④ 只动 obj/ → 不全量" '! full'
echo '// t' >> $R/graphics/tools/direct/dsh/batch/Program.cs; B; ck "⑤ 改 batch/Program.cs → 全量" 'full'
f=$(ls $R/compat/tree/src/Ryujinx.Common/*.cs | head -1); echo '// t' >> "$f"; B; ck "⑥ 改引用闭包深处 Ryujinx.Common → 全量" 'full'
echo '// t' >> $R/graphics/nvn/gfx/nvn/dmsh_chain.h; B; ck "⑦ 改属性引用的 dmsh_chain.h → 全量" 'full'
echo '// t' >> $R/graphics/dsx/gal_spvx.c; B; ck "⑧ 改单列的 DshXfpInput gal_spvx.c → 全量" 'full'
echo '// u' >> $R/graphics/tools/direct/dsh/Dsh.cs; B 1; B; ck "⑨ 改源后编失败不记戳 → 下次仍全量" 'full'
DG() { python3 -c "import sys, os; sys.path.insert(0, '$R/translator'); import dsh_batch; print(dsh_batch.src_digest(os.path.join(dsh_batch.DSH, 'batch', 'dsh_batch.csproj')))"; }
d0=$(DG); mkdir -p $R/graphics/tools/direct/dsh/batch/__pycache__; echo pyc > $R/graphics/tools/direct/dsh/batch/__pycache__/x.cpython-312.pyc; echo pyc > $R/graphics/tools/direct/dsh/batch/y.pyc
ck "⑨b 工程目录里多出 __pycache__/ 与 .pyc（python 不带 -B 跑生成，不是源码）→ 摘要不变（12-04 0.7.0 候选 Mac App 内置 dsh_vklib 因此判不符）" '[ "$(DG)" = "$d0" ]'
rm -rf $R/graphics/tools/direct/dsh/batch/__pycache__ $R/graphics/tools/direct/dsh/batch/y.pyc
# 启动器内置件（S2A_PREBUILT_TOOLS/dsh_batch，bundle_engine.py 发版时以 NativeAOT 单文件编好并写源码摘要，11-06）：摘要相同 → 用内置件单文件直接执行、不调 dotnet build；
#   摘要不同 / 缺件（App 装坏）→ 报红重装、不回落现编（玩家机没有 SDK，同 services/prebuilt_lib.sh 的口径；开发机要现编就不设 S2A_PREBUILT_TOOLS）
P=$T/pre
mkdir -p $P/dsh_batch
printf '#!/bin/bash\n[ "$1" = --xfp ] && echo 0123456789abcdef\n' >$P/dsh_batch/dsh_batch
chmod +x $P/dsh_batch/dsh_batch
python3 -c "import sys; sys.path.insert(0, '$R/translator'); import dsh_batch, os; print(dsh_batch.src_digest(os.path.join(dsh_batch.DSH, 'batch', 'dsh_batch.csproj')))" >$P/dsh_batch/.src_digest
BP() {
  : >$T/log
  S2A_PREBUILT_TOOLS=$P DOTNET=$T/dotnet FAKE_LOG=$T/log python3 -c "import sys; sys.path.insert(0, '$R/translator'); import dsh_batch; print(dsh_batch.build()[0][0])"
}
rm -f $R/build/dsh_batch/dsh_batch.dll
o=$(BP)
ck "⑩ 内置件摘要相同 → 用内置件单文件（${o}）、不调 dotnet build" '[ "$o" = "$P/dsh_batch/dsh_batch" ] && [ ! -s $T/log ]'
echo '// p' >>$R/graphics/tools/direct/dsh/Dsh.cs
o=$(BP 2>&1)
ck "⑪ 源码改过、摘要不同 → 报红重装、不现编（${o}）" '[[ "$o" == *"[RED] App 内置的直连批量进程"* ]] && [ ! -s $T/log ]'
python3 -c "import sys; sys.path.insert(0, '$R/translator'); import dsh_batch, os; print(dsh_batch.src_digest(os.path.join(dsh_batch.DSH, 'batch', 'dsh_batch.csproj')))" >$P/dsh_batch/.src_digest
rm -f $P/dsh_batch/dsh_batch
o=$(BP 2>&1)
ck "⑪b 内置件缺单文件（摘要相同）→ 同样报红重装（${o}）" '[[ "$o" == *"[RED] App 内置的直连批量进程"* ]] && [ ! -s $T/log ]'
# 12-15 nvn_vppack 一次挂死（进程树 CPU 0、300 秒没输出）：单测编 dsh_cmp 的 dshfn.dll() 每次调用都在 C# 构建锁里跑一遍增量编，
#   一组单测轮流占锁，要同一把锁的测试库构建排在后面等；等锁时什么都不打，事后查不出卡在哪、谁拿着
#   ⑫ dshfn.dll()：源码摘要与上次编成时相同、产物在 → 不调 dotnet build（同 ② 的快路）；⑫b 产物丢了 → 照常编
#   ⑬ xlock.held：锁被别人拿着 → 标准错误先打「等锁 <路径>：被 <对方进程号> … 拿着」，拿到后打「拿到 … 等了 N 秒」；没人拿 → 一行都不打；用完不留 .owner
#   反证（改前）：⑫ 每次都调 dotnet build；⑬ 等锁一行不打
mkdir -p $R/graphics/tools/direct/tests; cp "$H/graphics/tools/direct/tests/dshfn.py" $R/graphics/tools/direct/tests/; cp -R "$H/graphics/tools/direct/tests/dsh_cmp" $R/graphics/tools/direct/tests/
rm -rf $R/graphics/tools/direct/tests/dsh_cmp/bin $R/graphics/tools/direct/tests/dsh_cmp/obj
cat > $T/dotnet_cmp <<'D'
#!/bin/bash
[ "$1" = build ] || exit 0; echo "$*" >> "$FAKE_LOG"; mkdir -p "$OUTD"; : > "$OUTD/dsh_cmp.dll"
D
chmod +x $T/dotnet_cmp; OUTD=$R/graphics/tools/direct/tests/dsh_cmp/bin/Release/net10.0
F() { : > $T/log; env -u DSH_CMP_DLL DOTNET=$T/dotnet_cmp FAKE_LOG=$T/log OUTD=$OUTD python3 -c "import sys; sys.path.insert(0, '$R/graphics/tools/direct/tests'); import dshfn; print(dshfn.dll())" > /dev/null 2>&1; }
F; ck "⑫a dshfn 首编 → 调 dotnet build" '[ -s $T/log ]'
F; ck "⑫ dshfn 再取、内容没变、产物在 → 不调 dotnet build" '[ ! -s $T/log ]'
rm -f $OUTD/dsh_cmp.dll; F; ck "⑫b dshfn 产物丢了 → 照常编" '[ -s $T/log ]'
LK=$T/lk/.lock; mkdir -p $T/lk
python3 -c "import sys, time; sys.path.insert(0, '$R/translator'); import xlock
with xlock.held('$LK'): open('$T/held', 'w').close(); time.sleep(3)" & HP=$!
for i in $(seq 1 50); do [ -e $T/held ] && break; sleep 0.1; done
o=$(python3 -c "import sys; sys.path.insert(0, '$R/translator'); import xlock
with xlock.held('$LK'): pass" 2>&1); wait $HP
ck "⑬ 等锁时写明谁拿着（${o%%$'\n'*}）、拿到后写等了多久" '[[ "$o" == *"等锁 ${LK}：被 ${HP} "* ]] && [[ "$o" == *"拿到 ${LK}（等了 "* ]]'
o=$(python3 -c "import sys; sys.path.insert(0, '$R/translator'); import xlock
with xlock.held('$LK'): pass" 2>&1)
ck "⑬b 没人拿 → 一行不打、用完不留 .owner" '[ -z "$o" ] && [ ! -e $LK.owner ]'
[ $bad = 0 ] && echo "dsh_build_content 单测全过" || {
  echo "dsh_build_content 单测有不通"
  exit 1
}
