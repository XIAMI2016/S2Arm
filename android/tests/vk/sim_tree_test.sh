#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁：android/tests/vk/sim_tree.sh（模拟机型档每次运行的独立检出）。不要 Vulkan，任何系统都能跑。期望手写：
# ① 两份并行的写者（先 rm -rf build/fx、写自己的标记、3 秒后核标记还是自己的；第二份晚 1 秒起）：
#    各在自己的独立树里 → 两份都退 0；负对照：同一棵树里并行 → 先起的那份读到别人的标记，退 1
# ② 独立树里有源检出的未提交改动（a.txt=改过）与未跟踪文件（new.txt），没有被忽略的文件（build/old 不带过去）
# ③ 跑完源检出里没有 build/fx，git worktree list 只剩源检出一行
# ④ 不是 git 检出：整树拷贝，a.txt / sub/b.txt 在，顶层 build/ 不在、sub/build/ 在（只跳过顶层产物目录）
set -u
here=$(cd "$(dirname "$0")" && pwd)
. "$here/sim_tree.sh"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
src=$T/src; mkdir -p "$src"
cat > "$src/w.sh" <<'W'
rm -rf build/fx; mkdir -p build/fx; echo "$1" > build/fx/id; sleep 3; [ "$(cat build/fx/id)" = "$1" ]
W
echo 原样 > "$src/a.txt"; printf 'build/\n' > "$src/.gitignore"
git -C "$src" init -q && git -C "$src" add -A && git -C "$src" -c user.name=t -c user.email=t@t commit -q -m t
echo 改过 > "$src/a.txt"; echo 新 > "$src/new.txt"; mkdir -p "$src/build"; echo 旧 > "$src/build/old"

# ① 独立树并行
sim_tree_make "$src" "$T/t1" && r1=$SIM_TREE_REV; sim_tree_make "$src" "$T/t2"
( cd "$T/t1" && bash w.sh one ) & p1=$!; sleep 1; ( cd "$T/t2" && bash w.sh two ) & p2=$!
wait $p1; a=$?; wait $p2; b=$?
ck "① 独立树并行：两份都退 0（${a} / ${b}）" '[ $a = 0 ] && [ $b = 0 ]'
# ① 负对照：同一棵树并行（按设计红，输出包在标记里）
echo '【负对照开始】'
( cd "$src" && bash w.sh one ) & p1=$!; sleep 1; ( cd "$src" && bash w.sh two ) & p2=$!
wait $p1; a=$?; wait $p2; b=$?
echo '【负对照结束】'
ck "① 负对照：同树并行先起的那份被覆盖、退 1（${a}）" '[ $a = 1 ]'
rm -rf "$src/build/fx"
# ②
ck "② 带上未提交改动" '[ "$(cat "$T/t1/a.txt")" = 改过 ]'
ck "② 带上未跟踪文件" '[ "$(cat "$T/t1/new.txt" 2>/dev/null)" = 新 ]'
ck "② 不带被忽略的文件" '[ ! -e "$T/t1/build/old" ]'
ck "② 记下所建提交" '[ -n "${r1:-}" ] && git -C "$src" cat-file -e "${r1}^{commit}"'
# ③
SIM_TREE_REV=$r1 sim_tree_drop "$src" "$T/t1"; sim_tree_drop "$src" "$T/t2"
ck "③ 源检出没有 build/fx" '[ ! -e "$src/build/fx" ]'
ck "③ worktree 登记清干净" '[ "$(git -C "$src" worktree list | wc -l | tr -d " ")" = 1 ] && [ ! -e "$T/t1" ] && [ ! -e "$T/t2" ]'
# ④
ng=$T/ng; mkdir -p "$ng/sub/build" "$ng/build"; echo x > "$ng/a.txt"; echo y > "$ng/sub/b.txt"; echo z > "$ng/sub/build/k"; echo w > "$ng/build/o"
sim_tree_make "$ng" "$T/t3"
ck "④ 非 git：不记提交" '[ -z "$SIM_TREE_REV" ]'
ck "④ 非 git：源码在、sub/build 在" '[ -f "$T/t3/a.txt" ] && [ -f "$T/t3/sub/b.txt" ] && [ -f "$T/t3/sub/build/k" ]'
ck "④ 非 git：顶层 build/ 不拷" '[ ! -e "$T/t3/build" ]'
sim_tree_drop "$ng" "$T/t3"
[ $bad = 0 ] && echo "✓ sim_tree_test" || { echo "✗ sim_tree_test"; exit 1; }
