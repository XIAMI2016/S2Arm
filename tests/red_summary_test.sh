#!/bin/bash
# 门禁覆盖：tools/gate.sh android/tools/gate_step.sh android/gate.sh graphics/gate.sh runtime/gate.sh
# 红步摘要只取失败子项自己的结论行、反证段不算（11-23 维护者：反证输出混进红行摘要，误导两轮定位）。期望手写：
#   ① 243e72aa 那局的形状（android/gate.sh 聚合钩子：provider 缺导出场景的【红】、save_atomic 变异的 ✗、caps_shape 策略反证的 FAIL、
#      pipe_pend 负对照的 FAIL 都出自通过的子项；唯一失败子项是 demand 的「stop stays bounded near 500ms」）→ 红步摘要的首行与明细只剩 demand 那条，
#      上面四类一条都不出现；② 不经子项聚合的单测：【负对照开始】…【负对照结束】之间的 FAIL 不算，段外的真 FAIL 照算；
#   ③ 反证：layer_edge ⑥ 那条真红日志（没有标记、没有失败子项摘要）重算仍是红、首行仍是「不通 ⑥ 真仓库」
#   ⑤ graphics/gate.sh 红项证据：子项日志里带缩进的「  ✗ ⑦ …」进「判红行」段（11-23：dmsh_reuse 1 例不符，末 30 行全是 ✓、不符条目没留下）；
#      反证：全 ✓ 的日志不出「判红行」段
#   ⑪（12-15）日志夹坏字节、UTF-8 区域设置 → 照样取到真红行；⑫ 日志读不了 → 取材一行【红】带原因（改前两项都是静默空）
#   ⑥ runtime/gate.sh 红组摘录：前面 80 行【红】环境噪声（> 4 KB）、后面一行「FAIL ⑦ …」→ 摘录里有这行 FAIL，且排第一（11-23 nvn_hybrid 三次红都被截掉）；
#      反证：没有 FAIL 的输出摘录照旧有【红】行和末尾行
#   ⑩ 红组输出里有截断的半个汉字（坏 UTF-8）、在 UTF-8 区域设置下摘录：后面的【红】缺件行和 FAIL 行照样进摘录（12-11 m5 macOS awk towc 中止、整段丢失）
#   ⑦⑧ 见用例处注释（12-06 红在长输出中段、门禁守护整份留全文）
#   ⑨ 金样（12-03 main 上 present_residency 那次红的步日志形状，路径换短）：graphics/gate.sh 红项证据每行带「  ┊   」前缀，
#      先是 make 回显的建库配方（里面有 echo "【红】…libspvc.a：建出的库成员数少于目标文件数"），后面才是真因「【红】_s2a_…wait_begin 链接后成了运行期查找」
#      → 结论行是 wait_begin 那条，判红行明细（red_lines）里没有「成员数少于」（原样证据段「┊」照留）；反证：行首就是【红】的结论照旧取（⑧ 的优先级不变）
set -uo pipefail
unset GATE_RED_FULL GATE_RED_FULL_MAX   # 门禁守护（gate2 step.sh）给每步设 GATE_RED_FULL=1：本测各用例自己点名设，不继承（12-06 main 红）
H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d "${TMPDIR:-/tmp}/t_red_sum.XXXXXX"); trap 'rm -rf "$T"' EXIT; bad=0
ok() { echo "通 $1"; }; no() { echo "不通 $1"; bad=1; }
eval "$(grep '^cutc() {' "$H/tools/gate.sh")"   # show 段用 cutc 按字符截（12-12）
eval "$(sed -n '/^# >>> show/,/^# <<< show/p' "$H/tools/gate.sh")"
gl_put() { :; }; CUR=x; L=$T/L; mkdir -p "$L"
sum() { printf '%s\n' "$2" > "$L/s.rc"; cp "$1" "$L/s.log"; show "" s "钩子 测试" 1800; }

