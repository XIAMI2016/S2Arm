#!/usr/bin/env python3
"""nvn_hmap 槽位 AoS（key 与 value 同一 stride）+ 控制字节（ctrl）的负对照：值读在键上 / 8 字节快路不比键 /
扩容丢值 / 通用路径不比键 / 删除不减项数 / 槽位访问器读错位置 / 删除回移不搬 ctrl / 扩容不重建 ctrl /
val_set 写 NULL 不清 ctrl / put 新槽不写 ctrl / 长键漏一个字 / 标签不带占用位，各改一处 t_hmap 必须红。
源码树不动：变异体复制到临时目录重编。
用法：python3 graphics/nvn/tests/hmap_aos_mutation_test.py
"""
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / 'tools'))
import cc_cache  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[3]
HEADER = REPO / 'graphics/nvn/gfx/nvn/nvn_hmap.h'
TEST = REPO / 'graphics/nvn/tests/t_hmap.c'

MUTANTS = [
    ('8 字节快路的 value 读在键上',
     'if (w == kw) { void *v; memcpy(&v, s + stride - sizeof v, sizeof v); return v; }',
     'if (w == kw) { void *v; memcpy(&v, s, sizeof v); return v; }'),
    ('8 字节快路不比键',
     'if (w == kw) {',
     'if (1) {'),
    ('扩容不搬旧槽',
     'memcpy(m->slots + (size_t)j * stride, s, stride);',
     '(void)s;'),
    ('通用路径不比键',
     'if (!memcmp(s, k, m->klen)) { void *v;',
     'if (1) { void *v;'),
    ('删除不减项数',
     'if (!m->ctrl[j]) { m->n--; return old; }',
     'if (!m->ctrl[j]) { return old; }'),
    ('槽位访问器读在键上',
     '''static inline void *nvn_hm_val_at(const nvn_hmap *m, uint32_t i) {
    void *v; memcpy(&v, m->slots + (size_t)i * nvn_hm_stride(m->klen) + nvn_hm_stride(m->klen) - sizeof v, sizeof v); return v;
}''',
     '''static inline void *nvn_hm_val_at(const nvn_hmap *m, uint32_t i) {
    return m->slots + (size_t)i * nvn_hm_stride(m->klen);
}'''),
    # 控制字节（ctrl）同步：每个写槽路径漏维护 ctrl，t_hmap 的逐槽校验必须红
    ('删除回移不搬控制字节',
     '        m->ctrl[i] = m->ctrl[j];\n',
     ''),
    ('扩容不重建控制字节（新槽 ctrl 留 0）',
     '        m->ctrl[j] = nvn_hm_tag(h);\n',
     ''),
    ('val_set 写 NULL 不清控制字节',
     'm->ctrl[i] = v ? nvn_hm_tag(nvn_hm_hash(s, m->klen)) : 0;',
     'if (v) m->ctrl[i] = nvn_hm_tag(nvn_hm_hash(s, m->klen));'),
    ('put 新槽不写控制字节',
     'm->ctrl[i] = tag; m->n++; return NULL;',
     'm->n++; return NULL;'),
    ('长键每组漏掉最后一个字',
     'for (unsigned i = 0; i < 64; i += 8) h = nvn_hm_mix(h, p + i);',
     'for (unsigned i = 0; i < 56; i += 8) h = nvn_hm_mix(h, p + i);'),
    ('标签不带占用位（哈希高位为 0 的键被当空槽）',
     'return (uint8_t)(0x80u | (uint32_t)(h >> 57));',
     'return (uint8_t)(uint32_t)(h >> 57);'),
]


def prepare(work: pathlib.Path, header: str) -> pathlib.Path:
    (work / 'nvn_hmap.h').write_text(header, encoding='utf-8')
    src = TEST.read_text(encoding='utf-8').replace('#include "../gfx/nvn/nvn_hmap.h"', '#include "nvn_hmap.h"')
    test = work / 't_hmap.c'
    test.write_text(src, encoding='utf-8')
    return test


def build(work: pathlib.Path, test: pathlib.Path, out: pathlib.Path):
    cmd = ['cc', '-O1', '-g', '-std=c11', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror', '-I', str(work), str(test), '-o', str(out)]
    return cc_cache.run(cmd, cwd=REPO, capture_output=True, text=True)


def main() -> int:
    base = HEADER.read_text(encoding='utf-8')
    with cc_cache.fixed_src_dir('hmap_aos_mut') as td:
        root = pathlib.Path(td)
        (root / 'base').mkdir()
        test = prepare(root / 'base', base)
        r = build(root / 'base', test, root / 'base' / 't_hmap')
        if r.returncode:
            print('本体编译失败', r.stderr[-400:])
            return 1
        r = subprocess.run([str(root / 'base' / 't_hmap')], capture_output=True, text=True, cwd=REPO)
        if r.returncode or '✓ t_hmap' not in r.stdout:
            print('本体未全绿：', r.stdout.strip()[-300:])
            return 1
        print('正对照：t_hmap 全绿', flush=True)
        print('【负对照开始】', flush=True)
        for i, (why, old, new) in enumerate(MUTANTS):
            if base.count(old) != 1:
                print('锚点不唯一：%s（%d）' % (why, base.count(old)))
                return 1
            work = root / ('mut%d' % i)
            work.mkdir()
            test = prepare(work, base.replace(old, new))
            r = build(work, test, work / 't_hmap')
            if r.returncode:
                print('%s：变异体编译失败（不算红）\n%s' % (why, r.stderr[-300:]))
                return 1
            try:
                r = subprocess.run([str(work / 't_hmap')], capture_output=True, text=True, cwd=REPO, timeout=60)
            except subprocess.TimeoutExpired:
                print('%s：t_hmap 60 秒没跑完（死循环，不算红：t_hmap 应在首个不一致处停下）' % why)
                return 1
            if r.returncode == 0 or '✗ t_hmap' not in r.stdout:
                print('%s：期望 ✗ t_hmap，实得 rc=%s 输出 %s' % (why, r.returncode, r.stdout.strip()[-200:]))
                return 1
            print('  %s：已拦住（t_hmap 红）' % why, flush=True)
        print('【负对照结束】', flush=True)
    print('PASS: nvn_hmap 槽位 AoS 共 %d 个变异体全部被 t_hmap 拦住' % len(MUTANTS))
    return 0


if __name__ == '__main__':
    sys.exit(main())
