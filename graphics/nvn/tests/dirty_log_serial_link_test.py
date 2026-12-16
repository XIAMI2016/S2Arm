#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""回放核心对 nvn_dirty_log_serial 的弱引用，在生产链接里必须落到 nvn_dirty.c 的强定义上。

起因：回放核心（rp_draw_same.inc / rp_res.c / rp_buf.c / rp_draw.c）一直以弱符号调它，生产源码里却没有定义，
  链接器不报错、地址为空，调用方按「恒 0、settled=1」走，缺页日志空窗的防线整段失效，单测里的同名桩把这件事遮住了。
本测试直接核「生产链接解析到哪」，不靠单测桩：
  1. 源码清单：安卓 / 鸿蒙共用的直连核心清单（android/core-link/LinkSources.cmake 的 s2a_android_nvk_sources）
     同时含回放核心的调用方与 nvn_dirty.c，鸿蒙（ohos/native/CMakeLists.txt）取同一份清单、没有剔掉它们；
  2. 目标文件：nvn_dirty.c 按生产口径编（不带任何测试宏），nm 里 nvn_dirty_log_serial 是强定义的全局代码符号（T），不是弱定义 / 未定义；
  3. 链接：nvn_dirty.o 打进静态库（鸿蒙直连核心就是静态库），调用方照回放核心的写法弱引用它、强引用同文件的 nvn_dirty_now，
     链出的程序里弱引用非空、空闲时返回 (0, settled=1)；
  负对照：同一份源码删掉这个定义，第 2 步必须报「没有强定义」、第 3 步链出的程序必须报弱引用为空——证明本测试拦得住线上旧状态。

用法：python3 graphics/nvn/tests/dirty_log_serial_link_test.py
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
import weak_link_decl  # noqa: E402

CC = os.environ.get('CC', 'cc')
SYM = 'nvn_dirty_log_serial'
DIRTY = ROOT / 'graphics/nvn/gfx/nvn/nvn_dirty.c'
CALLERS = ('rp_draw.c', 'rp_res.c', 'rp_buf.c')   # rp_draw_same.inc 由 rp_draw.c 包含
# 生产口径：不带 S2A_TEST_*；位置无关 + 分函数段（安卓 / 鸿蒙直连核心的编法）
PROD_FLAGS = ['-O2', '-fPIC', '-ffunction-sections', '-fdata-sections', '-std=c11', '-D_DEFAULT_SOURCE',
              '-Wall', '-Wextra', '-Werror', '-I' + str(ROOT / 'runtime/include')]

CALLER_C = r'''
#include <stdint.h>
#include <stdio.h>
uint64_t nvn_dirty_log_serial(int *settled) __attribute__((weak));   /* 同回放核心的声明 */
uint64_t nvn_dirty_now(void);                                         /* 回放核心对同一目标文件的强引用（rp_draw_same.inc sm_env_now） */
int main(void) {
    printf("now=%llu\n", (unsigned long long)nvn_dirty_now());
    if (!nvn_dirty_log_serial) { puts("WEAK_NULL"); return 3; }
    int st = -1; const uint64_t s = nvn_dirty_log_serial(&st);
    printf("RESOLVED ser=%llu settled=%d\n", (unsigned long long)s, st);
    return s == 0 && st == 1 ? 0 : 4;
}
'''
# nvn_dirty.c 的宿主钩子（生产由 nvn_host_hooks.c / 原生层提供）：这里只要能链上
STUBS_C = r'''
void dm_fault_hook_register(int (*fn)(void *, int, void *)) { (void)fn; }
void dm_guest_write_prep_register(void (*fn)(void *, unsigned long)) { (void)fn; }
void dm_log(const char *fmt, ...) { (void)fmt; }
void *module_of(const void *p) { (void)p; return 0; }   /* 回写读时等问「pc 是不是游戏代码」 */
'''

fails = []


def red(msg):
    print('【红】' + msg, flush=True)
    fails.append(msg)


def cmake_function_sources(text, name):
    m = re.search(r'function\(\s*' + re.escape(name) + r'\b(.*?)\nendfunction\(\)', text, re.S)
    if not m:
        return None
    body = re.sub(r'#[^\n]*', '', m.group(1))
    return set(re.findall(r'[\w./${}-]+\.c\b', body))


def check_source_lists():
    ls = (ROOT / 'android/core-link/LinkSources.cmake').read_text(encoding='utf-8')
    srcs = cmake_function_sources(ls, 's2a_android_nvk_sources')
    if srcs is None:
        red('LinkSources.cmake 里找不到 s2a_android_nvk_sources')
        return
    want = {'../graphics/nvn/gfx/nvn/nvn_dirty.c'} | {'../graphics/nvn/replay/' + c for c in CALLERS}
    miss = sorted(want - srcs)
    if miss:
        red('直连核心清单缺 %s：调用方与 nvn_dirty.c 不在同一链接单元，弱引用会落空' % miss)
    else:
        print('源码清单：s2a_android_nvk_sources 同时含 %s 与 nvn_dirty.c' % '/'.join(CALLERS), flush=True)
    oh = (ROOT / 'ohos/native/CMakeLists.txt').read_text(encoding='utf-8')
    oh_nc = re.sub(r'#[^\n]*', '', oh)
    if not re.search(r'\bs2a_android_nvk_sources\s*\(', oh_nc):
        red('ohos/native/CMakeLists.txt 不再取 s2a_android_nvk_sources：鸿蒙链接单元要另核')
        return
    removed = set()
    for m in re.finditer(r'list\(\s*REMOVE_ITEM\s+s2a_direct_rel\b([^)]*)\)', oh_nc):
        removed |= set(m.group(1).split())
    bad = sorted(r for r in removed if r.endswith('nvn_dirty.c') or any(r.endswith('replay/' + c) for c in CALLERS))
    if bad:
        red('鸿蒙从直连核心清单剔掉了 %s' % bad)
    else:
        print('源码清单：鸿蒙取同一份清单，剔除项（%d 个）不含调用方与 nvn_dirty.c' % len(removed), flush=True)


