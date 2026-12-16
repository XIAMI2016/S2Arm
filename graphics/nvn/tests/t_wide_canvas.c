// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 宽画布规则（graphics/nvn/gfx/nvn/nvn_wide.h，hle_nvn.c 用）。期望手算：
//   ① 宽屏不开（屏幕宽 0 / 1080 / 1920）：每条规则原样返回输入；写 R8 / RG8 / 解码面不记视频帧；上屏裁剪原样不动
//   ② 宽屏开（2608）：1920 → 2608（视口 / 剪裁 / 裁剪 / 构建器宽 / 两侧都放大的拷贝矩形）；1280 等其他宽不动
//   ③ 宽屏开且本帧写过视频面：视口 / 剪裁 / 拷贝不放大，上屏裁剪 0,0 1920x1080；视频面存储宽 2608 → 1920，普通面 2608 不还原
//   ④ 视频面判定读描述自己的 flags / format（RGBA8 普通面不算；VIDEO_DECODE 标志或 R8 / RG8 算）
//   ⑤ R8 / RG8 小图更新不算视频帧，16:9 整幅才算；⑥ 游戏给定行距、放不下放大宽的线性面还原 1920
// 反证：上屏裁剪 / 视频帧标记改回只看视频面、不看宽屏开没开（原 PR 写法）→ ① 红
#include <stdio.h>
#include "nvn_wide.h"

static int n, bad;
#define CHECK(c, ...) do { n++; if (!(c)) { bad++; printf("没过 "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static nvn_texdesc desc(int format, int flags, int width) { nvn_texdesc d = {0}; d.format = format; d.flags = flags; d.width = (uint32_t)width; d.height = 1080; return d; }

