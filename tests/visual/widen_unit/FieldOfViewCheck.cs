// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// #2906　上屏铺满也可能裁掉原来的场景。把原视锥边缘的四个点投到新画布，直接量像素。
using System;
using System.Runtime.InteropServices;
using S2Arm.Gfx.Widen;

static class FieldOfViewCheck
{
    const float Native = 16f / 9f, F = 1.73205f;

    // 固定深度。原画幅的左右边点 x = ±Native/F，上下边点 y = ±1/F，齐次 w = 1。
    // 给定相机只改变宽高比，保持垂直视角。经过真实改写和视口映射后再测这四点。
    static (int left, int right, int top, int bottom) Edges(WidenSession session, float aspect)
    {
        float[] m = { F / aspect, 0, 0, 0, 0, F, 0, 0, 0, 0, -1.0002f, -0.20002f, 0, 0, -1, 0 };
        byte[] dst = new byte[64];
        if (session.Rewriter.Rewrite(MemoryMarshal.AsBytes(m.AsSpan()), 0, dst))
            MemoryMarshal.Cast<byte, float>(dst).CopyTo(m);

        float x = 0, y = 0, w = 1920, h = 1080;
        session.Frame.MapViewport(ViewportMode.Hor, ref x, ref w);
        session.Frame.MapViewportY(ViewportMode.Hor, ref y, ref h);
        float dx = m[0] * Native / F, dy = m[5] / F;
        static int Pixel(float value) => (int)MathF.Round(value);
        return (Pixel(x + (1 - dx) * w / 2), Pixel(x + (1 + dx) * w / 2),
                Pixel(y + (1 - dy) * h / 2), Pixel(y + (1 + dy) * h / 2));
    }

    public static void Run(Action<string, object, object> check)
    {
        // 1920×1080 居中。上下各加 86 行、左右各加 300 列、同画幅不动。
        foreach (var (width, height, left, top) in new[] { (1920, 1252, 0, 86), (2520, 1080, 300, 0), (1920, 1080, 0, 0) })
        {
            var s = new WidenSession(width, height, false, true, false);
            s.Texture(1, 1920, 1080, 1, WidenSession.UseRt);
            s.Targets(1, 0);
            string name = $"视野 {width}×{height}";
            var original = (left, left + 1920, top, top + 1080);
            check(name + " 通用改写，原图的左、右、上、下边界", original, Edges(s, Native));

            // 世界可以画进新增区域。已被判为原尺寸居中的 HUD 小窗只平移、不缩放。
            int x = 0, y = 0, w = 1920, h = 1080;
            s.Frame.MapScissor(ViewportMode.Hor, ref x, ref w);
            s.Frame.MapScissorY(ViewportMode.Hor, ref y, ref h);
            check(name + " 世界裁剪", (0, 0, width, height), (x, y, w, h));
            x = 30; y = 40; w = 180; h = 60;
            s.Frame.MapScissor(ViewportMode.CenterNative, ref x, ref w);
            s.Frame.MapScissorY(ViewportMode.CenterNative, ref y, ref h);
            check(name + " 原尺寸 HUD", (30 + left, 40 + top, 180, 60), (x, y, w, h));

            // 对照输入模拟已按目标比例算好、固定垂直视角的相机，不执行游戏补丁。
            // 高屏时旧画面的投影宽 = 1920×1252/1080，左右各超出约 153 像素。
            // 宽屏时同样的相机恰好保住原视野，不应重复扩展。
            check(name + " 已匹配画幅的相机，固定垂直视角", height == 1252 ? (-153, 2073, 0, 1252) : original,
                Edges(s, (float)width / height));
        }

        // #2905 只采方形散射表的全屏后处理也要覆盖加高的区域，不能只覆盖中间 900 行。
        var tall = new WidenSession(1920, 1252, false, true, false);
        tall.Texture(1, 1600, 900, 1, WidenSession.UseRt);
        tall.Texture(2, 256, 256, 1, WidenSession.UseRt);
        tall.Targets(1, 0);
        int[] shaders = { tall.Shader("", false), 0, 0, 0, 0, 0 };
        var lut = new WidenSession.Tex { Id = 2, W = 256, H = 256, Scale = 1 };
        var mode = tall.Draw(0, 1600, 900, 1, shaders, WidenSession.DrawColor, new[] { lut }, new float[4], out _);
        int y0 = 0, rows = 900;
        tall.Frame.MapScissorY(mode, ref y0, ref rows);
        check("高屏查找表后处理，1600×900 上下各加 72 行", (0, 1044), (y0, rows));
    }
}
