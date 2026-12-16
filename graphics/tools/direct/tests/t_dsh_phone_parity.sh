#!/bin/bash
# 门禁手动：要一款游戏的产物根（含 romfs/）和现编的 libs2a_nx_unpack.dylib，门禁机上没有游戏原件
# 判据 b（P2-b 手机出包）：同一份 extract、同一套参数，Mac 现有 dsh_batch 与「手机那条路」
#   （libs2a_nx_unpack.dylib 的 s2a_dsh_build_main + Mac 上的同族 D 路实现 s2a_metal_compile_impl）
# 各出一次直连库，比 keys.tsv、MSL 文本（*.metal）、反射（*_b.json）逐字节相同。库字节不比（设计页 §2：设备编译产物天然不同）。
# 用法：t_dsh_phone_parity.sh <工作目录（新建）> <产物根（含 romfs/）> <libs2a_nx_unpack.dylib> [程序号] [配置档目录]
#   环境：S2A_PYTHON 指定解释器；不指定程序号 / 配置档目录时按环境变量 DM_GAME / DM_GAMES_DIR 走。
set -euo pipefail
W=${1:?工作目录}; ROOT=${2:?产物根}; LIB=${3:?libs2a_nx_unpack.dylib}; GID=${4:-${DM_GAME:-}}; PROF=${5:-${DM_GAMES_DIR:-}}
R=$(cd "$(dirname "$0")/../../../.." && pwd)
PY=${S2A_PYTHON:-python3}
[ -f "$LIB" ] || { echo "[RED] 没有 ${LIB}（先 bash pack/onphone/build_native.sh <目录> nxunpack macos）" >&2; exit 2; }
mkdir -p "$W"
[ -x "$W/driver" ] || clang -fobjc-arc -O1 -I "$R/ios" \
    "$R/graphics/tools/direct/tests/t_dsh_phone_parity.m" "$R/ios/onphone_pack_shader.m" \
    -framework Metal -framework Foundation -lcompression -o "$W/driver"
[ -n "$GID" ] && export DM_GAME=$GID
if [ -n "$PROF" ]; then export DM_GAMES_DIR=$PROF DM_GAMES_FIRST=1; fi
export S2A_DIRECT_TARGETS=ios S2A_DIRECT_KEEP=1 S2A_REPO=$R

# ① 参考：Mac 现有 dsh_batch（direct_lib.py 自己按需编；逐键产物经 S2A_DIRECT_KEEP=1 导到 $C/keep/mac）
echo "== 参考跑：dsh_batch" >&2
env S2A_DIRECT_CACHE="$W/cache-ref" "$PY" "$R/graphics/tools/direct/direct_lib.py" "$ROOT" "$W/out-ref" > "$W/ref.log" 2>&1 \
    || { echo "[RED] 参考跑失败，见 $W/ref.log" >&2; tail -20 "$W/ref.log" >&2; exit 1; }

# ② 我们的：DSH_BATCH_CMD 指向驱动（翻译器指纹照 dsh_batch.py 的同一算法给，两跑共用同一份缓存键）
FP=$("$PY" -c "import sys; sys.path.insert(0,'$R/translator'); import dsh_batch; print(dsh_batch.get()[1])")
echo "== 对拍跑：s2a_dsh_build_main（xd fp ${FP}）" >&2
env S2A_DIRECT_CACHE="$W/cache-ours" DSH_BATCH_CMD="[\"$W/driver\"]" DSH_BATCH_FP="$FP" \
    S2A_DSH_LIB="$LIB" S2A_DSH_LOG="$W/ours.log" S2A_DSH_ERR="$W/ours.err" \
    "$PY" "$R/graphics/tools/direct/direct_lib.py" "$ROOT" "$W/out-ours" > "$W/ours-run.log" 2>&1 \
    || { echo "[RED] 对拍跑失败，见 $W/ours-run.log / $W/ours.log" >&2; tail -20 "$W/ours-run.log" >&2; exit 1; }

# ③ 比：keys.tsv、*.metal、*_b.json 逐字节
"$PY" - "$W" <<'EOF'
import hashlib, os, sys
W = sys.argv[1]
def h(p):
    m = hashlib.sha256()
    with open(p, 'rb') as f:
        for c in iter(lambda: f.read(1 << 22), b''): m.update(c)
    return m.hexdigest()
def keep(run):
    d = os.path.join(W, run, 'keep', 'mac')
    return next((os.path.join(d, x) for x in sorted(os.listdir(d)) if x.startswith('b-')), None) if os.path.isdir(d) else None
rows, bad = [], 0
def cmp(name, a, b):
    global bad
    if a is None or b is None or not (os.path.isfile(a) and os.path.isfile(b)): rows.append((name, '缺文件', f'{a} / {b}')); bad += 1; return
    same = h(a) == h(b)
    rows.append((name, '逐字节相同' if same else '不同', f'{os.path.getsize(a)} 字节'))
    bad += 0 if same else 1
cmp('keys.tsv', os.path.join(W, 'out-ref', 'keys.tsv'), os.path.join(W, 'out-ours', 'keys.tsv'))
cmp('shader_map.tsv', os.path.join(W, 'out-ref', 'shader_map.tsv'), os.path.join(W, 'out-ours', 'shader_map.tsv'))
ka, kb = keep('cache-ref'), keep('cache-ours')
fa = sorted(os.listdir(ka)) if ka else []
fb = sorted(os.listdir(kb)) if kb else []
only_a, only_b = sorted(set(fa) - set(fb)), sorted(set(fb) - set(fa))
n = same_n = metal = same_metal = js = same_js = 0
for name in sorted(set(fa) & set(fb)):
    same = h(os.path.join(ka, name)) == h(os.path.join(kb, name)); n += 1; same_n += same
    if name.endswith('.metal'): metal += 1; same_metal += same
    if name.endswith('.json'): js += 1; same_js += same
    if not same: bad += 1; print('  不同：', name)
print(f'逐键产物（keep/mac）：参考 {len(fa)} 个、对拍 {len(fb)} 个，共有 {n}：逐个相同 {same_n}；只在参考 {len(only_a)}、只在对拍 {len(only_b)}')
print(f'  MSL 文本 {metal} 个：相同 {same_metal}；反射 json {js} 个：相同 {same_js}')
for x in only_a[:10]: print('  只在参考：', x)
for x in only_b[:10]: print('  只在对拍：', x)
for r in rows: print(f'  {r[0]}: {r[1]}（{r[2]}）')
print('PARITY', 'OK' if bad == 0 and n > 0 and len(only_a) == 0 and len(only_b) == 0 else 'FAIL')
sys.exit(0 if bad == 0 else 1)
EOF
