#!/usr/bin/env python3
"""单一 IMG v1（pack/img.py + services/romfs_index --std）单测：python3 tests/img_test.py。期望值来自夹具本身，不跑被测实现推：
  ① 头：魔数 / 格式号 1 / 游戏号大写 / 资源包号 / 文件长 = 实际长度
  ② 其余文件：按路径 O(1) 查得到、起点页对齐、字节与源文件相同；查不在的路径 → None；路径重复 → 报红
  ③ RomFS 段：按 Switch 标准 RomFS 公开格式独立解析（本文件 std_romfs，不用 LibHac）——文件集合与夹具目录相同、逐文件字节相同
  ④ write：游戏号取产物根 unpack.tsv；资源包号 = 清单里除着色器库 / 覆盖层以外各行的 SHA-256（测试里按定义独立算）；exefs / ctl / aoc 进其余文件段，
     romfs*、覆盖层、直连库、清单不进；RomFS 段来自产物根完整 romfs/（含被覆盖层替换的原文件）；有 programs/ → 进其余文件段（#1545）；is_img 认魔数
  ⑤ convert（出包交付）：资源包目录只剩 game.img + 着色器库 / 覆盖层 + 新清单；index.tsv 首行 game.img<TAB>文件长<TAB>资源包号、其余是原着色器库 / 覆盖层行；
     manifest v3（format img、imgFile、index_sha256 = 新 index.tsv 的 SHA-256）；着色器库那行变了资源包号不变；多程序合集照样转（programs/ 进 IMG）、目录不动
  ⑦ 写 IMG 报字节进度（S2A_PROGRESS）：末行已写 = 总数 = 夹具 RomFS 文件 + 其余原始资源字节和
  ⑥ 原件 + 预建偏移表（11-11 真机对比：产物根 romfs 是界面覆盖后版本、有覆盖层时起局重建目录表 138.6 ms）：RomFS 段 = 产物根 romfs，覆盖清单里的文件换回 seed.txt 数据目录的原版
     （数据目录里别的文件变过也不取它）；
     game.imgmap 按 romfs.s2aidx 顺序，被覆盖的记 -1、其余从 game.img 读回的字节等于文件本身；index.tsv 登记 romfs.s2aidx 与 game.imgmap；残留的 romfs.files/ 删掉；
     没有 seed.txt 但产物根叠过覆盖 → 报红
     （要 dotnet 编 services/romfs_index；没有 dotnet 时 ③ 跳过并打印原因，①② 照测）"""
import hashlib, json, os, shlex, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / 'pack'))
import img

bad = 0
def ck(ok, msg):
    global bad
    print(('通 ' if ok else '不通 ') + msg); bad += 0 if ok else 1


def std_romfs(path, base):
    """按公开格式读标准 RomFS → {相对路径: 字节}"""
    f = open(path, 'rb')
    def rd(off, n): f.seek(base + off); return f.read(n)
    hs, dho, dhs, dmo, dms, fho, fhs, fmo, fms, data = struct.unpack('<10Q', rd(0, 0x50))
    dmeta, fmeta, out = rd(dmo, dms), rd(fmo, fms), {}
    def walk(off, path):
        _, _, child, first, _, nl = struct.unpack_from('<6I', dmeta, off)
        name = dmeta[off + 24: off + 24 + nl].decode(); p = path + ('/' + name if name else '')
        fo = first
        while fo != 0xFFFFFFFF:
            _, sib, foff, size, _, fnl = struct.unpack_from('<IIQQII', fmeta, fo)
            out[(p + '/' + fmeta[fo + 32: fo + 32 + fnl].decode()).lstrip('/')] = rd(data + foff, size); fo = sib
        c = child
        while c != 0xFFFFFFFF: walk(c, p); c = struct.unpack_from('<6I', dmeta, c)[1]
    walk(0, ''); return out


def romfs_index_cmd(t):
    dotnet = shutil.which('dotnet') or (os.path.join(os.environ['DOTNET_ROOT'], 'dotnet') if os.environ.get('DOTNET_ROOT') else None)
    if not dotnet: return None, '没有 dotnet'
    out = os.path.join(t, 'ri')
    r = subprocess.run([dotnet, 'build', str(R / 'services/romfs_index'), '-c', 'Release', '-o', out], capture_output=True, text=True)
    if r.returncode: sys.exit('【红】编 services/romfs_index 失败：' + r.stdout[-300:])   # 编不过 = 红，不是跳过（12-14：原先打「跳过」退 0，一条没跑也算绿）
    return f'{shlex.quote(dotnet)} {shlex.quote(os.path.join(out, "romfs_index.dll"))}', ''


