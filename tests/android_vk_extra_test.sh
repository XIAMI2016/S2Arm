#!/usr/bin/env bash
# 门禁只看：android/tests/vk/* android/tests/vkhost/* android/tests/first_draw_unnorm* android/native/nvn/backend_vulkan.c android/native/nvn/backend_vulkan_buf_pre.inc android/native/nvn/backend_vulkan_pre.inc android/native/nvn/backend_vulkan_rp_pre.inc android/native/nvn/backend_vulkan_teximg_pre.inc android/native/nvn/backend_vulkan_wsi.inc android/native/nvn/backend_vulkan_clear.inc android/native/nvn/backend_vulkan_draw_tex.inc android/native/nvn/backend_vulkan_draw_tex_spv.h graphics/nvn/replay/rp_draw_tex.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_format.c android/native/nvn/nvn_vk_driver_cache.c android/native/nvn/nvn_vk_driver_cache.h runtime/src/s2a_sha256.c runtime/src/s2a_sha256.h android/native/direct/spirv_workgroup.h android/native/direct/compile_worker.c android/native/direct/compile_worker.h android/native/gfx_plat/nvk_shader.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/gfx/nvn/nvn_backend.h graphics/nvn/gfx/nvn/nvn_obj.h graphics/nvn/gfx/nvn/nvn_refl.h android/native/direct/vk_device.c android/native/direct/vk_device.h android/native/direct/gs_path.c android/native/direct/gs_path.h graphics/nvn/gfx/tex/nvn_bcdec.c graphics/nvn/gfx/nvn/include/* tests/vulkan/* graphics/nvn/replay/rp_pass.c graphics/nvn/replay/rp_draw.c graphics/nvn/replay/rp_exec.c graphics/nvn/replay/rp_split.c graphics/nvn/replay/rp_res.c android/native/nvn/backend_vulkan_feedback.inc android/native/nvn/backend_vulkan_pool.inc android/native/nvn/backend_vulkan_gpl.inc android/native/nvn/nvn_vk_pipe_demand.c android/native/direct/libpack_vk.c android/tests/compute_image_query_gpu_test.py android/native/nvn/nvn_vk_program_result.c android/native/capprobe/capprobe_host.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/replay/nvn_unimpl.c android/native/direct/jv.c android/native/direct/json.c
# 门禁输入：android/tests/compute_image_query_gpu_test.py android/tests/vk/feedback_pool_mutation_test.py android/tests/vk/samp_plain_variant_mutation_test.py android/tests/vk/buf_pre_mutation_test.py tests/android_vk_extra_test.sh
# 安卓 Vulkan 后端独立负对照单测（12-09 接线，只派 Linux 门禁）：
#   ① android/tests/vk/feedback_pool_mutation_test.py：反馈对象池两个变异体（分配不复用 / 归还直接 free）须被 run.sh --fb-pool-only 拦住
#   ② android/tests/vk/samp_plain_variant_mutation_test.py：撤掉采样器原子快路的变异体须被 run.sh --sampler-minmax-only 拦住
#   ③ android/tests/compute_image_query_gpu_test.py：原版图像尺寸查询 SPIR-V 在 lavapipe + validation 上读回正确，错视图负对照须红
#   ④ android/tests/vk/buf_pre_mutation_test.py：大池镜像预分配的所有权、清单、预算和收尾负对照
#   反证输出各自包在「【负对照开始】」「【负对照结束】」里，本包装原样透传
#   要 Linux 宿主原生 lavapipe ICD + Khronos validation 层 + glslc + 固定 NDK 29（③ 取它的 Vulkan 头）；缺任一退 75「环境未就绪：缺 X」，不在门禁里装环境
set -u
H=$(cd "$(dirname "$0")/.." && pwd); cd "$H"
miss=()
[ "$(uname -s)" = Linux ] || miss+=("Linux 宿主（本机 $(uname -s)）")
icd=${S2A_LAVAPIPE_ICD:-}; [ -n "$icd" ] || for f in "$HOME/.local/share/vulkan/icd.d/lvp_icd.json" "$HOME/.local/share/vulkan/icd.d/lvp_icd."*.json /usr/share/vulkan/icd.d/lvp_icd.json /usr/share/vulkan/icd.d/lvp_icd.*.json; do [ -f "$f" ] && { icd=$f; break; }; done
[ -n "$icd" ] && [ -f "$icd" ] || miss+=("lavapipe ICD")
lay=${S2A_VK_LAYER_DIR:-}; [ -n "$lay" ] || for d in "$HOME/.local/share/vulkan/explicit_layer.d" /usr/share/vulkan/explicit_layer.d; do [ -f "$d/VkLayer_khronos_validation.json" ] && { lay=$d; break; }; done
[ -n "$lay" ] && [ -f "$lay/VkLayer_khronos_validation.json" ] || miss+=("Khronos validation 层")
[ -n "${GLSLC:-$(command -v glslc || true)}" ] || miss+=(glslc)
ndk=$(. android/tools/ndk_toolchain.sh && s2a_ndk_resolve 2> /dev/null) || ndk=
case "$ndk" in */29.0.14206865) ;; *) miss+=("固定 NDK 29.0.14206865") ;; esac
if [ ${#miss[@]} -gt 0 ]; then echo "环境未就绪：缺 $(IFS=、; echo "${miss[*]}")"; exit 75; fi
bad=0
for t in android/tests/vk/feedback_pool_mutation_test.py android/tests/vk/samp_plain_variant_mutation_test.py android/tests/compute_image_query_gpu_test.py; do
  echo "=== $t"
  S2A_LAVAPIPE_ICD=$icd S2A_VK_LAYER_DIR=$lay python3 "$t" || { echo "【红】$t 退出非 0"; bad=$((bad + 1)); }
done
S2A_LAVAPIPE_ICD=$icd S2A_VK_LAYER_DIR=$lay python3 android/tests/vk/buf_pre_mutation_test.py ||
  { echo "【红】buf_pre_mutation_test 退出非 0"; bad=$((bad + 1)); }
[ "$bad" = 0 ] && echo "PASS: 四支全过" || exit 1
