#!/bin/bash
# 门禁覆盖：tools/patch_index.py tools/patch_pack.py
# 补丁库生成端金手指文件头核对（tools/patch_index.py cheat_declared / scan，约 1 秒）：bash tests/patch_cheat_header_test.sh
# 假镜像：一个玩家分享式的库，同一款同一构建号下手写 5 份金手指。期望按规则手写：
#   标题 / TID / BID 分行写、第 3 行 BID 是别的构建号 → 不收（D-EPVQ）；分行写的 TID 是别的游戏 → 不收；
#   首行写对的 BID、没有文件头、代码之后的条目名里写了别的 BID → 照收。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
S2A_PATCH_INDEX_NO_GH=1 python3 - "$H" "$T" <<'PY'
import contextlib, io, os, sys
H, T = sys.argv[1], sys.argv[2]
sys.path.insert(0, H + '/tools')
import patch_index as P
bad = 0
def ck(name, got, want):
    global bad
    ok = got == want; bad |= not ok; print(('通 ' if ok else '不通 ') + f'{name}：期望 {want}，实得 {got}')
G, B = '010013C00E930000', 'CEF8A524ED1F33D8'
M = T + '/mirror'; R = M + '/s2arm__player-cheats'
files = {
    'split_wrong_bid': f'[X 1.0.28324]\n[TID: {G}]\n[BID: DC3E4B892043EF23]\n\n{{Master}}\n04000000 0232039C B940A909\n',
    'split_wrong_tid': f'[X]\n[TID: 0100AAAA00000000]\n[BID: {B}]\n{{Master}}\n04000000 00000010 00000001\n',
    'one_line_right':  f'[Breeze X TID: {G} BID: {B}]\n{{主代码}}\n04000000 00000010 00000001\n',
    'no_header':       '[A]\n04000000 00000010 00000001\n',
    'name_after_code': f'[X]\n[BID: {B}]\n{{M}}\n04000000 00000010 00000001\n[A BID: 0000000000000000]\n04000000 00000014 00000001\n',
}
for k, t in files.items():
    os.makedirs(f'{R}/{G}/{k}/cheats'); open(f'{R}/{G}/{k}/cheats/{B}.txt', 'w', encoding='utf-8').write(t)
open(M + '/SOURCES.tsv', 'w').write('来源\tURL\t提交号\ns2arm__player-cheats\tu\t' + 'c' * 40 + '\n')
err = io.StringIO()
with contextlib.redirect_stderr(err):
    rows = P.scan(M, keep_local=True, cheat_libs=True)
ck('① 收进的金手指', sorted(r['path'].split('/')[1] for r in rows if r['kind'] == 'cheat'), ['name_after_code', 'no_header', 'one_line_right'])
ck('② 不收的两份与声明', sorted((p.split('/')[1], d.get('BID'), d.get('TID')) for _, p, _, d in P.WRONG_CHEATS),
   [('split_wrong_bid', 'DC3E4B892043EF23', G), ('split_wrong_tid', B, '0100AAAA00000000')])
ck('③ 报一行数', '与挂的不符、不收：2 份' in err.getvalue(), True)
ck('④ 第 3 行的 BID 也认', P.cheat_declared(files['split_wrong_bid'].encode()), {'TID': G, 'BID': 'DC3E4B892043EF23'})
ck('⑤ 代码之后的方括号行是条目名、不算文件头', P.cheat_declared(files['name_after_code'].encode()), {'BID': B})
sys.exit(1 if bad else 0)
PY
