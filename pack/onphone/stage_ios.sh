#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 手机出包探针的 App 内容暂存（实验，pack/onphone）：把要进壳的东西摆成 App 包里的相对布局，make ios 带 S2A_ONPHONE_STAGE=<暂存目录> 时原样拷进 App（runtime/build.mk）。
#   bash pack/onphone/stage_ios.sh <暂存目录> <Python.xcframework> <libs2a_rewrite-ios.dylib> <s2a_nx_unpack.dylib（ios-arm64）> [仓库子集清单]
#   第 5 个参数省略 → 现跑 python3 pack/onphone/subset_manifest.py 生成（静态闭包 + pack/onphone/subset_measured.tsv 的量出记录），
#   一条命令从源码出清单、不读仓库外的手工文件；要给清单就照旧传路径（沿用 audit_files.py 的「文件|目录|写\t路径」口径）。
# 产出（<暂存目录> 下，相对 App 包根）：
#   Frameworks/s2a_rewrite.framework、Frameworks/s2a_nx_unpack.framework   两个原生库各包成一个动态 framework（安装名 @rpath/<名>.framework/<名>，同 NS2Pro 的 Info.plist 键）
#   Frameworks/Python.framework                                            CPython 官方 iOS 框架的 ios-arm64 切片（去掉 Headers）
#   Frameworks/<扩展模块名>.framework                                      标准库二进制扩展模块按官方 docs.python.org/3/using/ios.html 的做法各包成 framework
#                                                                          （同 Python.xcframework/build/utils.sh install_dylib：原位置留 .fwork、framework 里留 .origin）
#   onphone/python/lib/python3.15/                                         标准库（PYTHONHOME = App/onphone/python；去掉 test / idlelib / tkinter / turtledemo / ensurepip 与测试用扩展模块）
#   onphone/s2a_py/                                                        driver 流水要读的仓库子集（按清单拷；不带 __pycache__）+ pack/onphone/pyshim（lz4 替身）
#   onphone/systemdata/                                                    系统数据模板（pack/onphone/sysdata_template.sh：开源替代字体、时区、合成系统数据），播种时克隆进产物根
# 暂存目录已存在报红（不覆盖）。签名：改过安装名的两个库重做 ad-hoc 签名；整包签名留给装机 / 侧载工具（同壳的其余部分）。
set -euo pipefail
DEST=${1:?暂存目录}; XC=${2:?Python.xcframework}; RW=${3:?改写器库}; NXU=${4:?nx_unpack 库}; LIST=${5:-}   # 不给 → 下面现生成（subset_manifest.py 的产物）
R=$(cd "$(dirname "$0")/../.." && pwd)
[ -e "$DEST" ] && { echo "【红】$DEST 已存在，不覆盖"; exit 1; }
# 先摆在旁边的临时目录，全部走完才写完成标记 .stage_ok 并改名成 <暂存目录>：半途失败不留残目录（12-08：暂存半途失败后出壳照样报绿、出了 67 个文件的残壳）；
#   pack/shell_build.sh 认这个标记，暂存内容进壳编号（pack/shell/manifest.py stage_key）
MAN_GEN=
[ -n "$LIST" ] || { MAN_GEN=$(mktemp -t s2a_subset_manifest); LIST=$MAN_GEN; }
ST=$DEST.part.$$; trap 'rm -rf "${ST:?}"; [ -z "${MAN_GEN:-}" ] || rm -f "$MAN_GEN"' EXIT
MIN=$(awk -F= '$1 == "IPHONEOS_DEPLOYMENT_TARGET" { print $2 }' "$R/tools/toolchain.env")
BID=dev.s2arm.shell
mkdir -p "$ST/Frameworks" "$ST/onphone"

fw_plist() {   # <framework 目录> <可执行名> <包名>
  local p=$1/Info.plist
  /usr/bin/plutil -create xml1 "$p"
  for kv in CFBundleIdentifier="$3" CFBundleExecutable="$2" CFBundleName="$2" CFBundlePackageType=FMWK CFBundleShortVersionString=1.0 CFBundleVersion=1 MinimumOSVersion="$MIN" CFBundleInfoDictionaryVersion=6.0 CFBundleDevelopmentRegion=en; do
    /usr/bin/plutil -insert "${kv%%=*}" -string "${kv#*=}" "$p" || { echo "【红】写 $p 的 ${kv%%=*} 失败"; exit 1; }
  done
  /usr/bin/plutil -insert CFBundleSupportedPlatforms -xml '<array><string>iPhoneOS</string></array>' "$p" || { echo "【红】写 $p 的 CFBundleSupportedPlatforms 失败"; exit 1; }
}