with tempfile.TemporaryDirectory(prefix='img test ') as t:
    T = Path(t); (T / 'romfs/a/b c').mkdir(parents=True); (T / 'o').mkdir()
    files = {'a/b c/big.bin': os.urandom(100000), 'a/小.txt': b'hi', 'empty': b''}
    for k, v in files.items(): (T / 'romfs' / k).write_bytes(v)
    others = {'exefs/main.npdm': os.urandom(5000), 'ctl/control.nacp': b'NACP', 'systemdata/0100000000000823/ac_0_b1_nx': b'NGWORD'}   # 系统数据是多层目录下的文件（D-4VAX）
    src = []
    for k, v in others.items(): p = T / 'o' / k.replace('/', '_'); p.write_bytes(v); src.append((k, str(p)))
    cmd, why = romfs_index_cmd(t)
    if not cmd: print(f'跳过：{why}'); sys.exit(75)   # 75 = 环境没就绪，不当绿
    out = str(T / 'g.img')
    img.build(str(T / 'romfs') if cmd else None, src, out, '0100abcd00000000', 'abc123', cmd, say=lambda *_: None)
    h = img.header(out)
    ck((h['format'], h['gid'], h['pack_id'], h['total']) == (1, '0100ABCD00000000', 'abc123', os.path.getsize(out)), f'① 头 {h}')
    for k, v in others.items():
        off, size = img.find(out, k); b = open(out, 'rb'); b.seek(off)
        ck(off % img.PAGE == 0 and b.read(size) == v, f'② {k} 页对齐、字节相同（偏移 {off}）')
    ck(img.find(out, 'nope') is None, '② 查不在的路径 → None')
    ck(not [p for p, _, _ in img.entries(out) if p.endswith('/')], '② 带系统数据目录的款：目录表里只有文件、没有「/」结尾的目录项')
    try: img.toc_bytes([('x', 0, 1), ('x', 1, 1)]); ck(False, '② 路径重复应报红')
    except img.Red: ck(True, '② 路径重复报红')
    for bad_path in ('systemdata/0100000000000823/', '', '/abs'):   # D-4VAX：「/」结尾的目录项手机上解不开；空路径、绝对路径同样不收
        try: img.toc_bytes([('systemdata/0100000000000823/ac_0_b1_nx', 0, 1), (bad_path, 1, 1)]); ck(False, f'② 目录表收了 {bad_path!r}')
        except img.Red: ck(True, f'② 目录表不收 {bad_path!r}')
    if cmd:
        got = std_romfs(out, h['romfs'][0])
        ck(got == files, f'③ 标准 RomFS 段：独立解析 {len(got)} 个文件，集合与字节同夹具')
    else:
        print(f'跳过 ③：{why}')
    if cmd:
        root, pk = T / 'root', T / 'pack'
        (root / 'romfs/ui').mkdir(parents=True); (root / 'romfs/ui/layout.bin').write_bytes(b'ORIG'); (root / 'romfs/data.bin').write_bytes(b'DATA')
        (root / 'unpack.tsv').write_text('title_id\t0100ABCD00000001\n')
        rows = {'exefs/main.npdm': b'NPDM', 'ctl/control.nacp': b'NACP', 'aoc/1/x.bin': b'AOC', 'romfs_overlay/ui/layout.bin': b'OVER',
                'shaders/direct/keys.tsv': b'k', 'romfs.files/data.bin': b'DATA', 'romfs.imgmap': b'm'}
        for k, v in rows.items(): (pk / k).parent.mkdir(parents=True, exist_ok=True); (pk / k).write_bytes(v)
        (pk / 'index.tsv').write_text(''.join(f'{k}\t{len(v)}\tx\n' for k, v in rows.items()))
        (pk / 'manifest.json').write_text('{"version": 2, "index_sha256": "feedbeef"}')
        want_id = hashlib.sha256(''.join(f'{k}\t{len(v)}\tx\n' for k, v in rows.items() if not k.startswith(('shaders/', 'romfs_overlay/'))).encode()).hexdigest()
        pf = T / 'progress.tsv'; os.environ['S2A_PROGRESS'] = str(pf)   # ⑦ 字节进度：末行 = 写单一 IMG、已写 = 总数 = RomFS 两个文件 8 字节 + 其余三个原始资源的字节
        w = str(T / 'w.img'); img.write(str(root), str(pk), w, romfs_index=cmd)
        del os.environ['S2A_PROGRESS']
        want7 = 8 + sum(len(rows[k]) for k in ('aoc/1/x.bin', 'ctl/control.nacp', 'exefs/main.npdm'))
        last7 = pf.read_text(encoding='utf-8').splitlines()[-1].split('\t')[1:] if pf.is_file() else []
        ck(last7 == ['写单一 IMG', str(want7), str(want7)], f'⑦ 进度末行（阶段 / 已写 / 总数）：期望 写单一 IMG / {want7} / {want7} → {last7}')
        hw = img.header(w); names = [e[0] for e in img.entries(w)]
        ck((hw['gid'], hw['pack_id'], img.is_img(w), img.is_img(str(pk / 'index.tsv'))) == ('0100ABCD00000001', want_id, True, False), f'④ 头 {hw["gid"]} / {hw["pack_id"]}、is_img')
        ck(names == ['aoc/1/x.bin', 'ctl/control.nacp', 'exefs/main.npdm', 'romfs.list'], f'④ 其余文件段只收原始资源：{names}')
        ck(std_romfs(w, hw['romfs'][0]) == {'ui/layout.bin': b'ORIG', 'data.bin': b'DATA'}, '④ RomFS 段来自产物根完整 romfs/（含被覆盖层替换的原文件 ORIG）')
        ix0 = (pk / 'index.tsv').read_text()
        (pk / 'index.tsv').write_text(ix0.replace('shaders/direct/keys.tsv\t1\tx', 'shaders/direct/keys.tsv\t1\ty'))
        ck(img.image_id(str(pk)) == want_id, '⑤ 着色器库那行变了，资源包号不变')
        (pk / 'index.tsv').write_text(ix0)
        cv = T / 'cv'; shutil.copytree(pk, cv)
        g = img.convert(str(root), str(cv), romfs_index=cmd)
        left = sorted(str(p.relative_to(cv)) for p in cv.rglob('*') if p.is_file())
        ck(left == ['game.img', 'index.tsv', 'manifest.json', 'romfs_overlay/ui/layout.bin', 'shaders/direct/keys.tsv'], f'⑤ 资源包只剩 IMG + 着色器库 / 覆盖层 + 清单：{left}')
        ix = (cv / 'index.tsv').read_text(); m = json.loads((cv / 'manifest.json').read_text())
        ck(ix == f'game.img\t{os.path.getsize(g)}\t{want_id}\nromfs_overlay/ui/layout.bin\t4\tx\nshaders/direct/keys.tsv\t1\tx\n', f'⑤ 新 index.tsv：{ix!r}')
        ck((m['version'], m['format'], m['imgFile'], m['index_sha256']) == (3, 'img', 'game.img', hashlib.sha256(ix.encode()).hexdigest()), f'⑤ manifest v3：{m}')
        ck(std_romfs(g, img.header(g)['romfs'][0]) == {'ui/layout.bin': b'ORIG', 'data.bin': b'DATA'} and img.find(g, 'exefs/main.npdm') is not None, '⑤ game.img 内容同 write')
        # ⑤b 审计 P1-171：删旧形态文件那一步中断（第一次 unlink 就失败）——清单已换成 IMG 形态、game.img 在，再读清单不会指着已删的文件
        cv2 = T / 'cv2'; shutil.copytree(pk, cv2); real_unlink = os.unlink
        def boom(p, *a, **k):   # 只让「删旧形态文件」删到第三个时失败（写 IMG 过程中删临时文件照常）
            if str(p).endswith(os.path.join('cv2', 'aoc', '1', 'x.bin')): raise OSError(13, '中断')
            return real_unlink(p, *a, **k)
        os.unlink = boom
        try:
            try: img.convert(str(root), str(cv2), romfs_index=cmd); ck(False, '⑤b 删旧文件失败应抛出')
            except OSError: pass
        finally: os.unlink = real_unlink
        ix2 = (cv2 / 'index.tsv').read_text()
        ck(ix2.startswith('game.img\t') and (cv2 / 'game.img').is_file() and json.loads((cv2 / 'manifest.json').read_text())['format'] == 'img'
           and all((cv2 / l.split('\t')[0]).is_file() for l in ix2.splitlines()), f'⑤b 删旧文件中断：清单已是 IMG 形态、清单里每个文件都在（{ix2!r}）')
        # ⑥ 原件 + 预建偏移表
        orig = T / 'orig'; (orig / 'romfs/ui').mkdir(parents=True); (orig / 'romfs/ui/layout.bin').write_bytes(b'ORIGINAL'); (orig / 'romfs/data.bin').write_bytes(b'STALE')   # 数据目录播种后变过（非覆盖文件）：应取产物根那份
        r6 = T / 'root6'; (r6 / 'romfs/ui').mkdir(parents=True); (r6 / 'romfs/ui/layout.bin').write_bytes(b'OVER'); (r6 / 'romfs/data.bin').write_bytes(b'DATA')
        (r6 / 'seed.txt').write_text(f'src={orig}\ntag=t\n'); (r6 / 'ui_overlay.tsv').write_text('ui/layout.bin\n'); (r6 / 'unpack.tsv').write_text('title_id\t0100ABCD00000006\n')
        r = subprocess.run([*shlex.split(cmd), str(r6)], capture_output=True, text=True); ck(r.returncode == 0, f'⑥ 造预建索引（romfs_index）rc={r.returncode} {r.stderr[-200:]}')
        p6 = T / 'pack6'; (p6 / 'exefs').mkdir(parents=True); (p6 / 'romfs_overlay/ui').mkdir(parents=True); (p6 / 'romfs.files').mkdir()
        (p6 / 'exefs/main.npdm').write_bytes(b'NPDM'); (p6 / 'romfs_overlay/ui/layout.bin').write_bytes(b'OVER'); (p6 / 'romfs.files/data.bin').write_bytes(b'DATA')
        shutil.copyfile(r6 / 'romfs.s2aidx', p6 / 'romfs.s2aidx')
        r6rows = {'exefs/main.npdm': b'NPDM', 'romfs_overlay/ui/layout.bin': b'OVER', 'romfs.s2aidx': (p6 / 'romfs.s2aidx').read_bytes()}
        (p6 / 'index.tsv').write_text(''.join(f'{k}\t{len(v)}\t{hashlib.sha256(v).hexdigest()}\n' for k, v in r6rows.items()))
        (p6 / 'manifest.json').write_text('{"version": 2}')
        g6 = img.convert(str(r6), str(p6), romfs_index=cmd)
        ck(std_romfs(g6, img.header(g6)['romfs'][0]) == {'ui/layout.bin': b'ORIGINAL', 'data.bin': b'DATA'}, '⑥ RomFS 段是原件（被覆盖的 ui/layout.bin 是原版字节）')
        sys.path.insert(0, str(R / 'pack')); import romfs_image
        _, idx6 = romfs_image.parse_index(str(p6 / 'romfs.s2aidx'))
        mb = (p6 / 'game.imgmap').read_bytes(); n6 = struct.unpack_from('<i', mb, 16)[0]; offs = struct.unpack_from(f'<{n6}q', mb, 20)
        def at(o, n): f = open(g6, 'rb'); f.seek(o); return f.read(n)
        got6 = {rel: (-1 if o < 0 else at(o, n)) for (_, n, rel), o in zip(idx6, offs)}
        ck(mb[:8] == b'S2ARIM01' and struct.unpack_from('<q', mb, 8)[0] == os.path.getsize(g6) and got6 == {'ui/layout.bin': -1, 'data.bin': b'DATA'},
           f'⑥ game.imgmap：镜像长 = game.img、被覆盖的 -1、其余读回原字节 {got6}')
        ix6 = (p6 / 'index.tsv').read_text()
        ck('romfs.s2aidx\t' in ix6 and 'game.imgmap\t' in ix6 and not (p6 / 'romfs.files').exists(), '⑥ index.tsv 登记 romfs.s2aidx / game.imgmap，romfs.files/ 已删')
        (r6 / 'seed.txt').unlink()
        try: img.orig_romfs(str(r6), str(T)); ck(False, '⑥ 没有 seed.txt 但叠过覆盖应报红')
        except img.Red: ck(True, '⑥ 没有 seed.txt 但产物根叠过覆盖 → 报红')
        (pk / 'programs/1').mkdir(parents=True); (pk / 'programs/1/a').write_bytes(b'p')
        # #1782：序号 1 的 RomFS 行清单里叫 programs/1/romfs.img，库内实际是标准镜像 programs/1/romfs.std（0.6.0 起 RomFS 不落散文件）
        (pk / 'programs/1/romfs.std').write_bytes(b'STD1')
        (pk / 'index.tsv').write_text((pk / 'index.tsv').read_text() + 'programs/1/a\t1\tx\nprograms/1/romfs.img\t4\ty\n')
        # #1545：多程序合集序号 1.. 的 programs/<n>/… 进 IMG 其余文件段（手机解包按原路径解回），不再报红 / 不转
        got = img.convert(str(root), str(pk), romfs_index=cmd)
        toc = {r: n for r, _, n in img.entries(got)} if got else {}
        ck(got and toc.get('programs/1/a') == 1 and img.find(got, 'programs/1/a') is not None, f'④ 多程序合集：programs/1/a 进 game.img 目录表（{sorted(toc)}）')
        ck(got and toc.get('programs/1/romfs.std') == 4 and 'programs/1/romfs.img' not in toc,
           f'④ 多程序合集：序号 1 的 RomFS 按库内形态 programs/1/romfs.std 进 IMG（宿主照它读），不再报「romfs.img 不在」（{sorted(toc)}）')
        ck(not (pk / 'programs').exists() and 'programs/' not in (pk / 'index.tsv').read_text() and json.loads((pk / 'manifest.json').read_text())['format'] == 'img',
           '⑤ 转完资源包里不留 programs/ 旧文件、index.tsv 不列它、manifest 是 img 形态')
