#!/bin/bash
# 顶层 Makefile 的 CFLAGS 次序（12-12）：路径修正用 override CFLAGS += 追加；override 之后普通的 CFLAGS += 一律被 make 忽略。
#   原先写在 -include */build.mk 之前，launchers/macos/build.mk 的 -fobjc-arc / -DS2A_MAC_FRONTEND=1 / -Iruntime/ns2pro/include 全被吃掉，
#   发版组包编 Mac 连接助手（S2ArmNS2Connection，MRC 下 __weak）报错、Mac 宿主少了前端开关。
# 期望（手写）：S2A_MAC_FRONTEND=1、S2A_UNAME=Darwin 时 make -pn 打出的 CFLAGS 同时含 -fobjc-arc、-DS2A_MAC_FRONTEND=1、-Iruntime/ns2pro/include 与 s2a_pathfix；
#   负对照：把 override 那段挪回 include 之前，前三项必须消失（证明本测真能抓到这类回退）。不真编译、不碰设备。
# 门禁覆盖：Makefile、tools/pathfix.mk、platform/build.mk、launchers/macos/build.mk
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/s2a-cflags-order.XXXXXX"); trap 'rm -rf "$T"' EXIT
fail=0
mk() {   # mk <目录> <Makefile 源>：只放顶层 Makefile 与它 include 的文件、Mac 片段
  mkdir -p "$1/tools" "$1/launchers/macos" "$1/platform"
  cp "$2" "$1/Makefile"
  cp "$H/platform/build.mk" "$1/platform/build.mk"   # 一级目录片段：转包含 launchers/macos/build.mk
  cp "$H/tools/pathfix.mk" "$H/tools/toolchain.env" "$1/tools/"
  cp "$H/launchers/macos/build.mk" "$1/launchers/macos/build.mk"
}
cflags() { (cd "$1" && make -pn host S2A_MAC_FRONTEND=1 S2A_UNAME=Darwin BUILD="$1/build" 2>/dev/null | grep -a '^CFLAGS = ' | head -1); }
has() { case "$1" in *"$2"*) return 0;; *) return 1;; esac; }

mk "$T/now" "$H/Makefile"
C=$(cflags "$T/now")
[ -n "$C" ] || { echo "✗ 取不到 CFLAGS（make -pn 没打出 CFLAGS = 行）"; exit 1; }
for w in -fobjc-arc -DS2A_MAC_FRONTEND=1 -Iruntime/ns2pro/include s2a_pathfix; do
  if has "$C" "$w"; then echo "✓ CFLAGS 含 $w"; else echo "✗ CFLAGS 缺 ${w}：$C"; fail=1; fi
done

echo '【负对照开始】'
python3 -I - "$H/Makefile" "$T/neg.mk" <<'PY'
import sys
s = open(sys.argv[1], encoding="utf-8").read()
D = chr(36) + "("   # 不写字面的「美元 + 左括号」：门禁的脚本解析器连 heredoc 也按命令替换配对
inc = "-include " + D + "sort " + D + "wildcard */build.mk))\n"
a = s.index("include tools/pathfix.mk\n")
a = s.rfind("\n#", 0, a) + 1 if s.rfind("\n#", 0, a) > s.rfind(inc) else a
b = s.index("endif\n", s.index("override CFLAGS += " + D + "call s2a_pathfix")) + len("endif\n")
blk, rest = s[a:b], s[:a] + s[b:]
i = rest.index(inc)
open(sys.argv[2], "w", encoding="utf-8").write(rest[:i] + blk + rest[i:])
PY
mk "$T/neg" "$T/neg.mk"
N=$(cflags "$T/neg")
if has "$N" s2a_pathfix && ! has "$N" -fobjc-arc && ! has "$N" -DS2A_MAC_FRONTEND=1; then echo "✓ 负对照：override 挪回 include 之前，-fobjc-arc / -DS2A_MAC_FRONTEND=1 消失"
else echo "✗ 负对照没抓到：$N"; fail=1; fi
echo '【负对照结束】'

[ $fail = 0 ] && echo "顶层 CFLAGS 次序单测全过" || { echo "顶层 CFLAGS 次序单测红"; exit 1; }
