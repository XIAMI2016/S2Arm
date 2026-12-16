#!/usr/bin/env python3
"""逐款表按函数指纹跨版本匹配（runtime/fix、runtime/fps 的 match/<程序号>.tsv）。

精确表 runtime/{fix,fps}/<main 构建号前 16 位>.tsv 只对一个构建号生效；游戏一更新就得逐版本重找。
指纹规则记「改哪个函数的第几个字」，出包时在这一版的 main 里按函数指纹找到同一个函数，再展开成精确行交改写器，
改写器（runtime/rewriter/rewriter.c fix_rows / fps_rows）一行不改。思路同 seedds/nxnative dm/tools/nso_match.py（MIT）。

指纹：
  函数边界只认 main 自带的 eh_frame（.eh_frame_hdr 二分表），不猜边界。
  函数体逐字归一化，只掩与地址有关的位：跳出本函数的 b / bl / b.cond / cbz / cbnz / tbz / tbnz 的偏移位，
  adrp 的页号位（及其后 8 条内以它为基址的 add / ldr / str 低 12 位），跳出本函数的 adr、字面量 ldr 的偏移位；
  函数内跳转、常量、寄存器、结构体偏移原样保留。sha256(归一化字) 为函数体摘要。
  指纹 = sha256(函数体摘要 + 每个跳出点（偏移、被调者）)：被调者是有边界的函数记（大小、函数体摘要），
  是导入记符号名，是 svc 包装（svc #n; ret）记调用号；都不是 → 这个函数不能当锚点（MatchError）。

规则文件（runtime/fix/match/<程序号>.tsv、runtime/fps/match/<程序号>.tsv）：
  group <组名>                         组内的函数要么全部恰好命中一个、全部核过原字，要么整组不打
  checked <bid16> [<bid16> …]          这一组在哪些构建号上人核过（缺陷修补类只在这些构建号上打；帧率 / 步长类命中即打）
                                       例外：组里每一行都是「可重入锁包一次原调用」（_is_lock_row：原字 bl:@ 跟被调函数走、体字逐字等于 LOCK_BODY）→
                                       命中即打、不看 checked。这类行不改游戏任何指令语义，只让调用依次进；同线程重入直接进（不会自锁），
                                       所以正确性不靠「这一版里够不着重入」的人核。derive 生成这类组时不写 checked
  source <来源> [<提交>]               这一组来自社区实测（目前只有 nxnative，tools/nxn_rules.py 生成）：缺陷修补也在「指纹唯一命中 + 原字逐字全对 + 一组全有全无」
                                       时就打，日志标「社区实测」（维护者 11-29 定）；没有 source 的是我方规则，仍按 checked
  match <规则名> <模块> <函数大小> <指纹> 定位一个函数；后面的 c 行属于它
                                       指纹写 nxn:<sha256> 时按 nxnative 的口径算（pack/nxn_match.py，要 capstone；本机没有 → 整组不适用）
  c <模块> +<相对偏移> <种类> <原字> …   同精确表 c 行，偏移相对函数起点；跳板体里 bl:@<规则名>+<相对偏移> 换算成模块偏移
  end                                  组结束
  when fix <组名>                      （只帧率表）文件里的非 c 行（build / present / speed / slot …）只在这一修补组打上时随包
  其余非 c 行（帧率表的 present / speed / slot / present30）原样带进展开结果；build 行由展开时写本构建号。
  w 行（数据段地址）不支持：要跨版本换算得另解 adrp 配对，带 w 行的表留在精确表。

匹配不唯一不猜：0 个命中 → 这一组在本版不适用（记一行黄）；≥2 个 → 打红、整组不打；
定位后原字有一处不符 → 打红、整组不打（指纹相同字却不同，要人查）。
精确表优先：本构建号有精确表就用精确表，同类的 match 不展开。

用法：
  fn_match.py derive <精确表.tsv> <exefs/main> [--out <match.tsv>]   从精确表生成规则（只给本版本的 main），并核展开后逐字一致
  fn_match.py expand <match.tsv> <exefs/main> --kind fix|fps [--out <表>]
  fn_match.py tables <程序号> <exefs/main> <工作目录>                   出包用：打印「fix\\t<路径或 ->」「fps\\t<路径或 ->」，过程写标准错误
"""
import bisect
import hashlib
import re
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'graphics/nvn/tools'))