# ⑧ #711（Windows 大游戏写 game.img 失败）：Windows 的 os.stat 没有 st_blocks，RomFS 段写满 1 秒时进度轮询原先抛 AttributeError、img.py 半路退出、
#   留下还在写的 romfs_index 进程。用不依赖 dotnet 的假 romfs_index（睡 2.5 秒再写段、打长度）+ 没有 st_blocks 的 stat 模拟：期望照常写成、RomFS 长度等于假工具报的；
#   等的时候本进程出错 → 假工具进程被收掉（不留在后台）
import types, time
T = Path(tempfile.mkdtemp(prefix='img test 8 '))
fake = T / 'fake_romfs_index.py'
fake.write_text("import sys,time\nromfs,_,part,off=sys.argv[2],sys.argv[3],sys.argv[4],int(sys.argv[5])\n"
                "open(sys.argv[0]+'.pid','w').write(str(__import__('os').getpid()))\ntime.sleep(2.5)\n"
                "f=open(part,'r+b'); f.seek(off); f.write(b'R'*4096); f.close(); print(4096)\n", encoding='utf-8')
fcmd = f'{shlex.quote(sys.executable)} {shlex.quote(str(fake))}'
class NoBlocks:   # 只给 img 模块看的 os：stat 结果去掉 st_blocks（同 Windows），其余转给真 os
    def __getattr__(self, k): return getattr(os, k)
    def stat(self, p, *a, **kw):
        st = os.stat(p, *a, **kw); return types.SimpleNamespace(st_size=st.st_size, st_mode=st.st_mode, st_mtime=st.st_mtime)
