// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <assert.h>
#include <pthread.h>
#include "direct/installed_seed.h"
#include "direct/program_cache.h"
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdatomic.h>
#include <stdlib.h>

static unsigned alloc_index, fail_at;
#define calloc(n, s) (++alloc_index == fail_at ? NULL : calloc(n, s))
#define malloc(n) (++alloc_index == fail_at ? NULL : malloc(n))
#include "nvk_gfx_canon_io.h"
#include "direct/spirv_vs_link_pad.h"
#include "link.inc"
#include "nvn/nvn_vk_float_blend_nan.h"
#include "nvn/nvn_vk_late_depth_spv.h"
#undef malloc
#undef calloc
#include "direct/libpack_vk.h"
#include "direct/source_store.h"
#include "rp_shader.h"
#include "nvn_hmap.h"
#include "direct/compile_request.h"
#include "nvn/nvn_vk_driver_cache.h"
#include "s2a_sha256.h"

static int stop_on_cleanup;
static int shader_stopped(void) {
    return stop_on_cleanup;
}
#define s2a_libpack_get_base_spirv(lp, ...) ((void)(lp), S2A_LIBPACK_MISS)
#define s2a_libpack_close(lp) ((void)0)
static struct nvk_driver_cache_status receipt;

static int cache_status(struct nvk_driver_cache_status *out, int measure) {
    (void)measure;
    *out = receipt;
    return 1;
}
#define nvn_gpu_vk_pipe_cache_status cache_status
static uint32_t nvk_lp_dynset_limit(void) { return 8; }   // 动态 UBO 拆组缺省开（#3149）：收据域带上它
static int stage_sets, dynrender;
static int nvk_gpl_stage_sets_on(void) { return stage_sets; }
static int nvk_gpl_dynrender_on(void) { return dynrender; }
#include "marker.inc"

int s2a_direct_provider_compile_context(struct s2a_direct_compile_context *out) {
    *out = (struct s2a_direct_compile_context){
        .direct_abi = 1,
        .profile_hash = "test-profile",
        .translator_closure = "test-closure",
    };
    return 0;
}
static int test_dcc = 1;
#define nvn_plat_flag(k, d) (d)
static char summary[1600];
static unsigned wall_warnings, errors;
static void log_plan(const char *text) {
    if (strstr(text, "late_time_limit_s=60")) ++wall_warnings;
    if (strstr(text, "libpack_gfx_canon warm candidates=")) {
        snprintf(summary, sizeof summary, "%s", text);
    }
}
enum { NVN_PLAT_LOG_INFO, NVN_PLAT_LOG_WARN, NVN_PLAT_LOG_RED };
#define nvn_plat_log(level, cls, text)                                                                            \
    do {                                                                                                          \
        errors += (level) == NVN_PLAT_LOG_RED;                                                                    \
        log_plan(text);                                                                                           \
    } while (0)
#define shader_enter() 0
#define shader_leave() ((void)0)
#define depth_clip_cap() test_dcc
#define nvn_gpu_vk_gfx_warm_supported() 1
#define nvn_gpu_vk_pipe_cache_flush(ns) ((void)0)
static uint64_t clock_ns = 1;
#define now_ns() clock_ns
#define S2A_LIBPACK_ROOT_OPEN 1
#define s2a_libpack_counts(lp, r, s, n) ((void)(lp), *(r) = *(s) = *(n) = 0)
#define s2a_libpack_open_root(lp, root, dir, cap, why, whycap) ((void)(dir), 1)
static int calls, reply;
static uint64_t build_ns;
static nvn_gpu_pipe_desc submitted;
static struct fd_program input;
static unsigned variant_fail;
static nvn_gpu_rc combined(int canon) {
    const int blend = 1;
    struct { const char *entry; } shader = {"main"}, *sh = &shader;
    struct { const uint32_t *source; size_t words; uint32_t spec_id; } state = {
        (const uint32_t *)input.stage[1].spirv, input.stage[1].spirv_bytes / 4, 0
    }, *guard = &state;
    struct nvk_nan_spv first = {0};
    alloc_index = fail_at = 0;
    assert(nvk_nan_rewrite(guard->source, guard->words, sh->entry, &first) > 0 && first.slots);
    guard->spec_id = first.spec_id;
    free(first.words);
    // Only the second rewrite fails. The first module has already been prepared.
    alloc_index = 0;
    fail_at = variant_fail;
    nvn_gpu_rc r = {0};
#define fail(err, code, ...) ((nvn_gpu_rc){code})
#include "variant.inc"
#undef fail
    free(nan.words);
    free(words);
    assert(alloc_index >= fail_at);
    fail_at = 0;
    return r;
}