class MatchError(ValueError):
    pass


def _signed(n, bits):
    return n - (1 << bits) if n & (1 << (bits - 1)) else n


def _relative(w):
    """直接跳转：(偏移位掩码, 有符号字节位移)；不是 → None"""
    if w & 0x7c000000 == 0x14000000: return 0x03ffffff, _signed(w & 0x3ffffff, 26) * 4        # b / bl
    if w & 0xff000010 == 0x54000000 or w & 0x7e000000 == 0x34000000:                          # b.cond / cbz / cbnz
        return 0x00ffffe0, _signed((w >> 5) & 0x7ffff, 19) * 4
    if w & 0x7e000000 == 0x36000000: return 0x0007ffe0, _signed((w >> 5) & 0x3fff, 14) * 4    # tbz / tbnz
    return None


def load_nso(path):
    """exefs/main（NSO）→ (内存映像, 代码段末尾, 构建号十六进制)"""
    import nso_image   # 按段现读的共用加载器（graphics/nvn/tools）；映像是 bytearray
    try:
        img, h = nso_image.load(path)
    except nso_image.NotNso:
        raise MatchError(f'{path} 不是 NSO') from None
    return img, h.segs[0][1] + h.segs[0][2], h.build_id[:16].hex()


class Image:
    def __init__(self, img, text_end):
        self.img, self.text_end = img, min(text_end, len(img))
        self.functions = self._eh_frame()
        self.starts = sorted(self.functions)
        self._bodies, self._fps, self._imports = {}, {}, None

    def _eh_frame(self):
        img = self.img
        m0 = struct.unpack_from('<I', img, 4)[0]
        if img[m0:m0 + 4] != b'MOD0': raise MatchError('没有 MOD0，读不了函数边界')
        ehs = m0 + struct.unpack_from('<i', img, m0 + 16)[0]
        _, penc, cenc, tenc = img[ehs:ehs + 4]
        if (penc, cenc, tenc) != (0x1b, 0x03, 0x3b): raise MatchError(f'eh_frame_hdr 编码 {penc:#x} {cenc:#x} {tenc:#x} 不认')
        out = {}
        for i in range(struct.unpack_from('<I', img, ehs + 8)[0]):
            loc, fde = struct.unpack_from('<ii', img, ehs + 12 + i * 8)
            loc, fde = loc + ehs, fde + ehs
            pc0 = fde + 8 + struct.unpack_from('<i', img, fde + 8)[0]
            size = struct.unpack_from('<I', img, fde + 12)[0]
            if pc0 != loc or loc % 4 or size % 4 or not 0 <= loc < loc + size <= self.text_end: continue
            if loc in out and out[loc] != size: raise MatchError(f'{loc:#x} 处函数边界冲突')
            out[loc] = size
        if not out: raise MatchError('eh_frame 里没有函数')
        return out

    def containing(self, off):
        i = bisect.bisect_right(self.starts, off) - 1
        if i >= 0 and off < self.starts[i] + self.functions[self.starts[i]]: return self.starts[i]
        return None

    def word(self, off):
        return struct.unpack_from('<I', self.img, off)[0]

    def body(self, start):
        """(归一化后的函数体摘要, [(相对偏移, 跳出目标)])"""
        if start in self._bodies: return self._bodies[start]
        end = start + self.functions[start]
        words = list(struct.unpack_from(f'<{(end - start) // 4}I', self.img, start))
        norm, outs = words.copy(), []
        for i, w in enumerate(words):
            pc = start + i * 4
            rel = _relative(w)
            if rel:
                mask, delta = rel
                if not start <= pc + delta < end:
                    norm[i] &= ~mask & 0xffffffff
                    outs.append((i * 4, pc + delta))
                continue
            if w & 0x1f000000 == 0x10000000:   # adr / adrp
                imm = _signed(((w >> 29) & 3) | (((w >> 5) & 0x7ffff) << 2), 21)
                if w & 0x80000000 or not start <= pc + imm < end:
                    norm[i] &= 0x9f00001f
                if w & 0x80000000:   # adrp：其后以它为基址的 add / ldr / str 低 12 位是页内地址
                    rd = w & 31
                    for j in range(i + 1, min(i + 9, len(words))):
                        u = words[j]
                        if (u & 0xff800000 == 0x91000000 or u & 0x3b000000 == 0x39000000) and (u >> 5) & 31 == rd:
                            norm[j] &= ~0x3ffc00 & 0xffffffff
                            break
                        if _relative(u) or u & 0xfffffc1f == 0xd61f0000 or u == 0xd65f03c0: break   # 跳转 / br / ret
                        if u & 31 == rd and u & 0x9f000000 != 0x90000000 and u & 0x3b000000 != 0x39000000: break   # 目的寄存器被别的指令改写
                continue
            if w & 0x3b000000 == 0x18000000:   # 字面量 ldr
                if not start <= pc + _signed((w >> 5) & 0x7ffff, 19) * 4 < end:
                    norm[i] &= 0xff00001f
        digest = hashlib.sha256(struct.pack(f'<{len(norm)}I', *norm)).hexdigest()
        self._bodies[start] = digest, outs
        return digest, outs

    def _import_slots(self):
        """GOT 槽 → 导入符号名（DT_JMPREL 的 R_AARCH64_JUMP_SLOT）；读不出就空"""
        if self._imports is not None: return self._imports
        self._imports, img = {}, self.img
        try:
            m0 = struct.unpack_from('<I', img, 4)[0]
            dyn = m0 + struct.unpack_from('<i', img, m0 + 4)[0]
            tags = {}
            for pos in range(dyn, min(len(img) - 15, dyn + 4096 * 16), 16):
                tag, val = struct.unpack_from('<qQ', img, pos)
                if tag == 0: break
                tags[tag] = val
            if tags.get(20) != 7: return self._imports            # DT_PLTREL 须为 DT_RELA
            for pos in range(tags[23], tags[23] + tags[2], 24):    # DT_JMPREL, DT_PLTRELSZ
                slot, info, _ = struct.unpack_from('<QQq', img, pos)
                if info & 0xffffffff != 1026: continue             # R_AARCH64_JUMP_SLOT
                name = struct.unpack_from('<I', img, tags[6] + (info >> 32) * 24)[0] + tags[5]   # DT_SYMTAB, DT_STRTAB
                self._imports[slot] = img[name:img.index(0, name)].decode('utf-8', 'replace')
        except (KeyError, ValueError, IndexError, struct.error):
            self._imports = {}
        return self._imports

    def import_stub(self, name):
        """导入函数 name（C++ 改编名）在本模块里的 PLT 跳板偏移；没导入 → None"""
        names = set(self._import_slots().values())
        if name not in names: return None
        for at in range(0, self.text_end - 15, 4):
            if self.img[at + 12:at + 16] != b'\x20\x02\x1f\xd6': continue   # br x17
            try: got = self._callee(at)
            except MatchError: continue
            if got == ('imp', name): return at
        return None

    def _callee(self, target):
        if target in self.functions:
            return ('f', self.functions[target], self.body(target)[0])
        if 0 <= target <= self.text_end - 16:
            a, b, c, d = struct.unpack_from('<4I', self.img, target)
            if a & 0xffe0001f == 0xd4000001 and b == 0xd65f03c0:   # svc #n; ret
                return ('svc', (a >> 5) & 0xffff)
            if a & 0x9f00001f == 0x90000010 and b & 0xffc003ff == 0xf9400211 and c & 0xffc003ff == 0x91000210 and d == 0xd61f0220:   # PLT 项
                page = (target & ~0xfff) + (_signed(((a >> 29) & 3) | (((a >> 5) & 0x7ffff) << 2), 21) << 12)
                name = self._import_slots().get(page + ((b >> 10) & 0xfff) * 8)
                if name: return ('imp', name)
        raise MatchError(f'被调者 {target:#x} 既没有函数边界也不是导入 / svc 包装')

    def fingerprint(self, start):
        if start not in self._fps:
            digest, outs = self.body(start)
            h = hashlib.sha256(digest.encode())
            for off, target in outs:
                h.update(f'|{off:x}:{self._callee(target)!r}'.encode())
            self._fps[start] = h.hexdigest()
        return self._fps[start]

    def find(self, size, prints):
        """大小为 size、指纹在 prints 里的全部函数起点（指纹算不出的函数不算命中）"""
        out = []
        for s, n in self.functions.items():
            if n != size: continue
            try:
                if self.fingerprint(s) in prints: out.append(s)
            except MatchError:
                pass
        return sorted(out)


