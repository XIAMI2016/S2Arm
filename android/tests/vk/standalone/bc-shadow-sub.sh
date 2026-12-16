#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bc-shadow-sub。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bc-shadow-sub"
mkdir -p "$out"
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
sources=("$repo/android/tests/vk/t_bc_shadow_sub.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    sources+=("$repo/$f")
done
cat > "$build/backend.c" <<'C'
#include "backend_vulkan.c"
void bc_shsub_fixture_probe(nvn_gpu_tex th, VkBuffer *buf, VkDeviceSize *off, VkDeviceSize *len, int *is_sub) {
    struct nvn_gpu_tex_s *t = th;
    if (buf) *buf = t ? t->bc_sbuf : VK_NULL_HANDLE;
    if (off) *off = t ? t->bc_soff : 0;
    if (len) *len = t ? t->bc_slen : 0;
    if (is_sub) *is_sub = (t && t->bc_sblk != NULL) ? 1 : 0;
}
int bc_shsub_fixture_unwrap(nvn_gpu_cmd ch, nvn_gpu_tex src_tex, nvn_gpu_tex dst_tex) {
    struct nvn_gpu_cmd_s *c = ch;
    struct nvn_gpu_tex_s *t = src_tex, *target = dst_tex;
    if (!t || !t->bc_sbuf || !target) return 0;
    cmd_ref(c, t, REF_TEX);
    if (!bc_decoder_ready(c)) return 0;
    for (uint32_t l = 0; l < t->levels && rc_is(c->sticky, NVN_GPU_OK); l++) {
        const uint32_t w = t->w >> l ? t->w >> l : 1;
        const uint32_t h = t->h >> l ? t->h >> l : 1;
        uint64_t offset, row, plane, total;
        uint32_t layers;
        if (!bc_shadow_layout(t, 8, l, &offset, &row, &plane, &layers, &total)) return 0;
        if (!bc_shadow_ensure(c, target, total)) return 0;
        for (uint32_t layer = 0; layer < layers && rc_is(c->sticky, NVN_GPU_OK); layer++) {
            const uint64_t at = offset + (uint64_t)layer * plane;
            if (!bc_record_slice(c, target, t->bc_sbuf, t->bc_soff + at, ((uint64_t)h + 3) / 4, row, at, row,
                                 l, layer, (VkOffset3D){0}, (VkExtent3D){w, h, 1}, 0))
                return 0;
        }
    }
    return rc_is(c->sticky, NVN_GPU_OK);
}
void bc_shsub_fixture_drain(void) {
    vk_dq_drain();
    pthread_mutex_lock(&g_mu);
    while (g.busy || g.qhead) {
        pthread_mutex_unlock(&g_mu);
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&g_mu);
    }
    pthread_mutex_unlock(&g_mu);
}
C
compile() {
    local extra=("$@")
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
        "${extra[@]}" "${inc[@]}" "${sources[@]}" "$build/backend.c" -Wl,--gc-sections \
        -lvulkan -lpthread -lm -o "$build/test"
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
       ! grep -qx 'BC shadow-sub failures=0' "$log"; then
        echo "【红】BC shadow-sub DQ=$dq 失败 rc=$rc" >&2
        exit 1
    fi
    echo "【绿】BC shadow-sub DQ=${dq}，VVL + SyncVal 0 错 0 告警"
done

if [ -z "${S2A_SIM_TIER:-}" ]; then   # 负对照只在基线跑，模拟档不重跑（理由见 sim_tiers.sh「负对照只在基线跑」）
echo '【负对照开始】'
for mutation in default-off restore-whole-size drop-batch-copy-soff drop-readback-soff skip-free-return; do
    mdir="$build/mut-$mutation"
    mkdir -p "$mdir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$mdir/backend_vulkan.c"
    # 批上传路径在包含文件里：放一份进变体目录，#include "…" 先找 backend_vulkan.c 所在目录（只改目标那份）
    cp "$repo/android/native/nvn/backend_vulkan_bc_batch.inc" "$mdir/backend_vulkan_bc_batch.inc"
    python3 - "$mdir" "$mutation" <<'PYM'
from pathlib import Path
import sys
mdir = Path(sys.argv[1])
mut = sys.argv[2]
p = mdir / "backend_vulkan.c"
if mut in ("restore-whole-size", "drop-batch-copy-soff"):
    p = mdir / "backend_vulkan_bc_batch.inc"   # 部分上传走批路径的 Wave 0 清零 / 1b 合并拷贝（nvk_bc_batch 缺省开）
s = p.read_text()
if mut == "default-off":
    old = 'g.bc_shadow_sub_on = nvn_plat_flag("nvk_bc_shadow_sub", 1) != 0;'
    new = 'g.bc_shadow_sub_on = nvn_plat_flag("nvk_bc_shadow_sub", 0) != 0;'
elif mut == "restore-whole-size":
    old = 'vkCmdFillBuffer(c->cb, utex[u]->bc_sbuf, utex[u]->bc_soff, bc_shadow_fill_len(utex[u]), 0);'
    new = 'vkCmdFillBuffer(c->cb, utex[u]->bc_sbuf, 0, VK_WHOLE_SIZE, 0);'
elif mut == "drop-batch-copy-soff":
    old = 'tight_rg[cnt++] = (VkBufferCopy){b->items[i].soff, b->items[i].t->bc_soff + b->items[i].shadow_dst,'
    new = 'tight_rg[cnt++] = (VkBufferCopy){b->items[i].soff, b->items[i].shadow_dst,'
elif mut == "drop-readback-soff":
    old = 'uint64_t src = t->bc_soff + loff + (uint64_t)slice * sp + (uint64_t)(o.y / 4) * rp + (uint64_t)(o.x / 4) * (uint32_t)bb;'
    new = 'uint64_t src = loff + (uint64_t)slice * sp + (uint64_t)(o.y / 4) * rp + (uint64_t)(o.x / 4) * (uint32_t)bb;'
elif mut == "skip-free-return":
    old = 'bc_shsub_free(t->bc_soff, t->bc_slen, t->bc_sblk);'
    new = '(void)bc_shsub_free;'
assert s.count(old) == 1, mut
p.write_text(s.replace(old, new))
PYM
    compile -I "$mdir"
    log="$out/mut-$mutation.log"
    rc=0
    run 1 > "$log" 2>&1 || rc=$?
    if [ "$rc" = 0 ] && ! grep -qE "$validation" "$log"; then
        cat "$log"
        echo "【红】BC shadow-sub 负控 $mutation 没变红" >&2
        exit 1
    fi
    grep -E '^FAIL ' "$log" | head -5 || true
    if grep -qE 'SYNC-HAZARD-' "$log"; then echo "  (SyncVal hazard caught as expected)"; fi
    echo "【绿】BC shadow-sub 负控 $mutation 命中（rc=${rc}）"
done
echo '【负对照结束】'
else echo "负对照：模拟档 ${S2A_SIM_TIER} 不重跑（基线已跑）"
fi   # 负对照段（段内有 here-doc，不缩进）
