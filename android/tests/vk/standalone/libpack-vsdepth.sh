#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 图形 LibPack 的只有顶点阶段的深度程序（0x1）：真容器 → 生产取库合成 → 生产解析 / 布局 → 回放绘制核心 → lavapipe + 校验层，读回深度。
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --libpack-vsdepth
# 撤改负控（各自必须红在指定断言）：--negative-synth 把出库合成的入口闸改回只放 vs+fs / vs+gs+fs；--negative-fetch 把取库入口（nvk_shader.c）的闸改回只放 0x3 / 0x7。
# --negative-clip-control：从绘制复用键撤掉近裁模式，只应破坏模式切换中间一笔的深度读回。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
mode=${1:-}
case "$mode" in
    ''|--link-pad|--negative-link-pad|--negative-link-pad-alpha|--negative-synth|--negative-fetch|--negative-output|--negative-fout-adapt|--negative-clip-control) ;;
    --negative-zremap-off|--negative-zremap-raw|--negative-zremap-memo|--negative-zremap-helper|--negative-zremap-formula|--negative-zremap-warm-raw) ;;
    *) exit 64 ;;
esac
out="$repo/build/vk-libpack-vsdepth"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
if [ -z "$mode" ]; then
    python3 "$repo/android/tests/vs_depth_remap_test.py"
fi
glslc_bin=${GLSLC:-glslc}
for s in libpack_depth.vert libpack_clip_control.vert libpack_support.frag libpack_link_pad.frag; do
    "$glslc_bin" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$s" -o "$out/shaders/$s.spv"
done
spirv-as --target-env vulkan1.1 "$repo/android/tests/vk/shaders/libpack_vsdepth_remap.vert.spvasm" -o "$out/shaders/libpack_vsdepth_remap.vert.spv"
# The foreground compiler seam returns an independent reference at z=0.25.
sed 's/OpConstant %float -0.5$/OpConstant %float 0.25/' "$repo/android/tests/vk/shaders/libpack_vsdepth_remap.vert.spvasm" > "$out/zremap-live.spvasm"
spirv-as --target-env vulkan1.1 "$out/zremap-live.spvasm" -o "$out/zremap-live.spv"
python3 - "$out" <<'PYZ'
import base64
import json
from pathlib import Path
import sys
d = Path(sys.argv[1])
stage = dict(stage='vs', spirv=base64.b64encode((d / 'zremap-live.spv').read_bytes()).decode())
program = dict(contract='s2a-direct-program-content-v1', kind='graphics', stages=[stage], bindings=[])
(d / 'shaders/zremap-live.json').write_text(json.dumps(dict(schema='s2a-direct-program-v1', content=program)))
PYZ
for kind in float uint; do
    variant=0; if [[ $kind == uint ]]; then variant=1; fi
    "$glslc_bin" --target-env=vulkan1.1 "-DMRT_CLASS=$variant" "$repo/android/tests/vk/shaders/libpack_mrt_outputs.frag" -o "$out/shaders/mrt-$kind.spv"
done
# Renumber exactly one interface ID. Disassembly keeps every other numeric ID fixed.
spirv-as --target-env vulkan1.1 --preserve-numeric-ids "$repo/android/tests/vk/shaders/libpack_mrt_adapt.spvasm" -o "$out/shaders/mrt-adapt-low.spv"
spirv-dis --raw-id "$out/shaders/mrt-adapt-low.spv" | sed -E 's/%4([^0-9]|$)/%79\1/g' > "$out/renumbered.spvasm"
spirv-as --target-env vulkan1.1 --preserve-numeric-ids "$out/renumbered.spvasm" -o "$out/shaders/mrt-adapt-high.spv"
for arm in low high; do spirv-val --target-env vulkan1.1 "$out/shaders/mrt-adapt-$arm.spv"; done
python3 - "$out/shaders" <<'PYMRT'
import base64, json, struct, sys
from pathlib import Path
root=Path(sys.argv[1])
def module_ids(arm):
    data = (root / f'mrt-adapt-{arm}.spv').read_bytes()
    return struct.unpack(f'<{len(data) // 4}I', data)
low, high = module_ids('low'), module_ids('high')
assert len(low) == len(high) and [(a, b) for a, b in zip(low, high) if a != b] == [(4, 79)] * 4
def stage(name, path):
    return dict(stage=name, spirv=base64.b64encode((root/path).read_bytes()).decode())
program=dict(contract='s2a-direct-program-content-v1',kind='graphics',c0Reads=[],supportReads=[],
             stages=[stage('vs','libpack_depth.vert.spv'),stage('fs','mrt-uint.spv')],bindings=[])
