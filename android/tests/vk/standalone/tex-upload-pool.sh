#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --tex-upload-pool
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-tex-upload-pool"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=()
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do
    common_src+=("$repo/$f")
done

build_bin() {
    local inc_dir=$1 backend_c=$2 bin=$3
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -I "$inc_dir" "${inc[@]}" \
        "$repo/android/tests/vk/t_tex_upload_pool.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--wrap=vkCreateBuffer -Wl,--wrap=vkDestroyBuffer -Wl,--gc-sections -lvulkan -lpthread -lm -o "$bin"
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
    local bin=$1 flag=$2 tag=$3
    local log="$out/${tag}.log"
    set +e
    timeout 120 "$bin" "$flag" 2>&1 | tee "$log"
    local rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$log" ||
       ! grep -q "tex-upload-pool flag=${flag} .* cases=7 failures=0" "$log"; then
        echo "【红】tex-upload-pool ${tag}: rc=${rc} or validation failure" >&2
        failed=1
    fi
}

run_cfg "$out/test" default "default"
run_cfg "$out/test" 0 "f0"
run_cfg "$out/test" 1 "f1"
run_cfg "$out/test" pretouch "pretouch"

if ! timeout 60 "$out/test" default tiers > "$out/tiers.log" 2>&1 ||
   grep -qE "$validation_diagnostic" "$out/tiers.log" ||
   ! grep -Fxq 'heap tiers cases=3 failures=0' "$out/tiers.log"; then
    cat "$out/tiers.log"
    failed=1
else
    grep '^heap tier' "$out/tiers.log"
fi

if ! timeout 60 "$out/test" default pressure > "$out/pressure.log" 2>&1 ||
   grep -qE "$validation_diagnostic" "$out/pressure.log"; then
    cat "$out/pressure.log"
    failed=1
else
    grep '^bucket pressure' "$out/pressure.log"
fi

ac_log="$out/abort-close.log"
if ! timeout 120 "$out/test" default abort-close > "$ac_log" 2>&1 ||
   grep -qE "$validation_diagnostic|ERROR: (Address|Leak|Thread)Sanitizer|runtime error:" "$ac_log" ||
   ! grep -Fxq 'staging-abort-close old_destroys=1 new_destroys=1 failures=0' "$ac_log"; then
    cat "$ac_log"
    failed=1
else
    grep '^staging-abort-close ' "$ac_log"
    echo "PASS staging abort-close barrier"
fi

# 变异负对照：跳过 tex_batch_overlaps 重叠区检测，使 Case 2 跨两次 vkCmdCopyBufferToImage 的同 mip 重叠写
# 不插图像 WAW 屏障，确认 Khronos SyncVal 立即拦截 SYNC-HAZARD-WRITE-AFTER-WRITE 与计数断言（不回流主输出）。
echo "【负对照开始】tex-upload-pool：跳过 tex_batch_overlaps 重叠检测（预期 SyncVal WAW 与计数断言拦截，不回流主输出）"
mut="$out/mut"
mkdir -p "$mut"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mut/backend_vulkan_tex_pool.inc" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'if (tex_batch_overlaps(c, aspect, level, layer, bc->imageOffset, bc->imageExtent)) need_waw = 1;'
new = 'if (0 && tex_batch_overlaps(c, aspect, level, layer, bc->imageOffset, bc->imageExtent)) need_waw = 1;'
assert old in src, 'tex-upload-pool mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut" "$mut/backend_vulkan.c" "$mut/test"
set +e
(timeout 60 "$mut/test" 1 > "$mut/run.log" 2>&1) 2>/dev/null
mut_rc=$?
set -e
mut_sync=$(grep -c 'SYNC-HAZARD-WRITE-AFTER-WRITE' "$mut/run.log" || true)
mut_vvl=$(grep -cE 'Validation Error|VUID-' "$mut/run.log" || true)
mut_fail=$(grep -c 'FAIL ' "$mut/run.log" || true)
if [ "$mut_sync" -eq 0 ] || [ "$mut_vvl" -eq 0 ] || [ "$mut_rc" -eq 0 ] || [ "$mut_fail" -eq 0 ]; then
    echo "【红】tex-upload-pool 变异负对照未按预期拦截（rc=${mut_rc}, sync=${mut_sync}, vvl=${mut_vvl}, fail=${mut_fail}）" >&2
    failed=1
else
    echo "tex-upload-pool 变异负对照 PASS：SyncVal 与断言已拦截（rc=${mut_rc}, WAW命中=${mut_sync}, 校验命中=${mut_vvl}, 断言命中=${mut_fail}）"
fi
echo "【负对照结束】"

