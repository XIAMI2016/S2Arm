#!/bin/bash
# 门禁输入：*.mk Makefile
#   （12-10：扫描范围进键——只认覆盖文件时，被扫的文件改了键不变，列车拿旧红退回）
# 门禁覆盖：runtime/build.mk runtime/tests/mk/nvn_replay.mk Makefile
# make 解析期的 Python 扫描钉住（12-06 gate2 按组补学）：每组 make 都会在解析期跑这些 $(shell python3 …)，扫一遍源码（实测 202 个文件人人「读」），
#   它们不是组测试结果的依赖，所以带 S2A_GATE_STEP=0、gate2 实读采集不记、漏跑核对不算。依据逐条钉在下面；范围一变（新增解析期 Python 调用、
#   去掉 S2A_GATE_STEP=0、随包表清单被测试配方引用）就红，提醒改动者重判它是不是组的真依赖。期望按仓库现状手写：
#   ① 全部 *.mk / Makefile 里 $(shell … python …) 恰好 3 处：pkg_srcs.py app-tables、weak_link_decl.py flags $(1)、weak_link_decl.py flags replay
#   ② 这 3 处都带 S2A_GATE_STEP=0
#   ③ S2A_APP_TABLES（随包表清单）只被 print-app-tables 引用，不进任何 native-test 配方 → 它扫的文件与组测试结果无关
#   ④ 弱链接扫描的结果进链接参数（真依赖），但只取决于「弱链接[…]」登记行：gate2 decl.weak_changed 见登记行增删就整钩子全跑（这里只核扫描器仍按登记串认）
cd "$(dirname "$0")/.." || exit 2
P=0; F=0; ck(){ if eval "$2"; then P=$((P+1)); echo "通 $1"; else F=$((F+1)); echo "不通 $1"; fi; }
calls=$(git grep -n -E '\$\(shell[^)]*python' -- '*.mk' Makefile)
ck "① 解析期 Python 调用恰好 3 处" '[ "$(printf "%s\n" "$calls" | grep -c .)" = 3 ] && printf "%s" "$calls" | grep -q "pkg_srcs.py app-tables" && printf "%s" "$calls" | grep -q "weak_link_decl.py flags \$(1)" && printf "%s" "$calls" | grep -q "weak_link_decl.py flags replay"'
ck "② 都带 S2A_GATE_STEP=0" '[ "$(printf "%s\n" "$calls" | grep -c "S2A_GATE_STEP=0 python3")" = 3 ]'
ck "③ 随包表清单只给 print-app-tables" '[ "$(git grep -n "\$(S2A_APP_TABLES)" -- "*.mk" Makefile | grep -vc "print-app-tables")" = 0 ]'
ck "④ 弱链接扫描按登记串认" 'grep -q "弱链接\[" tools/weak_link_decl.py'
echo "通 $P / 不通 $F"; [ $F = 0 ]
