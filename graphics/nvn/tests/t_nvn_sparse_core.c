// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 复用 4 KiB 假页表。映射、上传与拷贝分别截取，期望值按 64 KiB 的块形状手算。
#define nvn_gpu_pass_end fixture_sparse_pass_end
#define nvn_gpu_copy_tex fixture_sparse_copy_tex
#define nvn_sparse_since fixture_sparse_since
#define nvn_sparse_protect fixture_sparse_protect
#define nvn_sparse_copy fixture_sparse_copy
#include "t_nvn_sparse_tex.c"
#undef nvn_sparse_copy
#undef nvn_sparse_protect
#undef nvn_sparse_since
#undef nvn_gpu_copy_tex
#undef nvn_gpu_pass_end

enum { PAGE_BYTES = 65536, PAGES = PAGE_BYTES / VP };
uint64_t rp_test_sparse_budget;
uint32_t rp_test_sparse_gpu(const tex_t *t, uint64_t *gen);
static int page_reply, heap_free;
static uint64_t heap_returns;
uint64_t nvn_gpu_sparse_return_gen(void) { return heap_returns; }
static void retire_pages(unsigned pages) { heap_free += pages; heap_returns += pages; }
int rp_test_dense_paths(const tex_t *t);
void rp_test_sparse_zero(const tex_t *, nvn_gpu_cmd);
static int record_failed;
int nvn_gpu_cmd_record_ok(nvn_gpu_cmd c) { (void)c; return !record_failed; }
static int reject_info, fail_update, host_tail, probes, updates, nbind, whole_zero, swaps, copy_at, map_reads;
static uint64_t drop_lo, drop_hi;
static nvn_gpu_sparse_tile binds[64];

