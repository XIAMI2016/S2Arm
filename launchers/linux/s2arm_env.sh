#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# S2Arm Linux 作业环境（bundle_runtime_linux.py 拷成 <启动器目录>/Runtime/s2arm_env.sh）。启动器起每个作业都先 source 它：
#   . "$S2A_UI_RUNTIME/s2arm_env.sh" && cd "$S2A_UI_ENGINE" && python3 ...（launchers/windows/launcher/Protocol/EnvironmentProbe.cs Arguments）
# 路径只从本文件所在的 Runtime 推，不看调用方的当前目录。PATH 里的随包目录与作业层 pack/jobs/core.py LINUX_RUNTIME_PATH 同一份（单测核两处一致）。
set -eu
if [ -n "${S2A_UI_RUNTIME:-}" ]; then
    R=$(CDPATH= cd -- "$S2A_UI_RUNTIME/.." && pwd)
else
    R=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
fi
if [ -n "${S2A_UI_ENGINE:-}" ]; then
    export S2A_ENGINE="$(CDPATH= cd -- "$S2A_UI_ENGINE" && pwd)"
else
    export S2A_ENGINE="$R/Engine"
fi
export S2A_RUNTIME="$R/Runtime"
# 最小系统 / 容器没有 ca-certificates 时，plumesign（rustls-native-certs 读 SSL_CERT_FILE）与 Python 的 HTTPS
# 都没根证书可用：Apple 登录、更新检查会失败。系统有证书就照旧用系统的；没有才退回随包 Mozilla 包。
if [ -z "${SSL_CERT_FILE:-}" ] && [ -f "$S2A_RUNTIME/ca/cacert.pem" ]; then
    have=
    for c in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt \
             /etc/ssl/ca-bundle.pem /etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem \
             /etc/ssl/cert.pem /etc/pki/tls/cacert.pem /opt/etc/ssl/certs/ca-certificates.crt; do
        [ -f "$c" ] && { have=1; break; }
    done
    [ -n "$have" ] || export SSL_CERT_FILE="$S2A_RUNTIME/ca/cacert.pem"
fi
# 同 macOS 适配层：不读用户 site-packages，也不用手动 PYTHONHOME（随包 Python 自己知道 prefix；设错反而起不来）。
unset PYTHONPATH PYTHONHOME 2>/dev/null || true
export PYTHONNOUSERSITE=1
export S2A_FONTS="$R/Fonts"
export S2A_BASH=/bin/bash
export S2A_METAL_SHIM="$S2A_ENGINE/tools/darling-metal"
# Darling 安装前缀（bin/darling-run + bin/darlingserver + libexec/darling 基础系统）。
# 随包目录有就用随包的；开发机 / 系统安装（Arch 的 darling-bin 等）回落到 /usr。
if [ -x "$R/darling/bin/darling-run" ]; then
    export S2A_DARLING_INSTALL="${S2A_DARLING_INSTALL:-$R/darling}"
elif [ -x /usr/bin/darling-run ]; then
    export S2A_DARLING_INSTALL="${S2A_DARLING_INSTALL:-/usr}"
elif [ -x "${HOME:-}/.local/share/S2Arm/darling/bin/darling-run" ]; then
    export S2A_DARLING_INSTALL="${S2A_DARLING_INSTALL:-${HOME:-}/.local/share/S2Arm/darling}"
else
    export S2A_DARLING_INSTALL="${S2A_DARLING_INSTALL:-$R/darling}"
fi
export S2A_DARLING_ROOT="${S2A_DARLING_ROOT:-$S2A_DARLING_INSTALL/libexec/darling}"
if [ "$S2A_DARLING_INSTALL" = "$R/darling" ] && [ -x "$R/darling/proot" ]; then
    # AppImage 的挂载点每次都不同，而 darling-run 的安装前缀编死在二进制里：
    # 用 proot 把随包目录绑到固定路径，darlingserver 才能找到 mldr 和基础系统。
    export S2A_DARLING_PROOT="$R/darling/proot"
    export S2A_DARLING_GUEST="${S2A_DARLING_GUEST:-/opt/s2arm-darling}"
    export S2A_DARLING_BIND="$R/darling:$S2A_DARLING_GUEST"
fi
export S2A_METAL_TOOLCHAIN="${S2A_METAL_TOOLCHAIN:-${HOME:-}/.local/share/S2Arm/metal/toolchain}"
# 预编件里的 spirv-cross 命令行（dmsh_chain 按 PATH 上的 spirv-cross 核版本锁）。
PREBUILT_TOOLS="${S2A_PREBUILT_TOOLS:-$S2A_ENGINE/Binaries/Prepare}"
export S2A_PREBUILT_TOOLS="$PREBUILT_TOOLS"   # 子进程（出包各阶段）按它取随包预编件，不再要求玩家装 .NET 现场编
if [ -d "$PREBUILT_TOOLS/spvc/cli/bin" ]; then
    export PATH="$PREBUILT_TOOLS/spvc/cli/bin:$PATH"
fi
export PATH="$S2A_RUNTIME/python/bin:$S2A_RUNTIME/tools:$S2A_RUNTIME/zstd:$S2A_METAL_SHIM:$PATH"
export PYTHONUTF8=1
export PYTHONDONTWRITEBYTECODE=1
export LC_ALL=C.UTF-8
export S2A_METAL_BACKEND="${S2A_METAL_BACKEND:-darling}"