rd = T / 'r8'; (rd / 'a').mkdir(parents=True); (rd / 'a' / 'x.bin').write_bytes(b'x' * 100)
real_os = img.os; img.os = NoBlocks()
try:
    out8 = str(T / 'w8.img')
    try:
        img.build(str(rd), [], out8, '0100F43008C44000', 'pk', fcmd, say=lambda *_: None)
        h8 = img.header(out8); ck(h8['romfs'][1] == 4096, f'⑧ 没有 st_blocks（Windows）、写段超过 1 秒：照常写成，RomFS 长度 {h8["romfs"][1]}（期望 4096）')
    except Exception as e:
        ck(False, f'⑧ 没有 st_blocks 时写 IMG 不该失败：{type(e).__name__}: {e}')
    def boom(_): raise RuntimeError('等的时候出错')
    real_written = img.written; img.written = boom
    try:
        img.build(str(rd), [], str(T / 'w9.img'), '0100F43008C44000', 'pk', fcmd, say=lambda *_: None); ck(False, '⑧b 等的时候出错应往上抛')
    except RuntimeError:
        pid = int(open(str(fake) + '.pid').read()); time.sleep(0.2)
        try: os.kill(pid, 0); alive = True
        except OSError: alive = False
        ck(not alive, f'⑧b 等的时候本进程出错：假 romfs_index（pid {pid}）已收掉、不留在后台')
    finally:
        img.written = real_written
finally:
    img.os = real_os
    shutil.rmtree(T, ignore_errors=True)

# ⑨ #746 边写边腾解包（convert consume）：夹具按出包现场搭——产物根 romfs 是指向 RomFS 共享存储身份的软链（身份整棵只读）、存储里还有一个旧身份、
#   seed.txt 记的解包目录 src/romfs、资源包清单里的 RomFS 行与 romfs.files。期望：RomFS 段按公开格式读出的文件 = 原件（字节相同）；
#   写完之后这些各份一个文件都不剩（只留目录也算腾空）；不带 consume 时原样都在
def files_under(d):
    return sorted(str(p.relative_to(d)) for p in Path(d).rglob('*') if p.is_file()) if os.path.isdir(d) else []
def scene(base):
    import stat
    roots = base / 'roots'; store = roots / '.romfs_store' / 'kuan'
    data = {'a/x.bin': b'x' * 3000, 'b/y.txt': b'hello' * 99, 'z.dat': os.urandom(70000)}
    for ident in ('id0', 'id1'):
        for r, b in data.items(): (store / ident / r).parent.mkdir(parents=True, exist_ok=True); (store / ident / r).write_bytes(b)
    for d, _, _ in os.walk(store): os.chmod(d, stat.S_IRUSR | stat.S_IXUSR)   # 同 pack/roots.sh：身份整棵只读
    root = roots / 'kuan@v1'; root.mkdir(parents=True); os.symlink('../.romfs_store/kuan/id1', root / 'romfs')
    src = base / 'extract'
    for r, b in data.items(): (src / 'romfs' / r).parent.mkdir(parents=True, exist_ok=True); (src / 'romfs' / r).write_bytes(b)
    (root / 'seed.txt').write_text(f'src={src}\n', encoding='utf-8')
    (root / 'unpack.tsv').write_text('title_id\t0100F43008C44000\n', encoding='utf-8')
    pk = base / 'pack'; (pk / 'exefs').mkdir(parents=True); (pk / 'exefs' / 'main').write_bytes(b'M' * 500)
    rows = [('exefs/main', 500)] + [('romfs/' + r, len(b)) for r, b in data.items()]
    for r, b in data.items(): (pk / 'romfs' / r).parent.mkdir(parents=True, exist_ok=True); (pk / 'romfs' / r).write_bytes(b)
    (pk / 'romfs.files' / 'a').mkdir(parents=True); (pk / 'romfs.files' / 'a' / 'x.bin').write_bytes(data['a/x.bin'])
    (pk / 'index.tsv').write_text(''.join(f'{r}\t{n}\th\n' for r, n in rows), encoding='utf-8')
    return root, pk, store, src, data
if shutil.which('dotnet') or os.path.exists(os.path.expanduser('~/.dotnet/dotnet')):
    for consume in (True, False):
        T = Path(tempfile.mkdtemp(prefix='img test 9 '))
        try:
            root, pk, store, src, data = scene(T)
            out = img.convert(str(root), str(pk), consume=consume)
            h = img.header(out); got = std_romfs(out, h['romfs'][0])
            ck(got == data, f'⑨ consume={consume}：RomFS 段文件 = 原件（{sorted(got)}）')
            left = dict(store=files_under(store), src=files_under(src / 'romfs'), pack=[f for f in files_under(pk) if f.startswith('romfs')])
            if consume:
                ck(all(not v for v in left.values()), f'⑨ consume：写完存储各身份 / 解包目录 / 资源包 RomFS 行与 romfs.files 一个文件都不剩（剩 {left}）')
            else:
                ck(len(left['store']) == 6 and len(left['src']) == 3, f'⑨ 不带 consume：存储两个身份、解包目录原样都在（{len(left["store"])} / {len(left["src"])}）')
        finally:
            for d, _, _ in os.walk(T): os.chmod(d, 0o755)
            shutil.rmtree(T, ignore_errors=True)
    # ⑨b 玩家原件与工作目录外的解包目录任何时候都不删（11-12）：原件（xci）放在工作目录外，seed.txt 指向工作目录外的解包目录（命令行 --from-extract 的用法）；
    #   consume 写完：原件 SHA-256 不变、外面解包目录的文件一个不少；工作目录里共享存储的另一身份照删
    T = Path(tempfile.mkdtemp(prefix='img test 9b ')); X = Path(tempfile.mkdtemp(prefix='img test 9b ext '))
    try:
        root, pk, store, src, data = scene(T / 'work')
        orig = X / 'sources' / 'game.xci'; orig.parent.mkdir(parents=True); orig.write_bytes(os.urandom(200000)); h0 = hashlib.sha256(orig.read_bytes()).hexdigest()
        shutil.copytree(src, X / 'extract'); (root / 'seed.txt').write_text(f'src={X / "extract"}\n', encoding='utf-8')
        img.convert(str(root), str(pk), consume=True, work=str(T / 'work'))
        ck(hashlib.sha256(orig.read_bytes()).hexdigest() == h0, '⑨b consume：工作目录外的玩家原件（xci）字节不变')
        ck(len(files_under(X / 'extract' / 'romfs')) == len(data), f'⑨b consume：工作目录外的解包目录一个不删（剩 {len(files_under(X / "extract" / "romfs"))} / {len(data)}）')
        ck(not files_under(store), f'⑨b consume：工作目录里的共享存储照删（剩 {files_under(store)}）')
    finally:
        for top in (T, X):
            for d, _, _ in os.walk(top): os.chmod(d, 0o755)
            shutil.rmtree(top, ignore_errors=True)
    # ⑨c #793 / #796：游戏库在删不了文件的地方（玩家实报 Xbox App 管的文件夹）——边写边腾删除被拒，原先异常从读取里抛出、整段写失败。
    #   夹具：正要读的那份（存储身份 id1）里的 z.dat 设成不可删（macOS chflags uchg，同 Windows 拒绝删除）。期望：照常写完、RomFS 段 = 原件，
    #   z.dat 留着、其余照删，输出里有一行黄字点名删不掉的文件
    if shutil.which('chflags'):
        import contextlib, io
        T = Path(tempfile.mkdtemp(prefix='img test 9c '))
        try:
            root, pk, store, src, data = scene(T)
            locked = store / 'id1' / 'z.dat'; subprocess.run(['chflags', 'uchg', str(locked)], check=True)
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf): out = img.convert(str(root), str(pk), consume=True)
            h = img.header(out); got = std_romfs(out, h['romfs'][0])
            ck(got == data, f'⑨c 有文件删不掉：照常写完、RomFS 段文件 = 原件（{sorted(got)}）')
            ck(files_under(store) == ['id1/z.dat'] and not files_under(src / 'romfs'), f'⑨c 删不掉的那个留着、其余照删（剩 {files_under(store)} / {files_under(src / "romfs")}）')
            ck('删不掉' in buf.getvalue() and 'z.dat' in buf.getvalue(), f'⑨c 输出里有黄字点名删不掉的文件（{buf.getvalue()[-200:]}）')
        finally:
            subprocess.run(['chflags', '-R', 'nouchg', str(T)], check=False)
            for d, _, _ in os.walk(T): os.chmod(d, 0o755)
            shutil.rmtree(T, ignore_errors=True)
    else:
        print('跳过 ⑨c：没有 chflags，造不出删不掉的文件')
    # ⑨d 工具失败时报红保留 .NET 异常首行（#796：原先只取末尾 300 字，「类型: 消息」那行被截掉，只剩 FileStorage.Read 调用栈）
    stack = 'Unhandled exception. System.UnauthorizedAccessException: Access to the path \'/x/a.bin\' is denied.\n' + '   at Some.Frame(Int64 offset)\n' * 40
    e = img.tool_error(stack)
    ck(e.startswith('Unhandled exception. System.UnauthorizedAccessException: Access to the path') and e.endswith('Some.Frame(Int64 offset)'), f'⑨d 报红保留异常首行 + 末尾（{e[:120]}）')