# ① 聚合钩子：经真实 gate_step.sh 跑出日志
cat > "$T/agg.sh" <<'SH'
set -euo pipefail
source "$1"
s2a_gate_init
s2a_gate_step bash -c 'echo "【红】原生层没有 s2a_clock_unseen_ns / s2a_clock_register_catchup（接口 v2.14）"; echo "PASS 11 isolated processes"'
s2a_gate_step bash -c 'echo "✗ save_atomic_poll：2/3 例不符"; echo "✓ save_atomic_poll 负对照：缺出口答 0 → 缺出口用例红"'
s2a_gate_step bash -c 'echo "FAIL: [minimal-1.1] tex.fmt_list 与现状选择不同：期望 0x0 → 实测 0x1"; echo "PASS: 策略负对照 红在 tex.fmt_list"'
s2a_gate_step bash -c 'echo "FAIL: second enter follows (line 33)"; echo "RED (2 failures)"; echo "pend: GREEN + negative control RED (ok)"'
rc=0; s2a_gate_step bash -c 'echo "GREEN (0 failures, builds=5)"; echo "FAIL: stop stays bounded near 500ms while build is held (line 277)"; echo "RED (1 failures, builds=5)"; exit 1' || rc=$?
s2a_gate_finish "$rc"
SH
bash "$T/agg.sh" "$H/android/tools/gate_step.sh" > "$T/agg.log" 2>&1
o=$(sum "$T/agg.log" "1 1562")
head1=$(head -1 <<< "$o")
[[ "$head1" == *"stop stays bounded near 500ms"* ]] && ok "① 首行是失败子项 demand 的红（实得：${head1:0:120}）" || no "① 首行应是 demand 计时红，实得：${head1:0:160}"
for k in s2a_clock_unseen_ns save_atomic_poll tex.fmt_list "second enter follows"; do
  grep -qF "$k" <<< "$o" && no "① 摘要里不该有通过子项的「${k}」" || ok "① 摘要里没有通过子项的「${k}」"; done

# ② 单测日志：标记内不算、标记外照算
printf '%s\n' '【负对照开始】' 'FAIL: 变异后该红的用例' '【负对照结束】' 'FAIL: 真坏的用例' 'RED (1 failures)' > "$T/one.log"
o=$(sum "$T/one.log" "1 3")
{ grep -q "FAIL: 真坏的用例" <<< "$o" && ! grep -q "变异后该红" <<< "$o"; } && ok "② 标记内的反证红不进摘要，段外真红照进" || no "② 实得：$o"

# ③ 反证：layer_edge ⑥ 真红日志原样重算仍红
printf '%s\n' '通 ① 越界边报出' '不通 ⑥ 真仓库：未登记 0、豁免过时 0（用时 0.3 秒，只作读数）（分层边：越界边 133 处；未登记 1、豁免过时 0）' '通 ⑦ 路由' 'layer_edge 单测有 1 项不通' > "$T/le.log"
o=$(sum "$T/le.log" "1 1")
{ [[ "$(head -1 <<< "$o")" == *"不通 ⑥ 真仓库"* ]] && [[ "$o" == 🔴* ]]; } && ok "③ 反证：layer_edge ⑥ 真红重算仍红、首行不变" || no "③ 实得：$o"
# ④ 真入口接上了：android/gate.sh 跑整套前 s2a_gate_init、收尾 s2a_gate_finish（11-23：原先 exec 直跑整套，子项隔离从没生效）
g=$(grep -n 's2a_gate_init\|s2a_gate_finish\|bash android/test.sh' "$H/android/gate.sh")
{ grep -q 's2a_gate_init' <<< "$g" && grep -q "trap 's2a_gate_finish" <<< "$g" && ! grep -q '^exec bash android/test.sh' "$H/android/gate.sh" && \
  [ "$(grep -n '^s2a_gate_init' "$H/android/gate.sh" | cut -d: -f1)" -lt "$(grep -n '^bash android/test.sh' "$H/android/gate.sh" | cut -d: -f1)" ]; } \
  && ok "④ android/gate.sh 跑整套前初始化子项隔离、收尾输出失败子项摘要" || no "④ android/gate.sh 没接子项隔离（${g}）"
# ⑤ graphics/gate.sh 红项证据：缩进的 ✗ 行要进「判红行」
eval "$(sed -n '/^evidence() {/,/done; }$/p' "$H/graphics/gate.sh")"
{ echo "  ✓ ① 好"; echo "  ✗ ⑦ 只出 iOS 拿两份齐的仓：命中 / 重编 (2, 1)（期望 (3, 0)）"; for i in $(seq 1 35); do echo "  ✓ 第 $i 项"; done; echo "t_x：1 例不符"; } > "$T/sub.log"
o=$(REDLOGS=" $T/sub.log"; evidence)
{ grep -q "判红行" <<< "$o" && grep -q "2:  ✗ ⑦ 只出 iOS 拿两份齐的仓" <<< "$o"; } && ok "⑤ 缩进的 ✗ 条目留进红项证据" || no "⑤ 红项证据里没有不符条目：$o"
{ echo "  ✓ ① 好"; echo "t_y：0 例不符"; } > "$T/ok.log"
o=$(REDLOGS=" $T/ok.log"; evidence)
grep -q "判红行" <<< "$o" && no "⑤ 反证：全 ✓ 的日志不该有判红行段：$o" || ok "⑤ 反证：全 ✓ 的日志没有判红行段"
# ⑥ runtime/gate.sh 红组摘录：判据行排最前，不被前面的【红】噪声挤出 4 KB
eval "$(sed -n '/^red_excerpt() {/,/^}/p' "$H/runtime/gate.sh")"
{ for i in $(seq 1 80); do echo "[dm] [nvn-mtl] 【红】 shader library directory /w/homes/1/dm-work/build/cache/metal_shader_cache/b-0be3f28548fd does not exist（第 $i 行）"; done
  echo "PASS ⑥ 随包有这一对"; echo "FAIL ⑦ 只有 .lzfse：第一次首遇就拿到拉取管线 0（期望 1）"; for i in $(seq 1 25); do echo "尾 $i"; done; } > "$T/rt.out"
