#!/bin/bash
# 门禁输入：*.sh
#   （12-10：扫描范围进键——只认覆盖文件时，被扫的文件改了键不变，列车拿旧红退回）
# 门禁覆盖：tools/dotnet_lock.c graphics/gate.sh runtime/gate.sh
# 同一棵树 C# 编译串行（tools/dotnet_lock.c，门禁开头现编；11-10 / 11-11）：假 dotnet 也是编出来的程序（记子命令、开始 / 结束时刻、两个环境变量，睡 NAP 秒），约 15 秒
#   期望按规则手写：① 两份 build 同时起 → 运行区间不重叠；② 别人持锁时 dotnet x.dll 不等锁（持锁者没结束它就跑完）；③ 持锁的 build 被 kill -9 → 下一份照常跑完；
#   ⑥ env -i 只给 DOTNET（S2A_DOTNET_REAL 不在）：自己按 PATH 找真 dotnet、跳过自己（启动器作业环境单测 userenv ③，11-11）
#   ④ 真 dotnet 看到 MSBUILDDISABLENODEREUSE=1；⑤ 调用方给的 DYLD_INSERT_LIBRARIES 原样到真 dotnet（脚本包装会被 SIP 清掉，11-11 服务层 t_native_provider 红）
#   ⑦ 真 dotnet 拉起一个常驻子进程（同 Roslyn 编译服务 VBCSCompiler：继承打开的文件描述符、构建结束后不退）再退出 → 下一份 build 照常跑完
#      （11-11 门禁机：锁 fd 随 exec 留在 dotnet 里、被编译服务继承，锁永远不放，graphics/gate.sh 连挂两次）；⑧ 包装的退出码 = 真 dotnet 的退出码
#   ③ 的「被杀」按门禁的杀法杀整个进程组（包装 + 真 dotnet）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(cd "$(mktemp -d)" && pwd -P); trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
cc -O2 -o "$T/dotnet" "$H/tools/dotnet_lock.c" || { echo "不通 编译 tools/dotnet_lock.c"; exit 1; }
cat > "$T/fake.c" <<'F'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
static double now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec + t.tv_usec / 1e6; }
int main(int c, char **v) {
    FILE *f = fopen(getenv("LOGF"), "a"); const char *nr = getenv("MSBUILDDISABLENODEREUSE"), *dy = getenv("DYLD_INSERT_LIBRARIES");
    fprintf(f, "%s 开始 %.3f nr=%s dy=%s\n", c > 1 ? v[1] : "-", now(), nr ? nr : "", dy ? dy : ""); fflush(f);
    if (getenv("DAEMON") && fork() == 0) { setsid(); sleep(60); _exit(0); }   // ⑦：常驻子进程，继承全部打开的 fd
    if (!(c > 1 && strstr(v[1], ".dll"))) { const char *n = getenv("NAP"); usleep((useconds_t)((n ? atof(n) : 2) * 1e6)); }
    fprintf(f, "%s 结束 %.3f\n", c > 1 ? v[1] : "-", now()); fclose(f); return getenv("RC") ? atoi(getenv("RC")) : 0; }
