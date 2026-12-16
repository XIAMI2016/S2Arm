#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 开源替代共享字体产物目录（被 source；pack/stages/sysdata.sh 出包、pack/onphone/sysdata_template.sh 手机出包的系统数据模板共用这一份）：
#   s2a_open_fonts <仓库根> → 打印目录（7 个 .bfttf + .generator.sha256），做不出来返回 1（说明在 stderr）。
#   目录 = S2A_OPENFONTS_DIR，缺省 <运行根>/s2arm/openfonts（运行根 = S2A_RUN_ROOT，缺省 ~/.s2arm/run）；
#   生成器戳（.generator.sha256，同 launchers/macos/build_app.py）与 pack/fonts/make_open_fonts.py 不符或不满 7 个就现做：临时目录做完再换进位，并发出包不撞
s2a_open_fonts() {
  local d=${S2A_OPENFONTS_DIR:-${S2A_RUN_ROOT:-$HOME/.s2arm/run}/s2arm/openfonts} gen=$1/pack/fonts/make_open_fonts.py h t
  h=$(shasum -a 256 "$gen" | cut -d' ' -f1)
  _s2a_of_ok() { [ "$(cat "$d/.generator.sha256" 2> /dev/null)" = "$h" ] && [ "$(ls "$d"/*.bfttf 2> /dev/null | wc -l)" -eq 7 ]; }
  _s2a_of_ok && { echo "$d"; return 0; }
  t=$d.tmp.$$; rm -rf "$t"; echo "  共享字体：现做开源替代字体（${d}，生成器 ${h:0:8}）" >&2
  "${S2A_PYTHON:-python3}" "$gen" "$t" >&2 || { rm -rf "$t"; return 1; }
  echo "$h" > "$t/.generator.sha256"
  _s2a_of_ok && { rm -rf "$t"; echo "$d"; return 0; }   # 并发的另一份出包先做好了
  rm -rf "$d" && mv "$t" "$d" || { rm -rf "$t"; return 1; }; echo "$d"; }
