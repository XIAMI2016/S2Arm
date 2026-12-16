#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 同时跑多个独立夹具（android/tests/vk/run.sh 引用；单测 tests/vk_fixture_pool_test.sh 用假夹具引用）。
#   12-13：夹具三天从 70 个加到 98 个，逐个跑要 1700–2300 秒，撞门禁 2400 秒上限被杀，这一步连着没有结论。
#   夹具各用各的产出目录、彼此无关；每个的输出先收在自己的文件里，跑完整段打出来，不交错。一个红了接着跑后面的，最后按红集合判。
# vk_fixture_pool <同时跑几个> <夹具文件>...：红的记进 vk_fixture_reds、不适用的个数记进 vk_fixture_na（调用方先声明）；
#   要用调用方的 neg_relabel。有夹具没留下返回码（被杀 / 盘满）→ 返回 1
vk_fixture_pool() {
    local jobs=$1 logs f why k=0 t0=$SECONDS ran=0 na=0; shift
    [[ "$jobs" =~ ^[1-9][0-9]*$ ]] || jobs=1
    local all=("$@")
    logs=$(mktemp -d "${TMPDIR:-/tmp}/s2a-vk-fixtures.XXXXXX") || return 1
    vk_pool_one() {   # <序号> <夹具>：输出进 <序号>.log，返回码和用时进 <序号>.rc（先写临时名再改名，收的人不会读到半截）
        local t=$SECONDS r; set +e
        bash "$2" 2>&1 | neg_relabel > "$logs/$1.log"; r=${PIPESTATUS[0]}
        echo "$r $((SECONDS - t))" > "$logs/$1.tmp"; mv "$logs/$1.tmp" "$logs/$1.rc"
    }
    vk_pool_collect() {   # 跑完还没打的打出来、记红
        local x n r t
        for x in "$logs"/*.rc; do
            [ -f "$x" ] || continue
            read -r r t < "$x"; n=${x##*/}; n=${n%.rc}
            cat "$logs/$n.log"; echo "夹具用时 ${t}s：${all[$n]##*/}"; rm -f "$x" "$logs/$n.log"; ran=$((ran + 1))
            [ "$r" = 0 ] || { vk_fixture_reds+=("${all[$n]##*/} rc=$r"); echo "【红】独立夹具 ${all[$n]##*/} rc=${r}（接着跑后面的夹具，最后汇总）" >&2; }
        done
    }
    for f in "$@"; do
        k=$((k + 1))
        # 夹具头上写了「# 模拟档不适用 <档>：<原因>」的，那一档不跑、报出来并单独计数；只认 sim_tiers.sh 传进来的档名，平时全跑
        if [ -n "${S2A_SIM_TIER:-}" ] && why=$(grep -m1 "^# 模拟档不适用 ${S2A_SIM_TIER}：" "$f"); then
            echo "夹具不适用：${f##*/}｜${why#\# 模拟档不适用 }"; na=$((na + 1)); continue
        fi
        while [ "$(jobs -rp | wc -l)" -ge "$jobs" ]; do sleep 0.2; vk_pool_collect; done
        vk_pool_one $((k - 1)) "$f" &
    done
    wait || true
    vk_pool_collect; rm -rf "$logs"; vk_fixture_na=$((vk_fixture_na + na))
    echo "独立夹具共 $((SECONDS - t0))s：同时跑 ${jobs} 个，跑完 ${ran} 个，不适用 ${na} 个"
    [ $((ran + na)) -eq $# ] || { echo "【红】独立夹具应有 $# 个，只收到 $((ran + na)) 个的结论" >&2; return 1; }
}
