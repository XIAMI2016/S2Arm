#!/usr/bin/env python3
# S2Arm 抽取（nxsh_extract.py）着色器字节的存放：每个进程一份追加写的大文件 <抽取目录>/src/p<进程号>.pk，不再每支落 <键>.ctl / <键>.code 两个小文件。
#   11-02 出包线：Overcooked! All You Can Eat 唯一键 384497 支 → 约 77 万个小文件，同一份输入 J=8 不落盘 52 秒、逐支落盘 556 秒（普查 2 路 1508 秒），九成时间在建文件 / 改名的元数据操作上。
#   记录 = u16 键长 | 键（ASCII）| u32 控制段长 | u32 机器码长 | 控制段 | 机器码（小端）。
# 多内容键的取舍（12-08）：同一个键（两段的 sha256 前缀）可能有多份内容不同的记录（一款大型游戏实测有 338 个），差别只在尾部字节。
#   原先读端按「文件名排序 + 文件内偏移」先到者取，各进程写哪一份取决于 J 与进程号：J=8 两次跑会差 2 个键、J=8 对 J=1 差 338 个键，产物本身不确定。
#   现在统一取「(控制段, 机器码) 字节序最小」的那份：这个序只依赖载荷本身，不依赖任务划分、进程号、写盘先后；
#   也不用把「来源路径 + 偏移」一路带进工作进程（那要求每个收集点都记来源，改动面大且会让「同内容不同来源」的比较依赖路径）。键唯一、载荷可比，规则就够。
#   抽取结束时 consolidate() 把各进程的 p*.pk 合成一份 p0.pk（同键取最小、按键的字节序排序），所以产物与 J 无关、逐字节可复现。
#   读取方（merge_extract.py、exe_shtab_programs / red_static_programs / ue_programs、ShaderBake.cs SrcPack）扫一遍各 .pk 建「键 → 位置」表再按键取；不另写索引文件，抽取中途也能读。
#   分组 / 配对语义（shader_groups、变体号）在 rows.tsv / index.tsv 里，与字节存放无关，不变。
import glob
import hashlib
import os
import struct

HEAD = struct.Struct('<H')
LENS = struct.Struct('<II')


class Writer:
    """本进程的追加写端：put(key, code, ctl) 同键同内容只写一次，同键更小的内容才再追加一条（合并时按键取最小）；
    每次 put 后不必 flush，flush() 在一批写完后调用（工作进程不保证正常退出，所以按批 flush）"""
    def __init__(self, outdir):
        self.dir = os.path.join(outdir, 'src'); self.f = None
        self.seen = {}   # key -> (控制段在文件里的偏移, 控制段长, 机器码长, 载荷 sha256)

    def put(self, key, code, ctl):
        h = hashlib.sha256(ctl).digest() + hashlib.sha256(code).digest()
        if self.f is None:
            os.makedirs(self.dir, exist_ok=True); self.f = open(os.path.join(self.dir, f'p{os.getpid()}.pk'), 'ab+')
        old = self.seen.get(key)
        if old is not None:
            if h == old[3]: return
            self.f.seek(old[0]); rec = self.f.read(old[1] + old[2])
            if rec == ctl + code: self.seen[key] = (old[0], old[1], old[2], h); return
            if (ctl, code) >= (rec[:old[1]], rec[old[1]:]): return
        kb = key.encode('ascii')
        self.f.seek(0, os.SEEK_END)
        self.f.write(HEAD.pack(len(kb))); self.f.write(kb); self.f.write(LENS.pack(len(ctl), len(code)))
        at = self.f.tell(); self.f.write(ctl); self.f.write(code); self.seen[key] = (at, len(ctl), len(code), h)

    def flush(self):
        if self.f is not None: self.f.flush()

    def close(self):
        if self.f is not None: self.f.close(); self.f = None


_W = {}
def writer(outdir):
    """同一进程、同一输出目录共用一个写端（进程池工作进程跨任务复用）"""
    k = (os.getpid(), os.path.abspath(outdir))
    if k not in _W: _W[k] = Writer(outdir)
    return _W[k]


