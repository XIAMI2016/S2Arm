// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 顶点存储拆分（graphics/nvn/replay/rp_draw.c vac_dispatch）的真后端夹具：真 nvn_gpu_shader_load / cpipe / bind / dispatch，lavapipe + 校验层（或真机）。
//   布局与回放建的计算版同形（android/native/gfx_plat/nvk_shader.c build_vac：客体存储缓冲 + 三项保留位，只在计算阶段可见），
//   vb_info / 工作组数 / 顺序索引用回放同一份 rp_vac.h 现填。期望值按输入手算：40 个顶点，客体缓冲第 2i 个 vec4 = (2i+1, -(2i+1), i, 1)，
//   第 2i+1 个与第 80 个起保持初值；位置输出 (0, 0, 0.5, 1)。三档：不带索引（顺序索引 0..39）、带索引（索引倒序、前面垫 2 个 u32，
//   geometry_counts.w = 2）、负对照（同样绑好、不派发 → 客体缓冲全是初值）。本机 macOS 没有 Vulkan 驱动：只在 lavapipe 容器 / 真机跑。
#include "nvn_backend.h"
#include "vk_device.h"
#include "nvn_plat_vk.h"
#include "rp_vac.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures, cases;
static uint64_t signal_value;
static nvn_gpu_err error;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "fixture failure line %d: %s (%s)\n", __LINE__, #x, error.why); exit(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int dflt) { if (!strcmp(name, "nvk_pipe_cache")) return 0; return dflt; }
void nvn_plat_log(int level, const char *cls, const char *text) { (void)level; fprintf(stderr, "[%s] %s\n", cls ? cls : "", text ? text : ""); }
static void done(void *u, const nvn_gpu_done *d) { (void)u; (void)d; }

static uint32_t *read_shader(const char *dir, const char *name, size_t *bytes) {
    char path[1024]; REQUIRE(snprintf(path, sizeof path, "%s/%s.spv", dir, name) < (int)sizeof path);
    FILE *f = fopen(path, "rb"); REQUIRE(f); REQUIRE(!fseek(f, 0, SEEK_END));
    long n = ftell(f); REQUIRE(n > 20 && !(n & 3)); rewind(f);
    uint32_t *words = malloc((size_t)n); REQUIRE(words);
    REQUIRE(fread(words, 1, (size_t)n, f) == (size_t)n); fclose(f); *bytes = (size_t)n; return words;
}

enum { COUNT = 40, GUEST_VEC4 = 96 };
#define INIT 0xCDCDCDCDu   // 客体缓冲初值（每个 32 位字）
static void run_case(nvn_gpu_pipe pipe, const char *name, int indexed, int dispatch) {
    cases++;
    static uint32_t init[GUEST_VEC4 * 4]; for (int i = 0; i < GUEST_VEC4 * 4; i++) init[i] = INIT;
    nvn_gpu_buf guest = NULL, info = NULL, out = NULL, ib = NULL; nvn_gpu_view ibv = NULL;
    GPU(nvn_gpu_buf_create(sizeof init, NVN_GPU_MEM_SHARED, init, &guest, &error));
    uint8_t vb[RP_VAC_INFO_BYTES];
    const uint32_t pad = indexed ? 2 : 0;
    rp_vac_info_fill(vb, COUNT, 1, 0, 0, rp_vac_primitives(4, COUNT), pad);
    GPU(nvn_gpu_buf_create(sizeof vb, NVN_GPU_MEM_SHARED, vb, &info, &error));
    GPU(nvn_gpu_buf_create(COUNT * 16, NVN_GPU_MEM_SHARED, NULL, &out, &error));
    uint32_t idx[COUNT + 2];
    if (indexed) { idx[0] = idx[1] = 0xFFFFFFFFu; for (uint32_t i = 0; i < COUNT; i++) idx[2 + i] = COUNT - 1 - i; }
    else rp_vac_seq_fill(idx, COUNT);
    GPU(nvn_gpu_buf_create((COUNT + pad) * 4, NVN_GPU_MEM_SHARED, idx, &ib, &error));
    GPU(nvn_gpu_view_create_buf(ib, 0, (COUNT + pad) * 4, NVN_FORMAT_R32UI, &ibv, &error));
    nvn_gpu_binding b[4]; memset(b, 0, sizeof b);
    b[0].ent = 0; b[0].cls = NVN_GPU_RES_SSBO; b[0].u.b.buf = guest; b[0].u.b.len = sizeof init;
    b[1].ent = 1; b[1].cls = NVN_GPU_RES_UBO; b[1].u.b.buf = info; b[1].u.b.len = RP_VAC_INFO_BYTES;
    b[2].ent = 2; b[2].cls = NVN_GPU_RES_SSBO; b[2].u.b.buf = out; b[2].u.b.len = COUNT * 16;
    b[3].ent = 3; b[3].cls = NVN_GPU_RES_TBUF; b[3].u.view = ibv;
    const uint32_t local[3] = {32, 1, 1}; uint32_t groups[3];
    REQUIRE(!rp_vac_groups(COUNT, 1, local, groups) && groups[0] == 2 && groups[1] == 1 && groups[2] == 1);
    nvn_gpu_cmd cmd = NULL; GPU(nvn_gpu_cmd_begin(NULL, &cmd, &error));
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_bind(cmd, NVN_GPU_SH_CS, b, 4);
    if (dispatch) nvn_gpu_dispatch(cmd, pipe, groups[0], groups[1], groups[2], NULL, 0);
    nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
    GPU(nvn_gpu_cmd_commit(cmd, ++signal_value, done, NULL, &error));
    GPU(nvn_gpu_fence_wait(signal_value, 5000000000ull, &error));
    const uint32_t *g = (const uint32_t *)nvn_gpu_buf_cpu(guest); const float *o = (const float *)nvn_gpu_buf_cpu(out);
    REQUIRE(g && o);
    unsigned bad = 0, first_bad = ~0u;
    for (uint32_t k = 0; k < GUEST_VEC4; k++) {
        uint32_t want[4] = {INIT, INIT, INIT, INIT};
        if (dispatch && !(k & 1) && k / 2 < COUNT) {
            const uint32_t i = k / 2; const float f = (float)(2 * i + 1), w[4] = {f, -f, (float)i, 1.0f};
            memcpy(want, w, sizeof want);
        }
        if (memcmp(&g[4 * k], want, sizeof want)) { bad++; if (first_bad == ~0u) first_bad = k; }
    }
    if (dispatch) for (uint32_t x = 0; x < COUNT; x++)
        if (o[4 * x] != 0.0f || o[4 * x + 1] != 0.0f || o[4 * x + 2] != 0.5f || o[4 * x + 3] != 1.0f) { bad++; break; }
    printf("vertex store split case=%s indexed=%d dispatch=%d bad_vec4=%u first_bad=%d\n", name, indexed, dispatch, bad, first_bad == ~0u ? -1 : (int)first_bad);
    failures += bad != 0;
    nvn_gpu_view_release(ibv);
    nvn_gpu_buf_release(guest, NULL, NULL); nvn_gpu_buf_release(info, NULL, NULL); nvn_gpu_buf_release(out, NULL, NULL); nvn_gpu_buf_release(ib, NULL, NULL);
}