else:
    print('跳过 ⑨：没有 dotnet，编不了 services/romfs_index')

# ⑪ seed.txt 记的解包目录不可靠（v0.3.0 Windows 实报：悬空 / 指到别的款）。夹具：产物根 romfs = 本款原版（Pack/Bootup.pack = ORIGINAL），ui_overlay.tsv 列它。
#   覆盖层形态（有 ui_overlay/ 层，Windows）：解包目录悬空、或是别的款的（unpack.tsv 程序号不同、里面的同名文件是 OTHER）→ 照写 IMG，RomFS 段 = 本款原版；
#   就地改过的形态（没有 ui_overlay/ 层）：解包目录是别的款的 → 报红点名「不是这一款」，绝不把别的款的文件写进 IMG
if shutil.which('dotnet') or os.path.exists(os.path.expanduser('~/.dotnet/dotnet')):
    for layered, ext in ((True, 'dangling'), (True, 'other'), (False, 'other')):
        T = Path(tempfile.mkdtemp(prefix='img test 11 '))
        try:
            root = T / 'roots' / 'k@v3'; (root / 'romfs' / 'Pack').mkdir(parents=True)
            (root / 'romfs' / 'Pack' / 'Bootup.pack').write_bytes(b'ORIGINAL' * 100); (root / 'romfs' / 'a.bin').write_bytes(b'A' * 50)
            (root / 'unpack.tsv').write_text('title_id\t0100F43008C44000\n', encoding='utf-8')
            (root / 'ui_overlay.tsv').write_text('Pack/Bootup.pack\n', encoding='utf-8')
            if layered: (root / 'ui_overlay' / 'romfs' / 'Pack').mkdir(parents=True); (root / 'ui_overlay' / 'romfs' / 'Pack' / 'Bootup.pack').write_bytes(b'WIDENED' * 100)
            (T / 'extract').mkdir()
            if ext == 'dangling':
                os.symlink(T / 'roots' / '.romfs_store' / 'k' / 'gone', T / 'extract' / 'romfs')
            else:
                (T / 'extract' / 'romfs' / 'Pack').mkdir(parents=True); (T / 'extract' / 'romfs' / 'Pack' / 'Bootup.pack').write_bytes(b'OTHER GAME' * 80)
                (T / 'extract' / 'unpack.tsv').write_text('title_id\t01007EF00011E000\n', encoding='utf-8')
            (root / 'seed.txt').write_text(f'src={T / "extract"}\n', encoding='utf-8')
            pk = T / 'pack'; pk.mkdir(); (pk / 'index.tsv').write_text('', encoding='utf-8')
            try:
                out = img.convert(str(root), str(pk))
                got = std_romfs(out, img.header(out)['romfs'][0])
                ck(layered and got == {'Pack/Bootup.pack': b'ORIGINAL' * 100, 'a.bin': b'A' * 50}, f'⑪ 覆盖层形态、解包目录 {ext}：照写 IMG，RomFS 段 = 本款原版（{sorted(got)}）')
            except img.Red as e:
                ck(not layered and '不是这一款' in str(e) and '01007EF00011E000' in str(e), f'⑪ 就地改过的形态、解包目录是别的款：报红点名（{e}）')
        finally:
            shutil.rmtree(T, ignore_errors=True)