int nvn_sparse_mapped(const void *pool, uint64_t a, uint64_t n) {
    map_reads++;
    for (uint64_t off = 0; off < n; off += VP) {
        int p = vp_page(pool, a + off);
        if (p < 0 || phys_of(p) < 0) return 0;
    }
    return 1;
}
uint64_t nvn_sparse_map_bits(const void *pool, uint64_t a, uint64_t n, uint8_t *bits) {
    uint64_t count = 0;
    memset(bits, 0, ((n / PAGE_BYTES) + 7) / 8);
    for (uint64_t j = 0; j < n / PAGE_BYTES; ++j)
        if (nvn_sparse_mapped(pool, a + j * PAGE_BYTES, PAGE_BYTES)) {
            bits[j / 8] |= (uint8_t)(1u << (j % 8));
            count++;
        }
    return count;
}
uint64_t nvn_sparse_backing(const void *pool, uint64_t a) {
    int p = vp_page(pool, a);
    if (p < 0 || p > VPAGES - PAGES || phys_of(p) < 0) return 0;
    for (int i = 1; i < PAGES; i++) if (phys_of(p+i) != phys_of(p)+i) return 0;
    return (uintptr_t)g_phys + (uint64_t)phys_of(p) * VP;
}
nvn_gpu_rc nvn_gpu_tex_sparse_info(const nvn_gpu_tex_desc *d, nvn_gpu_sparse_info *out) {
    probes++;
    uint32_t tile[4];
    nvn_tex_sparse_layout(&d->d, tile);
    CHECK((d->usage & NVN_GPU_TEX_SAMPLED) && !(d->usage & (NVN_GPU_TEX_RENDER | NVN_GPU_TEX_STORAGE)));
    if (reject_info == 2) return (nvn_gpu_rc){NVN_GPU_E_OOM};
    if (!tile[0] || reject_info) return (nvn_gpu_rc){NVN_GPU_E_UNSUPPORTED};
    *out = (nvn_gpu_sparse_info){.tile_w=tile[1], .tile_h=tile[2], .tile_d=1, .paged_levels=tile[0],
        .miptail_first_lod=host_tail < 0 ? tile[0] : (uint32_t)host_tail, .tail_bytes=PAGE_BYTES, .metadata_bytes=PAGE_BYTES, .aliased=1};
    return (nvn_gpu_rc){NVN_GPU_OK};
}
nvn_gpu_rc nvn_gpu_tex_sparse_update(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_sparse_tile *v, uint32_t n) {
    updates++;
    CHECK(c && t && (t->d.usage & NVN_GPU_TEX_SPARSE) && n);
    if (fail_update) return (nvn_gpu_rc){NVN_GPU_E_OOM};
    for (uint32_t i = 0; i < n; i++) {
        CHECK(!v[i].share_key && !(v[i].flags & ~(NVN_GPU_SPARSE_UNMAP | NVN_GPU_SPARSE_OPTIONAL)));
        CHECK(host_tail < 0 || v[i].level < (uint32_t)host_tail);
        for (uint32_t j = 0; j < i; j++)
            CHECK(v[i].level != v[j].level || v[i].layer != v[j].layer ||
                  v[i].tile_x != v[j].tile_x || v[i].tile_y != v[j].tile_y);
        if (!(v[i].flags & NVN_GPU_SPARSE_UNMAP) && !heap_free) {
            CHECK(v[i].flags == NVN_GPU_SPARSE_OPTIONAL);
            v[i].flags = NVN_GPU_SPARSE_DEFERRED;
            continue;
        }
        v[i].flags &= ~NVN_GPU_SPARSE_OPTIONAL;
        if (heap_free > 0 && !(v[i].flags & NVN_GPU_SPARSE_UNMAP)) heap_free--;
        if (nbind < 64) binds[nbind++] = v[i];
        if (!(v[i].flags & NVN_GPU_SPARSE_UNMAP)) v[i].flags |= page_reply;
    }
    return (nvn_gpu_rc){NVN_GPU_OK};
}
void nvn_gpu_sparse_phys_drop(uint64_t lo, uint64_t hi) { drop_lo = lo; drop_hi = hi; }
int nvn_gpu_tex_zero(nvn_gpu_cmd c, nvn_gpu_tex t) { (void)c; if (t->d.usage & NVN_GPU_TEX_SPARSE) whole_zero++; return 1; }
int nvn_gpu_tex_copy_storage(nvn_gpu_cmd c, nvn_gpu_tex s, nvn_gpu_tex d) { (void)c; (void)s; (void)d; swaps++; return 0; }
int nvn_gpu_tex_view_format_upgrade(nvn_gpu_tex t, uint32_t f, int a) { (void)t; (void)f; (void)a; return 0; }
void nvn_gpu_copy_tex(nvn_gpu_cmd c, nvn_gpu_tex src, uint32_t sl, uint32_t sz, const NVNcopyRegion *sr,
                      nvn_gpu_tex dst, uint32_t dl, uint32_t dz, const NVNcopyRegion *dr) {
    copy_at = nbind;
    fixture_sparse_copy_tex(c, src, sl, sz, sr, dst, dl, dz, dr);
}
static tex_t image2d(uint64_t serial, int fmt, unsigned w, unsigned h, unsigned levels, unsigned layers) {
    tex_t t = sp_tex(serial, 0, fmt, w, h, levels, NVN_TEXTURE_FLAGS_SPARSE);
    if (layers > 1) { t.d.target = NVN_TEXTURE_TARGET_2D_ARRAY; t.d.depth = layers; nvn_tex_layout(&t.d, &t.L); }
    return t;
}
static void begin_without_phys(void) {
    sp_fresh();
    g_vpool.mem = g_vbase = (uint8_t *)(((uintptr_t)g_vbase + PAGE_BYTES-1) & ~(uintptr_t)(PAGE_BYTES-1));
    g_caps_extra = NVN_GPU_CAP_SPARSE_TEX;
    reject_info = fail_update = probes = updates = nbind = map_reads = g_nct = g_ntb = 0;
    heap_free = host_tail = copy_at = -1;
    page_reply = NVN_GPU_SPARSE_NEW;
    rp_test_sparse_budget = 256ull << 20;
    nvn_be_sub_begin();
}
static void begin_case(void) {
    begin_without_phys();
    nvn_be_pool_add(g_phys, sizeof g_phys);
}
static void end_case(void) {
    nvn_be_pool_del(g_phys);
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    rp_res_reset();
}
static void map_tile(int tile, int phys) {
    int p[PAGES];
    for (int i = 0; i < PAGES; ++i) p[i] = phys < 0 ? -1 : phys * PAGES + i;
    vmap(tile * PAGES, PAGES, p);
}
// 模拟抓帧的按序号回查，并在放锁窗口换页、替换登记或销毁旧对象。
static int pass_change;
static tex_t pass_tex;
void nvn_gpu_pass_end(nvn_gpu_cmd c) {
    fixture_sparse_pass_end(c);
    if (!pass_change) return;
    CHECK(rp_tex_backend_by_serial(pass_tex.serial));
    if (pass_change == 1) map_tile(0, 1);
    if (pass_change == 2) {
        view_t v = {.set_levels=1, .base_level=0, .nlevels=1};
        nvn_be_reg_tex(3, &pass_tex, &v);
    }
    if (pass_change == 3) rp_res_tex_gone(pass_tex.serial);
    pass_change = 0;
}
// 页表沿用夹具，指定的物理范围接真实 nvn_dirty.c。记录实际保护顺序，单看上传后的标志无法判定先后。
void nvn_dirty_reset_session(void);
int sparse_real_since(const void *, size_t, uint64_t);
void sparse_real_protect(const void *, size_t);
uint64_t sparse_real_now(void);
int sparse_real_tracking_unreliable(void);
int sparse_real_write(uint8_t *, uint8_t);
extern int (*nvn_dirty_mp_hook)(void *, size_t, int);
static uint8_t *tracked;
static int check_order, early_copy, race_maps, race_tile, race_loop;
static uint64_t protected_addr, protected_size;
void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n) {
    fixture_sparse_protect(pool, a, n);
    protected_addr = a; protected_size = n;
    if (tracked) sparse_real_protect(tracked, n);
}
uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n) {
    if (check_order && (protected_addr != a || protected_size != n)) early_copy++;
    protected_size = 0;
    return fixture_sparse_copy(pool, dst, a, n);
}
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp) {
    if (race_maps) {
        race_maps--;
        map_tile(race_tile, 1 + (race_maps & 1));
        if (race_loop) for (int i = 0; i < VLOG; i++) map_tile(21, i);
    }
    if (tracked) return sparse_real_since(tracked, n, stamp);
    return fixture_sparse_since(pool, a, n, gen, stamp);
}
static int fail_rearm(void *addr, size_t n, int prot) {
    (void)addr; (void)n;
    return prot == PROT_READ;
}
static void chunk_dirty(void) {
    for (int distance = 1; distance <= 3; distance += 2) {
        begin_case();
        tex_t t = image2d(10200 + distance, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        nvn_be_pool_add(g_pmem, sizeof g_pmem); g_buf_cpu_auto = 1;
        tracked = (uint8_t *)(((uintptr_t)g_phys + 262143) & ~(uintptr_t)262143);
        // 对齐后可能落到夹具第 12 页，该页首字节本来就是 0x75。固定初值，确保两次写都改变内容。
        tracked[0] = 0x42;
        tracked[distance * PAGE_BYTES + 5] = 0x43;
        nvn_dirty_set_chunk_pages(4 * PAGE_BYTES / getpagesize());
        nvn_dirty_add_range(tracked, 8 * PAGE_BYTES);
        int pages[PAGES];
        for (int i = 0; i < PAGES; i++) pages[i] = (int)(tracked - g_phys) / VP + i;
        vmap(0, PAGES, pages);
        g_dirty_now = sparse_real_now();
        early_copy = protected_size = 0; check_order = 1;
        p_copy_b2t b = {.src=(uintptr_t)g_pmem, .tex=&t, .r={0,0,0,256,256,1}};
        rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
        CHECK(!early_copy && g_nup == 2 && rp_test_sparse_gpu(&t, NULL) == 1);
        CHECK(sparse_real_write(tracked + distance * PAGE_BYTES + 5, 0x77));
        CHECK(sparse_real_since(tracked, PAGE_BYTES, g_dirty_now) && !sparse_real_tracking_unreliable());
        g_dirty_now = sparse_real_now(); seg_next();
        CHECK(g_nup == 2 && rp_test_sparse_gpu(&t, NULL) == 1);
        CHECK(!nvn_unimpl_count("sparse", "gpu_tile_cpu_overwrite"));
        if (distance == 3) {
            nvn_dirty_mp_hook = fail_rearm;
            sparse_real_protect(tracked + 4 * PAGE_BYTES, PAGE_BYTES);
            nvn_dirty_mp_hook = NULL;
            g_block_unreliable = sparse_real_tracking_unreliable();
            CHECK(g_block_unreliable && sparse_real_since(tracked, PAGE_BYTES, sparse_real_now()));
            seg_next();
            CHECK(g_nup == 2 && rp_test_sparse_gpu(&t, NULL) == 1);
        }
        CHECK(sparse_real_write(tracked, 0x75));
        g_dirty_now = sparse_real_now(); seg_next();
        CHECK(g_nup == 3 && g_up[2].first[0] == 0x75 && !rp_test_sparse_gpu(&t, NULL));
        CHECK(nvn_unimpl_count("sparse", "gpu_tile_cpu_overwrite") == 1);
        check_order = g_block_unreliable = 0;
        nvn_dirty_remove_range(tracked); nvn_dirty_reset_session(); tracked = NULL;
        end_case(); nvn_be_pool_del(g_pmem); g_buf_cpu_auto = 0;
    }
}

static void pass_recheck(void) {
    for (int change = 1; change <= 3; change++) {
        pass_fresh(); begin_case();
        tex_t rt = mk_tex(10111, 0, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
        pass_tex = image2d(10112, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        map_tile(0, 0);
        nvn_be_reg_tex(3, &pass_tex, NULL);
        p_set_rt set = {.n=1, .color={&rt}};
        rp_pass_set_rt(&g_fake_cmd, &set);
        rp_pass_prepare_draw(&g_fake_cmd, 0xfu);
        CHECK(rp_pass_begin(&g_fake_cmd) == 1);
        g_nup = 0; pass_change = change;
        nvn_gpu_view v = rp_view_by_id(3, &g_fake_cmd, NULL);
        CHECK(!pass_change && !rp_pass_is_open());
        if (change == 1) CHECK(v && nbind == 1 && g_nup == 1 && g_up[0].first[0] == g_phys[PAGE_BYTES]);
        else CHECK(!v && !nbind && !g_nup && nvn_unimpl_count("sparse", "changed_during_pass_end") == 1);
        end_case();
    }
}
static void diff_and_budget(void) {
    begin_case();
    tex_t t = image2d(10001, NVN_FORMAT_RGBA_ASTC_8x8_SRGB, 1024, 1024, 1, 1);
    CHECK(t.L.size == 4 * PAGE_BYTES);
    map_tile(0, 0); map_tile(1, 1); map_tile(3, 3);
    rp_test_sparse_budget = PAGE_BYTES;
    nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
    CHECK(g && (g->d.usage & NVN_GPU_TEX_SPARSE));
    CHECK(probes == 1 && updates == 1 && nbind == 1 && g_nup == 1);
    CHECK(g_up[0].x == 0 && g_up[0].w == 512 && g_up[0].img == PAGE_BYTES);
    CHECK(g_phys_armed[0] && g_up[0].first[0] == g_phys[0]);
    uint64_t gen;
    CHECK(!rp_test_sparse_gpu(&t, &gen) && gen != g_vgen);
    int reads = map_reads;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && nbind == 1 && g_nup == 1);
    seg_next();
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && nbind == 2 && g_nup == 2 && g_up[1].x == 512);
    seg_next();
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && g_nup == 3 && g_up[2].y == 512);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && g_nup == 3 && nbind == 3 && updates == 3 && map_reads == reads);
    CHECK(!rp_test_sparse_gpu(&t, &gen) && gen == g_vgen);
    rp_test_sparse_budget = 256ull << 20; seg_next();
    map_tile(0, -1); map_tile(2, 4); map_tile(2, -1); map_tile(2, 5);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && updates == 4 && nbind == 5);
    CHECK(binds[3].flags == NVN_GPU_SPARSE_UNMAP && binds[3].tile_x == 0 && binds[3].tile_y == 0);
    CHECK(!binds[4].flags && binds[4].tile_y == 1 && g_nup == 4 && g_up[3].first[0] == g_phys[5*PAGE_BYTES]);
    map_tile(2, 6);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && g_nup == 5 && g_up[4].first[0] == g_phys[6*PAGE_BYTES]);
    map_tile(0, 0); fail_update = 1;
    CHECK(!rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 5);
    fail_update = 0;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && g_nup == 6 && binds[nbind-1].tile_x == 0);
    end_case();
}
static void resident_budget(void) {
    for (int churn = 0; churn < 2; churn++) {
        begin_case();
        tex_t t = image2d(10300 + churn, NVN_FORMAT_RGBA_ASTC_8x8, 2048, 2048, 1, 1);
        for (int i = 0; i < 16; i++) map_tile(i, i);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 16 && g_nup == 16);
        rp_test_sparse_budget = 4 * PAGE_BYTES;
        for (int i = 0; i < 16; i++) phys_write(i*PAGES, 0, 0xa0+i, 1);
        for (int sub = 0; sub < 4; sub++) {
            if (churn && sub) phys_write(0, 0, sub, 1);
            g_nup = 0;
            seg_next();
            CHECK(g_nup == 4 && nbind == 16);
            for (int i = 0; i < 4; i++)
                CHECK(g_up[i].y == 512*sub && g_up[i].x == 512*i && g_up[i].first[0] == 0xa0+4*sub+i);
            for (int i = 0; i < 3; i++) CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 4 && nbind == 16);
        }
        g_nup = 0; seg_next();
        CHECK(g_nup == churn && nbind == 16);
        if (churn) CHECK(g_up[0].first[0] == 3);
        end_case();
    }
    begin_case();
    tex_t t = image2d(10302, NVN_FORMAT_RGBA_ASTC_8x8, 2048, 2048, 1, 1);
    map_tile(0, 0); map_tile(15, 15);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 2);
    rp_test_sparse_budget = PAGE_BYTES; seg_next();
    phys_write(15*PAGES, 0, 0xab, 1);
    tex_t src = mk_tex(10303, 0, t.d.format, 512, 512, 1, 0);
    p_copy_t2t op = {.src=&src,.dst=&t,.sr={0,0,0,32,32,1},.dr={0,0,0,32,32,1}};
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(g_nct == 1 && nbind == 2 && rp_test_sparse_gpu(&t, NULL) == 1);
    g_nup = 0; seg_next();
    CHECK(nbind == 2 && g_nup == 1 && g_up[0].y == 1536 && g_up[0].first[0] == 0xab);
    end_case();
    begin_case();
    tex_t u = image2d(10304, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1), v = u;
    v.serial++; map_tile(0, 0);
    rp_test_sparse_budget = PAGE_BYTES;
    CHECK(rp_tex_resolve(&u, &g_fake_cmd) && rp_tex_resolve(&v, &g_fake_cmd) && g_nup == 1 && nbind == 1);
    seg_next();
    CHECK(g_nup == 2 && nbind == 2);
    end_case();
}