# ---- 两个原生库 → 动态 framework ----
for pair in "s2a_rewrite:$RW" "s2a_nx_unpack:$NXU"; do
  n=${pair%%:*}; src=${pair#*:}; d=$ST/Frameworks/$n.framework
  vtool -show-build "$src" | grep -q 'platform IOS$' || { echo "【红】$src 不是 iOS 真机切片"; vtool -show-build "$src" | head -5; exit 1; }
  mkdir -p "$d" && cp "$src" "$d/$n" || { echo "【红】拷 $src 到 $d 失败"; exit 1; }
  install_name_tool -id "@rpath/$n.framework/$n" "$d/$n" 2> /dev/null
  codesign -f -s - "$d/$n" > /dev/null 2>&1 || { echo "【红】$n ad-hoc 签名失败"; exit 1; }
  fw_plist "$d" "$n" "$BID.$(printf %s "$n" | tr _ -)"
done

# ---- CPython：框架 + 标准库 + 扩展模块 framework 化 ----
SL=$XC/ios-arm64
[ -f "$SL/Python.framework/Python" ] || { echo "【红】$SL/Python.framework 不在"; exit 1; }
rsync -a --exclude Headers "$SL/Python.framework" "$ST/Frameworks/" || { echo "【红】同步进暂存目录失败：$SL/Python.framework"; exit 1; }
PH=$ST/onphone/python; mkdir -p "$PH/lib"
EXC=(--exclude 'libpython*.dylib' --exclude '/python3.*/test/' --exclude '/python3.*/idlelib/' --exclude '/python3.*/tkinter/' --exclude '/python3.*/turtledemo/' --exclude '/python3.*/ensurepip/'
     --exclude '_test*.so' --exclude '_ctypes_test*' --exclude '_xxtestfuzz*' --exclude 'xxlimited*' --exclude 'xxsubtype*')
rsync -a "${EXC[@]}" "$XC/lib/" "$PH/lib/" || { echo "【红】同步进暂存目录失败：$XC/lib/"; exit 1; }
rsync -a "${EXC[@]}" "$SL/lib-arm64/" "$PH/lib/" || { echo "【红】同步进暂存目录失败：$SL/lib-arm64/"; exit 1; }
PV=$(ls -1 "$PH/lib" | grep -E '^python3\.[0-9]+$')
DYN=onphone/python/lib/$PV/lib-dynload
n=0
while IFS= read -r so; do
  ext=$(basename "$so"); mod=${ext%%.*}; fw=Frameworks/$mod.framework
  mkdir -p "$ST/$fw" && mv "$so" "$ST/$fw/$mod" || { echo "【红】挪 $ext 进 $fw 失败"; exit 1; }
  fw_plist "$ST/$fw" "$mod" "$BID.$(printf %s "$mod" | tr _ -)"
  echo "$fw/$mod" > "${so%.so}.fwork"
  echo "$DYN/${ext%.so}.fwork" > "$ST/$fw/$mod.origin"
  [ ! -e "$ST/$DYN/$mod.xcprivacy" ] || mv "$ST/$DYN/$mod.xcprivacy" "$ST/$fw/PrivacyInfo.xcprivacy" || { echo "【红】挪 $mod.xcprivacy 失败"; exit 1; }
  n=$((n + 1))
done < <(find "$ST/$DYN" -name '*.so' | sort)
[ "$n" -gt 0 ] || { echo "【红】$DYN 下没有扩展模块"; exit 1; }

# ---- 仓库子集 ----
[ -z "$MAN_GEN" ] || python3 "$R/pack/onphone/subset_manifest.py" --out "$MAN_GEN" > /dev/null \
  || { echo "【红】仓库子集清单生成失败（pack/onphone/subset_manifest.py）"; exit 1; }
PY=$ST/onphone/s2a_py; mkdir -p "$PY"
m=0
while IFS=$'\t' read -r kind rel; do
  case $rel in */__pycache__/*) continue ;; esac
  case $kind in
    目录) mkdir -p "$PY/$rel" ;;
    文件) mkdir -p "$PY/$(dirname "$rel")" && cp -p "$R/$rel" "$PY/$rel" || { echo "【红】拷 $rel 失败"; exit 1; }; m=$((m + 1)) ;;
    写) echo "【红】清单里有写仓库文件的记录：${rel}（App 包只读）"; exit 1 ;;
  esac
done < "$LIST"
rsync -a --exclude __pycache__ "$R/pack/onphone/pyshim/" "$PY/pack/onphone/pyshim/" || { echo "【红】同步进暂存目录失败：$R/pack/onphone/pyshim/"; exit 1; }
for f in driver.py inproc.py phone_main.py phone_pack.py; do cp -p "$R/pack/onphone/$f" "$PY/pack/onphone/$f" || { echo "【红】拷 pack/onphone/$f 失败"; exit 1; }; done

# ---- 系统数据模板：手机出包播种时克隆进产物根 systemdata/（pack/onphone/driver.py seed；字体 / 时区 / 合成系统数据，同电脑出包 pack/stages/sysdata.sh）----
bash "$R/pack/onphone/sysdata_template.sh" "$ST/onphone/systemdata" || { echo "【红】系统数据模板做不出来（pack/onphone/sysdata_template.sh）"; exit 1; }

# ---- 随件记录：手机出包的工具身份来源（同发版 Binaries/Prepare 的口径，translator/dmsh_chain.py tools_now 的 S2A_ONPHONE_INPROC 支按它认）----
#   dsh_batch：预编件就是 App 里的进程内库（s2a_nx_unpack 的 s2a_dsh_build_main）。.src_digest 与 App 内源码摘要同一判据（dsh_batch.prebuilt），
#     .xfp = dmsh_chain.py --xfp 现算（= 出库印章里的翻译器指纹，dsh_batch.prebuilt_xfp 读）；两份都由出壳这棵树算，内容进壳编号。
#   spvc：iOS 真机切片 + 它的 .src_digest（spvc_inproc.prebuilt_id，与 App 内源码摘要同一判据）；发布版本号由源码包标签给（spvc_inproc.release）
PB=$PY/prebuilt; mkdir -p "$PB/dsh_batch" "$PB/spvc"
python3 "$R/translator/dsh_batch.py" --src-digest > "$PB/dsh_batch/.src_digest"
python3 "$R/translator/dmsh_chain.py" --xfp > "$PB/dsh_batch/.xfp"
python3 - "$R" "$PB/spvc/libspvc_cli.dylib" "$MIN" > "$PB/spvc/.src_digest" <<'PY'
import sys
sys.path.insert(0, sys.argv[1] + '/translator')
import spvc_inproc
spvc_inproc.build_for(sys.argv[2], 'iphoneos', sys.argv[3])
print(spvc_inproc.prebuilt_id())
PY
codesign -f -s - "$PB/spvc/libspvc_cli.dylib" > /dev/null 2>&1 || { echo "【红】spvc 库 ad-hoc 签名失败"; exit 1; }
# dsx：直连翻译库 libdsx 的 iOS 真机切片（出库 --dsx；手机上 pack/onphone/shader_build.py phone_dsx 按 S2A_PREBUILT_TOOLS/dsx/libdsx.dylib 认，同 pack/stage_direct.sh 内置工具口径）。
#   同一份 graphics/dsx 源码：graphics/dsx/Makefile 的 ios/libdsx.a（IOS_FLAGS）整份链成动态库，链接参数同它的 Mac libdsx.dylib（-dynamiclib、@rpath/libdsx.dylib、-force_load、-lc++）。
#   身份由出库程序按库各节内容算（dsh/batch/Store.cs ToolLib.Fp），不另记 .src_digest
#   链接带 -Wl,-S：不写调试映射（指向编完即删的临时 .o，记着随机临时目录名，同源码每出一次字节不同、暂存指纹跟着变）
mkdir -p "$PB/dsx"
make -s -j"$(getconf _NPROCESSORS_ONLN)" -C "$R/graphics/dsx" ROOT="$R" "$R/build/dsx/ios/libdsx.a" > "$ST/.dsx.log" 2>&1 \
  || { echo "【红】libdsx iOS 静态库编不出（graphics/dsx/Makefile ios/libdsx.a）："; tail -20 "$ST/.dsx.log"; exit 1; }
DD=${S2A_DEVELOPER_DIR:-${DEVELOPER_DIR:-$(xcode-select -p)}}
DEVELOPER_DIR=$DD xcrun -sdk iphoneos clang -arch arm64 -isysroot "$(DEVELOPER_DIR=$DD xcrun --sdk iphoneos --show-sdk-path)" -mios-version-min="$MIN" \
  -dynamiclib -install_name @rpath/libdsx.dylib -o "$PB/dsx/libdsx.dylib" -Wl,-S -Wl,-force_load,"$R/build/dsx/ios/libdsx.a" -lc++ >> "$ST/.dsx.log" 2>&1 \
  || { echo "【红】libdsx iOS 动态库链接失败："; tail -20 "$ST/.dsx.log"; exit 1; }
vtool -show-build "$PB/dsx/libdsx.dylib" | grep -q 'platform IOS$' || { echo "【红】$PB/dsx/libdsx.dylib 不是 iOS 真机切片"; vtool -show-build "$PB/dsx/libdsx.dylib" | head -5; exit 1; }
codesign -f -s - "$PB/dsx/libdsx.dylib" > /dev/null 2>&1 || { echo "【红】libdsx 库 ad-hoc 签名失败"; exit 1; }
rm -f "$ST/.dsx.log"
# 子集够不够按子集自己算一遍摘要：与全树不同 = 清单漏了 dsh_batch 会读的文件（手机上 prebuilt() 判不过，库段报红）
DG=$(python3 -B "$PY/translator/dsh_batch.py" --src-digest)   # -B：从暂存里跑，不许往暂存写 __pycache__（会进暂存指纹，内容含源码时刻）
[ "$DG" = "$(cat "$PB/dsh_batch/.src_digest")" ] || { echo "【红】仓库子集算出的 dsh_batch 源码摘要与全树不同（$DG / $(cat "$PB/dsh_batch/.src_digest")）：子集不全"; exit 1; }
: > "$ST/.stage_ok" && mv "$ST" "$DEST" || { echo "【红】暂存改名成 $DEST 失败"; exit 1; }
trap - EXIT; ST=$DEST
echo "🟢 暂存 ${ST}：framework $(ls -1 "$ST/Frameworks" | wc -l | tr -d ' ') 个（扩展模块 ${n}）、仓库子集 $m 个文件；$(du -sh "$ST" | cut -f1)"
