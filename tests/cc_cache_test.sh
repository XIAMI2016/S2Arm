#!/bin/bash
# 编译缓存入口单测（tools/cc_cache.sh + tools/ccshim/；临时目录、临时缓存，约 5 秒）：bash tests/cc_cache_test.sh
# 期望（按规则手写，判据只用 ccache 每次编译的命中记录，不用耗时——同一份源再编会被系统缓存吃掉，耗时不可信）：
#   ① 两棵不同目录的树编同一份源：第二棵 1/1 命中，两份 .o 逐字节相同，.o 里没有树的绝对路径
#   ② 第二棵改了头文件内容 → 不命中（头文件进键）
#   ③ 只换 SDKROOT（xcrun 选 SDK 的环境变量，ccache 自己不算进键）→ 不命中（shim 补 -isysroot 进命令行）
#   ④ 纯链接（输入只有 .o）、xcrun 查询类调用原样直通：能链出可执行文件、不进命中记录；xcrun --show-sdk-path 与系统 xcrun 一致
#   ⑦ 一步编链（源文件直接 -o 出可执行文件，11-14 起拆成逐源 -c 走缓存 + 一次链接）：能跑；第一次 0/2、换目录再编 2/2 命中；
#      带 -g 照 clang 一步编链的样出 <输出>.dSYM；编译出错 / 链接出错退出码非 0、报错原样打出；-x 改语言、-E 只预处理的原样直通（不进命中记录）
#   ⑧ 在树下的随机子目录里带 -g 编（Makefile 进 mktemp 目录编）：第二棵也 1/1 命中、.o 逐字节相同
#   ⑤ S2A_CCACHE=0 → 不改 PATH、不设 S2A_CCACHE_BIN
#   ⑨ Linux（S2A_CCACHE_LINUX=1，GitHub 安卓 Vulkan 契约用）：一步编链能跑、第一次 0/2、再编 2/2 命中；编译出错 / 链接出错退出码非 0、报错原样打出；
#      不放 xcrun；不设开关 = PATH 不变、不开缓存。Linux 上只验 ⑨
#   ⑩ 同名头文件遮挡（12-12：夹具把改坏的同名文件拷进排在前面的 -I 目录打变异，ccache 直接模式只核上次记下的头文件、看不出被遮住，
#      命中原版目标文件、变异没编进去）：-I i1 -I i2，先只有 i2/k.h（K=5）编两次、第二次命中、跑出 5；再放 i1/k.h（K=6）→ 不命中、跑出 6。Mac / Linux 两档都验
#   ⑪ 跨次命中（12-13：android-vk 每次运行都换新检出，缓存取回来却一次不命中）：照工作流 + sim_tiers 的顺序先在源检出开、再在随机名的独立检出开，
#      绝对路径、带 -g 一步编链；两轮各用新检出，入口文件的修改时间也不同：第一轮 0/2、第二轮 2/2，跑出 7。
#      旧入口两条原因各自都会让第二轮 0/2：另一个入口目录被当成真编译器（它的修改时间进键）；ccache 4.12.2–4.13.1 把当前目录的绝对路径放进键。只在 Linux 档验
#   没装 ccache 的机器：只验 ④⑤（入口照样能编能链），①②③ 记「没装 ccache，跳过」
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
source "$H/tools/cc_cache.sh"
if [ "$(uname -s)" != Darwin ]; then
  mkdir -p "$T/r/src" "$T/r/tools"; ln -s "$H/tools/ccshim" "$T/r/tools/ccshim"
  printf 'int g(void) { return 7; }\n' > "$T/r/src/b.c"; printf '#include <stdio.h>\nint g(void);\nint main(void) { printf("%%d\\n", g()); return 0; }\n' > "$T/r/src/a.c"
  printf 'int u(void) { int z; return 1; }\n' > "$T/r/src/c.c"
  ro=$( (P0=$PATH; unset S2A_CCACHE_LINUX S2A_CCACHE_BIN; S2A_CCACHE_DIR=$T/c0 s2a_ccache_on "$T/r"; [ "$PATH" = "$P0" ] && [ -z "${S2A_CCACHE_BIN:-}" ] && echo same) )
  ck "⑨ 不设开关：不动 PATH、不开缓存" '[ "$ro" = same ]'
  command -v ccache > /dev/null || { echo "通 ⑨ 没装 ccache，其余跳过"; exit $bad; }
  lon() { export S2A_CCACHE_LINUX=1; S2A_CCACHE_DIR=$T/cache S2A_CCACHE_LOG=$T/l.log s2a_ccache_on "$T/r"; cd "$T/r"; }
  : > "$T/l.log"; o=$( (lon; cc -g -O1 src/a.c src/b.c -o t && ./t) 2>&1)
  ck "⑨ 一步编链：能跑（${o}）、第一次 $(s2a_ccache_sum "$T/l.log")" '[ "$o" = 7 ] && [ "$(s2a_ccache_sum "$T/l.log")" = "命中 0 / 共 2" ]'
  : > "$T/l.log"; o=$( (lon; cc -g -O1 src/a.c src/b.c -o t2 && ./t2) 2>&1)
  ck "⑨ 再编一次：$(s2a_ccache_sum "$T/l.log")、能跑（${o}）" '[ "$o" = 7 ] && [ "$(s2a_ccache_sum "$T/l.log")" = "命中 2 / 共 2" ]'
  o=$( (lon; cc -Wall -Werror src/a.c src/b.c src/c.c -o t3) 2>&1); r=$?
  ck "⑨ 编译出错：退出 ${r}（非 0）、报错带文件行列、没产出可执行文件" '[ $r != 0 ] && grep -q "c.c:1:[0-9]*:" <<< "$o" && [ ! -e "$T/r/t3" ]'
  o=$( (lon; cc src/a.c -o t4) 2>&1); r=$?
  ck "⑨ 链接出错：退出 ${r}（非 0）、报未定义" '[ $r != 0 ] && grep -q "undefined reference" <<< "$o"'
  o=$( (lon; cc -c src/b.c -o b.o && cc src/a.c b.o -o t5 && ./t5) 2>&1)
  ck "⑨ 源 + 现成 .o 编链（${o}）" '[ "$o" = 7 ]'
  mkdir -p "$T/r/i1" "$T/r/i2"; echo '#define K 5' > "$T/r/i2/k.h"; printf '#include "k.h"\nint main(void) { return K; }\n' > "$T/r/src/k.c"
  for n in 1 2; do : > "$T/l.log"; (lon; cc -Ii1 -Ii2 -c src/k.c -o k.o && cc k.o -o k) > /dev/null 2>&1; done; (cd "$T/r" && ./k); r=$?
  ck "⑩ 遮挡前：第二次 $(s2a_ccache_sum "$T/l.log")、跑出 ${r}" '[ $r = 5 ] && [ "$(s2a_ccache_sum "$T/l.log")" = "命中 1 / 共 1" ]'
  echo '#define K 6' > "$T/r/i1/k.h"; : > "$T/l.log"; (lon; cc -Ii1 -Ii2 -c src/k.c -o k.o && cc k.o -o k) > /dev/null 2>&1; (cd "$T/r" && ./k); r=$?
  ck "⑩ 放进同名 i1/k.h 遮住 i2/k.h：$(s2a_ccache_sum "$T/l.log")、跑出 ${r}（变异编进去了）" '[ $r = 6 ] && [ "$(s2a_ccache_sum "$T/l.log")" = "命中 0 / 共 1" ]'
  for n in 1 2; do
    t=$(mktemp -d "$T/run$n.XXXXXX"); : > "$T/l.log"
    for d in "$t/src" "$t/tree"; do mkdir -p "$d/tools/ccshim" "$d/c"; cp "$H/tools/cc_cache.sh" "$d/tools/"; cp "$H/tools/ccshim/shim" "$d/tools/ccshim/"; touch -t "20260${n}010000" "$d/tools/ccshim/shim"; cp "$T/r/src/a.c" "$T/r/src/b.c" "$d/c/"; done
    o=$( (export S2A_CCACHE_LINUX=1 S2A_CCACHE_DIR=$T/cache11 S2A_CCACHE_LOG=$T/l.log; cd "$t/src"; s2a_ccache_on "$t/src"; s2a_ccache_on "$t/tree"; cd "$t/tree"; cc -g -O1 "$t/tree/c/a.c" "$t/tree/c/b.c" -o t && ./t) 2>&1)
    [ $n = 1 ] && w='命中 0 / 共 2' || w='命中 2 / 共 2'
    ck "⑪ 先后开两次入口、第 ${n} 轮新检出：$(s2a_ccache_sum "$T/l.log")（期望 ${w}）、跑出 ${o}" '[ "$o" = 7 ] && [ "$(s2a_ccache_sum "$T/l.log")" = "$w" ]'
  done
  ck "⑨ 入口目录里没有 xcrun" '[ ! -e "$T/r/build/ccshim/xcrun" ] && [ -e "$T/r/build/ccshim/cc" ]'
  [ $bad = 0 ] && echo "cc_cache 单测（Linux 档）全过"; exit $bad
