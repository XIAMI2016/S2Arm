#!/bin/bash
# 安卓 Linux CTest 起 colima：单实例锁 + 环境没备好退 75（android/linux_ctest.sh；假 colima 放 PATH 最前，不碰真虚拟机，约 15 秒）：
#   bash tests/linux_ctest_colima_test.sh
# 10-29 起因：colima 实例被删后，列车门禁每批 colima start 一次（建实例要下载约 600 MB 镜像），600 秒被杀、半截下载作废；
#   同时安卓线人工重建也在 start，两边共用同一个 .downloading 文件互相删改，谁也起不来，列车连红。
# 期望（按规则手写）：
#   ① 没有实例 default → 退 75、点名「没有 colima 实例」、一次 start 都不调
#   ② 有实例没在跑、没人持锁 → start 1 次，CTest 通过退 0，用完放锁（12-05 起是内核文件锁 s2a-start.lock.flock，锁文件常驻、判「放了」看锁空闲）
#   ③ 别人持锁（活进程）、2 秒后虚拟机起好 → 自己不 start，等到后退 0
#   ④ 持锁者取到锁后被 kill -9（原 mkdir 锁「建了目录、没写 pid」就被杀会永远等）→ 内核已放锁，start 1 次，退 0
#   ⑤ 别人持锁、一直没起好、S2A_COLIMA_WAIT_S=5 → 退 75、点名「等了」
#   ⑥ 两份同时跑（虚拟机没在跑、start 要 3 秒）→ 合计只 start 1 次，两份都退 0
#   ⑦ 虚拟机里缺 cmake（CTest 段退 75）→ 整体退 75，不是红
#   ⑧（12-10）线程联合单测 android/native/runtime/fault/tests/run_thread.py：有实例没在跑 → 自己按需拉起（start 1 次），
#     不再报「colima 没在跑」退 75（本机巡查闲置 15 分钟会停 colima，原先这步在 Mac 门禁机上整段环境未就绪：start 0 次、退 75）
#   ⑨（12-11）CTest 跑到一半虚拟机被停（colima ssh 失败、之后 status 不在）→ 退 75、点名「跑到一半」，不是红（12-11 一台 Mac 门禁机之鉴：列车据红退回无关的支）
#   ⑩ 同样 ssh 失败但虚拟机还在（CTest 真红）→ 退 1，不被当成环境未就绪
#   ⑪（12-15）虚拟机卡死：colima status 一直不回（孙进程 sleep 600 占着）、S2A_COLIMA_STATUS_S=3 → 10 秒内退 75、点名「不响应」、
#     一次 start 都不调、卡住的 status 连同孙进程都被收掉（一台 Mac 门禁机之鉴：status 内部 ssh 永远等，这步挂 300 秒记成被测支红）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0; SL=
trap '[ -n "$SL" ] && kill $SL 2> /dev/null; rm -rf "$T"' EXIT
[ "$(uname -s)" = Darwin ] || { echo "跳过：只在 macOS 上走 colima"; exit 75; }   # 环境未就绪、不当绿；Linux 自检按 tools/contrib_tools.tsv 记「交 Mac 门禁」，不选这一步
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
mkdir -p $T/bin; cat > $T/bin/colima <<'EOF'
#!/bin/bash
case $1 in
  status) [ -n "${STUB_STATUS_HANG:-}" ] && { echo $$ > "$STUB/hang.pid"; sleep 600; }; [ -f "$STUB/up" ];;
  list) echo "PROFILE    STATUS"; [ -f "$STUB/inst" ] && echo "default    Stopped"; exit 0;;
  start) echo start >> "$STUB/starts"; sleep "${STUB_START_S:-0}"; touch "$STUB/up";;
  ssh) [ -n "${STUB_SSH_DROP:-}" ] && rm -f "$STUB/up"; exit "${STUB_SSH_RC:-0}";;
