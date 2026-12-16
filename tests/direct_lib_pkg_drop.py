#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：graphics/tools/direct/direct_lib.py graphics/tools/direct/dsh/batch/Build.cs
"""出库读完包记录即放抽取输入（direct_lib.pkg_dropper；12-12 Windows 出 iOS 中型款峰值超 O+L+2 的主因是抽取输入陪跑到整单结束）。期望按构造手写：
  ① 0.3 秒后写 marker → 1 秒内 5 处输入全删，旁边不在名单里的 merged/shader_map.tsv 留着
  ② 一直不写 marker、调用方 stop → 什么都不删
  ③ Build.cs 在 Packs.Clear 之后按 S2A_PKG_READ 写 marker（源码核：写在 Packs.Clear 那一行之后、Finish 之前）
  ④ 标记已写、包已删、出库随后失败 → 重跑起步清扫（recover）不出错、残目录照清
  （入车前手工核过：pkg_dropper 改成不删时 ① 判红）"""
import os, re, sys, tempfile, threading, time
HERE = os.path.dirname(os.path.abspath(__file__)); R = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(R, 'graphics/tools/direct')); import direct_lib
bad = []
def check(ok, what): print(('✓ ' if ok else '✗ ') + what); ok or bad.append(what)
with tempfile.TemporaryDirectory() as t:
    W = os.path.join(t, 'work.stage.1')
    dirs = [W + '/x', W + '/pkg', W + '/split', W + '/s2x', W + '/merged/pkg']
    for d in dirs: os.makedirs(d); open(d + '/a.bin', 'wb').write(b'x' * 64)
    open(W + '/merged/shader_map.tsv', 'w').write('k\n')
    mk = W + '/pkg.read'
    stop, th = direct_lib.pkg_dropper(mk, dirs, period=0.05)
    threading.Timer(0.3, lambda: open(mk, 'w').close()).start()
    end = time.time() + 1.5
    while time.time() < end and any(os.path.exists(d) for d in dirs): time.sleep(0.05)
    stop.set(); th.join(2)
    check(not any(os.path.exists(d) for d in dirs), f'① marker 写了 → 5 处抽取输入全删（还在 {[d for d in dirs if os.path.exists(d)]}）')
    check(os.path.isfile(W + '/merged/shader_map.tsv'), '① 名单外的 merged/shader_map.tsv 留着')
    W2 = os.path.join(t, 'work.stage.2'); d2 = [W2 + '/pkg']; os.makedirs(d2[0])
    stop, th = direct_lib.pkg_dropper(W2 + '/pkg.read', d2, period=0.05); time.sleep(0.3); stop.set(); th.join(2)
    check(os.path.isdir(d2[0]), '② 没有 marker → 不删')
    # ④ 标记已写、包已删、这次出库随后失败（work.stage 按失败留着看日志）→ 下次重跑起步清扫（recover）不因缺 x / pkg 出错，残目录照清；
    #   重跑是新进程、新的 work.stage.<进程号>，抽取在新目录里重做（direct_lib.py：没有 <产物根>/extract/ok 就抽到 $W/x）
    C = os.path.join(t, 'cache'); OUT = os.path.join(t, 'out'); os.makedirs(OUT)
    dead = os.path.join(C, 'work.stage.999999999'); os.makedirs(dead + '/merged'); open(dead + '/pkg.read', 'w').close(); open(dead + '/build.log', 'w').write('失败\n')
    try: direct_lib.recover(C, OUT); err = None
    except Exception as e: err = e
    check(err is None and not os.path.exists(dead), f'④ 标记已写、包已删、失败后重跑：起步清扫不出错（{err}）、残目录已清 {not os.path.exists(dead)}')
src = open(os.path.join(R, 'graphics/tools/direct/dsh/batch/Build.cs'), encoding='utf-8').read()
i = src.find('GuestBuild(); Packs.Clear(); var res = Finish();'); j = src.find('S2A_PKG_READ', i)
check(i >= 0 and 0 < j - i < 600 and re.search(r'File\.WriteAllText\(pkgRead', src[j:j + 200]), '③ Build.cs 在 Packs.Clear 之后按 S2A_PKG_READ 写 marker')
print(('✓' if not bad else '✗') + f' direct_lib_pkg_drop：不通 {len(bad)}'); sys.exit(1 if bad else 0)
