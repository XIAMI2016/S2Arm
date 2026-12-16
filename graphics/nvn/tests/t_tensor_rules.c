// t_tensor_rules：张量核超分网络顶替的共用规则（graphics/nvn/gfx/nvn/tensor_rules.h，苹果 nvn_tensor.inc 与安卓回放层同一份）。期望全部手算：
//   ① 识别：一条 HMMA + 一条带符号平方 HMUL2 + 一条 HSETP2 0.04045 → 1 / 1 / 1；没有 HMMA 时平方与 sRGB 不数（不是网络）
//   ② 输出域：平方优先于 sRGB；③ 候选输入：1–4 倍、宽高比差 < 2%；④ 绑定族：恰好 1 贴图 + 1 图 + 1 个 0–7 号推常量槽
//   ⑤ 平方族有效区域：画面只占输入左上 1/4、宿主放宽 4/3 倍两例，及四种不成立；⑥ 分屏族：左右分屏右半块，及越界 / 超 4 倍 / 宽高比不符
//   ⑦ 换域公式：x·|x|、sRGB 解码（IEC 61966-2-1）
#include "../gfx/nvn/tensor_rules.h"
#include <stdio.h>
static int bad;
static void ck(int ok, const char *m) { printf("%s %s\n", ok ? "✓" : "✗", m); if (!ok) bad++; }
static void put_i(uint8_t *p, int off, int32_t v) { memcpy(p + off, &v, 4); }
static void put_f(uint8_t *p, int off, float v) { memcpy(p + off, &v, 4); }
static void ins(uint8_t *c, int k, uint64_t lo, uint64_t hi) { memcpy(c + 16 * k, &lo, 8); memcpy(c + 16 * k + 8, &hi, 8); }
static int near(float a, float b) { return fabsf(a - b) <= 1e-6f * (1.0f + fabsf(b)); }
int main(void) {
    uint8_t code[64] = {0};
    ins(code, 0, 0x23c, 0);                                               // HMMA
    ins(code, 1, 0x232ull | 5ull << 24 | 5ull << 32 | 1ull << 62, 0);    // HMUL2 R?, R5, |R5|：A = B = 5，B 带绝对值，两边不取负、半字选择同
    ins(code, 2, 0x434ull | 0x292d292dull << 32, 0);                     // HSETP2 R?, R?, 0.04045（两个半字 0x292d）
    ins(code, 3, 0x123, 0);                                               // 别的指令
    s2a_tensor_class k = s2a_tensor_classify(code, sizeof code);
    ck(k.hmma == 1 && k.hsq == 1 && k.srgb == 1, "① 识别：HMMA 1、带符号平方 1、sRGB 门限 1");
    ins(code, 0, 0x123, 0);
    k = s2a_tensor_classify(code, sizeof code);
    ck(k.hmma == 0 && k.hsq == 0 && k.srgb == 0, "① 没有 HMMA：不是网络，平方 / sRGB 都不数");
    k = s2a_tensor_classify(NULL, 64);
    ck(k.hmma == 0, "① 代码区为空：0");

    ck(s2a_tensor_domain(1, 0) == 1 && s2a_tensor_domain(0, 3) == 2 && s2a_tensor_domain(2, 2) == 1 && s2a_tensor_domain(0, 0) == 0, "② 输出域：平方 1、sRGB 2、两样都有按平方、都没有同域 0");

    ck(s2a_tensor_input_ok(1920, 1080, 960, 540) && s2a_tensor_input_ok(1920, 1080, 1920, 1080) && s2a_tensor_input_ok(1920, 1080, 480, 270), "③ 1080p 输出：2 倍 / 1 倍 / 4 倍的 16:9 输入都可选");
    ck(!s2a_tensor_input_ok(1920, 1080, 400, 225), "③ 4.8 倍：不选");
    ck(!s2a_tensor_input_ok(1920, 1080, 2000, 1125), "③ 输入比输出大：不选");
    ck(s2a_tensor_input_ok(1920, 1080, 1000, 570) && !s2a_tensor_input_ok(1920, 1080, 1000, 580), "③ 宽高比差 1.3% 可选、3.0% 不选");
    ck(!s2a_tensor_input_ok(1920, 1080, 0, 540) && !s2a_tensor_input_ok(0, 1080, 960, 540), "③ 宽或高为 0：不选");

    ck(s2a_tensor_push_family(1, 1, 3) == 3 && s2a_tensor_push_family(2, 1, 3) < 0 && s2a_tensor_push_family(1, 0, 3) < 0
       && s2a_tensor_push_family(1, 1, 99) < 0 && s2a_tensor_push_family(1, 1, -1) < 0 && s2a_tensor_push_family(1, 1, 8) < 0, "④ 绑定族：只有 1 贴图 + 1 图 + 0–7 号槽成立");

    uint8_t p[256]; uint32_t r[8]; float kk[2]; int32_t d[4];
    memset(p, 0, sizeof p); put_i(p, 16, 0); put_i(p, 20, 0); put_i(p, 96, 1920); put_i(p, 100, 1080); put_f(p, 104, 0.5f / 1920); put_f(p, 108, 0.5f / 1080);
    int ok = s2a_tensor_rect(p, 1920, 1080, 1920, 1080, 1920, 1080, r, kk, d);
    ck(ok && r[0] == 960 && r[1] == 540 && r[2] == 0 && r[3] == 0 && r[4] == 1920 && r[5] == 1080, "⑤ 画面只画在输入左上 1/4：输入内容 960x540 → 整张输出 1920x1080");
    memset(p, 0, sizeof p); put_i(p, 16, 480); put_i(p, 20, 270); put_i(p, 96, 960); put_i(p, 100, 540); put_f(p, 104, 640.0f / (960 * 1280)); put_f(p, 108, 360.0f / (540 * 720));
    ok = s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d);
    ck(ok && r[0] == 640 && r[1] == 360 && r[2] == 640 && r[3] == 360 && r[4] == 1280 && r[5] == 720, "⑤ 宿主放宽 4/3 倍：输出起点 (480,270) 宽高 960x540 → (640,360) 1280x720，输入内容 640x360");
    put_i(p, 96, 0);
    ck(!s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d) && d[2] == 0, "⑤ 宽为 0：不成立，报红用的原值带回");
    put_i(p, 96, 960); put_f(p, 104, -1.0f);
    ck(!s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d), "⑤ 步长为负：不成立");
    put_f(p, 104, NAN);
    ck(!s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d), "⑤ 步长非有限：不成立");
    put_f(p, 104, 640.0f / (960 * 1280)); put_i(p, 16, 1500);
    ck(!s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d), "⑤ 输出区域越出输出图（2000 + 1280 > 2560）：不成立");
    put_i(p, 16, 480); put_f(p, 104, 2.0f / 960);
    ck(!s2a_tensor_rect(p, 1920, 1080, 2560, 1440, 1280, 720, r, kk, d), "⑤ 输入内容宽 2560 超过输入图 1280：不成立");

    memset(p, 0, sizeof p);
    put_i(p, 0, 342); put_i(p, 4, 0); put_i(p, 8, 341); put_i(p, 12, 383);        // 输入区域：右半块 342x384
    put_i(p, 16, 1024); put_i(p, 20, 0); put_i(p, 24, 1023); put_i(p, 28, 1151); // 输出区域：右半边 1024x1152
    ok = s2a_tensor_rect_io(p, 684, 384, 684, 384, 2048, 1152, 2048, 1152, r);
    ck(ok && r[0] == 342 && r[1] == 384 && r[2] == 1024 && r[3] == 0 && r[4] == 1024 && r[5] == 1152 && r[6] == 342 && r[7] == 0, "⑥ 左右分屏右半边：输入 (342,0) 342x384 → 输出 (1024,0) 1024x1152");
    put_i(p, 16, 1025);
    ck(!s2a_tensor_rect_io(p, 684, 384, 684, 384, 2048, 1152, 2048, 1152, r), "⑥ 输出区域越出（1025 + 1024 > 2048）：不成立");
    put_i(p, 16, 1024); put_i(p, 8, 199); put_i(p, 12, 224);
    ck(!s2a_tensor_rect_io(p, 684, 384, 684, 384, 2048, 1152, 2048, 1152, r), "⑥ 放大 5.12 倍：不成立");
    put_i(p, 8, 341); put_i(p, 12, 299);
    ck(!s2a_tensor_rect_io(p, 684, 384, 684, 384, 2048, 1152, 2048, 1152, r), "⑥ 宽高比 342/300 对 1024/1152 差 28%：不成立");

    ck(near(s2a_tensor_sq_ref(-0.5f), -0.25f) && near(s2a_tensor_sq_ref(0.2f), 0.04f), "⑦ 带符号平方：-0.5 → -0.25、0.2 → 0.04");
    ck(near(s2a_tensor_srgb_ref(0.04f), 0.04f / 12.92f) && fabsf(s2a_tensor_srgb_ref(0.5f) - 0.214041f) < 2e-6f && near(s2a_tensor_srgb_ref(-0.1f), -0.1f / 12.92f) && near(s2a_tensor_srgb_ref(1.0f), 1.0f),
       "⑦ sRGB 解码：0.04 走线性段、0.5 → 0.214041、负值走线性段、1 → 1");
    printf("%s t_tensor_rules：%d 处不符\n", bad ? "✗" : "✓", bad);
    return bad != 0;
}