fi
for d in a b; do mkdir -p "$T/$d/src" "$T/$d/tools"; ln -s "$H/tools/ccshim" "$T/$d/tools/ccshim"
  printf '#include "h.h"\nint f(void) { return K; }\n' > "$T/$d/src/x.c"; echo '#define K 3' > "$T/$d/src/h.h"
  printf '#include <stdio.h>\nint main(void) { puts("ok"); return 0; }\n' > "$T/$d/src/m.c"; done
on() { S2A_CCACHE_DIR=$T/cache S2A_CCACHE_LOG=$T/$1.log s2a_ccache_on "$T/$1"; }
cc1() { (on "$1"; cd "$T/$1" && clang -g -O1 -c "$T/$1/src/x.c" -o "$2" 2>&1); }
HAVE=$(command -v ccache || ls /opt/homebrew/bin/ccache 2> /dev/null || true)
if [ -n "$HAVE" ]; then
  cc1 a x.o > /dev/null; cc1 b x.o > /dev/null
  ck "① 第一棵 0/1 命中（$(s2a_ccache_sum "$T/a.log")）" '[ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 1" ]'
  ck "① 第二棵 1/1 命中（$(s2a_ccache_sum "$T/b.log")）" '[ "$(s2a_ccache_sum "$T/b.log")" = "命中 1 / 共 1" ]'
  ck "① 两份 .o 逐字节相同" 'cmp -s "$T/a/x.o" "$T/b/x.o"'
  ck "① .o 里没有树的绝对路径" '! strings -a "$T/b/x.o" | grep -q "$T"'
  # ⑧ 在树下的随机子目录里带 -g 编（graphics/nvn、dsx、metal 的 Makefile 进 mktemp 目录编、命令行最前自带 -ffile-prefix-map=<树根>=）：
  #   第二棵也命中、两份 .o 逐字节相同（11-16：原先编译目录的随机后缀进键，这几份核心库在门禁里永远不命中）
  cc8() { (on "$1"; cd "$T/$1" && s=$(mktemp -d "$T/$1/lib.o.XXXXXX") && cd "$s" && clang -ffile-prefix-map="$T/$1/"= -g -O1 -c "$T/$1/src/x.c" -o x8.o && cp x8.o "$T/$1/x8.o") 2>&1; }
  : > "$T/a.log"; : > "$T/b.log"; cc8 a > /dev/null; cc8 b > /dev/null
  ck "⑧ 随机子目录里编：第一棵 0/1、第二棵 1/1 命中（$(s2a_ccache_sum "$T/a.log")；$(s2a_ccache_sum "$T/b.log")）" '[ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 1" ] && [ "$(s2a_ccache_sum "$T/b.log")" = "命中 1 / 共 1" ]'
  ck "⑧ 随机子目录里编：两份 .o 逐字节相同、不含随机目录名" 'cmp -s "$T/a/x8.o" "$T/b/x8.o" && ! strings -a "$T/b/x8.o" | grep -q "lib.o."'
  echo '#define K 4' > "$T/b/src/h.h"; : > "$T/b.log"; cc1 b x2.o > /dev/null
  ck "② 改头文件内容 → 不命中（$(s2a_ccache_sum "$T/b.log")）" '[ "$(s2a_ccache_sum "$T/b.log")" = "命中 0 / 共 1" ]'
  mkdir -p "$T/b/i1" "$T/b/i2"; echo '#define K 5' > "$T/b/i2/k.h"; printf '#include "k.h"\nint main(void) { return K; }\n' > "$T/b/src/k.c"
  for n in 1 2; do : > "$T/b.log"; (on b; cd "$T/b" && clang -Ii1 -Ii2 -c src/k.c -o k.o && clang k.o -o k) > /dev/null 2>&1; done; (cd "$T/b" && ./k); r=$?
  ck "⑩ 遮挡前：第二次 $(s2a_ccache_sum "$T/b.log")、跑出 ${r}" '[ $r = 5 ] && [ "$(s2a_ccache_sum "$T/b.log")" = "命中 1 / 共 1" ]'
  echo '#define K 6' > "$T/b/i1/k.h"; : > "$T/b.log"; (on b; cd "$T/b" && clang -Ii1 -Ii2 -c src/k.c -o k.o && clang k.o -o k) > /dev/null 2>&1; (cd "$T/b" && ./k); r=$?
  ck "⑩ 放进同名 i1/k.h 遮住 i2/k.h：$(s2a_ccache_sum "$T/b.log")、跑出 ${r}（变异编进去了）" '[ $r = 6 ] && [ "$(s2a_ccache_sum "$T/b.log")" = "命中 0 / 共 1" ]'
  IS=$(/usr/bin/xcrun --sdk iphoneos --show-sdk-path 2> /dev/null)
  if [ -d "$IS" ]; then : > "$T/a.log"; (on a; cd "$T/a" && SDKROOT=$IS clang -target arm64-apple-ios17.0 -O1 -g -c src/x.c -o xi.o; SDKROOT=$(/usr/bin/xcrun --sdk macosx --show-sdk-path) clang -target arm64-apple-ios17.0 -O1 -g -c src/x.c -o xm.o) > /dev/null 2>&1
    ck "③ 只换 SDKROOT → 两次都不命中（$(s2a_ccache_sum "$T/a.log")）" '[ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 2" ]'
  else echo "通 ③ 本机没有 iOS SDK，跳过"; fi
