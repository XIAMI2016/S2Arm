#!/bin/bash
# 不能克隆的存放位置上，产物根的 romfs.std 只读引用解包那一份（pack/roots.sh root_share → pack/share_std.py）单测。bash tests/roots_share_nonclone_test.sh
# Mac：建一个 exFAT（簇 128 KB）稀疏镜像当存放位置（玩家常见的外置盘格式，不能克隆、不能建硬链接），约 20 秒；Linux：临时目录（ext4 / tmpfs 不能块克隆）。
# 期望按规则手写（不复述实现）：
#   解包一份 64 MB 的 romfs.std，播种 + 3 个阶段各开工一次、提交一次（每次保留现行 + 上一版）——整个过程盘占用增加 < 32 MB（半份；原先每个版本整拷一份，
#   阶段开工时现行、上一版、在写的 .tmp 三份共 +192 MB）；现行的 romfs.std 是指向解包那份真实路径的软链、读出来与解包逐字节相同；
#   解包那份被删 / 被换成别的内容（解包重做）后，下一个阶段开工报【红】、写明是哪个文件，且不留 .tmp、现行不动；
#   一键出包 --consume（S2A_CONSUME=1，安卓 App）照旧：软链、不写身份记录；能克隆的盘（Mac 临时目录是 APFS）照旧克隆、不是软链
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0; M=; IMG=
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
done_() { [ -n "$M" ] && [ -n "$IMG" ] && hdiutil detach -force "$M" > /dev/null 2>&1; rm -rf "$T"; }
trap done_ EXIT
used() { df -k "$1" | awk 'NR == 2 {print $3}'; }
if [ "$(uname -s)" = Darwin ]; then
  IMG=$T/x.sparseimage
  hdiutil create -size 1g -type SPARSE -fs ExFAT -fsargs "-b 131072" -volname "S2ASHR$$" "$IMG" > /dev/null 2>&1 || { echo "不通 建 exFAT 镜像"; exit 1; }
  M=$(hdiutil attach -nobrowse "$IMG" 2> /dev/null | awk -F'\t' '/\/Volumes\// {print $NF}' | tail -1)
  [ -d "$M" ] || { echo "不通 挂 exFAT 镜像"; exit 1; }
  D=$M
else
  D=$T/vol; mkdir -p "$D"
fi
run() {   # run <S2A_CONSUME> <存放位置>：解包 → 播种 → 3 个阶段；打印增量 MB
  local c=$1 d=$2 base W i
  ( export S2A_ROOTS=$d/roots S2A_ROOTS_SHARED=$d/shared S2A_ROOTS_PRIV=$d/priv S2A_CONSUME=$c S2A_ROOT_GC_FORCE=1; source "$H/pack/roots.sh"
    mkdir -p "$d/extract"; head -c $((64 << 20)) /dev/urandom > "$d/extract/romfs.std"; sync; base=$(used "$d")
    W=$(root_begin g c0) || exit 1; root_share 播种 "$d/extract/romfs.std" "$W/romfs.std" > /dev/null || exit 1; mkdir -p "$W/exefs"; echo m > "$W/exefs/main"
    root_commit g c0 > /dev/null || exit 1
    for i in 1 2 3; do W=$(root_begin g c$i) || exit 1; echo $i > "$W/s$i"; sync; [ $i = 3 ] && echo "$(( ($(used "$d") - base) / 1024 ))" > "$d/peak"
      root_commit g c$i > /dev/null || exit 1; root_gc g > /dev/null 2>&1; done
    sync; echo $(( ($(used "$d") - base) / 1024 )) )
}
inc=$(run 0 "$D"); peak=$(cat "$D/peak" 2> /dev/null || echo 999)
export S2A_ROOTS=$D/roots S2A_ROOTS_SHARED=$D/shared S2A_ROOTS_PRIV=$D/priv; source "$H/pack/roots.sh"
C=$(root_cur g)
if [ -n "$IMG" ] || [ -L "$C/romfs.std" ]; then
  ck "不能克隆的盘：播种 + 3 个阶段后盘占用增加 ${inc:-?} MB、第 3 阶段开工时 ${peak} MB，都 < 32 MB（半份；整拷是 +128 / +192 MB，小文件按 128 KB 取整另有约 10 MB）" '[ -n "$inc" ] && [ "$inc" -lt 32 ] && [ "$peak" -lt 32 ]'
  ck "现行 romfs.std 是指向解包真实路径的软链、带身份记录、内容逐字节相同" '[ -L $C/romfs.std ] && [ "$(readlink $C/romfs.std)" = "$(cd -P $D/extract && pwd)/romfs.std" ] && [ -f $C/.romfs.std.src ] && cmp -s $C/romfs.std $D/extract/romfs.std'
  mv "$D/extract/romfs.std" "$D/extract/romfs.std.old"; head -c $((32 << 20)) /dev/urandom > "$D/extract/romfs.std"
  out=$(root_begin g c4 2>&1); rc=$?
  ck "解包重做（换成 32 MB 的新文件）后开工：报【红】带文件名、rc≠0、不留 .tmp、现行不动" '[ $rc != 0 ] && [[ "$out" == *【红】*romfs.std*内容换了* ]] && [ ! -e $D/roots/g@c4.tmp ] && [ "$(root_cur g)" = "$C" ]'
  rm -f "$D/extract/romfs.std" "$D/extract/romfs.std.old"
  out=$(root_begin g c5 2>&1); rc=$?
  ck "解包被删后开工：报【红】写明指向的文件不在了、rc≠0、不留 .tmp" '[ $rc != 0 ] && [[ "$out" == *【红】*不在了* ]] && [ ! -e $D/roots/g@c5.tmp ]'
else
  echo "跳 这台 Linux 的临时目录能块克隆（btrfs / xfs），不能克隆那一节不适用"
fi
# --consume（安卓 App）照旧：软链、不写身份记录
D2=$D/consume; mkdir -p "$D2"; inc2=$(run 1 "$D2")
C2=$(S2A_ROOTS=$D2/roots root_cur g)
ck "--consume 照旧：软链、没有身份记录、增加 ${inc2:-?} MB < 32 MB" '[ -L $C2/romfs.std ] && [ ! -e $C2/.romfs.std.src ] && [ -n "$inc2" ] && [ "$inc2" -lt 32 ]'
if [ "$(uname -s)" = Darwin ]; then   # 能克隆的盘（临时目录在 APFS 上）照旧克隆
  D3=$T/apfs; mkdir -p "$D3"; run 0 "$D3" > /dev/null; C3=$(S2A_ROOTS=$D3/roots root_cur g)
  ck "APFS 照旧克隆：现行 romfs.std 是普通文件、没有身份记录" '[ -f $C3/romfs.std ] && [ ! -L $C3/romfs.std ] && [ ! -e $C3/.romfs.std.src ]'
fi
[ $bad = 0 ] && echo "全部通过" || { echo "有不通"; exit 1; }
