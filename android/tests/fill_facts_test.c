// Exercise the production graphics producer, counting calls at its registry boundary.
#define rp_tex_snap_by_id counted_texture_snapshot
#include "../native/gfx_plat/nvk_shader.c"
#undef rp_tex_snap_by_id
#include <time.h>

int rp_tex_snap_by_id(int id, tex_t *t, view_t *v, int *has);
static unsigned reads;
int counted_texture_snapshot(int id, tex_t *t, view_t *v, int *has) {
    reads++;
    return rp_tex_snap_by_id(id, t, v, has);
}

int fill_facts_case(int phase, FILE *bytes, int bench) {
    static struct facts facts;
    struct rp_shader_req q = {0};
    struct s2a_direct_compile_context pc = {0};
    unsigned stages = phase == 3 ? 1 : 3;
    rp_S.tex_pool_n = 100;
    if (phase == 0) {
        memset(&facts, 0xa5, sizeof facts);
        for (int i = 0; i < S2A_COMPILE_TEXTURE_MAX; i++)
            facts.tex[i] = (struct s2a_compile_texture_src){.stage="previous", .format="previous", .sampler_type="previous"};
    }
    if (phase == 1 || phase == 2) {
        q.rt_count = 1;
        q.rt_format[0] = NVN_FORMAT_RGBA8;
        rp_S.chmask.mask = 15;
        rp_S.tex[0][0] = 77;          // RECTANGLE view
        rp_S.tex[0][1] = 2125;        // different ID with the same low 11 bits
        rp_S.img[1][0] = 77;
        rp_S.img[1][1] = 2125;
        rp_S.tex[0][128] = 77;
        rp_S.tex[1][129] = 2125;
        rp_S.ubo[1][7].size = 4;
    }
    reads = 0;
    fill_facts(&q, &pc, &facts, stages, 2, 0, 0);
    unsigned actual = reads;
    if (bench) {
        const unsigned iterations = 20000;
        clock_t start = clock();
        for (unsigned i = 0; i < iterations; i++) fill_facts(&q, &pc, &facts, stages, 2, 0, 0);
        printf("phase %d: %.1f ns/fill\n", phase, (1e9 / CLOCKS_PER_SEC) * (clock() - start) / iterations);
    }
    struct s2a_input_identity id = {
        .translator_closure = "fill-fixture", .stage_mask = stages, .source_present = stages,
        .source_code_bytes = {1, 1}, .source_control_bytes = {1, 1}, .texture_array_length = 100,
        .gfx = &facts.gfx, .textures = facts.tex, .texture_count = facts.ntex
    };
    pc.profile_json = "{}";
    pc.profile_bytes = 2;
    pc.translator_closure = id.translator_closure;
    uint8_t sha[32] = {0};
    struct work_snap *snap = snap_capture(&facts, &id, sha, &pc, 0, 0);
    if (!snap) return 1;
    int valid = snap->f.ntex == facts.ntex;
    for (int i = 0; i < facts.ntex; i++) {
        const struct s2a_compile_texture_src *t = &snap->f.tex[i];
        valid = valid && t->format == snap->f.tfmt[i] && !strcmp(t->format, facts.tex[i].format) &&
                t->sampler_type == snap->f.tsmp[i] && !strcmp(t->sampler_type, facts.tex[i].sampler_type);
    }
    for (int i = facts.ntex; i < S2A_COMPILE_TEXTURE_MAX; i++) {
        const struct s2a_compile_texture_src *t = &snap->f.tex[i];
        if (t->stage || t->format || t->sampler_type) valid = 0;
    }
    snap_free(snap);
    if (!valid) { fprintf(stderr, "FAIL: snapshot copied stale texture pointers (phase %d)\n", phase); return 1; }
    memcpy(id.ubo_use, facts.ubo_use, sizeof id.ubo_use);
    uint8_t buf[S2A_INPUT_IDENTITY_MAX];
    size_t len = 0;
    if (s2a_input_identity_encode(&id, buf, sizeof buf, &len) || fwrite(buf, 1, len, bytes) != len) return 1;
    if (facts.color_writes != (q.rt_count ? 15u : 0u)) return 1;
    if ((phase == 1 || phase == 2) && (facts.img[1][0].why != IMGF_GIVEN ||
        facts.img[1][0].target != NVN_TEXTURE_TARGET_RECTANGLE || facts.img[1][1].why != IMGF_NO_TEXTURE)) return 1;
    if (phase == 3 && (facts.ubo_use[1] || facts.img[1][0].handle)) return 1;
    unsigned expected = phase == 1 || phase == 2 ? 3 : 1;
    printf("phase %d: facts=%d bytes=%zu texture_snapshots=%u expected=%u\n", phase, facts.ntex, len, actual, expected);
    return actual != expected;
}
