// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#ifndef S2A_SPIRV_FRAG_FETCH_H
#define S2A_SPIRV_FRAG_FETCH_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
// 诊断用分类：片元着色器里 (set, binding) 这张图是怎么读的、坐标从哪来。给反馈快照（读当前附件）判断能否改走帧缓冲读取
// （VK_EXT_shader_tile_image 只能读本像素）。只看数据流，不证明语义（Lod / 偏移操作数、视图重排都不管）。
// 返回 (种类 << 5) | 坐标来源位：种类 0 = 没找到 / 没读；1 = 只有 OpImageFetch；2 = 有过滤采样 / gather。
// 来源位（所有读取的坐标或起来）：1 = FragCoord；2 = 经过算术；4 = 常量缓冲 / 推常量 / 存储缓冲；8 = 顶点传来的属性；
//   16 = 其它（贴图读出的值、函数参数、未识别）。「只读本像素」= 种类 1 且来源恰为 1。
enum { S2A_FF_FRAG = 1, S2A_FF_ARITH = 2, S2A_FF_UNIFORM = 4, S2A_FF_ATTR = 8, S2A_FF_OTHERSRC = 16 };
static inline int s2a_spirv_frag_fetch(const uint32_t *w, size_t bytes, unsigned set, unsigned binding) {
    if (!w || bytes < 20 || bytes % 4 || w[0] != 0x07230203u || !w[3] || w[3] > (1u << 20)) return 0;
    size_t words = bytes / 4; uint32_t bound = w[3];
    uint8_t *deco = calloc(bound, 1), *taint = calloc(bound, 1), *img = calloc(bound, 1);
    if (!deco || !taint || !img) { free(deco); free(taint); free(img); return 0; }
    for (size_t i = 5; i < words;) {
        unsigned n = w[i] >> 16, op = w[i] & 65535;
        if (!n || n > words - i) goto bad;
        if (op == 71 && n >= 4 && w[i + 1] < bound) {   // OpDecorate
            if (w[i + 2] == 34) deco[w[i + 1]] |= w[i + 3] == set ? 1 : 4;
            if (w[i + 2] == 33) deco[w[i + 1]] |= w[i + 3] == binding ? 2 : 8;
            if (w[i + 2] == 11 && w[i + 3] == 15) deco[w[i + 1]] |= 16;   // BuiltIn FragCoord
        }
        if (op == 59 && n >= 4 && w[i + 2] < bound) {   // OpVariable：按存储类给源头
            uint32_t sc = w[i + 3];
            taint[w[i + 2]] = sc == 1 ? S2A_FF_ATTR : (sc == 0 || sc == 2 || sc == 9 || sc == 12) ? S2A_FF_UNIFORM : 0;
        }
        if ((op == 1 || op == 55 || op == 57) && n >= 3 && w[i + 2] < bound) taint[w[i + 2]] = S2A_FF_OTHERSRC;   // Undef / 参数 / 调用
        i += n;
    }
    for (uint32_t id = 0; id < bound; id++) {
        if ((deco[id] & 15) == 3) img[id] = 1;
        if (deco[id] & 16) taint[id] = S2A_FF_FRAG;
    }
    for (int pass = 0; pass < 16; pass++) {   // 只增不减，迭代到不动点
        int changed = 0;
        for (size_t i = 5; i < words; i += w[i] >> 16) {
            unsigned n = w[i] >> 16, op = w[i] & 65535;
            if (op == 62 && n >= 3 && w[i + 1] < bound && w[i + 2] < bound) {   // OpStore ptr val
                uint8_t t = taint[w[i + 1]] | taint[w[i + 2]];
                if (t != taint[w[i + 1]]) { taint[w[i + 1]] = t; changed = 1; }
                continue;
            }
            if (n < 3 || w[i + 2] >= bound) continue;
            uint32_t res = w[i + 2];
            int pure = 0, arith = 0, texread = 0;
            switch (op) {
            case 61: case 65: case 66: case 81: case 79: case 80: case 83: case 109: case 110: case 124: case 245:
                pure = 1; break;   // Load / AccessChain / InBounds / CompositeExtract / VectorShuffle / CompositeConstruct / CopyObject / FToU / FToS / Bitcast / Phi
            case 86: case 100: break;   // SampledImage / Image：图句柄传递
            default:
                if ((op >= 87 && op <= 97) || (op >= 305 && op <= 315)) texread = 1;   // 贴图读出的值当坐标 = 依赖读
                else if ((op >= 111 && op <= 205) || op == 12) arith = 1;
                break;
            }
            if (op == 61 || op == 65 || op == 66 || op == 83 || op == 86 || op == 100 || op == 245) {
                uint8_t im = 0;
                for (unsigned j = 3; j < n; j++) if (w[i + j] < bound && img[w[i + j]]) im = 1;
                if (im && !img[res]) { img[res] = 1; changed = 1; }
            }
            if (!pure && !arith && !texread) continue;
            uint8_t t = texread ? S2A_FF_OTHERSRC : 0;
            if (!texread) {
                for (unsigned j = op == 12 ? 5 : 3; j < n; j++) {
                    if (op == 79 && j >= 5) break;    // VectorShuffle 的分量选择是字面量
                    if (op == 81 && j >= 4) break;    // CompositeExtract 的下标是字面量
                    if (op == 245 && (j - 3) % 2) continue;   // Phi 的父块标签
                    if (w[i + j] < bound) t |= taint[w[i + j]];
                }
                if (arith && t) t |= S2A_FF_ARITH;
            }
            t |= taint[res];
            if (t != taint[res]) { taint[res] = t; changed = 1; }
        }
        if (!changed) break;
    }
    int kind = 0, src = 0;
    for (size_t i = 5; i < words; i += w[i] >> 16) {
        unsigned n = w[i] >> 16, op = w[i] & 65535;
        if (n < 5 || w[i + 3] >= bound || !img[w[i + 3]]) continue;
        int fetch = op == 95 || op == 313, sample = (op >= 87 && op <= 94) || op == 96 || op == 97 || (op >= 305 && op <= 315 && op != 313);
        if (!fetch && !sample) continue;
        if (sample) kind = 2; else if (!kind) kind = 1;
        src |= w[i + 4] < bound ? taint[w[i + 4]] : S2A_FF_OTHERSRC;
    }
    free(deco); free(taint); free(img); return kind << 5 | src;
bad:
    free(deco); free(taint); free(img); return 0;
}
#endif