// 原子：计数 = 顶点数 × 实例数（期望值就是这两个数相乘）。drop_group = 1：少派一组（漏计的负对照）
static unsigned run_atomic(nvn_gpu_pipe pipe, const char *name, uint32_t count, uint32_t instances, int drop_group) {
    cases++;
    uint32_t zero[64]; memset(zero, 0, sizeof zero); nvn_gpu_buf guest = NULL, info = NULL, out = NULL, ib = NULL; nvn_gpu_view ibv = NULL;
    GPU(nvn_gpu_buf_create(sizeof zero, NVN_GPU_MEM_SHARED, zero, &guest, &error));
    uint8_t vb[RP_VAC_INFO_BYTES]; rp_vac_info_fill(vb, count, instances, 0, 0, count, 0);
    GPU(nvn_gpu_buf_create(sizeof vb, NVN_GPU_MEM_SHARED, vb, &info, &error));
    GPU(nvn_gpu_buf_create((uint64_t)count * instances * 16, NVN_GPU_MEM_SHARED, NULL, &out, &error));
    uint32_t *idx = calloc(count, 4); REQUIRE(idx); rp_vac_seq_fill(idx, count);
    GPU(nvn_gpu_buf_create((uint64_t)count * 4, NVN_GPU_MEM_SHARED, idx, &ib, &error)); free(idx);
    GPU(nvn_gpu_view_create_buf(ib, 0, (uint64_t)count * 4, NVN_FORMAT_R32UI, &ibv, &error));
    nvn_gpu_binding b[4]; memset(b, 0, sizeof b);
    b[0].ent = 0; b[0].cls = NVN_GPU_RES_SSBO; b[0].u.b.buf = guest; b[0].u.b.len = sizeof zero;
    b[1].ent = 1; b[1].cls = NVN_GPU_RES_UBO; b[1].u.b.buf = info; b[1].u.b.len = RP_VAC_INFO_BYTES;
    b[2].ent = 2; b[2].cls = NVN_GPU_RES_SSBO; b[2].u.b.buf = out; b[2].u.b.len = (uint64_t)count * instances * 16;
    b[3].ent = 3; b[3].cls = NVN_GPU_RES_TBUF; b[3].u.view = ibv;
    const uint32_t local[3] = {32, 8, 1}; uint32_t g[3]; REQUIRE(!rp_vac_groups(count, instances, local, g));
    nvn_gpu_cmd cmd = NULL; GPU(nvn_gpu_cmd_begin(NULL, &cmd, &error));
    nvn_gpu_set_pipe(cmd, pipe); nvn_gpu_bind(cmd, NVN_GPU_SH_CS, b, 4);
    nvn_gpu_dispatch(cmd, pipe, drop_group ? g[0] - 1 : g[0], g[1], g[2], NULL, 0);
    nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
    GPU(nvn_gpu_cmd_commit(cmd, ++signal_value, done, NULL, &error)); GPU(nvn_gpu_fence_wait(signal_value, 5000000000ull, &error));
    const uint32_t *v = (const uint32_t *)nvn_gpu_buf_cpu(guest); REQUIRE(v); const uint32_t got = v[0], want = count * instances;
    printf("vertex store split atomic case=%s count=%u instances=%u got=%u want=%u\n", name, count, instances, got, want);
    nvn_gpu_view_release(ibv);
    nvn_gpu_buf_release(guest, NULL, NULL); nvn_gpu_buf_release(info, NULL, NULL); nvn_gpu_buf_release(out, NULL, NULL); nvn_gpu_buf_release(ib, NULL, NULL);
    return got == want ? 0 : got > want ? 1 : 2;
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    struct s2a_vk_device device; char why[256];
    REQUIRE(!s2a_vk_device_create(&device, why, sizeof why));
    printf("device: %s\n", device.properties.deviceName);
    nvn_gpu_open_desc desc = {0}; desc.host_device = &device; desc.app_label = "vertex-store-split-test";
    GPU(nvn_gpu_open(&desc, &error));
    // 与 build_vac 同形：客体存储缓冲在前，三项保留位在后（vb_info / vertex_output / 索引缓冲纹理），全部只在计算阶段可见
    nvn_gpu_layout_ent ent[4]; memset(ent, 0, sizeof ent);
    const struct { uint8_t set, cls, access; uint16_t binding; } r[4] = {
        {1, NVN_GPU_RES_SSBO, NVN_GPU_ACC_RW, 3}, {0, NVN_GPU_RES_UBO, NVN_GPU_ACC_R, 1}, {1, NVN_GPU_RES_SSBO, NVN_GPU_ACC_RW, 0}, {2, NVN_GPU_RES_TBUF, NVN_GPU_ACC_R, 0} };
    for (int i = 0; i < 4; i++) { ent[i].set = r[i].set; ent[i].cls = r[i].cls; ent[i].access = r[i].access; ent[i].binding = r[i].binding; ent[i].count = 1; ent[i].stages = 1u << NVN_GPU_SH_CS; ent[i].src_reg2 = UINT16_MAX; }
    nvn_gpu_layout layout = {0}; layout.ent = ent; layout.nent = 4;
    size_t bytes; uint32_t *words = read_shader(argv[1], "vertex_store_split", &bytes);
    nvn_gpu_shader_src src = {0}; src.stage = NVN_GPU_SH_CS; src.kind = NVN_GPU_BLOB_SPIRV; src.blob = words; src.bytes = bytes; src.entry = "main"; src.layout = &layout;
    nvn_gpu_shader sh = NULL; GPU(nvn_gpu_shader_load(&src, &sh, &error));
    nvn_gpu_stage_desc cs = {0}; cs.sh = sh; nvn_gpu_pipe pipe = NULL;
    GPU(nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &pipe, &error));
    run_case(pipe, "sequential", 0, 1);
    run_case(pipe, "indexed", 1, 1);
    run_case(pipe, "no_dispatch", 0, 0);
    nvn_gpu_shader_release(sh); free(words);
    for (int k = 0; k < 2; k++) {   // 0 带越界保护、1 去掉（负对照）
        size_t ab; uint32_t *aw = read_shader(argv[1], k ? "vertex_store_split_atomic_noguard" : "vertex_store_split_atomic", &ab);
        src.blob = aw; src.bytes = ab; src.key[0]++;
        nvn_gpu_shader ash = NULL; GPU(nvn_gpu_shader_load(&src, &ash, &error)); nvn_gpu_stage_desc as = {0}; as.sh = ash; nvn_gpu_pipe ap = NULL; GPU(nvn_gpu_cpipe_get(&as, NVN_GPU_PIPE_SYNC, &ap, &error));
        if (!k) {
            failures += run_atomic(ap, "points_40x3", 40, 3, 0) != 0; failures += run_atomic(ap, "exact_groups_64x8", 64, 8, 0) != 0; failures += run_atomic(ap, "one", 1, 1, 0) != 0;
            failures += run_atomic(ap, "neg_drop_group", 40, 3, 1) != 2;    // 负对照：少派一组必漏计
        } else failures += run_atomic(ap, "neg_noguard", 40, 3, 0) != 1;      // 负对照：没有越界保护必多计
        nvn_gpu_shader_release(ash); free(aw);
    }
    GPU(nvn_gpu_close(5000000000ull, &error)); REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("vertex store split cases=%u failures=%u\n", cases, failures);
    return failures ? 1 : 0;
}