def _bl_tokens(fields):   # 体字里的 bl:<偏移> 记号（第 5 列原字另算，见 _bl_word）
    return [i for i, f in enumerate(fields) if f.startswith('bl:') and i != 4]


def _bl_word(pc, target):
    return 0x94000000 | (((target - pc) >> 2) & 0x3ffffff)


# 修补表可重入锁跳板体字（runtime/fix/README.md「可重入锁」；锁在键页前 16 字节：+0 持有者线程指针、+8 重入层数）。{bl} = 被包的那次调用，与原字同一个被调函数。
# 取锁前先比持有者：是本线程 → 层数 +1 直接调；否则 ldaxr / stxr 把 0 换成本线程（等的时候 wfe）。调完：层数 > 0 → 减一，= 0 → stlr 放锁
LOCK_BODY = ('adrp:x16 d1004210 tid:x17 f9400209 eb11013f 540000a1 b9400a09 11000529 b9000a09 b40000ff d50320bf d503205f '
             'c85ffe09 b5ffffc9 c80a7e11 35ffffaa {bl} adrp:x16 d1004210 b9400a09 34000089 51000529 b9000a09 b400005f c89ffe1f').split()


def _is_lock_row(body):
    """规则 c 行是不是「可重入锁包原调用」：veneer、原字写 bl:@（按被调函数核）、体字逐字等于 LOCK_BODY 且包的是同一个被调函数"""
    return (len(body) > 5 and body[3] == 'veneer' and body[4].startswith('bl:@')
            and body[5:] == [body[4] if t == '{bl}' else t for t in LOCK_BODY])