// 已用尽普通上传额度。部分写入前仍要初始化目标格，另一格留给下个提交。
static void copy_after_budget(void) {
    for (int kind = 0; kind < 2; ++kind) {
        begin_case();
        nvn_be_pool_add(g_pmem, sizeof g_pmem); g_buf_cpu_auto = 1;
        tex_t big = image2d(10720, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 1024, 1, 1), d = big;
        d.serial++; d.mem += 8*PAGE_BYTES; d.off += 8*PAGE_BYTES;
        tex_t src = mk_tex(10722, 0, d.d.format, 512, 512, 1, 0);
        if (kind) CHECK(rp_tex_resolve_plain(&src, &g_fake_cmd));
        for (int i = 0; i < 4; ++i) map_tile(i, i);
        map_tile(8, 8); map_tile(9, 9);
        rp_test_sparse_budget = 4*PAGE_BYTES;
        g_nup = 0;
        CHECK(rp_tex_resolve(&big, &g_fake_cmd) && g_nup == 4);
        NVNcopyRegion r = {0,0,0,32,32,1};
        if (kind) {
            p_copy_t2t op = {.src=&src, .dst=&d, .sr=r, .dr=r};
            rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
            CHECK(g_nct == 1 && copy_at == 5);
        } else {
            p_copy_b2t op = {.src=(uintptr_t)g_pmem, .tex=&d, .r=r};
            rp_op_copy_b2t(&g_fake_cmd, &op, NULL);
            CHECK(g_nup == 6 && g_up[5].w == 32);
        }
        CHECK(nbind == 5 && g_up[4].w == 512 && g_up[4].first[0] == g_phys[8*PAGE_BYTES]);
        CHECK(rp_test_sparse_gpu(&d, NULL) == 1 && !nvn_unimpl_count("sparse", "copy_budget"));
        for (int i = 0; i < 5; ++i) seg_next();
        CHECK(nbind == 6 && rp_test_sparse_gpu(&d, NULL) == 1 && g_up[g_nup-1].x == 512);
        end_case(); nvn_be_pool_del(g_pmem); g_buf_cpu_auto = 0;
    }
}