esac
EOF
chmod +x $T/bin/colima
reset() { rm -rf $T/s $T/ch; mkdir -p $T/s $T/ch; [ "${1:-}" = inst ] && touch $T/s/inst; return 0; }
# HOME 给仓库的上一级：linux_ctest.sh 要求仓库在家目录下（colima 只挂家目录）；gate-host 门禁 HOME 是远端假家目录、工作树不在它下面（10-29 列车退回：7 条都红在「仓库不在家目录下」）
run() { HOME=$(dirname "$H") PATH=$T/bin:$PATH STUB=$T/s COLIMA_HOME=$T/ch bash $H/android/linux_ctest.sh 2>&1; }
starts() { grep -c start $T/s/starts 2> /dev/null || echo 0; }
L=$T/ch/s2a-start.lock.flock
hold() { bash -c "source '$H/tools/plock.sh'; plock_take '$L' 0 && exec sleep 30" & SL=$!; sleep 0.5; }
free() { python3 "$H/tools/flock_hold.py" "$L" $$ probe 2> /dev/null; }
reset; o=$(run); rc=$?
ck "① 没有实例 → 退 75、点名没有实例、不 start（rc=${rc}，$(starts) 次；$(tail -1 <<< "$o" | cut -c1-80)）" '[ $rc = 75 ] && grep -q "没有 colima 实例 default" <<< "$o" && [ "$(starts)" = 0 ]'
reset inst; o=$(run); rc=$?
ck "② 有实例没在跑 → start 1 次、退 0、用完放锁（rc=${rc}，$(starts) 次）" '[ $rc = 0 ] && [ "$(starts)" = 1 ] && free'
reset inst; hold; ( sleep 2; touch $T/s/up ) &
o=$(run); rc=$?; kill $SL 2> /dev/null; SL=
ck "③ 别人持锁、2 秒后起好 → 不 start、等到后退 0（rc=${rc}，$(starts) 次）" '[ $rc = 0 ] && [ "$(starts)" = 0 ]'
reset inst; hold; kill -9 $SL 2> /dev/null; wait $SL 2> /dev/null; SL=; sleep 0.5
o=$(run); rc=$?
ck "④ 持锁者被 kill -9 → 不卡、start 1 次、退 0（rc=${rc}，$(starts) 次）" '[ $rc = 0 ] && [ "$(starts)" = 1 ] && free'
reset inst; hold
o=$(S2A_COLIMA_WAIT_S=5 run); rc=$?; kill $SL 2> /dev/null; SL=
ck "⑤ 别人持锁一直没起好、等 5 秒 → 退 75、点名等了（rc=${rc}，$(starts) 次；$(tail -1 <<< "$o" | cut -c1-80)）" '[ $rc = 75 ] && grep -q "等了" <<< "$o" && [ "$(starts)" = 0 ]'
reset inst; export STUB_START_S=3; run > $T/o1 & p1=$!; run > $T/o2 & p2=$!; wait $p1; r1=$?; wait $p2; r2=$?; unset STUB_START_S
ck "⑥ 两份同时跑 → 合计 start 1 次、两份都退 0（rc=${r1}/${r2}，$(starts) 次）" '[ $r1 = 0 ] && [ $r2 = 0 ] && [ "$(starts)" = 1 ]'
reset inst; touch $T/s/up; o=$(STUB_SSH_RC=75 run); rc=$?
ck "⑦ 虚拟机里缺编译工具 → 退 75（rc=${rc}；$(tail -1 <<< "$o" | cut -c1-80)）" '[ $rc = 75 ] && grep -q "环境未就绪" <<< "$o"'
RH=$(python3 -c 'import os,pwd;print(pwd.getpwuid(os.getuid()).pw_dir)'); mkdir -p "$RH/.s2arm/tmp"; TO=$(mktemp -d "$RH/.s2arm/tmp/colima-test-XXXXXX")   # --out 放真实家目录下：run_thread 不另建暂存目录，单测不留东西
reset inst; o=$(HOME=$(dirname "$H") PATH=$T/bin:$PATH STUB=$T/s COLIMA_HOME=$T/ch python3 $H/android/native/runtime/fault/tests/run_thread.py --out $TO/out --cc /usr/bin/false 2>&1); rc=$?; rm -rf "$TO"
ck "⑧ 线程联合单测：没在跑 → 按需 start 1 次、不报没在跑（rc=${rc}，$(starts) 次；$(grep -a "colima" <<< "$o" | tail -1 | cut -c1-80)）" '[ "$(starts)" = 1 ] && ! grep -q "colima 没在跑" <<< "$o"'
reset inst; touch $T/s/up; o=$(STUB_SSH_DROP=1 STUB_SSH_RC=1 run); rc=$?
ck "⑨ 跑到一半虚拟机被停 → 退 75、点名跑到一半（rc=${rc}；$(tail -1 <<< "$o" | cut -c1-80)）" '[ $rc = 75 ] && grep -q "跑到一半 colima 虚拟机不在了" <<< "$o"'
reset inst; touch $T/s/up; o=$(STUB_SSH_RC=1 run); rc=$?
ck "⑩ ssh 失败但虚拟机还在 → 退 1 红（rc=${rc}；$(tail -1 <<< "$o" | cut -c1-80)）" '[ $rc = 1 ] && ! grep -q "环境未就绪" <<< "$o"'
reset inst; t0=$(date +%s); o=$(STUB_STATUS_HANG=1 S2A_COLIMA_STATUS_S=3 run); rc=$?; dt=$(( $(date +%s) - t0 ))
hp=$(cat $T/s/hang.pid 2> /dev/null); sleep 0.5
ck "⑪ 虚拟机卡死 → ${dt} 秒退 75、点名不响应、不 start、卡住的进程收掉（rc=${rc}，$(starts) 次；$(tail -1 <<< "$o" | cut -c1-80)）" \
  '[ $rc = 75 ] && [ $dt -le 10 ] && grep -q "colima 虚拟机不响应" <<< "$o" && [ "$(starts)" = 0 ] && [ -n "$hp" ] && ! kill -0 $hp 2> /dev/null && ! pgrep -P $hp > /dev/null'
[ $bad = 0 ] && echo "linux_ctest_colima 单测全过" || { echo "linux_ctest_colima 单测有不通"; exit 1; }