def derive(table_text, img, bid16, module='main'):
    """精确表 → 规则文本（一组，checked = 本构建号）。表里每个改字点所在函数都要在本版本里指纹唯一"""
    rows, carry = [], []
    for line in table_text.splitlines():
        body = line.split('#', 1)[0].split()
        if not body: continue
        if body[0] == 'w': raise MatchError('w 行是数据段地址，指纹规则暂不支持：这张表留在精确表')
        if body[0] == 'build': continue
        if body[0] != 'c': carry.append(line.rstrip()); continue
        if body[1] != module: raise MatchError(f'只支持 {module} 模块的行：{line.strip()}')
        rows.append((line, body))
    if not rows: raise MatchError('表里没有 c 行，没有可当锚点的代码')
    funcs, out_rows = {}, []

    def anchor(off):
        s = img.containing(off)
        if s is None: raise MatchError(f'{off:#x} 不在任何有边界的函数里')
        if s not in funcs:
            fp = img.fingerprint(s)
            hits = img.find(img.functions[s], {fp})
            if hits != [s]: raise MatchError(f'{s:#x} 处函数在本版本里指纹不唯一（{len(hits)} 个），不能当锚点')
            funcs[s] = (f'f{s:x}', img.functions[s], fp)
        return s

    for line, body in rows:
        off = int(body[2], 16)
        s = anchor(off)
        fields = body[:]
        fields[2] = f'+{off - s:#x}'
        for i in _bl_tokens(fields):
            t = int(fields[i][3:], 16)
            ts = anchor(t)
            fields[i] = f'bl:@{funcs[ts][0]}+{t - ts:#x}'
        # 原字是 bl：被调函数一挪，这个字跨版本就变（01008DD013200000 1.1.0 → 1.2.x 同一处 bl 94001762 → 94001872），写死字在别的版本上必然「原字不符」。
        #   被调函数在本版指纹唯一时把原字写成 bl:@<规则>+<偏移>，展开时按那一版里定位到的地址算出应有的字再逐字核；不唯一就照旧写死字
        w = int(body[4], 16)
        if w & 0xfc000000 == 0x94000000:
            t = off + (_signed(w & 0x3ffffff, 26) << 2)
            try:
                ts = anchor(t)
                fields[4] = f'bl:@{funcs[ts][0]}+{t - ts:#x}'
            except MatchError:
                pass
        reason = line.split('#', 1)[1].strip() if '#' in line else ''
        out_rows.append((s, '\t'.join(fields) + (f'\t# {reason}' if reason else '')))
    lock = all(_is_lock_row(r.split('#', 1)[0].split()) for _, r in out_rows)
    text = [f'# 由 {bid16}.tsv 生成（pack/fn_match.py derive）：偏移相对函数起点，按函数指纹在别的版本里定位', f'group {bid16}',
            '# 全组都是可重入锁包原调用：命中即打，不写 checked（见本文件 LOCK_BODY）' if lock else f'checked {bid16}']
    for s in sorted(funcs):
        name, size, fp = funcs[s]
        text.append(f'match\t{name}\t{module}\t{size:#x}\t{fp}')
        text += [r for rs, r in out_rows if rs == s]
    text.append('end')
    return '\n'.join(text + carry) + '\n'


