#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
#
# 在低 glibc 的基础镜像里重编「随包的宿主二进制」，产出一份老发行版也能跑的启动器：
#   S2Arm（.NET NativeAOT）、预编工具（nx_unpack / gamedec / romfs / dsh_batch / dsx / rewriter / codecs / astc / devpush）、
#   plumesign（Rust），以及在 Alpine 里静态编的 zstd 1.5.7。
#
# 为什么：Arch / Ubuntu 24.04 上编出来的 AOT 二进制要 glibc 2.38（ISO C23 的 __isoc23_* 符号），
#   Ubuntu 22.04（2.35）/ Debian 12（2.36）/ RHEL 9（2.34）跑不了。AlmaLinux 9 是 glibc 2.34，编出来的向下兼容。
#
#   launchers/linux/build_portable.sh [输出目录]        # 默认 build/linux/portable
#
# 产物（bundle_linux.py --portable 整个目录收；iPhone 包和安卓包同一套）：
#   <输出>/launcher/            dotnet publish 输出
#   <输出>/Prepare/             Binaries/Prepare（含 devpush）
#   <输出>/impactor/plumesign-linux-x86_64
#   <输出>/usbmuxd/           随包用户态设备服务（bin/ lib/ udev 规则/ 源码与许可）
#   <输出>/ca/cacert.pem      Mozilla CA 证书包（最小系统没装 ca-certificates 时兜底）
#   <输出>/tools/             ipsw + 静态 7z（一键下载 Apple Metal Toolchain 解包用）
#   <输出>/zstd-bin/            静态 zstd 1.5.7 + LICENSE（给 bundle_runtime_linux.py --zstd）
#   <输出>/manifest.json        各产物 glibc 门槛与 SHA-256
#
# 环境变量：S2A_BUILD_IMAGE（默认 almalinux:9）、S2A_RUSTC（默认 1.99.1）、
#   S2A_BUILD_CACHE（下载与工具链缓存根，默认 ~/.cache/s2arm-build；构建机本地目录，不进仓库）
#
# 说明：源码先 rsync 到 <输出>/src 再在容器里编（容器里是 root，直接挂仓库会留下 root 的 build 产物）；
#   结束统一把 <输出> chown 回调用者。
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUT=${1:-$ROOT/build/linux/portable}
mkdir -p "$OUT"
OUT=$(realpath "$OUT")
IMAGE=${S2A_BUILD_IMAGE:-almalinux:9}
RUSTC_WANT=${S2A_RUSTC:-1.99.1}
ZSTD_WANT=1.5.7
ZSTD_SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3   # 同 launchers/macos/runtime_sources.py 的钉值
UID_=$(id -u)
GID_=$(id -g)

say() { echo "[portable] $*"; }

# 外部下载走内容寻址缓存（android/tools/fetch_source.sh，与安卓构建同一份）：钉了 sha256 的文件命中且校验对就不联网，
#   没命中才下、校验过才落位，每轮不再现下。工具链（.NET SDK、rustup / cargo、NuGet、dnf 包）放同一缓存根的子目录挂进容器。
export S2A_BUILD_CACHE=${S2A_BUILD_CACHE:-$HOME/.cache/s2arm-build}
. "$ROOT/android/tools/fetch_source.sh"
CACHE=$(realpath -m "$S2A_BUILD_CACHE")
mkdir -p "$CACHE/sources" "$CACHE/git" "$CACHE/dotnet" "$CACHE/rustup" "$CACHE/cargo" "$CACHE/nuget" "$CACHE/dnf"
# pin <文件名> <URL> <sha256>：取进缓存（已校验），打印它在容器里的路径（缓存的 sources/ 挂在容器 /cache/sources）
pin() { s2a_source_fetch "$1" "$2" "$3" >/dev/null || exit 1; printf '/cache/sources/%s/%s\n' "$3" "$1"; }