static void copies(void) {
    begin_case();
    tex_t d = image2d(10002, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 2);
    tex_t s = mk_tex(10003, 0, d.d.format, 512, 512, 1, 0);
    CHECK(rp_tex_resolve_plain(&s, &g_fake_cmd) != NULL);
    g_nup = 0;
    map_tile(0, 0); map_tile(2, 2); map_tile(3, 3);
    p_copy_t2t op = {.src=&s, .dst=&d, .has_dv=1, .dv={.set_layers=1,.min_layer=1,.nlayers=1},
                     .sr={0,0,0,128,128,1}, .dr={0,0,0,128,128,1}};
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(g_nct == 1 && copy_at == 3 && g_ct[0].dy == 1 && binds[1].layer == 1);
    CHECK(!(rp_tex_debug_state(d.serial) & 4));
    g_nup = 0;
    phys_write(0, 0, 0x33, 4); phys_write(3*PAGES, 0, 0x44, 4);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 2);
    CHECK(g_up[0].layer == 0 && g_up[0].first[0] == 0x33);
    CHECK(g_up[1].layer == 1 && g_up[1].x == 512 && g_up[1].first[0] == 0x44);
    phys_write(2*PAGES, 0, 0x55, 4);
    op = (p_copy_t2t){.src=&d, .dst=&s, .sr={0,0,1,128,128,1}, .dr={0,0,0,128,128,1}};
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(g_nct == 2 && g_nup == 3 && g_up[2].layer == 1 && g_up[2].first[0] == 0x55);
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    p_copy_b2t b = {.src=(uintptr_t)g_pmem, .tex=&d, .r={512,0,1,32,32,1}};
    map_tile(3, 7);
    rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
    CHECK(g_nup == 5 && g_up[4].layer == 1 && g_up[4].w == 32 && !(rp_tex_debug_state(d.serial) & 4));
    g_nup = 0;
    phys_write(2*PAGES, 0, 0xab, 4);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 1 && g_up[0].x == 0 && g_up[0].first[0] == 0xab);
    phys_write(7*PAGES, 0, 0xee, 4);
    g_buf_cpu_auto = 1;
    rp_op_copy_t2b(&g_fake_cmd, &b, NULL);
    CHECK(g_ntb == 1 && g_nup == 2 && g_up[1].x == 512 && g_up[1].first[0] == 0xee);
    end_case(); g_buf_cpu_auto = 0; nvn_be_pool_del(g_pmem);
}
static void ownership(void) {
    begin_case();
    tex_t d = image2d(10008, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
    tex_t s = mk_tex(10009, 0, d.d.format, 512, 512, 1, 0);
    CHECK(rp_tex_resolve_plain(&s, &g_fake_cmd));
    g_nup = 0;
    map_tile(0, 0); map_tile(1, 1);
    rp_test_sparse_budget = PAGE_BYTES;
    p_copy_t2t op = {.src=&s, .dst=&d, .sr={0,0,0,32,32,1}, .dr={512,0,0,32,32,1}};
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(g_nct == 1 && copy_at == 1 && binds[0].tile_x == 1 && g_nup == 1 && g_up[0].x == 512 && g_phys_armed[PAGES]);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 1);
    seg_next();
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 2 && !g_up[1].x);
    rp_test_sparse_budget = 256ull << 20; seg_next();
    map_tile(1, 1);   // 同页重映射，只有映射代号变了
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 2 && updates == 2);
    map_tile(0, 1);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && nvn_unimpl_count("sparse", "gpu_write_alias") == 1);
    CHECK(g_nup == 3 && !g_up[2].x && updates == 2);
    map_tile(0, -1);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 3);
    // 新池同一虚址、同一映射代号、同一物理地址，未触发旧池的写保护。整池视图命中也必须同步。
    g_vpool_id++;
    g_phys[PAGE_BYTES] = 0x72;
    seg_next();
    CHECK(g_nup == 4 && g_up[3].x == 512 && g_up[3].first[0] == 0x72);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd) && g_nup == 4);
    end_case();
}
// 用整级解排布独立计算上传区域的每一个字节，覆盖补齐的边缘和跨页的长窄尾部。
static void check_data(const tex_t *t, unsigned i, unsigned bw, unsigned bh) {
    const unsigned l = g_up[i].level;
    const unsigned row = (((t->d.width >> l) + bw - 1) / bw) * 16;
    const unsigned x = g_up[i].x / bw * 16, y = g_up[i].y / bh;
    const unsigned w = ((g_up[i].w + bw - 1) / bw) * 16, h = (g_up[i].h + bh - 1) / bh;
    static uint8_t linear[16 * PAGE_BYTES];
    compose(t);
    CHECK(!nvn_deswizzle(&t->d, l, g_up[i].layer, g_want, linear, row));
    uint64_t hash = 1469598103934665603ull;
    for (unsigned j = 0; j < h; j++) for (unsigned k = 0; k < w; k++)
        hash = (hash ^ linear[(y+j)*row+x+k]) * 1099511628211ull;
    CHECK(g_up[i].pitch == w && g_cap[i].bytes == (uint64_t)w*h && g_cap[i].hash == hash);
}
static void tails(void) {
    begin_case();
    host_tail = 0;
    tex_t t = image2d(10004, NVN_FORMAT_RGBA_ASTC_8x8, 760, 700, 2, 1);
    map_tile(3, 3);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && !nbind && g_nup == 5);
    CHECK(!g_cap[0].nz && !g_cap[1].nz && !g_cap[2].nz && g_cap[3].nz && !g_cap[4].nz);
    CHECK(g_up[3].x == 512 && g_up[3].y == 512 && g_up[3].w == 248 && g_up[3].h == 188);
    check_data(&t, 3, 8, 8);
    map_tile(3, -1);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && !nbind && g_nup == 6 && !g_cap[5].nz && g_up[5].x == 512);
    end_case();
    begin_case();
    host_tail = 2;
    t = image2d(10005, NVN_FORMAT_BPTC_UFLOAT, 512, 256, 3, 1);
    CHECK(t.L.size == 3 * PAGE_BYTES);
    map_tile(2, 4);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 1 && binds[0].level == 1);
    CHECK(g_nup == 2 && g_up[0].w == 256 && g_up[0].h == 128 && g_up[1].w == 128);
    CHECK(g_up[0].first[0] == g_phys[4*PAGE_BYTES] && g_up[1].first[0] == g_phys[4*PAGE_BYTES+32768]);
    check_data(&t, 0, 4, 4); check_data(&t, 1, 4, 4);
    map_tile(2, -1);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 1 && g_nup == 4 && !g_cap[2].nz && !g_cap[3].nz);
    end_case();
    begin_case();
    host_tail = 2;
    t = image2d(10013, NVN_FORMAT_BPTC_UFLOAT, 1536, 256, 2, 1);
    map_tile(6, 1); map_tile(7, 0);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 3 && g_nup == 3);
    for (unsigned i = 0; i < 3; ++i) check_data(&t, i, 4, 4);
    end_case();
}
static void route(void) {
    begin_case();
    const unsigned red_before = cap_red;
    tex_t big = image2d(10006, NVN_FORMAT_BPTC_UFLOAT, 8192, 8192, 12, 68);
    CHECK(big.L.size > UINT32_MAX);
    map_tile(0, 0);
    CHECK(!rp_sparse_blocked(&big) && rp_tex_resolve(&big, &g_fake_cmd));
    CHECK((g_last_usage & NVN_GPU_TEX_SPARSE) && nbind == 1 && cap_red == red_before && g_spc.copy_bytes <= PAGE_BYTES);
    CHECK(!rp_tex_ensure_storage(&big, &g_fake_cmd) && !swaps && !whole_zero);
    end_case();
    for (int supported = 0; supported < 2; supported++) {
        begin_case(); g_caps_extra = supported ? NVN_GPU_CAP_SPARSE_TEX : 0; reject_info = 1;
        unsigned red = cap_red, made = cap_creates;
        CHECK(!rp_tex_resolve(&big, &g_fake_cmd) && !rp_tex_resolve_plain(&big, &g_fake_cmd));
        CHECK(cap_red == red + 1 && probes == supported && cap_creates == made && nvn_unimpl_count("limit","tex_sparse_cap") == 1);
        end_case();
    }
    begin_case();
    nvn_be_pool_del(g_phys);
    tex_t rt = image2d(10007, NVN_FORMAT_RGBA8SN, 6144, 6144, 4, 2);
    unsigned red = cap_red;
    CHECK(!rp_view_for_attach(&rt, NULL, &g_fake_cmd) && !probes && cap_red == red + 1);
    pool_t phys = {.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL,.mem=g_phys,.size=sizeof g_phys};
    nvn_be_pool_add_obj(&phys, phys.mem, phys.size); nvn_be_pool_del_obj(&phys, phys.mem);
    CHECK(drop_lo == (uintptr_t)g_phys && drop_hi == drop_lo + sizeof g_phys);
    end_case();
}
static void small_route(void) {
    tex_t t;
    begin_case();
    t = image2d(10010, NVN_FORMAT_RGBA8, 256, 256, 1, 1);
    map_tile(0, 0);
    nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
    CHECK(g && !(g->d.usage & NVN_GPU_TEX_SPARSE) && !probes && !nbind);
    CHECK(!rp_sparse_rt_blocked(&t) && rp_view_for_attach(&t, NULL, &g_fake_cmd));
    tex_t alias = t;
    alias.serial = 10113;
    CHECK(rp_tex_resolve(&alias, &g_fake_cmd) == g && !nvn_unimpl_count("sparse", "attachment_after_sample"));
    g_caps_extra |= NVN_GPU_CAP_STORAGE_SRGB_ALIAS;
    tex_t control = mk_tex(10012, 0, t.d.format, 256, 128, 1, 0);
    CHECK(rp_test_dense_paths(&control) == 7);
    control.d.flags |= NVN_TEXTURE_FLAGS_SPARSE;
    CHECK(!rp_test_dense_paths(&control) && !rp_test_dense_paths(&t));
    CHECK(!rp_tex_ensure_storage(&t, &g_fake_cmd) && !swaps && !whole_zero);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && !nbind);
    end_case();
    begin_case();
    CHECK(!rp_sparse_rt_blocked(&t) && rp_view_for_attach(&t, NULL, &g_fake_cmd));
    CHECK(!(g_last_usage & NVN_GPU_TEX_SPARSE) && !probes && !nbind);
    end_case();
    for (int supported = 0; supported <= 1; ++supported) {
        begin_case();
        t = image2d(10011, NVN_FORMAT_BPTC_UFLOAT, 512, 256, 1, 1);
        map_tile(0, 0);
        g_caps_extra = supported ? NVN_GPU_CAP_SPARSE_TEX : 0;
        reject_info = 1;
        g = rp_tex_resolve(&t, &g_fake_cmd);
        CHECK(g && !(g->d.usage & NVN_GPU_TEX_SPARSE) && probes == supported && !nbind && g_nup);
        end_case();
    }
}
static void mapping_scope(void) {
    begin_case();
    tex_t t = image2d(10600, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
    map_tile(0, 0);
    nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
    CHECK(g && g_nup == 1);
    for (int wrap = 0; wrap < 2; wrap++) {
        race_tile = 2; race_maps = 4; race_loop = wrap; g_dirty_now++;
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && race_maps == 3 && g_nup == 1);
    }
    race_loop = 0;
    race_tile = 0; race_maps = 1; g_dirty_now++;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && !race_maps && g_nup == 2 && g_up[1].first[0] == g_phys[PAGE_BYTES]);
    CHECK(!nvn_unimpl_count("sparse", "backing_changed"));
    end_case();
    for (int gpu = 0; gpu < 2; ++gpu) {
        begin_without_phys();
        pool_t phys = {.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL, .mem=g_phys, .size=sizeof g_phys};
        nvn_be_pool_add_obj(&phys, phys.mem, phys.size);
        t = image2d(10601 + gpu, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        map_tile(0, 0);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd));
        if (gpu) rp_tex_copy_written(&g_fake_cmd, &t, 0, 0, &(NVNcopyRegion){0,0,0,32,32,1});
        CHECK(rp_test_sparse_gpu(&t, NULL) == (unsigned)gpu);
        nvn_be_pool_del_obj(&phys, phys.mem);  // 页表保留原地址
        const int copies = g_spc.copy_calls, protects = g_spc.prot_calls;
        for (int k = 0; k < 5; k++) { g_dirty_now++; seg_next(); }
        CHECK(g_spc.copy_calls == copies && g_spc.prot_calls == protects && g_nup == 1);
        CHECK(nbind == 2 && binds[1].flags == NVN_GPU_SPARSE_UNMAP && !rp_test_sparse_gpu(&t, NULL));
        nvn_be_pool_add_obj(&phys, phys.mem, phys.size);
        map_tile(0, 0);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 2 && nbind == 3);
        end_case(); nvn_be_pool_del_obj(&phys, phys.mem);
    }
}