def parse(text):
    """规则文本 → {'groups': [...], 'carry': [...], 'when': 组名 | None}"""
    groups, carry, when, cur, rule = [], [], None, None, None
    for n, line in enumerate(text.splitlines(), 1):
        body = line.split('#', 1)[0].split()
        if not body: continue
        k = body[0]
        if k == 'group':
            if cur: raise MatchError(f'第 {n} 行：group 没有 end 就开了新组')
            cur = dict(name=body[1], checked=set(), rules=[])
        elif k == 'end':
            if not cur: raise MatchError(f'第 {n} 行：end 前没有 group')
            groups.append(cur); cur = rule = None
        elif k == 'source':
            if not cur or len(body) < 2: raise MatchError(f'第 {n} 行：source 要在组里，写 source <来源> [<提交>]')
            cur['source'] = ' '.join(body[1:])
        elif k == 'checked':
            if not cur: raise MatchError(f'第 {n} 行：checked 要在组里')
            cur['checked'] |= {b.lower()[:16] for b in body[1:]}
        elif k == 'match':
            if not cur: raise MatchError(f'第 {n} 行：match 要在组里')
            rule = dict(name=body[1], module=body[2], size=int(body[3], 16), prints=set(body[4:]), rows=[])
            cur['rules'].append(rule)
        elif k == 'c':
            if not rule: raise MatchError(f'第 {n} 行：c 行前没有 match')
            if not body[2].startswith('+'): raise MatchError(f'第 {n} 行：规则里的偏移要写成相对函数起点（+0x…）')
            rule['rows'].append((body, line.split('#', 1)[1].strip() if '#' in line else ''))
        elif k == 'when':
            if body[1:2] != ['fix'] or len(body) != 3: raise MatchError(f'第 {n} 行：只认 when fix <组名>')
            when = body[2]
        elif k == 'w':
            raise MatchError(f'第 {n} 行：w 行（数据段地址）规则里不支持')
        elif k == 'build':
            continue
        else:
            if cur: raise MatchError(f'第 {n} 行：组里只认 source / checked / match / c / end')
            carry.append(line.rstrip())
    if cur: raise MatchError('文件末尾组没有 end')
    return dict(groups=groups, carry=carry, when=when)


def _nxn_match():
    """同目录的 pack/nxn_match.py，按文件路径加载：本文件被作业层按文件路径加载（pack/jobs/rewrite_refresh.py _fn_match），那时 pack/ 不在模块搜索路径里，
    裸 import nxn_match 找不到，更新 / 推送重改写整单失败（D-E6VD）。做法同 pack/img.py _romfs_img"""
    import importlib.util
    mod = sys.modules.get('s2a_pack_nxn_match')
    if mod is None:
        spec = importlib.util.spec_from_file_location('s2a_pack_nxn_match', Path(__file__).resolve().parent / 'nxn_match.py')
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        sys.modules['s2a_pack_nxn_match'] = mod
    return mod


def find_any(img, size, prints):
    """按指纹找函数：nxn:<sha256> 用 nxnative 口径（pack/nxn_match.py），其余用我方口径；→ 起点列表，nxnative 口径算不了（没有 capstone）→ None"""
    own = {p for p in prints if not p.startswith('nxn:')}
    nx = {p[4:] for p in prints if p.startswith('nxn:')}
    hits = set(img.find(size, own)) if own else set()
    if nx:
        if getattr(img, '_nxn', None) is None:
            nxn_match = _nxn_match()
            try:
                img._nxn = nxn_match.NxnPrints(img)
            except nxn_match.NxnUnavailable:
                img._nxn = False
        if img._nxn is False: return None
        hits |= set(img._nxn.find(size, nx))
    return sorted(hits)