# 变异负对照 2：撤掉 16 MiB 块分配 OOM 后回退精确请求大小的路径，确认 pressure 用例拦截（不回流主输出）。
echo "【负对照开始】tex-upload-pool：撤掉桶分配 OOM 回退精确大小（预期 pressure 断言拦截，不回流主输出）"
mut_oom="$out/mut-oom"
mkdir -p "$mut_oom"
cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mut_oom/backend_vulkan_tex_pool.inc"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_oom/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'if (rc_is(result, NVN_GPU_E_OOM) && cap > requested)'
new = 'if (0 && rc_is(result, NVN_GPU_E_OOM) && cap > requested)'
assert src.count(old) == 1, 'tex-upload-pool oom fallback mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut_oom" "$mut_oom/backend_vulkan.c" "$mut_oom/test"
set +e
(timeout 60 "$mut_oom/test" default pressure > "$mut_oom/run.log" 2>&1) 2>/dev/null
oom_rc=$?
set -e
oom_vvl=$(grep -cE "$validation_diagnostic" "$mut_oom/run.log" || true)
oom_fail=$(grep -c 'FAIL rounded bucket refused; requested size must still fit' "$mut_oom/run.log" || true)
if [ "$oom_rc" -eq 0 ] || [ "$oom_fail" -eq 0 ] || [ "$oom_vvl" -ne 0 ]; then
    echo "【红】tex-upload-pool 桶回退变异负对照未按预期拦截（rc=${oom_rc}, fail=${oom_fail}, vvl=${oom_vvl}）" >&2
    cat "$mut_oom/run.log" >&2
    failed=1
else
    echo "tex-upload-pool 桶回退变异负对照 PASS：pressure 断言已拦截（rc=${oom_rc}, 断言命中=${oom_fail}）"
fi
echo "【负对照结束】"