# 版本号 / 提交号在宿主仓库算好带进容器：源码副本没有 .git，csproj 里的 git 命令会失败
VER=$(git -C "$ROOT" tag --list 'v*' --sort=-v:refname 2>/dev/null | head -1 | sed 's/^v//')
[ -n "$VER" ] || VER=0.1.0
SHA=$(git -C "$ROOT" rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
# 预编件清单 prepare.json 的 source（bundle_prepare_win.source_id 同一写法），同样在宿主算
SOURCE_ID=$(git -C "$ROOT" rev-parse HEAD); [ -z "$(git -C "$ROOT" status --porcelain --untracked-files=no)" ] || SOURCE_ID="$SOURCE_ID+dirty"
# 正式版判定同 csproj（HEAD 正好在发版 tag 上且没改动）。也要在宿主判：容器里 git 查不到 tag，顶栏会把正式包写成「<版本>-dev+<提交号>」
RELEASE=false
if git -C "$ROOT" tag --points-at HEAD --list "v$VER" 2>/dev/null | grep -q . && [ -z "$(git -C "$ROOT" status --porcelain --untracked-files=no 2>&1)" ]; then RELEASE=true; fi
say "构建镜像 ${IMAGE}（glibc 2.34），版本 ${VER}+${SHA}（正式版：${RELEASE}），产物写 ${OUT}"
# 上一次容器以 root 写过 ${OUT}（Prepare、源码副本里的 build/ 目录）：先交还权限，否则宿主 rsync / cp 会被拒
docker run --rm -v "$OUT:/out" alpine:3 sh -c "chown -R ${UID_}:${GID_} /out" >/dev/null 2>&1 || true

# 源码快照：每次都同步（rsync 增量，只传改过的；--exclude build 保住容器里的编译缓存与改写器依赖）。
#   12-08 原先「已有就不同步」：换源码重跑时容器里编的 Prepare 还是旧源码，改写器 .source 指纹对不上引擎，出包「准备资源」rc=75
say "同步源码 → $OUT/src"
rsync -a --delete --exclude build --exclude .git "$ROOT/" "$OUT/src/"

say "备外部下载（缓存 ${CACHE}）"
FONT_SRC=$(pin NotoSansSC-Regular.otf \
    https://raw.githubusercontent.com/notofonts/noto-cjk/165c01b46ea533872e002e0785ff17e44f6d97d8/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf \
    faa6c9df652116dde789d351359f3d7e5d2285a2b2a1f04a2d7244df706d5ea9)
OFL_SRC=$(pin NotoSansSC-OFL.txt \
    https://raw.githubusercontent.com/google/fonts/2894aab31764f10f29c421bdfd2340d3b382d384/ofl/notosanssc/OFL.txt \
    1c05c68c34f9708415aada51f17e1b0092d2cea709bf4a94cd38114f9e73d7d9)
USBMUXD_SRC=$(pin usbmuxd-1.1.1.tar.bz2 \
    https://github.com/libimobiledevice/usbmuxd/releases/download/1.1.1/usbmuxd-1.1.1.tar.bz2 \
    c0ec9700172bf635ccb5bed98daae607d2925c2bc3597f25706ecd9dfbfd2d9e)
ZSTD_SRC=$(pin "zstd-$ZSTD_WANT.tar.gz" "https://github.com/facebook/zstd/releases/download/v$ZSTD_WANT/zstd-$ZSTD_WANT.tar.gz" "$ZSTD_SHA256")
# 改写器固定依赖（Capstone / LZ4 的 PyPI 源码包，sha256 与 runtime/rewriter/prepare_deps.py 的 SOURCES 相同）：
#   预先放进依赖目录，容器里的 prepare_deps.py 见包已在、核过 sha256 就只解包，不再每轮去 PyPI 现下
CAPSTONE_SRC=$(pin capstone-5.0.7.tar.gz \
    https://files.pythonhosted.org/packages/dd/9c/28b11f64e2425774efb21c206a6e952cfce6e3e2ef3e4b63cdae32ccd8a5/capstone-5.0.7.tar.gz \
    796bdd69b05fa124fc2aa2e74b9a0b3d4c4e7f3e02add5e583cf2f3bca282ede)
LZ4_SRC=$(pin lz4-4.4.5.tar.gz \
    https://files.pythonhosted.org/packages/57/51/f1b86d93029f418033dddf9b9f79c8d2641e7454080478ee2aab5123173e/lz4-4.4.5.tar.gz \
    5f0b9e53c1e82e88c10d7c180069363980136b9d7a8306c4dca4f760d60c39f0)
# plumesign 的上游 Impactor 源码：按 tools/plumesign_build.py 钉的源码树哈希缓存成 git/impactor-<树>，树哈希对不上就重取；
#   原先每轮在容器里现 git clone，GitHub 抖一下整轮红。plumesign_build.py 拿到 --src 照旧再核一遍树哈希、打补丁
IMPACTOR_TREE=$(sed -n 's/^UPSTREAM_TREE = "\([0-9a-f]*\)".*/\1/p' "$ROOT/tools/plumesign_build.py")
IMPACTOR_TAG=$(sed -n 's/^TAG = "\(.*\)"$/\1/p' "$ROOT/tools/plumesign_build.py")
IMPACTOR_URL=$(sed -n 's/^UPSTREAM = "\(.*\)"$/\1/p' "$ROOT/tools/plumesign_build.py")
IMPACTOR_CACHE="$CACHE/git/impactor-$IMPACTOR_TREE"
impactor_ok() { [ "$(git -C "$1" rev-parse 'HEAD^{tree}' 2>/dev/null)" = "$IMPACTOR_TREE" ] && [ -z "$(git -C "$1" status --porcelain 2>/dev/null)" ]; }
if ! impactor_ok "$IMPACTOR_CACHE"; then
    echo "下载源码 Impactor $IMPACTOR_TAG"
    rm -rf "$IMPACTOR_CACHE.tmp" "$IMPACTOR_CACHE"
    git clone -q --depth 1 --branch "$IMPACTOR_TAG" "$IMPACTOR_URL" "$IMPACTOR_CACHE.tmp"
    impactor_ok "$IMPACTOR_CACHE.tmp" || { echo "[portable] 【红】Impactor $IMPACTOR_TAG 源码树不是钉的 $IMPACTOR_TREE"; exit 1; }
    mv "$IMPACTOR_CACHE.tmp" "$IMPACTOR_CACHE"
fi

# 缓存挂载：sources/ 读写（容器里取 glslang 源码也走同一个 s2a_source_fetch）；dotnet/ 是 android/cs/build.sh 放钉版 SDK 的位置；工具链目录跨次复用
docker run --rm -v "$OUT:$OUT" -w "$OUT/src" \
    -v "$CACHE/sources:/cache/sources" -v "$CACHE/git:/cache/git:ro" -e S2A_BUILD_CACHE=/cache \
    -v "$CACHE/dotnet:/cache/dotnet" -v "$CACHE/rustup:/root/.rustup" -v "$CACHE/cargo:/root/.cargo" \
    -v "$CACHE/nuget:/root/.nuget/packages" -v "$CACHE/dnf:/var/cache/dnf" \
    -e FONT_SRC="$FONT_SRC" -e OFL_SRC="$OFL_SRC" -e USBMUXD_SRC="$USBMUXD_SRC" -e IMPACTOR_TREE="$IMPACTOR_TREE" \
    -e CAPSTONE_SRC="$CAPSTONE_SRC" -e LZ4_SRC="$LZ4_SRC" \
    -e OUT="$OUT" -e RUSTC_WANT="$RUSTC_WANT" -e HOST_UID="$UID_" -e HOST_GID="$GID_" \
    -e S2A_DNF_MIRROR -e RUSTUP_DIST_SERVER -e RUSTUP_UPDATE_ROOT \
    -e S2A_VER="$VER" -e S2A_SHA="$SHA" -e S2A_SOURCE_ID="$SOURCE_ID" -e S2A_RELEASE="$RELEASE" "$IMAGE" bash -lc '
set -euo pipefail
say() { echo "[portable] $*"; }
trap "echo \"[portable] 【红】失败：行 \$LINENO\"" ERR
grep -q "^keepcache=" /etc/dnf/dnf.conf || echo "keepcache=1" >> /etc/dnf/dnf.conf   # dnf 包留在挂进来的缓存里

# 可选：换 dnf 源（国内/受限网络；CI 不设就用上游镜像列表）。只改 repo.almalinux.org 的 baseurl
if [ -n "${S2A_DNF_MIRROR:-}" ]; then
    say "dnf 源 → $S2A_DNF_MIRROR"
    sed -i -E "s|^mirrorlist=|#mirrorlist=|; s|^# baseurl=https://repo.almalinux.org/almalinux/|baseurl=${S2A_DNF_MIRROR%/}/|" /etc/yum.repos.d/almalinux-*.repo
    dnf -q clean all >/dev/null 2>&1 || true
fi

# 不装 curl：almalinux:9 自带 curl-minimal，装了完整 curl 会与之冲突（aliyun 源上版本更高时 dnf 直接拒绝）
for pkg in python3.12 git tar xz bzip2 patch which findutils diffutils ca-certificates \
           clang clang-libs gcc gcc-c++ make cmake zlib-devel libicu-devel krb5-devel openssl-devel; do
    dnf -q install -y --setopt=install_weak_deps=False "$pkg" >/dev/null || { echo "[portable] 【红】装不上 $pkg"; exit 1; }
done
# ninja 可选（cmake 没有它会退回 Unix Makefiles）；Alma 9 的包名是 ninja-build，没有就装 ninja
dnf -q install -y ninja-build >/dev/null 2>&1 || dnf -q install -y ninja >/dev/null 2>&1 || true
# usbmuxd 编依赖：libplist 在 EPEL；libusb 在 Alma 是 libusbx-devel（不是 libusb1-devel）
dnf -q install -y epel-release >/dev/null 2>&1 || true
dnf -q install -y --setopt=install_weak_deps=False libplist-devel libusbx-devel >/dev/null || { echo "[portable] 【红】装不上 libplist-devel / libusbx-devel"; exit 1; }

# .NET SDK 与安卓构建同一份钉版（按 SHA-512 引导，留在挂进来的 /cache/dotnet 里）：启动器、预编件、dsh_vklib 的指纹都用它，不各装各的
S2A_ANDROID_DOTNET=$(bash android/cs/build.sh --print-dotnet | tail -1)
[ -x "$S2A_ANDROID_DOTNET" ] || { echo "[portable] 【红】取不到钉版 .NET SDK"; exit 1; }
export S2A_ANDROID_DOTNET DOTNET="$S2A_ANDROID_DOTNET"
ln -sf "$DOTNET" /usr/local/bin/dotnet
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1
say "dotnet $(dotnet --version) / python $(python3.12 --version | cut -d" " -f2) / $(clang --version | head -1)"

# 1) Rust（钉版 1.99.1）：Prepare 里的 devpush 用 cargo 编，必须排在它前面
if [ ! -x "$HOME/.cargo/bin/rustup" ]; then   # ~/.cargo、~/.rustup 是挂进来的缓存
    say "装 Rust $RUSTC_WANT"
    curl -sSf https://sh.rustup.rs -o /tmp/rustup-init.sh
    sh /tmp/rustup-init.sh -y --no-modify-path --profile minimal --default-toolchain "$RUSTC_WANT" >/dev/null
fi
. "$HOME/.cargo/env"
rustup toolchain install "$RUSTC_WANT" --profile minimal >/dev/null 2>&1   # 缓存里已有就是空操作
rustup default "$RUSTC_WANT" >/dev/null
say "rustc $(rustc --version)"

# 2) 预编工具（Prepare）：iPhone 包和安卓包要的都在一份里，清单见 bundle_prepare_linux.py
# 改写器固定依赖：按 prepare_deps.py 的内容指纹判（钉版写在它的 SOURCES 里，它也算进改写器 .source 指纹）；
#   指纹对上才沿用解好的目录，对不上（钉版换了、上次解到一半）就删了重解。源码包取自缓存（已按 sha256 校验）
DEPS="$OUT/src/build/rewriter-deps"; DEPS_FP=$(sha256sum runtime/rewriter/prepare_deps.py | cut -d" " -f1)
if [ "$(cat "$DEPS/.prepare_deps.sha256" 2>/dev/null)" != "$DEPS_FP" ]; then
    say "解改写器固定依赖（Capstone 5.0.7 / LZ4 4.4.5，源码包取自缓存）"
    rm -rf "$DEPS"; mkdir -p "$DEPS"
    install -m 644 "$CAPSTONE_SRC" "$LZ4_SRC" "$DEPS/"
    python3.12 runtime/rewriter/prepare_deps.py "$DEPS"
    echo "$DEPS_FP" > "$DEPS/.prepare_deps.sha256"
fi
# 每次都重编：prepare.json 只记文件哈希、不记编它的源码，nx_unpack / gamedec / codecs 等也没有源码指纹，「已存在就跳过」判不出旧件。
#   12-08 换源码重跑本脚本，沿用了旧源码编的改写器：出包时它的指纹对不上本引擎、退去现编，玩家机上没有 CMake，「准备资源」rc=75
say "编预编工具（Prepare）"
rm -rf "$OUT/Prepare"   # 上一次的产物或中途失败的半成品（bundle_prepare_linux.py 要求空目录）
python3.12 launchers/linux/bundle_prepare_linux.py "$OUT/Prepare"

# 3) 启动器（.NET NativeAOT，RID linux-x64）
# 界面字体 Manrope 没有中文字形：随包 Noto Sans SC 作 Avalonia 的兜底字体（Program.cs 里 FontManagerOptions），
#   精简系统没装 CJK 字体时中文不是方块。字体只在构建副本里，不进仓库。
say "取界面中文兜底字体（Noto Sans SC，OFL）"
FONT=launchers/windows/launcher/App/Assets/Fonts/NotoSansSC-Regular.otf
install -m 644 "$FONT_SRC" "$FONT"   # 宿主已按钉的 sha256 取进缓存（缓存文件是 0600，落位时给 644）

say "发布启动器（AOT；与 Windows 同一个工程）"
rm -rf "$OUT/launcher"
dotnet publish launchers/windows/launcher/App/S2Arm.csproj -c Release -r linux-x64 -o "$OUT/launcher" -v q \
    -p:S2ArmVersion="$S2A_VER" -p:S2ArmCommit="$S2A_SHA" -p:S2ArmRelease="$S2A_RELEASE"
mkdir -p "$OUT/launcher/licenses"
install -m 644 "$OFL_SRC" "$OUT/launcher/licenses/NotoSansSC-OFL.txt"

# 4) usbmuxd（随包、用户态）：系统没有 /var/run/usbmuxd 时由启动器起在私有 socket，不改系统服务
say "编 usbmuxd 1.1.1（USBMUXD_SOCKET_PATH 补丁）"
rm -rf "$OUT/usbmuxd"; mkdir -p "$OUT/usbmuxd/bin" "$OUT/usbmuxd/lib" "$OUT/usbmuxd/licenses"
install -m 644 "$USBMUXD_SRC" /tmp/usbmuxd.tar.bz2
rm -rf /tmp/usbmuxd-1.1.1 && tar xjf /tmp/usbmuxd.tar.bz2 -C /tmp
patch -s -d /tmp/usbmuxd-1.1.1 -p1 < launchers/linux/third_party/usbmuxd/usbmuxd-1.1.1-socket-path-env.patch
( cd /tmp/usbmuxd-1.1.1 && ./autogen.sh >/dev/null 2>&1 || true; \
  ./configure --prefix="$OUT/usbmuxd" --disable-static --without-udev --without-preflight CFLAGS=-O2 >/dev/null 2>&1; \
  make -j"$(nproc)" >/dev/null 2>&1 )
cp /tmp/usbmuxd-1.1.1/src/usbmuxd "$OUT/usbmuxd/bin/"
cp -L /usr/lib64/libplist-2.0.so.3 "$OUT/usbmuxd/lib/"
cp -L /usr/lib64/libusb-1.0.so.0 "$OUT/usbmuxd/lib/"
cp -L /usr/lib64/libudev.so.1 "$OUT/usbmuxd/lib/"   # Alma 的 libusb 带 udev 后端；桌面都有，瘦系统用随包的这份
cp -L /usr/lib64/libgcc_s.so.1 "$OUT/usbmuxd/lib/"
cp launchers/linux/third_party/usbmuxd/99-s2arm-usbmuxd.rules "$OUT/usbmuxd/"
cp /tmp/usbmuxd-1.1.1/COPYING.GPLv2 /tmp/usbmuxd-1.1.1/COPYING.GPLv3 "$OUT/usbmuxd/licenses/" 2>/dev/null || true
# GPLv2 随包二进制要给源码：上游 tarball（60KB）+ 仓库里的补丁就是完整对应源码
mkdir -p "$OUT/usbmuxd/src"
cp /tmp/usbmuxd.tar.bz2 "$OUT/usbmuxd/src/"
cp launchers/linux/third_party/usbmuxd/usbmuxd-1.1.1-socket-path-env.patch "$OUT/usbmuxd/src/"
# libplist / libusb 是 LGPL，动态链接：许可证原文随包
cp /usr/share/licenses/libplist/COPYING.LESSER "$OUT/usbmuxd/licenses/" 2>/dev/null || true
cp /usr/share/licenses/libusbx/COPYING "$OUT/usbmuxd/licenses/" 2>/dev/null || true
cp /usr/share/licenses/systemd/LICENSE.LGPL2.1 "$OUT/usbmuxd/licenses/" 2>/dev/null || true
cp /usr/share/licenses/libgcc/COPYING3 /usr/share/licenses/libgcc/COPYING.RUNTIME "$OUT/usbmuxd/licenses/" 2>/dev/null || true

# 5) plumesign（Rust 钉版；Rust 已在上面装好）
say "编 plumesign（rustc $(rustc --version)）"
rm -rf "$OUT/plumesign-build"; mkdir -p "$OUT/plumesign-build"
cp -r "/cache/git/impactor-$IMPACTOR_TREE" "$OUT/plumesign-build/upstream"   # 拷一份再打补丁，缓存保持干净；cp -r 让属主是容器里的 root（git 不报 dubious ownership）
python3.12 tools/plumesign_build.py "$OUT/plumesign-build" --src "$OUT/plumesign-build/upstream"
mkdir -p "$OUT/impactor"
install -m 755 "$OUT/plumesign-build/dist/plumesign-linux-x86_64" "$OUT/impactor/plumesign-linux-x86_64"
cp -f launchers/windows/third_party/impactor/LICENSE-Impactor-MIT.txt "$OUT/impactor/" 2>/dev/null || true
cp -f launchers/windows/third_party/impactor/LICENSE-apple-codesign-MPL-2.0.txt "$OUT/impactor/" 2>/dev/null || true
'

# 4) CA 证书包（Mozilla curl 版）：最小系统没装 ca-certificates 时，Apple 登录 / 更新检查的 HTTPS 用随包的
say "取 CA 证书包（Mozilla）"
rm -rf "$OUT/ca"; mkdir -p "$OUT/ca"
install -m 644 "$(s2a_source_fetch cacert-2026-12-03.pem https://curl.se/ca/cacert-2026-12-03.pem \
    e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12)" "$OUT/ca/cacert.pem"

# 5) zstd 静态（musl）：不占宿主的 glibc；pack/orch/stages.py 只核版本 1.5.7
say "静态编 zstd ${ZSTD_WANT}（Alpine/musl）"
docker run --rm -v "$OUT:/out" -v "$CACHE/sources:/cache/sources:ro" -e ZSTD_WANT="$ZSTD_WANT" -e ZSTD_SRC="$ZSTD_SRC" alpine:3 sh -c '
set -eu
apk add -q --no-cache build-base
tar xzf "$ZSTD_SRC" -C /tmp
make -C "/tmp/zstd-$ZSTD_WANT/programs" -j"$(nproc)" zstd LDFLAGS=-static >/dev/null 2>&1 || \
    make -C "/tmp/zstd-$ZSTD_WANT/programs" -j"$(nproc)" zstd MOREFLAGS=-static >/dev/null
mkdir -p /out/zstd-bin
install -m 755 "/tmp/zstd-$ZSTD_WANT/programs/zstd" /out/zstd-bin/zstd
install -m 644 "/tmp/zstd-$ZSTD_WANT/LICENSE" /out/zstd-bin/LICENSE
'
[ -x "$OUT/zstd-bin/zstd" ] || { echo "[portable] 【红】zstd 没编出来"; exit 1; }

# 6) 一键下载 Apple Metal Toolchain 的解包工具（Apple 工具链本身不随包，设置里一键现下）
#    ipsw：解 Apple 的加密 .aar；7z：解其中的 cryptex DMG。两者都是静态二进制，不占宿主 glibc。
say "取 ipsw 3.1.759 / 7zz 26.06（Metal Toolchain 解包工具）"
rm -rf "$OUT/tools"; mkdir -p "$OUT/tools/licenses"
IPSW_TGZ=$(s2a_source_fetch ipsw_3.1.759_linux_x86_64.tar.gz \
    https://github.com/blacktop/ipsw/releases/download/v3.1.759/ipsw_3.1.759_linux_x86_64.tar.gz \
    1f24376a671773c0b37b07da01ccb09ddaf3f1306ac3b7b18500f388bda98c25)
rm -rf /tmp/ipsw-x && mkdir /tmp/ipsw-x && tar xzf "$IPSW_TGZ" -C /tmp/ipsw-x
install -m 755 /tmp/ipsw-x/ipsw "$OUT/tools/ipsw"
cp /tmp/ipsw-x/LICENSE "$OUT/tools/licenses/LICENSE-ipsw-MIT.txt"
SEVENZ_TXZ=$(s2a_source_fetch 7z2606-linux-x64.tar.xz \
    https://github.com/ip7z/7zip/releases/download/26.06/7z2606-linux-x64.tar.xz \
    2b539cf067b2ad48e1baa5093dbaa8818b73542d1222a0ffde9dc5f2922ea62e)
rm -rf /tmp/7z-x && mkdir /tmp/7z-x && tar xJf "$SEVENZ_TXZ" -C /tmp/7z-x
install -m 755 /tmp/7z-x/7zzs "$OUT/tools/7z"   # 7zzs 是静态版（7zz 要宿主 libstdc++）
cp /tmp/7z-x/License.txt "$OUT/tools/licenses/LICENSE-7zip.txt"

# 7) 收尾：权限交还调用者 → 量 glibc 门槛 → 写清单
docker run --rm -v "$OUT:/out" alpine:3 sh -c "chown -R ${UID_}:${GID_} /out"

say "量产物"
python3 - "$OUT" "$IMAGE" <<'PY'
import hashlib, json, os, subprocess, sys
from pathlib import Path

out = Path(sys.argv[1])
targets = {
    "launcher/S2Arm": "启动器（AOT）",
    "Prepare/Binaries/Prepare/nx_unpack/nx_unpack": "nx_unpack",
    "Prepare/Binaries/Prepare/dsh_batch/dsh_batch": "dsh_batch",
    "Prepare/Binaries/Prepare/dsh_vklib/dsh_vklib": "dsh_vklib",
    "Prepare/Binaries/Prepare/rewriter/s2a-rewrite": "改写器",
    "Prepare/Binaries/Prepare/devpush/s2a-devpush": "s2a-devpush",
    "impactor/plumesign-linux-x86_64": "plumesign",
    "zstd-bin/zstd": "zstd（静态）",
}

def floor(path: Path) -> str:
    try:
        text = subprocess.run(["objdump", "-T", str(path)], capture_output=True, text=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return "?"
    versions = [t.strip("()") for t in text.split() if "GLIBC_" in t]   # objdump -T 把版本写成 (GLIBC_2.34)
    if not versions:
        return "静态"
    return max(versions, key=lambda v: tuple(int(x) for x in v[6:].split(".")))

def sha(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()

rows, worst = [], (0,)
for rel, name in targets.items():
    path = out / rel
    if not path.is_file():
        rows.append({"file": rel, "name": name, "missing": True})
        continue
    g = floor(path)
    rows.append({"file": rel, "name": name, "glibc": g, "bytes": path.stat().st_size, "sha256": sha(path)})
    if g.startswith("GLIBC_"):
        worst = max(worst, tuple(int(x) for x in g[6:].split(".")))

manifest = {"schema": 1, "image": sys.argv[2],
            "glibcFloor": ".".join(map(str, worst)) if worst != (0,) else None, "artifacts": rows}
(out / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
for r in rows:
    if r.get("missing"):
        print(f"  缺 {r['file']}")
    else:
        print(f"  {r['glibc']:<9} {r['name']:<16} {r['file']}")
print(f"最高 glibc 门槛：{manifest['glibcFloor']}")
PY

say "🟢 完成。接下去："
echo "  launchers/linux/bundle_runtime_linux.py <运行时目标> --python <可搬 Python> --zstd \"$OUT/zstd-bin/zstd\""
echo "  launchers/linux/bundle_linux.py <目标> --portable \"$OUT\" ..."
echo "  随包 plumesign 的 SHA-256（只记录，不钉）："
python3 - "$OUT" <<'PY'
import hashlib, sys
from pathlib import Path
p = Path(sys.argv[1]) / "impactor/plumesign-linux-x86_64"
print("  " + hashlib.sha256(p.read_bytes()).hexdigest())
PY