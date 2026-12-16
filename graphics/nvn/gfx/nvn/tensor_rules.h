// 张量核超分网络顶替的规则（两端共用：苹果 nvn_tensor.inc、安卓回放层 rp_tensor.inc）。只有判断和算术，不碰图形接口；
//   放大本身分平台（苹果 MetalFX 空间放大，安卓 FSR1 EASU），平方 / sRGB 解码那一遍各自写核，公式以本文件的 s2a_tensor_sq_ref / s2a_tensor_srgb_ref 为准。
// 来由与逐条依据见 nvn_tensor.inc 文件头（11-05 识别与顶替、11-05 平方域、11-14 sRGB 域、11-05 有效区域、分屏两块区域）。
// 识别：nvn2.h 的 nvn2_hmma_count（> 0 = 网络的一层，不派发）、nvn2_hsq_count / nvn2_srgb_count（出口层的输出域），对游戏原始代码区数，两端同一份
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "nvn2.h"

// 一个计算程序的识别结果：hmma > 0 才是网络的一层
typedef struct { unsigned hmma, hsq, srgb; } s2a_tensor_class;
static inline s2a_tensor_class s2a_tensor_classify(const void *code, uint32_t ncode) {
    s2a_tensor_class k = {0, 0, 0};
    if (!code || !ncode) return k;
    k.hmma = nvn2_hmma_count(code, ncode);
    if (k.hmma) { k.hsq = nvn2_hsq_count(code, ncode); k.srgb = nvn2_srgb_count(code, ncode); }
    return k;
}

// 出口层的输出域：0 同域、1 带符号平方（HMUL2 R, R, |R| 条数 > 0）、2 sRGB 解码（HSETP2 R, 0.04045 条数 > 0 且不是平方域）
enum { S2A_TENSOR_DOM_SAME = 0, S2A_TENSOR_DOM_SQ = 1, S2A_TENSOR_DOM_SRGB = 2 };
static inline int s2a_tensor_domain(unsigned hsq, unsigned srgb) { return hsq ? S2A_TENSOR_DOM_SQ : srgb ? S2A_TENSOR_DOM_SRGB : S2A_TENSOR_DOM_SAME; }
// 换域核的逐分量公式（颜色分量；a 原样）：平方 x·|x|；sRGB 解码 x ≤ 0.04045 → x / 12.92，否则 ((max(x, 0.04045) + 0.055) / 1.055)^2.4（门限比较在前，负值走线性段）
static inline float s2a_tensor_sq_ref(float x) { return x * fabsf(x); }
static inline float s2a_tensor_srgb_ref(float x) { return x <= 0.04045f ? x / 12.92f : powf((fmaxf(x, 0.04045f) + 0.055f) / 1.055f, 2.4f); }

// 读的二维贴图能不能当低分辨率画面：输出 / 输入宽 1–4 倍、宽高比差 < 2%（宿主存储尺寸）。候选里取面积最大的一张（调用方比面积）
static inline int s2a_tensor_input_ok(uint32_t ow, uint32_t oh, uint32_t iw, uint32_t ih) {
    if (!ow || !oh || !iw || !ih) return 0;
    double ar = (double)ow / oh, s = (double)ow / iw, a = (double)iw / ih;
    return !(s < 1.0 - 1e-6 || s > 4.0 + 1e-6 || fabs(a - ar) / ar > 0.02);
}

enum { S2A_TENSOR_PUSH_SLOTS = 8 };   // 推常量槽数，同 nvn2_cmd.h NVN2_PUSH_SLOTS（本头不拖 nvn.h；用到两者的地方静态断言相等）
// 有效区域两族都要求出口层绑定恰好 1 张贴图 + 1 张图 + 1 个推常量槽：返回槽号，否则 -1（push_slot：唯一的推常量槽号；有两个以上传 99）
static inline int s2a_tensor_push_family(int ntex, int nimg, int push_slot) {
    return ntex == 1 && nimg == 1 && push_slot >= 0 && push_slot < S2A_TENSOR_PUSH_SLOTS ? push_slot : -1;
}

