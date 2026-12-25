// Unit test for S2A_ANISO anisotropic filtering override in samp_desc (nvn_mtl.m).
#include "../gfx/nvn/nvn_mtl.m"

static unsigned failures, checks;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

int main(void) {
    @autoreleasepool {
        samp_par p; memset(&p, 0, sizeof p);
        p.minf = NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST; // 3 (Frostpunk default)
        p.magf = NVN_MAG_FILTER_LINEAR;                // 1
        p.ws = p.wt = p.wr = NVN_WRAP_MODE_REPEAT;
        p.lod_max = 1000.0f;
        p.aniso = 1.0f;

        // 1. Default (S2A_ANISO unset): preserves game's aniso=1 and nearest mip filter
        unsetenv("S2A_ANISO");
        s2a_aniso_reset_for_test();
        MTLSamplerDescriptor *d0 = samp_desc(p);
        VERIFY(d0.maxAnisotropy == 1 && d0.mipFilter == MTLSamplerMipFilterNearest,
               "1 S2A_ANISO unset -> aniso=%lu mip=%lu (expect 1, Nearest)",
               (unsigned long)d0.maxAnisotropy, (unsigned long)d0.mipFilter);

        // 2. S2A_ANISO=16 on mipmapped linear non-compare non-reduction sampler -> 16 + trilinear
        setenv("S2A_ANISO", "16", 1);
        s2a_aniso_reset_for_test();
        MTLSamplerDescriptor *d1 = samp_desc(p);
        VERIFY(d1.maxAnisotropy == 16 && d1.mipFilter == MTLSamplerMipFilterLinear,
               "2 S2A_ANISO=16 linear mipmapped -> aniso=%lu mip=%lu (expect 16, Linear)",
               (unsigned long)d1.maxAnisotropy, (unsigned long)d1.mipFilter);

        // 3. Non-mipmapped (minf=1) -> untouched
        samp_par p_nomip = p; p_nomip.minf = NVN_MIN_FILTER_LINEAR;
        MTLSamplerDescriptor *d2 = samp_desc(p_nomip);
        VERIFY(d2.maxAnisotropy == 1 && d2.mipFilter == MTLSamplerMipFilterNotMipmapped,
               "3 S2A_ANISO=16 non-mipmapped -> aniso=%lu (expect 1)", (unsigned long)d2.maxAnisotropy);

        // 4. Nearest mag/min -> untouched
        samp_par p_near = p; p_near.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST; p_near.magf = NVN_MAG_FILTER_NEAREST;
        MTLSamplerDescriptor *d3 = samp_desc(p_near);
        VERIFY(d3.maxAnisotropy == 1, "4 S2A_ANISO=16 nearest -> aniso=%lu (expect 1)", (unsigned long)d3.maxAnisotropy);

        // 5. Shadow compare sampler (cmp_mode=1) -> untouched
        samp_par p_cmp = p; p_cmp.cmp_mode = 1; p_cmp.cmp_func = 4;
        MTLSamplerDescriptor *d4 = samp_desc(p_cmp);
        VERIFY(d4.maxAnisotropy == 1, "5 S2A_ANISO=16 shadow compare -> aniso=%lu (expect 1)", (unsigned long)d4.maxAnisotropy);

        // 6. Reduction sampler (reduction=1) -> untouched
        samp_par p_red = p; p_red.reduction = 1;
        MTLSamplerDescriptor *d5 = samp_desc(p_red);
        VERIFY(d5.maxAnisotropy == 1, "6 S2A_ANISO=16 reduction -> aniso=%lu (expect 1)", (unsigned long)d5.maxAnisotropy);

        printf("%s t_nvn_aniso：%u 项，%u 项失败\n", failures ? "✗" : "✓", checks, failures);
        return failures != 0;
    }
}
