#!/usr/bin/env python3
"""社区补丁统一包（不是 tools/patch_bundle.py：那个是启动器随发版带的我方真机验过补丁）（11-13 维护者：补丁由我们的下载站分发、长期跟踪上游，上线后 README 显眼处致谢与来源说明）。
我方这边跑：读上游镜像（同 tools/patch_index.py：本地浅克隆，路径按上游真实大小写），压缩包在这里解开，按游戏整理成统一包，写到输出目录，
由 private-tools 的发布脚本传 dl.s2arm.com/patches/v2/。玩家出包时 pack/jobs/patches.py 只向下载站要这一款的包（不再逐个上游下载、不再在玩家机器上解 rar）。

用法：patch_pack.py <上游镜像目录> <输出目录> [<管线种子目录>]
  管线种子目录（可选，我方真跑产出）：<目录>/<程序号>/*.tsv，每份是真跑记下的 pso_user.tsv（S / R / C 行，R 行 = pso_skey 十六进制，布局 graphics/tools/direct/pso_layout.json）。
    进这款的 g/<程序号> 包，条目 kind = cat = pso；玩家出包时 pack/jobs/patches.py 交管线种子阶段当来源，首局加载页后台预建这些管线（多等一下换游戏内不卡）。
    不按构建号分：别的版本的行出包时按本包直连库的键滤掉（graphics/tools/direct/pso_seed.py），不会编错。
输出（同输入同输出：gzip 不带时间、行按固定顺序，内容没变的包字节不变，发布脚本只传变了的）：
  g/<程序号>.json.gz   这款的全部条目（路径或包内路径写了程序号的）
  b/<构建号前16位>.json.gz   没写程序号、只能按主程序构建号认的条目（pchtxt 的 @nsobid / ips 文件名 / 金手指文件名）
  g/<程序号>.pso.tsv.gz  这款全部管线种子原文按包里先后拼接（各份「# source:」首行保留），单个 gzip 流；手机 / 电脑逐行流式读（11-29）
  index.json            {schema, generated, upstreams: {库: 提交号}, bundles: {"g/<程序号>" | "b/<构建号>": {sha256, size, items},
                          "g/<程序号>.pso": {sha256, size, items, file: "g/<程序号>.pso.tsv.gz"}}}（带 file 的项按 file 取，其余 <键>.json.gz）
  snapshot.tar          以上全部（随启动器安装的本地补丁库，stage_snapshot 放进启动器资源 CommunityPatches/patches-v2.tar）
包：{schema: 2, key, items: [条目]}；条目：
  id（内容 sha256 前 16 位，同 pack/cpatch.py 编号口径）、kind（pchtxt | ips | fpsl | cheat | pso）、cat（fps | widescreen | gfx | cheat | pso）、
  name（文件名：ips / FPSLocker / 金手指靠文件名认构建号，原样保留；pchtxt 取原文件名）、bids、gids、target_fps、aspect、
  dir（只画面类有：load 降负载 / quality 提画质，tools/patch_index.py gfx_dir；认不出不写）、source {repo, commit, path, member}（上游原处，致谢与追溯用；金手指汇总库的 member 是构建号）、license、author、sha256（内容）、data（内容 base64，字节与上游原文件一致，不转格式：
  编号按内容算，转了格式编号就变，玩家已开的选择与验证记录会对不上）。"""
import base64
import gzip
import hashlib
import io
import json
import os
import subprocess
import sys
import time
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import patch_index   # noqa: E402  扫描、分类、去重、路径大小写同一份


def content(mirror, row):
    """条目的字节：散文件读镜像（路径按本地：镜像在不分大小写的盘上，上游大小写只用于来源记录），包内的再解一次"""
    if '_data' in row:
        return row['_data']
    if '_file' in row:   # 管线种子：扫描时只记路径，打包到它那一包时才读（12-11 逐包流式）
        return open(row['_file'], 'rb').read()
    local = os.path.join(mirror, row['repo'].replace('/', '__', 1), row['_local'])
    if not row.get('member'):
        return open(local, 'rb').read()
    if local.lower().endswith('.zip'):
        with zipfile.ZipFile(local) as z:
            return z.read(row['member'])
    return subprocess.run(['bsdtar', '-xOf', local, row['member']], capture_output=True, check=True, timeout=60).stdout