def _records(path):
    """逐条产出 (键, 控制段起始偏移, 控制段长, 机器码长)；写到一半的尾巴不认"""
    size = os.fstat(path.fileno()).st_size if hasattr(path, 'fileno') else os.stat(path).st_size
    f = path if hasattr(path, 'fileno') else open(path, 'rb')
    try:
        off = 0
        while off + HEAD.size <= size:
            f.seek(off); (kl,) = HEAD.unpack(f.read(HEAD.size)); h = f.read(kl + LENS.size)
            if len(h) < kl + LENS.size: break
            cl, dl = LENS.unpack(h[kl:]); body = off + HEAD.size + kl + LENS.size; end = body + cl + dl
            if end > size: break
            yield f, h[:kl], body, cl, dl
            off = end
    finally:
        if f is not path: f.close()


def consolidate(outdir):
    """把 <抽取目录>/src/p*.pk 合成一份 p0.pk：同键取 (控制段, 机器码) 字节序最小的一份，记录按键的字节序排序。
    与并行度、进程号、写盘先后无关（原先读端按文件名 + 偏移先到者取，J 不同选中的内容就不同）。没有包时什么都不做。
    删各进程的包之前先关掉本进程对它们的全部打开（读句柄、写端）：Windows 上文件开着就删不掉（WinError 32），整步抽取作废，
    包里只剩直连抽取认得的着色器（12-13 实测一款 115 支只剩 3 支）。工作进程的写端随进程池退出已关。"""
    w = _W.pop((os.getpid(), os.path.abspath(outdir)), None)
    if w is not None: w.close()
    d = os.path.join(outdir, 'src')
    files = [p for p in sorted(glob.glob(os.path.join(glob.escape(d), '*.pk'))) if os.path.basename(p) != 'p0.tmp']
    if not files:
        return
    best = {}   # 键 -> (文件下标, 控制段偏移, 控制段长, 机器码长)：只记位置，重复时才读出来比
    hs = [open(p, 'rb') for p in files]
    try:
        for i, h in enumerate(hs):
            for _, k, body, cl, dl in _records(h):
                old = best.get(k)
                if old is None:
                    best[k] = (i, body, cl, dl); continue
                of = hs[old[0]]; of.seek(old[1]); orec = of.read(old[2] + old[3])
                h.seek(body); rec = h.read(cl + dl)
                if old[2] == cl and old[3] == dl and orec == rec: continue
                if (rec[:cl], rec[cl:]) < (orec[:old[2]], orec[old[2]:]): best[k] = (i, body, cl, dl)
        tmp = os.path.join(d, 'p0.tmp')
        with open(tmp, 'wb') as w:
            for k in sorted(best):
                i, body, cl, dl = best[k]
                h = hs[i]; h.seek(body)
                w.write(HEAD.pack(len(k))); w.write(k); w.write(LENS.pack(cl, dl)); w.write(h.read(cl + dl))
    finally:
        for h in hs: h.close()
    for p in files:
        if os.path.basename(p) != 'p0.pk' and os.path.exists(p): os.remove(p)
    os.replace(tmp, os.path.join(d, 'p0.pk'))


class Src:
    """读端：扫 <抽取目录>/src/*.pk 建表；get(key) → (code, ctl)，没有 → KeyError；keys() 全部键。
    同键多份时取的规则与 consolidate() 相同：(控制段, 机器码) 字节序最小的那份（读取时也照这条，不靠文件顺序）"""
    def __init__(self, xdir):
        self.loc = {}; self.files = []
        for i, p in enumerate(sorted(glob.glob(os.path.join(glob.escape(xdir), 'src', '*.pk')))):   # 目录名按字面量（#1009：游戏库在「[2]NS…」下，[2] 被当成字符类 → 一份 .pk 都找不到）
            self.files.append(open(p, 'rb')); f = self.files[-1]
            for _, k, body, cl, dl in _records(f):
                key = k.decode('ascii')
                old = self.loc.get(key)
                if old is not None:
                    of = self.files[old[0]]; of.seek(old[1]); orec = of.read(old[2] + old[3])
                    f.seek(body); rec = f.read(cl + dl)
                    if (rec[:cl], rec[cl:]) >= (orec[:old[2]], orec[old[2]:]): continue
                self.loc[key] = (i, body, cl, dl)

    def __contains__(self, key): return key in self.loc
    def __len__(self): return len(self.loc)
    def keys(self): return self.loc.keys()

    def get(self, key):
        i, o, cl, dl = self.loc[key]; f = self.files[i]; f.seek(o); ctl = f.read(cl); code = f.read(dl)
        return code, ctl

    def get_code(self, key): return self.get(key)[0]

    def close(self):
        for f in self.files: f.close()
