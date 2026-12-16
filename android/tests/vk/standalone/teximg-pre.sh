#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --teximg-pre
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-teximg-pre"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=()
for f in graphics/nvn/replay/nvn_unimpl.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c runtime/src/s2a_sha256.c; do
    common_src+=("$repo/$f")
done

build_bin() {
    local inc_dir=$1 backend_c=$2 bin=$3
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_TEXIMG_PRE_TEST=1 \
        -I "$inc_dir" "${inc[@]}" \
        "$repo/android/tests/vk/t_teximg_pre.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--wrap=vkCreateImage -Wl,--wrap=vkAllocateMemory -Wl,--wrap=vkGetDeviceProcAddr \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
}

build_bin "$repo/android/native/nvn" "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
validation_diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'

failed=0
run_cfg() {
    local bin=$1 dq=$2 tag=$3
    local log="$out/${tag}.log"
    set +e
    timeout 120 "$bin" "$dq" > "$log" 2>&1
    local rc=$?
    set -e
    if [ "$rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$log" ||
       ! grep -q "teximg-pre dq=.* failures=0" "$log"; then
        echo "【红】teximg-pre ${tag}: rc=${rc} or validation failure" >&2
        cat "$log" >&2
        failed=1
    else
        grep '^teximg-pre' "$log"
    fi
}

run_cfg "$out/test" dq1 "dq1"
run_cfg "$out/test" dq0 "dq0"

if [ "$failed" -ne 0 ]; then
    exit 1
fi

if [ -z "${S2A_SIM_TIER:-}" ]; then   # 负对照只在基线跑，模拟档不重跑（理由见 sim_tiers.sh「负对照只在基线跑」）
echo "【负对照开始】teximg-pre：短路 tip_claim()（预期 dq1 拦截，不回流主输出）"
mut="$out/mut"
mkdir -p "$mut"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_teximg_pre.inc" "$mut/backend_vulkan_teximg_pre.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
anchor = 'static int tip_claim(const struct teximg_key *key, struct tip_handle *out, struct tip_miss *miss) {\n'
assert anchor in src, 'tip_claim mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(anchor, anchor + '    (void)key; (void)out; (void)miss; return 0;\n', 1))
PY
build_bin "$mut" "$mut/backend_vulkan.c" "$mut/test"
set +e
(timeout 60 "$mut/test" dq1 > "$mut/run.log" 2>&1) 2>/dev/null
mut_rc=$?
set -e
if [ "$mut_rc" -eq 0 ]; then
    echo "【红】teximg-pre 负对照未拦截（短路 tip_claim 后仍通过）" >&2
    exit 1
fi
echo "【负对照结束】teximg-pre 变异被预期拦截（rc=${mut_rc}）"

echo "【负对照开始】teximg-pre：退回 1-pass（跳过 Pass 1 保底覆盖，预期 s6 拦截）"
mut2="$out/mut2"
mkdir -p "$mut2"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut2/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_teximg_pre.inc" "$mut2/backend_vulkan_teximg_pre.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = """    if (g_tip_phase == TIP_PH_P1) {
        if (g_tip_cur >= g_tip_plan_n) {
            g_tip_phase = TIP_PH_P2;
            g_tip_cur = 0;
            g_tip_cur_c = 1;
            return 1;
        }
        idx = g_tip_cur++;
    } else {
        while (g_tip_cur < g_tip_plan_n && (!g_tip_built_p1[g_tip_cur] || g_tip_cur_c >= g_tip_plan[g_tip_cur].want)) {"""
new = """    if (g_tip_phase == TIP_PH_P1) {
        g_tip_phase = TIP_PH_P2;
        g_tip_cur = 0;
        g_tip_cur_c = 0;
        return 1;
    } else {
        while (g_tip_cur < g_tip_plan_n && g_tip_cur_c >= g_tip_plan[g_tip_cur].want) {"""
assert src.count(old) == 1, '2-pass mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut2" "$mut2/backend_vulkan.c" "$mut2/test"
set +e
(timeout 60 "$mut2/test" dq1 > "$mut2/run.log" 2>&1) 2>/dev/null
mut2_rc=$?
set -e
if [ "$mut2_rc" -eq 0 ]; then
    echo "【红】teximg-pre 负对照2未拦截（退回 1-pass 后仍通过）" >&2
    exit 1
fi
echo "【负对照结束】teximg-pre 1-pass 变异被预期拦截（rc=${mut2_rc}）"
echo "【负对照开始】teximg-pre：去掉单次建图耗时上限，预期 s7 分配命中断言拦截"
mut3="$out/mut3"
mkdir -p "$mut3"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut3/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_teximg_pre.inc" "$mut3/backend_vulkan_teximg_pre.inc" <<'PY_MUT'
from pathlib import Path
import sys
s = Path(sys.argv[1]).read_text()
old = """        r->alloc_ns = tot_ns <= TIP_MAX_SAMPLE_NS ? tot_ns : 0;"""
assert s.count(old) == 1
Path(sys.argv[2]).write_text(s.replace(old, '        r->alloc_ns = tot_ns;'))
PY_MUT
build_bin "$mut3" "$mut3/backend_vulkan.c" "$mut3/test"
set +e
timeout 60 "$mut3/test" dq1 > "$mut3/run.log" 2>&1
mut3_rc=$?
set -e
if [ "$mut3_rc" -ne 1 ] || ! grep -Fq 'FAIL s7 over-cap build time must not displace the measured key expected 0' "$mut3/run.log"; then
    echo "【红】teximg-pre 耗时上限负对照未命中 s7 认领断言（rc=${mut3_rc}）" >&2
    cat "$mut3/run.log" >&2
    exit 1
fi
echo "【负对照结束】teximg-pre 超上限耗时挤掉实测键"

echo "【负对照开始】teximg-pre：撤销滚动续建唤醒（预期 s9 拦截）"
mut4="$out/mut4"
mkdir -p "$mut4"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut4/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_teximg_pre.inc" "$mut4/backend_vulkan_teximg_pre.inc" <<'PY_MUT4'
from pathlib import Path
import sys
s = Path(sys.argv[1]).read_text()
old = """                if (g_tip_refill_on && g_tip_plan_n) {
                    g_tip_refill_need = 1;
                    kick = 1;
                }"""
assert s.count(old) == 1, 'rolling refill wake anchor missing'
Path(sys.argv[2]).write_text(s.replace(old, '                (void)g_tip_refill_on;'))
PY_MUT4
build_bin "$mut4" "$mut4/backend_vulkan.c" "$mut4/test"
set +e
timeout 60 "$mut4/test" dq1 > "$mut4/run.log" 2>&1
mut4_rc=$?
set -e
if [ "$mut4_rc" -ne 1 ] || ! grep -Fq 'FAIL s9 rolling refill copy #1' "$mut4/run.log"; then
    echo "【红】teximg-pre 滚动续建负对照未命中 s9 断言（rc=${mut4_rc}）" >&2
    cat "$mut4/run.log" >&2
    exit 1
fi
echo "【负对照结束】teximg-pre 撤销滚动续建被 s9 精确拦截"

echo "【负对照开始】teximg-pre：回退旧优先级（无单位显存 ROI，预期 s11 拦截）"
mut5="$out/mut5"
mkdir -p "$mut5"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut5/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_teximg_pre.inc" "$mut5/backend_vulkan_teximg_pre.inc" <<'PY_MUT5'
from pathlib import Path
import sys
s = Path(sys.argv[1]).read_text()
old = """    const uint64_t work = r->alloc_ns * (uint64_t)r->demand;
    uint64_t time_div = 1u + (uint64_t)(r->first_use_ms / 1000u);
    if (time_div > 16u) time_div = 16u;
    const uint64_t bytes = r->req_bytes > TIP_MIB ? r->req_bytes : TIP_MIB;
    const uint64_t kib = (bytes + 1023ull) >> 10;
    return ((work / time_div) * 1024ull) / (kib ? kib : 1ull);"""
assert s.count(old) == 1, 'ROI priority anchor missing'
Path(sys.argv[2]).write_text(s.replace(old, '    return r->alloc_ns * r->demand / (1u + r->first_use_ms / 1000u);'))
PY_MUT5
build_bin "$mut5" "$mut5/backend_vulkan.c" "$mut5/test"
set +e
timeout 60 "$mut5/test" dq1 > "$mut5/run.log" 2>&1
mut5_rc=$?
set -e
if [ "$mut5_rc" -ne 1 ] || ! grep -Fq 'FAIL s11 ROI priority must prebuild compact RT copy #1' "$mut5/run.log"; then
    echo "【红】teximg-pre ROI 排序负对照未命中 s11 断言（rc=${mut5_rc}）" >&2
    cat "$mut5/run.log" >&2
    exit 1
fi
echo "【负对照结束】teximg-pre 回退旧优先级被 s11 精确拦截"
else echo "负对照：模拟档 ${S2A_SIM_TIER} 不重跑（基线已跑）"
fi   # 负对照段（段内有 here-doc，不缩进）
echo "【绿】teximg-pre：两遍预建、滚动预算续建、单位显存 ROI、建图耗时上限、精确键与预算诊断、MemAvailable 守卫、OOM 回退与回收、双 DQ VVL/SyncVal 0 错、五个负对照"
