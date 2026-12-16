// SPDX-License-Identifier: Apache-2.0
// 以真实绑定、粘滞错误和段内引用代码核对录制决策。资源用固定地址，测试不提交 GPU 命令。
#include "bind_subject.inc"

static unsigned g_tests, g_errors;
#define EXPECT(name, cond) do { g_tests++; if (!(cond)) { fprintf(stderr, "RED %s\n", name); g_errors++; } } while (0)

void nvn_plat_log(int level, const char *category, const char *message) {
    (void)level; (void)category; (void)message;
}

int nvn_plat_flag(const char *name, int fallback) { (void)name; return fallback; }

static void reset_cmd(struct nvn_gpu_cmd_s *c, nvn_gpu_pipe p) {
    for (uint32_t i = 0; i < c->nrefs; i++) ref_drop(c->refs[i].obj, c->refs[i].type);
    free(c->refs);
    free(c->refseen);
    memset(c, 0, sizeof *c);
    c->pipe = p;
    c->desc_layout = p->layout;
}

int main(void) {
    const nvn_gpu_stage ST = NVN_GPU_SH_CS;
    static struct nvn_gpu_cmd_s c;
    static _Alignas(16) struct nvn_gpu_buf_s ubo;
    static _Alignas(16) struct nvn_gpu_view_s view;
    static struct nvn_gpu_tex_s tex = {.samples = 1, .target = NVN_TEXTURE_TARGET_2D};
    static struct nvn_gpu_pool_table_s pool;
    nvn_gpu_layout_ent entries[] = {{.cls = NVN_GPU_RES_TEX, .set = 0}, {.cls = NVN_GPU_RES_UBO, .set = 1}};
    nvn_gpu_layout_ent bad_entries[] = {{.cls = NVN_GPU_RES_IMAGE, .set = 0}, {.cls = NVN_GPU_RES_UBO, .set = 1}};
    int16_t dyn[] = {-1, 0};
    struct nvn_gpu_pipe_s a = {.layout = (VkPipelineLayout)(uintptr_t)1}, b = {.layout = (VkPipelineLayout)(uintptr_t)2};
    a.stage_nent[ST] = b.stage_nent[ST] = 2;
    a.stage_ents[ST] = entries;
    b.stage_ents[ST] = bad_entries;
    a.stage_dyn[ST] = dyn;
    view.tex = &tex;
    nvn_gpu_binding bindings[] = {
        {.ent = 0, .cls = NVN_GPU_RES_TEX, .u.view = &view},
        {.ent = 1, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = &ubo, .len = 16}},
    };

    reset_cmd(&c, &a);
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("first-bind", nvn_gpu_ok(c.sticky) && c.nbinds[ST] == 2 && c.nrefs == 2);
    const uint32_t hits = c.refseen_hits;
    g_test_bind_layout = g_test_bind_tex = g_test_bind_copies = 0;
    for (int i = 0; i < 32; i++) nvn_gpu_bind(&c, ST, bindings, 2);
    printf("repeat 32x2: layout=%u texture=%u copies=%u refseen=%u\n", g_test_bind_layout,
           g_test_bind_tex, g_test_bind_copies, c.refseen_hits - hits);
    EXPECT("repeat", g_test_bind_layout == 0 && g_test_bind_tex == 0 && g_test_bind_copies == 0 &&
           c.refseen_hits == hits && c.nrefs == 2);
    c.desc_dirty = 0;
    c.dyn_dirty = 0;
    const uint64_t dyn_before = g_dyn_fast;
    bindings[1].u.b.off = 256;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("dynamic-low", c.binds[ST][1].b.u.b.off == 256 && c.dyn_dirty && !c.desc_dirty &&
           g_dyn_fast == dyn_before + 1 && c.refseen_hits == hits && !g_test_bind_layout);

    c.desc_layout = VK_NULL_HANDLE;
    c.desc_dirty = 0;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("dirty-layout", c.desc_dirty == 0xf && !g_test_bind_layout);
    c.desc_layout = a.layout;
    c.desc_dirty = 0;
    nvn_gpu_bind(&c, ST, bindings, 1);
    EXPECT("shrink", c.nbinds[ST] == 1 && c.desc_dirty == 2 && !g_test_bind_layout);
    c.desc_dirty = 0;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("grow", c.nbinds[ST] == 2 && c.desc_dirty == 2 && g_test_bind_layout == 1);
    c.desc_dirty = 0;
    c.dyn_dirty = 0;
    bindings[1].u.b.off += UINT64_C(1) << 32;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("dynamic-high", c.desc_dirty == 2 && !c.dyn_dirty && g_test_bind_layout == 2 &&
           c.binds[ST][1].b.u.b.off == bindings[1].u.b.off);
    c.pipe = &b;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("pipeline", c.sticky.code == NVN_GPU_E_LAYOUT);

    reset_cmd(&c, &a);
    nvn_gpu_bind(&c, ST, bindings, 2);
    c.pool_active = 1;
    c.pool_binds[ST][0] = &pool;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("pool-conflict", c.sticky.code == NVN_GPU_E_LAYOUT);

    reset_cmd(&c, &a);
    nvn_gpu_bind(&c, ST, bindings, 2);
    nvn_gpu_view_release(&view);
    nvn_gpu_bind(&c, ST, bindings, 1);
    EXPECT("released", c.sticky.code == NVN_GPU_E_ARG);
    EXPECT("partial-failure", c.nbinds[ST] == 2);
    const uint32_t after_error = c.nrefs;
    nvn_gpu_bind(&c, ST, bindings + 1, 1);
    EXPECT("sticky", c.sticky.code == NVN_GPU_E_ARG && c.nrefs == after_error);
    view.released = 0;

    reset_cmd(&c, &a);
    g_ref_seen = 0;
    nvn_gpu_bind(&c, ST, bindings, 2);
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("no-refseen", !c.refseen && c.nrefs == 4 && view.refs == 2 && ubo.refs == 2);
    g_ref_seen = 1;
    reset_cmd(&c, &a);
    EXPECT("reset", view.refs == 0 && ubo.refs == 0 && !c.nbinds[ST]);
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("new-command", c.nrefs == 2 && view.refs == 1 && ubo.refs == 1);
    // 无关 release 不会把存活句柄误判失效，但必须完整重核一次。
    struct nvn_gpu_buf_s unrelated = {.refs = 1};
    nvn_gpu_buf_release(&unrelated, NULL, NULL);
    g_test_bind_layout = 0;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("unrelated-release", nvn_gpu_ok(c.sticky) && g_test_bind_layout == 2);
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("new-epoch-reuse", g_test_bind_layout == 2);
    reset_cmd(&c, &a);

    struct nvn_gpu_tex_s downsampled = {.samples = 1, .target = NVN_TEXTURE_TARGET_2D_MULTISAMPLE};
    struct nvn_gpu_view_s changed = {.tex = &downsampled};
    nvn_gpu_bind(&c, ST, bindings, 2);
    bindings[0].u.view = &changed;
    nvn_gpu_bind(&c, ST, bindings, 2);
    EXPECT("changed-msaa", c.sticky.code == NVN_GPU_E_UNSUPPORTED);
    reset_cmd(&c, &a);
    if (!g_errors) printf("✓ t_bind_single_pass：%u 检查全过\n", g_tests);
    return g_errors != 0;
}