def expand(text, img, bid16, kind, fix_applied=()):
    """规则 → (精确表文本 | None, 已打的组名, 日志行)。kind = fix：只在 checked 的构建号上打；fps：命中即打"""
    spec, bid16 = parse(text), bid16.lower()[:16]
    lines, applied, log = [], [], []
    for g in spec['groups']:
        where, ok = {}, True
        for r in g['rules']:
            hits = find_any(img, r['size'], r['prints']) if r['module'] == 'main' else []
            if hits is None:
                ok = False; log.append(f'【黄】fn_match {g["name"]}/{r["name"]}：本机没有 capstone，算不了 nxnative 口径的指纹，整组不适用'); break
            if len(hits) != 1:
                ok = False
                log.append(f'【红】fn_match {g["name"]}/{r["name"]}：本版有 {len(hits)} 个函数指纹相同，不唯一、整组不打' if hits
                           else f'【黄】fn_match {g["name"]}/{r["name"]}：本版没找到（不是这段代码），整组不适用')
                break
            where[r['name']] = hits[0]
        if not ok: continue
        out = []
        for r in g['rules']:
            s = where[r['name']]
            for body, reason in r['rows']:
                off = s + int(body[2][1:], 16)
                fields = body[:]
                fields[2] = f'{off:#x}'
                for i in _bl_tokens(fields):
                    m = re.fullmatch(r'bl:@([^+]+)\+(0x[0-9a-f]+)', fields[i])
                    if not m or m.group(1) not in where: ok = False; log.append(f'【红】fn_match {g["name"]}：{fields[i]} 指向组外或写法不对'); break
                    fields[i] = f'bl:{where[m.group(1)] + int(m.group(2), 16):x}'
                if not ok: break
                want = body[4]
                if want.startswith('bl:@'):
                    m = re.fullmatch(r'bl:@([^+]+)\+(0x[0-9a-f]+)', want)
                    if not m or m.group(1) not in where: ok = False; log.append(f'【红】fn_match {g["name"]}：原字 {want} 指向组外或写法不对'); break
                    want = f'{_bl_word(off, where[m.group(1)] + int(m.group(2), 16)):08x}'
                    fields[4] = want
                if not 0 <= off <= img.text_end - 4 or img.word(off) != int(want, 16):
                    ok = False
                    have = f'{img.word(off):08x}' if 0 <= off <= img.text_end - 4 else '越界'
                    log.append(f'【红】fn_match {g["name"]}/{r["name"]}：{off:#x} 原字 {have}，规则要的是 {want}（{body[4]}；指纹相同字却不同），整组不打')
                    break
                out.append('\t'.join(fields) + (f'\t# {reason}' if reason else ''))
            if not ok: break
        if not ok: continue
        lock = all(_is_lock_row(b) for r in g['rules'] for b, _ in r['rows'])
        if kind == 'fix' and not g.get('source') and not lock and bid16 not in g['checked']:
            log.append(f'【黄】fn_match {g["name"]}：指纹在本版（{bid16}）命中，但这一版没核过；缺陷修补只报不打（人核后把 {bid16} 加进 checked）')
            continue
        lines += out; applied.append(g['name'])
        log.append(f'fn_match {g["name"]}：命中 {", ".join(f"{n}@{s:#x}" for n, s in where.items())}，打 {len(out)} 处'
                   + (f'（社区实测：{g["source"]}；指纹唯一命中、原字逐字全对）' if g.get('source') else '')
                   + ('（可重入锁类：命中即打，不看 checked）' if lock and bid16 not in g['checked'] else ''))
    carry = spec['carry']
    if spec['when'] is not None:
        if spec['when'] not in fix_applied:
            log.append(f'fn_match：帧率表跟随的修补组 {spec["when"]} 没打上，非 c 行不随包')
            carry = []
    if not lines and not carry: return None, applied, log
    head = [f'# 由 match 规则按函数指纹展开（pack/fn_match.py）：{", ".join(applied) or "只有随包行"}']
    return '\n'.join(head + ([f'build {bid16}'] if kind == 'fps' else []) + carry + lines) + '\n', applied, log


