#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --fs-depth-nocontraction
# 片元 DepthReplacing NoContraction 改写（android/native/direct/spirv_fs_depth_precise.h）的 spirv-val + Lavapipe + VVL 端到端闭环：
#   同一份未标 NoContraction 的 DepthReplacing FS（fma(x, -z, x) + z，n=50，z=0.5）：
#     - 原样跑 Lavapipe 必得 D16=0x9919 + EQUAL_FAIL（负对照，证明用例未空跑）；
#     - 经 s2a_spirv_fs_depth_precise 补丁后过 spirv-val --target-env vulkan1.1，跑 Lavapipe 得 D16=0x9918 + EQUAL_PASS；
#     - 10 类浮点算术 + 整数运算 + GLSL.std.450 FMax 合成模块补丁后过 spirv-val（验证整数与 FMax 不被误标）；
#     - 变异负控（撤掉 OpFAdd 的 NoContraction 覆盖）必须判红。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
out="$repo/build/vk-fs-depth-nocontraction"
mkdir -p "$out"
glslc=${GLSLC:-glslc}

# 1. Host unit test + CLI patcher
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror \
    -I "$repo/android/native/direct" -I "$repo/graphics/third_party/spirv_cross" \
    "$repo/android/tests/t_spv_fs_depth_precise.c" -o "$out/unit"
"$out/unit"

# 2. Assemble VS, EQUAL-FS, raw DepthReplacing FS (no NC), and all-10-opcodes + int FS
cat > "$out/vs.vert" <<'GLSL'
#version 450
layout(push_constant) uniform PC { uint z_bits; };
void main() {
    vec2 p = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);
    gl_Position = vec4(p, uintBitsToFloat(z_bits), 1.0);
}
GLSL
cat > "$out/fs_eq.frag" <<'GLSL'
#version 450
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(0.0, 1.0, 0.0, 1.0); }
GLSL
cat > "$out/fs_raw.spvasm" <<'SPV'
               OpCapability Shader
          %1 = OpExtInstImport "GLSL.std.450"
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %gl_FragDepth %outColor
               OpExecutionMode %main OriginUpperLeft
               OpExecutionMode %main DepthReplacing
               OpMemberDecorate %Ubo 0 Offset 0
               OpMemberDecorate %Ubo 1 Offset 4
               OpDecorate %Ubo Block
               OpDecorate %ubo DescriptorSet 0
               OpDecorate %ubo Binding 0
               OpDecorate %gl_FragDepth BuiltIn FragDepth
               OpDecorate %outColor Location 0
       %void = OpTypeVoid
       %func = OpTypeFunction %void
       %uint = OpTypeInt 32 0
        %int = OpTypeInt 32 1
      %float = OpTypeFloat 32
    %v4float = OpTypeVector %float 4
        %Ubo = OpTypeStruct %uint %float
    %ptr_ubo = OpTypePointer Uniform %Ubo
        %ubo = OpVariable %ptr_ubo Uniform
   %ptr_u_un = OpTypePointer Uniform %uint
   %ptr_f_un = OpTypePointer Uniform %float
  %ptr_f_out = OpTypePointer Output %float
 %ptr_v4_out = OpTypePointer Output %v4float
%gl_FragDepth = OpVariable %ptr_f_out Output
   %outColor = OpVariable %ptr_v4_out Output
      %int_0 = OpConstant %int 0
      %int_1 = OpConstant %int 1
   %c_inv255 = OpConstant %float 0.003921568859368563
      %c_0   = OpConstant %float 0.0
      %c_1   = OpConstant %float 1.0
    %c_red   = OpConstantComposite %v4float %c_1 %c_0 %c_0 %c_1
       %main = OpFunction %void None %func
      %entry = OpLabel
      %ptr_n = OpAccessChain %ptr_u_un %ubo %int_0
      %ptr_z = OpAccessChain %ptr_f_un %ubo %int_1
        %n_u = OpLoad %uint %ptr_n
          %z = OpLoad %float %ptr_z
        %n_f = OpConvertUToF %float %n_u
          %x = OpFMul %float %n_f %c_inv255
      %neg_z = OpFNegate %float %z
          %m = OpExtInst %float %1 Fma %x %neg_z %x
        %res = OpFAdd %float %m %z
               OpStore %gl_FragDepth %res
               OpStore %outColor %c_red
               OpReturn
               OpFunctionEnd
