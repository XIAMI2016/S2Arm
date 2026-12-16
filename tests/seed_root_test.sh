#!/bin/bash
# Generated text fixtures only: no game, keys, firmware or player caches.
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'chmod -R u+w "$T"; rm -rf "$T"' EXIT
export S2A_ROOTS=$T/roots S2A_ROOTS_SHARED=$T/shared S2A_ROOTS_NO_BOOT=1
mkdir -p "$S2A_ROOTS" "$S2A_ROOTS_SHARED" "$T/source/exefs" "$T/source/romfs" "$T/source/ctl" "$T/source/aoc/1"
printf 'program' > "$T/source/exefs/main"; printf 'resource' > "$T/source/romfs/data"
printf 'control' > "$T/source/ctl/control.nacp"; printf 'fixture DLC' > "$T/source/aoc/1/data"
printf 'idx\ttitle_id\tversion\tfiles\tbytes\n1\t0000000000001001\t0\t1\t11\n' > "$T/source/aoc.tsv"
source "$R/pack/roots.sh"
# Default seeding must retain the previous layout, even with DLC inputs present.
unset S2A_SEED_AOC
bash "$R/pack/seed_root.sh" fixture default "$T/source" > /dev/null
current=$(root_cur fixture)
[ ! -e "$current/aoc" ] && [ ! -e "$current/aoc.tsv" ]
# Explicit private-root opt-in carries the index and matching cloned content.
S2A_SEED_AOC=1 bash "$R/pack/seed_root.sh" fixture opted-in "$T/source" > /dev/null
current=$(root_cur fixture)
cmp "$T/source/aoc.tsv" "$current/aoc.tsv"
printf 'changed clone' > "$current/aoc/1/data"
[ "$(cat "$T/source/aoc/1/data")" = 'fixture DLC' ]
# The dedicated aoc stage's existing replacement/replay contract still wins.
W=$(root_begin fixture dedicated)
rm -rf "$W/aoc"; mkdir -p "$W/aoc/2"; printf replacement > "$W/aoc/2/data"
printf 'idx\ttitle_id\tversion\tfiles\tbytes\n' > "$W/aoc.tsv"
printf dedicated > "$W/.stage_aoc"
ROOT_REPLAY='aoc aoc.tsv .stage_aoc' root_commit fixture dedicated
current=$(root_cur fixture)
[ -f "$current/aoc/2/data" ] && [ ! -e "$current/aoc/1" ]
# Root cloning/publication and package verification handle the extra index.
W=$(root_begin fixture copied); root_commit fixture copied
current=$(root_cur fixture)
python3 "$R/pack/pack.py" "$T/pack" aoc="$current/aoc" aoc.tsv="$current/aoc.tsv" > /dev/null
python3 "$R/pack/verify.py" "$T/pack" aoc="$current/aoc" aoc.tsv="$current/aoc.tsv" > /dev/null
[ -f "$current/aoc.tsv" ] && [ -f "$T/source/aoc.tsv" ]
[ ! -d "$S2A_ROOTS/fixture@default" ]
# 开关打开再播一次，现行里先放好追加内容阶段的产物：.stage_aoc / aoc.log 清掉、aoc.tsv 是源的（stage_aoc 才会按原始包重建，不混搭）
current=$(root_cur fixture); printf stale > "$current/.stage_aoc"; printf log > "$current/aoc.log"; printf 'idx\n' > "$current/aoc.tsv"
S2A_SEED_AOC=1 bash "$R/pack/seed_root.sh" fixture reseed "$T/source" > /dev/null
current=$(root_cur fixture)
{ [ ! -e "$current/.stage_aoc" ] && [ ! -e "$current/aoc.log" ] && cmp -s "$T/source/aoc.tsv" "$current/aoc.tsv" && [ -f "$current/aoc/1/data" ] && [ ! -e "$current/aoc/2" ]; } || { echo "重播追加内容没清旧阶段键 / 产物" >&2; exit 1; }
# #459：播种带解包元数据 unpack.tsv（程序号 / 名称 / 版本）与直连推导输入；只有直连（11-07），环境里留着旧的 S2A_DUAL=0 也照带；旧根里的过期 unpack.tsv 不留
printf 'title_id\t0100aaaa00000000\n' > "$T/source/unpack.tsv"; printf '{}' > "$T/source/direct-profile-input.json"
S2A_DUAL=0 bash "$R/pack/seed_root.sh" fixture generic "$T/source" > /dev/null
current=$(root_cur fixture)
{ cmp -s "$T/source/unpack.tsv" "$current/unpack.tsv" && cmp -s "$T/source/direct-profile-input.json" "$current/direct-profile-input.json"; } || { echo "播种没带 unpack.tsv 或直连推导输入" >&2; exit 1; }
rm "$T/source/unpack.tsv"; bash "$R/pack/seed_root.sh" fixture generic2 "$T/source" > /dev/null
[ ! -e "$(root_cur fixture)/unpack.tsv" ] || { echo "源里没有 unpack.tsv，旧根的却留下了" >&2; exit 1; }
# #2833：离线网页（nx_unpack 解出的 html/）播进产物根，资源包源清单（pack/pkg_srcs.py）才带得上；原先 SEED_DIRS 没有 html，真机包里没有页面
mkdir -p "$T/source/html/html-document/legalterms.htdocs"; printf '<html>tos</html>' > "$T/source/html/html-document/legalterms.htdocs/termsofservice.html"
bash "$R/pack/seed_root.sh" fixture with-html "$T/source" > /dev/null
current=$(root_cur fixture)
cmp "$T/source/html/html-document/legalterms.htdocs/termsofservice.html" "$current/html/html-document/legalterms.htdocs/termsofservice.html" || { echo "播种没带离线网页 html/" >&2; exit 1; }
python3 "$R/pack/pkg_srcs.py" srcs "$current" | grep -qx "html=$current/html" || { echo "资源包源清单没带 html" >&2; exit 1; }
rm -rf "$T/source/html"
# #1233 P1-45: reseeding unchanged main plus changed subsdk/NRO must not inherit rewrite products.
W=$(root_begin fixture stale-rewrite)
rewrite_products=(.stage_rewrite .stage_rewrite.deps main.patched.bin subsdk0.patched.bin nro0.patched.bin main.fixups.tsv main.gates.tsv main.sites.tsv main.gaps.tsv nro_modules.tsv)
for name in "${rewrite_products[@]}"; do printf stale > "$W/$name"; done
printf keep > "$W/.stage_sysdata"
root_commit fixture stale-rewrite
previous=$(root_cur fixture)
printf module-B > "$T/source/exefs/subsdk0"
mkdir -p "$T/source/romfs/deep"; printf nro-B > "$T/source/romfs/deep/plugin.nro"
bash "$R/pack/seed_root.sh" fixture changed-modules "$T/source" > /dev/null
current=$(root_cur fixture)
remaining=0
for name in "${rewrite_products[@]}"; do
  if [ -e "$current/$name" ]; then echo "不通 重播仍继承改写产物 ${name}" >&2; remaining=$((remaining + 1)); fi