#include "slots.inc"
static int test_variant;
static nvn_gpu_rc fake_warm(const nvn_gpu_pipe_desc *d, int guard) {
    (void)guard;
    if (test_variant && d->late_depth) {
        assert(float_blend_nan_slots(d) == 1);
        nvn_gpu_rc r = combined(1);
        assert(r.code == (variant_fail ? NVN_GPU_E_OOM : NVN_GPU_OK));
        return r;
    }
    if (d->late_depth) clock_ns += build_ns;
    submitted = *d;
    calls++;
    return (nvn_gpu_rc){d->late_depth ? reply : 0};
}
#define nvn_gpu_vk_gfx_warm_pipeline(d, g, e) fake_warm(d, g)
// Keep canon_compile and the job/receipt paths intact. Inject failures only
// at library synthesis, shader construction and the driver boundary.
static _Atomic int g_libpack_c0_reads, g_fu_reflection;
struct lp_build_options {
    nvn_gpu_pipe_desc *canon;
    int c0_bound, fu_reflection, canon_unproven, canon_oom;
};
struct entry {
    struct rp_prog prog;
    int failed, outputs_unknown;
};
enum shader_case {
    VALID,
    MISSING,
    REJECTED,
    NO_ENTRY,
    LOAD_FAILED,
    UNKNOWN_OUTPUTS,
    DEPTH_OOM,
    DEPTH_UNSUPPORTED,
    REFLECTION,
    INTERFACE,
    LINK
};
static enum shader_case shader_case;
#define nvn_gpu_pipe_warm_scope(on) ((void)0)
#define entry_free(e) free(e)
static unsigned attempts;
static int program(int remap, char *why) {
    ++attempts;
    if ((shader_case == DEPTH_OOM || shader_case == DEPTH_UNSUPPORTED) && remap) {
        strcpy(why, shader_case == DEPTH_OOM ? "vsdepth_nomem" : "vsdepth_program_shape");
        return S2A_LIBPACK_REJECT;
    }
    return shader_case == MISSING    ? S2A_LIBPACK_MISS
           : shader_case == REJECTED ? S2A_LIBPACK_REJECT
                                     : S2A_LIBPACK_HIT;
}
#define s2a_libpack_program_v1(lp, key, mask, gfx, abi, pr, tr, bytes, size, why, n) program((gfx)->zremap, why)
static uint32_t (*nvn_vk_max_vertex_output_components)(void);
static void release_stages(struct fd_program *fp) {
    free(fp->stage[0].spirv);
    free(fp->stage[1].spirv);
}
static struct entry *build_link(struct entry *e, struct lp_build_options *opt) {
    struct fd_program fp = input;
    for (int i = 0; i < 2; ++i) {
        fp.stage[i].spirv = malloc(input.stage[i].spirv_bytes);
        assert(fp.stage[i].spirv);
        memcpy(fp.stage[i].spirv, input.stage[i].spirv, input.stage[i].spirv_bytes);
    }
    const int nst = 2, lib = 1, stages = 3;
    alloc_index = 0;
#define nvn_vk_program_free release_stages
#include "build.inc"
#undef nvn_vk_program_free
    if (!fail_at) assert(link_ok && link_padded);
    release_stages(&fp);
    return e;
}

