#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Maxwell PRMT 四个发射入口：严格执行实际发射的 IR，与 PTX prmt 表独立期望逐项比对。
外层按 AGENTS 经过 mem_admit；默认 dshfn 编当前源码，DSH_CMP_DLL 可指定旧 DLL 负控。
CPU 检查不代替 cases.py 的 Mac GPU 读回。
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / 'graphics/tools/direct/tests'))
import dshfn
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
import dotnet_timeout  # noqa: E402  # dotnet build-class time limits start once the same-tree C# lock is held


def main():
    shader_dir = Path(dshfn.dll()).resolve().parent
    env = {**os.environ, 'DOTNET_PROCESSOR_COUNT': '1', 'S2A_CPU_GATE': '1'}
    with tempfile.TemporaryDirectory(prefix='prmt_ir_') as tmp:
        out = Path(tmp) / 'bin'
        cmd = [dshfn.dotnet(), 'build', str(HERE.parents[1] / 'tests/ampere_isa/prmt_ir.csproj'), '-c', 'Release', '-m:1',
               '-nodeReuse:false', '-p:BuildInParallel=false', '-p:UseSharedCompilation=false',
               '-p:ShaderDir=' + str(shader_dir), '-p:BaseIntermediateOutputPath=' + str(Path(tmp) / 'obj') + '/',
               '-o', str(out), '-v:q']
        subprocess.run(cmd, check=True, **dotnet_timeout.kw(cmd, 120, env))
        return dshfn.run_ir(out / 'dsh_cmp.dll', env)


if __name__ == '__main__':
    sys.exit(main())