done
[ "$remaining" = 0 ] || exit 1
cmp "$T/source/exefs/main" "$current/exefs/main"
cmp "$T/source/exefs/subsdk0" "$current/exefs/subsdk0"
cmp "$T/source/romfs/deep/plugin.nro" "$current/romfs/deep/plugin.nro"
[ "$(cat "$current/.stage_sysdata")" = keep ]
[ -f "$previous/main.patched.bin" ]
echo "seed_rewrite_invalidation: ${#rewrite_products[@]} stale paths removed; raw source, unrelated stage and previous root preserved"

# 清旧补丁失败时必须中止新版，不能把错误当成功发布原始输入与旧补丁的混合根。
W=$(root_begin fixture cleanup-before)
printf stale > "$W/main.patched.bin"; printf stale > "$W/.stage_rewrite"
root_commit fixture cleanup-before
before_failure=$(root_cur fixture)
mkdir -p "$T/deny-rm"
REAL_RM=$(command -v rm)
cat > "$T/deny-rm/rm" <<'RM'
#!/bin/bash
for arg in "$@"; do
  case "$arg" in */.stage_rewrite) echo injected > "$S2A_TEST_CLEANUP_TRACE"; exit 7;; esac
done
exec "$S2A_TEST_REAL_RM" "$@"
RM
chmod +x "$T/deny-rm/rm"
if PATH="$T/deny-rm:$PATH" S2A_TEST_REAL_RM="$REAL_RM" S2A_TEST_CLEANUP_TRACE="$T/cleanup-trace"     bash "$R/pack/seed_root.sh" fixture cleanup-fails "$T/source" > "$T/cleanup-failure.log" 2>&1; then
  [ ! -f "$T/cleanup-trace" ] || echo '已触发真实子进程 rm 失败桩（退出7）' >&2
  echo '不通：清理失败仍返回成功并发布新版' >&2; exit 1
fi
[ -f "$T/cleanup-trace" ]
[ "$(root_cur fixture)" = "$before_failure" ]
[ -f "$before_failure/main.patched.bin" ]
failed_transaction=$(_root_dir fixture cleanup-fails)
[ ! -e "${failed_transaction}.tmp" ]
echo 'seed_cleanup_failure: rm7 -> seed1, previous current root retained and new transaction aborted'