else echo "通 ①②③ 没装 ccache，跳过（入口直通，下面④⑤照验）"; fi
: > "$T/a.log"; o=$( (on a; cd "$T/a" && /usr/bin/xcrun clang -c src/m.c -o m.o && clang m.o -o m && ./m) 2>&1)
ck "④ 纯链接直通：链出可执行文件能跑（${o}）、不进命中记录（$(s2a_ccache_sum "$T/a.log")）" '[ "$o" = ok ] && [ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 0" ]'
if [ -n "$HAVE" ]; then
  printf '#include "h.h"\nint f(void);\nint main(void) { return f() == K ? 0 : 1; }\n' > "$T/a/src/u.c"; cp "$T/a/src/u.c" "$T/b/src/u.c"; echo '#define K 3' > "$T/b/src/h.h"
  : > "$T/a.log"; o=$( (on a; cd "$T/a" && clang -g -O1 src/u.c src/x.c -o u && ./u && echo ran) 2>&1)
  ck "⑦ 一步编链：能跑（${o}）、第一次逐源进缓存（$(s2a_ccache_sum "$T/a.log")）、出 u.dSYM" '[ "$o" = ran ] && [ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 2" ] && [ -d "$T/a/u.dSYM" ]'
  : > "$T/b.log"; o=$( (on b; cd "$T/b" && clang -g -O1 src/u.c src/x.c -o u && ./u && echo ran) 2>&1)
  ck "⑦ 一步编链：换一棵树再编 2/2 命中（$(s2a_ccache_sum "$T/b.log")）、能跑（${o}）" '[ "$o" = ran ] && [ "$(s2a_ccache_sum "$T/b.log")" = "命中 2 / 共 2" ]'
  printf 'int main(void) { return y; }\n' > "$T/a/src/e.c"; o=$( (on a; cd "$T/a" && clang src/e.c -o e) 2>&1); r=$?
  ck "⑦ 一步编链编译出错：退出 ${r}（非 0）、报错带文件行列" '[ $r != 0 ] && grep -q "e.c:1:[0-9]*: error:" <<< "$o"'
  o=$( (on a; cd "$T/a" && clang src/u.c -o e2) 2>&1); r=$?
  ck "⑦ 一步编链链接出错：退出 ${r}（非 0）、报未定义符号" '[ $r != 0 ] && grep -q "Undefined symbols" <<< "$o"'
  : > "$T/a.log"; o=$( (on a; cd "$T/a" && clang -x c src/m.c -o m3 && ./m3) 2>&1)
  ck "⑦ -x 改语言原样直通：能跑（${o}）、不进命中记录（$(s2a_ccache_sum "$T/a.log")）" '[ "$o" = ok ] && [ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 0" ]'
  : > "$T/a.log"; o=$( (on a; cd "$T/a" && clang -E src/u.c -o u.i && grep -c 'int main' u.i) 2>&1)
  ck "⑦ -E 带 -o 只预处理、不拆不链：输出是预处理文本（${o}）、不进命中记录（$(s2a_ccache_sum "$T/a.log")）" '[ "$o" = 1 ] && [ "$(s2a_ccache_sum "$T/a.log")" = "命中 0 / 共 0" ]'