int main(void) {
    const nvn_texdesc r8 = desc(NVN_FORMAT_R8, 0, 1920), rg8 = desc(NVN_FORMAT_RG8, 0, 1920), dec = desc(NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_VIDEO_DECODE, 1920),
                      rgba = desc(NVN_FORMAT_RGBA8, 0, 1920);
    const nvn_texdesc *vids[] = {&r8, &rg8, &dec};
    const int off_screens[] = {0, 1080, 1920};
    for (int i = 0; i < 3; i++) {   // ①
        const int ww = nvn_wide_w(off_screens[i]);
        CHECK(ww == 0, "① 屏幕宽 %d 判成宽屏开 %d", off_screens[i], ww);
        int vf = 0; for (int k = 0; k < 3; k++) vf = nvn_wide_mark_video(ww, vf, vids[k]);
        CHECK(vf == 0, "① 屏幕宽 %d 写视频面后记成视频帧", off_screens[i]);
        const int ws[] = {0, 1280, 1920, 2608};
        for (int k = 0; k < 4; k++) {
            CHECK(nvn_wide_width(ww, 0, ws[k]) == ws[k] && nvn_wide_width(ww, 1, ws[k]) == ws[k], "① 屏幕宽 %d 宽 %d 被改", off_screens[i], ws[k]);
            CHECK(nvn_wide_width_f(ww, 0, (float)ws[k]) == (float)ws[k], "① 屏幕宽 %d 视口宽 %d 被改", off_screens[i], ws[k]);
            CHECK(nvn_wide_copy_width(ww, 0, ws[k], &rgba) == ws[k], "① 屏幕宽 %d 拷贝宽 %d 被改", off_screens[i], ws[k]);
        }
        for (int k = 0; k < 3; k++) CHECK(nvn_wide_store_width(ww, vids[k]) == 1920, "① 视频面存储宽被改");
        for (int vfk = 0; vfk < 2; vfk++) {   // 视频帧标记即使为 1（不该出现）也不动上屏裁剪
            int crop[4] = {0, 0, 1280, 720}; nvn_wide_present_crop(ww, vfk, crop);
            CHECK(crop[0] == 0 && crop[1] == 0 && crop[2] == 1280 && crop[3] == 720, "① 屏幕宽 %d 视频帧=%d 上屏裁剪被改成 %dx%d", off_screens[i], vfk, crop[2], crop[3]);
        }
    }
    const int ww = nvn_wide_w(2608);   // ②
    CHECK(ww == 2608, "② 2608 屏判成 %d", ww);
    CHECK(nvn_wide_width(ww, 0, 1920) == 2608, "② 1920 没放到 2608");
    CHECK(nvn_wide_width(ww, 0, 1280) == 1280, "② 1280 被改");
    CHECK(nvn_wide_width_f(ww, 0, 1920.0f) == 2608.0f, "② 视口 1920 没放大");
    const nvn_texdesc big = desc(NVN_FORMAT_RGBA8, 0, 2608);
    CHECK(nvn_wide_copy_width(ww, 0, 1920, &big) == 2608, "② 放大面的 1920 拷贝矩形没放宽");
    CHECK(nvn_wide_copy_width(ww, 0, 1920, &rgba) == 1920, "② 没放大的 1920 面拷贝矩形被放宽");
    CHECK(nvn_wide_copy_width(ww, 0, 1920, NULL) == 1920, "② 没有纹理时拷贝矩形被改");
    int vf = nvn_wide_mark_video(ww, 0, &rgba);
    CHECK(vf == 0, "② 写普通 RGBA8 面记成视频帧");
    int crop[4] = {0, 0, 2608, 1080}; nvn_wide_present_crop(ww, vf, crop);
    CHECK(crop[2] == 2608, "② 非视频帧上屏裁剪被改 %d", crop[2]);
    for (int k = 0; k < 3; k++) {   // ③ ④
        vf = nvn_wide_mark_video(ww, 0, vids[k]);
        CHECK(vf == 1, "④ 视频面 %d 没记成视频帧", k);
        CHECK(nvn_wide_width(ww, vf, 1920) == 1920 && nvn_wide_width_f(ww, vf, 1920.0f) == 1920.0f, "③ 视频帧视口 / 剪裁被放大");
        CHECK(nvn_wide_copy_width(ww, vf, 1920, &big) == 1920, "③ 视频帧拷贝矩形被放宽");
        int c[4] = {0, 0, 2608, 1080}; nvn_wide_present_crop(ww, vf, c);
        CHECK(c[0] == 0 && c[1] == 0 && c[2] == 1920 && c[3] == 1080, "③ 视频帧上屏裁剪 %d,%d %dx%d，期望 0,0 1920x1080", c[0], c[1], c[2], c[3]);
        nvn_texdesc grown = *vids[k]; grown.width = 2608;
        CHECK(nvn_wide_store_width(ww, &grown) == 1920, "③ 放大过的视频面存储宽没还原 1920");
    }
    CHECK(nvn_wide_store_width(ww, &big) == 2608, "③ 普通放大面被还原成 1920");
    CHECK(nvn_wide_mark_video(ww, 1, &rgba) == 1, "③ 本帧已是视频帧，再写普通面被清掉");
    {   // ⑤ R8 / RG8 小图（字库、遮罩）更新不是视频帧；整幅视频面（含 1088 行补齐、半尺寸色度、720p）仍是
        static const struct { int fmt, w, h, want; } c[] = {
            {NVN_FORMAT_R8, 512, 256, 0}, {NVN_FORMAT_R8, 512, 32, 0}, {NVN_FORMAT_R8, 1024, 1024, 0}, {NVN_FORMAT_RG8, 256, 144, 0}, {NVN_FORMAT_R8, 1920, 64, 0},
            {NVN_FORMAT_R8, 1920, 1088, 1}, {NVN_FORMAT_R8, 1920, 1080, 1}, {NVN_FORMAT_RG8, 960, 544, 1}, {NVN_FORMAT_R8, 1280, 720, 1}};
        for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
            nvn_texdesc t = desc(c[i].fmt, 0, c[i].w); t.height = (uint32_t)c[i].h;
            CHECK(nvn_wide_mark_video(ww, 0, &t) == c[i].want, "⑤ 格式 %#x %dx%d 视频帧判定不是 %d", c[i].fmt, c[i].w, c[i].h, c[i].want);
        }
    }
    {   // ⑥ 线性面：游戏给的行距 7680 = 1920 x 4 放不下 2608 x 4 = 10432 → 还原；10432 放得下、没给行距、块线性 → 不还原
        nvn_texdesc t = desc(NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_LINEAR, 2608);
        CHECK(nvn_wide_store_width(ww, &t) == 2608, "⑥ 没给行距的线性面被还原");
        t.stride = 7680; CHECK(nvn_wide_store_width(ww, &t) == 1920, "⑥ 行距 7680 的线性面没还原 1920");
        t.stride = 10432; CHECK(nvn_wide_store_width(ww, &t) == 2608, "⑥ 行距放得下的线性面被还原");
        t.stride = 7680; t.flags = 0; CHECK(nvn_wide_store_width(ww, &t) == 2608, "⑥ 块线性面按行距被还原");
    }
    printf("%s t_wide_canvas：%d 项，%d 项没过\n", bad ? "✗" : "✓", n, bad);
    return bad != 0;
}
