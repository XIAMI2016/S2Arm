#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁：模拟机型档的分片（.github/workflows/android-vk.yml 的 matrix.shard × sim_tiers.sh --list）。不要 Vulkan，任何系统都能跑。期望手写：
# ① 各片合起来 =（基线 + profiles 里定义的每一档）×（主套件 + standalone/ 下每个独立夹具），一格不少、一格不重；
#    例外：no_depth_clamp 是「建不了设备」的负对照，只归主套件
# ② 负对照：名单里去掉一片、重复一片，① 的比对都要红
# ③ 写错的片名（旧写法 7/8、k 不小于 n）退 64，不当成「全跑」或「不跑」
# ④ 独立夹具凡自己设了校验层的，最后一次设完之后都引了 profile_env.sh，否则模拟层被盖掉、15 档等于把基线重跑 15 遍（12-13：79 个全漏）；负对照：删掉引用、引在前面都要点名
set -u
here=$(cd "$(dirname "$0")" && pwd); repo=$(cd "$here/../../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
shards=$(sed -n 's/^ *shard: \[\(.*\)\]$/\1/p' "$repo/.github/workflows/android-vk.yml" | tr -d ' ' | tr ',' ' ')
# 期望表不经 sim_tiers / run.sh：档名从 profiles 的 json 取，夹具从目录取
tiers="基线 $(grep -o '"VP_S2A_SIM_[a-z0-9_]*"' "$here/profiles/s2a_sim_tiers.json" | tr -d '"' | sed 's/^VP_S2A_SIM_//' | sort -u | tr '\n' ' ')"
for t in $tiers; do echo "$t main"; [ "$t" != no_depth_clamp ] || continue; for f in "$here"/standalone/*.sh; do f=${f##*/}; echo "$t ${f%.sh}"; done; done | sort > "$T/want"
cover() { local s; for s in "$@"; do S2A_SIM_SHARD=$s bash "$here/sim_tiers.sh" --list || echo "坏片 $s"; done | sort; }
cover $shards > "$T/got"
n=$(wc -l < "$T/want" | tr -d ' ')
ck "① $(wc -w <<< "$shards" | tr -d ' ') 片合起来 $(wc -l < "$T/got" | tr -d ' ') 格 = 期望 ${n} 格（$(wc -w <<< "$tiers" | tr -d ' ') 遍 × $(($(ls "$here"/standalone/*.sh | wc -l) + 1)) 部分，负对照档只跑主套件），不少不重" '[ "$n" -gt 0 ] && cmp -s "$T/want" "$T/got"'
diff "$T/want" "$T/got" | head -10
echo '【负对照开始】'
cover ${shards% *} > "$T/miss"; cover $shards "${shards##* }" > "$T/dup"
echo "少一片：$(diff "$T/want" "$T/miss" | grep -c '^<') 格缺；重一片：$(diff "$T/want" "$T/dup" | grep -c '^>') 格多"
echo '【负对照结束】'
ck "② 负对照：少一片 / 重一片都对不上" '! cmp -s "$T/want" "$T/miss" && ! cmp -s "$T/want" "$T/dup"'
for s in 7/8 main-3of3 fixtures-5of5; do
    o=$(S2A_SIM_SHARD=$s bash "$here/sim_tiers.sh" --list 2>/dev/null); r=$?
    ck "③ 片名 ${s}：退 ${r}、不列东西" '[ $r = 64 ] && [ -z "$o" ]'
done
# 列出自设校验层的夹具里没在其后引 profile_env.sh 的；第一行是自设校验层的个数
unsim() { awk 'FNR==1{ if (f && s && !ok) print f; f=FILENAME; s=ok=0 } /VK_(INSTANCE_LAYERS|LAYER_PATH)=/{ if (!s) n++; s=1; ok=0 } /^ *\. .*\/profile_env\.sh"$/{ ok=1 } END{ if (s && !ok) print f; print "n=" n+0 }' "$@"; }
got=$(unsim "$here"/standalone/*.sh); cnt=${got##*n=}; miss=$(grep -v '^n=' <<< "$got")
ck "④ 自设校验层的独立夹具 ${cnt} 个，模拟层全接上；漏的：${miss:-无}" '[ "$cnt" -gt 0 ] && [ -z "$miss" ]'
one=$(grep -l 'profile_env.sh' "$here"/standalone/*.sh | head -1)
grep -v 'profile_env.sh' "$one" > "$T/gone.sh"; { grep 'profile_env.sh' "$one"; cat "$T/gone.sh"; } > "$T/early.sh"
ck "④ 负对照：删掉引用、引在设层之前都被点名" '[ "$(unsim "$T/gone.sh" "$T/early.sh" | grep -c "^$T")" = 2 ]'
# 夹具头的「不适用」声明：档名要真有、原因不能空（写错档名就等于没声明，那档会红）
na=$(grep -hE '^# 模拟档不适用' "$here"/standalone/*.sh); badna=$(while IFS= read -r l; do
    [[ "$l" =~ ^\#\ 模拟档不适用\ ([a-z0-9_]+)：.+ ]] && case " $tiers " in (*" ${BASH_REMATCH[1]} "*) continue ;; esac; echo "$l"; done <<< "$na")
ck "⑤ 不适用声明 $(grep -c . <<< "$na") 条，档名和原因都写对；坏的：${badna:-无}" '[ -z "$badna" ]'
# 门禁的九步（12-14 拆：主套件 + 独立夹具 8 份）：各自真交给 run.sh 的 S2A_VK_PART 合起来 = 整个默认档；九份「门禁只看」一字不差，改一份漏一份就红
part() { (cd "$T" && rm -rf gate && mkdir -p gate/tests gate/android/tests/vk && cp "$repo/tests/android_vk_test.sh" "$repo"/tests/android_vk_fixtures[0-7]_test.sh gate/tests/ &&
    printf 'echo "$S2A_VK_PART"\n' > gate/android/tests/vk/run.sh && env -u S2A_VK_PART -u S2A_ANDROID_VK_REMOTE bash "gate/tests/$1"); }
parts="$(part android_vk_test.sh)"; for k in 0 1 2 3 4 5 6 7; do parts="$parts $(part android_vk_fixtures${k}_test.sh)"; done
for s in $parts; do S2A_VK_PART=$s bash "$here/run.sh" --list; done | sort > "$T/two"; env -u S2A_VK_PART bash "$here/run.sh" --list | sort > "$T/all"
ck "⑥ 门禁九步（${parts}）合起来 $(wc -l < "$T/two" | tr -d ' ') 项 = 整个默认档 $(wc -l < "$T/all" | tr -d ' ') 项" '[ -s "$T/all" ] && cmp -s "$T/two" "$T/all"'
only() { grep -m1 '^# 门禁只看：' "$1"; }
for k in 0 1 2 3 4 5 6 7; do
    ck "⑥ 夹具第 ${k} 份与主套件的「门禁只看」相同" '[ -n "$(only "$repo/tests/android_vk_test.sh")" ] && [ "$(only "$repo/tests/android_vk_test.sh")" = "$(only "$repo/tests/android_vk_fixtures'"${k}"'_test.sh")" ]'
done
[ $bad = 0 ] && echo "✓ sim_shard_test" || { echo "✗ sim_shard_test"; exit 1; }
