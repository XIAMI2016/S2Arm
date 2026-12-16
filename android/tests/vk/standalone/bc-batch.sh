#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bc-batch。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bc-batch"
mkdir -p "$out"
build="$out/src"; rm -rf "$build"; mkdir -p "$build"   # 固定目录：生成的源在这里编，随机目录名会进编译缓存的键，每档都重编
trap 'rm -rf "$build"' EXIT
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
sources=("$repo/android/tests/vk/t_bc_batch.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    sources+=("$repo/$f")
done
cat > "$build/backend.c" <<'C'
#include "backend_vulkan.c"
int bc_batch_fixture_astc_open(void) { return bc1_astc_open(); }
void bc_batch_fixture_drain(void) { vk_dq_drain(); }
void bc_batch_fixture_flush(nvn_gpu_cmd c) {
    struct nvn_gpu_cmd_s *cmd = c;
    if (cmd && cmd->bcb_active) bc_batch_flush(cmd);
}
int bc_batch_fixture_astc_single(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, VkExtent3D ext) {
    nvn_gpu_buf_use(c, src);
    return bc1_astc_encode(c, t, src->buffer, 0, (uint64_t)ext.width * ext.height,
                           0, 0, (VkOffset3D){0}, ext);
}
void bc_batch_fixture_mark_astc_carrier(nvn_gpu_cmd c, nvn_gpu_tex t, uint64_t total_bc1_bytes) {
    struct nvn_gpu_tex_s *tx = t;
    bc_shadow_ensure_ex(c, tx, total_bc1_bytes, 1);
}
int bc_batch_fixture_astc_enqueue(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, uint64_t soff,
                                  uint32_t level, uint32_t layer, VkOffset3D off, VkExtent3D ext) {
    nvn_gpu_buf_use(c, src);
    const uint64_t row = (uint64_t)ext.width * 8;
    return bc_batch_enqueue(c, t, src->buffer, soff, ext.height, row, 0, row,
                            level, layer, off, ext, 0, 1, 1, BC_SRC_HOST);
}
int bc_batch_fixture_shadow_unwrap(nvn_gpu_cmd ch, nvn_gpu_tex src_tex, nvn_gpu_tex dst_tex) {
    struct nvn_gpu_cmd_s *c = ch;
    struct nvn_gpu_tex_s *t = src_tex, *target = dst_tex;
    if (!t->bc_sbuf) return 0;
    cmd_ref(c, t, REF_TEX);
    if (!bc_decoder_ready(c)) return 0;
    for (uint32_t l = 0; l < t->levels && rc_is(c->sticky, NVN_GPU_OK); l++) {
        const uint32_t w = t->w >> l ? t->w >> l : 1;
        const uint32_t h = t->h >> l ? t->h >> l : 1;
        uint64_t offset, row, plane, total;
        uint32_t layers;
        if (!bc_shadow_layout(t, 8, l, &offset, &row, &plane, &layers, &total)) return 0;
        if (!bc_shadow_ensure_ex(c, target, total, g.bc_batch_on)) return 0;
        for (uint32_t layer = 0; layer < layers && rc_is(c->sticky, NVN_GPU_OK); layer++) {
            const uint64_t at = offset + (uint64_t)layer * plane;
            if (!bc_record_slice_ex(c, target, t->bc_sbuf, t->bc_soff + at, ((uint64_t)h + 3) / 4, row, at, row,
                                    l, layer, (VkOffset3D){0}, (VkExtent3D){w, h, 1}, 0, BC_SRC_GPU_BUF))
                return 0;
        }
    }
    return rc_is(c->sticky, NVN_GPU_OK);
}
C
compile() {
    local extra=("$@")
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
        "${extra[@]}" "${inc[@]}" "${sources[@]}" "$build/backend.c" -Wl,--gc-sections \
        -Wl,--wrap=vkGetDeviceProcAddr -lvulkan -lpthread -lm -o "$build/test"
}
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
. "$repo/android/tests/vk/profile_env.sh"
export S2A_VK_BC_DECODE=force
unset VK_LAYER_ENABLES
run() {
    local dq="$1"
    if [ "$dq" = 0 ]; then
        env -u S2A_TEST_NVK_DQ timeout 180 "$build/test"
    else
        S2A_TEST_NVK_DQ=1 timeout 180 "$build/test"
    fi
}
validation='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
compile
for dq in 0 1; do
    log="$out/dq-$dq.log"
    rc=0
    run "$dq" > "$log" 2>&1 || rc=$?
    cat "$log"
    if [ "$rc" != 0 ] || grep -qE "$validation" "$log" ||
       ! grep -qx 'BC batch failures=0' "$log"; then
        echo "【红】BC batch DQ=$dq 失败 rc=$rc" >&2
        exit 1
    fi
    echo "【绿】BC batch DQ=${dq}，VVL + SyncVal 0 错 0 告警"
done

echo '【负对照开始】'
for mutation in default-off restore-full-barrier skip-partial-fill drop-overlap-flush; do
    mdir="$build/mut-$mutation"
    mkdir -p "$mdir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$mdir/backend_vulkan.c"
    cp "$repo/android/native/nvn/backend_vulkan_bc_batch.inc" "$mdir/backend_vulkan_bc_batch.inc"
    python3 - "$mdir" "$mutation" <<'PYM'
from pathlib import Path
import sys
mdir = Path(sys.argv[1])
mut = sys.argv[2]
if mut == "default-off":
    p = mdir / "backend_vulkan.c"
    s = p.read_text()
    old = 'g.bc_batch_on = nvn_plat_flag("nvk_bc_batch", 1) != 0;'
    new = 'g.bc_batch_on = nvn_plat_flag("nvk_bc_batch", 0) != 0;'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "restore-full-barrier":
    p = mdir / "backend_vulkan_bc_batch.inc"
    s = p.read_text()
    old = '    __atomic_fetch_add(&g_bcb_stat[BCB_FLUSHES], 1, __ATOMIC_RELAXED);'
    new = old + '\n    full_barrier(c);'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "skip-partial-fill":
    p = mdir / "backend_vulkan_bc_batch.inc"
    s = p.read_text()
    old = '        if (ucov[u] >= utex[u]->bc_shadow_total) {'
    new = '        if (1) {'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
elif mut == "drop-overlap-flush":
    p = mdir / "backend_vulkan_bc_batch.inc"
    s = p.read_text()
    old = '            if (bc_batch_item_overlaps(&b->items[i], t, level, layer, off, ext, z)) { need_flush = overlap_flush = 1; break; }'
    new = '            (void)bc_batch_item_overlaps;'
    assert s.count(old) == 1, mut
    p.write_text(s.replace(old, new))
PYM
    compile -I "$mdir"
    log="$out/mut-$mutation.log"
    rc=0
    run 1 > "$log" 2>&1 || rc=$?
    if [ "$rc" = 0 ] && ! grep -qE "$validation" "$log"; then
        cat "$log"
        echo "【红】BC batch 负控 $mutation 没变红" >&2
        exit 1
    fi
    grep -E '^FAIL ' "$log" | head -5 || true
    if grep -qE 'SYNC-HAZARD-' "$log"; then echo "  (SyncVal hazard caught as expected)"; fi
    echo "【绿】BC batch 负控 $mutation 命中（rc=${rc}）"
done
echo '【负对照结束】'