def nm_kind(obj):
    """返回 SYM 在目标文件里的 nm 类型字母；没有则 None"""
    out = subprocess.run(['nm', str(obj)], capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[-1].lstrip('_') == SYM and parts[-1] in (SYM, '_' + SYM):
            return parts[-2]
    return None


def build_and_link(d, dirty_src, tag):
    """编 nvn_dirty（生产口径）→ 静态库 → 链调用方；返回 (nm 类型, 运行返回码, 输出)"""
    src = d / ('nvn_dirty_%s.c' % tag)
    src.write_text(dirty_src, encoding='utf-8')
    obj = d / ('nvn_dirty_%s.o' % tag)
    # 删掉定义的负对照里会剩下没用到的静态量：只对负对照放宽告警
    flags = PROD_FLAGS if tag == 'prod' else [*PROD_FLAGS, '-Wno-error', '-w']
    subprocess.run([CC, *flags, '-I' + str(DIRTY.parent), '-c', str(src), '-o', str(obj)], check=True)
    kind = nm_kind(obj)
    lib = d / ('libdirty_%s.a' % tag)
    subprocess.run(['ar', 'rcs', str(lib), str(obj)], check=True)
    exe = d / ('caller_%s' % tag)
    extra = weak_link_decl.u_flags([SYM]) if sys.platform == 'darwin' else []   # ld64 不认未定义弱引用：负对照要按名放行
    subprocess.run([CC, '-O1', '-o', str(exe), str(d / 'caller.o'), str(d / 'stubs.o'), str(lib), *extra, '-lpthread'], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    return kind, r.returncode, r.stdout


def main():
    check_source_lists()
    base = DIRTY.read_text(encoding='utf-8')
    if 'S2A_TEST' in ' '.join(PROD_FLAGS):
        raise SystemExit('生产口径不许带测试宏')
    with tempfile.TemporaryDirectory(prefix='dirty-serial-link-') as td:
        d = Path(td)
        (d / 'caller.c').write_text(CALLER_C, encoding='utf-8')
        (d / 'stubs.c').write_text(STUBS_C, encoding='utf-8')
        subprocess.run([CC, '-O1', '-std=c11', '-c', str(d / 'caller.c'), '-o', str(d / 'caller.o')], check=True)
        subprocess.run([CC, '-O1', '-std=c11', '-w', '-c', str(d / 'stubs.c'), '-o', str(d / 'stubs.o')], check=True)

        kind, rc, out = build_and_link(d, base, 'prod')
        if kind != 'T':
            red('生产口径的 nvn_dirty.o 里 %s 的 nm 类型是 %r，期望强定义 T' % (SYM, kind))
        else:
            print('目标文件：nvn_dirty.o 里 %s 为强定义（nm T）' % SYM, flush=True)
        if rc != 0 or 'RESOLVED ser=0 settled=1' not in out:
            red('静态库链接后弱引用没落到强定义：返回 %d，输出 %r' % (rc, out.strip()))
        else:
            print('链接：静态库里的强定义被弱引用取到，空闲返回 ser=0 settled=1', flush=True)

        print('【负对照开始】', flush=True)
        m = re.search(r'\nuint64_t nvn_dirty_log_serial\(int \*settled\) \{.*?\n\}\n', base, re.S)
        if not m:
            raise SystemExit('负对照锚点：找不到 %s 的定义（改了写法要同步本测试）' % SYM)
        gone = base[:m.start()] + '\n' + base[m.end():]
        kind, rc, out = build_and_link(d, gone, 'nodef')
        if kind == 'T':
            red('负对照：删掉定义后 nm 仍是 T（本测试判不出缺定义）')
        elif rc != 3 or 'WEAK_NULL' not in out:
            red('负对照：删掉定义后链出的程序没报弱引用为空：返回 %d，输出 %r' % (rc, out.strip()))
        else:
            print('  删掉定义（线上旧状态）：nm 类型 %r、链出程序弱引用为空 → 已拦住' % kind, flush=True)
        print('【负对照结束】', flush=True)

    if fails:
        print('FAIL: %d 项红' % len(fails))
        sys.exit(1)
    print('PASS: %s 生产链接落到强定义（源码清单 + 目标文件 + 静态库链接三层，负对照 1 个拦住）' % SYM)


main()