// 平方族的有效区域（nvn_tensor.inc「有效区域」）：p = 推常量槽的字节（至少 112 字节），c[1].xy（int）= 输出起点，c[6].xy（int）= 输出宽高，c[6].zw（float）= 输入上的步长。
//   go* = 输出图的游戏尺寸、ho* = 输出图的宿主存储尺寸、hi* = 输入图的宿主存储尺寸。
//   成立返回 1，r = {输入内容宽, 高, 输出起点 x, y, 输出宽, 高}（宿主存储尺寸）；参数不成立返回 0（调用方报红一次、照整张图做），dbg = {x0, y0, w, h} 供报红
static inline int s2a_tensor_rect(const uint8_t *p, uint32_t gow, uint32_t goh, uint32_t how, uint32_t hoh, uint32_t hiw, uint32_t hih, uint32_t r[6], float k[2], int32_t dbg[4]) {
    int32_t x0, y0, w, h; float kx, ky;
    memcpy(&x0, p + 16, 4); memcpy(&y0, p + 20, 4); memcpy(&w, p + 96, 4); memcpy(&h, p + 100, 4); memcpy(&kx, p + 104, 4); memcpy(&ky, p + 108, 4);
    if (dbg) { dbg[0] = x0; dbg[1] = y0; dbg[2] = w; dbg[3] = h; }
    if (k) { k[0] = kx; k[1] = ky; }
    double sx = (double)how / (gow ? gow : 1u), sy = (double)hoh / (goh ? goh : 1u);   // 游戏尺寸 → 宿主存储尺寸（满屏放宽 / 内部分辨率）
    long X0 = lround(x0 * sx), Y0 = lround(y0 * sy), W = lround(w * sx), H = lround(h * sy);
    double iw = (double)w * kx * hiw, ih = (double)h * ky * hih;
    if (x0 < 0 || y0 < 0 || W <= 0 || H <= 0 || X0 + W > (long)how || Y0 + H > (long)hoh || !isfinite(kx) || !isfinite(ky) || kx <= 0 || ky <= 0
        || iw < 0.5 || ih < 0.5 || iw > hiw + 0.5 || ih > hih + 0.5) return 0;
    long rw = lround(iw), rh = lround(ih);
    r[0] = (uint32_t)(rw > 1 ? rw : 1); r[1] = (uint32_t)(rh > 1 ? rh : 1); r[2] = (uint32_t)X0; r[3] = (uint32_t)Y0; r[4] = (uint32_t)W; r[5] = (uint32_t)H;
    if (r[0] > hiw) r[0] = hiw;
    if (r[1] > hih) r[1] = hih;
    return 1;
}

// 分屏族（不带平方）：c[0].xyzw（int）= 输入区域起点 x,y + 宽高减一，c[1].xyzw（int）= 输出区域起点 x,y + 宽高减一。
//   gi* / hi* = 输入图游戏 / 宿主尺寸，go* / ho* = 输出图游戏 / 宿主尺寸。两块都在图内、宽高比差 < 2%、放大 1–4 倍返回 1，
//   r = {输入内容宽, 高, 输出起点 x, y, 输出宽, 高, 输入起点 x, y}（宿主存储尺寸）；否则 0（照整张图）
static inline int s2a_tensor_rect_io(const uint8_t *p, uint32_t giw, uint32_t gih, uint32_t hiw, uint32_t hih, uint32_t gow, uint32_t goh, uint32_t how, uint32_t hoh, uint32_t r[8]) {
    int32_t in[4], out[4];
    memcpy(in, p, 16); memcpy(out, p + 16, 16);
    double ix = (double)hiw / (giw ? giw : 1u), iy = (double)hih / (gih ? gih : 1u);
    double ox = (double)how / (gow ? gow : 1u), oy = (double)hoh / (goh ? goh : 1u);
    long IX = lround(in[0] * ix), IY = lround(in[1] * iy), iw = lround((in[2] + 1.0) * ix), ih = lround((in[3] + 1.0) * iy);
    long X0 = lround(out[0] * ox), Y0 = lround(out[1] * oy), W = lround((out[2] + 1.0) * ox), H = lround((out[3] + 1.0) * oy);
    if (in[0] < 0 || in[1] < 0 || in[2] < 0 || in[3] < 0 || out[0] < 0 || out[1] < 0 || out[2] < 0 || out[3] < 0
        || iw <= 0 || ih <= 0 || IX + iw > (long)hiw || IY + ih > (long)hih || W <= 0 || H <= 0 || X0 + W > (long)how || Y0 + H > (long)hoh) return 0;
    double s = (double)W / iw, ai = (double)iw / ih, ao = (double)W / H;
    if (s < 1.0 - 1e-6 || s > 4.0 + 1e-6 || fabs(ai - ao) / ao > 0.02) return 0;
    r[0] = (uint32_t)iw; r[1] = (uint32_t)ih; r[2] = (uint32_t)X0; r[3] = (uint32_t)Y0; r[4] = (uint32_t)W; r[5] = (uint32_t)H; r[6] = (uint32_t)IX; r[7] = (uint32_t)IY;
    return 1;
}