(root/'mrt-ordinary.json').write_text(json.dumps(dict(schema='s2a-direct-program-v1',content=program)))
PYMRT
inc=()
for d in android/native/gfx_plat android/tests/vkhost graphics/nvn/third_party/vulkan-headers/include graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_libpack_vsdepth.c" "$repo/graphics/nvn/replay/rp_draw.c" "$repo/graphics/nvn/replay/rp_state.c" "$repo/graphics/nvn/replay/nvn_unimpl.c"
     "$repo/android/native/gfx_plat/nvk_shader.c" "$repo/android/native/nvn/nvn_vk_prog_warm.c" "$repo/android/native/direct/libpack_vk.c"
     "$repo/android/native/nvn/backend_vulkan.c" "$repo/android/native/nvn/nvn_pipe_flight.c" "$repo/android/native/nvn/nvn_vk_pipe_once.c"
     "$repo/android/native/direct/vk_device.c" "$repo/android/native/direct/gs_path.c" "$repo/android/native/capprobe/capprobe_host.c"
     "$repo/android/native/nvn/nvn_vk_format.c" "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c" "$repo/android/native/nvn/nvn_vk_bcdec.c"
     "$repo/android/native/nvn/nvn_vk_program_result.c" "$repo/android/native/nvn/nvn_vk_compute_request.c" "$repo/android/native/nvn/nvn_vk_driver_cache.c"
     "$repo/android/native/direct/source_store.c" "$repo/android/native/direct/control.c" "$repo/android/native/direct/input_identity.c" "$repo/android/native/direct/texture_facts.c"
     "$repo/runtime/src/s2a_sha256.c" "$repo/android/native/direct/json.c" "$repo/android/native/direct/jv.c" "$repo/android/native/direct/compile_request.c" "$repo/android/native/direct/compile_worker.c"
     "$repo/android/native/direct/offline_library.c" "$repo/android/native/direct/program_cache.c" "$repo/runtime/src/direct_host.c"
     "$repo/graphics/nvn/gfx/nvn/nvn_tex.c" "$repo/graphics/nvn/gfx/tex/nvn_deswizzle.c" "$repo/android/native/nvn/nvn_vk_pipe_warm.c")
binary="$out/test"; log="$out/run.log"
args=()
if [[ "$mode" == --negative-* ]]; then
    python3 - "$repo" "$out" "$mode" <<'PY'
import pathlib, sys
repo, out, mode = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3]
if mode in ('--negative-link-pad', '--negative-link-pad-alpha'):
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    if mode == '--negative-link-pad':
        before, after = 'if (!link_ok && stages == 3u)', 'if (0 && !link_ok && stages == 3u)'
    else:
        header = (repo / 'android/native/direct/spirv_vs_link_pad.h').read_text()
        anchor = 'values[n], zero, zero, zero, one)'
        assert header.count(anchor) == 1
        (out / 'spirv_vs_link_pad_mutant.h').write_text(header.replace(anchor, 'values[n], zero, zero, zero, zero)'))
        before, after = '"direct/spirv_vs_link_pad.h"', '"spirv_vs_link_pad_mutant.h"'
elif mode == '--negative-synth':
    path, name = repo / 'android/native/direct/libpack_vk.c', 'libpack_mutant.c'
    before, after = 'if (stages != 0x1 && stages != 0x3 && stages != 0x7) {', 'if (stages != 0x3 && stages != 0x7) {'
elif mode == '--negative-output':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = 'uint32_t written = writes & e->outputs.components;', 'uint32_t written = 0;'
elif mode == '--negative-fout-adapt':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = 'nvn_plat_flag("nvk_libpack_fout_adapt", 1)', 'nvn_plat_flag("nvk_libpack_fout_adapt", 0)'
elif mode == '--negative-fetch':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = '(!ckey && stages != 0x1u && stages != 0x3u && stages != 0x7u)', '(!ckey && stages != 0x3u && stages != 0x7u)'
elif mode == '--negative-zremap-off':
    path, name = repo / 'android/native/direct/libpack_vk.c', 'libpack_mutant.c'
    before = 'if (!compute && nvn == 0 && gfx && gfx->zremap) {'
    after = 'if (0 && !compute && nvn == 0 && gfx && gfx->zremap) {'
elif mode == '--negative-zremap-raw':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before = '            le->prog.z_raw = (lib_state != LIBPACK_ZREMAP); le->prog.lib_sourced = 1;'
    after = '            le->prog.z_raw = 1; le->prog.lib_sourced = 1;'
