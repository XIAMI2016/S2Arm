#!/bin/bash
# 门禁覆盖：tools/nvn_mtl_view.py
# nvn_mtl.m 声明视图生成器单测（约 2 秒）：bash tests/nvn_mtl_view_test.sh
# 正例：小夹具生成共用对象源 + 声明视图，再真编真链一个用视图的小程序，核状态只有一份。期望值手算：
#   视图里文件级变量 extern、函数只剩原型、static const 表原样；共用对象里文件级 static 换成 NVN_HIDDEN；
#   程序调 api(1) = 1 + g_a(3) + k_tab[0](1) = 5；bump() 两次 = 1、2（局部 static 只有一份）；改 g_a = 10 后 api(1) = 12。
# 负对照：四种认不出的文件级写法（宏展开出的定义、宏展开出的声明、宏体带 static 的宏、typeof 表达式声明）
#   必须退出 1、出目录里一个文件都不写——不许悄悄生成一份不全的视图。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(cd "$(mktemp -d)" && pwd -P); bad=0
trap 'rm -rf "$T"' EXIT
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
gen() { ( cd "$H" && python3 tools/nvn_mtl_view.py "$1" "$2" 2>&1 ); }
cat > "$T/ok.m" <<'X'
static int g_a = 3;   // 注释里的 static int 不算
static int (*g_fp)(int);
static const int k_tab[2] = {1, 2};
int api(int x);
static int helper(int x) { return x + g_a + k_tab[0]; }
int api(int x) { return helper(x); }
static inline int bump(void) { static int n; return ++n; }
X
out=$(gen "$T/ok.m" "$T/o"); rc=$?
ck "正例生成退出 0（真结果 rc=${rc}）" '[ "$rc" = 0 ]'
V="$T/o/nvn_mtl_view.h"; S="$T/o/nvn_mtl_shared.inc"
ck "视图：g_a / g_fp 改 extern" 'grep -qx "extern int g_a;" "$V" && grep -qx "extern int (\*g_fp)(int);" "$V"'
ck "视图：static const 表原样" 'grep -qx "static const int k_tab\[2\] = {1, 2};" "$V"'
ck "视图：没有函数体" '! grep -q "return" "$V"'
ck "共用对象：文件级 static 全换成 NVN_HIDDEN" 'grep -q "^NVN_HIDDEN int g_a = 3;" "$S" && ! sed "s#//.*##" "$S" | grep -v "static const\|static int n;" | grep -qw static'
cat > "$T/use.c" <<'X'
#include "nvn_mtl_view.h"
#include <stdio.h>
int main(void) { int a = api(1); int b1 = bump(), b2 = bump(); g_a = 10; printf("%d %d %d %d\n", a, b1, b2, api(1)); return 0; }
X
cc -x c -fno-common -c "$T/o/nvn_mtl_shared.m" -I"$T/o" -o "$T/s.o" > "$T/cc1.log" 2>&1; rc=$?; [ -s "$T/s.o" ] || head -5 "$T/cc1.log"; ck "共用对象编得出（真结果 rc=${rc}）" '[ "$rc" = 0 ] && [ -s "$T/s.o" ]'
cc -fno-common -I"$T/o" "$T/use.c" "$T/s.o" -o "$T/use" > "$T/cc2.log" 2>&1; rc=$?; [ -x "$T/use" ] || head -5 "$T/cc2.log"; ck "用法程序链得上（真结果 rc=${rc}）" '[ "$rc" = 0 ] && [ -x "$T/use" ]'
r=$("$T/use" 2>&1)
ck "真编真链：api(1)=5、bump 1 2、改 g_a 后 api(1)=12（真结果 ${r}）" '[ "$r" = "5 1 2 12" ]'
echo "【负对照开始】四种认不出的写法：生成器必须报错退出 1、不写文件"
n=0
for k in mfun mdecl smac expr; do
  case $k in
    mfun)  printf '#define MK(n) int n(void)\nMK(foo) { return 1; }\n' ;;
    mdecl) printf '#define DECL(n) int n(void)\nDECL(foo);\n' ;;
    smac)  printf '#define CNT(n) static int n\nCNT(c);\n' ;;
    expr)  printf 'static int g_ok;\nstatic __typeof__(1 + 2) gx;\n' ;;
  esac > "$T/$k.m"
  out=$(gen "$T/$k.m" "$T/n_$k"); rc=$?; echo "$out"
  nf=$(ls "$T/n_$k" 2> /dev/null | wc -l | tr -d ' ')
  ck "负对照 ${k}：退出 1（真结果 rc=${rc}）、不写文件（真结果 ${nf} 个）、报错点名" '[ "$rc" = 1 ] && [ "$nf" = 0 ] && grep -q "认不出" <<< "$out"'
  n=$((n + 1))
done
echo "【负对照结束】"
[ "$bad" = 0 ] && echo "✓ nvn_mtl_view_test：正例 1 例真编真链、负对照 ${n} 例全红" || { echo "✗ nvn_mtl_view_test"; exit 1; }