F
cc -O2 -o "$T/fake" "$T/fake.c" || { echo "不通 编译假 dotnet"; exit 1; }
export S2A_DOTNET_REAL=$T/fake S2A_DOTNET_LOCK=$T/lk LOGF=$T/log; D=$T/dotnet
"$D" build & a=$!; sleep 0.2; "$D" build & b=$!; wait $a $b
ov=$(python3 -c 'import sys
ev = [l.split() for l in open(sys.argv[1])]
s = [float(x[2]) for x in ev if x[1] == "开始"]; e = [float(x[2]) for x in ev if x[1] == "结束"]
print("不重叠" if len(s) == 2 and max(s) >= min(e) - 0.05 else "重叠 %s %s" % (s, e))' $T/log)
ck "① 两份 build 同时起 → 运行区间不重叠（${ov}）" '[ "$ov" = 不重叠 ]'
ck "④ 真 dotnet 看到 MSBUILDDISABLENODEREUSE=1" 'grep -q "nr=1" $T/log'
# ②③⑦⑫ 按先后与退出码判，不按秒数（12-07 墙钟判据清单第 1 项：原判 ≤1 / ≤3 / ≤2 秒，门禁机满载停顿一两秒即误红；同 plock_test ①③⑧⑨ 的修法）。
#   「持锁者已拿到锁」看假 dotnet 写下的「build 开始」行（它在拿到锁之后才写），不靠 sleep 赌；等它的 20 秒只防真挂死
. "$H/tools/safe_killpg.sh"
held() { local i; for i in $(seq 200); do grep -q "^build 开始" $T/log && return 0; sleep 0.1; done; return 1; }
set -m; : > $T/log; NAP=60 "$D" build & a=$!; set +m; held; "$D" x.dll; r2=$?; o2=$(awk '{print $1 $2}' $T/log | tr '\n' ' '); safe_killpg KILL "$a" "$D build"; wait $a 2> /dev/null
ck "② 别人持锁时 dotnet x.dll 不等锁：持锁的 build 还没结束它就跑完了（rc=${r2}，先后 ${o2}）" '[ $r2 = 0 ] && [ "$o2" = "build开始 x.dll开始 x.dll结束 " ]'
set -m; : > $T/log; NAP=60 "$D" build & a=$!; set +m; held; safe_killpg KILL "$a" "$D build"; wait $a 2> /dev/null; NAP=0 perl -e 'alarm 20; exec @ARGV' "$D" build; r3=$?
ck "③ 持锁的 build 被 kill -9 → 下一份照常拿到锁跑完（rc=${r3}；锁没放会一直等到 20 秒闹钟、rc=142）" '[ $r3 = 0 ] && grep -q "^build 结束" $T/log'
printf 'int s2a_dl_test_marker(void) { return 1; }\n' > $T/e.c; cc -shared -o $T/empty.dylib $T/e.c   # 真能插入的空库（插不存在的库 dyld 直接中止）
: > $T/log; env DYLD_INSERT_LIBRARIES=$T/empty.dylib "$D" x.dll 2> /dev/null
ck "⑤ DYLD_INSERT_LIBRARIES 原样传到真 dotnet（$(grep -o 'dy=[^ ]*' $T/log | head -1)）" 'grep -q "dy=$T/empty.dylib" $T/log'
mkdir -p $T/sh $T/rb $T/h; cp $T/dotnet $T/sh/dotnet; cp $T/fake $T/rb/dotnet; : > $T/log
env -i HOME=$T/h PATH=$T/sh:$T/rb LOGF=$T/log $T/sh/dotnet x.dll; r6=$?
ck "⑥ env -i 只给包装：PATH 上跳过自己、找到真 dotnet（rc=${r6}）" '[ $r6 = 0 ] && grep -q "^x.dll 开始" $T/log'
: > $T/log; DAEMON=1 NAP=0 "$D" build; NAP=0 perl -e 'alarm 20; exec @ARGV' "$D" build; r7=$?
pkill -f "$T/fake" 2> /dev/null
ck "⑦ 真 dotnet 留下常驻子进程（睡 60 秒）后，下一份 build 照常跑完（rc=${r7}；锁被子进程继承会等到 20 秒闹钟、rc=142）" '[ $r7 = 0 ]'
RC=3 NAP=0 "$D" build; r8=$?
ck "⑧ 包装退出码 = 真 dotnet 退出码（${r8}，应 3）" '[ $r8 = 3 ]'
# ⑨ 编译并发封顶（11-13）：没自己给 -m 的编译类子命令紧跟子命令补 -m:4（有 S2A_CPU_GATE 时补它，见 ⑨f）；显式 -m / -maxcpucount、S2A_DOTNET_M=0、restore、dotnet x.dll 都不补；S2A_DOTNET_M=6 补 -m:6
printf '#!/bin/bash\necho "$*" >> "$ARGF"\n' > $T/argv.sh; chmod +x $T/argv.sh; export ARGF=$T/argf
m9() { : > $T/argf; env -u S2A_CPU_GATE S2A_DOTNET_REAL=$T/argv.sh S2A_DOTNET_LOCK= "$@" > /dev/null 2>&1; cat $T/argf; }   # 门禁步里跑本单测时环境带 S2A_CPU_GATE：先去掉，⑨a–e 测缺省
ck "⑨a build 无 -m → 补 -m:4（$(m9 "$D" build p.csproj -c Release)）" '[ "$(m9 "$D" build p.csproj -c Release)" = "build -m:4 p.csproj -c Release" ]'
ck "⑨b 显式 -m:2 不动" '[ "$(m9 "$D" build -m:2 p.csproj)" = "build -m:2 p.csproj" ]'
ck "⑨c 显式 -maxcpucount:8 / /m 不动" '[ "$(m9 "$D" publish p.csproj -maxcpucount:8)" = "publish p.csproj -maxcpucount:8" ] && [ "$(m9 "$D" msbuild /m p.proj)" = "msbuild /m p.proj" ]'
ck "⑨d S2A_DOTNET_M=0 不补、=6 补 -m:6" '[ "$(m9 env S2A_DOTNET_M=0 "$D" build p)" = "build p" ] && [ "$(m9 env S2A_DOTNET_M=6 "$D" test p)" = "test -m:6 p" ]'
ck "⑨e restore / x.dll 不补；-- 之后的 -m 不算" '[ "$(m9 "$D" restore p)" = "restore p" ] && [ "$(m9 "$D" x.dll -m)" = "x.dll -m" ] && [ "$(m9 "$D" test p -- -m)" = "test -m:4 p -- -m" ]'
# ⑨f 步内分核（12-14）：没给 S2A_DOTNET_M 时按 S2A_CPU_GATE 补（=2 → -m:2）；两个都给时 S2A_DOTNET_M 优先（6 胜 2）
ck "⑨f S2A_CPU_GATE=2 → 补 -m:2（$(m9 env S2A_CPU_GATE=2 "$D" build p)）；S2A_DOTNET_M=6 优先" '[ "$(m9 env S2A_CPU_GATE=2 "$D" build p)" = "build -m:2 p" ] && [ "$(m9 env S2A_CPU_GATE=2 S2A_DOTNET_M=6 "$D" build p)" = "build -m:6 p" ]'
# ⑩ 组内并行编 C# 的钩子单独跑时自己接锁（11-23：开发者单独跑 runtime/gate.sh，nxaot 与别的组同编 compat/tree 互踩、NU5026；门禁 tools/gate.sh 有锁）
for hk in graphics/gate.sh runtime/gate.sh; do
  ck "⑩ $hk 单独跑时接上 C# 编译锁（没有 S2A_DOTNET_LOCK 就自己编包装、导出 DOTNET / S2A_DOTNET_LOCK）" \
     'grep -q "S2A_DOTNET_LOCK=\$PWD/build/.dotnet_build.lock DOTNET=\$PWD/build/dotnet_lock/dotnet" "$H/$hk"'
done
# ⑪–⑬ 编译时限 S2A_DOTNET_TIMEOUT_S 从拿到锁后起算（12-05：npdm_isa_test「timeout 500」把等锁 250 秒算进去，门禁机满载时假红）
#   ⑪ 持锁者睡 8 秒、等锁者自己编 0 秒、时限 5 秒：等锁若算进时限必超（8 > 5）；不算则离时限还有 5 秒，停顿几秒也不误红
#      （12-07 墙钟判据清单第 1 项冻结注入复测抓到：原「等 3 秒 + 编 1 秒、时限 2 秒」余量只有 1 秒，假 dotnet 被停 1.5 秒就 124）
: > $T/log; NAP=8 "$D" build & a=$!; held; t0=$SECONDS; NAP=0 S2A_DOTNET_TIMEOUT_S=5 "$D" build 2> /dev/null; r11=$?; dt=$((SECONDS - t0)); wait $a
ck "⑪ 等锁约 8 秒 + 编 0 秒、时限 5 秒 → 不算超时（rc=${r11}，${dt} 秒）" '[ $r11 = 0 ] && [ $dt -ge 5 ]'
: > $T/log; NAP=6 S2A_DOTNET_TIMEOUT_S=1 "$D" build 2> $T/e12; r12=$?; p12=$(pgrep -f "^$T/fake build" | tr '\n' ' ')
#   「停了」按进程判：包装返回时假 dotnet 已不在（没被杀会睡满 6 秒、再写「结束」）；不按「2 秒内」判
ck "⑫ 拿到锁后编 6 秒、时限 1 秒 → 退出 124、假 dotnet 已被停（rc=${r12}，残留 [${p12}]）" '[ $r12 = 124 ] && [ -z "$p12" ] && grep -q "编译超过 1 秒" $T/e12 && ! grep -q "结束" $T/log'
: > $T/log; NAP=6 S2A_DOTNET_LOCK= S2A_DOTNET_TIMEOUT_S=1 "$D" build 2> /dev/null; r13=$?
ck "⑬ 不拿锁（S2A_DOTNET_LOCK 空）时限照样生效（rc=${r13}）" '[ $r13 = 124 ]'
# 12-09 放宽：f3a778f83 的正则只认「timeout N dotnet|$DOTNET <编译>」连写，漏了数组展开写法（ns2_nup / ns2_dump 的 RIB 数组）、
#   $DN build / publish、外层 timeout 包 tools/cs_cache.sh（未命中缓存时同样等锁）——并发预检时 ns2_nup_test.sh:17 被误杀报红。
#   services/romfs_index.sh、services/nxaot.sh 是出包路径（玩家机上没有锁包装，换成 env 写法就没时限了），单独处理，这里先放过
w14=$(cd "$H" && git grep -nE 'timeout +[0-9]+[smh]? +(("?\$\{?(DOTNET|DN)\}?"?|dotnet) +(build|publish|restore|test|pack|msbuild) |"\$\{[A-Za-z_]+\[@\]\}"|bash +"?\$\{?[A-Za-z_]+\}?"?/tools/cs_cache\.sh)' -- '*.sh' ':!services/romfs_index.sh' ':!services/nxaot.sh' 2> /dev/null)
ck "⑭ 仓里不再用外层 timeout 包 dotnet 编译（改用 env S2A_DOTNET_TIMEOUT_S=<秒>）$( [ -n "$w14" ] && echo "：$(head -3 <<< "$w14" | tr '\n' ' ')")" '[ -z "$w14" ]'
[ $bad = 0 ] && echo "C# 构建锁单测全过" || { echo "C# 构建锁单测有不通"; cat $T/log; exit 1; }
