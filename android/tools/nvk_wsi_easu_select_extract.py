import hashlib
import re
import sys
from pathlib import Path


def section(source, first, after):
    start = source.find(first)
    end = source.find(after, start + len(first))
    if start < 0 or end < 0:
        raise SystemExit(f"Missing production section: {first!r} through {after!r}")
    return source[start:end]


def function(source, name):
    pattern = rf"^static \w+ {name}\(.*?^\}}$"
    match = re.search(pattern, source, re.MULTILINE | re.DOTALL)
    if not match:
        raise SystemExit(f"Missing production function: {name}")
    return match[0]


root, out = map(Path, sys.argv[1:3])
mode = sys.argv[3]
native = root / "android/native/nvn"
wsi = (native / "backend_vulkan_wsi.inc").read_text(encoding="utf-8")
easu = (native / "backend_vulkan_easu.inc").read_text(encoding="utf-8")
if mode == "omit_integer_guard":
    guard = "if (dw % sw == 0 && dh % sh == 0) return EASU_RECT_SKIP;"
    if easu.count(guard) != 1:
        raise SystemExit("Expected exactly one production integer-scale guard")
    easu = easu.replace(guard, "")
elif mode == "skip_logged_as_failure":
    # 变异体：EASU_RECT_SKIP（er=-1）被当作失败记录 "回落" 日志；
    # "same" 场景 eligible=1, er=-1，logs 从 0 变 1，CHECK(logs==failed) 必红。
    pass  # dispatch 在下方替换
elif mode == "return_zero_as_success":
    # 变异体：把 wsi_compose_easu 返回 0 误判为成功；
    # "fractional-failure" 场景 er=0 → upscaled 从 0 变 1，测试必须拦截。
    pass  # easu/wsi 源文本不变；dispatch 在下方替换
elif mode == "fsr_maps_to_easu":
    # 变异体：画质提升 Fsr 读成模式 1（只 EASU）；ENV Fsr 期望模式 2 必红。
    needle = '!strcmp(f, "Fsr") ? 2'
    if wsi.count(needle) != 1:
        raise SystemExit("Expected exactly one Fsr mapping")
    wsi = wsi.replace(needle, '!strcmp(f, "Fsr") ? 1')
elif mode == "xengine_no_fsr_fallback":
    # 变异体：XEngine 录不了时不再按 FSR、直接报失败；xengine-fails-to-fsr 必红。
    needle = "        mode = 2;\n    }\n    const VkRect2D phys_scissor"
    if wsi.count(needle) != 1:
        raise SystemExit("Expected exactly one XEngine fallback")
    wsi = wsi.replace(needle, "        if (cleared) return 0;\n        mode = 2;\n    }\n    const VkRect2D phys_scissor")
elif mode == "prerotated_keeps_fsr":
    # 变异体：预旋转的交换链也走 FSR（FSR 的中间图与整块拷贝不带旋转，画面会转错）；fsr-prerotated-to-easu 必红。
    needle = "    if (mode >= 2 && s->pretransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {"
    if wsi.count(needle) != 1:
        raise SystemExit("Expected exactly one pretransform redirect")
    wsi = wsi.replace(needle, "    if (0) {")
elif mode == "nearest_ignored":
    # 变异体：画质提升 Nearest 不改缩放拷贝的滤镜；ENV Nearest 期望最近邻必红。
    needle = '!(sf && !strcmp(sf, "Nearest")) && '
    if wsi.count(needle) != 1:
        raise SystemExit("Expected exactly one Nearest check")
    wsi = wsi.replace(needle, "(sf || 1) && ")
elif mode == "candidate":
    print("WSI_SHA256", hashlib.sha256(wsi.encode()).hexdigest())
    print("EASU_SHA256", hashlib.sha256(easu.encode()).hexdigest())
else:
    raise SystemExit(f"Unknown extraction mode: {mode}")

present = section(wsi, "\nnvn_gpu_rc nvn_gpu_present(", "\n}")
dispatch = section(present, "    int upscaled = 0, elig = 0, up = 0;", "    // 内部段：")
if mode == "return_zero_as_success":
    needle = "upscaled = er > 0;"
    if dispatch.count(needle) != 1:
        raise SystemExit("Expected exactly one upscaled assignment in dispatch")
    dispatch = dispatch.replace(needle, "upscaled = er >= 0;")
elif mode == "skip_logged_as_failure":
    needle = 'if (er == 0) nvn_plat_log'
    if dispatch.count(needle) != 1:
        raise SystemExit("Expected exactly one er==0 log in dispatch")
    dispatch = dispatch.replace(needle, 'if (er <= 0) nvn_plat_log')
parts = [
    section(easu, "struct easu_rects {", "// 无效矩形"),
    section(wsi, "enum wsi_single_fallback {", "static int wsi_single_fallback("),
    function(easu, "easu_opt_on"),
    function(easu, "easu_rects_prepare"),
    section(wsi, "static const char *wsi_scaling_filter(void) {", "\n}\n") + "\n}\n",   # 返回指针，function() 的 \w+ 认不出
    function(wsi, "wsi_upscale_mode"),
    *(
        function(wsi, name)
        for name in (
            "wsi_compose_begin",
            "wsi_compose_end",
            "wsi_blit_rects",
            "wsi_blit_filter",
            "wsi_clear_color",
            "wsi_clear_background",
            "wsi_compose_blit",
            "wsi_compose_easu",
        )
    ),
    """static int run_present_selection(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s,
                                 uint32_t idx, struct nvn_gpu_tex_s *st,
                                 const nvn_gpu_present_desc *d, VkFormatProperties fp,
                                 int encode, int rotate, int *upscaled_result) {
    nvn_gpu_rc out = 0;
    nvn_gpu_err *err = NULL;
    struct nvn_gpu_cmd_s *ch = c;
    uint32_t sem = 0;
    struct isig_slot *isig = NULL;   // 生产里由 idle_sig_record 给；这里不录
""",
    dispatch,
    """    *upscaled_result = upscaled;
    return ok && rotation_ok;
done:
    return 0;
}
""",
]
out.mkdir(parents=True, exist_ok=True)
(out / "nvn_wsi_easu_production.inc").write_text("\n".join(parts), encoding="utf-8")