# 11-04 c1104_r2 超级马力欧兄弟 惊奇：提交后版本目录被并发的另一个出包（停批没停干净的旧 one_game 收尾 rm -rf 工作目录）删掉，
#   现行软链悬空、root_cur 取到空串，seed_root 照样打「🟢 … 产物根 → ：」退 0，一键出包往下刷新才报「没有现行产物根」。
#   用 S2A_PYTHON 桩在 root_commit 发布资源键那一步（版本已改名、现行还没切）删掉刚提交的版本目录，模拟并发删根。
#   期望（手写，不跑被测实现）：退出非 0、有【红】行、没有 🟢 行
mkdir -p "$T/del-root"
cat > "$T/del-root/py" <<'PY'
#!/bin/bash
[ "${2:-}" = --root-publish ] && { chmod -R u+w "$3"; rm -rf "$3"; }
exit 0
PY
chmod +x "$T/del-root/py"
: > "$T/key-once"
if S2A_PYTHON="$T/del-root/py" S2A_RESOURCE_KEY_ONCE_FILE="$T/key-once" bash "$R/pack/seed_root.sh" fixture deleted-after-commit "$T/source" > "$T/deleted.log" 2>&1; then
  echo "不通：提交后现行解析不出仍退 0（$(tail -1 "$T/deleted.log")）" >&2; exit 1
fi
grep -q '【红】' "$T/deleted.log" || { echo "不通：现行解析不出没打【红】行（$(tail -1 "$T/deleted.log")）" >&2; exit 1; }
! grep -q '🟢' "$T/deleted.log" || { echo "不通：现行解析不出仍打 🟢（$(grep '🟢' "$T/deleted.log")）" >&2; exit 1; }
echo 'seed_current_missing: 提交后版本被删 -> 退非0 + 【红】，无 🟢'

# RomFS 镜像 romfs.std（标准 RomFS，与 romfs/ 同级）：源只有镜像 → 现行有逐字节相同的 romfs.std、不建 romfs/（从现行克隆来的存储软链删掉）；
#   上一版的界面布局覆盖层（ui_overlay/ + 清单）随重播作废；再播目录形态的源 → 旧镜像删掉、romfs/ 回来。期望按夹具手写
mkdir -p "$T/imgsrc/exefs"; printf 'program' > "$T/imgsrc/exefs/main"; head -c 70001 /dev/urandom > "$T/imgsrc/romfs.std"
W=$(root_begin fixture overlay); mkdir -p "$W/ui_overlay/romfs/deep"; printf wide > "$W/ui_overlay/romfs/deep/plugin.nro"; printf 'deep/plugin.nro\n' > "$W/ui_overlay.tsv"; root_commit fixture overlay
bash "$R/pack/seed_root.sh" fixture image "$T/imgsrc" > /dev/null
current=$(root_cur fixture)
{ cmp -s "$T/imgsrc/romfs.std" "$current/romfs.std" && [ ! -e "$current/romfs" ] && [ ! -L "$current/romfs" ]; } || { echo "不通 播镜像：现行该有同字节的 romfs.std、没有 romfs（$(ls "$current" | tr '\n' ' ')）" >&2; exit 1; }
{ [ ! -e "$current/ui_overlay" ] && [ ! -e "$current/ui_overlay.tsv" ]; } || { echo "不通 重播没清掉界面布局覆盖层" >&2; exit 1; }
W=$(root_begin fixture image-clone); root_commit fixture image-clone
cmp -s "$T/imgsrc/romfs.std" "$(root_cur fixture)/romfs.std" || { echo "不通 开工 / 提交后镜像字节变了" >&2; exit 1; }
bash "$R/pack/seed_root.sh" fixture back-to-dir "$T/source" > /dev/null
current=$(root_cur fixture)
{ [ ! -e "$current/romfs.std" ] && cmp -s "$T/source/romfs/data" "$current/romfs/data"; } || { echo "不通 再播目录形态：旧镜像该删、romfs/ 回来" >&2; exit 1; }
echo 'seed_romfs_image: 镜像播种逐字节、不建 romfs/、清覆盖层；开工克隆不变；回到目录形态删旧镜像'

