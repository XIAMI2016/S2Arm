#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑，单独跑用 run.sh --submit-cbs-batch
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-submit-cbs-batch"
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
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -I "$inc_dir" "${inc[@]}" \
        "$repo/android/tests/vk/t_submit_cbs_batch.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--wrap=vkResetCommandPool \
        -Wl,--wrap=vkBeginCommandBuffer -Wl,--wrap=vkEndCommandBuffer \
        -Wl,--wrap=vkCmdPipelineBarrier -Wl,--wrap=vkCmdResetQueryPool \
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
       ! grep -q "submit-cbs-batch dq=.* failures=0" "$log"; then
        echo "【红】submit-cbs-batch ${tag}: rc=${rc} or validation failure" >&2
        cat "$log" >&2
        failed=1
    else
        grep '^submit-cbs' "$log"
    fi
}

run_cfg "$out/test" dq1 "dq1"
run_cfg "$out/test" dq0 "dq0"

if [ "$failed" -ne 0 ]; then
    exit 1
fi

# 异步 DQ 并发复用压测（模拟/实测 OP_DQ_RESET_POOL + OP_DQ_BEGIN_CMD + OP_DQ_END_CMD 异步入队时复用 c->pool + c->init_cb）：
#   - 含 vk_dq_drain() 的修复版必须 32x 复用全绿（0 竞态 + pending==0 + VVL/SyncVal 0 错）；
#   - 变异负对照①：删掉 submit_cbs() 中的 vk_dq_drain()，必须在异步 DQ 下被立刻拦截（不回流主输出）。
async_dir="$out/async_dq"
mkdir -p "$async_dir"
python3 - "$repo/android/native/nvn/nvn_vk_dq.inc" "$async_dir/nvn_vk_dq.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
if 'case OP_DQ_RESET_POOL:' not in src:
    rep = [
        ('enum { OP_WRAP, DQ_CMDS(DQ_OP) OP_FILL, OP_N };',
         'enum { OP_WRAP, DQ_CMDS(DQ_OP) OP_FILL, OP_DQ_BEGIN_CMD, OP_DQ_END_CMD, OP_DQ_RESET_POOL, OP_N };'),
        ('static const char *const g_dq_names[OP_N] = { "wrap", DQ_CMDS(DQ_NAME) "fill" };',
         'static const char *const g_dq_names[OP_N] = { "wrap", DQ_CMDS(DQ_NAME) "fill", "begin_command_buffer", "end_command_buffer", "reset_command_pool" };'),
        ('typedef struct { uint32_t first, n; } a_range;',
         'typedef struct { VkCommandBuffer cb; VkCommandBufferUsageFlags flags; } a_dq_begin;\ntypedef struct { VkDevice dev; VkCommandPool pool; VkCommandPoolResetFlags flags; } a_dq_pool;\ntypedef struct { uint32_t first, n; } a_range;'),
        ('    case OP_FILL: dq_fill_run((const a_memfill *)(const void *)p); break;',
         '    case OP_FILL: dq_fill_run((const a_memfill *)(const void *)p); break;\n'
         '    case OP_DQ_BEGIN_CMD: { const a_dq_begin *a = (const void *)p; VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi); bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = a->flags; (void)vkBeginCommandBuffer(a->cb, &bi); break; }\n'
         '    case OP_DQ_END_CMD: { VkCommandBuffer ce; memcpy(&ce, p, sizeof ce); (void)vkEndCommandBuffer(ce); break; }\n'
         '    case OP_DQ_RESET_POOL: { const a_dq_pool *a = (const void *)p; (void)vkResetCommandPool(a->dev, a->pool, a->flags); break; }'),
        ('static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) { vk_dq_drain(); return vkBeginCommandBuffer(cb, bi); }',
         'static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {\n'
         '    if (!DQ_ON() || !g_dq_ring || (bi && (bi->pNext || bi->pInheritanceInfo))) { vk_dq_drain(); return vkBeginCommandBuffer(cb, bi); }\n'
         '    { DQ_BEGIN(OP_DQ_BEGIN_CMD, a_dq_begin, 0); *a = (a_dq_begin){cb, bi ? bi->flags : 0}; (void)at_; dq_rec_end(base_); return VK_SUCCESS; }\n'
         'direct: vk_dq_drain(); return vkBeginCommandBuffer(cb, bi); }'),
        ('static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkEndCommandBuffer(VkCommandBuffer cb) {\n'
         '    vk_dq_drain();\n'
         '    stage_mark mark = stage_enter(WD_END_RECORD);\n'
         '    VkResult result = vkEndCommandBuffer(cb);\n'
         '    stage_leave(mark);\n'
         '    return result;\n'
         '}',
         'static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkEndCommandBuffer(VkCommandBuffer cb) {\n'
         '    if (!DQ_ON() || !g_dq_ring) { vk_dq_drain(); stage_mark mark = stage_enter(WD_END_RECORD); VkResult result = vkEndCommandBuffer(cb); stage_leave(mark); return result; }\n'
         '    { DQ_BEGIN(OP_DQ_END_CMD, VkCommandBuffer, 0); memcpy(a, &cb, sizeof cb); (void)at_; dq_rec_end(base_); return VK_SUCCESS; }\n'
         'direct: vk_dq_drain(); return vkEndCommandBuffer(cb); }'),
        ('static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) { vk_dq_drain(); return vkResetCommandPool(d, p, f); }',
         'static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {\n'
         '    VkCommandBuffer cb = VK_NULL_HANDLE;\n'
         '    if (!DQ_ON() || !g_dq_ring) { vk_dq_drain(); return vkResetCommandPool(d, p, f); }\n'
         '    { DQ_BEGIN(OP_DQ_RESET_POOL, a_dq_pool, 0); *a = (a_dq_pool){d, p, f}; (void)at_; dq_rec_end(base_); return VK_SUCCESS; }\n'
         'direct: vk_dq_drain(); return vkResetCommandPool(d, p, f); }'),
    ]
    for old, new in rep:
        assert old in src, f'async_dq patch anchor missing: {old[:60]}'
        src = src.replace(old, new, 1)