# ⑩ 自签导出单文件（export）：资源包 = game.img（其余文件段有 exefs/main）+ 照旧按文件放的 shaders/direct/a.bin、romfs.s2aidx、game.imgmap（头里记原 game.img 长）。
#   期望：导出文件头里的文件长 = 实际长度；目录表 = 原有各项 + 三项派生件，字节与资源包里的相同；game.imgmap 头里的长度改成导出文件的长度、偏移数据不变；原 game.img 字节不变
T = Path(tempfile.mkdtemp(prefix='img test 10 '))
try:
    pk = T / 'pack'; pk.mkdir(); src = T / 'main.bin'; src.write_bytes(b'MAIN' * 1000)
    img.build(None, [('exefs/main', str(src))], str(pk / 'game.img'), '0100F43008C44000', 'pk10', say=lambda *_: None)
    g0 = (pk / 'game.img').read_bytes(); n0 = len(g0)
    (pk / 'shaders/direct').mkdir(parents=True); (pk / 'shaders/direct/a.bin').write_bytes(b'SHADER' * 500)
    (pk / 'romfs.s2aidx').write_bytes(b'IDX' * 10)
    mp = b'S2ARIM01' + struct.pack('<qi', n0, 2) + struct.pack('<2q', 16384, -1); (pk / 'game.imgmap').write_bytes(mp)
    (pk / 'index.tsv').write_text(f'game.img\t{n0}\tpk10\nshaders/direct/a.bin\t3000\th\nromfs.s2aidx\t30\th\ngame.imgmap\t{len(mp)}\th\n', encoding='utf-8')
    out = str(T / 'one.img'); img.export(str(pk), out)
    h = img.header(out); got = {p: (o, n) for p, o, n in img.entries(out)}; f = open(out, 'rb')
    def rd(p): f.seek(got[p][0]); return f.read(got[p][1])
    ck(h['total'] == os.path.getsize(out), f'⑩ 导出文件头里的长度 = 实际长度（{h["total"]} / {os.path.getsize(out)}）')
    ck(sorted(got) == ['exefs/main', 'game.imgmap', 'romfs.s2aidx', 'shaders/direct/a.bin'], f'⑩ 目录表 = 原有 + 三项派生件（{sorted(got)}）')
    ck(rd('exefs/main') == b'MAIN' * 1000 and rd('shaders/direct/a.bin') == b'SHADER' * 500 and rd('romfs.s2aidx') == b'IDX' * 10, '⑩ 各项字节与资源包里的相同')
    m = rd('game.imgmap'); ck(m[:8] == b'S2ARIM01' and struct.unpack_from('<q', m, 8)[0] == h['total'] and m[20:] == mp[20:], '⑩ game.imgmap 头里的长度改成导出文件的、偏移不变')
    f.close(); ck((pk / 'game.img').read_bytes() == g0, '⑩ 原 game.img 字节不变')
    # ⑩b 12-10：资源包清单和 game.img 目录表里都没有 shaders/ → 报红点名「着色器库」、不留输出（不交出导进手机会卡的包）
    pk2 = T / 'pack2'; pk2.mkdir(); shutil.copy(pk / 'game.img', pk2 / 'game.img'); shutil.copy(pk / 'romfs.s2aidx', pk2 / 'romfs.s2aidx')
    (pk2 / 'index.tsv').write_text(f'game.img\t{n0}\tpk10\nromfs.s2aidx\t30\th\n', encoding='utf-8')
    out2 = str(T / 'two.img')
    try:
        img.export(str(pk2), out2); ck(False, '⑩b 没有着色器库照样导出了')
    except img.Red as e:
        ck('着色器库' in str(e) and not os.path.exists(out2) and not os.path.exists(out2 + '.part'), f'⑩b 没有着色器库：报红、不留输出（{e}）')
finally:
    shutil.rmtree(T, ignore_errors=True)

# ⑫ 边写边腾（free_clones）认 RomFS 镜像 romfs.std（单个文件，各版本间是克隆 / 硬链接）：夹具 = 工作目录 work 下 roots/ 里两个版本各有一份 romfs.std
#   （v0 是 v1 的硬链接，同一族）、解包目录 extract/romfs.std、工作目录外的解包目录 ext/romfs.std。期望手写：
#   keep = v1 的 romfs.std → 它本身字节不变、v0 与 extract 的那份删掉、工作目录外的不动；keep = 目录形态 v1/romfs → 各份镜像也删（只留 keep 那一份数据）
for keep_image in (True, False):
    T = Path(tempfile.mkdtemp(prefix='img test 11 '))
    try:
        W = T / 'work'; R = W / 'roots'; blob = os.urandom(5000)
        for v in ('kuan@v0', 'kuan@v1'): (R / v).mkdir(parents=True)
        (R / 'kuan@v1' / 'romfs.std').write_bytes(blob); os.link(R / 'kuan@v1' / 'romfs.std', R / 'kuan@v0' / 'romfs.std')
        (R / 'kuan@现行').write_text('kuan@v1\n')   # 现行指针文件
        (W / 'extract').mkdir(); (W / 'extract' / 'romfs.std').write_bytes(blob)
        (T / 'ext').mkdir(); (T / 'ext' / 'romfs.std').write_bytes(blob)
        if not keep_image: (R / 'kuan@v1' / 'romfs').mkdir(); (R / 'kuan@v1' / 'romfs' / 'a').write_bytes(b'a')
        root = R / 'kuan@v1'; (root / 'seed.txt').write_text(f'src={W / "extract"}\n', encoding='utf-8')
        pk = W / 'pack'; pk.mkdir(); (pk / 'index.tsv').write_text('', encoding='utf-8')
        keep = root / ('romfs.std' if keep_image else 'romfs')
        img.free_clones(str(root), str(keep), str(pk), str(W))
        left = sorted(str(p.relative_to(T)) for p in T.rglob('romfs.std'))
        want = (['ext/romfs.std', 'work/roots/kuan@v1/romfs.std'] if keep_image else ['ext/romfs.std'])
        ck(left == want and (not keep_image or (root / 'romfs.std').read_bytes() == blob),
           f'⑫ keep={"镜像" if keep_image else "目录"}：留下的镜像 {left}（期望 {want}）、keep 字节不变')
    finally:
        shutil.rmtree(T, ignore_errors=True)

# ⑬ 值不值得出着色器更新包（诊断 #0c0f75：没有着色器库的款导出了一百多 KB、什么都不换的更新包）：
#    清单里有 shaders/ 或 romfs_overlay/ → 出；只有 romfs.s2aidx / game.imgmap 这类索引 → 不出
T13 = Path(tempfile.mkdtemp())
try:
    for rows, want in ((['game.img', 'romfs.s2aidx', 'shaders/direct/keys.tsv'], True), (['game.img', 'romfs.s2aidx', 'romfs_overlay/ui/a.bflyt'], True),
                       (['game.img', 'romfs.s2aidx', 'game.imgmap'], False)):
        (T13 / 'index.tsv').write_text(''.join(f'{r}\t1\tx\n' for r in rows + ['manifest.json']), encoding='utf-8')
        ck(img.update_worth(str(T13)) == want, f'⑬ 清单 {rows} → 出更新包 {want}')
finally:
    shutil.rmtree(T13, ignore_errors=True)

# ⑭ D-X5JB：Windows 上别的程序（杀毒软件、索引）拿着 RomFS 镜像时，边写边腾的截短报 [Errno 13]，原先整单失败。
#    夹具 = 10 MiB 随机字节的镜像，第 2 次截短起抛 PermissionError（同 Windows 原文）。期望手写：照常写完、段字节 = 原镜像、镜像收尾删掉、打一行黄字
class _DenyTruncate:
    def __init__(self, f, after): self._f, self._after, self.calls = f, after, 0
    def truncate(self, n):
        self.calls += 1
        if self.calls > self._after: raise PermissionError(13, 'Permission denied')
        return self._f.truncate(n)
    def __getattr__(self, k): return getattr(self._f, k)
    def __enter__(self): self._f.__enter__(); return self
    def __exit__(self, *a): return self._f.__exit__(*a)