elif mode == '--negative-zremap-memo':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before = 'memcpy(k + 52, &state, 4);'
    after = 'if (state == LIBPACK_ZREMAP) state = LIBPACK_ALIGNED;\n    ' + before
elif mode == '--negative-zremap-warm-raw':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before = '!bytes && !raw_without_dcc && libpack_fetch('
    after = '!bytes && (1 || !raw_without_dcc) && libpack_fetch('
elif mode in ('--negative-zremap-helper', '--negative-zremap-formula'):
    directory = repo / 'android/native/direct'
    header = (directory / 'spirv_vs_depth.h').read_text()
    if mode == '--negative-zremap-helper':
        target = 'case SpvOpReturn:\n            if (function && function == layout->entry)'
        replacement = target.replace('== layout', '!= layout')
    else:
        target = 'GLSLstd450Fma, z, args.half, half_w,'
        replacement = 'GLSLstd450Fma, z, args.half, v_w,'
    assert header.count(target) == 1, (mode, target)
    (out / 'spirv_vs_depth_mutant.h').write_text(header.replace(target, replacement))
    path, name = directory / 'libpack_vk.c', 'libpack_mutant.c'
    before, after = '"spirv_vs_depth.h"', '"spirv_vs_depth_mutant.h"'
else:
    path, name = repo / 'graphics/nvn/replay/rp_draw.c', 'rp_draw_mutant.c'
    before, after = ' | (clip_neg1 << 2);', ';'
s = path.read_text()
assert s.count(before) == 1, 'mutation anchor changed: ' + mode
(out / name).write_text(s.replace(before, after))
PY
    case "$mode" in
        --negative-link-pad|--negative-link-pad-alpha) src[4]="$out/nvk_shader_mutant.c"; args=(--link-pad) ;;
        --negative-synth) src[6]="$out/libpack_mutant.c" ;;
        --negative-fetch) src[4]="$out/nvk_shader_mutant.c" ;;
        --negative-output) src[4]="$out/nvk_shader_mutant.c"; args=(mrt-float) ;;
        --negative-fout-adapt) src[4]="$out/nvk_shader_mutant.c"; args=(mrt-adapt-low) ;;
        --negative-clip-control) src[1]="$out/rp_draw_mutant.c"; args=(--clip-control) ;;
        --negative-zremap-off|--negative-zremap-helper|--negative-zremap-formula) src[6]="$out/libpack_mutant.c"; args=(--zremap) ;;
        --negative-zremap-raw|--negative-zremap-memo|--negative-zremap-warm-raw) src[4]="$out/nvk_shader_mutant.c"; args=(--zremap) ;;
    esac
    binary="$out/test-${mode#--}"; log="$out/${mode#--}.log"
fi
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
    -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" -Wl,--gc-sections -Wl,--wrap=vkCreateGraphicsPipelines -lvulkan -lpthread -lm -o "$binary"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
# Keep the CI layer settings (including shader access checks) when supplied.
export VK_LAYER_VALIDATE_SYNC=1
if [ -z "$mode" ] || [ "$mode" = --link-pad ]; then
    python3 "$repo/android/tests/spirv_vs_link_pad_test.py"
    for arm in --link-pad --link-pad-zremap; do
        timeout 120 "$binary" "$out/shaders" "$arm" > "$log" 2>&1 || { cat "$log"; exit 1; }
        cat "$log"
        grep -qE '^link pad zremap=[01] rgba=0,0,0,1 pixels=16/16 compiler=0$' "$log"
        if grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"; then exit 1; fi
    done
    bash "$0" --negative-link-pad
    bash "$0" --negative-link-pad-alpha
    if [ "$mode" = --link-pad ]; then exit 0; fi
fi
set +e
timeout 120 "$binary" "$out/shaders" "${args[@]}" > "$log" 2>&1
rc=$?
set -e
if [ -z "$mode" ] && [ "$rc" = 0 ]; then
    timeout 120 "$binary" "$out/shaders" --clip-control >> "$log" 2>&1 || rc=$?
    if [ "$rc" = 0 ]; then timeout 120 "$binary" "$out/shaders" --zremap >> "$log" 2>&1 || rc=$?; fi
