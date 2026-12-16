#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认执行 standalone/*.sh。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-texsub-async"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
test -f "$repo/build/c883-ndk/vulkan/vulkan_core.h"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_texsub_async.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c \
         android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c \
         graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_driver_cache.c android/native/nvn/nvn_vk_bcdec.c \
         runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
build() {
    local bin=$1 backend=$2
    cat > "$bin.c" <<'C'
#include <pthread.h>
static int fixture_mutex_lock(pthread_mutex_t *);
static int fixture_mutex_unlock(pthread_mutex_t *);
#define pthread_mutex_lock fixture_mutex_lock
#define pthread_mutex_unlock fixture_mutex_unlock
C
    printf '#include "%s"\n' "$backend" >> "$bin.c"
    cat >> "$bin.c" <<'C'
#undef pthread_mutex_lock
#undef pthread_mutex_unlock
static _Thread_local int fixture_owns_pool_lock;
static int fixture_mutex_lock(pthread_mutex_t *mu) {
    const int rc = pthread_mutex_lock(mu);
    if (mu == &g_texsub_mu && !rc) fixture_owns_pool_lock = 1;
    return rc;
}
static int fixture_mutex_unlock(pthread_mutex_t *mu) {
    if (mu == &g_texsub_mu) fixture_owns_pool_lock = 0;
    return pthread_mutex_unlock(mu);
}
void texsub_fixture_stats(uint64_t out[7]) {
    pthread_mutex_lock(&g_texsub_mu);
    out[0] = g_texsub_async.ready_hit;
    out[1] = g_texsub_async.sync_grow;
    out[2] = g_texsub_async.async_fail;
    out[3] = g_texsub.live_slabs;
    out[4] = 0;
    for (int i = 0; i < g_texsub.alloc.block_n; i++) out[4] += g_texsub.slabs[i].spare != 0;
    out[5] = g_texsub.vk_alloc_direct;
    out[6] = texsub_reserved_locked();
    pthread_mutex_unlock(&g_texsub_mu);
}
void texsub_fixture_report(void) {
    pthread_mutex_lock(&g_texsub_mu);
    nvn_gpu_vk_texsub_report_retained();
    pthread_mutex_unlock(&g_texsub_mu);
}
int texsub_fixture_unlocked(void) {
    return !fixture_owns_pool_lock;
}
C
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" "${src[@]}" "$bin.c" -Wl,--wrap=vkAllocateMemory -Wl,--wrap=vkFreeMemory \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
}
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
. "$repo/android/tests/vk/profile_env.sh"
unset VK_LAYER_ENABLES
backend="$repo/android/native/nvn/backend_vulkan.c"
build "$out/test" "$backend"
for dq in 0 1; do
    unset S2A_TEST_NVK_DQ
    if [ "$dq" -eq 1 ]; then export S2A_TEST_NVK_DQ=1; fi
    log="$out/dq-$dq.log"
    timeout 60 "$out/test" > "$log" 2>&1 || { cat "$log"; exit 1; }
    cat "$log"
    if grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"; then exit 1; fi
    echo "PASS texsub async DQ=$dq VVL+SyncVal=0"
done

python3 - "$backend" "$out" <<'PY'
from pathlib import Path
import sys

backend, out = map(Path, sys.argv[1:])
inc = backend.with_name('backend_vulkan_texsub_async.inc').read_text()
old = '            memory = texsub_make_slab(device, job.bytes, job.type);'
assert inc.count(old) == 1
locked = f'            pthread_mutex_lock(&g_texsub_mu);\n{old}\n            pthread_mutex_unlock(&g_texsub_mu);'
(out / 'texsub-locked.inc').write_text(inc.replace(old, locked))
(out / 'texsub-locked-backend.c').write_text(
    backend.read_text().replace('"backend_vulkan_texsub_async.inc"', '"texsub-locked.inc"'))
PY
build "$out/locked" "$out/texsub-locked-backend.c"
rc=0
timeout 8 "$out/locked" > "$out/locked.log" 2>&1 || rc=$?
test "$rc" -eq 124
grep -qFx 'texsub async worker held in the driver' "$out/locked.log"
echo 'PASS texsub mutation: backend worker holding the pool lock prevents foreground progress'