def item(row, data):
    return dict(id=row['sha256'][:16], kind=row['kind'], cat=row['cat'], name=os.path.basename(row.get('member') or row['path']),
                bids=row['bids'], gids=row['gids'], target_fps=row['target_fps'], aspect=row['aspect'],
                source=dict(repo=row['repo'], commit=row['commit'], path=row['path'], member=row.get('member', '')),
                license=row['license'], author=row.get('author', ''), sha256=row['sha256'], data=base64.b64encode(data).decode(),
                **({'dir': row['dir']} if row.get('dir') else {}),   # 画面类方向（load / quality，patch_index.gfx_dir；认不出不写，旧包同样没有）
                **({'adjusted': row['adjusted']} if row.get('adjusted') else {}))   # 发布前改过渲染分辨率（patch_index.res_fix）：原尺寸 / 新尺寸 / 上游原文 sha256，追溯用；客户端不读


def gz_bytes(raw):
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode='wb', mtime=0, compresslevel=9) as f:
        f.write(raw)
    return buf.getvalue()


def gz(obj):
    return gz_bytes(json.dumps(obj, ensure_ascii=False, sort_keys=True, separators=(',', ':')).encode())


def bundle_file(k, v):
    """在册包的文件名（相对输出目录 / 下载站 patches/v2/）：带 file 的按它（g/<号>.pso → g/<号>.pso.tsv.gz），其余 <键>.json.gz"""
    return v.get('file') or k + '.json.gz'


def pso_text(items):
    """这款全部 pso 条目的原文按包里的先后直接拼接（11-29：手机逐行流式入表，不再整份解 JSON——0400486024DEC000 一款解开 119 MB、
    峰值 432 MB）。每份原文前面保留它自己的「# source: …」首行（致谢与追溯；我方种子本来没有就不加）；不以换行结尾的补一个，免得两份粘成一行"""
    out = bytearray()
    for i in items:
        if i['kind'] == 'pso':
            d = base64.b64decode(i['data'])
            out += d if not d or d.endswith(b'\n') else d + b'\n'
    return bytes(out)


def seed_source(data):
    """种子文件首行「# source: repo=<库> commit=<提交> license=<许可> author=<作者> path=<上游路径>」→ 字典；没有这行 → {}（我方种子）"""
    first = data.split(b'\n', 1)[0].decode('utf-8', 'replace').strip()
    if not first.startswith('# source:'):
        return {}
    return dict(kv.split('=', 1) for kv in first[len('# source:'):].split() if '=' in kv)


def seed_rows(seeds):
    """管线种子（<目录>/<程序号>/*.tsv）→ 与上游条目同形的行（_data 带内容）；程序号按 16 位十六进制认，别的目录 / 非 .tsv 不收"""
    rows = []
    for g in sorted(os.listdir(seeds)) if seeds else []:
        d = os.path.join(seeds, g)
        if not (os.path.isdir(d) and len(g) == 16 and all(ch in '0123456789abcdefABCDEF' for ch in g)):
            continue
        for f in sorted(os.listdir(d)):
            if f.endswith('.tsv') and os.path.isfile(os.path.join(d, f)):
                fp = os.path.join(d, f); data = open(fp, 'rb').read()
                src = seed_source(data)   # 外部公开清单（tools/ext_pso_collect.py 写的 ext_*.tsv）首行带来源：致谢与追溯用；我方真跑 / 众包种子没有这行
                rows.append(dict(_file=fp, sha256=hashlib.sha256(data).hexdigest(), kind='pso', cat='pso', path=src.get('path') or f'{g.upper()}/{f}', bids=[], gids=[g.upper()],
                                 target_fps='', aspect='', repo=src.get('repo', 'S2Arm/pso-seeds'), commit=src.get('commit', ''), license=src.get('license', ''),
                                 author=src.get('author', 'S2Arm')))
    return rows


INPUTS = 'inputs.json'   # 上一轮每包的输入指纹与成品（只在整理机的输出目录里，不进快照、不发布）


def group_key(rows):
    """一包的输入指纹：各条目的元数据 + 内容 sha256 + 本脚本自身。不含上游提交号——上游动了别的文件，这一包内容没变就沿用旧包，
    包里记的提交仍是当时取到这份内容的那个（原先上游每提交一次，内容没变的一千多款也整包重压、重传，玩家跟着重下）"""
    metas = sorted(json.dumps({k: v for k, v in r.items() if not k.startswith('_') and k != 'commit'}, ensure_ascii=False, sort_keys=True) for r in rows)
    with open(os.path.abspath(__file__), 'rb') as f:
        h = hashlib.sha256(f.read())
    for m in metas:
        h.update(b'\0' + m.encode())
    return h.hexdigest()


