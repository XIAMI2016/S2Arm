#!/usr/bin/env python3
"""手机出包终态判读（12-10）：验收脚本判「这一单出完没有、成没成」只走这里，只认 App 写的终态文件 pack.state
（ios/onphone_verdict.h s2a_opp_state_json），不 grep pack.log 里给人看的文案。

用法（文件是从手机 Library/Application Support/S2Arm/onphone_pack/pack.state 拷下来的本地副本，拷不到就传不存在的路径）：
  起单前：python3 tools/onphone_pack_state.py id <文件>            → 打印旧单号（没有文件打印空行），退出 0
  等单中：python3 tools/onphone_pack_state.py check <文件> <旧单号>  → 退出码：
          0 = 本单出好了（ok）；1 = 本单失败或取消（fail / cancelled，打印原状态）；
          2 = 还没轮到本单或还在跑（没有文件、单号没换、running）；3 = 文件坏了（不是 JSON / 缺字段 / 状态不认得）
单号没换就当没开始：手机上留着的上一单终态不会被认成本单。"""
import json
import sys

TERMINAL = {'ok': 0, 'fail': 1, 'cancelled': 1}


def read(path):
    try:
        with open(path, encoding='utf-8') as f:
            return f.read()
    except OSError:
        return None


def parse(text):
    """→ (run_id, state) ；坏文件 → None"""
    try:
        d = json.loads(text)
    except ValueError:
        return None
    if not isinstance(d, dict) or not isinstance(d.get('run_id'), str) or not d['run_id'] or d.get('state') not in ('running', 'ok', 'fail', 'cancelled'):
        return None
    return d['run_id'], d['state']


def check(text, old_id):
    """→ (退出码, 说明)"""
    if text is None:
        return 2, '还没有终态文件'
    p = parse(text)
    if p is None:
        return 3, f'终态文件坏了：{text[:200]!r}'
    rid, st = p
    if rid == old_id:
        return 2, f'单号没换（{rid}，还是上一单）'
    if st == 'running':
        return 2, f'本单 {rid} 还在跑'
    return TERMINAL[st], f'本单 {rid}：{st}'


def main(argv):
    if len(argv) == 3 and argv[1] == 'id':
        t = read(argv[2]); p = parse(t) if t is not None else None
        print(p[0] if p else '')
        return 0
    if len(argv) == 4 and argv[1] == 'check':
        rc, why = check(read(argv[2]), argv[3])
        print(why)
        return rc
    print(__doc__, file=sys.stderr)
    return 64


if __name__ == '__main__':
    sys.exit(main(sys.argv))
