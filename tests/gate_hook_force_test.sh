#!/bin/bash
# 调用方定派的钩子 GATE_HOOK_FORCE（12-10）：列车按组真实输入算出 runtime 钩子该跑组数 > 0 时带上它，路由表不再对这个钩子另判。
# 临时克隆本仓库（体检换成桩），按列车同一调用 GATE_LIST=1 GATE_TIER=full GATE_CHANGED=<改动> 取清单，期望全部手写：
#   ① 改某组自己的单测源 + 共用库（12-06 那笔：nvn_mtl.m + t_nvn_tex_fixes.m）      → 带 FORCE 清单里有「钩子 runtime/gate.sh」
#   ② 改打包脚本 pack/jobs/ipa.py（按组输入有 3 组读它）                            → 同上
#   ③ 改启动器文案 launchers/shared/l10n/fr.json（按组输入有 3 组读它）             → 同上
#   ④ 改安卓着色器 android/native/gfx_plat/nvk_shader.c（按组输入有 1 组读它）       → 同上
#   ⑤ FORCE 点名不存在的钩子 → 不排；点名路由本来就派的钩子 → 只排一次
# ⑥ 负对照（自动）：临时克隆里删掉 tools/gate.sh 的 `for hk in $HFORCE` 那一行循环 → ②③④ 带 FORCE 也不派 runtime 钩子（路由表本身不派），证明 ②③④ 测的是这一行
set -u
H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d "${TMPDIR:-/tmp}/t_gate_hook_force_XXXXXX"); trap 'rm -rf "$T"' EXIT
bad=0; ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
git clone -q --shared "$H" "$T/r" 2> /dev/null || git clone -q "$H" "$T/r" || { echo "不通 克隆失败"; exit 1; }
cd "$T/r" || exit 1
gc=$(git -C "$H" rev-parse --path-format=absolute --git-common-dir 2> /dev/null) && mkdir -p "$gc/s2a-gate-route" && ln -s "$gc/s2a-gate-route" "$(git rev-parse --git-common-dir)/s2a-gate-route" 2> /dev/null
(cd "$H" && git diff HEAD) | git apply --whitespace=nowarn 2> /dev/null   # 手动跑时本组改动可能还没提交
printf '#!/bin/bash\necho "✅ 工具齐全（单测桩）"\n' > tools/doctor.sh
lst() { env GATE_LIST=1 GATE_TIER=full GATE_LAYER= GATE_CHANGED="$1" ${2:+GATE_HOOK_FORCE="$2"} bash tools/gate.sh 2> /dev/null | grep -v '^路由：'; }
RT='钩子 runtime/gate.sh'
L1=$(lst "graphics/nvn/gfx/nvn/nvn_mtl.m graphics/nvn/tests/t_nvn_tex_fixes.m" runtime/gate.sh)
ck "① 改组自己的单测源 + 共用库，带 FORCE → 派 runtime 钩子" 'grep -qxF "$RT" <<< "$L1"'
L2=$(lst "pack/jobs/ipa.py" runtime/gate.sh)
ck "② 改 pack/jobs/ipa.py，带 FORCE → 派 runtime 钩子" 'grep -qxF "$RT" <<< "$L2"'
L3=$(lst "launchers/shared/l10n/fr.json" runtime/gate.sh)
ck "③ 改 launchers/shared/l10n/fr.json，带 FORCE → 派 runtime 钩子" 'grep -qxF "$RT" <<< "$L3"'
L4=$(lst "android/native/gfx_plat/nvk_shader.c" runtime/gate.sh)
ck "④ 改 android/native/gfx_plat/nvk_shader.c，带 FORCE → 派 runtime 钩子" 'grep -qxF "$RT" <<< "$L4"'
L5=$(lst "pack/jobs/ipa.py" "nosuch/gate.sh")
ck "⑤a FORCE 点名不存在的钩子 → 不排" '! grep -q "nosuch" <<< "$L5"'
L6=$(lst "graphics/nvn/gfx/nvn/nvn_mtl.m" "runtime/gate.sh runtime/gate.sh")
ck "⑤b 点名两次 / 路由本来就派 → 只排一次" '[ "$(grep -cxF "$RT" <<< "$L6")" = 1 ]'
printf '【负对照开始】\n'
sed -i.bak '/for hk in \$HFORCE; do/d' tools/gate.sh && rm -f tools/gate.sh.bak
n=$(grep -c 'for hk in \$HFORCE' tools/gate.sh)
N2=$(lst "pack/jobs/ipa.py" runtime/gate.sh); N3=$(lst "launchers/shared/l10n/fr.json" runtime/gate.sh); N4=$(lst "android/native/gfx_plat/nvk_shader.c" runtime/gate.sh)
git checkout -q -- tools/gate.sh
printf '【负对照结束】\n'
ck "⑥ 负对照：删掉 HFORCE 循环（剩 ${n} 行）后 ②③④ 带 FORCE 也不派 runtime 钩子" '[ "$n" = 0 ] && ! grep -qxF "$RT" <<< "$N2" && ! grep -qxF "$RT" <<< "$N3" && ! grep -qxF "$RT" <<< "$N4"'
[ $bad = 0 ] && echo "✓ gate_hook_force_test 全部通过" || echo "✗ gate_hook_force_test 有不通"
exit $bad
