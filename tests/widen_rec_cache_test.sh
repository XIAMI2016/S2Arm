#!/bin/bash
# 宽屏门禁录像缓存复用刷新时间（tests/visual/widen_gate.sh rec_get，12-11）：期望手写——
#   ① 缓存里已有同内容那份、文件时间是 3 小时前 → rec_get 复用（不重解）、软链指向它、文件时间刷新到 1 分钟内
#   ② 缓存里没有 → 解压进缓存、本局那份与缓存同一份数据（硬链接）
#   ③ 建好后缓存条目被清理删掉 → 本局那份照样能读（硬链接，不是软链；12-11：只刷新时间仍有「刚建链就被删」的竞态）
# 反证：去掉 rec_get 里的 touch → ① 的文件时间仍是 3 小时前；改回软链 → ③ 读不到
set -u
H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
command -v zstd > /dev/null || { echo "🟡 本机没有 zstd：环境未就绪（门禁机都有）"; exit 75; }
eval "$(sed -n '/^rec_get() {/,/^}/p' "${WRC_SH:-$H/tests/visual/widen_gate.sh}")"
RECS=$T/recs; RECC=$T/cache; mkdir -p "$RECS/g1" "$RECC" "$T/rec"
printf 'REC-ONE' | zstd -q -o "$RECS/g1/gal.rec.zst"
z=$RECS/g1/gal.rec.zst; zh=$(shasum -a 256 "$z" | cut -c1-16); cf=$RECC/g1_gal.rec.$zh.rec
printf 'REC-ONE' > "$cf"; touch -t "$(date -v-3H +%Y%m%d%H%M.%S 2> /dev/null || date -d '-3 hours' +%Y%m%d%H%M.%S)" "$cf"
rec_get g1 "$z"
ck "① 复用：本局那份就是缓存那份（同 inode）、内容对" '[ "$(stat -c %i "$T/rec/g1.rec" 2> /dev/null || stat -f %i "$T/rec/g1.rec")" = "$(stat -c %i "$cf" 2> /dev/null || stat -f %i "$cf")" ] && [ "$(cat "$T/rec/g1.rec")" = REC-ONE ]'
ck "① 复用刷新文件时间（1 分钟内）" '[ -n "$(find "$cf" -mmin -1)" ]'
printf 'REC-TWO' | zstd -q -o "$RECS/g1/two.rec.zst"
rec_get g2 "$RECS/g1/two.rec.zst"
ck "② 缓存没有：解压进缓存、本局那份不是软链" '[ "$(cat "$T/rec/g2.rec")" = REC-TWO ] && [ ! -L "$T/rec/g2.rec" ]'
rm -f "$cf"
ck "③ 缓存条目被删后本局那份照样能读" '[ "$(cat "$T/rec/g1.rec" 2> /dev/null)" = REC-ONE ]'
[ $bad = 0 ] && echo "widen_rec_cache 单测全过" || { echo "widen_rec_cache 单测有不通"; exit 1; }