static nvn_gpu_pool_table sparse_table(void) {
    const char *why = NULL;
    rp_pool_unmarked_note();
    return rp_pool_table(&g_fake_cmd, 0, 0, 8, NVN_TEXTURE_TARGET_2D + 1, 0, &why);
}
static void slot_first_use(void) {
    for (int fault = 0; fault < 3; ++fault) {
        pass_fresh(); begin_case();
        tex_t t = image2d(10510 + fault, NVN_FORMAT_RGBA8, 16384, 8192, 1, 1);
        map_tile(0, 0);
        nvn_be_set_tex_pool_n(8);
        if (fault == 1) CHECK(sparse_table());   // 先建好整表共用的零资源，只让稀疏图创建失败
        nvn_be_reg_tex(3, &t, NULL);
        if (!fault) reject_info = 2;   // 后端查询也会分配临时对象
        if (fault == 1) g_tex_create_fail = 1;
        if (fault == 2) record_failed = 1;
        nvn_gpu_pool_table empty = sparse_table();
        CHECK(empty && !empty->views[3] && !nvn_unimpl_count("limit", "tex_sparse_cap"));
        CHECK(!nvn_unimpl_count("sparse", "pool_slot"));
        reject_info = g_tex_create_fail = record_failed = 0;
        if (!fault) heap_returns++;   // 同一提交内也须能因容量变化补槽
        else seg_next();
        nvn_gpu_pool_table table = sparse_table();
        CHECK(table && table->views[3] && nbind == 1);
        end_case();
    }
}
static void slot_recovery(void) {
    for (int kind = 0; kind < 4; kind++) {
        pass_fresh(); begin_case();
        tex_t t = image2d(10500 + kind, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        map_tile(0, 0); map_tile(1, 1);
        nvn_be_set_tex_pool_n(8);
        if (kind >= 2) CHECK(rp_tex_resolve(&t, &g_fake_cmd));
        nvn_be_reg_tex(3, &t, NULL);
        if (kind == 1) {
            nvn_gpu_pool_table first = sparse_table();
            CHECK(first && first->views[3]);
            map_tile(1, -1);
        }
        if (kind < 2) fail_update = 1;
        else { race_tile = kind == 2 ? 20 : 0; race_maps = kind == 2 ? 1 : 12; g_dirty_now++; }
        if (kind == 1) seg_next();
        nvn_gpu_pool_table a = sparse_table();
        if (kind == 2) CHECK(a && a->views[3] && !race_maps && !nvn_unimpl_count("sparse", "backing_changed"));
        else CHECK(a && !a->views[3] && !nvn_unimpl_count("sparse", "pool_slot"));
        fail_update = race_maps = 0;
        if (kind == 0) map_tile(1, 1);   // 同一提交，映射变化
        else seg_next();
        a = sparse_table();
        CHECK(a && a->views[3] && !nvn_unimpl_count("sparse", "pool_slot"));
        for (int k = 0; k < 6; k++) { seg_next(); a = sparse_table(); }
        CHECK(a && a->views[3] && rp_view_by_id(3, &g_fake_cmd, NULL));
        end_case();
    }
}

// 完整的取表和绘制路径。失败槽不影响同表的普通贴图，也不能沿用上次的真实视图。
static void slot_draws(void) {
    nvn_be_exec(NULL);   // 首次执行列表会复位 rp_S，先完成初始化再设池长
    for (int fault = 0; fault < 3; fault++) {
        pass_fresh(); begin_case(); nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
        g_buf_cpu_auto = 1; g_arena_used = 0; g_resolve_rc = 0;
        tex_t ok = mk_tex(10700, 0, NVN_FORMAT_RGBA8, 8, 8, 1, 0);
        tex_t t = image2d(10701, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        map_tile(0, 0);
        nvn_be_set_tex_pool_n(8); nvn_be_reg_tex(2, &ok, NULL); nvn_be_reg_tex(3, &t, NULL);
        stream s = {0}; q_env(&s);
        rp_S.tex_base = 0; rp_S.tex_pool_n = 8;
        g_fprog.nent[1] = 1;
        g_fprog.ent[1][0] = (nvn_gpu_layout_ent){.cls=NVN_GPU_RES_TEX, .src_kind=NVN_RB_TEXP,
                                                .src_reg2=UINT16_MAX, .count=9, .access=NVN_GPU_ACC_R};
        g_fprog.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
        for (int i = 0; i < 10; ++i) q_draw(&s);
        end(&s);
        const uint64_t pool_id = g_vpool_id;
        for (int batch = 0; batch < 6; ++batch) {
            if (batch == 1) {
                if (!fault) { g_vpool_id = 0; nvn_be_alias_drop_pool(&g_vpool); }
                if (fault == 1) { fail_update = 1; map_tile(1, 1); }
                if (fault == 2) { g_tex_create_fail = 1; t.serial++; nvn_be_reg_tex(3, &t, NULL); }
            }
            if (batch == 5) fail_update = g_tex_create_fail = 0;
            const int draws = g_gdraws, attempts = updates;
            g_pool_bind_n = 0;
            submit1(&s); fake_complete(NVN_GPU_DONE_OK);
            CHECK(g_gdraws == draws + 10 && g_pool_bind_n == 10);
            nvn_gpu_pool_table table = g_pool_bind_n ? g_pool_bind_log[g_pool_bind_n-1].t : NULL;
            const int real = !batch || (fault && batch == 5);
            CHECK(table && table->views[2] && !!table->views[3] == real);
            CHECK(updates - attempts <= 2);   // 段首核对、补槽，不能每笔绘制都重试
        }
        if (!fault) CHECK(nvn_unimpl_count("sparse", "pool_slot") == 1 && nvn_unimpl_count("sparse", "pool_gone") == 1);
        else CHECK(!nvn_unimpl_count("sparse", "pool_slot"));
        g_vpool_id = pool_id; rp_S.tex_pool_n = 0; g_buf_cpu_auto = 0;
        nvn_be_pool_del(g_phys); pass_fresh();
    }
}

// 分别模拟另一张图销毁、物理池注销和满堆换页。旧页还在途时，换提交本身不能解开缺页锁存。
static void delayed_return(void) {
    for (int kind = 0; kind < 3; ++kind) {
        begin_without_phys();
        pool_t pa = {.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL, .mem=g_phys, .size=4*PAGE_BYTES}, pb = pa;
        pb.mem = g_phys + 4*PAGE_BYTES;
        nvn_be_pool_add_obj(&pa, pa.mem, pa.size); nvn_be_pool_add_obj(&pb, pb.mem, pb.size);
        tex_t t = image2d(10710, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 1024, 1, 1), other = t;
        other.serial++; other.mem += 8*PAGE_BYTES; other.off += 8*PAGE_BYTES;
        const int released = 3 - kind;
        heap_free = kind == 2 ? 3 : 4;
        for (int i = 0; i < heap_free; ++i) map_tile(i, 4 + i);
        if (kind != 2) {
            for (int i = 0; i < released; ++i) map_tile(8+i, i);
            CHECK(rp_tex_resolve(&other, &g_fake_cmd));
        }
        nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
        CHECK(g && !heap_free && nbind == (kind == 2 ? 3 : 4));
        seg_next();
        if (!kind) rp_res_tex_gone(other.serial);
        else if (kind == 1) nvn_be_pool_del_obj(&pa, pa.mem);
        else { map_tile(0, -1); map_tile(3, 7); }
        seg_next();
        const int staged = updates, reads = map_reads, before = nbind;
        CHECK(before == (kind == 1 ? 6 : 4));
        for (int i = 0; i < 3; ++i) seg_next();
        for (int i = 0; i < 100; ++i) CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g);
        CHECK(updates == staged && reads == map_reads && !heap_free);
        retire_pages(released);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && updates == staged + 1 && nbind == before + released);
        CHECK(!heap_free && binds[nbind-1].tile_x == 1 && binds[nbind-1].tile_y == 1);
        uint64_t gen;
        CHECK(!rp_test_sparse_gpu(&t, &gen) && gen == g_vgen && map_reads == reads);
        if (kind != 1) nvn_be_pool_del_obj(&pa, pa.mem);
        nvn_be_pool_del_obj(&pb, pb.mem);
        end_case();
    }
}