def kept(out, old, key):
    """上一轮同一份输入出的包还在、字节没坏 → 它在清单里的几条；否则 None（照常重出）"""
    if not old or old.get('in') != key:
        return None
    try:
        for k, v in old['out'].items():
            with open(os.path.join(out, bundle_file(k, v)), 'rb') as f:
                if hashlib.sha256(f.read()).hexdigest() != v['sha256']:
                    return None
    except (OSError, KeyError):
        return None
    return old['out']


def build(mirror, out, seeds=None):
    rows, _alt = patch_index.nxn_alternates(patch_index.dedupe(patch_index.scan(mirror, keep_local=True, cheat_libs=True)))   # nxnative 备选不发布
    rows += seed_rows(seeds)
    # 逐包流式（12-11）：先只按元数据分组（行号），每包写出前才读它那几条内容、写完即放。原先整库内容（含每天在长的我方真跑种子）
    #   先全读进内存、每个键各挂一份 base64，峰值随库线性涨：12-09 起 3.2–3.7 GB、12-11 4.6 GB，次次被重活锁内存看守杀掉。
    #   现在峰值只到最大的一包；输出逐字节不变。没有键的条目不再读（原先读了只为计入「取不出 / 内容不符」）
    groups, upstreams, bad_rows = {}, {}, set()
    for i, r in enumerate(rows):
        if r['kind'] != 'pso' or r['repo'] != 'S2Arm/pso-seeds':   # 我方种子不算上游；外部公开清单（ext_*.tsv）算，清单里列它的库与提交
            upstreams[r['repo']] = r['commit']
        keys = [f'g/{g}' for g in r['gids']] or sorted({f'b/{b[:16].upper()}' for b in r['bids'] if len(b) >= 16})
        for k in keys:
            groups.setdefault(k, []).append(i)
    os.makedirs(os.path.join(out, 'g'), exist_ok=True); os.makedirs(os.path.join(out, 'b'), exist_ok=True)
    try:
        with open(os.path.join(out, INPUTS), encoding='utf-8') as f:
            last = json.load(f)
    except (OSError, ValueError):
        last = {}
    bundles, inputs, reused = {}, {}, 0
    for k, idx in sorted(groups.items()):
        key = group_key([rows[i] for i in idx]); same = kept(out, last.get(k), key)
        if same is not None:
            bundles.update(same); inputs[k] = last[k]; reused += 1
            continue
        items = []
        for i in idx:
            if i in bad_rows:
                continue
            try:
                data = content(mirror, rows[i])
            except (OSError, KeyError, zipfile.BadZipFile, subprocess.SubprocessError):
                bad_rows.add(i); continue
            if hashlib.sha256(data).hexdigest() != rows[i]['sha256']:
                bad_rows.add(i); continue
            items.append(item(rows[i], data)); del data
        if not items:   # 这一包的条目全取不出：原先根本不成包
            continue
        items.sort(key=lambda i: (i['cat'], i['source']['repo'], i['source']['path'], i['source']['member'], i['id']))
        blob = gz(dict(schema=2, key=k, items=items))
        p = os.path.join(out, k + '.json.gz')
        if not (os.path.isfile(p) and open(p, 'rb').read() == blob):
            with open(p + '.tmp', 'wb') as f:
                f.write(blob)
            os.replace(p + '.tmp', p)
        bundles[k] = dict(sha256=hashlib.sha256(blob).hexdigest(), size=len(blob), items=len(items))
        # 管线种子单独一份 g/<号>.pso.tsv.gz（单个 gzip 流，内容 = pso_text）：index 登记成 "g/<号>.pso"，带 file；新客户端从这份逐行取，
        #   不再读 JSON 里的 pso 条目。JSON 里的 pso 条目先照留（老客户端还在读），新客户端普及后再删
        txt = pso_text(items) if k.startswith('g/') else b''
        if txt:
            pk = k + '.pso'; pv = dict(file=pk + '.tsv.gz', items=sum(i['kind'] == 'pso' for i in items)); pblob = gz_bytes(txt)
            pp = os.path.join(out, pv['file'])
            if not (os.path.isfile(pp) and open(pp, 'rb').read() == pblob):
                with open(pp + '.tmp', 'wb') as f:
                    f.write(pblob)
                os.replace(pp + '.tmp', pp)
            bundles[pk] = dict(pv, sha256=hashlib.sha256(pblob).hexdigest(), size=len(pblob))
        if not bad_rows.intersection(idx):   # 有条目这轮没取到的不记：下一轮照常重出
            inputs[k] = {'in': key, 'out': {n: bundles[n] for n in (k, k + '.pso') if n in bundles}}
        del items, blob, txt
    bad = len(bad_rows)
    for sub in ('g', 'b'):   # 上游删掉的款：本地也删（发布脚本按 index.json 只认在册的）
        for f in os.listdir(os.path.join(out, sub)):
            if (f.endswith('.json.gz') and f'{sub}/{f[:-8]}' not in bundles) or (f.endswith('.pso.tsv.gz') and f'{sub}/{f[:-7]}' not in bundles):
                os.remove(os.path.join(out, sub, f))
    index = dict(schema=2, generated=int(time.time()), upstreams=dict(sorted(upstreams.items())), bundles=bundles)
    try:   # 内容没变（包与上游提交都一样）沿用上次的生成时间：清单与快照字节不变，发布脚本不重传
        old = json.load(open(os.path.join(out, 'index.json'), encoding='utf-8'))
        if old.get('bundles') == bundles and old.get('upstreams') == index['upstreams']:
            index['generated'] = old.get('generated', index['generated'])
    except (OSError, ValueError):
        pass
    with open(os.path.join(out, 'index.json.tmp'), 'w', encoding='utf-8') as f:
        json.dump(index, f, ensure_ascii=False, sort_keys=True, indent=0)
    os.replace(os.path.join(out, 'index.json.tmp'), os.path.join(out, 'index.json'))
    with open(os.path.join(out, INPUTS + '.tmp'), 'w', encoding='utf-8') as f:
        json.dump(inputs, f, ensure_ascii=False, sort_keys=True)
    os.replace(os.path.join(out, INPUTS + '.tmp'), os.path.join(out, INPUTS))
    print(f'补丁统一包：{len(bundles)} 个包（按游戏 {sum(k.startswith("g/") for k in bundles)}、按构建号 {sum(k.startswith("b/") for k in bundles)}）、'
          f'{sum(b["items"] for b in bundles.values())} 条、{sum(b["size"] for b in bundles.values()) / 1e6:.1f} MB、{len(upstreams)} 个上游；内容没变沿用 {reused} / {len(groups)} 组；取不出 / 内容不符 {bad} 条 → {out}', file=sys.stderr)
    return index


