// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Geometry shared between the draw, readback and synthetic controls.
#ifndef S2A_NVN_PANEL_MATH_H
#define S2A_NVN_PANEL_MATH_H
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

// A full-screen reconstruction pass samples texel centers of the actual
// depth plane. Its logical scale can differ from the allocated height by
// a fraction of a pixel. Preserve sub-rectangles and intentionally inset views.
static inline int nvn_wide_depth_extent(float x, float y, float w, float h,
                                         unsigned dw, unsigned dh, unsigned cw, unsigned ch,
                                         const float rect[4]) {
    return x==0 && y==0 && dw && dh && w==dw && h==dh && cw==dw && ch>dh &&
           rect[0]==0 && rect[2]==cw && fabsf(rect[1])<=.501f &&
           fabsf(rect[3]-ch)<=1.001f && fabsf(2*rect[1]+rect[3]-ch)<.001f;
}

// A full logical read of a wider presentation image takes its center.
// Keep partial width reads on the original subregion conversion path.
static inline unsigned nvn_panel_read_inset(unsigned w, unsigned h, unsigned aw, unsigned ah,
                                             int x, int y, int width, int height) {
    if (!w || !h || aw<w || ah<h || aw>16384 || ah>8192 || (aw==w)==(ah==h) ||
        llabs((int64_t)w*9-(int64_t)h*16)>16 || x<0 || y<0 || width<=0 || height<=0 ||
        (uint64_t)x+width>w || (uint64_t)y+height>h) return 0;
    if (aw!=w && (x || y || width!=(int)w || height!=(int)h)) return 0;
    unsigned extra=aw!=w ? aw-w : ah-h;
    return extra&1 ? 0 : extra/2;
}

// The core receives the base texture size. Centering a full mip uses
// padding in that mip's pixels, including rounding of odd extents.
// Require evidence of the base-level offset and an actual level-sized pass.
static inline int nvn_wide_mip_center(unsigned level, unsigned base, unsigned storage,
                                     float origin, float width, float at, float span,
                                     float *mapped, int *clip, int src, int length) {
    if (!level || level>30 || !base || base>16384 || !storage || storage>16384 ||
        origin!=0 || width!=span || !(at>0 && at<=8192) || !mapped) return 0;
    unsigned view=base>>level;
    if (!view) view=1;
    if (view!=width || storage<view) return 0;
    unsigned twice=(unsigned)(at*2);
    if (twice!=at*2 || ((base+twice)>>level)!=storage) return 0;
    if (clip && (src<0 || length<=0 || (unsigned)src+(unsigned)length>view ||
                 (int64_t)*clip-src!=(int)(twice/2))) return 0;
    *mapped=.5f*(storage-view);
    if (clip) *clip=src+(int)((storage-view)/2);
    return 1;
}

#endif