static void partial_heap(void) {
    for (int drop = 0; drop < 2; drop++) {
        begin_case();
        tex_t t = image2d(10400 + drop, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 1024, 1, 1);
        for (int i = 0; i < 4; i++) map_tile(i, i);
        heap_free = 3;
        nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
        CHECK(g && nbind == 3 && g_nup == 3 && nvn_unimpl_count("sparse", "bind_oom") == 1);
        const int reads = map_reads;
        int ready = 0;
        for (int i = 0; i < 100; i++) ready += rp_tex_resolve(&t, &g_fake_cmd) == g;
        CHECK(ready == 100 && updates == 1 && map_reads == reads && g_nup == 3);
        phys_write(1*PAGES, 0, 0x74, 1);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && updates == 1 && g_nup == 4 && g_up[3].first[0] == 0x74);
        NVNcopyRegion r = {512,512,0,32,32,1};
        CHECK(!rp_tex_resolve_copy(&t, &g_fake_cmd, 0, 0, &r, 1) && updates == 1);
        if (drop) { retire_pages(1); rp_sparse_phys_drop(1, PAGE_BYTES); }
        else { heap_free = 1; map_tile(3, 3); }
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) == g && nbind == 4 && updates == 2 && g_nup == 5);
        CHECK(g_up[4].x == 512 && g_up[4].y == 512 && g_up[4].first[0] == g_phys[3*PAGE_BYTES]);
        end_case();
    }
}

static void bind_errors(void) {
    tex_t t;
    begin_case();
    t = image2d(10100, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
    map_tile(0, 0);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && nbind == 1);
    map_tile(0, -1);
    fail_update = 1;
    CHECK(!rp_tex_resolve(&t, &g_fake_cmd) && nvn_unimpl_count("sparse", "bind_oom") == 1);
    fail_update = 0;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && updates == 3 && nbind == 2 && binds[1].flags == NVN_GPU_SPARSE_UNMAP);
    end_case();
    for (int reused = 0; reused < 2; ++reused) {
        begin_case();
        t = image2d(10101, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
        map_tile(0, 0);
        page_reply = reused ? NVN_GPU_SPARSE_REUSED : 0;
        CHECK(!rp_tex_resolve(&t, &g_fake_cmd) && !g_nup && nvn_unimpl_count("sparse", "unexpected_page") == 1);
        page_reply = NVN_GPU_SPARSE_NEW;
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) && updates == 2 && g_nup == 1);
        end_case();
    }
}

static void tail_ownership(void) {
    for (int change = 0; change < 4; change++) {
        begin_without_phys();
        host_tail = 2;
        tex_t d = image2d(10102, NVN_FORMAT_BPTC_UFLOAT, 512, 256, 3, 1);
        tex_t a = mk_tex(10103, 0, d.d.format, 256, 128, 1, 0);
        pool_t first = {.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL, .mem=g_phys, .size=sizeof g_phys}, next = first;
        nvn_be_pool_add_obj(&first, first.mem, first.size);
        map_tile(2, 4);
        CHECK(rp_tex_resolve_plain(&a, &g_fake_cmd));
        p_copy_t2t op = {.src=&a, .dst=&d, .has_dv=1, .dv={.set_levels=1,.base_level=1,.nlevels=1},
                         .sr={0,0,0,128,64,1}, .dr={0,0,0,128,64,1}};
        rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
        CHECK(g_nct == 1 && rp_test_sparse_gpu(&d, NULL) == 4 && !nvn_unimpl_count("sparse", "gpu_write_alias"));
        nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
        g_nup = g_ncap = 0;
        if (change == 3) {
            map_tile(2, -1);
            nvn_be_pool_del_obj(&first, first.mem);
            g_phys[4*PAGE_BYTES] = 0x5d;
            nvn_be_pool_add_obj(&next, next.mem, next.size);
        }
        map_tile(2, change == 1 ? 5 : 4);
        if (change == 2) phys_write(4*PAGES, 0, 0x99, 4);
        nvn_be_sub_begin();
        CHECK(rp_tex_resolve(&d, &g_fake_cmd));
        if (!change) CHECK(!g_nup && rp_test_sparse_gpu(&d, NULL) == 4);
        else {
            CHECK(g_nup == (change == 2 ? 1 : 2) && !rp_test_sparse_gpu(&d, NULL));
            CHECK(g_up[0].level == 1 && g_up[0].first[0] == (change == 1 ? 0xb1 : change == 2 ? 0x99 : 0x5d));
            if (change == 1) CHECK(g_up[1].level == 2 && g_up[1].first[0] == g_phys[5*PAGE_BYTES + 32768]);
        }
        end_case();
        nvn_be_pool_del_obj(change == 3 ? &next : &first, first.mem);
    }
}