SNAPSHOT = 'snapshot.tar'   # 随启动器安装的完整快照（11-13 维护者：补丁库随启动器装在本地、云端兜底）：index.json + g/ + b/，不压缩的 tar（里面的包本身是 gz）


def snapshot(out):
    """<输出目录>/snapshot.tar：在册的全部包 + index.json，成员按名字排序、时间 / 属主清零，同输入同字节（发布脚本据此判要不要重传）"""
    import tarfile
    index = json.load(open(os.path.join(out, 'index.json'), encoding='utf-8'))
    names = ['index.json'] + [bundle_file(k, v) for k, v in sorted(index['bundles'].items())]
    tmp = os.path.join(out, SNAPSHOT + '.tmp')
    with tarfile.open(tmp, 'w', format=tarfile.USTAR_FORMAT) as t:
        for n in names:
            data = open(os.path.join(out, n), 'rb').read()
            ti = tarfile.TarInfo(n); ti.size = len(data); ti.mtime = 0; ti.mode = 0o644; ti.uid = ti.gid = 0; ti.uname = ti.gname = ''
            t.addfile(ti, io.BytesIO(data))
    os.replace(tmp, os.path.join(out, SNAPSHOT))
    return os.path.join(out, SNAPSHOT)


def check_snapshot(path):
    """快照自洽：每个在册包的 sha256 与快照里 index.json 记的一致 → (index, None)；不一致 / 读不了 → (None, 原因)"""
    import tarfile
    try:
        with tarfile.open(path) as t:
            index = json.load(t.extractfile('index.json'))
            for k, v in index.get('bundles', {}).items():
                if hashlib.sha256(t.extractfile(bundle_file(k, v)).read()).hexdigest() != v['sha256']:
                    return None, f'{k} 与清单不符'
        return index, None
    except (OSError, KeyError, ValueError, tarfile.TarError) as e:
        return None, f'{type(e).__name__}: {e}'


V3_BLOCK = 1 << 20   # v3 每块原文约 1 MB：整库 xz 约 13 MB（v2 tar 24.5 MB），取一款只解它那一块（实测约 16 ms）