fi
s1=$( (on a; xcrun --sdk macosx --show-sdk-path) ); s0=$(/usr/bin/xcrun --sdk macosx --show-sdk-path)
ck "④ xcrun 查询原样直通（${s1}）" '[ -n "$s1" ] && [ "$s1" = "$s0" ]'
r=$( (S2A_CCACHE=0; unset S2A_CCACHE_BIN; P0=$PATH; S2A_CCACHE_DIR=$T/cache s2a_ccache_on "$T/a"; [ "$PATH" = "$P0" ] && [ -z "${S2A_CCACHE_BIN:-}" ] && echo same) )
ck "⑤ S2A_CCACHE=0 不动 PATH、不开缓存" '[ "$r" = same ]'
# ⑥ 仓库里不提交软链（10-30 出包线：bundle_engine 拒收引擎输入里的软链，tools/ccshim/ 下 6 个软链让 build_app 打不出 App）：
#   tools/ccshim 只有 shim 一个普通文件；开缓存后入口名现建在 <根>/build/ccshim、排在 PATH 最前
ck "⑥ 仓库 tools/ccshim 里没有软链（实得：$(find "$H/tools/ccshim" -type l | wc -l | tr -d ' ') 个）" '[ -z "$(find "$H/tools/ccshim" -type l)" ]'
p6=$( (unset S2A_CCACHE_BIN; S2A_CCACHE_DIR=$T/cache s2a_ccache_on "$T/b"; [ -n "${S2A_CCACHE_BIN:-}" ] || { echo 跳过; exit 0; }; echo "${PATH%%:*}|$(readlink "$T/b/build/ccshim/cc")") )
[ "$p6" = 跳过 ] && echo "⑥ 没装 ccache，跳过入口名检查" || ck "⑥ 对 b 开缓存后 PATH 最前是 b/build/ccshim、cc → b/tools/ccshim/shim（实得：${p6}）" '[ "$p6" = "$T/b/build/ccshim|$T/b/tools/ccshim/shim" ]'

[ $bad = 0 ] && echo "cc_cache 单测全过"; exit $bad