open(sys.argv[2], 'w', encoding='utf-8').write(src)
PY
cp "$repo/android/native/nvn/backend_vulkan.c" "$async_dir/backend_vulkan.c"
build_bin "$async_dir" "$async_dir/backend_vulkan.c" "$async_dir/test"
run_cfg "$async_dir/test" dq1 "async-dq1"
if [ "$failed" -ne 0 ]; then
    exit 1
fi

echo "【负对照开始】submit-cbs-batch：异步 DQ 下移除 submit_cbs() 的 vk_dq_drain()（预期并发竞态/未排空拦截，不回流主输出）"
mut_nodrain="$out/mut_nodrain"
mkdir -p "$mut_nodrain"
cp "$async_dir/nvn_vk_dq.inc" "$mut_nodrain/nvn_vk_dq.inc"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_nodrain/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
anchor = '    if (!n && !need_ts_reset) { cbs[0] = c->cb; return 1; }\n'
idx = src.find(anchor)
assert idx >= 0, 'submit_cbs anchor missing'
tail = src[idx:]
needle = '    vk_dq_drain();\n'
pos = tail.find(needle)
assert 0 <= pos < 600, 'submit_cbs vk_dq_drain anchor missing'
out = src[:idx] + tail[:pos] + tail[pos + len(needle):]
open(sys.argv[2], 'w', encoding='utf-8').write(out)
PY
build_bin "$mut_nodrain" "$mut_nodrain/backend_vulkan.c" "$mut_nodrain/test"
set +e
(timeout 60 "$mut_nodrain/test" dq1 > "$mut_nodrain/run.log" 2>&1) 2>/dev/null
nodrain_rc=$?
set -e
if [ "$nodrain_rc" -eq 0 ]; then
    echo "【红】submit-cbs-batch 负对照①未拦截（移除 vk_dq_drain 后异步 DQ 仍通过）" >&2
    cat "$mut_nodrain/run.log" >&2
    exit 1
fi
echo "【负对照结束】submit-cbs-batch 移除 vk_dq_drain 变异被预期拦截（rc=${nodrain_rc}）"

# 变异负对照②：把批合并直录屏障退回逐图走 DQ 包装（vkCmdPipelineBarrier），确认 dq1 立刻拦截（不回流主输出）。
echo "【负对照开始】submit-cbs-batch：退回逐图屏障走 DQ（预期 dq1 断言拦截，不回流主输出）"
mut="$out/mut"
mkdir -p "$mut"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
anchor = 'dq_direct_barrier(c->init_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, n, bs);'
assert anchor in src, 'submit_cbs mutation anchor missing'
mut_code = 'for (uint32_t j = 0; j < n; j++) vkCmdPipelineBarrier(c->init_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &bs[j]);'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(anchor, mut_code, 1))
PY
build_bin "$repo/android/native/nvn" "$mut/backend_vulkan.c" "$mut/test"
set +e
(timeout 60 "$mut/test" dq1 > "$mut/run.log" 2>&1) 2>/dev/null
mut_rc=$?
set -e
if [ "$mut_rc" -eq 0 ]; then
    echo "【红】submit-cbs-batch 负对照②未拦截（退回逐图走 DQ 后仍通过）" >&2
    exit 1
fi
echo "【负对照结束】submit-cbs-batch 变异被预期拦截（rc=${mut_rc}）"
echo "【绿】submit-cbs-batch：栈16+堆96+ts_reset10+32x复用压测 + 同步/异步DQ双证 + 双负对照拦截 + VVL/SyncVal 0 错"
