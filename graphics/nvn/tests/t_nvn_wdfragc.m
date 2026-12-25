// Direct widen: fragment shaders with frag_coord=true and scale_exact=false solely due to
//   OpImageWrite (+ non-2D/never_scaled reasons) must still receive S2A_WIDEN_DRAW_FRAGCOORD
//   so gl_FragCoord is scaled back to guest coordinates on widened / tall screens.
//   2026-12-14 title 01004A4010FEA000 on iPhone Duo (1920x1350, ky = 1.25):
//   FilterShaderResolveWithHalf.pso (58d326a226842403) reads gl_FragCoord * inv_res (1/720)
//   and has an image_write binding, so scale_exact=false blocked S2A_WIDEN_DRAW_FRAGCOORD.
//   With render_scale_y[0] = 1.0 instead of 1.25, rows [720, 900) sampled uv.y in [1.0, 1.25]
//   and clamped to row 719 (bottom 20% vertical smear).
#include "../gfx/nvn/nvn_mtl.m"

static unsigned failures, checks;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

int main(void) {
    @autoreleasepool {
        // 1. title 01004A4010FEA000 FilterShaderResolveWithHalf reasons -> allowed
        NSArray *r_imgw = @[
            @"unsupported_scaled_access:image_write",
            @"unsupported_scaled_access:image_write:binding=5",
            @"unsupported_scaled_access:resource_scale_unsupported:binding=5"
        ];
        VERIFY(wd_fragc_imgw_from_reasons(r_imgw) == 1, "1 image_write-only reasons -> wd_fragc_imgw=1");

        // 2. title 01004A4010FEA000 PBS material shader reasons (image_write + TextureCube) -> allowed
        NSArray *r_pbs = @[
            @"unsupported_scaled_access:image_write",
            @"unsupported_scaled_access:image_write:binding=14",
            @"unsupported_scaled_access:non_2d_or_unknown_image_type",
            @"unsupported_scaled_access:non_2d_resource:binding=11:type=TextureCube",
            @"unsupported_scaled_access:resource_scale_unsupported:binding=14"
        ];
        VERIFY(wd_fragc_imgw_from_reasons(r_pbs) == 1, "2 image_write + TextureCube reasons -> wd_fragc_imgw=1");

        // 3. Unproven integer fetch mixed with image_write -> rejected (must stay RealPx)
        NSArray *r_fetch = @[
            @"unsupported_scaled_access:image_write",
            @"unproven_fetch_or_size_helper"
        ];
        VERIFY(wd_fragc_imgw_from_reasons(r_fetch) == 0, "3 image_write + unproven_fetch -> wd_fragc_imgw=0");

        // 4. Fetch offset -> rejected
        NSArray *r_off = @[
            @"unsupported_scaled_access:image_write",
            @"image_fetch_offset"
        ];
        VERIFY(wd_fragc_imgw_from_reasons(r_off) == 0, "4 image_write + image_fetch_offset -> wd_fragc_imgw=0");

        // 5. Empty or non-image_write-only reasons -> rejected
        VERIFY(wd_fragc_imgw_from_reasons(@[]) == 0, "5 empty reasons -> wd_fragc_imgw=0");
        VERIFY(wd_fragc_imgw_from_reasons(@[@"unsupported_scaled_access:non_2d_or_unknown_image_type"]) == 0, "6 no image_write -> wd_fragc_imgw=0");

        // 6. wd_shader_fragc_ok gate
        NvShader *sh_ok = [NvShader new]; sh_ok->fragc = 1; sh_ok->exact = 0; sh_ok->wd_fragc_imgw = 1;
        NvShader *sh_bad = [NvShader new]; sh_bad->fragc = 1; sh_bad->exact = 0; sh_bad->wd_fragc_imgw = 0;
        NvShader *sh_exact = [NvShader new]; sh_exact->fragc = 1; sh_exact->exact = 1; sh_exact->wd_fragc_imgw = 0;
        VERIFY(wd_shader_fragc_ok(sh_ok) == 1, "7 fragc=1 exact=0 wd_fragc_imgw=1 -> allowed");
        VERIFY(wd_shader_fragc_ok(sh_bad) == 0, "8 fragc=1 exact=0 wd_fragc_imgw=0 -> blocked");
        VERIFY(wd_shader_fragc_ok(sh_exact) == 1, "9 fragc=1 exact=1 -> allowed");

        printf("%s t_nvn_wdfragc：%u 项，%u 项失败\n", failures ? "✗" : "✓", checks, failures);
        return failures != 0;
    }
}
