#!/usr/bin/env python3
"""兼容性清单：从 docs/名单_真机验证.tsv 生成 docs/兼容性清单.md（12-10：名单只列真机进到游玩画面的款，没证据不列）。
  compat_list.py            重写 docs/兼容性清单.md
  compat_list.py --check    生成结果和仓库里的 docs/兼容性清单.md 不一致 → 打差异、退出 1
对外只写程序号（公开仓口径，玩家在启动器游戏库里按程序号对得上）；帧率照实写，「-」= 那一局没记帧率。
登记判据（每个平台同一条）：那一局的末张截图是游玩画面 = 人物在场景里、有 HUD（血条 / 地图 / 计数）或操作提示；
  只到标题、读档菜单、开场过场、黑屏的不登记；局记录里只有「结果 done / 日志到达行」、没有截图可看的也不登记，等新局补。"""
import os, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = 'docs/名单_真机验证.tsv'
OUT = 'docs/兼容性清单.md'
HEAD = ['程序号', '平台', '机型', '系统', 'App版本', '日期', '帧率', '判据']
PLATFORMS = ['iPhone', '安卓', '鸿蒙', 'Mac']   # 列顺序；表里没出现的平台不出列

INTRO = """# 兼容性清单

这张表只列**我们在真机上亲手跑到游玩画面**的游戏：那一局的截图里是游玩画面（人物在场景里、有血条或操作提示），只到标题、读档菜单或开场过场的不算。没有列出的游戏不代表不能玩，只是我们还没在真机上跑到过；欢迎试了告诉我们。

- 按程序号列，游戏名在启动器的游戏库里对得上。
- 每格写：最近一次验证的日期、机型、App 版本、那一局的帧率（照实写：iPhone 是整局平均，鸿蒙是游玩段中位；「-」是那一局没记帧率）。能进游戏不等于流畅，帧率低的照样列出。
- 名单由 `tools/compat_list.py` 从 `docs/名单_真机验证.tsv` 生成。
"""


def rows(text):
    out, header = [], False
    for n, raw in enumerate(text.splitlines(), 1):
        if not raw.strip() or raw.startswith('#'):
            continue
        cells = raw.split('\t')
        if not header:
            if cells != HEAD:
                raise ValueError(f'{SRC}:{n}: 表头不对，应为 {HEAD}')
            header = True
            continue
        if len(cells) != len(HEAD):
            raise ValueError(f'{SRC}:{n}: 列数 {len(cells)}，应为 {len(HEAD)}')
        r = dict(zip(HEAD, cells))
        tid = r['程序号']
        if len(tid) != 16 or any(c not in '0123456789ABCDEF' for c in tid):
            raise ValueError(f'{SRC}:{n}: 程序号 {tid} 不是 16 位大写十六进制')
        if r['平台'] not in PLATFORMS:
            raise ValueError(f'{SRC}:{n}: 平台 {r["平台"]} 不在 {PLATFORMS}')
        if not r['判据'].startswith('截图：'):
            raise ValueError(f'{SRC}:{n}: 判据要写「截图：…」（只登记截图证实进到游玩画面的局）')
        out.append(r)
    if not header:
        raise ValueError(f'{SRC}: 没有表头')
    return out


def cell(r):
    dev = r['机型'] if r['系统'] in ('', '-') else f"{r['机型']}（{r['系统']}）"
    fps = r['帧率'] if r['帧率'] in ('', '-') else f"约 {r['帧率']} 帧"
    return f"能进游戏 · {r['日期']} · {dev} · {r['App版本']} · {fps or '-'}"


def render(text):
    rs = rows(text)
    best = {}
    for r in rs:   # 同款同平台留日期最近的一行
        k = (r['程序号'], r['平台'])
        if k not in best or r['日期'] > best[k]['日期']:
            best[k] = r
    plats = [p for p in PLATFORMS if any(k[1] == p for k in best)]
    tids = sorted({k[0] for k in best})
    count = '；'.join(f"{p} {sum(1 for k in best if k[1] == p)} 款" for p in plats)
    lines = [INTRO, f"共 {len(tids)} 款（{count}）。\n", '| 程序号 | ' + ' | '.join(plats) + ' |', '|---|' + '---|' * len(plats)]
    for t in tids:
        lines.append(f'| {t} | ' + ' | '.join(cell(best[(t, p)]) if (t, p) in best else '—' for p in plats) + ' |')
    return '\n'.join(lines) + '\n'


def main(argv):
    src = open(os.path.join(ROOT, SRC), encoding='utf-8').read()
    md = render(src)
    path = os.path.join(ROOT, OUT)
    if argv[1:] == ['--check']:
        cur = open(path, encoding='utf-8').read() if os.path.exists(path) else ''
        if cur != md:
            print(f'【红】{OUT} 和 {SRC} 生成的不一致：跑 python3 tools/compat_list.py 重写')
            return 1
        return 0
    if argv[1:]:
        print(__doc__)
        return 2
    open(path + '.tmp', 'w', encoding='utf-8').write(md)
    os.replace(path + '.tmp', path)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
