// 事实复用登记出包预编库程序的掩码（nvk_shader_fact_cache.h fact_cache_mask_lib）：直接喂手搭的 rp_prog，逐类核拒收。
//   期望（照函数头注释手算，不跑被测实现）：
//   * 图形库程序、只有组合表单项贴图（NVN_RB_TEX、count 1、src_reg < 32、没有第二来源）→ 收，掩码 = 各阶段该槽位；
//   * 常量缓冲等不读贴图事实的绑定不影响结论（收，不进掩码）；
//   * 组合表之外会读贴图事实的绑定——贴图缓冲 TBUF、用户常量缓冲句柄 TEXU / TBUFU、整池 TEXP / SAMPP、图像 / 图像缓冲类——一律不收（返回 0）；
//   * 组合表贴图是数组（count 2）、槽号 ≥ 32、带分离采样器第二来源 → 不收；
//   * 现编程序（lib_sourced 0）、计算程序 → 不收。
//   负对照在 nvk_shader_pool_test.py --lib-mask-mutants：逐类撤掉拒收，对应行必红。
#include "../native/gfx_plat/nvk_shader.c"

static int fails;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", what); fails++; } else printf("PASS: %s\n", what); } while (0)

nvn_gpu_rc nvn_gpu_shader_load(const nvn_gpu_shader_src *s, nvn_gpu_shader *o, nvn_gpu_err *e) { (void)s; (void)e; *o = (nvn_gpu_shader)(uintptr_t)1; return (nvn_gpu_rc){NVN_GPU_OK}; }
void nvn_gpu_shader_release(nvn_gpu_shader s) { (void)s; }
int nvn_plat_flag(const char *name, int dflt) { (void)name; return dflt; }
const char *nvn_plat_dir(int which) { (void)which; return NULL; }
void nvn_plat_safepoint(void) {}
void nvn_plat_log(int level, const char *cls, const char *text) { (void)level; (void)cls; (void)text; }
void nvn_gpu_caps_get(nvn_gpu_caps *out) { memset(out, 0, sizeof *out); }

static struct rp_prog g_pg;
// 片元阶段放一项：src_kind / cls / count / src_reg / src_reg2；前面固定放一项顶点阶段的组合表贴图（槽 5），证明掩码按阶段分开记
static int mask_one(unsigned kind, unsigned cls, unsigned count, unsigned reg, unsigned reg2, uint32_t mask[4]) {
    memset(&g_pg, 0, sizeof g_pg);
    g_pg.lib_sourced = 1;
    g_pg.nent[0] = 1; g_pg.ent[0][0] = (nvn_gpu_layout_ent){0};
    g_pg.ent[0][0].src_kind = NVN_RB_TEX; g_pg.ent[0][0].cls = NVN_GPU_RES_TEX_SAMP; g_pg.ent[0][0].count = 1; g_pg.ent[0][0].src_reg = 5; g_pg.ent[0][0].src_reg2 = UINT16_MAX;
    g_pg.nent[1] = 1; g_pg.ent[1][0] = (nvn_gpu_layout_ent){0};
    g_pg.ent[1][0].src_kind = (uint8_t)kind; g_pg.ent[1][0].cls = (uint8_t)cls; g_pg.ent[1][0].count = count; g_pg.ent[1][0].src_reg = (uint16_t)reg; g_pg.ent[1][0].src_reg2 = (uint16_t)reg2;
    return fact_cache_mask_lib(&g_pg, mask);
}

int main(void) {
    uint32_t m[4];
    CHECK(mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 1, 3, UINT16_MAX, m) == 1 && m[0] == 1u << 5 && m[1] == 1u << 3 && !m[2] && !m[3],
          "combined single texture: accepted, mask = vs slot 5 + fs slot 3");
    CHECK(mask_one(NVN_RB_CBUF, NVN_GPU_RES_UBO, 1, 2, UINT16_MAX, m) == 1 && m[0] == 1u << 5 && !m[1],
          "constant buffer: accepted, not in mask");
    static const struct { unsigned kind, cls; const char *what; } refuse[] = {
        {NVN_RB_TBUF,  NVN_GPU_RES_TBUF,     "texture buffer (TBUF) refused"},
        {NVN_RB_TEXU,  NVN_GPU_RES_TEX_SAMP, "user-cbuf texture handle (TEXU) refused"},
        {NVN_RB_TBUFU, NVN_GPU_RES_TBUF,     "user-cbuf texture buffer handle (TBUFU) refused"},
        {NVN_RB_TEXP,  NVN_GPU_RES_TEX,      "whole texture pool (TEXP) refused"},
        {NVN_RB_SAMPP, NVN_GPU_RES_SAMP,     "whole sampler pool (SAMPP) refused"},
        {NVN_RB_IMG,   NVN_GPU_RES_IMAGE,    "storage image refused"},
        {NVN_RB_IMG,   NVN_GPU_RES_IMAGE_TBUF, "storage image buffer refused"},
    };
    for (size_t i = 0; i < sizeof refuse / sizeof refuse[0]; i++) CHECK(mask_one(refuse[i].kind, refuse[i].cls, 1, 1, UINT16_MAX, m) == 0, refuse[i].what);
    CHECK(mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 2, 3, UINT16_MAX, m) == 0, "combined texture array refused");
    CHECK(mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 1, 32, UINT16_MAX, m) == 0, "combined slot >= 32 refused");
    CHECK(mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 1, 3, 7, m) == 0, "separate sampler second source refused");
    (void)mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 1, 3, UINT16_MAX, m); g_pg.lib_sourced = 0;
    CHECK(fact_cache_mask_lib(&g_pg, m) == 0, "live-compiled program refused");
    (void)mask_one(NVN_RB_TEX, NVN_GPU_RES_TEX_SAMP, 1, 3, UINT16_MAX, m); g_pg.is_compute = 1;
    CHECK(fact_cache_mask_lib(&g_pg, m) == 0, "compute program refused");
    printf("fact_mask_lib_test: %s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