o=$(red_excerpt < "$T/rt.out")
{ [ "$(head -1 <<< "$o")" = "FAIL ⑦ 只有 .lzfse：第一次首遇就拿到拉取管线 0（期望 1）" ] && [ "$(wc -c <<< "$o")" -le 4100 ]; } && ok "⑥ 判据行排第一、摘录不超 4 KB" || no "⑥ 摘录首行：$(head -1 <<< "$o" | cut -c1-120)"
# ⑩ 坏 UTF-8（截断的半个汉字）不让摘录中止
{ echo "make: 开始"; printf '\xe5\x85\n'; echo "【红】native-test-x：本机没有 libavc 源码包 /a/b.tar.gz（先预置）"; echo "FAIL ③ 缺件"; } > "$T/bad.out"
o=$(LC_ALL=en_US.UTF-8 red_excerpt < "$T/bad.out" 2>&1)
{ grep -q "本机没有 libavc 源码包" <<< "$o" && grep -q "FAIL ③ 缺件" <<< "$o" && ! grep -q towc <<< "$o"; } && ok "⑩ 坏 UTF-8 行后面的缺件行、FAIL 行照样进摘录" || no "⑩ 摘录：$(tr '\n' '|' <<< "$o" | cut -c1-200)"
{ echo "[x] 【红】 环境"; for i in $(seq 1 25); do echo "尾 $i"; done; } > "$T/rt2.out"
o=$(red_excerpt < "$T/rt2.out")
{ grep -q "【红】 环境" <<< "$o" && grep -q "尾 25" <<< "$o"; } && ok "⑥ 反证：没有判据行时照旧留【红】行与末尾" || no "⑥ 反证实得：$o"
# ⑦ 红在长输出中段（12-06 android_vk_test 退回只见「[gpu] 【红】GPU 解排不可用」×5，看不到红的是哪条）：开头 5 条产品日志夹带的【红】告警、
#    1500 行 TRACE、正中一条测试脚本的结论「【红】mid_case_vk …」、再 1500 行 PASS → 结论行与明细都点名 mid_case_vk，明细里告警只列一次；
#    GATE_RED_FULL=1 时整份原文跟在后面（行数 = 原文 + 首尾两行），不设时一行全文都不打；超上限时只留上下文，判红行仍在
{ for i in 1 2 3 4 5; do echo "[gpu] 【红】GPU 解排不可用，本局采用 CPU 解排"; done
  for i in $(seq 1 1500); do echo "TRACE draw cb=0x$i count=1"; done
  echo "【红】mid_case_vk 隔离回放用例失败或有 Vulkan 校验错误（rc=1）"
  for i in $(seq 1 1500); do echo "STORAGE_SPAN case_$i: PASS"; done; } > "$T/vk.log"