T14 = Path(tempfile.mkdtemp())
try:
    blob = os.urandom(10 << 20); std = T14 / 'romfs.std'; std.write_bytes(blob); part = T14 / 'out.part'; part.write_bytes(b'')
    real_open = open
    def deny_open(path, mode='r', *a, **k):
        f = real_open(path, mode, *a, **k)
        return _DenyTruncate(f, 1) if os.path.realpath(path) == os.path.realpath(std) and 'r+' in mode else f
    import builtins, contextlib, io
    buf = io.StringIO()
    img.open = deny_open
    try:
        with contextlib.redirect_stdout(buf): n = img.copy_std(str(std), str(part), 16384, lambda d: None, True)
        ok = True
    except OSError as e:
        ok = False; n = None; buf.write(f'抛了 {e!r}')
    finally:
        del img.open
    ck(ok and n == len(blob), f'⑭ 截短被拒照常写完（{buf.getvalue()[-120:]}）')
    ck(ok and part.read_bytes()[16384:16384 + len(blob)] == blob, '⑭ 段字节 = 原镜像')
    ck(not std.exists(), '⑭ 镜像收尾照删')
    ck('🟡 截短 RomFS 镜像被系统拒' in buf.getvalue(), '⑭ 打一行黄字说明不再边写边腾')
finally:
    shutil.rmtree(T14, ignore_errors=True)

# ⑮ 系统调用报错（OSError）退出前把出错那一行打进日志（D-X5JB 只剩「[Errno 13] Permission denied」看不出哪一步）：ls 一个不存在的 IMG
import contextlib, io
buf = io.StringIO()
with contextlib.redirect_stdout(buf): rc = img.main(['ls', str(Path(tempfile.gettempdir()) / 's2arm-no-such.img')])
lines = buf.getvalue().splitlines()
ck(rc == 1 and len(lines) >= 2 and lines[-2].startswith('出错位置：img.py:') and lines[-1].startswith('【红】'), f'⑮ OSError 先打出错位置、末行仍是红行（{lines[-2:]}）')

# ⑯ 产物根不带 RomFS（adoptProduct 收的程序件根，12-07）：RomFS 段取资源包里的库内镜像 romfs.std（pack/romfs_image.py：产物根原版 romfs.std 的克隆 / 硬链）。
#   原先这种产物根写出的 IMG 没有 RomFS 段，adoptProduct 只好原样收文件形态，同一款手机上两种布局来回整份重推。期望手写：
#   RomFS 段字节 = 资源包 romfs.std；exefs/main 进其余文件段；转完资源包里不再有 romfs.std；产物根一个文件不少（不动来源）
T16 = Path(tempfile.mkdtemp(prefix='img test 16 '))
try:
    root = T16 / 'kit'; (root / 'exefs').mkdir(parents=True); (root / 'unpack.tsv').write_text('title_id\t0100F43008C44000\n', encoding='utf-8')
    (root / 'main.npdm').write_bytes(b'NPDM')
    pk = T16 / 'pack'; (pk / 'exefs').mkdir(parents=True); (pk / 'exefs' / 'main').write_bytes(b'M' * 300)
    def tiny_std(name, payload):   # 按标准 RomFS 公开格式手写：根目录 + 一个文件（头 0x50、目录 / 文件哈希表与元数据、数据区 0x200 起）
        nm = name.encode(); nmp = nm + b'\0' * (-len(nm) % 4)
        dmeta = struct.pack('<6I', 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
        fmeta = struct.pack('<IIQQII', 0, 0xFFFFFFFF, 0, len(payload), 0xFFFFFFFF, len(nm)) + nmp
        dho, dmo = 0x50, 0x54; fho = dmo + len(dmeta); fmo = fho + 4; data = 0x200
        hdr = struct.pack('<10Q', 0x50, dho, 4, dmo, len(dmeta), fho, 4, fmo, len(fmeta), data)
        b = hdr + struct.pack('<I', 0) + dmeta + struct.pack('<I', 0) + fmeta
        return b + b'\0' * (data - len(b)) + payload
    blob = tiny_std('data.bin', os.urandom(70000)); (pk / 'romfs.std').write_bytes(blob)
    (pk / 'index.tsv').write_text('exefs/main\t300\th\n', encoding='utf-8')
    before = files_under(root)
    with contextlib.redirect_stdout(io.StringIO()): out = img.convert(str(root), str(pk), gid='0100F43008C44000')
    h = img.header(out); f = open(out, 'rb'); f.seek(h['romfs'][0]) if h.get('romfs') else None
    ck(bool(h.get('romfs')) and h['romfs'][1] == len(blob) and f.read(len(blob)) == blob, f"⑯ 产物根无 RomFS：RomFS 段 = 资源包 romfs.std（{h.get('romfs')}，期望长 {len(blob)}）")
    f.close()
    loc = img.find(out, 'exefs/main'); g = open(out, 'rb'); g.seek(loc[0]) if loc else None
    ck(bool(loc) and g.read(300) == b'M' * 300, '⑯ exefs/main 进其余文件段'); g.close()
    ck(not (pk / 'romfs.std').exists() and files_under(root) == before, f'⑯ 转完资源包里不再有 romfs.std、产物根原样（{files_under(root)}）')
finally:
    shutil.rmtree(T16, ignore_errors=True)

# ⑰ 虚拟 IMG（12-09：收资源包不再把 romfs.std 整份重写成 game.img）：同一份资源包复制两份，一份 convert 写真 IMG、一份 convert(virtual=True) 只写描述。
#   期望手写：虚拟那份资源包里没有 game.img 真文件、只有 game.img.v（几 KB）；open_img 现拼出的整份字节 = 真 game.img；index.tsv / manifest.json /
#   game.imgmap 两份逐字节相同（资源包号同、手机认得是同一份）；header / find / std_files 经虚拟读出同样结果；任意偏移 seek 读回相同；
#   源文件长度被改过 → open_img 报红，不悄悄拼出错字节
T17 = Path(tempfile.mkdtemp(prefix='img test 17 '))
try:
    root = T17 / 'kit'; root.mkdir(); (root / 'unpack.tsv').write_text('title_id\t0100F43008C44000\n', encoding='utf-8')
    payload = os.urandom(70000); blob = tiny_std('data.bin', payload)
    src = T17 / 'src'; (src / 'exefs').mkdir(parents=True); (src / 'exefs' / 'main').write_bytes(os.urandom(300))
    (src / 'ctl').mkdir(); (src / 'ctl' / 'control.nacp').write_bytes(b'NACP' * 10)
    (src / 'shaders').mkdir(); (src / 'shaders' / 'lib.bin').write_bytes(b'SH')
    (src / 'romfs.std').write_bytes(blob)
    nm = b'data.bin'
    s2aidx = b'S2ARFS01' + struct.pack('<qi', len(payload), 1) + struct.pack('<qqii', 0, len(payload), 0, len(nm)) + struct.pack('<i', len(nm)) + nm + struct.pack('<i', 0)
    (src / 'romfs.s2aidx').write_bytes(s2aidx)
    (src / 'index.tsv').write_text(f'exefs/main\t300\th1\nctl/control.nacp\t40\th2\nshaders/lib.bin\t2\th3\nromfs.s2aidx\t{len(s2aidx)}\th4\n', encoding='utf-8')
    real, virt = T17 / 'real', T17 / 'virt'; shutil.copytree(src, real); shutil.copytree(src, virt)
    with contextlib.redirect_stdout(io.StringIO()):
        g_real = img.convert(str(root), str(real), gid='0100F43008C44000')
        g_virt = img.convert(str(root), str(virt), gid='0100F43008C44000', virtual=True)
    want = Path(g_real).read_bytes()
    ck(not (virt / 'game.img').exists() and (virt / 'game.img.v').is_file() and (virt / 'game.img.v').stat().st_size < 64 << 10,
       f"⑰ 虚拟那份只有描述 game.img.v、没有真 game.img（描述 {(virt / 'game.img.v').stat().st_size if (virt / 'game.img.v').exists() else '无'} 字节）")
    with img.open_img(g_virt) as f: got = f.read()
    ck(got == want, f'⑰ 现拼字节 = 真 game.img（{len(got)} / {len(want)} 字节）')
    for name in ('index.tsv', 'manifest.json', 'game.imgmap'):
        ck((virt / name).read_bytes() == (real / name).read_bytes(), f'⑰ {name} 两份逐字节相同')
    ck(img.header(g_virt) == img.header(g_real) and img.find(g_virt, 'ctl/control.nacp') == img.find(g_real, 'ctl/control.nacp')
       and img.std_files(g_virt, img.header(g_virt)['romfs'][0]) == img.std_files(g_real, img.header(g_real)['romfs'][0])
       and img.img_size(g_virt) == len(want), '⑰ 头 / 目录表 / RomFS 文件表 / 长度经虚拟读出与真 IMG 相同')
    import random
    rnd = random.Random(17); bad_at = []
    with img.open_img(g_virt) as f:
        for _ in range(200):
            a = rnd.randrange(len(want)); n = rnd.randrange(1, 40000); f.seek(a)
            if f.read(n) != want[a:a + n]: bad_at.append(a)
    ck(not bad_at, f'⑰ 200 处随机 seek 读回与真 IMG 相同（不同的起点 {bad_at[:3]}）')
    buf = io.BytesIO(); img.emit(g_virt, buf, skip=12345)
    ck(buf.getvalue() == want[12345:], '⑰ emit 从 12345 起的字节 = 真 IMG 同一段（续推）')
    # 源文件同一时间只开一个：打开文件数上限压到 当前已开 + 8，照样顺序读完整份（原先每个源文件读过就一直开着，真资源包 7842 个文件撞 Errno 24）
    import resource
    many = T17 / 'many'; shutil.copytree(src, many)
    for i in range(64): (many / 'ctl' / f'f{i:02d}').write_bytes(bytes([i]) * (i + 1))
    (many / 'index.tsv').write_text((many / 'index.tsv').read_text() + ''.join(f'ctl/f{i:02d}\t{i + 1}\th\n' for i in range(64)), encoding='utf-8')
    with contextlib.redirect_stdout(io.StringIO()): g_many = img.convert(str(root), str(many), gid='0100F43008C44000', virtual=True)
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE); opened = len(os.listdir('/dev/fd'))
    resource.setrlimit(resource.RLIMIT_NOFILE, (opened + 8, hard))
    try:
        try: n_many = img.emit(g_many, io.BytesIO()); err = ''
        except OSError as e: n_many, err = -1, str(e)
    finally:
        resource.setrlimit(resource.RLIMIT_NOFILE, (soft, hard))
    ck(n_many == img.img_size(g_many), f'⑰ 64 个其余文件、打开文件数上限只比已开多 8，顺序读完整份（{n_many} / {img.img_size(g_many)} 字节 {err}）')
    with open(virt / img.VSRC / 'ctl' / 'control.nacp', 'ab') as f: f.write(b'x')
    try:
        with img.open_img(g_virt) as f: f.read(); ck(False, '⑰ 源文件长度变了应报红')
    except img.Red as e: ck('长度不对' in str(e), f'⑰ 源文件长度变了 → 报红（{e}）')
