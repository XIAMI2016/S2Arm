#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：graphics/tools/direct/direct_lib.py graphics/nvn/tools/gfx_api.py tests/direct_lib_vk_also_test.sh
# NVN 款另带 Vulkan（direct_lib.Lib.vk_also）：直接调它，gfx_api.py / vk_shaders.py / run_knowledge.py / nostall.py 用桩（不依赖 spirv-cross 与 Metal 编译器）。
#   期望手写：① 判成另带 → 临时输出目录 OS/vk/ 有表与库、输出目录的 keys.tsv 不碰（仍是 NVN 的键）、回一行「另带 Vulkan … SPIR-V 2 支」；
#   ② 判成不带 → 不调 vk_shaders.py、不出 vk/；③ vk_shaders.py 失败 → 不抛、回黄字、OS/vk/ 删掉；④ RomFS 没有 SPIR-V → 只出表头、回「只出表头」；
#   ⑤ 安卓目标 → 不判不出
set -eu
H=$(cd "$(dirname "$0")/.." && pwd)
python3 - "$H" <<'PY'
import os, pathlib, shutil, subprocess, sys, tempfile

repo = pathlib.Path(sys.argv[1])
with tempfile.TemporaryDirectory(prefix='direct vk also ') as td:
    t = pathlib.Path(td); fake = t / 'repo'; bindir = t / 'bin'; bindir.mkdir()
    for d in ('graphics/tools/direct', 'graphics/nvn/tools', 'tools', 'translator'): (fake / d).mkdir(parents=True, exist_ok=True)
    shutil.copy(repo / 'graphics/tools/direct/direct_lib.py', fake / 'graphics/tools/direct/direct_lib.py')
    for f in ('progress.py', 'pool_workers.py'): shutil.copy(repo / 'tools' / f, fake / 'tools' / f)
    shutil.copy(repo / 'graphics/nvn/tools/romfs_list.py', fake / 'graphics/nvn/tools/romfs_list.py')
    (fake / 'graphics/nvn/tools/gfx_api.py').write_text('import os, sys\nassert "--vk-also" in sys.argv\nprint(os.environ["VKX"])\n')
    (fake / 'graphics/tools/direct/run_knowledge.py').write_text('import os, sys\nos.makedirs(sys.argv[1], exist_ok=True)\n')
    (fake / 'tools/nostall.py').write_text('import os, sys\na=sys.argv[sys.argv.index("--")+1:]; os.execv(a[0], a)\n')
    (fake / 'translator/vk_shaders.py').write_text('''import os, pathlib, sys
open(os.environ["CALL_LOG"], "a").write(" ".join(a for a in sys.argv[1:] if a.startswith("--")) + "\\n")
if os.environ.get("VK_FAIL"): print("Vulkan 汇总：成功 0、失败 3"); sys.exit(2)
out = pathlib.Path(sys.argv[sys.argv.index("--ios") + 1]) / "vk"; out.mkdir(parents=True, exist_ok=True)
if "--header-only" in sys.argv: (out / "vk_shaders.tsv").write_text("# hdr\\n"); sys.exit(0)
(out / "vk_shaders.tsv").write_text("# hdr\\nk1\\tv\\t\\nk2\\tf\\t\\n"); (out / "vk_shaders.metallib").write_bytes(b"MTLB")
print("Vulkan 汇总：成功 2、失败 0")
''')
    os.symlink(shutil.which('true'), bindir / 'spirv-cross')
    def game(spv):
        g = t / ('game-spv' if spv else 'game-nospv')
        if not g.exists():
            (g / 'romfs/sh').mkdir(parents=True); (g / 'exefs').mkdir()
            (g / 'romfs/sh/a.bin').write_bytes((b'\x03\x02\x23\x07' if spv else b'NOPE') + b'\0' * 60)
        return g
    code = '''import sys
sys.path.insert(0, sys.argv[1])
import direct_lib
lib = direct_lib.Lib(sys.argv[2:4]); lib.TID = "0100000000000000"; lib.OS = sys.argv[4]; lib.DEG = sys.argv[5]
print("MSG=" + lib.vk_also()[0])
'''
    cases = [  # 名, VKX, 有 SPIR-V, 失败, 安卓, 期望：调用参数, 出表, 出库, 回字
        ('① 另带 → 出 vk/', '1\tstub', True, False, False, ['--ios'], True, True, '另带 Vulkan 0100000000000000：SPIR-V 2 支'),
        ('② 不带 → 不出', '0\tstub', True, False, False, [], False, False, 'MSG=\n'),
        ('③ 翻译失败 → 黄字、不抛', '1\tstub', True, True, False, ['--ios'], False, False, '🟡 另带 Vulkan 的着色器库没出：Vulkan 着色器离线翻译失败 rc=2'),
        ('④ 没有 SPIR-V → 只出表头', '1\tstub', False, False, False, ['--header-only --ios'], True, False, '只出表头'),
        ('⑤ 安卓目标 → 不判不出', '1\tstub', True, False, True, [], False, False, 'MSG=\n'),
    ]
    bad = 0
    for name, vkx, spv, fail, android, want_calls, want_tsv, want_lib, want_msg in cases:
        log = t / 'calls'; log.unlink(missing_ok=True)
        out = t / 'out'; os_ = t / 'out.stage'; cache = t / 'cache'
        for d in (out, os_, cache): shutil.rmtree(d, ignore_errors=True)
        out.mkdir(); os_.mkdir(); (out / 'keys.tsv').write_text('nvnkey\n')
        env = dict(os.environ, PATH=str(bindir) + os.pathsep + os.environ['PATH'], S2A_PY=sys.executable, S2A_DIRECT_CACHE=str(cache), CALL_LOG=str(log), VKX=vkx, J='1')
        env.pop('S2A_RUN_KNOWLEDGE', None); env.pop('S2A_DIRECT_TARGETS', None); env.pop('VK_FAIL', None)
        if fail: env['VK_FAIL'] = '1'
        if android: env['S2A_DIRECT_TARGETS'] = 'android'
        p = subprocess.run([sys.executable, '-c', code, str(fake / 'graphics/tools/direct'), str(game(spv)), str(out), str(os_), str(t / 'deg.tsv')], env=env, text=True, capture_output=True)
        calls = log.read_text().splitlines() if log.exists() else []
        tsv, lib = (os_ / 'vk/vk_shaders.tsv').is_file(), (os_ / 'vk/vk_shaders.metallib').is_file()
        keys = (out / 'keys.tsv').read_text()
        ok = p.returncode == 0 and calls == want_calls and tsv == want_tsv and lib == want_lib and want_msg in p.stdout and keys == 'nvnkey\n' and not (out / 'vk').exists()
        bad += not ok
        print(f'{"✓" if ok else "✗"} direct_lib_vk_also {name}：期望 rc=0、调用 {want_calls}、表 {want_tsv}、库 {want_lib}、keys.tsv 不动、回字含「{want_msg.strip()}」'
              f' → rc={p.returncode}、调用 {calls}、表 {tsv}、库 {lib}、keys.tsv {"不动" if keys == "nvnkey\n" else "被改"}、回字 {p.stdout.strip()[-160:]!r}{"" if ok else " stderr=" + p.stderr[-400:]}')
    sys.exit(1 if bad else 0)
PY