o=$(sum "$T/vk.log" "1 651")
[[ "$(head -1 <<< "$o")" == *"mid_case_vk"* ]] && ok "⑦ 结论行点名中段的红用例 mid_case_vk" || no "⑦ 结论行：$(head -1 <<< "$o" | cut -c1-160)"
[ "$(grep -c 'GPU 解排不可用' <<< "$o")" = 1 ] && ok "⑦ 明细里告警只列一次" || no "⑦ 告警列了 $(grep -c 'GPU 解排不可用' <<< "$o") 次"
grep -q '‖' <<< "$o" && no "⑦ 没设 GATE_RED_FULL 不该打全文" || ok "⑦ 没设 GATE_RED_FULL 不打全文"
o=$(GATE_RED_FULL=1 sum "$T/vk.log" "1 651")
n=$(grep -c '^    ‖ ' <<< "$o")
{ [ "$n" = 3008 ] && grep -q '^    ‖ STORAGE_SPAN case_1500: PASS$' <<< "$o" && grep -q '^    ‖ 【红步全文结束】$' <<< "$o"; } && ok "⑦ GATE_RED_FULL=1 整份原文 3006 行跟在后面" || no "⑦ 全文行数 ${n}（期望 3008）"
{ for i in $(seq 1 4000); do echo "TRACE draw cb=0x$i"; done; echo "【红】mid_case_big 失败"; for i in $(seq 1 4000); do echo "case_$i: PASS"; done; } > "$T/big.log"
o=$(GATE_RED_FULL=1 GATE_RED_FULL_MAX=1000 sum "$T/big.log" "1 651")
{ grep -q '^    ‖ [0-9]*:【红】mid_case_big' <<< "$o" && grep -q '只留开头 500 行' <<< "$o" && [ "$(grep -c '^    ‖ ' <<< "$o")" -lt 4000 ]; } && ok "⑦ 超上限只留上下文，判红行仍在" || no "⑦ 超上限截法不对"
# ⑧ 反证：用例级失败行仍排在行首【红】前面（判据行优先级不倒挂）
printf '%s\n' '【红】整套有 1 项失败' 'FAIL: test_x (m.C.test_x)' > "$T/p.log"
[[ "$(sum "$T/p.log" "1 1" | head -1)" == *"FAIL: test_x"* ]] && ok "⑧ FAIL 用例行排在行首【红】前" || no "⑧ 优先级倒挂"
# ⑨ 金样：带「┊」前缀的真【红】胜过配方回显里的 echo "【红】…"
{ echo '  ┊   ../../graphics/metal/gal_state.m:250:25: warning: pso_key is only available on macOS 26.0 or newer'
  echo '  ┊   d=$(mktemp -d /t/3/build/dsx/mac/libspvc.a.o.XXXXXX) && trap '"'"'rm -rf "$d"'"'"' EXIT \'
  echo '  ┊   	  && ar rcs /t/3/build/dsx/mac/libspvc.a.$$ "$d"/*.o && { [ $(ar t /t/3/build/dsx/mac/libspvc.a.$$ | grep -c '"'"'\.o$'"'"') -ge $(ls "$d"/*.o | wc -l) ] || { echo "【红】/t/3/build/dsx/mac/libspvc.a：建出的库成员数少于目标文件数"; exit 1; }; } && mv -f x y'
  echo '  ┊   1 warning generated.'
  echo '  ┊   【红】_s2a_android_guest_host_wait_begin 链接后成了运行期查找（清单 dyn 行里没有）：引用方 /t/3/build/nvn/mac/libnvn.a(hle_nvn.c.o)'
  echo '  ┊   【红】_s2a_android_guest_host_wait_end 链接后成了运行期查找（清单 dyn 行里没有）：引用方 /t/3/build/nvn/mac/libnvn.a(hle_nvn.c.o)'
  echo '  ┊   门禁显卡步骤 graphics/gate.sh 上屏驻留：17:11:04 测完（rc=1，持锁 10 秒）'; } > "$T/gold.log"
o=$(sum "$T/gold.log" "1 366")
[[ "$(head -1 <<< "$o")" == *"_s2a_android_guest_host_wait_begin 链接后成了运行期查找"* ]] && ok "⑨ 金样：结论行是真因 wait_begin" || no "⑨ 金样结论行：$(head -1 <<< "$o" | cut -c1-200)"
grep -q "成员数少于" <<< "$(red_lines "$T/gold.log")" && no "⑨ 金样：判红行明细里不该有配方回显的「成员数少于」" || ok "⑨ 金样：配方回显没进判红行明细（原样证据段照留）"
printf '%s\n' '编译中' '【红】清单缺头文件 a.h' > "$T/h.log"
[[ "$(sum "$T/h.log" "1 1" | head -1)" == *"【红】清单缺头文件 a.h"* ]] && ok "⑨ 反证：行首【红】照旧取" || no "⑨ 反证：行首【红】没取到"
# ⑪（12-15）红步日志开头夹半个汉字（非法 UTF-8）、UTF-8 区域设置下：摘要照样取到后面的真红行（改前 macOS awk 整个退出、取材为空）
printf '%s\n' "$(printf '\xe5\x9c')截断的记录" "FAIL: 真红在这（⑪）" > "$T/bad.log"
o7=$(LC_ALL=zh_CN.UTF-8 LANG=zh_CN.UTF-8 red_view "$T/bad.log")
grep -qF "FAIL: 真红在这（⑪）" <<< "$o7" && ok "⑪ 坏字节日志照样取到真红行" || no "⑪ 坏字节日志没取到真红行（实得：${o7:0:120}）"
# ⑫ 解析本身失败（日志读不了）→ 取材里有一行【红】带原因，不是静默空
o8=$(red_view "$T/没有这个日志.log")
grep -q "^【红】门禁解析这一步的日志失败，红因可能不全：.*没有这个日志" <<< "$o8" && ok "⑫ 解析失败报【红】带原因" || no "⑫ 解析失败没报（实得：${o8:0:120}）"
[ $bad = 0 ] && echo "red_summary 单测全过" || echo "red_summary 单测有不通"; exit $bad