finally:
    shutil.rmtree(T17, ignore_errors=True)

# ⑱ 玩家出包收尾也只写虚拟描述（12-09，pack/jobs/ipa.py deliver）：产物根 romfs.std 是指向 RomFS 共享存储（整棵只读）的软链，同出包现场。
#   期望手写：consume=True → 资源包只有 game.img.v、现拼字节 = 同一份资源包写的真 game.img；共享存储那份与产物根软链都不在了，
#   资源包 .imgsrc/romfs.std 链接数 1（数据只由资源包持有，不另占）；consume=False → 存储与软链原样、链接数 2
T18 = Path(tempfile.mkdtemp(prefix='img test 18 '))
try:
    blob = tiny_std('data.bin', os.urandom(70000))
    for consume in (True, False):
        B = T18 / str(consume); store = B / 'store' / 'id1'; store.mkdir(parents=True); (store / 'romfs.std').write_bytes(blob)
        os.chmod(store, 0o555)
        root = B / 'root'; root.mkdir(); (root / 'unpack.tsv').write_text('title_id\t0100F43008C44000\n', encoding='utf-8')
        os.symlink(store / 'romfs.std', root / 'romfs.std')
        src = B / 'src'; (src / 'exefs').mkdir(parents=True); (src / 'exefs' / 'main').write_bytes(b'M' * 300)
        (src / 'index.tsv').write_text('exefs/main\t300\th\n', encoding='utf-8')
        real, pk = B / 'real', B / 'pack'; shutil.copytree(src, real); shutil.copytree(src, pk)
        with contextlib.redirect_stdout(io.StringIO()):
            want = Path(img.convert(str(root), str(real), gid='0100F43008C44000')).read_bytes()
            g = img.convert(str(root), str(pk), gid='0100F43008C44000', consume=consume, virtual=True)
        with img.open_img(g) as f: got = f.read()
        kept = pk / img.VSRC / 'romfs.std'
        ck(not (pk / 'game.img').exists() and (pk / 'game.img.v').is_file() and got == want,
           f'⑱ consume={consume}：只有描述、现拼字节 = 真 game.img（{len(got)} / {len(want)}）')
        if consume:
            ck(not (store / 'romfs.std').exists() and not os.path.lexists(root / 'romfs.std') and kept.stat().st_nlink == 1,
               f"⑱ consume：存储那份与产物根软链都删了、资源包独持（链接数 {kept.stat().st_nlink}）")
        else:
            ck((store / 'romfs.std').read_bytes() == blob and os.path.islink(root / 'romfs.std') and kept.stat().st_nlink == 2,
               f"⑱ 不带 consume：存储与软链原样、资源包那份是硬链（链接数 {kept.stat().st_nlink}）")
        os.chmod(store, 0o755)
finally:
    shutil.rmtree(T18, ignore_errors=True)

print(f'img 单测：{"全通" if not bad else f"{bad} 项不通"}'); sys.exit(1 if bad else 0)
