#!/bin/bash
# 门禁覆盖：tools/coldcheck.py pack/stage_inputs/equiv.tsv
# tools/coldcheck.py 冷改动判定单测（临时 git 仓库，约 1 秒）：bash tests/coldcheck_test.sh
# 期望按头注规则手写：抽取表「入」的文件改了 → 冷（退 10）；同一改动的新内容在 equiv.tsv 登记产物等价 → 不冷（退 0）、输出点名这个文件；
#   登记的是别的内容（sha 对不上）→ 照算冷（12-17 #3288：原先不认等价登记，登记了照报冷）
#   ⑤ 安卓直连编译器身份（12-25 #3497）：DirectClosure.targets 圈定的编译器 *.cs（只顶层）、compat/tree/src/Ryujinx.Graphics.Shader/**/*.cs 改了 → 冷、点名；
#   编译器子目录 cli/（顶层 *.cs 不递归）、圈定目录里被 Remove 的 obj/ → 不冷；改 targets 本身 → 冷。负对照：改前的 coldcheck 对第一种判不冷
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0; PY=${S2A_PY:-python3}
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
g() { git -C $T/r -c user.email=t@t -c user.name=t "$@"; }
mkdir -p $T/r/graphics $T/r/translator $T/r/pack/stage_inputs $T/r/x
echo 'def xlate_fp(): return "fp1"' > $T/r/translator/dmsh_chain.py; echo g > $T/r/graphics/g
printf '入\tx/a.py\n' > $T/r/pack/stage_inputs/extract.tsv; echo 'v = 1' > $T/r/x/a.py
g init -q; g add -A; g commit -qm base; B=$(g rev-parse HEAD)
g checkout -qb br; echo 'v = 1  # 只加注释' > $T/r/x/a.py; g commit -qam edit
o=$("$PY" "$H/tools/coldcheck.py" $T/r $B br); r=$?
ck "入文件改了、没登记 → 冷（rc=${r}：${o}）" '[ $r = 10 ] && [[ "$o" == *"extract阶段键 x/a.py"* ]]'
h=$(shasum -a 256 < $T/r/x/a.py | cut -c1-16); old=$(g rev-parse $B:x/a.py)
printf '# 表头\nx/a.py\t%s\t%s\t%s\t单测\n' "$h" "$old" "$(git -C $T/r cat-file blob $old | shasum -a 256 | cut -c1-16)" > $T/r/pack/stage_inputs/equiv.tsv; g add -A; g commit -qm eq
o=$("$PY" "$H/tools/coldcheck.py" $T/r $B br); r=$?
ck "新内容登记了产物等价 → 不冷（rc=${r}：${o}）" '[ $r = 0 ] && [[ "$o" == *"登记产物等价、不算冷 1 个：x/a.py"* ]]'
echo 'v = 2' > $T/r/x/a.py; g commit -qam real
o=$("$PY" "$H/tools/coldcheck.py" $T/r $B br); r=$?
ck "又改了内容、登记的 sha 对不上 → 照算冷（rc=${r}：${o}）" '[ $r = 10 ] && [[ "$o" == *"extract阶段键 x/a.py"* ]]'
# —— ⑤ 安卓直连编译器身份 ——
R2=$T/r2; mkdir -p $R2/graphics/tools/direct/compiler/cli $R2/compat/tree/src/Ryujinx.Graphics.Shader/a/obj $R2/translator
echo 'def xlate_fp(): return "fp1"' > $R2/translator/dmsh_chain.py
cat > $R2/graphics/tools/direct/compiler/DirectClosure.targets <<'X'
<Project><ItemGroup>
    <DirectClosureSource Include="$(MSBuildThisFileDirectory)*.cs" />
    <DirectClosureSource Include="$(DirectRyuSrc)Ryujinx.Graphics.Shader/**/*.cs;$(DirectRyuSrc)Ryujinx.Graphics.Shader/*.csproj" />
    <DirectClosureSource Remove="**/obj/**;**/bin/**;**/._*;**/*.tmp" />
</ItemGroup></Project>
X
for f in graphics/tools/direct/compiler/DirectShaderCompiler.cs graphics/tools/direct/compiler/cli/Program.cs compat/tree/src/Ryujinx.Graphics.Shader/a/X.cs compat/tree/src/Ryujinx.Graphics.Shader/a/obj/G.cs; do echo 1 > $R2/$f; done
g2() { git -C $R2 -c user.email=t@t -c user.name=t "$@"; }
g2 init -q; g2 add -A; g2 commit -qm base; B2=$(g2 rev-parse HEAD)
c2() { g2 checkout -q $B2; g2 checkout -qB "$1"; echo 2 >> $R2/$2; g2 commit -qam "$1"; }
c2 cmp graphics/tools/direct/compiler/DirectShaderCompiler.cs
o=$("$PY" "$H/tools/coldcheck.py" $R2 $B2 cmp); r=$?
ck "⑤ 编译器顶层 .cs 改了 → 冷、点名（rc=${r}：${o}）" '[ $r = 10 ] && [[ "$o" == *"安卓直连编译器身份"*"DirectShaderCompiler.cs"* ]]'
# 负对照取引入⑤那笔的父提交里的 coldcheck（还没提交时取 HEAD）；历史不全（浅克隆）取不到就不跑这一项
nc=$(git -C "$H" log -1 --format=%H -S closure_hits -- tools/coldcheck.py 2> /dev/null); nc=${nc:+$nc^}
git -C "$H" show "${nc:-HEAD}:tools/coldcheck.py" > $T/old_coldcheck.py 2> /dev/null && ! grep -q closure_hits $T/old_coldcheck.py && {
  echo '【负对照开始】'; o=$("$PY" $T/old_coldcheck.py $R2 $B2 cmp); r=$?
  ck "负对照：改前的 coldcheck 对同一改动判不冷（rc=${r}）" '[ $r = 0 ]'; echo '【负对照结束】'; }
c2 shd compat/tree/src/Ryujinx.Graphics.Shader/a/X.cs
o=$("$PY" "$H/tools/coldcheck.py" $R2 $B2 shd); r=$?
ck "⑤ Ryujinx.Graphics.Shader 深层 .cs 改了 → 冷（rc=${r}）" '[ $r = 10 ] && [[ "$o" == *"Ryujinx.Graphics.Shader/a/X.cs"* ]]'
c2 cli graphics/tools/direct/compiler/cli/Program.cs
o=$("$PY" "$H/tools/coldcheck.py" $R2 $B2 cli); r=$?
ck "⑤ 编译器子目录 cli/（顶层 *.cs 不递归）→ 不冷（rc=${r}：${o}）" '[ $r = 0 ]'
c2 obj compat/tree/src/Ryujinx.Graphics.Shader/a/obj/G.cs
o=$("$PY" "$H/tools/coldcheck.py" $R2 $B2 obj); r=$?
ck "⑤ 圈定目录里 Remove 的 obj/ → 不冷（rc=${r}：${o}）" '[ $r = 0 ]'
c2 tgt graphics/tools/direct/compiler/DirectClosure.targets
o=$("$PY" "$H/tools/coldcheck.py" $R2 $B2 tgt); r=$?
ck "⑤ 改 DirectClosure.targets 本身 → 冷（rc=${r}）" '[ $r = 10 ] && [[ "$o" == *"DirectClosure.targets"* ]]'
rm -rf $T
[ $bad = 0 ] && echo "coldcheck 单测：全通" || echo "coldcheck 单测：有不通"
exit $bad