static struct entry *build_graphics(const uint8_t *bytes, size_t size, const struct s2a_source_entry_view *views,
                                    uint32_t stages, const uint8_t *id, int route, struct lp_build_options *opt) {
    (void)bytes;
    (void)size;
    (void)views;
    (void)stages;
    (void)id;
    (void)route;
    if (shader_case == NO_ENTRY) return NULL;
    struct entry *e = calloc(1, sizeof *e);
    assert(e);
    if (shader_case == LINK) return build_link(e, opt);
    opt->canon_unproven = shader_case == INTERFACE;
    e->failed = shader_case == LOAD_FAILED;
    e->outputs_unknown = shader_case == UNKNOWN_OUTPUTS;
    e->prog.layer_out = shader_case == REFLECTION;
    e->prog.color_out_mask = 15;
    *opt->canon = (nvn_gpu_pipe_desc){.samples = 1, .cfmt = {NVN_FORMAT_RGBA8},
                                     .color.logic_op = NVN_LOGIC_OP_COPY};
    return e;
}
#include "nvk_gfx_canon_warm.inc"

static void put(const char *name, const char *data) {
    FILE *f = fopen(name, "w");
    assert(f && fputs(data, f) >= 0 && !fclose(f));
}

// Hand-encode two stage names and the format fields of a portable 432-byte key.
static void row(char text[868], unsigned vs, unsigned depth, int blend) {
    unsigned char b[432] = {0};
    snprintf((char *)b, 24, "%016x_b", vs);
    snprintf((char *)b + 24, 24, "%016x_b", 3);
    b[49] = 1;
    b[104] = blend ? 115 : 70;
    if (blend) {
        b[148] = 1;
        const uint64_t bits = (uint64_t)NVN_BLEND_FUNC_SRC_ALPHA << 3 |
                              (uint64_t)NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA << 10 |
                              (uint64_t)NVN_BLEND_FUNC_ONE << 17 | (uint64_t)NVN_BLEND_FUNC_ZERO << 24 |
                              (uint64_t)NVN_BLEND_EQUATION_ADD << 31 | (uint64_t)NVN_BLEND_EQUATION_ADD << 34;
        for (unsigned i = 0; i < 8; ++i) b[160 + i] = (uint8_t)(bits >> (8 * i));
    }
    b[136] = depth;
    b[152] = 15;
    strcpy(text, "R\t");
    for (unsigned i = 0; i < sizeof b; ++i) snprintf(text + 2 + 2 * i, 3, "%02x", b[i]);
    strcat(text, "\n");
}

static struct nvk_gfx_warm_plan *begin(int count) {
    struct nvk_gfx_warm_plan *p = NULL;
    int n = nvk_gfx_warm_begin(&p, NULL, NULL);
    assert(n == count && "late-only stage pairs must enter the installed plan");
    return p;
}

static void *overlap(void *plan) {
    struct nvk_gfx_warm_plan *p = plan;
    assert(canon_late_admit(p));
    clock_ns += 100;
    canon_late_leave(&p->late, 0);
    return NULL;
}

static void test_overlap(void) {
    struct nvk_gfx_warm_plan plan = {0};
    pthread_t worker;
    assert(canon_late_admit(&plan));
    clock_ns += 10;
    assert(!pthread_create(&worker, NULL, overlap, &plan));
    assert(!pthread_join(worker, NULL));
    clock_ns += 10;
    canon_late_leave(&plan.late, 0);
    assert(plan.late.wall_ns == 120 && !plan.late.active);
    clock_ns += 1000;
    assert(canon_late_admit(&plan));
    clock_ns += 5;
    canon_late_leave(&plan.late, 0);
    assert(plan.late.wall_ns == 125);
}

