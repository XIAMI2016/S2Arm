// 遮挡查询正在计数时，首遇跳过照跳；被跳那笔按「可见」报：从跳过到下次重置，每次样本数报告至少是被跳那笔整张目标的像素 × 采样数（g_vis_floor）。
//   原先是不跳、干等管线（0100F2C0115B6000 全现编开局：被跳的全在遮挡查询里，样本数读成 0，停在标题前）；12-09 iPhone 实机上一款 Switch 2 游戏
//   因此在遮挡查询下等后台管线 32+ 次共 14.8 秒，不可跳的首遇 512 笔里 437 笔是这个原因。
// 生产函数 skip_safe / vis_skip_floor / vis_snapshot / vis_report_value / vis_clear / zskip_vis_dead 直接调；期望按 NVN 语义手写：
//   ① 没在计数：可跳；跳过不记补值（报告值 = 真实累计）
//   ② 在计数、下一条是样本数报告：可跳（skip_safe = 1）
//   ③ 1280×720 单采样目标上跳一笔 → 补值 921600；真实累计 0 时报告读 921600（旧代码读 0）
//   ④ 再在 4 倍多采样的 640×360 目标上跳一笔（921600）、又在 320×180 单采样上跳一笔（57600）→ 补值取最大，仍 921600
//   ⑤ 真实累计 2000000 大于补值：报告读真实值 2000000
//   ⑥ 重置（vis_clear）后补值清零：真实累计 5 → 报告读 5
//   ⑦ zskip_vis_dead（零源跳过仍按它判）：下一条是报告 → 0，下一条是重置 → 1
// 旧代码：② 的 skip_safe 为 0（红）；③ 读 0（红）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned checks, failures;
#define CHECK(c, ...) do { checks++; int ok = !!(c); failures += !ok; printf("%s ", ok ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static uint64_t buf[16];
static uint8_t *put(uint8_t *p, uint32_t op, uint64_t type) { op_hdr h = {op, 16}; memcpy(p, &h, sizeof h); memcpy(p + 8, &type, 8); return p + 16; }
static uint64_t report(uint64_t real) {   // 一次样本数报告：真实累计 real 全在已折叠的部分（没有未完成的槽）
    g_vis_base = real; vis_list *l = vis_snapshot(); uint64_t v = vis_report_value(l->base, l); free(l); return v;
}

int main(void) { @autoreleasepool {
    memset(&R, 0, sizeof R);   // 没有渲染目标：skip_safe 只剩着色器写存储一条
    g_vis_counting = 0; g_exec_next = NULL; vis_clear();
    g_pass.tw = 1280; g_pass.th = 720; g_pass.samples = 1; vis_skip_floor();
    CHECK(skip_safe(nil, nil) == 1 && g_vis_floor == 0 && report(0) == 0, "① 没在计数：可跳（%d）、不记补值（%llu）、报告 %llu（应 0）", skip_safe(nil, nil),
          (unsigned long long)g_vis_floor, (unsigned long long)report(0));

    g_vis_counting = 1; uint8_t *p = (uint8_t *)buf; put(p, OP_REPORT_COUNTER, NVN_COUNTER_TYPE_SAMPLES_PASSED); g_exec_next = p;
    CHECK(skip_safe(nil, nil) == 1, "② 在计数、下一条是样本数报告：可跳（skip_safe %d）", skip_safe(nil, nil));

    vis_skip_floor();
    CHECK(g_vis_floor == 921600 && report(0) == 921600, "③ 1280×720 单采样跳一笔：补值 %llu（应 921600）、真实 0 时报告 %llu（应 921600）",
          (unsigned long long)g_vis_floor, (unsigned long long)report(0));

    g_pass.tw = 640; g_pass.th = 360; g_pass.samples = 4; vis_skip_floor();
    g_pass.tw = 320; g_pass.th = 180; g_pass.samples = 1; vis_skip_floor();
    CHECK(g_vis_floor == 921600, "④ 再跳 640×360×4 与 320×180×1：补值取最大 %llu（应 921600）", (unsigned long long)g_vis_floor);

    CHECK(report(2000000) == 2000000, "⑤ 真实累计 2000000：报告 %llu（应 2000000）", (unsigned long long)report(2000000));

    vis_clear();
    CHECK(g_vis_floor == 0 && report(5) == 5, "⑥ 重置后：补值 %llu（应 0）、真实 5 时报告 %llu（应 5）", (unsigned long long)g_vis_floor, (unsigned long long)report(5));

    int dead_rep = zskip_vis_dead(); put(p, OP_RESET_COUNTER, NVN_COUNTER_TYPE_SAMPLES_PASSED); int dead_reset = zskip_vis_dead();
    CHECK(dead_rep == 0 && dead_reset == 1, "⑦ zskip_vis_dead：下一条报告 %d（应 0）、下一条重置 %d（应 1）", dead_rep, dead_reset);
    g_vis_counting = 0; vis_clear();
}
    printf("%s t_nvn_fsk_occl：%u 项，%u 项不符\n", failures ? "✗" : "✓", checks, failures);
    return failures ? 1 : 0;
}