SPV
cat > "$out/fs_all_ops.spvasm" <<'SPV'
               OpCapability Shader
         %99 = OpExtInstImport "GLSL.std.450"
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %gl_FragDepth
               OpExecutionMode %main OriginUpperLeft
               OpExecutionMode %main DepthReplacing
               OpDecorate %gl_FragDepth BuiltIn FragDepth
       %void = OpTypeVoid
       %func = OpTypeFunction %void
      %float = OpTypeFloat 32
    %v2float = OpTypeVector %float 2
        %int = OpTypeInt 32 1
  %ptr_f_out = OpTypePointer Output %float
%gl_FragDepth = OpVariable %ptr_f_out Output
        %cf0 = OpConstant %float 0.5
        %cf1 = OpConstant %float 0.25
        %cv2 = OpConstantComposite %v2float %cf0 %cf1
        %ci0 = OpConstant %int 50
        %ci1 = OpConstant %int 3
       %main = OpFunction %void None %func
      %entry = OpLabel
       %fneg = OpFNegate %float %cf0
       %fadd = OpFAdd %float %cf0 %cf1
       %fsub = OpFSub %float %cf0 %cf1
       %fmul = OpFMul %float %fadd %fsub
       %fdiv = OpFDiv %float %fmul %cf0
       %frem = OpFRem %float %fdiv %cf1
       %fmod = OpFMod %float %frem %cf0
        %vts = OpVectorTimesScalar %v2float %cv2 %cf0
        %dot = OpDot %float %vts %cv2
        %fma = OpExtInst %float %99 Fma %fmod %fneg %dot
       %fmax = OpExtInst %float %99 FMax %fma %cf0
       %iadd = OpIAdd %int %ci0 %ci1
       %imul = OpIMul %int %iadd %ci1
       %iflt = OpConvertSToF %float %imul
        %out = OpFAdd %float %fmax %iflt
               OpStore %gl_FragDepth %out
               OpReturn
               OpFunctionEnd
SPV

"$glslc" --target-env=vulkan1.1 "$out/vs.vert" -o "$out/vs.spv"
"$glslc" --target-env=vulkan1.1 "$out/fs_eq.frag" -o "$out/fs_eq.spv"
spirv-as --target-env vulkan1.1 "$out/fs_raw.spvasm" -o "$out/fs_raw.spv"
spirv-as --target-env vulkan1.1 "$out/fs_all_ops.spvasm" -o "$out/fs_all_ops.spv"
spirv-val --target-env vulkan1.1 "$out/fs_raw.spv"
spirv-val --target-env vulkan1.1 "$out/fs_all_ops.spv"

# Patch both and verify spirv-val --target-env vulkan1.1 + exact OpDecorate NoContraction coverage
"$out/unit" --patch "$out/fs_raw.spv" "$out/fs_raw_patched.spv"
spirv-val --target-env vulkan1.1 "$out/fs_raw_patched.spv"
nc_raw_count=$(spirv-dis --raw-id "$out/fs_raw_patched.spv" | grep -c 'OpDecorate %[0-9]\+ NoContraction')
if [ "$nc_raw_count" -ne 4 ]; then
    echo "【红】fs_raw_patched.spv 期望 4 条 NoContraction，实际 ${nc_raw_count}" >&2
    exit 1
