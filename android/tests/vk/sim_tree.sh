#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 模拟机型档（sim_tiers.sh）每次运行的独立检出。source 后用：
#   sim_tree_make <源检出> <目标目录>   建一份与源检出同一份源码的独立树；设 SIM_TREE_REV（git 时为所建的提交，非 git 为空）
#   sim_tree_drop <源检出> <目标目录>   删掉它（git 时连 worktree 登记一起去掉）
# 为什么：run.sh、standalone 夹具、android/tests/*.py 的产物都写检出内的固定路径（build/…，部分开跑先 rm -rf），
#   dotnet 的 bin/obj 也在源码树里；两份 sim_tiers（如两片）在同一检出并行就互删对方的夹具、互写编译产物。
#   隔离整份检出而不是逐个改路径：写这些路径的有 run.sh、六十多个夹具、十来个 Python 用例和 dotnet，漏一处就还会撞。
# 同一份源码：git 检出 = 当前提交 + 未提交改动（git stash create，不动 stash 列表）+ 未跟踪且没被忽略的文件；
#   不是 git 检出（如外机按文件同步过去的树）就整树拷一份，只跳过顶层 build/（产物目录，新树里重出）。
# 单测：android/tests/vk/sim_tree_test.sh
sim_tree_make() {
    local src=$1 dst=$2
    SIM_TREE_REV=
    if command -v git >/dev/null && git -C "$src" rev-parse --git-dir >/dev/null 2>&1; then
        SIM_TREE_REV=$(git -C "$src" stash create 2>/dev/null) || SIM_TREE_REV=
        [ -n "$SIM_TREE_REV" ] || SIM_TREE_REV=$(git -C "$src" rev-parse HEAD) || return 1
        git -C "$src" worktree add -q --detach "$dst" "$SIM_TREE_REV" || return 1
        (cd "$src" && git ls-files -z --others --exclude-standard | tar --null -T - -cf -) | tar -C "$dst" -xf - || return 1
    else
        # 只跳过顶层 build/：按顶层条目列名单打包（tar 的 --exclude 在 GNU / BSD 上锚定规则不同，BSD 会连 sub/build 一起跳过）
        mkdir "$dst" && (cd "$src" && find . -mindepth 1 -maxdepth 1 ! -name build -print0 | tar --null -T - -cf -) | tar -C "$dst" -xf - || return 1
    fi
}
sim_tree_drop() {
    local src=$1 dst=$2
    if [ -n "${SIM_TREE_REV:-}" ]; then git -C "$src" worktree remove --force "$dst" 2>/dev/null || true; fi
    rm -rf "$dst"
    if [ -n "${SIM_TREE_REV:-}" ]; then git -C "$src" worktree prune 2>/dev/null || true; fi
}
