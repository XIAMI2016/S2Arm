#!/bin/bash
# 门禁只看：launchers/macos/Tests/web_page_test.m ios/web_page.m runtime/src/web_page.c runtime/include/s2a_web_page.h runtime/include/s2a_unattended.h runtime/include/s2a_loadprog.h runtime/src/native.h
# 离线网页小程序 Mac 端单测（编 + 链 + 跑 launchers/macos/Tests/web_page_test.m，约 15 秒）：bash tests/macos_web_page_test.sh
#   真起 AppKit 窗口与 WKWebView，打开合成页面，程序送手柄 / 内容消息，核退出原因、最后 URL、消息往返、隐藏 / 收起、无人值守不开
# 非 macOS：没有 AppKit / WebKit，退 75（环境未就绪）
set -euo pipefail
[ "$(uname -s)" = Darwin ] || { echo "macos_web_page：要 macOS（AppKit / WebKit），本机 $(uname -s) 没跑（环境未就绪）"; exit 75; }
R=$(cd "$(dirname "$0")/.." && pwd); cd "$R"
source "$R/tools/toolchain.sh" > /dev/null
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export CLANG_MODULE_CACHE_PATH="$T/clang-cache"
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -Iruntime/include \
  launchers/macos/Tests/web_page_test.m -o "$T/web_page" -framework AppKit -framework WebKit -framework QuartzCore
"$T/web_page"
