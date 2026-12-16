#!/bin/bash
# Maxwell ATOM.CAS（全局比较交换）：严格解释实际发射的 IR、模拟全局内存，期望按 PTX atom.global.cas 独立算（CPU 检查，不跑 GPU）。
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Shader/Instructions/InstEmitMemory.cs compat/tree/src/Ryujinx.Graphics.Shader/Instructions/InstEmit.cs compat/tree/src/Ryujinx.Graphics.Shader/Decoders/InstDecoders.cs tests/ampere_isa/atomcas_ir* tests/maxwell_atomcas_ir_test.sh
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
python3 "$H/tests/ampere_isa/atomcas_ir_test.py"
