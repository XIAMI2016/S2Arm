#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 手机出包的系统数据模板（出壳暂存时在 Mac 上做一次，随 App 走）：bash pack/onphone/sysdata_template.sh <输出目录>
#   为什么：服务层的共享字体 / 时区 / Mii、屏蔽词等系统数据只认游戏数据的 systemdata/（services/S2A.Services/Host.cs），电脑出包由 pack/stages/sysdata.sh 放；
#   手机出包流水（pack/onphone/driver.py）原先没有这一步，手机上出的包没有 systemdata/，用共享字体的款开局即崩（12-12 iPhone 实机：「共享字体：缺系统数据 FontStandard」）。
#   手机上没有字体生成器依赖、也不该现做时区，所以在出壳机上按电脑出包同一套来源做好一份与游戏无关的模板，播种时克隆进产物根（driver.py seed）。
# 内容（同 pack/stages/sysdata.sh 没有玩家系统数据时的结果；App 对外分发，只放可分发的）：
#   fonts/*.bfttf                 开源替代共享字体（pack/fonts/open_fonts.sh s2a_open_fonts；不用 S2A_FONTS / 已装 App 的字体：原版字体不进 App）
#   010000000000080E/             时区数据（services/systemdata/make_tzdata.sh，钉版 IANA 源码离线生成；本机没有钉版源码就按钉版准备一次）
#   <号>/ + <号>.synth            pack/sysdata_synth.py --ids 的每个号合成一份（不含任天堂内容）
# 输出目录已存在报红（不覆盖）；先做在旁边的临时目录，全部成功才改名
set -euo pipefail
DEST=${1:?输出目录}
R=$(cd "$(dirname "$0")/../.." && pwd)
[ -e "$DEST" ] && { echo "【红】$DEST 已存在，不覆盖"; exit 1; }
source "$R/pack/fonts/open_fonts.sh"
T=$DEST.part.$$; trap 'rm -rf "${T:?}"' EXIT
mkdir -p "$T/fonts"
F=$(s2a_open_fonts "$R") || { echo "【红】开源替代字体做不出来：${S2A_PYTHON:-python3} -m pip install -r pack/fonts/requirements.txt"; exit 1; }
cp -p "$F"/*.bfttf "$T/fonts/" || { echo "【红】拷字体失败（${F}）"; exit 1; }
nf=$(ls "$T/fonts"/*.bfttf | wc -l | tr -d ' '); [ "$nf" = 7 ] || { echo "【红】字体 ${nf} 个，要 7 个（${F}）"; exit 1; }
if ! bash "$R/services/systemdata/make_tzdata.sh" --check-sources 2> /dev/null; then
  bash "$R/services/systemdata/make_tzdata.sh" --prepare-sources > /dev/null 2>&1 || { echo "【红】钉版时区源码准备失败（services/systemdata/make_tzdata.sh --prepare-sources）"; exit 1; }
fi
bash "$R/services/systemdata/make_tzdata.sh" "$T/010000000000080E" > "$T.tz.log" 2>&1 || { echo "【红】生成时区数据失败：$(tail -3 "$T.tz.log" | tr '\n' ' ')"; rm -f "$T.tz.log"; exit 1; }
rm -f "$T.tz.log"
ids=$(python3 "$R/pack/sysdata_synth.py" --ids) || { echo "【红】pack/sysdata_synth.py --ids 失败"; exit 1; }
for id in $ids; do
  python3 "$R/pack/sysdata_synth.py" "$id" "$T/$id" > /dev/null || { echo "【红】合成系统数据 $id 失败"; exit 1; }
  echo "合成：pack/sysdata_synth.py $id" > "$T/$id.synth"
done
mv "$T" "$DEST" || { echo "【红】改名成 $DEST 失败"; exit 1; }
trap - EXIT
echo "🟢 系统数据模板 ${DEST}：字体 ${nf} 个、时区 $(ls "$DEST/010000000000080E/zoneinfo" 2> /dev/null | wc -l | tr -d ' ') 项、合成 $(echo $ids)"