# 一键出包 --consume（S2A_CONSUME=1，手机：没有块克隆、App 建不了硬链接）：播镜像不拷，现行 romfs.std 是指向解包那一份真实路径的绝对软链；
#   带开关开工 / 提交照抄软链（clonedir 跟随顶层软链，roots.sh 要像 romfs 存储软链一样跳过再照抄）、过「根里不许有软链」安全阀，仍指向解包那一份；
#   不带开关开工照旧克隆成同字节的真文件（桌面出包不变）。期望按夹具手写
S2A_CONSUME=1 bash "$R/pack/seed_root.sh" fixture consume "$T/imgsrc" > /dev/null
current=$(root_cur fixture); want=$(cd -P "$T/imgsrc" && pwd)/romfs.std
{ [ -L "$current/romfs.std" ] && [ "$(readlink "$current/romfs.std")" = "$want" ]; } || { echo "不通 --consume 播镜像该是指向 $want 的软链（实际 $(ls -l "$current/romfs.std")）" >&2; exit 1; }
W=$(S2A_CONSUME=1 root_begin fixture consume-clone) || { echo "不通 --consume 开工失败（安全阀拦下？）" >&2; exit 1; }
S2A_CONSUME=1 root_commit fixture consume-clone
current=$(root_cur fixture)
{ [ "$(readlink "$current/romfs.std")" = "$want" ] && cmp -s "$T/imgsrc/romfs.std" "$current/romfs.std"; } || { echo "不通 --consume 开工 / 提交没照抄 romfs.std 软链（实际 $(ls -l "$current/romfs.std")）" >&2; exit 1; }
# 重放：开工后另一阶段先提交（现行动了），本阶段按 ROOT_REPLAY 从新现行克隆再换（_root_replay），新现行的 romfs.std 软链照样照抄
W=$(S2A_CONSUME=1 root_begin fixture consume-replay); printf x > "$W/marker"
W2=$(S2A_CONSUME=1 root_begin fixture consume-other); printf y > "$W2/other"; S2A_CONSUME=1 ROOT_REPLAY='other' root_commit fixture consume-other
S2A_CONSUME=1 ROOT_REPLAY='marker' root_commit fixture consume-replay
current=$(root_cur fixture)
{ [ "$(readlink "$current/romfs.std")" = "$want" ] && [ -f "$current/marker" ] && [ -f "$current/other" ]; } || { echo "不通 --consume 重放提交没照抄 romfs.std 软链或丢了产物（$(ls -l "$current" | tr '\n' ' ')）" >&2; exit 1; }
W=$(root_begin fixture plain-clone); root_commit fixture plain-clone
current=$(root_cur fixture)
{ [ ! -L "$current/romfs.std" ] && cmp -s "$T/imgsrc/romfs.std" "$current/romfs.std"; } || { echo "不通 不带开关开工该克隆成同字节真文件" >&2; exit 1; }
echo "seed_romfs_consume: 播镜像建绝对软链；带开关开工 / 提交 / 重放照抄软链过安全阀；不带开关克隆成同字节真文件（$(uname -s)）"
# --consume 带追加内容：播种的 aoc/<序号>/ 里是指向解包那一份的绝对软链（clonedir --link，Linux 克隆路径——手机走的；macOS clonefile 出同字节真文件），
#   带开关开工 / 提交照抄（clonedir 不跟随深层软链）、过安全阀，字节不变。期望按夹具手写
S2A_CONSUME=1 S2A_SEED_AOC=1 bash "$R/pack/seed_root.sh" fixture consume-aoc "$T/source" > /dev/null
current=$(root_cur fixture); want=$(cd -P "$T/source/aoc/1" && pwd)/data
cmp -s "$T/source/aoc/1/data" "$current/aoc/1/data" || { echo "不通 --consume 播追加内容字节不对" >&2; exit 1; }
W=$(S2A_CONSUME=1 root_begin fixture consume-aoc-clone) || { echo "不通 --consume 带追加内容开工失败（安全阀拦下？）" >&2; exit 1; }
S2A_CONSUME=1 root_commit fixture consume-aoc-clone
current=$(root_cur fixture)
cmp -s "$T/source/aoc/1/data" "$current/aoc/1/data" || { echo "不通 --consume 开工 / 提交后追加内容字节变了" >&2; exit 1; }
if [ "$(uname -s)" != Darwin ]; then
  [ "$(readlink "$current/aoc/1/data")" = "$want" ] || { echo "不通 Linux：追加内容该是指向 $want 的软链（实际 $(ls -l "$current/aoc/1/data")）" >&2; exit 1; }
fi
echo "seed_aoc_consume: 追加内容 $([ -L "$current/aoc/1/data" ] && echo 软链到解包那份 || echo 'macOS 克隆成真文件')；开工 / 提交过安全阀、字节不变（$(uname -s)）"

echo 'Seed default layout, explicit DLC cloning, stage replacement, retention and packaging passed'
