#!/usr/bin/env python3
"""手机上预编着色器探针（实验，ios/metal_precomp_probe.m）的输入准备：从直连库出库缓存的内容寻址仓里抽真实游戏的 MSL 与逐键元数据，出推送件。
用法：python3 pack/onphone/metal_precomp_prep.py <直连缓存 store/dshb 目录> <shader_pairs.tsv> <输出目录>
输出：<输出>/msl/<键>.metal（各键 _b.metal 原文）+ <输出>/manifest.tsv，一行一条管线：
  R<TAB>顶点键<TAB>片元键<TAB>顶点输入（loc:格式,…）<TAB>颜色输出（idx:f|u|i,…）<TAB>深度输出 0/1<TAB>顶点缓冲槽
  C<TAB>计算键
仓条目格式（graphics/tools/direct/dsh/batch/Store.cs）："DSZ1" + zlib；解开后 "DSE1" + u32 项数 + 项数 ×（u32 名长、名、u32 值长、值），只取含 _b.metal 的条目。
"""
import glob, json, os, re, struct, sys, zlib

FMT = {'float': 'f1', 'float2': 'f2', 'float3': 'f3', 'float4': 'f4', 'uint': 'u1', 'uint2': 'u2', 'uint3': 'u3', 'uint4': 'u4',
       'int': 'i1', 'int2': 'i2', 'int3': 'i3', 'int4': 'i4'}


def entries(store):
    for f in sorted(glob.glob(glob.escape(store) + '/*/*')):
        b = open(f, 'rb').read()
        if b[:4] != b'DSZ1': continue
        d = zlib.decompress(b[4:])
        if d[:4] != b'DSE1': continue
        n, p, kv = struct.unpack_from('<I', d, 4)[0], 8, {}
        for _ in range(n):
            l = struct.unpack_from('<I', d, p)[0]; p += 4; k = d[p:p + l].decode(); p += l
            l = struct.unpack_from('<I', d, p)[0]; p += 4; kv[k] = d[p:p + l]; p += l
        if '_b.metal' in kv and '_b.json' in kv: yield json.loads(kv['_b.json']), kv['_b.metal']


def colors(src):   # 片元 main0_out 里 [[color(n)]] 各槽：有 float 变体就按 float（函数常量缺省选 float），否则 uint / int
    m = re.search(r'struct main0_out\s*\{(.*?)\};', src, re.S)
    slots = {}
    for t, n in re.findall(r'\b(float|half|uint|int|ushort|short)\d?\s+\w+\s*\[\[color\((\d+)\)', m.group(1) if m else ''):
        slots.setdefault(int(n), set()).add({'float': 'f', 'half': 'f', 'uint': 'u', 'ushort': 'u', 'int': 'i', 'short': 'i'}[t])
    return ','.join(f'{n}:{"f" if "f" in s else sorted(s)[0]}' for n, s in sorted(slots.items()))


def main():
    store, pairs, out = sys.argv[1:4]
    os.makedirs(out + '/msl', exist_ok=True)
    meta = {}
    for j, src in entries(store):
        key = j['key'][:-2] if j['key'].endswith('_b') else j['key']
        open(f'{out}/msl/{key}.metal', 'wb').write(src)
        meta[key] = (j, src.decode('utf-8', 'replace'))
    rows = []
    for line in open(pairs):
        p = line.split()
        if len(p) < 2 or p[0] not in meta or p[1] not in meta: continue
        (vj, vs), (fj, fs) = meta[p[0]], meta[p[1]]
        vin = ','.join(f'{v["location"]}:{FMT[v["msl_type"]]}' for v in vj.get('vertex_inputs') or [])
        used = {int(x) for x in re.findall(r'\[\[buffer\((\d+)\)\]\]', vs)}
        slot = next(i for i in range(30, -1, -1) if i not in used)
        rows.append(f'R\t{p[0]}\t{p[1]}\t{vin}\t{colors(fs)}\t{1 if "[[depth(" in fs else 0}\t{slot}')
    rows += [f'C\t{k}' for k, (j, _) in sorted(meta.items()) if j.get('stage') == 'cs']
    open(out + '/manifest.tsv', 'w').write('\n'.join(rows) + '\n')
    print(f'MSL {len(meta)} 份；管线：渲染 {sum(r[0] == "R" for r in rows)}、计算 {sum(r[0] == "C" for r in rows)}')


if __name__ == '__main__':
    main()