def step_only(path):
    """帧率表只有 build / speed 行（至少一行 speed）：游戏按实测帧时推进的款（键页槽由 runtime/src/fps.c 每次出图写），不放开帧率、不改指令，
    缺省口径也进包（pack/stage_rewrite.sh FT 同一规则）；带 c / w / slot 等行的我方帧率表只在内部对照口径 S2A_CAPS_OWN=1 进包"""
    rows = [line.split('#', 1)[0].split() for line in Path(path).read_text(encoding='utf-8', errors='replace').splitlines()]
    rows = [r for r in rows if r]
    return any(r[0] == 'speed' for r in rows) and all(r[0] in ('build', 'speed') for r in rows)


def tables(pid, main, work, repo=REPO):
    """出包挑表：(修补表路径 | None, 帧率表路径 | None, 日志行)。精确表优先；没有才展开 match 规则写进 work。
    构建号先只读 NSO 头；真要展开规则才解压 main（纯 Python 的 lz4 解码慢，精确表或没有规则的款不付这份钱）"""
    with open(main, 'rb') as f:
        head = f.read(0x50)
    bid16, log, img = head[0x40:0x48].hex(), [], None   # 同 stage_rewrite.sh：构建号取 main 头 0x40 起；NSO 格式只在要展开规则时核（load_nso）
    out, fix_applied = {}, ()
    for kind in ('fix', 'fps'):
        exact = Path(repo) / f'runtime/{kind}/{bid16}.tsv'
        rules = Path(repo) / f'runtime/{kind}/match/{pid.upper()}.tsv'
        if exact.is_file():
            out[kind] = exact
            if rules.is_file(): log.append(f'fn_match {kind}：本构建号有精确表 {exact.name}，规则不展开')
            continue
        out[kind] = None
        if not rules.is_file(): continue
        try:
            img = img or Image(*load_nso(main)[:2])
            text, applied, lg = expand(rules.read_text(encoding='utf-8'), img, bid16, kind, fix_applied)
        except MatchError as e:
            log.append(f'【红】fn_match {kind}：{e}'); continue
        log += lg
        if kind == 'fix': fix_applied = applied
        if text:
            p = Path(work) / f'fn_match_{kind}.tsv'
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding='utf-8')
            out[kind] = p
    return out['fix'], out['fps'], log


def main(argv):
    if len(argv) >= 3 and argv[0] == 'derive':
        data, text_end, bid = load_nso(argv[2])
        img, table = Image(data, text_end), Path(argv[1]).read_text(encoding='utf-8')
        text = derive(table, img, bid[:16])
        kind = 'fps' if Path(argv[1]).parent.name == 'fps' else 'fix'
        back, _, log = expand(text, img, bid[:16], kind)
        want = [l for l in (x.split('#', 1)[0].split() for x in table.splitlines()) if l and l[0] == 'c']
        have = [l for l in (x.split('#', 1)[0].split() for x in (back or '').splitlines()) if l and l[0] == 'c']
        norm = lambda rows: sorted(' '.join([r[0], r[1], f'{int(r[2], 16):#x}'] + [f.lower() for f in r[3:]]) for r in rows)
        if norm(want) != norm(have):
            print('\n'.join(log), file=sys.stderr)
            print('【红】derive：规则在原版本上展开与精确表不一致，不输出', file=sys.stderr); return 1
        if '--out' in argv: Path(argv[argv.index('--out') + 1]).write_text(text, encoding='utf-8')
        else: sys.stdout.write(text)
        print(f'derive：{len(want)} 行，展开后与精确表逐字一致', file=sys.stderr); return 0
    if len(argv) >= 3 and argv[0] == 'expand':
        data, text_end, bid = load_nso(argv[2])
        kind = argv[argv.index('--kind') + 1] if '--kind' in argv else 'fix'
        text, _, log = expand(Path(argv[1]).read_text(encoding='utf-8'), Image(data, text_end), bid[:16], kind)
        print('\n'.join(log), file=sys.stderr)
        if text is None: return 2
        if '--out' in argv: Path(argv[argv.index('--out') + 1]).write_text(text, encoding='utf-8')
        else: sys.stdout.write(text)
        return 0
    if len(argv) == 4 and argv[0] == 'tables':
        fix, fps, log = tables(argv[1], argv[2], argv[3])
        if log: print('\n'.join(log), file=sys.stderr)
        print(f'fix\t{fix or "-"}\nfps\t{fps or "-"}')
        return 0
    print(__doc__, file=sys.stderr)
    return 64


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except MatchError as e:
        print(f'【红】fn_match：{e}', file=sys.stderr); sys.exit(1)
