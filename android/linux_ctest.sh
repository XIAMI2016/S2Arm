#!/usr/bin/env bash
# 安卓 Linux runtime CTest（android/CMakeLists.txt：编译 + 链接 + 跑；链生产 runtime/src/svc_mem.c、det.c、layout.c）。
#   Linux 上直接跑；macOS 上进本机 colima 的 aarch64 Linux 虚拟机跑（仓库须在家目录下：colima 只挂载家目录）。
#   门禁接法：android/gate.sh 子项键 linux（android/gate.sh 文件头「# 门禁本机：linux」登记本机跑；gate-host 没有 colima）。
#   10-28 起因：原生层线 vm-owner 断言给 svc_mem.c 加了外部符号，只补了一个夹具的桩，main 上 guest_page_test 链接红，门禁没 Linux 没拦下。
#   colima 没起就起它（约 30 秒，tools/colima_up.sh：单实例锁、别人在起就等；本机闲置时由巡查停掉，见该文件头）。
#   环境没备好退 75（门禁记「环境未就绪」、不当分支红），不在门禁里补环境：
#     没有 colima 实例 default——建实例要下载约 600 MB 系统镜像再装 cmake / g++，远超门禁 600 秒时限（10-29 实例被删后每批起一次、
#       600 秒被杀、半截下载作废，列车连红）；虚拟机里缺 cmake / g++（装：colima ssh -- sudo apt-get install -y cmake g++），不自动下载。
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
run_ctest='set -u; out=$(mktemp -d /tmp/s2a-android-ctest.XXXXXXXX); trap "rm -rf \"$out\"" EXIT
  for t in cmake c++ cc; do command -v $t >/dev/null || { echo "🟡 Linux 缺 ${t}（bash tools/colima_setup.sh 补装）"; exit 75; }; done
  cmake -S android -B "$out" -DCMAKE_BUILD_TYPE=Debug > "$out/cfg.log" 2>&1 || { tail -20 "$out/cfg.log"; echo "配置失败"; exit 1; }
  cmake --build "$out" --parallel 4 > "$out/build.log" 2>&1; b=$?
  [ $b = 0 ] || grep -E "error|undefined reference" "$out/build.log" | head -20
  ( cd "$out" && ctest --output-on-failure --timeout 30 ) > "$out/ctest.log" 2>&1; c=$?
  grep -E "tests passed|FAILED|Not Run|\\*\\*\\*Failed" "$out/ctest.log" | head -20
  bash android/tests/capacity/run_linux.sh "$out/capacity" || exit $?
  [ $b = 0 ] && [ $c = 0 ]'
nr() { echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 环境未就绪（$*）"; exit 75; }
colima_up() {   # 虚拟机按需拉起（tools/colima_up.sh：单实例锁、刷新闲置标记；本机巡查闲置 15 分钟会停它，这里现起）
  source "$root/tools/colima_up.sh"
  s2a_colima_up; local rc=$?
  [ $rc = 0 ] && return 0
  [ $rc = 75 ] && nr "$S2A_COLIMA_WHY"
  echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 ${S2A_COLIMA_WHY} → 红"; exit 1
}
case "$(uname -s)" in
  Linux) (cd "$root" && bash -c "$run_ctest"); rc=$? ;;
  Darwin)
    command -v colima > /dev/null || { echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 本机没有 colima（brew install colima），跑不了 → 红"; exit 1; }
    case "$root" in "$HOME"/*) : ;; *) echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 仓库 $root 不在家目录下，colima 挂载不到 → 红"; exit 1 ;; esac
    colima_up
    colima ssh -- bash -c "cd $(printf %q "$root") && $run_ctest"; rc=$?
    # 跑到一半虚拟机被停（colima ssh 自己失败，不是 CTest 的结论）：按环境未就绪退 75，不记成红（列车会据此把无关的支判成「弄红的」退回）
    [ $rc != 0 ] && ! colima status > /dev/null 2>&1 && nr "跑到一半 colima 虚拟机不在了（rc=${rc}）" ;;
  *) echo "安卓 Linux CTest：本系统 $(uname -s) 不支持 → 红"; exit 1 ;;
esac
[ $rc = 0 ] && { echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 通过"; exit 0; }
[ $rc = 75 ] && nr "Linux 里缺编译工具，见上"
echo "安卓 Linux CTest：期望 编译 + 链接 + 全过 → 真结果 红（rc=${rc}，见上）"; exit 1
