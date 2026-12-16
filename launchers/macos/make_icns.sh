#!/bin/bash
# App 图标：Branding/AppIcon-macOS-1024.png（make_app_icons.swift 从定稿原图抠出：透明底、824 / 1024 圆角主体带投影）→ S2Arm.icns。
#   12-12 维护者：原先用铺满 1024 的直角图、指望系统套圆角，可不给第三方图标套形状的启动台原样显示它，成了一块方贴图；
#   改用自带圆角和透明留边的图，那类系统原样显示也是圆角（同 Typora / Downie），会套形状的系统实测渲染也正常
# 用法：bash make_icns.sh <输出.icns>；只用系统自带 sips / iconutil
set -euo pipefail
SRC="$(cd "$(dirname "$0")" && pwd)/Branding/AppIcon-macOS-1024.png"; OUT=$1
T=$(mktemp -d); S="$T/S2Arm.iconset"; mkdir "$S"
for n in 16 32 128 256 512; do
  sips -z $n $n "$SRC" --out "$S/icon_${n}x${n}.png" > /dev/null
  sips -z $((n * 2)) $((n * 2)) "$SRC" --out "$S/icon_${n}x${n}@2x.png" > /dev/null
done
iconutil -c icns "$S" -o "$OUT"
rm -rf "$T"
