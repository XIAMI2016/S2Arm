#!/usr/bin/env python3
# 门禁覆盖：graphics/tools/direct/cs_pipelines.py graphics/tools/direct/base_pipelines.py graphics/tools/spirv_msl.py
# Windows 出包机：产物目录名带空格 / 中文 / 全角字符时，随包管线照样编得出（12-13 游戏名带空格，5474 对基础管线一对没编成）。
#   真的 metal-tt.exe / metal.exe / metallib.exe 是外壳：把参数用空格拼成一行再拆开、非 ASCII 字符变「?」。metal-tt 起的 applegpu-nt.exe 另打不开非 ASCII 的 TEMP。这里在本机把 WIN 打开，用照这个脾气写的假工具跑两支工具的 main()。
# 期望手写：四种目录名，基础管线 2 / 2 对 + 预热对、计算管线 1 / 1 支，退 0；负对照：参数不改相对路径（win_args 换成原样返回），带空格 / 中文 / 全角的三种一对不出，纯英文的照出
import contextlib, hashlib, io, json, os, struct, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cs_pipelines as cs, base_pipelines as bp

FAKE = '''#!%s
import json, os, sys
a = "".join(c if ord(c) < 128 else "?" for c in " ".join(sys.argv[1:])).split(" ")
out = a[a.index("-o") + 1] if "-o" in a else None
src = [x for x in a if x != out and x.endswith((".metal", ".air", ".mtl4-json", ".mtlp-json"))]
if "metal-tt" in sys.argv[0] and "-version" not in a and not os.environ["TEMP"].isascii(): print("applegpu-nt.exe command failed"); sys.exit(1)
if "-version" in a: print("fake 1"); sys.exit(0)
if not src: print("no input files"); sys.exit(1)
for s in src:
    b = open(s, "rb").read()
    if s.endswith("-json"):
        L = json.loads(b)["libraries"]
        for x in (L["paths"] if isinstance(L, dict) else L): open(x["path"], "rb").close()
open(out, "wb").write(b"made")
''' % sys.executable

def tag(t, v): return t + struct.pack('<H', len(v)) + v

def metallib(name):
    """一个函数的 metallib（排布同 t_single_fn_lib.py），不声明函数常量"""
    mod = hashlib.sha256(name.encode()).digest() * 3; pub = struct.pack('<I', 4) + b'ENDT'; prv = struct.pack('<I', 4) + b'ENDT'
    e = (tag(b'NAME', name.encode() + b'\0') + tag(b'HASH', hashlib.sha256(mod).digest()) + tag(b'MDSZ', struct.pack('<Q', len(mod))) + tag(b'OFFT', bytes(24)) + b'ENDT')
    fl = struct.pack('<II', 1, 4 + len(e)) + e; o1 = 88 + len(fl); o2 = o1 + len(pub); o3 = o2 + len(prv)
    return b'MTLB' + bytes(12) + struct.pack('<Q', o3 + len(mod)) + struct.pack('<8Q', 88, len(fl), o1, len(pub), o2, len(prv), o3, len(mod)) + fl + pub + prv + mod

def library(d):
    """2 支顶点（带拉取库）× 1 支片元 + 1 支计算的直连库"""
    recs = {}
    for k in (1, 2): recs[k, 1] = json.dumps({'entry': 'main0', 'pull': {'slot': 16, 'entry': 'main0'}}).encode(); recs[k, 55] = metallib('main0')
    recs[3, 1] = json.dumps({'entry': 'ps'}).encode(); recs[3, 0] = metallib('ps')
    recs[4, 1] = json.dumps({'entry': 'cs'}).encode(); recs[4, 0] = metallib('cs')
    blob = b''; idx = b''
    for (k, kind), v in sorted(recs.items()): idx += struct.pack('<QBBHIQ', k, kind, 0, 0, len(v), len(blob)); blob += v
    b = d / 'b-000000000001'; b.mkdir(parents=True)
    (b / 'lib.idx').write_bytes(struct.pack('<8sIII', b'S2ALIB\0\0', 1, len(recs), 1) + bytes(28) + struct.pack('<QQ', len(blob), 0) + idx); (b / 'lib.000.pak').write_bytes(blob)
    (d / 'shader_pairs.tsv').write_text(f'{1:016x}\t{3:016x}\n{2:016x}\t{3:016x}\n'); (d / 'shader_map.tsv').write_text(f'x\t0\tcompute\t{4:016x}\tx\n')

def run(mod, direct, out, *extra):
    sys.argv = ['x', str(direct), str(out), '--plat', 'ios', '--os', '26', '--arch', 'applegpu_g18p', '-j', '2', *extra]
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()): rc = mod.main()
    return rc, len(list(out.glob('p*.mtl4archive'))), len(list(out.glob('c*.metalarchive'))), (out / 's2a_warm.mtl4archive').is_file()

bad = 0
def ck(name, ok):
    global bad; bad += not ok; print(('✓ ' if ok else '✗ ') + name)

real = cs.win_args
with tempfile.TemporaryDirectory() as t:
    t = Path(os.path.realpath(t)); tools = t / 'bin'; tools.mkdir()
    for n in ('metal', 'metallib', 'metal-tt'): (tools / f'{n}.exe').write_text(FAKE); (tools / f'{n}.exe').chmod(0o755)
    os.environ['S2A_METAL_BIN'] = str(tools); cs.WIN = bp.WIN = True; bp.lzfse_here = lambda: False
    for i, name in enumerate(('plain', 'Two Words', '中文名', 'ＡＢ　全角')):
        d = t / name / 'direct'; library(d)
        for fix in (True, False):
            cs.win_args = bp.win_args = real if fix else (lambda a, w: [str(x) for x in a]); out = t / name / f'out{fix}'
            tmp = t / name / 'tmp'; tmp.mkdir(exist_ok=True); os.environ.update(TEMP=str(tmp), TMP=str(tmp), TMPDIR=str(tmp), ProgramData=str(tools)); tempfile.tempdir = None   # 出包时临时目录跟产物目录走
            if not fix: print('【负对照开始】', flush=True)   # 故意走坏路径的输出不进门禁红步摘要（tools/test_wired_lint.py）
            b, c = run(bp, d, out / 'b'), run(cs, d, out / 'c'); works = fix or i == 0
            ck(f'{"①" if fix else "② 负对照（参数不改）"} 目录「{name}」：基础管线 rc={b[0]} {b[1]} / 2 对、预热对 {b[3]}，计算管线 rc={c[0]} {c[2]} / 1 支',
               (b, c) == (((0, 2, 0, True), (0, 0, 1, False)) if works else ((3, 0, 0, False), (3, 0, 0, False))))
            if not fix: print('【负对照结束】', flush=True)
    tmp = t / '中文名' / 'tmp'; os.environ.update(TEMP=str(tmp), TMP=str(tmp), TMPDIR=str(tmp)); tempfile.tempdir = None; cs.win_args = bp.win_args = real
    for m in (cs, bp): m.tt_env = lambda *a: dict(os.environ)
    print('【负对照开始】', flush=True)
    b, c = run(bp, t / '中文名/direct', t / '中文名/o3'), run(cs, t / '中文名/direct', t / '中文名/o4')
    ck(f'③ 负对照（临时目录不换成英文的）：目录「中文名」基础管线 {b[1]} / 2 对、计算管线 {c[2]} / 1 支（期望都是 0）', (b[0], b[1], c[0], c[2]) == (3, 0, 3, 0))
    print('【负对照结束】', flush=True)
print(f't_pipelines_winpath：{bad} 项失败'); sys.exit(1 if bad else 0)
