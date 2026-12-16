#!/bin/bash
# 门禁输入：tools/test_cache.py tools/gate_decl.py tools/gate_route.py
# 扫全仓 / 扫目录的单测，缓存键必须覆盖它真扫的范围（12-10：dotnet_lock_test ⑭ 扫全仓 *.sh，键只认覆盖文件；
#   别的 .sh 改好后键不变，门禁按「同键先红后绿不算绿证据」拿旧红把支退回）：bash tests/scan_key_cover_test.sh
# 期望（按规则手写）：仓库快照里，对每个扫描类单测改一个它扫得到、但它自己文本里没点名的文件 → tools/test_cache.py 算的键变了；
#   负对照：去掉 dotnet_lock_test 头里「# 门禁输入：*.sh」再改同一个 .sh → 键不变（证明这一条覆盖是声明带来的，不是别处顺带）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
R=$T/r; mkdir -p "$R"
(cd "$H" && git ls-files -z | tar --null -T - -cf - 2> /dev/null) | tar -xf - -C "$R" || { echo "不通 拷仓库快照"; exit 1; }
g() { git -C "$R" -c user.name=t -c user.email=t@t -c commit.gpgsign=false -c core.hooksPath=/dev/null "$@"; }
g init -q && g add -A > /dev/null && g commit -qm 快照 || { echo "不通 快照建仓"; exit 1; }
key() { python3 "$R/tools/test_cache.py" key "$R" "$1" 2> /dev/null; }
pick() {   # pick <单测> <grep -E 模式>：仓里第一份匹配、且单测文本里没点名的文件
  local f; for f in $(g ls-files | grep -E "$2"); do grep -qF "$(basename "$f")" "$R/$1" || { echo "$f"; return; }; done; }
touchf() { case $1 in *.swift|*.cs) echo '// key-cover' >> "$R/$1";; *) echo '# key-cover' >> "$R/$1";; esac; }
n=0
while read -r t pat; do
  f=$(pick "$t" "$pat"); [ -n "$f" ] || { ck "${t}：找到一份被扫的文件（${pat}）" false; continue; }
  k0=$(key "$t"); touchf "$f"; k1=$(key "$t"); g checkout -q -- "$f"; n=$((n + 1))
  ck "${t}：改被扫的 ${f} → 键变（${k0:0:8} → ${k1:0:8}）" '[ "$k0" != "-" ] && [ -n "$k0" ] && [ "$k0" != "$k1" ]'
done <<'L'
tests/dotnet_lock_test.sh ^launchers/.*\.sh$
tests/host_build_test.sh ^launchers/.*\.sh$
tests/gfx_generic_callers_test.sh ^launchers/.*\.sh$
tests/runtime_parse_reads_test.sh ^services/.*\.mk$|^graphics/.*\.mk$
tests/space_path_test.sh ^services/.*\.mk$|^graphics/.*\.mk$
tests/reglist_test.py ^launchers/.*\.json$
tests/tt_env_test.sh ^tools/[^/]*\.py$
tests/stage_deps_test.py ^pack/[^/]+/.*\.sh$
tests/report_button_test.py ^launchers/windows/launcher/.*\.cs$
L
# 负对照：去掉 dotnet_lock_test 的门禁输入
echo "【负对照开始】"
f=$(pick tests/dotnet_lock_test.sh '^launchers/.*\.sh$')
sed -i.bak '/^# 门禁输入：\*\.sh$/d' "$R/tests/dotnet_lock_test.sh" && rm -f "$R/tests/dotnet_lock_test.sh.bak"
k0=$(key tests/dotnet_lock_test.sh); touchf "$f"; k1=$(key tests/dotnet_lock_test.sh); g checkout -q -- "$f" tests/dotnet_lock_test.sh
ck "负对照：dotnet_lock_test 去掉「门禁输入：*.sh」→ 改 ${f} 键不变（${k0:0:8} / ${k1:0:8}）" '[ -n "$k0" ] && [ "$k0" = "$k1" ]'
echo "【负对照结束】"
echo "射程：${n} 个扫描类单测"
[ $bad = 0 ] && echo "scan_key_cover：全通" || { echo "scan_key_cover：有不通"; exit 1; }