static void boundary_copy(void) {
    for (int hole = 0; hole < 2; ++hole) {
        begin_case();
        if (hole) host_tail = 0;
        tex_t t = image2d(10104, NVN_FORMAT_RGBA_ASTC_8x8, 1536, 512, 1, 1);
        map_tile(0, 0);
        if (!hole) map_tile(1, 1);
        map_tile(2, 2);
        nvn_be_pool_add(g_pmem, sizeof g_pmem); g_buf_cpu_auto = 1;
        p_copy_b2t b = {.src=(uintptr_t)g_pmem, .tex=&t, .r={496,0,0,32,32,1}};
        rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
        CHECK(rp_test_sparse_gpu(&t, NULL) == (hole ? 1u : 3u));
        g_nup = g_ncap = 0;
        if (hole) {
            rp_test_sparse_budget = 0;   // 采样仍须给已写过的空洞尾格补零
            CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 1 && !g_cap[0].nz);
        }
        rp_op_copy_t2b(&g_fake_cmd, &b, NULL);
        CHECK(g_ntb == 1 && g_nup == hole);
        if (hole) CHECK(g_ncap == 1 && !g_cap[0].nz && g_cap[0].bytes == PAGE_BYTES &&
                        g_up[0].x == 512 && !g_up[0].y && g_up[0].w == 512 && g_up[0].h == 512);
        phys_write(2*PAGES, 0, 0x57, 4);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == hole + 1 && g_up[hole].x == 1024 && g_up[hole].first[0] == 0x57);
        end_case(); nvn_be_pool_del(g_pmem); g_buf_cpu_auto = 0;
    }
}

static void partial_tail(void) {
    begin_case();
    tex_t t = image2d(10105, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 2, 1);
    int page = 0;
    vmap(2*PAGES, 1, &page);
    nvn_be_pool_add(g_pmem, sizeof g_pmem); g_buf_cpu_auto = 1;
    p_copy_b2t b = {.src=(uintptr_t)g_pmem, .tex=&t, .has_view=1, .view={.set_levels=1,.base_level=1,.nlevels=1},
                    .r={0,0,0,32,32,1}};
    rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
    CHECK(g_nup == 2 && rp_test_sparse_gpu(&t, NULL) == 4);
    b.r.xoffset = 384;
    rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
    CHECK(g_nup == 2 && nvn_unimpl_count("sparse", "partial_tail_write") == 1);
    tex_t a = mk_tex(10106, 0, t.d.format, 512, 256, 1, 0);
    p_copy_t2t op = {.src=&a, .dst=&t, .has_dv=1, .dv=b.view, .sr={0,0,0,512,32,1}, .dr={0,0,0,512,32,1}};
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(!g_nct && nvn_unimpl_count("sparse", "partial_tail_write") == 2);
    g_nup = 0;
    rp_op_copy_t2b(&g_fake_cmd, &b, NULL);
    CHECK(g_ntb == 1 && !g_nup && rp_test_sparse_gpu(&t, NULL) == 4);
    // 保持首段地址，改变后面的段；同一组物理页在格内平移也会改变上传内容。
    page = 7; vmap(2*PAGES+2, 1, &page);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 1 && !rp_test_sparse_gpu(&t, NULL));
    vmap(2*PAGES+2, 1, &page);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 1);
    int move[2] = {-1, 7};
    vmap(2*PAGES+2, 2, move);
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 2);
    end_case(); nvn_be_pool_del(g_pmem); g_buf_cpu_auto = 0;
}

static void alias_and_drop(void) {
    for (int tail = 0; tail < 2; tail++) {
        begin_without_phys();
        tex_t t = image2d(10107, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 2, 1), other = t;
        other.serial++;
        other.mem = (uint8_t *)((uintptr_t)t.mem + 4*PAGE_BYTES);
        pool_t first = {.flags=NVN_MEMORY_POOL_FLAGS_PHYSICAL, .mem=g_phys, .size=sizeof g_phys}, next = first;
        nvn_be_pool_add_obj(&first, first.mem, first.size);
        map_tile(tail ? 2 : 0, 0); map_tile(tail ? 6 : 4, 0);
        CHECK(rp_tex_resolve(&other, &g_fake_cmd));
        nvn_be_pool_add(g_pmem, sizeof g_pmem);
        p_copy_b2t b = {.src=(uintptr_t)g_pmem, .tex=&t, .has_view=1, .view={.set_levels=1,.base_level=tail,.nlevels=1},
                        .r={0,0,0,32,32,1}};
        rp_op_copy_b2t(&g_fake_cmd, &b, NULL);
        CHECK(nvn_unimpl_count("sparse", "gpu_write_alias") == 1);
        map_tile(tail ? 2 : 0, -1); map_tile(tail ? 6 : 4, -1);
        nvn_be_pool_del_obj(&first, first.mem);
        g_phys[0] = 0x5d;
        nvn_be_pool_add_obj(&next, next.mem, next.size);
        map_tile(tail ? 2 : 0, 0);
        g_nup = 0;
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 1 && g_up[0].first[0] == 0x5d && !rp_test_sparse_gpu(&t, NULL));
        end_case(); nvn_be_pool_del(g_pmem); nvn_be_pool_del_obj(&next, next.mem);
    }
}