def to_v3(v2_path, dest):
    """随启动器装的快照 v2 → v3（11-16 安装包瘦身）：各包 gunzip 成原文，按键名排序拼成约 1 MB 的块、每块 xz（标准库 lzma，读方不加依赖）。
    index.json 照 v2 的清单，每个包加 raw_sha256 / block / off / len，schema 改 3；sha256（gz 的，和云端清单比用）原样保留。
    成员名、时间、属主固定，同输入同字节。读方 pack/jobs/patches.py _snapshot。云端仍发 v2，只有随包的这份换格式"""
    import gzip, lzma, tarfile
    with tarfile.open(v2_path) as t:
        index = json.load(t.extractfile('index.json'))
        raw = {k: gzip.decompress(t.extractfile(bundle_file(k, index['bundles'][k])).read()) for k in sorted(index['bundles'])}
    blocks, cur, bundles = [], bytearray(), {}
    for k, data in raw.items():
        if cur and len(cur) + len(data) > V3_BLOCK:
            blocks.append(bytes(cur)); cur = bytearray()
        bundles[k] = dict(index['bundles'][k], raw_sha256=hashlib.sha256(data).hexdigest(), block=len(blocks), off=len(cur), len=len(data))
        cur += data
    if cur:
        blocks.append(bytes(cur))
    members = [('index.json', json.dumps(dict(index, schema=3, bundles=bundles), ensure_ascii=False, sort_keys=True).encode())]
    members += [(f'blk/{i:04d}.xz', lzma.compress(b, preset=9)) for i, b in enumerate(blocks)]
    with tarfile.open(dest + '.tmp', 'w', format=tarfile.USTAR_FORMAT) as t:
        for n, data in members:
            ti = tarfile.TarInfo(n); ti.size = len(data); ti.mtime = 0; ti.mode = 0o644; ti.uid = ti.gid = 0; ti.uname = ti.gname = ''
            t.addfile(ti, io.BytesIO(data))
    os.replace(dest + '.tmp', dest)
    return dest


def check_v3(path):
    """v3 自洽：每个包按 block / off / len 取出的原文 sha256 = raw_sha256 → (index, None)；否则 (None, 原因)"""
    import lzma, tarfile
    try:
        with tarfile.open(path) as t:
            index = json.load(t.extractfile('index.json'))
            blocks = {}
            for k, v in index['bundles'].items():
                if v['block'] not in blocks:
                    blocks[v['block']] = lzma.decompress(t.extractfile(f"blk/{v['block']:04d}.xz").read())
                if hashlib.sha256(blocks[v['block']][v['off']:v['off'] + v['len']]).hexdigest() != v['raw_sha256']:
                    return None, f'{k} 原文与清单不符'
        return index, None
    except (OSError, KeyError, ValueError, tarfile.TarError, lzma.LZMAError) as e:
        return None, f'{type(e).__name__}: {e}'


def stage_snapshot(dest_dir, url='https://dl.s2arm.com/patches/v2/' + SNAPSHOT):
    """启动器打包（launchers/macos/build_app.py、launchers/windows/bundle_win.py）：快照放进 <资源>/CommunityPatches/。
    来源 S2A_PATCH_SNAPSHOT（本机文件）> 下载站；核过自洽才放。取不到 / 不自洽 → 不放、回原因（出包时照样向下载站要，只是离线没有本地库）"""
    import urllib.request
    os.makedirs(dest_dir, exist_ok=True)
    dest = os.path.join(dest_dir, 'patches-v2.tar')
    src = os.environ.get('S2A_PATCH_SNAPSHOT')
    try:
        if src:
            data = open(src, 'rb').read()
        else:
            with urllib.request.urlopen(urllib.request.Request(url, headers={'User-Agent': 'S2Arm-build'}), timeout=60) as r:
                data = r.read()
    except OSError as e:
        return f'取不到快照（{type(e).__name__}）'
    with open(dest + '.tmp', 'wb') as f:
        f.write(data)
    index, why = check_snapshot(dest + '.tmp')
    if index is None:
        os.remove(dest + '.tmp'); return f'快照不自洽：{why}'
    # 随包放 v3（分块 xz，省约 11 MB）；转完自查一遍才放，v2 中间件不留
    v3 = to_v3(dest + '.tmp', os.path.join(dest_dir, 'patches-v3.tar'))
    os.remove(dest + '.tmp')
    index3, why = check_v3(v3)
    if index3 is None or set(index3['bundles']) != set(index['bundles']):
        os.remove(v3); return f'v3 快照不自洽：{why or "包数不一致"}'
    return None


if __name__ == '__main__':
    if len(sys.argv) not in (3, 4):
        print(__doc__, file=sys.stderr); sys.exit(2)
    build(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) == 4 else None)
    print(f'快照：{snapshot(sys.argv[2])}', file=sys.stderr)