fi
if [ -n "$mode" ]; then
    # 撤改后必须红在断言上（不是编译 / 设备 / 校验层错）：期望的断言名对不上就不算击中
    expect='vs-only: library hit'
    if [ "$mode" = --negative-clip-control ]; then
        expect='clipControl pass 1 depth pixels differ'
        if ! grep -qx 'libpack clip control: failures=1' "$log"; then cat "$log"; exit 1; fi
    fi
    case "$mode" in
        --negative-link-pad) expect='link pad: missing input stays on LibPack' ;;
        --negative-link-pad-alpha) expect='link pad: FS reads exact xyzw default' ;;
        --negative-zremap-memo) expect='zremap: the raw memo did not feed the patched VS' ;;
        --negative-zremap-warm-raw) expect='zremap: no DCC refuses the raw near=-w warm variant' ;;
        --negative-zremap-raw)
            expect='zremap: LibPack EQUAL draw covers all pixels'
            if ! grep -qE 'UNSUPPORTED.*没开 VK_EXT_depth_clip_control' "$log"; then cat "$log"; exit 1; fi ;;
        --negative-zremap-off|--negative-zremap-helper|--negative-zremap-formula)
            expect='zremap: LibPack EQUAL draw covers all pixels' ;;
    esac
    if [[ $mode == --negative-output ]]; then expect='MRT admission: compatible=0 rc=0 compiler=0'; fi
    if [[ $mode == --negative-fout-adapt ]]; then expect='MRT admission: compatible=1 rc=0 compiler=1'; fi
    if [ "$rc" = 0 ] || ! grep -q 'device: llvmpipe' "$log" || ! grep -q "FAIL .*: $expect" "$log" || grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
    echo '【负对照开始】'
    echo "libpack-vsdepth $mode: PASS（撤改后红在「${expect}」）"
    echo '【负对照结束】'
    exit 0
fi
cat "$log"
if [ "$rc" != 0 ] || ! grep -q 'device: llvmpipe' "$log" || ! grep -q 'libpack vs-only depth: failures=0' "$log" ||
   ! grep -q 'libpack clip control: failures=0' "$log" || ! grep -q 'libpack zremap: failures=0' "$log" || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
    echo '【红】图形 LibPack 只有 vs 的深度程序或同段裁剪模式切换失败，或有 Vulkan 校验错误' >&2; exit 1
fi
echo '【绿】图形 LibPack 只有 vs 的深度程序：取库命中、深度读回 0.5、前一笔的片元绑定不带过来，validation 0 条'
echo '【绿】同段只切近裁模式的深度读回 1/0.25/1，只切深度夹取的对照为 1/0/1'
for kind in float uint; do
    log="$out/mrt-$kind.log"
    timeout 120 "$binary" "$out/shaders" "mrt-$kind" > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
    grep '^libpack MRT .*integer_pixels=48 failures=0$' "$log"
done
for arm in high low; do
    log="$out/mrt-adapt-$arm.log"
    timeout 120 "$binary" "$out/shaders" "mrt-adapt-$arm" > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
    grep -x 'libpack MRT adapter: pixels=64 compiler=0 failures=0' "$log"
done
log="$out/mrt-adapt-low-off.log"
timeout 120 "$binary" "$out/shaders" "mrt-adapt-low-off" > "$log" 2>&1 || { cat "$log"; exit 1; }
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then cat "$log"; exit 1; fi
grep -x 'libpack MRT compatible=0 compiler=1 integer_pixels=48 failures=0' "$log"
work=$(mktemp -d "$out/warm.XXXXXX")
cp "$out/shaders/libpack_depth.vert.spv" "$out/shaders/libpack_support.frag.spv" "$work"
python3 - "$work" <<'PYWARM'
import base64
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
spirv = base64.b64encode((root / 'libpack_depth.vert.spv').read_bytes()).decode()
identity = dict(directABI=1, translatorClosure='libpack-c0-test', profileHash='sha256-'+'a'*64)
program = dict(contract='s2a-direct-program-content-v1', kind='graphics', identity=identity,
               stages=[dict(stage='vs', spirv=spirv)], bindings=[], c0Reads=[], supportReads=[])
(root / 'warm-ordinary.json').write_text(json.dumps(dict(schema='s2a-direct-program-v1', content=program)))
PYWARM
for arm in donor late aligned different reuse; do
    log="$out/warm-$arm.log"
    timeout 120 "$binary" "$work" "warm-$arm" > "$log" 2>&1 || { cat "$log"; exit 1; }
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|resolve_fast_path_mismatch|快路径给的程序与慢路径不一致' "$log"; then cat "$log"; exit 1; fi
    grep '^libpack warm .*depth_pixels=16 failures=0$' "$log"
done
for mutant in synth fetch output fout-adapt clip-control zremap-off zremap-raw zremap-memo zremap-helper zremap-formula zremap-warm-raw; do
    bash "$0" "--negative-$mutant"
done
