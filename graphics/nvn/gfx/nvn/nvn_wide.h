// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 宽画布规则（安卓直连，hle_nvn.c 用；纯函数，单测 graphics/nvn/tests/t_wide_canvas.c）。
// 宽屏激活（原生层屏幕宽 > 1920）时，把游戏恰为 1920 宽的 16:9 画布按屏幕宽放大：构建器宽度、窗口 / 显示层裁剪、视口、剪裁、
//   纹理间拷贝矩形。视频面（VIDEO_DECODE 或 R8 / RG8 格式）与行距固定的线性面存储按原宽；本帧写过整幅视频画面就是视频帧，视口 / 剪裁 / 拷贝不放大，
//   上屏裁剪回 1920x1080，由宿主按比例居中装屏。
// 宽屏没开（ww == 0：屏幕宽缺省 0 或 ≤ 1920）时每条规则都原样返回输入，也不记视频帧：默认行为零变化。
#pragma once
#include "nvn_tex.h"
#include "include/nvn.h"

static inline int nvn_wide_w(int screen_w) { return screen_w > 1920 ? screen_w : 0; }
static inline int nvn_wide_video_desc(const nvn_texdesc *d) {
    return d && ((d->flags & NVN_TEXTURE_FLAGS_VIDEO_DECODE) || d->format == NVN_FORMAT_R8 || d->format == NVN_FORMAT_RG8);
}
// 一张视频画面（亮度面或半尺寸色度面）：带解码标志，或 R8 / RG8 且是 16:9 整幅（高允许按 16 行宏块补齐，1920x1088）。
//   只看格式不够：字库、遮罩这类 R8 小图更新一次，那一帧的视口与上屏裁剪就全缩回 16:9，下一帧又放大，整屏闪一下（#3159）
static inline int nvn_wide_video_picture(const nvn_texdesc *d) {
    if (!nvn_wide_video_desc(d)) return 0;
    if (d->flags & NVN_TEXTURE_FLAGS_VIDEO_DECODE) return 1;
    const uint32_t rows = d->width * 9 / 16;
    return d->width >= 640 && d->height >= rows && d->height < rows + 16;
}
// 写纹理（解码 / 清零 / 拷贝）后本帧是不是视频帧：只在宽屏开时才记
static inline int nvn_wide_mark_video(int ww, int video_frame, const nvn_texdesc *d) { return video_frame || (ww && nvn_wide_video_picture(d)); }
// 视口 / 剪裁 / 裁剪 / 构建器宽：恰为 1920 且不是视频帧 → 屏幕宽
static inline int nvn_wide_width(int ww, int video_frame, int w) { return ww && !video_frame && w == 1920 ? ww : w; }
static inline float nvn_wide_width_f(int ww, int video_frame, float w) { return ww && !video_frame && w == 1920.0f ? (float)ww : w; }
// 纹理间拷贝：矩形恰为 1920 宽、纹理已按屏幕宽放大、不是视频帧 → 矩形放宽
static inline int nvn_wide_copy_width(int ww, int video_frame, int rect_w, const nvn_texdesc *tex) {
    return ww && !video_frame && tex && rect_w == 1920 && (int)tex->width == ww ? ww : rect_w;
}
// 线性贴图的行距由游戏给定、放得下 1920 却放不下放大后的一行：内存就是按 1920 排的，放大了这张图一行也读不出来（#3159 的 deswizzle_failed）
static inline int nvn_wide_fixed_pitch(int ww, const nvn_texdesc *d) {
    int bw, bh;
    if (!d->stride || !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return 0;
    const uint64_t bpb = (uint64_t)nvn_fmt_bpb(d->format, &bw, &bh);
    return bpb && d->stride < ((uint64_t)ww + (uint64_t)bw - 1) / (uint64_t)bw * bpb;
}
// 存储 / 查询宽：构建器被放大过的视频面、行距固定的线性面还原 1920
static inline int nvn_wide_store_width(int ww, const nvn_texdesc *d) {
    return ww && (int)d->width == ww && (nvn_wide_video_desc(d) || nvn_wide_fixed_pitch(ww, d)) ? 1920 : (int)d->width;
}
// 上屏裁剪：宽屏开且是视频帧 → 1920x1080 原比例
static inline void nvn_wide_present_crop(int ww, int video_frame, int crop[4]) {
    if (ww && video_frame) { crop[0] = 0; crop[1] = 0; crop[2] = 1920; crop[3] = 1080; }
}
