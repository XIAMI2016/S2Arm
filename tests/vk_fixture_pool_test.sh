#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁只看：android/tests/vk/run.sh android/tests/vk/fixture_pool.sh android/tests/vk/standalone/*
# 安卓 Vulkan 独立夹具的射程与并行（不要显卡环境，约 5 秒）。期望手写：
#   ① 目录里每个 standalone/*.sh 都落进默认档；拆成 n 份时各份合起来正好等于全部、没有重复，主套件只在 main 那份
#   ② standalone/ 下放了 run.sh 通配不到的夹具（子目录里、没有 .sh 后缀）→ 点名红
#   ③ 并行跑：个个都跑到、输出不交错、红的和逐个跑时一样点名；同时跑 4 个真的重叠；夹具被杀没留下返回码 → 红
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0; trap 'rm -rf "$T"' EXIT
unset S2A_VK_PART S2A_SIM_TIER S2A_VK_JOBS GATE2_PAR
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
V=$H/android/tests/vk
cover() {   # <仓库根> <份数>：默认档与拆份的清单各自对目录里的文件，对得上打 ok
    local v=$1/android/tests/vk n=$2 want one parts k
    want=$(find "$v/standalone" -type f ! -name '*.c' ! -name '*.h' ! -name '*.inc' ! -name '*.py' | sed 's|.*/standalone/||; s|\.sh$||' | LC_ALL=C sort)
    one=$(bash "$v/run.sh" --list | LC_ALL=C sort)
    parts=$(S2A_VK_PART=main bash "$v/run.sh" --list; for ((k = 0; k < n; k++)); do S2A_VK_PART=fixtures:$k/$n bash "$v/run.sh" --list; done)
    parts=$(LC_ALL=C sort <<< "$parts")   # 不去重：同一个落进两份也要红
    want=$(printf '%s\nmain\n' "$want" | LC_ALL=C sort)
    if [ "$one" = "$want" ] && [ "$parts" = "$want" ]; then echo ok; else diff <(echo "$want") <(echo "$one"); diff <(echo "$want") <(echo "$parts"); fi
}
N=$(find "$V/standalone" -name '*.sh' | wc -l | tr -d ' ')
for n in 1 4 7; do r=$(cover "$H" $n); ck "① 共 $N 个夹具：默认档、拆 $n 份都一个不少（${r:0:200}）" '[ "$r" = ok ]'; done
mkdir -p "$T/r/android/tests" && cp -R "$V" "$T/r/android/tests/vk"
mkdir "$T/r/android/tests/vk/standalone/sub"; echo 'exit 0' > "$T/r/android/tests/vk/standalone/sub/lost-a.sh"; r=$(cover "$T/r" 4); rm -r "$T/r/android/tests/vk/standalone/sub"
ck "② 夹具放进子目录、通配不到 → 点名" 'grep -q "lost-a" <<< "$r"'
echo 'exit 0' > "$T/r/android/tests/vk/standalone/lost-b"; r=$(cover "$T/r" 4); ck "② 夹具没有 .sh 后缀 → 点名" 'grep -q "lost-b" <<< "$r"'
# ③ 假夹具
. "$V/fixture_pool.sh"; neg_relabel() { cat; }
mkdir "$T/f"; for i in 1 2 3 4 5 6 7 8; do printf 'echo "%s 头"; echo $(($(ls %s/on | wc -l) + 1)) >> %s/peak; touch %s/on/%s; sleep 0.6; rm %s/on/%s; echo "%s 尾"; exit %s\n' $i "$T" "$T" "$T" $i "$T" $i $i $([ $i = 3 ] || [ $i = 6 ] && echo $i || echo 0) > "$T/f/$i.sh"; done
for j in 1 4; do
    rm -rf "$T/on" "$T/peak"; mkdir "$T/on"; vk_fixture_reds=(); vk_fixture_na=0
    vk_fixture_pool $j "$T"/f/*.sh > "$T/o" 2> "$T/e"; rc=$?; peak=$(sort -n "$T/peak" | tail -1 | tr -d ' ')
    reds=$(printf '%s\n' "${vk_fixture_reds[@]}" | sort | tr '\n' ';')
    seen=$(grep -c '^夹具用时' "$T/o"); pair=$(awk '/ 头$/ { h = $1 } / 尾$/ { if ($1 == h) n++ } END { print n + 0 }' "$T/o")
    ck "③ 同时跑 $j 个：8 个都跑到（${seen}）、输出成对不交错（${pair}）、红 = 3 和 6（${reds}）、实际重叠 $peak" '[ $rc = 0 ] && [ $seen = 8 ] && [ $pair = 8 ] && [ "$reds" = "3.sh rc=3;6.sh rc=6;" ] && [ "$peak" -le $j ] && [ "$peak" -ge $((j / 2)) ]'
done
printf 'kill -9 $PPID; sleep 0.2\n' > "$T/f/9.sh"; vk_fixture_reds=(); vk_fixture_na=0
vk_fixture_pool 4 "$T"/f/*.sh > "$T/o" 2> "$T/e"; rc=$?
ck "③ 一个夹具连同外壳被杀、没留下返回码 → 红（rc=${rc}，$(grep -o '应有.*' "$T/e")）" '[ $rc != 0 ] && grep -q "应有 9 个，只收到 8 个" "$T/e"'
[ $bad = 0 ] && echo "vk_fixture_pool 单测全过"; exit $bad
