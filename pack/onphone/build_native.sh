#!/bin/bash
# App 内出包实验的两个原生库（电脑上编，产物随 App 走；本脚本本身不上手机）：
#   bash pack/onphone/build_native.sh <输出目录> rewrite|nxunpack <macos|ios>
#   rewrite：runtime/rewriter（含钉版 capstone / lz4）+ capi.c → libs2a_rewrite.dylib（导出 s2a_rewrite_cli）
#   nxunpack：pack/onphone/nx_unpack_lib → NativeAOT 共享库 s2a_nx_unpack.dylib（导出 s2a_nx_unpack_main）
set -euo pipefail
O=${1:?输出目录}; WHAT=${2:?rewrite|nxunpack}; PLAT=${3:?macos|ios}
R=$(cd "$(dirname "$0")/../.." && pwd); mkdir -p "$O"; O=$(cd "$O" && pwd)
case $WHAT/$PLAT in
  rewrite/macos|rewrite/ios)
    DEPS=$(python3 "$R/pack/rewriter.py" deps-path)
    B=$O/rewrite-$PLAT
    CM=(); SDK=macosx; MIN=-mmacosx-version-min=13.0
    [ "$PLAT" = ios ] && { CM=(-DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DCMAKE_SYSTEM_PROCESSOR=arm64); SDK=iphoneos; MIN=-miphoneos-version-min=16.0; }
    cmake -S "$R/runtime/rewriter" -B "$B" -DS2A_REWRITER_DEPS="$DEPS" -DCMAKE_BUILD_TYPE=Release ${CM[@]+"${CM[@]}"} > "$B.cmake.log" 2>&1
    cmake --build "$B" --config Release --target s2a_rewriter --parallel 4 >> "$B.cmake.log" 2>&1
    CAP=$(find "$B" -name 'libcapstone.a' | head -1); RW=$(find "$B" -name 'libs2a_rewriter.a' | head -1)
    xcrun -sdk $SDK clang -arch arm64 $MIN -O2 -dynamiclib -install_name @rpath/libs2a_rewrite.dylib \
      -I"$R/runtime/rewriter" -I"$DEPS/capstone-5.0.7/src/include" "$R/runtime/rewriter/capi.c" \
      -Wl,-force_load,"$RW" "$CAP" -o "$O/libs2a_rewrite-$PLAT.dylib"
    echo "$O/libs2a_rewrite-$PLAT.dylib";;
  nxunpack/macos|nxunpack/ios)
    RID=osx-arm64; [ "$PLAT" = ios ] && RID=ios-arm64
    DN=${DOTNET:-$HOME/.dotnet/dotnet}
    P=$R/pack/onphone/nx_unpack_lib
    # 中间目录按工程分开（--artifacts-path → artifacts/obj/<工程>/）：直连出库编排（dsh）带进来 compat/tree 的 Ryujinx 等工程，
    #   共用一个 obj 目录时它们的生成属性文件（AssemblyInfo / .NETCoreApp 特性）会互相混进同一编译，报 CS0579 重复特性
    # 同源码同字节（手机出包暂存的内容指纹进壳号：库字节随提交 / 目录变，壳号就随提交变，真机证据换一笔说明也得重跑）：
    #   版本串不带提交号（.NET 缺省把 +<提交> 写进 InformationalVersion，各程序集 ID 跟着变）；源码根与输出目录映射成固定名；
    #   链接调试映射去掉输出目录前缀、目标文件时刻记 0（链接 UUID 按未剥离文件算，含 .o 路径与时刻）
    export ZERO_AR_DATE=1
    "$DN" publish "$P/nx_unpack_lib.csproj" -c Release -r "$RID" -nodeReuse:false -p:UseSharedCompilation=false \
      -p:IncludeSourceRevisionInInformationalVersion=false -p:ContinuousIntegrationBuild=true -p:PathMap="$O=/_o%2C$R=/_r" -p:S2AOsoPrefix="$O/" \
      --artifacts-path "$O/nxu-art-$PLAT" -p:OutputPath="$O/nxu-bin-$PLAT/" -p:PublishDir="$O/nxu-pub-$PLAT/" > "$O/nxu-$PLAT.log" 2>&1 \
      || { grep -E ' error ' "$O/nxu-$PLAT.log" | sort -u | head -20 >&2; exit 1; }
    ls -la "$O/nxu-pub-$PLAT/";;
  *) echo "用法：$0 <输出目录> rewrite|nxunpack <macos|ios>" >&2; exit 2;;
esac
