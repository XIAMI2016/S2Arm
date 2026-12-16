#!/usr/bin/env python3
"""视频解码器析构补停解码线程（改写器 sdk_movie_stop，D-MSE6）契约：合成模块导出 movie::DecoderImpl 析构，核插入点与跳板。
期望字按 ARM 架构手编，不调改写器的编码宏。

  旧版形状（只停 [this, #0x10] 那个线程）→ 在汇合点插一段，原位换成 B：
    ldr x0, [x19]   F9400260
    cbz x0, +8      B4000040
    bl  ALooper::stop（与原来那次停同一个目标）
    原位那条（取数照搬；Finalize 调用重新算偏移）
    b   原位下一条
  汇合点：有视频消费者那段 → 它之后；没有 → 停完收消息线程之后。别的字一律不变
  新版形状（两个线程都停）→ 一个字不改、不记统计；this 不在 x19 / 停的不是 +0x10 那个 / 后面不放 [this, #0] → 不改、统计记 sdk_movie_skip，不算缺口
"""
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('corpus', ROOT / 'tests/rewrite_corpus/run.py')
corpus = importlib.util.module_from_spec(spec)
spec.loader.exec_module(corpus)
NAMES = {b'_ZN5movie11DecoderImplD1Ev': (0x700, 0x80), b'_ZN7android7ALooper4stopEv': (0x600, 4), b'_ZN5movie13NnMediaCommon8FinalizeEv': (0x610, 4)}
CONSUMER = """
      ldr x24, [x19, #0xe8]
      cbz x24, 2f
      mov x0, x24
      bl other
      str xzr, [x19, #0xe8]
2:
"""
OLD = dict(this='x19', slot='#0x10', consumer=CONSUMER, second='', join='ldr x8, [x19, #0x108]', drop='ldr x0, [x19]', stop='stop')
# 名字: (与 OLD 的差别, 期望：汇合点那条指令在函数里的序号 | None 不改, 统计)
CASES = {
    'consumer': ({}, 13, 'sdk_movie_stop'),
    'pair': (dict(join='ldp x9, x8, [x19, #0x100]'), 13, 'sdk_movie_stop'),
    'finalize': (dict(consumer='', join='bl fini'), 8, 'sdk_movie_stop'),
    'plt': (dict(stop='stub'), 13, 'sdk_movie_stop'),
    'both': (dict(second='ldr x0, [x19]\n cbz x0, 3f\n bl stop\n3:'), None, None),
    'this20': (dict(this='x20'), None, 'sdk_movie_skip'),
    'slot18': (dict(slot='#0x18'), None, 'sdk_movie_skip'),
    'nodrop': (dict(drop='ldr x0, [x19, #8]'), None, 'sdk_movie_skip'),
    'call': (dict(join='bl other'), None, 'sdk_movie_skip'),
}


def build(path, case):
    c = {**OLD, **CASES[case][0]}
    words = corpus.assemble('movie-' + case, f"""
      nop
.org 0x500   // 合成语料整体后移 0x100（同 rewrite_vib_test）：落在 0x600
stop:
      ret
.org 0x510
fini:
      ret
.org 0x520
other:
      ret
.org 0x530
stub:
      .long 0xB0000010   // adrp x16, 下一页（0x1000）
      ldr x17, [x16, #0x780]
      add x16, x16, #0x780
      br x17
.org 0x600
      stp x29, x30, [sp, #-0x20]!
      mov {c['this']}, x0
      mov x22, x19
      ldr x0, [x22, {c['slot']}]!
      cbz x0, 1f
      bl {c['stop']}
      str xzr, [x22]
      str xzr, [x22]
1:
{c['consumer']}
{c['second']}
      {c['join']}
      str x8, [x19, #0x110]
      {c['drop']}
      ldp x29, x30, [sp], #0x20
      ret
""")
    corpus.nso(words, {}, len(words) * 4, str(path))
    raw = bytearray(path.read_bytes())
    ro = 0x1100   # 文件里 .rodata 的位置，对应映像 0x1000
    struct.pack_into('<i', raw, ro + 4, 0x300)
    for k, (tag, value) in enumerate(((6, 0x1400), (5, 0x1600), (23, 0x1500), (2, 24), (0, 0))):
        struct.pack_into('<QQ', raw, ro + 0x300 + 16 * k, tag, value)
    at = 0x601
    for k, (name, (value, size)) in enumerate(NAMES.items(), 1):
        raw[ro + at:ro + at + len(name) + 1] = name + b'\0'
        struct.pack_into('<IBBHQQ', raw, ro + 0x400 + 24 * k, at - 0x600, 0x12, 0, 1, value, size)
        at += len(name) + 1
    struct.pack_into('<QQq', raw, ro + 0x500, 0x1780, 2 << 32 | 0x402, 0)   # 槽 0x1780 ← 第 2 个符号（ALooper::stop）
    path.write_bytes(raw)
    return list(struct.unpack_from('<32I', raw, 0x100 + 0x700))


def branch_to(at, w):
    d = w & 0x3FFFFFF
    return at + 4 * (d - ((d & 0x2000000) << 1))


def check(case, patched, orig, stdout):
    _, join, stat = CASES[case]
    got = list(struct.unpack_from('<32I', patched, 0x700))
    for s in ('sdk_movie_stop', 'sdk_movie_skip'):
        assert (s in stdout) == (s == stat), (case, s, stdout[-400:])
    if join is None:
        assert got == orig, (case, '不该改却改了')
        return
    at = 0x700 + 4 * join
    assert got[:join] + got[join + 1:] == orig[:join] + orig[join + 1:], (case, '插入点以外的字变了')
    assert got[join] >> 26 == 5, (case, hex(got[join]))
    ven = branch_to(at, got[join])
    body = struct.unpack_from('<5I', patched, ven)
    assert body[:2] == (0xF9400260, 0xB4000040), (case, [hex(x) for x in body])
    want = 0x630 if CASES[case][0].get('stop') == 'stub' else 0x600
    assert body[2] >> 26 == 0x25 and branch_to(ven + 8, body[2]) == want, (case, hex(body[2]))
    if orig[join] >> 26 == 0x25:
        assert body[3] >> 26 == 0x25 and branch_to(ven + 12, body[3]) == 0x610, (case, hex(body[3]))
    else:
        assert body[3] == orig[join], (case, hex(body[3]))
    assert body[4] >> 26 == 5 and branch_to(ven + 16, body[4]) == at + 4, (case, hex(body[4]))


def main():
    native, n = Path(os.environ['REW']).resolve(), 0
    with tempfile.TemporaryDirectory(prefix='rewrite-movie-') as tmp:
        src, out = Path(tmp) / 'subsdk0.nso', Path(tmp) / 'out'
        try:
            for case in CASES:
                orig = build(src, case)
                for target in ('apple', 'android'):
                    shutil.rmtree(out, ignore_errors=True)
                    r = subprocess.run([str(native), str(src), str(out), 'subsdk0'], env=dict(os.environ, S2A_TARGET=target),
                                       capture_output=True, text=True, timeout=60)
                    assert r.returncode == 0 and not r.stderr, (case, target, r.stdout[-600:], r.stderr)
                    check(case, (out / 'subsdk0.patched.bin').read_bytes(), orig, r.stdout)
                    n += 1
        finally:
            shutil.rmtree(corpus.T, ignore_errors=True)
    print(f'视频解码器析构补停线程：{n} 组（{len(CASES)} 种形状 × 苹果 / 安卓）全部符合')


if __name__ == '__main__':
    main()
