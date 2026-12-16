#!/bin/bash
# 门禁覆盖：graphics/tools/direct/dsh/batch/Admit.cs graphics/tools/direct/dsh/batch/Build.cs tests/dsh_admit_test.sh
# 直连出库翻译与收尾的内存准入（Admit.cs，12-12）：bash tests/dsh_admit_test.sh（编 dsh_batch 约 30 秒，跑几十毫秒）
#   闭式序列：dsh_batch --admit-sim <预算 MB> <已用 MB> <路数> <各键估计 MB…>，每键持有到全体稳态（在途或被挡）再放，结果只由准入规则定、与负载无关；期望全部手算：
#   ① 预算 1000、已用 200、12 路、12 键各 100：可用 800 → 同时最多 8 键、在途估计最高 800、超额 0、完成 12
#   ② 同上中间夹一个 1500 的超大键（大于整个预算）：它只在没有在途时放行（独占），完成 13、超额 0、最高 1500
#   ③ 余量充足（预算 100000）、48 键各 100：12 路全开（不降速）、最高 1200、超额 0
#   ④ 不启用（预算 0）：12 键全部完成；同样序列在不准入时超额 > 0——判据会响（③ 的「超额 0」不是因为判据坏了）
#   ⑤ Build.Translate 每键都过准入（Enter / Exit 成对、按输入字节估）
#   ⑥ FinishOne 存进 Side 的取值函数只捕获仓键（StoredSrc）：就地 lambda 会和 VarSrc 那行共用闭包类、把这个键全部翻译产物钉在内存里（12-12 实机每键约 50 KB 常驻）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d "${TMPDIR:-/tmp}/dsh_admit.XXXXXX"); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if [ "$2" = "$3" ]; then echo "✓ $1"; else echo "✗ $1：期望 $2，实际 $3"; bad=1; fi; }
(cd "$H/translator" && python3 -c 'import dsh_batch, shlex; print(shlex.join(dsh_batch.build()[0]))') > "$T/cmd" 2> "$T/b.log" || { echo "✗ dsh_batch 编不过：$(tail -2 "$T/b.log")"; exit 1; }
CMD=$(tail -n 1 "$T/cmd"); [ -n "$CMD" ] || { echo "✗ dsh_batch 编不过：$(tail -2 "$T/b.log")"; exit 1; }
k() { local i; for i in $(seq 1 "$1"); do printf '%s ' "$2"; done; }
ck "① 可用 800、12 键各 100：最多 8 键在途、最高 800、完成 12、超额 0" "peak 800 lanes 8 done 12 over 0" "$($CMD --admit-sim 1000 200 12 $(k 12 100))"
ck "② 夹一个 1500 超大键：独占放行、完成 13、超额 0" "peak 1500 lanes 8 done 13 over 0" "$($CMD --admit-sim 1000 200 12 $(k 6 100) 1500 $(k 6 100))"
ck "③ 余量充足：12 路全开、完成 48、超额 0" "peak 1200 lanes 12 done 48 over 0" "$($CMD --admit-sim 100000 200 12 $(k 48 100))"
o=$($CMD --admit-sim 0 200 12 $(k 12 100)); ck "④ 不启用：完成 12" "done 12" "$(grep -o 'done [0-9]*' <<< "$o")"
ck "④ 反证：同序列不准入时超额 > 0（判据会响）" 1 "$([ "$(grep -o 'over [0-9]*' <<< "$o" | cut -d' ' -f2)" -gt 0 ] && echo 1 || echo 0)"
B=$H/graphics/tools/direct/dsh/batch/Build.cs
ck "⑤ Translate 每键按输入字节估、过准入（Enter / Exit 成对）" "1 1 1" "$(grep -c 'est = admit.On ? need.Need(inLen) : 0;' "$B") $(grep -c 'admit.Enter(est);' "$B") $(grep -c 'admit.Exit(est); need.Record(inLen, got);' "$B")"
FO=$(awk '/static \(string Key, string St, string Why, PyDict Refl\) FinishOne\(string key\)/,/^    }$/' "$B")
ck "⑥ FinishOne 里 PutStored 只用 StoredSrc（没有就地 lambda）" "1 0" "$(grep -c 'MAC.PutStored(key + "_b.metal", StoredSrc(' <<< "$FO") $(grep -c 'PutStored([^)]*() =>' <<< "$FO")"
ck "⑥ StoredSrc 是只吃仓键的静态函数" 1 "$(grep -c 'static Func<byte\[\]> StoredSrc(string xk) => () =>' "$B")"
[ $bad = 0 ] && echo "dsh_admit 单测全过" || echo "dsh_admit 单测有不通"
exit $bad