int main(int argc, char **argv) {
    test_overlap();
    assert(argc == 2);
    assert(!setenv("S2A_DIRECT_CACHE_DIR", argv[1], 1));
    assert(!chdir(argv[1]));
    for (int i = 0; i < 2; ++i) {
        FILE *f = fopen(i ? "f.spv" : "v.spv", "rb");
        assert(f && !fseek(f, 0, SEEK_END));
        struct fd_stage *s = &input.stage[i];
        s->spirv_bytes = ftell(f);
        s->spirv = malloc(s->spirv_bytes);
        rewind(f);
        assert(s->spirv && fread(s->spirv, 1, s->spirv_bytes, f) == s->spirv_bytes && !fclose(f));
    }
    const char *name = "sha256-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    assert(!mkdir("objects", 0700) && !mkdir("objects/ab", 0700));
    assert(!mkdir("revisions", 0700) && !chdir("revisions"));
    assert(!mkdir(name, 0700) && !chdir(name));
    char root[PATH_MAX];
    assert(getcwd(root, sizeof root) && !setenv("S2A_SHADER_REVISION_ROOT", root, 1));
    assert(!mkdir("shaders", 0700) && !mkdir("shaders/direct", 0700) && !chdir("shaders/direct"));
    receipt = (struct nvk_driver_cache_status){
        .epoch = 7, .created = 2, .live_bytes = 4096, .persistent = 1, .saved_bytes = 4096, .saved_digest = {1}};
    char a[868], b[868], no_depth[868], data[5000];
    row(a, 1, 252, 0);
    row(b, 2, 250, 0);
    row(no_depth, 4, 0, 0);
    snprintf(data, sizeof data, "S\tstage\nC\tcompute\nM\tmetal\n%s", a);
    put("pso_manifest.tsv", data);
    struct nvk_gfx_warm_plan *p = begin(1);
    assert(p->recipe_count == 1 && !p->late.count);
    uint8_t base[32] = {0}, expected[32] = {0};
    char dir[512] = {0};
    lp_warm_marker(dir, expected, root, "libpack-gfx-canon", "nvk-libpack-gfx-canon-v5", &receipt, &p->pc);
    memcpy(base, p->mark, 32);
    assert(!memcmp(base, expected, 32));
    // 同一份种子在传统 / 动态渲染与单集 / 阶段独立集四种组合间不能共用预热收据。
    uint8_t marks[4][32];
    for (int mode = 0; mode < 4; ++mode) {
        stage_sets = mode & 1;
        dynrender = mode >> 1;
        lp_warm_marker(dir, marks[mode], root, "libpack-gfx-canon", "nvk-libpack-gfx-canon-v5", &receipt, &p->pc);
        for (int j = 0; j < mode; ++j) assert(memcmp(marks[j], marks[mode], 32));
    }
    stage_sets = dynrender = 0;
    assert(!memcmp(base, marks[0], 32));
    puts("PASS separate warm receipts for dynamic rendering and stage sets");
    nvk_gfx_warm_build(p, 0);
    nvk_gfx_warm_finished(p);
    assert(p->complete && calls == 1 && !strstr(summary, "late_"));
    nvk_gfx_warm_end(p);
    snprintf(data, sizeof data, "%s%s%s%s", b, no_depth, a, b);
    const char *object = "../../../../objects/ab/ab00000000000000000000000000000000000000000000000000000000000000";
    // A published leaf may still point at a missing object. Even a valid
    // base-only receipt must not hide a broken installation.
    receipt.committed = 2;
    assert(lp_warm_mark_store(dir, base, receipt.epoch, 2) == 1);
    receipt.committed = 0;
    receipt.loaded_bytes = receipt.saved_bytes;
    assert(!begin(0));
    assert(!symlink(object, "pso_late.tsv"));
    errors = calls = 0;
    assert(nvk_gfx_warm_begin(&p, NULL, NULL) == 1 && "missing object must bypass the base receipt");
    nvk_gfx_warm_build(p, 0);
    nvk_gfx_warm_finished(p);
    assert(errors == 1 && calls == 1 && !p->complete && !p->mark_dir[0]);
    nvk_gfx_warm_end(p);
    receipt.loaded_bytes = 0;
    assert(!unlink("pso_late.tsv"));
    puts("PASS missing object invalidates base-only receipt and still warms base");

    put(object, data);
    assert(!symlink(object, "pso_late.tsv"));
    p = begin(2);
    assert(p->late.count == 2 && p->late.no_depth == 1 && p->recipe_count == 1);
    assert(memcmp(base, p->mark, 32));
    calls = 0;
    for (int i = 0; i < 2; ++i) {
        assert(p->pairs[i].key[0][7] == i + 1);
        nvk_gfx_warm_build(p, i);
        assert(submitted.late_depth && submitted.ds.dt && !submitted.ds.dw && !submitted.ds.st);
        assert(submitted.dfmt == (i ? NVN_FORMAT_DEPTH16 : NVN_FORMAT_DEPTH32F));
    }
    nvk_gfx_warm_finished(p);
    assert(p->complete && p->late.compiled == 2 && strstr(summary, "late_no_depth=1"));
    receipt.committed = 1;
    nvk_gfx_warm_persist(p);
    assert(p->mark_dir[0]);
    receipt.committed = 2;
    nvk_gfx_warm_persist(p);
    assert(!p->mark_dir[0] && g_lp_warm_mark.generation == 2);
    nvk_gfx_warm_end(p);
    receipt.committed = 0;
    receipt.loaded_bytes = receipt.saved_bytes;
    assert(!begin(0)); // persisted cache, same revision and same tables
    receipt.saved_digest[0] ^= 2;
    nvk_gfx_warm_end(begin(2));
    receipt.saved_digest[0] ^= 2;
    receipt.partial = 1;
    nvk_gfx_warm_end(begin(2));
    receipt.partial = 0;
    assert(!unlink("pso_late.tsv"));
    data[2 + 2 * 136] = 'f';
    data[3 + 2 * 136] = 'c'; // same size, Depth16 -> Depth32
    put("pso_late.tsv", data);
    p = begin(2);
    nvk_gfx_warm_end(p);
    receipt.loaded_bytes = 0;
    assert(!unlink("pso_late.tsv"));
    p = begin(1);
    assert(!memcmp(base, p->mark, 32) && !p->late.count);
    nvk_gfx_warm_end(p);
    puts("PASS overlapping admissions, absent, mixed manifest, independent pairs, dedup, depthless skip, receipt "
         "hit/change/removal");

    assert(!symlink("pso_manifest.tsv", "pso_late.tsv"));
    errors = 0;
    p = begin(1);
    assert(errors == 1 && !p->late.count);
    nvk_gfx_warm_end(p);
    assert(!unlink("pso_late.tsv"));
    put("pso_late.tsv", no_depth);
    errors = calls = 0;
    p = begin(1);
    assert(!errors && !p->late.count && p->late.no_depth == 1 && memcmp(p->mark, base, 32));
    nvk_gfx_warm_build(p, 0);
    nvk_gfx_warm_finished(p);
    assert(p->complete && calls == 1 && strstr(summary, "late_no_depth=1"));
    receipt.committed = 2;
    nvk_gfx_warm_persist(p);
    assert(!p->mark_dir[0]);
    nvk_gfx_warm_end(p);
    receipt.committed = 0;
    receipt.loaded_bytes = receipt.saved_bytes;
    assert(!begin(0));
    receipt.loaded_bytes = 0;
    puts("PASS depthless-only table skipped with independent receipt and reuse");

    char reserved[868];
    memcpy(reserved, a, sizeof reserved);
    reserved[2 + 2 * 61] = '1';
    for (int i = 0; i < 5; ++i) {
        const char *bad[] = {"R\tbroken\n", "S\tstage\n", "", "R", reserved};
        snprintf(data, sizeof data, "%s%s%s", a, b, bad[i]);
        put("pso_late.tsv", i == 2 ? "" : data);
        errors = calls = 0;
        p = begin(1);
        assert(errors == 1 && !p->late.count && !p->pairs[0].late_first);
        nvk_gfx_warm_build(p, 0);
        nvk_gfx_warm_finished(p);
        assert(!p->complete && calls == 1 && !submitted.late_depth);
        nvk_gfx_warm_end(p);
    }
    assert(!unlink("pso_manifest.tsv"));
    put("pso_late.tsv", b);
    p = begin(1);
    assert(p->late.count == 1);
    nvk_gfx_warm_end(p);
    puts("PASS invalid companion rolls back links and pairs, base still runs, standalone companion");

    const char *primary[] = {"pso_manifest.tsv", "shader_pairs.tsv"};
    const char *contents[] = {a, "0000000000000001\t0000000000000003\n"};
    assert(!unlink(object));
    for (int i = 0; i < 2; ++i) {
        assert(!symlink(object, primary[i]));
        receipt.saved_digest[0]++;
        p = begin(1);
        nvk_gfx_warm_build(p, 0);
        nvk_gfx_warm_finished(p);
        receipt.committed = 2;
        nvk_gfx_warm_persist(p);
        assert(p->source_errors == 1 && p->late.compiled == 1 && !p->complete && !p->requested);
        nvk_gfx_warm_end(p);

        // Repair the object under the same revision. Both pairs must run before a cache hit.
        put(object, contents[i]);
        receipt.committed = 0;
        receipt.loaded_bytes = receipt.saved_bytes;
        p = begin(2);
        assert(!p->source_errors && p->pairs[0].key[0][7] == 1 && p->pairs[1].key[0][7] == 2);
        nvk_gfx_warm_build(p, 0);
        nvk_gfx_warm_build(p, 1);
        nvk_gfx_warm_finished(p);
        assert(p->complete && p->results[CANON_COMPILED] == 2);
        receipt.committed = 2;
        nvk_gfx_warm_persist(p);
        nvk_gfx_warm_end(p);
        receipt.committed = 0;
        assert(!begin(0));

        assert(!unlink(object));
        assert(nvk_gfx_warm_begin(&p, NULL, NULL) == 1 && "lost primary must bypass the combined receipt");
        assert(p->source_errors == 1 && !p->mark_dir[0]);
        nvk_gfx_warm_end(p);
        assert(!unlink(primary[i]));
        receipt.loaded_bytes = 0;
    }
    receipt.saved_digest[0]++;
    p = begin(1);
    nvk_gfx_warm_build(p, 0);
    nvk_gfx_warm_finished(p);
    assert(!p->source_errors && p->complete);
    receipt.committed = 2;
    nvk_gfx_warm_persist(p);
    nvk_gfx_warm_end(p);
    receipt.committed = 0;
    receipt.loaded_bytes = receipt.saved_bytes;
    assert(!begin(0));
    receipt.loaded_bytes = 0;
    assert(!unlink("pso_late.tsv"));
    for (int i = 0; i < 2; ++i) {
        assert(!symlink(object, primary[i]));
        put(primary[1 - i], contents[1 - i]);
        p = begin(1);
        assert(!p->source_errors && !memcmp(p->mark, base, 32) && "preserve base-only reads");
        nvk_gfx_warm_end(p);
        assert(!unlink(primary[0]) && !unlink(primary[1]));
    }
    puts("PASS lost primary blocks receipt reuse and publication, repair warms both, absent and legacy reuse");

    put("pso_manifest.tsv", a);
    put("pso_late.tsv", a);
    enum { NORMAL, TIME, LAST_TIME, CACHE, PARTIAL, STOP, FAILED, UNSUPPORTED, PENDING, OLD_LIMIT };
    for (int mode = NORMAL; mode <= OLD_LIMIT; ++mode) {
        p = begin(1);
        calls = errors = wall_warnings = 0;
        reply = mode == FAILED ? NVN_GPU_E_FAILED : mode == UNSUPPORTED ? NVN_GPU_E_UNSUPPORTED : 0;
        build_ns = mode == LAST_TIME ? 60000000000ull : 0;
        if (mode == TIME) p->late.wall_ns = 60000000000ull;
        if (mode == OLD_LIMIT) p->late.wall_ns = 15000000000ull;
        if (mode == CACHE) receipt.live_bytes = NVK_DRIVER_CACHE_LIMIT() - NVK_DRIVER_CACHE_LIMIT() / 8;   // 正好到留 1/8 余量的线
        stop_on_cleanup = mode == STOP;
        if (mode != PENDING) nvk_gfx_warm_build(p, 0);
        receipt.partial = mode == PARTIAL;
        nvk_gfx_warm_finished(p);
        assert(p->complete == (mode == NORMAL || mode == UNSUPPORTED || mode == OLD_LIMIT));
        assert(p->late.budget_time == (mode == TIME) && p->late.cache_full == (mode == CACHE));
        assert(wall_warnings == (mode == TIME || mode == LAST_TIME) && errors == wall_warnings);
        assert(p->late.stopped == (mode == STOP) && p->late.failed == (mode == FAILED || mode == PENDING));
        assert(p->late.unsupported == (mode == UNSUPPORTED));
        nvk_gfx_warm_end(p);
        receipt.live_bytes = 4096;
        receipt.partial = stop_on_cleanup = reply = 0;
        build_ns = 0;
    }
    puts("PASS 60s admission, final overrun, cache, partial, stop, failure, unsupported, pending");

    char blended[868];
    row(blended, 1, 252, 1);
    put("pso_late.tsv", blended);
    test_variant = 1;
    for (variant_fail = 0; variant_fail <= 4; ++variant_fail) {
        p = begin(1);
        nvk_gfx_warm_build(p, 0);
        nvk_gfx_warm_finished(p);
        assert(p->complete == !variant_fail && p->late.failed == !!variant_fail && !p->late.unsupported);
        nvk_gfx_warm_end(p);
    }
    test_variant = 0;
    variant_fail = 1;
    assert(combined(0).code == NVN_GPU_E_UNSUPPORTED); // Runtime keeps its existing fallback.
    puts("PASS combined fragment variant, three guard allocation failures and late rewrite OOM");

    test_dcc = 0;
    snprintf(data, sizeof data, "%s%s", a, b);
    put("pso_late.tsv", data);
    for (shader_case = VALID; shader_case < LINK; ++shader_case) {
        p = begin(2);
        attempts = 0;
        nvk_gfx_warm_build(p, 0);
        if (shader_case == DEPTH_OOM) assert(attempts == 1 && p->results[CANON_FAILED]);
        if (shader_case == DEPTH_UNSUPPORTED) assert(attempts == 2);
        const size_t skip = shader_case == MISSING || shader_case == REFLECTION || shader_case == INTERFACE;
        const size_t failed = !skip && shader_case != VALID && shader_case != DEPTH_UNSUPPORTED;
        enum shader_case save = shader_case;
        shader_case = VALID;
        nvk_gfx_warm_build(p, 1);
        shader_case = save;
        nvk_gfx_warm_finished(p);
        assert(p->complete == !failed && p->late.failed == failed && p->late.pair_unavailable == skip);
        nvk_gfx_warm_end(p);
    }
    puts("PASS transient and deterministic terminals including vsdepth_nomem without retry");

    shader_case = LINK;
    put("pso_late.tsv", a);
    // Initial link (6), padding (2 interfaces + patched module), recheck (6), reflection (2).
    for (fail_at = 0; fail_at <= 17; ++fail_at) {
        p = begin(1);
        nvk_gfx_warm_build(p, 0);
        nvk_gfx_warm_finished(p);
        assert(alloc_index >= fail_at);
        assert(p->complete == !fail_at && p->late.failed == !!fail_at);
        nvk_gfx_warm_end(p);
    }
    release_stages(&input);
    puts("PASS real VS/FS link and 17 single-allocation failures with no false receipt");
    return 0;
}
