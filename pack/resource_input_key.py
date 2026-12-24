#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""资源内容键及根外派生摘要缓存；大文件仍只采首尾各64KiB。

已提交输入在一次阶段操作内保持不变。--clone-result只接root_begin的
成功输出；生产由roots.sh在暴露新根/写owner之前统一迁移，不接受任意目录作克隆证明。
"""
import os as _pw_os, sys as _pw_sys; _pw_sys.path.append(_pw_os.path.join(_pw_os.path.dirname(_pw_os.path.abspath(__file__)), '..', 'tools')); from pool_workers import env_jobs  # noqa: E402  核数 / 进程池路数唯一来源（tools/pool_workers.py，#1332）
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tempfile

# 仓库里唯一的 RomFS 遍历（graphics/nvn/tools/romfs_list.py）
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'graphics' / 'nvn' / 'tools'))
import romfs_list
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from progress import Ticker   # 出包进度（tools/progress.py，不进阶段键）
sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    import hdd_mode   # 外接机械盘模式：默认关，打开后才改散文件路数并给读盘记账
except ImportError:   # 单测假仓库只拷了本文件：模式不存在，调度与改前相同
    class hdd_mode:
        charge = staticmethod(lambda *a, **k: 0)
        scan_workers = staticmethod(lambda n: n)
        note_scan = staticmethod(lambda *a, **k: None)

BLOCK = 64 * 1024
SHARED = os.environ.get('S2A_CONSUME') == '1'   # 一键出包 --consume：产物根里不可变输入可以是软链（见 inventory）；没设照旧拒绝软链
SCHEMA = 2
HELPER_SHA = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()


def signature(info):
    return [info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns,
            info.st_ctime_ns, stat.S_IFMT(info.st_mode)]


def inventory(root):
    if not stat.S_ISDIR((root / 'exefs').lstat().st_mode):
        raise ValueError('exefs is not a directory')
    main = (root / 'exefs/main').lstat()
    if not stat.S_ISREG(main.st_mode):
        raise ValueError('main is not a regular file')
    entries = {'exefs/main': signature(main)}
    pending = []
    for top in ('romfs', 'aoc'):
        base = root / top
        try:
            info = base.lstat()
        except FileNotFoundError:
            # RomFS 不落散文件（11-16）：目录不在、旁边有 <目录>.std 标准镜像 → 成员从镜像盘点（romfs_list），名字 / 大小 / 抽样字节与目录形态相同，键不变
            if romfs_list.image_of(base) is not None:
                pending.append((str(base), top))
                continue
            if top == 'romfs':
                raise
            continue
        # 产物根的 romfs 可以是指向本款 RomFS 共享存储的相对软链（pack/roots.sh _root_romfs_link 同一判法）：
        # 只认 ../.romfs_store/<本款>/<身份>、身份目录是真目录；其余软链照旧拒绝
        if stat.S_ISLNK(info.st_mode) and top == 'romfs':
            link = os.readlink(base)
            store = f'../.romfs_store/{root.name.split("@")[0]}/'
            ident = link[len(store):] if link.startswith(store) else ''
            target = root.parent / '.romfs_store' / root.name.split('@')[0] / ident
            if not ident or '/' in ident or ident.startswith('.') or target.is_symlink() or not target.is_dir():
                raise ValueError('romfs link is not this title\'s RomFS store')
        elif not stat.S_ISDIR(info.st_mode):
            raise ValueError('resource root is not a directory')
        pending.append((str(base), top))
    for folder, relative in pending:
        # 盘点经 graphics/nvn/tools/romfs_list.py（仓库里唯一的 RomFS 遍历：scandir + lstat，每次调用都现盘点）；
        # 目录打不开 / lstat 失败照原先抛出，链接与特殊文件照原先拒绝
        tree = romfs_list.scan(folder)
        for error in tree.errors.values():
            raise error
        image = tree.image.path if tree.image is not None else None
        for child in tree.entries:
            if child.lstat_error is not None:
                raise child.lstat_error
            info = child.lstat
            name = relative + '/' + child.rel
            if stat.S_ISLNK(info.st_mode) and SHARED and image is None:
                # 一键出包 --consume：产物根 aoc/ 里是指向解包那一份的绝对软链（clonedir --link）——按它指向的普通文件算（签名、字节都取目标）
                info = os.stat(child.path)
                if not stat.S_ISREG(info.st_mode):
                    raise ValueError('shared resource link does not point to a regular file')
            if stat.S_ISDIR(info.st_mode):
                continue
            elif stat.S_ISREG(info.st_mode):
                entries[name] = signature(info) if image is None else image_signature(image, info.st_size)
            else:
                raise ValueError('resource is not a regular file or directory')
    return dict(sorted(entries.items(), key=lambda row: os.fsencode(row[0])))


def inventories(*roots):
    """几个根同时盘点（各自一棵 scandir + lstat，线程里等盘、不占解释器）：克隆交接要同时看源与新根"""
    with ThreadPoolExecutor(max_workers=len(roots)) as pool:
        return list(pool.map(inventory, roots))


def memo_path(root):
    root = Path(root).resolve(strict=True)
    info = root.stat()
    return root.parent / '.resource-input-cache' / f'{info.st_dev}-{info.st_ino}.json'


def encoded(payload):
    return json.dumps(payload, sort_keys=True, ensure_ascii=True, separators=(',', ':')).encode()


def load_memo(root, raw=None):
    try:
        wrapper = json.loads(memo_path(root).read_text() if raw is None else raw)
        payload = wrapper['payload']
        if wrapper['checksum'] != hashlib.sha256(encoded(payload)).hexdigest():
            return None
        if payload.get('kind') != 's2arm-resource-input-key' or payload['schema'] != SCHEMA or payload['block'] != BLOCK or payload.get('helper_sha') != HELPER_SHA:
            return None
        key = payload['key']
        if len(key) != 16 or len(bytes.fromhex(key)) != 8:
            return None
        for name, entry in payload['entries'].items():
            if len(entry['signature']) != 6 or not all(isinstance(x, int) for x in entry['signature']):
                return None
            if len(entry['digest']) != 64 or len(bytes.fromhex(entry['digest'])) != 32:
                return None
        return payload
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return None


def save_memo(root, entries, key):
    path = memo_path(root)
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = {'kind': 's2arm-resource-input-key', 'schema': SCHEMA, 'block': BLOCK, 'helper_sha': HELPER_SHA, 'entries': entries, 'key': key}
    wrapper = {'payload': payload, 'checksum': hashlib.sha256(encoded(payload)).hexdigest()}
    fd, temp = tempfile.mkstemp(prefix='.resource-', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as stream:
            stream.write(json.dumps(wrapper, ensure_ascii=True, separators=(',', ':')))
        os.replace(temp, path)
        # 根轮转只留少数版本；仅回收本协议生成且对应目录inode已不在的派生memo。
        live = {f'{info.st_dev}-{info.st_ino}.json' for directory in root.parent.iterdir()
                if directory.is_dir() for info in [directory.stat()]}
        for previous in path.parent.glob('*.json'):
            if previous.name in live:
                continue
            try:
                wrapper_old = json.loads(previous.read_text())
                payload_old = wrapper_old['payload']
                if (payload_old.get('kind') == 's2arm-resource-input-key' and
                    wrapper_old['checksum'] == hashlib.sha256(encoded(payload_old)).hexdigest()):
                    previous.unlink(missing_ok=True)
            except (OSError, ValueError, KeyError, TypeError, AttributeError):
                pass  # 不清理不认识/无法核证的文件。
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


def title_memo_path(root):
    """同款跨根的摘要缓存（11-05 根修）：产物根重新克隆后目录 inode 变了、按根取的 memo 取不到，18.6 万文件全部重采约 8 分钟。
    按款（根名 @ 前）存一份「路径 → 字节数 + mtime + 设备号 + inode + 摘要」，新根按 字节数 + mtime 相同、且设备号 + inode 与记录的不同
    （确是别的根里的另一份文件：克隆保留字节数与 mtime，inode / ctime 必变）复用摘要。同一份文件（inode 相同）不借：按根缓存坏了 / 换了工具版本时
    它可能已被原地改过，只能重采。"""
    root = Path(root).resolve(strict=True)
    return root.parent / '.resource-input-cache' / f'title-{root.name.split("@")[0]}.json'


def load_title_memo(root):
    try:
        wrapper = json.loads(title_memo_path(root).read_text())
        payload = wrapper['payload']
        if wrapper['checksum'] != hashlib.sha256(encoded(payload)).hexdigest():
            return {}
        if payload.get('kind') != 's2arm-resource-title-digests' or payload['schema'] != SCHEMA or payload['block'] != BLOCK or payload.get('helper_sha') != HELPER_SHA:
            return {}
        return {n: e for n, e in payload['entries'].items()
                if isinstance(e, list) and len(e) == 5 and all(isinstance(x, int) for x in e[:4]) and len(bytes.fromhex(e[4])) == 32}
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return {}


def save_title_memo(root, entries):
    """kind 与按根 memo 不同，save_memo 的过期回收不会删它；每次算完整份覆盖（只留本根现有成员）"""
    path = title_memo_path(root)
    payload = {'kind': 's2arm-resource-title-digests', 'schema': SCHEMA, 'block': BLOCK, 'helper_sha': HELPER_SHA,
               'entries': {n: [e['signature'][2], e['signature'][3], e['signature'][0], e['signature'][1], e['digest']] for n, e in entries.items()}}
    wrapper = {'payload': payload, 'checksum': hashlib.sha256(encoded(payload)).hexdigest()}
    fd, temp = tempfile.mkstemp(prefix='.resource-title-', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as stream:
            stream.write(json.dumps(wrapper, ensure_ascii=True, separators=(',', ':')))
        os.replace(temp, path)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


def image_signature(image, size):
    """镜像里的成员（没有自己的 inode / 时间）：设备、inode、修改 / 变更时间取镜像文件本身，大小取成员的；镜像换了或被改 → 签名变 → 重采"""
    info = os.stat(image)
    return [info.st_dev, info.st_ino, size, info.st_mtime_ns, info.st_ctime_ns, stat.S_IFREG]


def read_digest(path, expected, full, image=None):
    """image：成员在 RomFS 镜像里时给镜像路径（内容经 romfs_list.open_file 从镜像读，前后核镜像文件的签名）"""
    h = hashlib.sha256()
    if image is None:
        opened, now = path.open('rb'), lambda stream: signature(os.fstat(stream.fileno()))
        settled = lambda: signature(path.stat())   # 跟随软链（--consume 的共享输入）；普通文件与 lstat 相同
    else:
        opened, now = romfs_list.open_file(path), lambda stream: image_signature(image, romfs_list.file_size(path))
        settled = lambda: image_signature(image, romfs_list.file_size(path))
    with opened as stream:
        if now(stream) != expected:
            raise OSError('resource changed before hashing')
        if full:
            while True:
                hdd_mode.charge('read', 1024 * 1024)
                data = stream.read(1024 * 1024)
                if not data:
                    break
                h.update(data)
        elif expected[2] <= 2 * BLOCK:
            hdd_mode.charge('read', 2 * BLOCK + 1)
            data = stream.read(2 * BLOCK + 1)
            if len(data) != expected[2]:
                raise OSError('resource changed while hashing')
            h.update(data)
        else:
            hdd_mode.charge('read', BLOCK)
            head = stream.read(BLOCK)
            if len(head) != BLOCK:
                raise OSError('short resource sample read')
            h.update(head)
            stream.seek(-BLOCK, 2)
            hdd_mode.charge('read', BLOCK)
            tail = stream.read(BLOCK)
            if len(tail) != BLOCK or stream.tell() != expected[2]:
                raise OSError('resource changed while hashing')
            h.update(tail)
        if now(stream) != expected or settled() != expected:
            raise OSError('resource changed while hashing')
    return h.hexdigest()



# 顺着读时，下一段在当前位置之后不远就连同中间一起读过去、不寻道：机械盘一次寻道约 10 ms ≈ 顺序读 1.2 MB（#3185）
GAP_READ = 1 << 20


class SeqReader:
    """镜像的一个不带缓冲的句柄，按偏移递增取段：前跳 ≤ GAP_READ 读穿过去（一次读请求），更远或回跳才 seek"""
    def __init__(self, f):
        self.f, self.pos, self.nbytes = f, None, 0

    def read_at(self, off, n):
        gap = off - self.pos if self.pos is not None else -1
        if 0 <= gap <= GAP_READ:
            hdd_mode.charge('read', gap + n)
            data = self.f.read(gap + n)[gap:]
            self.nbytes += gap + len(data)
        else:
            self.f.seek(off)
            hdd_mode.charge('read', n)
            data = self.f.read(n)
            self.nbytes += len(data)
        self.pos = off + len(data) if data else None   # 读不到（越界 / 被截短）→ 位置不明，下一段 seek
        return data


def read_span_digest(reader, image, start, expected):
    """镜像成员按数据偏移直接读（#3185）：抽样口径与 read_digest 相同（≤ 2 × BLOCK 整读，否则首尾各 BLOCK），摘要逐字节一样；
    前后核镜像签名，同 read_digest 的「changed before / while hashing」。reader 是调用方按偏移顺序走的同一个 SeqReader"""
    size = expected[2]
    if image_signature(image, size) != expected:
        raise OSError('resource changed before hashing')
    h = hashlib.sha256()
    if size <= 2 * BLOCK:
        data = reader.read_at(start, size)
        if len(data) != size:
            raise OSError('resource changed while hashing')
        h.update(data)
    else:
        head = reader.read_at(start, BLOCK)
        tail = reader.read_at(start + size - BLOCK, BLOCK)
        if len(head) != BLOCK or len(tail) != BLOCK:
            raise OSError('short resource sample read')
        h.update(head)
        h.update(tail)
    if image_signature(image, size) != expected:
        raise OSError('resource changed while hashing')
    return h.hexdigest()

SIG_FIELDS = ('设备', 'inode', '大小', '修改时间', '变更时间', '类型')


def sig_diff(a, b):
    return '、'.join(f for f, x, y in zip(SIG_FIELDS, a, b) if x != y) or '签名前后一致、读到的长度不符'


def read_current(path, full, image=None):
    """照当前字节算摘要（与 read_digest 读同样的字节：exefs/main 整份、≤128 KiB 整份、其余首尾各 64 KiB），不核签名：签名一直在变时用"""
    h = hashlib.sha256()
    with (romfs_list.open_file(path) if image is not None else path.open('rb')) as stream:
        size = romfs_list.file_size(path) if image is not None else os.fstat(stream.fileno()).st_size
        if full or size <= 2 * BLOCK:
            for data in iter(lambda: stream.read(1024 * 1024), b''):
                h.update(data)
        else:
            h.update(stream.read(BLOCK)); stream.seek(-BLOCK, 2); h.update(stream.read(BLOCK))
    return h.hexdigest()


def resource_key(root, *, handoff=False):
    root = Path(root).resolve(strict=True)
    current = inventory(root)
    memo = load_memo(root)
    old = memo['entries'] if memo else {}
    if memo and set(old) == set(current) and all(old[n]['signature'] == sig for n, sig in current.items()):
        if handoff:
            publish_once(root, memo['key'])
        return memo['key']  # 已验证全部成员/身份，不再读输入字节或重算汇总键。
    changed = [(name, sig) for name, sig in current.items()
               if name not in old or old[name]['signature'] != sig]
    images = {top: romfs_list.image_of(root / top) for top in ('romfs', 'aoc')}
    # 算键期间输入被改（11-29 010015100B514000：「resource changed while hashing」整单失败，那时同机还有 4 个作业）：按新签名重读，至多 3 次；
    #   还在变就照当前字节算、这次不写缓存（下次重算），打一行黄写明哪个文件哪几项变了——不挡出包（11-17 维护者：校验不过不拒绝），也不把一时的读数记进缓存
    notes = []
    def sample(row):
        name, sig = row
        image = images.get(name.split('/')[0])
        full = name == 'exefs/main'
        for _ in range(3):
            args = (root / name, sig, full) + ((image,) if image else ())
            try:
                return name, {'signature': sig, 'digest': read_digest(*args)}
            except OSError as e:
                if 'resource changed' not in str(e):
                    raise
                new = image_signature(image, romfs_list.file_size(root / name)) if image else signature((root / name).stat())
                notes.append(f'{name}（{sig_diff(sig, new)}）'); sig = new
        return name, {'signature': sig, 'digest': read_current(root / name, full, image)}
    entries = {name: old[name] for name, sig in current.items() if name in old and old[name]['signature'] == sig}
    # 本根 memo 里从没出现过的路径（新克隆的根、memo 按根目录 inode 取不到），再按同款摘要缓存：字节数 + mtime 都相同就复用
    #   （exefs/main 整份哈希、很小，始终重算）。本根 memo 里有、身份变了的（原地改字节再把 mtime 改回 / 替换）一律重采：
    #   同款缓存只证「别的根里有过这份内容」，证不了本根这份没被原地改过（审计 P1-54：大小 + 修改时间不变也得认出内容变，tests/pkg_key_inputs_test.sh）
    if changed:
        same = load_title_memo(root)
        hit = {name: {'signature': sig, 'digest': same[name][4]} for name, sig in changed
               if name != 'exefs/main' and name not in old and name in same and same[name][:2] == [sig[2], sig[3]] and same[name][2:4] != [sig[0], sig[1]]}
        entries.update(hit)
        changed = [row for row in changed if row[0] not in hit]
    # 进度（S2A_PROGRESS）：新解包 / 新克隆的根要逐个文件读首尾抽样（一款大作 4.8 万个文件约 6 GB、二十多秒），原先没有计数，界面在抽取开工前停半分钟
    workers = hdd_mode.scan_workers(min(env_jobs('S2A_JOBS'), max(1, len(changed))))
    tk = Ticker('游戏输入键', len(changed))
    # 镜像里的成员按数据偏移排、一个句柄顺着读（#3185：一款 18.6 万个文件在一个 26 GB 镜像里，原先按路径名 + 多线程并行读，
    #   外接机械盘上几乎每次都寻道，这一遍 106 分钟；本机历史整步中位 521 秒）。同 romfs_list._read_heads_image 的读法；
    #   读的时候被改（签名变）的那个退回 sample 照旧重试。散文件（目录形态）照旧多线程
    spans = {top: romfs_list.image_spans(image) for top, image in images.items() if image}
    seq, rest = {}, []
    for row in changed:
        top, _, rel = row[0].partition('/')
        span = spans.get(top, {}).get(rel) if row[0] != 'exefs/main' else None
        if span is None:
            rest.append(row)
        else:
            seq.setdefault(images[top], []).append((span[0], row))
    import time as _hdd_time
    t_seq = _hdd_time.monotonic(); seq_bytes = 0
    for image, rows in seq.items():
        with open(image, 'rb', buffering=0) as raw:
            stream = SeqReader(raw)
            for start, (name, sig) in sorted(rows, key=lambda x: x[0]):
                try:
                    entries[name] = {'signature': sig, 'digest': read_span_digest(stream, image, start, sig)}
                except OSError as e:
                    if 'resource changed' not in str(e):
                        raise
                    entries[name] = sample((name, sig))[1]
                tk.step()
            seq_bytes += stream.nbytes
    hdd_mode.note_scan('image', seq_bytes, _hdd_time.monotonic() - t_seq)
    t_rest = _hdd_time.monotonic()
    with ThreadPoolExecutor(max_workers=workers) as pool:
        for name, entry in pool.map(sample, rest):
            entries[name] = entry; tk.step()
    hdd_mode.note_scan('loose', sum(sig[2] for _, sig in rest), _hdd_time.monotonic() - t_rest)
    after = inventory(root)
    if set(after) != set(current):
        raise OSError('resource membership changed while hashing')
    notes += [f'{n}（{sig_diff(entries[n]["signature"], after[n])}，算完之后）' for n in after if after[n] != entries[n]['signature']]
    h = hashlib.sha256(b's2arm-resource-inputs-v1\0')
    h.update(bytes.fromhex(entries['exefs/main']['digest']))
    for name in current:
        if name == 'exefs/main':
            continue
        relative = os.fsencode(name)
        h.update(len(relative).to_bytes(8, 'little') + relative +
                 entries[name]['signature'][2].to_bytes(8, 'little') + bytes.fromhex(entries[name]['digest']))
    key = h.hexdigest()[:16]
    if notes:   # 读数不稳：键照用，不写缓存（下次重算）
        print(f'【黄】游戏输入在算键时被改动（{len(notes)} 处，如 {"；".join(sorted(set(notes))[:3])}）：本次键照算、不写缓存，下次重算', file=sys.stderr)
        return key
    save_memo(root, entries, key)
    save_title_memo(root, entries)
    if handoff:
        publish_once(root, key)
    return key


def inherit_cache(source, target, expected_key=None, before_owner=False):
    """内部克隆交接：source固定为已算KR的不可变根，target尚未交给阶段写入。

    普通外部目录不得调用此协议；生产只在roots.sh内部刚完成真实克隆时调用。
    缺快照/发生并发输入变化均报错，不把元数据近似当成内容证明。
    """
    source, target = Path(source).resolve(strict=True), Path(target).resolve(strict=True)
    memo = load_memo(source)
    if not memo or (expected_key is not None and memo['key'] != expected_key):
        raise ValueError('fixed source input snapshot is unavailable')
    if target.parent != source.parent:
        raise ValueError('not a same-parent clone handoff')
    before, after = inventories(source, target)
    if before_owner:
        # roots.sh紧接clonedir，在.root_pid和调用方可见之前调用；源为不可变现行。
        # replay也在重放路径写入前交接，随后输入写入仍由逐文件ctime使摘要失效。
        if not target.name.endswith(('.tmp', '.tmp.rb')) or (target / '.root_pid').exists():
            raise ValueError('not an unpublished root clone')
    else:
        # 保留旧内部接口的标记/写入守卫，不能把已交给调用方的目录当刚克隆。
        if not target.name.endswith('.tmp') or (target / '.root_base').read_text().strip() != source.name:
            raise ValueError('not a root_begin clone handoff')
        handoff_ns = (target / '.root_pid').stat().st_mtime_ns
        if any(sig[4] > handoff_ns for sig in after.values()):
            raise ValueError('clone target was written after root_begin')
    if set(before) != set(memo['entries']) or set(after) != set(before):
        raise ValueError('clone input membership differs')
    for name, sig in before.items():
        if sig != memo['entries'][name]['signature'] or (after[name][2], after[name][3]) != (sig[2], sig[3]):
            raise ValueError('clone source snapshot changed')
    # 交接前复核两边没被并发改动。root_begin 刚克隆（before_owner）不复核：源是现行（阶段只写克隆、提交只换现行指向，不改旧版本），
    # 新根还没有持有者（上面已核 .tmp 名、没有 .root_pid），这段时间没有任何写者；复核两遍盘点在 Spare-host 上火纹约 11 秒、每个阶段一次（11-03 实测）
    if not before_owner and inventories(source, target) != [before, after]:
        raise OSError('source changed during clone handoff')
    entries = {name: {'signature': sig, 'digest': memo['entries'][name]['digest']} for name, sig in after.items()}
    save_memo(target, entries, memo['key'])


def publish_once(root, key):
    path = os.environ.get('S2A_RESOURCE_KEY_ONCE_FILE')
    if not path:
        return
    root = Path(root).resolve(strict=True)
    raw = memo_path(root).read_bytes()
    memo = load_memo(root, raw)
    if not memo or memo['key'] != key:
        raise ValueError('input snapshot changed before handoff')
    info = root.stat()
    line = f's2a-resource-once-v2\t{info.st_dev}:{info.st_ino}\t{key}\t{hashlib.sha256(raw).hexdigest()}\t{HELPER_SHA}\n'
    path = Path(path)
    fd, temp = tempfile.mkstemp(prefix='.resource-once-', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as stream:
            stream.write(line)
        os.replace(temp, path)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == '--root-clone':
        # 缓存只是加速；所有异常由roots.sh降级为空摘要，不影响真实克隆/阶段。
        source, target = sys.argv[2:]
        memo = load_memo(source)
        if memo:
            inherit_cache(source, target, memo['key'], before_owner=True)
    elif len(sys.argv) == 3 and sys.argv[1] == '--root-publish':
        # clone后调用方仍可能改main/romfs；只有提交完成且输入签名全同才能发快路径。
        root = Path(sys.argv[2]).resolve(strict=True)
        memo = load_memo(root)
        if memo and not (root / '.root_pid').exists():
            current = inventory(root)
            if set(current) == set(memo['entries']) and all(memo['entries'][n]['signature'] == sig for n, sig in current.items()):
                publish_once(root, memo['key'])
    elif len(sys.argv) == 4 and sys.argv[1] == '--clone-result':
        # 此时root_begin还未把W暴露给调用脚本；该脚本是唯一新根写者。
        target = sys.stdin.read().strip()
        inherit_cache(sys.argv[2], target, sys.argv[3])
        publish_once(target, sys.argv[3])
        print(target)
    elif len(sys.argv) == 2:
        print(resource_key(sys.argv[1], handoff=True))
    else:
        raise SystemExit('usage: resource_input_key.py ROOT | --clone-result SOURCE KEY < root_begin-output')