static void attachment_gates(void) {
    for (int depth = 0; depth < 2; depth++) {
        pass_fresh(); begin_case(); rp_state_reset();
        g_caps_extra |= NVN_GPU_CAP_DRAW_TEX;
        tex_t t = image2d(10700 + depth, NVN_FORMAT_RGBA8, 16384, 8192, 1, 1);
        tex_t color = mk_tex(10702, 0, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
        tex_t src = mk_tex(10703, 0x4000, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
        map_tile(0, 0);
        nvn_gpu_tex g = rp_tex_resolve(&t, &g_fake_cmd);
        CHECK(g && (g->d.usage & NVN_GPU_TEX_SPARSE) && !rp_sparse_blocked(&t));
        rp_test_sparse_zero(&t, &g_fake_cmd);
        CHECK(!whole_zero && nvn_unimpl_count("sparse", "whole_image_zero") == 1);
        rp_tex_mark_gpu_written(&t);
        CHECK(!(rp_tex_debug_state(t.serial) & 4) && nvn_unimpl_count("sparse", "whole_image_write") == 1);
        CHECK(!rp_tex_ensure_storage(&t, &g_fake_cmd) && !swaps);
        nvn_be_set_tex_pool_n(8); nvn_be_reg_tex(3, &src, NULL);
        p_set_rt set = {.n=1, .color={depth ? &color : &t}, .depth=depth ? &t : NULL};
        rp_pass_set_rt(&g_fake_cmd, &set);
        rp_op_clear_tex(&g_fake_cmd, &(p_clear_tex){.tex=&t, .r={0,0,0,4,4,1}, .mask=15}, NULL);
        CHECK(nvn_unimpl_count("sparse", "clear") == 1);
        if (depth) rp_pass_clear_ds(&g_fake_cmd, &(p_clear_ds){.depth_mask=1}, NULL);
        else rp_pass_clear_color(&g_fake_cmd, &(p_clear_color){.mask=15}, NULL);
        CHECK(nvn_unimpl_count("sparse", "clear") == 2);
        rp_op_draw_tex(&g_fake_cmd, &(p_draw_tex){.handle=3,.dst={0,0,8,8},.src={0,0,8,8}}, NULL);
        CHECK(nvn_unimpl_count("sparse", "draw") == 1 && nvn_unimpl_count("sparse", "attachment") == 1);
        rp_pass_prepare_draw(&g_fake_cmd, 15);
        CHECK(!rp_pass_begin(&g_fake_cmd) && nvn_unimpl_count("sparse", "attachment") == 2 && !g_npd);
        end_case();
    }
}
static void region_paths(void) {
    begin_case();
    tex_t t = image2d(10710, NVN_FORMAT_RGBA_ASTC_8x8, 512, 1536, 1, 3);
    tex_t plain = mk_tex(10711, 0, t.d.format, 512, 512, 1, 0);
    for (int i = 0; i < 9; ++i) map_tile(i, i);
    p_copy_t2t op = {.src=&plain,.dst=&t,.sr={0,0,0,32,32,1},.dr={0,512,1,32,512,1}};
    op.sr.height = 512;
    rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
    CHECK(g_nct == 1 && g_ct[0].dy == 1 && rp_test_sparse_gpu(&t, NULL) == (1u << 4));
    end_case();
    for (int path = 0; path < 4; path++) {
        begin_case();
        t = image2d(10712 + path, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 1024, 1, 2);
        map_tile(0, 0); map_tile(7, 7);
        rp_test_sparse_budget = PAGE_BYTES;
        nvn_be_pool_add(g_pmem, sizeof g_pmem); g_buf_cpu_auto = 1;
        CHECK(rp_tex_resolve_plain(&plain, &g_fake_cmd));
        g_nup = g_nbl = 0;
        const NVNcopyRegion hi = {512,512,1,32,32,1};
        if (path == 1) {
            rp_op_copy_t2b(&g_fake_cmd, &(p_copy_b2t){.tex=&t,.src=(uintptr_t)g_pmem,.r=hi}, NULL);
            CHECK(g_ntb == 1 && nbind == 1 && binds[0].layer == 1 && binds[0].tile_y == 1);
        } else {
            NVNcopyRegion lo = {0,0,0,path ? 16 : 32,32,1};
            op = (p_copy_t2t){.src=&t,.dst=&plain,.sr=hi,.dr=lo};
            if (path == 3) op = (p_copy_t2t){.src=&plain,.dst=&t,.sr=lo,.dr=hi};
            rp_op_copy_t2t(&g_fake_cmd, &op, NULL);
            if (!path) CHECK(g_nct == 1 && nbind == 1 && binds[0].layer == 1 && binds[0].tile_y == 1);
            else CHECK(g_nbl == 1 && rp_test_sparse_gpu(&t, NULL) == (path == 3 ? 128u : 0u));
        }
        CHECK(g_nup == 1 && g_up[0].layer == 1 && g_up[0].x == 512 && g_up[0].y == 512);
        end_case(); nvn_be_pool_del(g_pmem); g_buf_cpu_auto = 0;
    }
}
static void record_and_memo(void) {
    begin_case();
    tex_t t = image2d(10720, NVN_FORMAT_RGBA_ASTC_8x8, 1024, 512, 1, 1);
    map_tile(0, 0);
    record_failed = 1;
    CHECK(!rp_tex_resolve(&t, &g_fake_cmd) && nvn_unimpl_count("sparse", "tile_upload") == 1);
    uint64_t gen = 0;
    CHECK(!rp_test_sparse_gpu(&t, &gen) && !gen && g_nup == 1);
    record_failed = 0;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 2 && nbind == 1);
    CHECK(!rp_test_sparse_gpu(&t, &gen) && gen == g_vgen);
    record_failed = 1;
    rp_tex_copy_written(&g_fake_cmd, &t, 0, 0, &(NVNcopyRegion){0,0,0,32,32,1});
    CHECK(!rp_test_sparse_gpu(&t, NULL) && nvn_unimpl_count("sparse", "copy_failed") == 1);
    record_failed = 0;
    nvn_be_set_tex_pool_n(8); nvn_be_reg_tex(3, &t, NULL);
    rp_view_pin_begin();
    const uint8_t dtt = NVN_TEXTURE_TARGET_2D + 1;
    nvn_gpu_view v = rp_view_by_id_decl(3, dtt, 0, 0, &g_fake_cmd, NULL);
    struct rp_view_track tr = {0};
    rp_view_track_begin();
    CHECK(v && rp_view_by_id_decl(3, dtt, 0, 0, &g_fake_cmd, NULL) == v);
    CHECK(!rp_view_track_end(&tr));
    map_tile(0, 2);
    CHECK(rp_view_by_id_decl(3, dtt, 0, 0, &g_fake_cmd, NULL) == v && g_nup == 3 && g_up[2].first[0] == g_phys[2*PAGE_BYTES]);
    phys_write(2*PAGES, 0, 0xbc, 1);
    CHECK(rp_view_by_id_decl(3, dtt, 0, 0, &g_fake_cmd, NULL) == v && g_nup == 4 && g_up[3].first[0] == 0xbc);
    rp_view_pin_end();
    // 只在 GPU 接管时取一次客体基线。重复 GPU 写不能重新取样、吞掉尚待核对的 CPU 写。
    const int before = g_spc.copy_calls;
    rp_tex_copy_written(&g_fake_cmd, &t, 0, 0, &(NVNcopyRegion){0,0,0,32,32,1});
    CHECK(rp_test_sparse_gpu(&t, &gen) == 1 && g_spc.copy_calls == before + 1);
    rp_tex_copy_written(&g_fake_cmd, &t, 0, 0, &(NVNcopyRegion){0,0,0,32,32,1});
    CHECK(g_spc.copy_calls == before + 1);
    // CPU 上传录制失败，必须保留上次已发布的所有权和代号，重试成功再计覆盖。
    phys_write(2*PAGES, 0, 0x66, 1);
    uint64_t old = gen;
    record_failed = 1;
    CHECK(!rp_tex_resolve(&t, &g_fake_cmd) && rp_test_sparse_gpu(&t, &gen) == 1 && gen == old);
    CHECK(!nvn_unimpl_count("sparse", "gpu_tile_cpu_overwrite"));
    record_failed = 0;
    CHECK(rp_tex_resolve(&t, &g_fake_cmd) && g_nup == 6 && g_up[5].first[0] == 0x66);
    CHECK(!rp_test_sparse_gpu(&t, NULL) && nvn_unimpl_count("sparse", "gpu_tile_cpu_overwrite") == 1);
    end_case();
}

static void reclaim_sparse(void) {
    rp_tex_reclaim_every = 1; rp_tex_reclaim_clock = RC_T0; rp_tex_reclaim_idle_ms = 1000;
    begin_case();
    tex_t d = mk_tex(10109, 0, NVN_FORMAT_R8, 4096, 1, 1, NVN_TEXTURE_FLAGS_LINEAR);
    nvn_be_tex_init(&d);
    CHECK(rp_tex_resolve(&d, &g_fake_cmd));
    tex_t big = image2d(10110, NVN_FORMAT_RGBA_ASTC_8x8_SRGB, 8192, 8192, 12, 68);
    map_tile(0, 0);
    CHECK(rp_tex_resolve(&big, &g_fake_cmd) && nbind == 1);
    int releases = g_tex_releases;
    g_ma_ok = 1; g_ma_total = 8ull << 30; g_ma_avail = 6ull << 30;
    g_flag_reclaim_mb = -1; g_flag_budget_pm = 125;
    rp_tex_reclaim_clock += 3*RC_S; seg_next();
    CHECK(g_tex_releases == releases);
    // 64 KiB 尾部 + 64 KiB 元数据 + 一个常驻页。预算压到 192 KiB，另有 4 KiB 才应超额。
    g_ma_total = (3ull*PAGE_BYTES / 125 + 1) * 1000;
    g_ma_avail = g_ma_total; g_flag_reclaim_mb = 0;
    rp_tex_reclaim_clock += 3*RC_S; seg_next();
    CHECK(g_tex_releases == releases + 1);
    g_ma_ok = 0; g_flag_reclaim_mb = g_flag_budget_pm = -1;
    rp_tex_reclaim_idle_ms = NVN_RECLAIM_IDLE_MS; rp_tex_reclaim_every = NVN_RECLAIM_EVERY; rp_tex_reclaim_clock = 0;
    end_case();
}

int main(void) {
    setenv("T_VIEW_MEMO", "1", 1);
    record_and_memo();
    region_paths();
    attachment_gates();
    chunk_dirty();
    pass_recheck();
    mapping_scope();
    slot_recovery();
    slot_first_use();
    slot_draws();
    delayed_return();
    copy_after_budget();
    partial_heap();
    bind_errors();
    tail_ownership();
    boundary_copy();
    partial_tail();
    alias_and_drop();
    reclaim_sparse();
    diff_and_budget();
    resident_budget();
    copies();
    ownership();
    tails();
    route();
    small_route();
    printf("%s t_nvn_sparse_core：%d 项检查，%d 项红\n", g_fail ? "✗" : "✓", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