fi
"$out/unit" --patch "$out/fs_all_ops.spv" "$out/fs_all_ops_patched.spv"
spirv-val --target-env vulkan1.1 "$out/fs_all_ops_patched.spv"
nc_all_count=$(spirv-dis --raw-id "$out/fs_all_ops_patched.spv" | grep -c 'OpDecorate %[0-9]\+ NoContraction')
if [ "$nc_all_count" -ne 11 ]; then
    echo "【红】fs_all_ops_patched.spv 期望 11 条 NoContraction，实际 ${nc_all_count}" >&2
    exit 1
fi

# 3. Lavapipe + VVL E2E test
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror \
    -I "$repo/android/native/direct" -I "$repo/graphics/third_party/spirv_cross" \
    "$repo/android/tests/vk/t_fs_depth_nocontraction.c" -lvulkan -lm -o "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
set +e
timeout 120 "$out/test" "$out/vs.spv" "$out/fs_eq.spv" "$out/fs_raw.spv" > "$out/run.log" 2>&1
rc=$?
set -e
cat "$out/run.log"
if grep -qE 'Validation Error|VUID-' "$out/run.log"; then echo '【红】fs-depth-nocontraction: validation 报错' >&2; exit 1; fi
if [ "$rc" -ne 0 ] || ! grep -q 'RESULT: PASS' "$out/run.log"; then echo "【红】fs-depth-nocontraction E2E（rc=${rc}）" >&2; exit 1; fi

# 4. Mutation negative control: disable NoContraction on FAdd + Fma
#   - Driver-independent SPIR-V guard: unit test & decoration count MUST fail regardless of Mesa version;
#   - When this Lavapipe exhibits the NIR algebraic shift (nir_rewrite_observed=1), E2E test MUST also fail.
mkdir -p "$out/mut"
python3 - "$repo/android/native/direct/spirv_fs_depth_precise.h" "$out/mut/spirv_fs_depth_precise.h" <<'PY'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
a = 'case SpvOpFAdd:\n'
b = 'p[4] == (uint32_t)GLSLstd450Fma;'
assert s.count(a) == 1 and s.count(b) == 1, 'mutation anchor changed'
s = s.replace(a, '/* mutated: dropped SpvOpFAdd */\n').replace(b, '0;')
pathlib.Path(sys.argv[2]).write_text(s)
PY
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror \
    -I "$out/mut" -I "$repo/graphics/third_party/spirv_cross" \
    "$repo/android/tests/t_spv_fs_depth_precise.c" -o "$out/unit-mut"
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror \
    -I "$out/mut" -I "$repo/graphics/third_party/spirv_cross" \
    "$repo/android/tests/vk/t_fs_depth_nocontraction.c" -lvulkan -lm -o "$out/test-mut"
echo '【负对照开始】fs-depth-nocontraction：撤掉 FAdd+Fma NoContraction，预期单测与 Lavapipe（若观测到 NIR 改写）均判红'
set +e
"$out/unit-mut" > "$out/unit-mut.log" 2>&1
unit_mut_rc=$?
set -e
cat "$out/unit-mut.log"
if [ "$unit_mut_rc" -eq 0 ]; then
    echo '【负对照结束】'
    echo '【红】fs-depth-nocontraction SPIR-V 变异负控没判红' >&2; exit 1
fi
if grep -q 'nir_rewrite_observed=1' "$out/run.log"; then
    set +e
    timeout 120 "$out/test-mut" "$out/vs.spv" "$out/fs_eq.spv" "$out/fs_raw.spv" > "$out/mut.log" 2>&1
    mut_rc=$?
    set -e
    cat "$out/mut.log"
    if [ "$mut_rc" -eq 0 ] || ! grep -q 'RESULT: FAIL' "$out/mut.log"; then
        echo '【负对照结束】'
        echo '【红】fs-depth-nocontraction Lavapipe 变异负控没判红' >&2; exit 1
    fi
fi
echo '【负对照结束】'
echo '【绿】fs-depth-nocontraction：spirv-val(1.1) + 装饰核验全绿，Lavapipe 补丁后 0x9918/EQUAL_PASS（NIR 改写版含原样 0x9919/FAIL 反证），变异负控判红，VVL 0 报错'