# 变异负对照 3：撤掉统一 16MiB 块（回到精确桶），c7 的 32 笔 300KiB 碎片断言必须红。
echo "【负对照开始】tex-upload-pool：撤掉统一 16MiB 块（c1 碎片断言应红）"
mut16="$out/mut-16"
mkdir -p "$mut16"
cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mut16/backend_vulkan_tex_pool.inc"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut16/backend_vulkan.c"
python3 - "$mut16/backend_vulkan_tex_pool.inc" <<'PY'
import sys
p = sys.argv[1]
src = open(p, 'r', encoding='utf-8').read()
old = 'return TEX_STG_MAX;   // >256KB 的统一 16MB 块：块内由 arena bump，消除精确桶碎裂'
new = 'return cap;'
assert old in src, 'tex-upload-pool 16MiB mutation anchor missing'
open(p, 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut16" "$mut16/backend_vulkan.c" "$mut16/test"
set +e
(timeout 60 "$mut16/test" 1 > "$mut16/run.log" 2>&1) 2>/dev/null
m16_rc=$?
set -e
m16_fail=$(grep -c 'c7 300KiB x32 stg_miss=' "$mut16/run.log" || true)
if [ "$m16_rc" -ne 1 ] || [ "$m16_fail" -eq 0 ] || grep -qE "$validation_diagnostic" "$mut16/run.log"; then
    echo "【红】16MiB 块负对照未拦截（rc=${m16_rc}, fail=${m16_fail}）" >&2
    failed=1
else
    echo "tex-upload-pool 16MiB 块负对照 PASS：碎片断言已拦截（rc=${m16_rc}, 断言命中=${m16_fail}）"
fi
echo "【负对照结束】"

# 变异负对照 4：撤掉 5s idle trim，c6 的 48->32MiB 断言必须红。
echo "【负对照开始】tex-upload-pool：撤掉 5s idle trim（c6 断言应红）"
muttrim="$out/mut-trim"
mkdir -p "$muttrim"
cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$muttrim/backend_vulkan_tex_pool.inc"
cp "$repo/android/native/nvn/backend_vulkan.c" "$muttrim/backend_vulkan.c"
python3 - "$muttrim/backend_vulkan_tex_pool.inc" <<'PY'
import sys
p = sys.argv[1]
src = open(p, 'r', encoding='utf-8').read()
old = '    if (g_seg_closed || g_tex_stg_bytes <= g_tex_stg_idle || !g_tex_stg_last_ns) return;'
new = '    return;'
assert old in src, 'tex-upload-pool trim mutation anchor missing'
open(p, 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$muttrim" "$muttrim/backend_vulkan.c" "$muttrim/test"
set +e
(timeout 60 "$muttrim/test" 1 > "$muttrim/run.log" 2>&1) 2>/dev/null
mt_rc=$?
set -e
mt_fail=$(grep -c 'c6 trim before=' "$muttrim/run.log" || true)
if [ "$mt_rc" -ne 1 ] || [ "$mt_fail" -eq 0 ] || grep -qE "$validation_diagnostic" "$muttrim/run.log"; then
    echo "【红】idle trim 负对照未拦截（rc=${mt_rc}, fail=${mt_fail}）" >&2
    failed=1
else
    echo "tex-upload-pool idle trim 负对照 PASS：断言已拦截（rc=${mt_rc}, 断言命中=${mt_fail}）"
fi
echo "【负对照结束】"


# 变异负对照 5：撤掉「首次取块前不裁剪」守卫，预触块会被 5s 空闲裁光，pretouch 断言必须红。
echo "【负对照开始】tex-upload-pool：撤掉预触保留守卫（首次上传前裁剪，prewarm 断言应红）"
mutpre="$out/mut-pre"
mkdir -p "$mutpre"
cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mutpre/backend_vulkan_tex_pool.inc"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mutpre/backend_vulkan.c"
python3 - "$mutpre/backend_vulkan_tex_pool.inc" <<'PY'
import sys
p = sys.argv[1]
src = open(p, 'r', encoding='utf-8').read()
old = '    if (!g_tex_stg_used) return;   // 预触是给首次贴图爆传的：第一次取块之前不裁，否则 5s 空闲就把预触块放掉了'
new = '    // mutated: guard removed'
assert old in src, 'tex-upload-pool pretouch mutation anchor missing'
open(p, 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mutpre" "$mutpre/backend_vulkan.c" "$mutpre/test"
set +e
(timeout 60 "$mutpre/test" pretouch > "$mutpre/run.log" 2>&1) 2>/dev/null
mp_rc=$?
set -e
mp_fail=$(grep -c 'prewarm kept before first upload' "$mutpre/run.log" || true)
if [ "$mp_rc" -ne 1 ] || [ "$mp_fail" -eq 0 ] || grep -qE "$validation_diagnostic" "$mutpre/run.log"; then
    echo "【红】预触保留负对照未拦截（rc=${mp_rc}, fail=${mp_fail}）" >&2
    failed=1
else
    echo "tex-upload-pool 预触保留负对照 PASS：断言已拦截（rc=${mp_rc}, 断言命中=${mp_fail}）"
fi
echo "【负对照结束】"

# 仅改变生产缺省值，三档用例必须发现没有预触。
mut_default="$out/mut-default"
mkdir -p "$mut_default"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut_default/backend_vulkan.c"
src="$repo/android/native/nvn/backend_vulkan_tex_pool.inc"
[ "$(grep -Fc 'nvn_plat_flag("nvk_stg_pretouch", 1)' "$src")" -eq 1 ]
sed 's/nvn_plat_flag("nvk_stg_pretouch", 1)/nvn_plat_flag("nvk_stg_pretouch", 0)/' \
    "$src" > "$mut_default/backend_vulkan_tex_pool.inc"
build_bin "$mut_default" "$mut_default/backend_vulkan.c" "$mut_default/test"
default_rc=0
timeout 60 "$mut_default/test" default tiers > "$mut_default/run.log" 2>&1 || default_rc=$?
echo "【负对照开始】tex-upload-pool：关闭缺省预触（三档断言应红）"
if [ "$default_rc" -ne 1 ] || ! grep -Fxq 'heap tiers cases=3 failures=3' "$mut_default/run.log" ||
   grep -qE "$validation_diagnostic" "$mut_default/run.log"; then
    cat "$mut_default/run.log"
    echo "【红】缺省预触负对照未拦截（rc=${default_rc}）" >&2
    failed=1
else
    grep '^FAIL heap tier' "$mut_default/run.log"
    echo "tex-upload-pool 缺省预触负对照 PASS：3 个档位断言均已拦截"
fi
echo "【负对照结束】"

# 变异负对照：移除 nvn_gpu_close() 对 g.abort_active == 0 的等待，确认 abort-close 确定性屏障用例立即转红（短 close 不再超时或触发双销毁/校验错）。
echo "【负对照开始】tex-upload-pool：移除 abort_active 等待（abort-close 断言应红）"
mut_ac="$out/mut-abort-close"
mkdir -p "$mut_ac"
cp "$repo/android/native/nvn/backend_vulkan_tex_pool.inc" "$mut_ac/backend_vulkan_tex_pool.inc"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut_ac/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'g.commit_active == 0 && g.abort_active == 0 &&'
new = 'g.commit_active == 0 && 1 &&'
assert old in src, 'abort_active mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut_ac" "$mut_ac/backend_vulkan.c" "$mut_ac/test"
set +e
(timeout 60 "$mut_ac/test" default abort-close > "$mut_ac/run.log" 2>&1) 2>/dev/null
ac_mut_rc=$?
set -e
ac_mut_fail=$(grep -m1 '^FAIL ' "$mut_ac/run.log" || true)
if [ "$ac_mut_rc" -ne 86 ] ||
   ! printf '%s\n' "$ac_mut_fail" | grep -qFx 'FAIL short close during concurrent abort eviction must timeout and preserve objects (rc=0 d0=1 d1=1)' ||
   grep -qE "$validation_diagnostic" "$mut_ac/run.log"; then
    echo "【红】abort_active 负对照未按预期拦截（rc=${ac_mut_rc}, fail=${ac_mut_fail}）" >&2
    cat "$mut_ac/run.log" >&2
    failed=1
else
    echo "tex-upload-pool abort_active 负对照 PASS：rc=${ac_mut_rc}, ${ac_mut_fail}"
fi
echo "【负对照结束】"

exit "$failed"
