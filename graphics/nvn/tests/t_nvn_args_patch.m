// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 参数块「只换了统一缓冲」就打补丁、不整块重编（encode_args_ / args_ubo_patchable，照 nxnative adaff735，MIT；11-13 能耗性能线）。直接包含生产 nvn_mtl.m，走生产 state_op / encode_args。
// 期望按构造写死：片元着色器两项绑定 cb0（参数 0）+ 界长表（参数 1，NVN_RB_UBOLEN），池 64 KB：
//   ① cb0 = 池头 4096 字节，整块编：整块 +1；参数 0 = 池头的 GPU 地址 A，界长表 4096 / 16 = 256
//   ② OP_BIND_UBO 把 cb0 换到池头 + 8192、512 字节：打补丁 +1、整块 +0；参数 0 = A + 8192，界长表 512 / 16 = 32（随新绑定重算）
//   ③ 什么都不变再编：复用 +1，参数块就是 ② 那一块
//   ④ 对照：同一状态强制整块重编（args_dirty_all），参数 0 与界长表与 ② 补出来的逐位相同
//   ⑤ 白名单外的着色器（多一项 TEXU：句柄从统一缓冲里读）换 cb0：整块 +1、打补丁 +0
//   ⑥ 换 cb0 的同时换了贴图绑定（g_args_dirty）：整块 +1、打补丁 +0
//   ⑦ DRV0 / DRV2 缓存；⑧ PUSH 同值去重仍打补丁、改值整块；⑨ TEXP 池表安定时打补丁，池快照代号 / 渲染写代号前进、钉住条目待回查时整块；
//   ⑩ pool_gpu_settled 逐条（pool_gpu 开头每一步有活都判没安定）
// 反证：args_ubo_patchable 恒返回 0 → ② 打补丁 +0、整块 +1（红）；补丁不重算界长表 → ② 界长表仍 256（红）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <sys/mman.h>
static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static NvShader *cb_shader(int extra_kind) {
    NvShader *sh = [NvShader new]; sh->stage = 1; sh->arg_len = 24; strcpy(sh->key, "t_args_patch");
    sh->rf.nb = extra_kind ? 3 : 2; sh->rf.b = calloc(3, sizeof *sh->rf.b);
    sh->rf.b[0].kind = NVN_RB_CBUF; sh->rf.b[0].reg = 0; sh->rf.b[0].aid = 0;
    sh->rf.b[1].kind = NVN_RB_UBOLEN; sh->rf.b[1].aid = 1;
    if (extra_kind) { sh->rf.b[2].kind = extra_kind; sh->rf.b[2].reg = 1; sh->rf.b[2].aid = 2; }
    return sh;
}
static uint64_t slot(NvShader *sh, int i) { return ((const uint64_t *)((const uint8_t *)sh->ab_buf.contents + sh->ab_off))[i]; }
static uint32_t table_word(uint64_t g, int index) {
    for (NSArray *list in @[g_sub_arenas, g_arenas]) for (NvArena *a in list) if (g >= a->gpu && g < a->gpu + a->len) return ((const uint32_t *)(a->cpu + (g - a->gpu)))[index];
    REQUIRE(!"界长表地址不在任何暂存块里"); return 0;
}
static uint32_t table_at(NvShader *sh, int index) { return table_word(slot(sh, 1), index); }
static float bias_at(NvShader *sh) { uint32_t w = table_word(slot(sh, 2), 3); float f; memcpy(&f, &w, 4); return f; }
static uint32_t table0(NvShader *sh) { return table_at(sh, 0); }
static void bind_cb0(uint64_t addr, uint64_t size) { p_bind_buf b = {1, 0, addr, size}; state_op(OP_BIND_UBO, &b, sizeof b); }
static void fixed_records(void) {
    state_reset();
    // Each fixed record has a different byte count. A rebind must not
    // dirty the pipeline, nor should padding beyond the record be read.
    void *slots[]={&S.blend[0],&S.color,&S.chmask,&S.ms,&S.poly,&S.ds};
    const size_t bytes[]={8,4,4,10,4,8};
    for (int k=0; k<6; k++) {
        p_bind_state b={.kind=k};
        memcpy(b.bytes,slots[k],bytes[k]);
        b.bytes[bytes[k]-1]^=1;
        g_dss_dirty=g_pso_dirty=0;
        state_op(OP_BIND_STATE,&b,sizeof b+8);
        VERIFY(!memcmp(slots[k],b.bytes,bytes[k]) && g_pso_dirty==(k!=5) && g_dss_dirty==(k==5),
               "fixed state kind %d, including final byte and dirty class",k);
        g_dss_dirty=g_pso_dirty=0; b.bytes[bytes[k]]=29;
        state_op(OP_BIND_STATE,&b,sizeof b+8);
        VERIFY(!g_dss_dirty && !g_pso_dirty,"same fixed state kind %d ignores trailing bytes",k);
    }
    uint64_t word=9;
    struct { p_bind_tex1 one; uint64_t ptr; } r={{1,7|BIND_TEX1_AT,42,17,23},(uintptr_t)&word};
    state_op(OP_BIND_TEX1,&r,sizeof r+8);
    VERIFY(S.tex[1][7]==26,"patchable slot uses current word and keeps a zero sampler");
    g_args_dirty[1]=0; state_op(OP_BIND_TEX1,&r,sizeof r+8);
    VERIFY(!g_args_dirty[1],"same patched handle leaves arguments clean");
    word=(uint64_t)3<<20; state_op(OP_BIND_TEX1,&r,sizeof r+8);
    VERIFY(g_args_dirty[1] && S.tex[1][7]==(17ull | (26ull<<20)),"re-read patch and both pool bases");
    for (unsigned n=1; n<=5; n++) {
        p_bind_handles h={.stage=1,.first=32-n,.n=n,.h={1,2,3,4,5}};
        uint32_t op[]={OP_BIND_TEX,OP_BIND_IMG,OP_BIND_SAMP};
        uint64_t *tables[]={S.tex[1],S.img[1],S.samp[1]};
        for (int i=0; i<3; i++) {
            h.h[n-1]=77+n+i;
            state_op(op[i],&h,sizeof h+8);
            g_args_dirty[1]=0; state_op(op[i],&h,sizeof h+8);
            VERIFY(!g_args_dirty[1] && !memcmp(tables[i]+h.first,h.h,n*8),"handle table %d count %u",i,n);
            h.h[n-1]^=1; state_op(op[i],&h,sizeof h+8);
            VERIFY(g_args_dirty[1] && tables[i][31]==h.h[n-1],"last changed handle %d count %u",i,n);
        }
    }
    p_bind_handles h={.stage=0,.first=2,.n=1,.defer=1,.src=(uintptr_t)&word};
    p_bind_pool_bases bases={7,9}; memcpy(h.h+1,&bases,sizeof bases);
    word=5; state_op(OP_BIND_TEX,&h,sizeof h+8);
    word=6; state_op(OP_BIND_TEX,&h,sizeof h+8);
    VERIFY(S.tex[0][2]==13,"deferred range refreshed even for one entry");
    p_bind_vbuf_single vb={.first=14,.size=512,.addr=0x400000001ull};
    state_op(OP_BIND_VBUF,&vb,sizeof vb+8);
    VERIFY(S.vbuf[14].address==vb.addr && S.vbuf[14].size==vb.size,"compact vertex binding");
    p_bind_vbuf list={.first=13,.n=2,.r={{42,10},{53,20}}};
    state_op(OP_BIND_VBUF,&list,sizeof list+8);
    VERIFY(S.vbuf[13].address==42 && S.vbuf[14].address==53 && S.vbuf[14].size==20,"full vertex bindings");
    p_bind_vstream streams={.n=2,.st={{.stride=16},{.stride=32}}};
    state_op(OP_BIND_VSTREAM,&streams,sizeof streams+8); g_pso_dirty=0;
    streams.n=1; state_op(OP_BIND_VSTREAM,&streams,sizeof streams+8);
    VERIFY(g_pso_dirty && S.nstream==1,"a shorter stream list with an identical prefix changes the pipeline");
    p_bind_buf store={.stage=2,.index=15,.addr=15,.size=128};
    g_args_dirty[2]=g_args_ubo[2]=0; state_op(OP_BIND_SSBO,&store,sizeof store+8);
    VERIFY(g_args_dirty[2] && !g_args_ubo[2] && S.ssbo[2][15].size==128,"storage binding invalidates all arguments, not only uniforms");
    state_reset(); args_dirty_all();
}

static void sampler_modes(void) {
    int old = g_red_emu;
    const int positions[] = {0, 63, 64, 71};
    for (int j = 0; j < 4; ++j) {
        int i = positions[j], sid = 150+j;
        NvShader *fs = [NvShader new]; fs->stage = 1;
        fs->rf.nb = i+1; fs->rf.b = calloc(i+1, sizeof *fs->rf.b); REQUIRE(fs->rf.b);
        fs->rf.b[i] = (nvn_rbind){.kind=NVN_RB_SAMPI, .reg=sid};
        samp_par sp = {.minf=1,.magf=1,.reduction=1,.lod_max=10,.aniso=1};
        nvn_be_reg_samp(sid,&sp);
        g_red_emu = 0;
        VERIFY(se_need(fs,1) == 0, "原生归约不模拟，绑定 %d",i);
        g_red_emu = 1;
        VERIFY(se_need(fs,1) == SE_RD, "同一描述符需要模拟归约，绑定 %d",i);
        sp.reduction = 0; sp.ws = 5; sp.border[1] = 0.25f;
        nvn_be_reg_samp(sid,&sp);
        g_red_emu = 0;
        VERIFY(se_need(fs,1) == SE_RD,"同号重登记自定义边框，绑定 %d",i);
        sp.ws = 1; nvn_be_reg_samp(sid,&sp);
        VERIFY(!se_need(fs,1),"同号重登记普通采样器，绑定 %d",i);
    }
    g_red_emu = old;
}

int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
    setenv("DM_NVN_ENC_THREAD", "0", 0); setenv("DM_PRESENT_LINK", "0", 1);
    mtl_init(); fixed_records(); arena_begin();
    size_t psz = 65536; uint8_t *pool = mmap(NULL, psz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); REQUIRE(pool != MAP_FAILED);
    nvn_be_pool_add(pool, psz);
    NvShader *sh = cb_shader(0);
    uint64_t e0 = g_stat_args_enc, p0 = g_stat_args_patch, r0 = g_stat_args_reuse;
    bind_cb0((uint64_t)(uintptr_t)pool, 4096); args_dirty_all(); encode_args(nil, sh, 1, 0);
    uint64_t A = slot(sh, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && table0(sh) == 256, "① 整块编：整块 +%llu（期望 1）、界长表 %u（期望 256）", (unsigned long long)(g_stat_args_enc - e0), table0(sh));
    if (rec_on() && !g_m3) {
        // The encoder thread only sees published blocks. Reading the open block
        // after these writes measures actual table commands, not a hit counter.
        rec_publish();
        enc_r_args(nil, MTLRenderStageFragment, A, 8);
        REQUIRE(g_rb_cur && g_rb_cur->n == 1);
        enc_r_args(nil, MTLRenderStageFragment, A, 8);
        VERIFY(g_rb_cur->n == 1, "⑭ 相同片元表地址只录一次");
        enc_r_args(nil, MTLRenderStageFragment, A, 9);
        enc_r_args(nil, MTLRenderStageFragment, A+256, 8);
        int n = g_rb_cur->n;
        VERIFY(n == 3 && g_rb_cur->r[n-1].op == RO_T_ADDR &&
               g_rb_cur->r[n-1].a[1] == A+256 && g_rb_cur->r[n-1].a[2] == 8,
               "⑭a 槽号、地址各自参与比对");
        geo_lane(0);
        enc_r_args(nil, MTLRenderStageFragment, A+256, 8);
        VERIFY(g_rb_cur->n == n+1, "⑭b 换录制通道后必须重新写入");
        n = g_rb_cur->n;
        int cache = g_vbuf_cache; g_vbuf_cache = 0;
        enc_r_args(nil, MTLRenderStageFragment, A+256, 8);
        enc_r_args(nil, MTLRenderStageFragment, A, 8);
        g_vbuf_cache = cache;
        enc_r_args(nil, MTLRenderStageFragment, A+256, 8);
        VERIFY(g_rb_cur->n == n+3, "⑭c 禁用缓存的写也要更新或废弃旧记录");
        args_dirty_all(); encode_args(nil, sh, 1, 0);
    }
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 8192, 512); encode_args(nil, sh, 1, 0);
    VERIFY(g_stat_args_patch == p0 + 1 && g_stat_args_enc == e0, "② 只换 cb0：打补丁 +%llu、整块 +%llu（期望 1 / 0）", (unsigned long long)(g_stat_args_patch - p0), (unsigned long long)(g_stat_args_enc - e0));
    uint64_t s0 = slot(sh, 0); uint32_t t2 = table0(sh);
    VERIFY(s0 == A + 8192 && t2 == 32, "② 补出来的参数 0 = A + 8192（实差 %lld）、界长表 %u（期望 32）", (long long)(s0 - A), t2);
    r0 = g_stat_args_reuse; id<MTLBuffer> b2 = sh->ab_buf; size_t o2 = sh->ab_off;
    encode_args(nil, sh, 1, 0);
    VERIFY(g_stat_args_reuse == r0 + 1 && sh->ab_buf == b2 && sh->ab_off == o2, "③ 不变再编：复用 +%llu（期望 1）、仍是 ② 那一块", (unsigned long long)(g_stat_args_reuse - r0));
    args_dirty_all(); encode_args(nil, sh, 1, 0);
    VERIFY(slot(sh, 0) == s0 && table0(sh) == t2, "④ 同状态整块重编：参数 0 %s、界长表 %u（与 ② 补出来的 %u 比）", slot(sh, 0) == s0 ? "相同" : "不同", table0(sh), t2);
    NvShader *tu = cb_shader(NVN_RB_TEXU);
    bind_cb0((uint64_t)(uintptr_t)pool, 4096); args_dirty_all(); encode_args(nil, tu, 1, 0);
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 4096, 4096); encode_args(nil, tu, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0, "⑤ 白名单外（带 TEXU）换 cb0：整块 +%llu、打补丁 +%llu（期望 1 / 0）", (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    encode_args(nil, sh, 1, 0);   // sh 回到当前状态
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 16384, 256); g_args_dirty[1] = 1; encode_args(nil, sh, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0 && slot(sh, 0) == A + 16384, "⑥ 换 cb0 同时别的绑定也变：整块 +%llu、打补丁 +%llu（期望 1 / 0）、参数 0 = A + 16384", (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    // ⑪ 只换一槽时另一槽仍直读原池。按两个槽的不同界长核对，不允许复制到新块后把未重算的界长放大。
    {
        NvShader *pair = cb_shader(NVN_RB_CBUF); pair->rf.b[2].reg = 9;
        p_bind_buf ninth = {1, 9, (uint64_t)(uintptr_t)pool + 32768, 1024};
        state_op(OP_BIND_UBO, &ninth, sizeof ninth);
        args_dirty_all(); encode_args(nil, pair, 1, 0);
        uint64_t first9 = slot(pair, 2);
        VERIFY(pair->ab_direct == (1u | (1u << 9)) && table_at(pair, 9) == 64, "⑪ 两个槽都可原位直读");
        VERIFY(first9 == A + 32768 && table0(pair) == 16, "⑪a 两槽直读同一个池的不同位置");
        bind_cb0((uint64_t)(uintptr_t)pool, 128);
        VERIFY(g_args_ubo[1] == 1, "⑪b 换 cb0 只标槽 0");
        encode_args(nil, pair, 1, 0);
        VERIFY(slot(pair, 0) == A && table0(pair) == 8 && slot(pair, 2) == first9,
               "⑪c 换 cb0，界长重算，cb9 仍指向原位置");
        ninth.addr += 2048; state_op(OP_BIND_UBO, &ninth, sizeof ninth);
        VERIFY(g_args_ubo[1] == (1u << 9), "⑪d 换 cb9 只标槽 9");
        bind_cb0((uint64_t)(uintptr_t)pool + 34816, 512);
        VERIFY(g_args_ubo[1] == (1u | (1u << 9)), "⑪e 补丁前两次换槽要累加");
        encode_args(nil, pair, 1, 0);
        VERIFY(slot(pair, 0) == A + 34816 && slot(pair, 2) == A + 34816 && table0(pair) == 32, "⑪f 两个槽都更新");
        ubd_dirty(ninth.addr + 512, ninth.addr + 1024);
        VERIFY(g_args_ubo[1] == (1u << 9), "⑪g 延后写与 cb0 恰好相邻，只影响 cb9");
        ubd_dirty(ninth.addr + 512, ninth.addr + 1024);
        VERIFY(g_args_ubo[1] == (1u << 9), "⑪g1 相同区间重复写保留待更新位");
        encode_args(nil, pair, 1, 0);
        VERIFY(!g_args_ubo[1], "⑪g2 修补完成清空待更新位");
        ubd_dirty(ninth.addr + 512, ninth.addr + 1024);
        VERIFY(g_args_ubo[1] == (1u << 9), "⑪g3 修补后再写相同区间也须重查");
        ubd_dirty(ninth.addr + 504, ninth.addr + 520);
        VERIFY(g_args_ubo[1] == (1u | (1u << 9)), "⑪h 延后写与两个绑定相交，两个槽都受影响");
        encode_args(nil, pair, 1, 0);
        // 画幅副本有效长度只有 80 字节，原绑定有 1024 字节。改另一个槽不能把界长 5 放回 64。
        int saved = g_wd; g_wd = 1;
        g_wd_gpu[1][9] = A + 4096; g_wd_last[1][9].len = 80;
        args_dirty_all(); encode_args(nil, pair, 1, 0);
        VERIFY(pair->ab_direct == 1 && slot(pair, 2) == A + 4096 && table_at(pair, 9) == 5, "⑪i 改写副本不记成直读");
        bind_cb0((uint64_t)(uintptr_t)pool, 96); encode_args(nil, pair, 1, 0);
        VERIFY(slot(pair, 0) == A && table0(pair) == 6 && slot(pair, 2) == A + 4096 && table_at(pair, 9) == 5,
               "⑪j 改另一个槽之后，短副本的界长仍为 5");
        g_wd_gpu[1][9] = 0; g_wd_last[1][9].len = 0; g_wd = saved;
        bind_cb0((uint64_t)(uintptr_t)pool + 16384, 256); args_dirty_all();
        encode_args(nil, sh, 1, 0);
    }
    // ⑫ 只在 UV 变换关闭时复用常驻零表。只读已绑定采样器的偏置表不随统一缓冲改变。
    {
        NvShader *uv = cb_shader(NVN_RB_UVX);
        for (int mode = 0; mode < 4; mode++) {
            NvShader *stage = mode < 3 ? uv : cb_shader(NVN_RB_LB);
            g_wd_uvx = mode == 1; g_wd_uvext = mode == 2 ? 1.25f : 0;
            bind_cb0((uint64_t)(uintptr_t)pool, 256);
            args_dirty_all(); encode_args(nil, stage, 1, 0);
            uint64_t old_table = slot(stage, 2);
            e0 = g_stat_args_enc; p0 = g_stat_args_patch;
            bind_cb0((uint64_t)(uintptr_t)pool + 4096, 512);
            encode_args(nil, stage, 1, 0);
            int fixed = mode == 0 || mode == 3;
            VERIFY(g_stat_args_patch == p0 + fixed && g_stat_args_enc == e0 + !fixed &&
                   slot(stage, 0) == A + 4096 && table0(stage) == 32 && old_table && slot(stage, 2) == old_table,
                   "⑫ 辅助表档 %d，补丁期望 %d、实 %llu，整块 %llu", mode, fixed,
                   (unsigned long long)(g_stat_args_patch-p0), (unsigned long long)(g_stat_args_enc-e0));
        }
        g_wd_uvx = 0; g_wd_uvext = 0;
    }
    // ⑬ 取非零偏置，验证重用的是本遍的实际表。改采样器、重登记、读统一缓冲里的句柄都不能沿用它。
    {
        NvShader *stage = cb_shader(NVN_RB_LB);
        stage->arg_len = 32; stage->rf.nb = 4;
        stage->rf.b = realloc(stage->rf.b, 4 * sizeof *stage->rf.b); REQUIRE(stage->rf.b);
        stage->rf.b[3] = (nvn_rbind){.kind=NVN_RB_SAMP, .aid=3, .reg=6};
        int old_emu = g_lb_emu; g_lb_emu = 1;
        samp_par a = {.lod_bias=0.5f}, b = {.lod_bias=1.25f};
        nvn_be_reg_samp(104,&a); nvn_be_reg_samp(105,&b);
        p_bind_handles sampler = {.stage=1, .first=6, .n=1};
        sampler.h[0] = 104ull << 20;
        state_op(OP_BIND_SAMP, &sampler, sizeof sampler);
        args_dirty_all(); encode_args(nil,stage,1,0);
        uint64_t tab = slot(stage,2); VERIFY(bias_at(stage) == 0.5f, "⑬ 前置：实际偏置 0.5");
        p0 = g_stat_args_patch; e0 = g_stat_args_enc;
        bind_cb0((uint64_t)(uintptr_t)pool+256,128); encode_args(nil,stage,1,0);
        VERIFY(g_stat_args_patch == p0+1 && g_stat_args_enc == e0 && slot(stage,2) == tab &&
               slot(stage,0) == A+256 && table0(stage) == 8, "⑬ 仅换常量，非零偏置表不动");
        e0 = g_stat_args_enc;
        sampler.h[0] = 105ull << 20; state_op(OP_BIND_SAMP,&sampler,sizeof sampler);
        bind_cb0((uint64_t)(uintptr_t)pool,128); encode_args(nil,stage,1,0);
        VERIFY(slot(stage,2) != tab && bias_at(stage) == 1.25f && g_stat_args_enc == e0+1,"⑬a 换采样器重编");
        tab = slot(stage,2); e0 = g_stat_args_enc; nvn_be_reg_samp(105,&a);
        bind_cb0((uint64_t)(uintptr_t)pool+512,128); encode_args(nil,stage,1,0);
        VERIFY(slot(stage,2) != tab && bias_at(stage) == 0.5f && g_stat_args_enc == e0+1,"⑬b 同号重登记重编");
        stage->rf.b[3].kind = NVN_RB_SAMPU; stage->ab_patch = 0;
        VERIFY(!args_ubo_patchable(stage),"⑬c 常量里读采样器不复用");
        g_lb_emu = old_emu;
    }
    // ⑦ DRV0 / DRV2 驱动常量段按暂存代号缓存：SSBO/句柄未变时强制重编直接复用原 GPU 指针，变更或换暂存代号时立刻失效重建
    NvShader *ds = [NvShader new]; ds->stage = 1; ds->arg_len = 16; strcpy(ds->key, "t_drv_cache");
    ds->rf.nb = 2; ds->rf.b = calloc(2, sizeof *ds->rf.b);
    ds->rf.b[0].kind = NVN_RB_DRV0; ds->rf.b[0].aid = 0; ds->rf.drv_read[0] = 1;
    ds->rf.b[1].kind = NVN_RB_DRV2; ds->rf.b[1].aid = 1; ds->rf.drv_read[2] = 1;
    uint64_t h0 = g_drv_cache_hits;
    args_dirty_all(); encode_args(nil, ds, 1, 0);
    uint64_t d0 = slot(ds, 0), d2 = slot(ds, 1);
    VERIFY(g_drv_cache_hits == h0 && d0 && d2, "⑦a 首次编 DRV0/DRV2：未命中缓存（+%llu）、地址非空", (unsigned long long)(g_drv_cache_hits - h0));
    h0 = g_drv_cache_hits;
    args_dirty_all(); encode_args(nil, ds, 1, 0);
    VERIFY(g_drv_cache_hits == h0 + 2 && slot(ds, 0) == d0 && slot(ds, 1) == d2, "⑦b 绑定未变强制重编：命中缓存 +%llu（期望 2）、复用同一 DRV0/DRV2 地址", (unsigned long long)(g_drv_cache_hits - h0));
    S.ssbo[1][0].addr = (uint64_t)(uintptr_t)pool; S.ssbo[1][0].size = 256; S.tex[1][0] = 42;
    h0 = g_drv_cache_hits;
    args_dirty_all(); encode_args(nil, ds, 1, 0);
    uint64_t d0_new = slot(ds, 0), d2_new = slot(ds, 1);
    VERIFY(g_drv_cache_hits == h0 && d0_new != d0 && d2_new != d2, "⑦c SSBO 与句柄变更后重编：缓存失效（+%llu）、分配新 DRV0/DRV2 地址", (unsigned long long)(g_drv_cache_hits - h0));
    arena_begin(); h0 = g_drv_cache_hits;
    args_dirty_all(); encode_args(nil, ds, 1, 0);
    VERIFY(g_drv_cache_hits == h0, "⑦d 换暂存代号（arena_begin）后重编：缓存失效（+%llu）", (unsigned long long)(g_drv_cache_hits - h0));
    // ⑧ 带 NVN_RB_PUSH / NVN_RB_TEXP 的着色器只换 cb0 走打补丁；同名 push 重复写入不脏 g_args_dirty；改 push 或 g_psnap_gen 前进时退回整块重编
    NvShader *ps = cb_shader(NVN_RB_PUSH); ps->rf.b[2].reg = 0;
    uint32_t pv1[4] = {1, 2, 3, 4}, pv2[4] = {5, 6, 7, 8};
    p_push_const_ptr pp = {.compute = 0, .slot = 0, .offset = 0, .size = sizeof pv1, .data = (uint64_t)(uintptr_t)pv1};
    state_op(OP_PUSH_CONST_PTR, &pp, sizeof pp);
    bind_cb0((uint64_t)(uintptr_t)pool, 4096); args_dirty_all(); encode_args(nil, ps, 1, 0);
    uint64_t push_ptr = slot(ps, 2);
    // 重复写相同 push 字节：不脏 g_args_dirty，再换 cb0 仍走打补丁
    state_op(OP_PUSH_CONST_PTR, &pp, sizeof pp);
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 4096, 512); encode_args(nil, ps, 1, 0);
    VERIFY(g_stat_args_patch == p0 + 1 && g_stat_args_enc == e0 && slot(ps, 2) == push_ptr && slot(ps, 0) == A + 4096,
           "⑧a PUSH 着色器（同值 push + 换 cb0）：打补丁 +%llu、整块 +%llu（期望 1 / 0）、push 槽位保持不变",
           (unsigned long long)(g_stat_args_patch - p0), (unsigned long long)(g_stat_args_enc - e0));
    // 写不同 push 字节：脏 g_args_dirty，退回整块重编并更新 push 槽位
    pp.data = (uint64_t)(uintptr_t)pv2; state_op(OP_PUSH_CONST_PTR, &pp, sizeof pp);
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 8192, 512); encode_args(nil, ps, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0 && slot(ps, 2) != push_ptr,
           "⑧b PUSH 着色器（新值 push + 换 cb0）：整块 +%llu、打补丁 +%llu（期望 1 / 0）、push 槽位更新",
           (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    // ⑨ 带 NVN_RB_TEXP（贴图池）的着色器：池建表并完成首次 pool_seen_scan 后只换 cb0 走打补丁；g_psnap_gen 或 g_ser_gen 前进时退回整块重编
    NvShader *tp = cb_shader(NVN_RB_TEXP); tp->rf.pool = 1; tp->rf.b[2].dtt = (uint8_t)MTLTextureType2D; tp->rf.b[2].dpf = NVN_DPF_FLOAT;
    bind_cb0((uint64_t)(uintptr_t)pool, 4096); args_dirty_all(); encode_args(nil, tp, 1, 0);   // 建表 0（g_ptab_any 0→1）
    args_dirty_all(); encode_args(nil, tp, 1, 0);   // 同步 pool_seen_scan（g_seen_sub / g_seen_ser）
    uint64_t pool_ptr = slot(tp, 2);
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 4096, 512); encode_args(nil, tp, 1, 0);
    VERIFY(g_stat_args_patch == p0 + 1 && g_stat_args_enc == e0 && slot(tp, 2) == pool_ptr,
           "⑨a TEXP 贴图池着色器只换 cb0：打补丁 +%llu、整块 +%llu（期望 1 / 0）、池地址不变",
           (unsigned long long)(g_stat_args_patch - p0), (unsigned long long)(g_stat_args_enc - e0));
    g_psnap_gen++;
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 8192, 512); encode_args(nil, tp, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0,
           "⑨b TEXP 池快照代号前进后换 cb0：整块 +%llu、打补丁 +%llu（期望 1 / 0）",
           (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    if (!g_seen_buf) g_seen_buf = [g_dev newBufferWithLength:POOL_SEEN_WORDS * 4 options:MTLResourceStorageModeShared];
    g_seen_sub = g_sub_serial; g_seen_ser = g_ser_gen;
    g_ser_gen++;   // 模拟贴图升级或未写目标刚被渲染遍写入：不能跳过 pool_gpu()
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 12288, 512); encode_args(nil, tp, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0,
           "⑨c TEXP 在 g_ser_gen 前进后换 cb0：不跳过 pool_gpu（整块 +%llu、打补丁 +%llu，期望 1 / 0）",
           (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    // ⑨d 钉住时退役的条目待回查（g_pin_has_new）时换 cb0：pool_gpu 有活要做，不能走打补丁跳过它（整块 +1、打补丁 +0）
    VERIFY(pool_gpu_settled(), "⑨d 前置：⑨c 整块重编后池表已安定");
    atomic_store(&g_pin_has_new, 1);
    e0 = g_stat_args_enc; p0 = g_stat_args_patch;
    bind_cb0((uint64_t)(uintptr_t)pool + 16384, 512); encode_args(nil, tp, 1, 0);
    VERIFY(g_stat_args_enc == e0 + 1 && g_stat_args_patch == p0 && !atomic_load(&g_pin_has_new),
           "⑨d 钉住条目待回查时换 cb0：整块 +%llu、打补丁 +%llu（期望 1 / 0），pool_gpu 已处理（标记清零）",
           (unsigned long long)(g_stat_args_enc - e0), (unsigned long long)(g_stat_args_patch - p0));
    // ⑩ pool_gpu_settled 逐条：pool_gpu 开头每一步有活时都判「没安定」，复原后又安定
    {
        VERIFY(pool_gpu_settled(), "⑩ 前置：安定");
        int k = 0; while (k < POOL_TABS && !g_ptab[k].used) k++; REQUIRE(k < POOL_TABS);
        int *cnt = g_ptab[k].samp ? &g_nsreg : &g_ntreg, c0 = *cnt; *cnt = g_ptab[k].base + (int)g_ptab[k].n + 1; int grow = pool_gpu_settled(); *cnt = c0;   // 登记数超过表长 = 要补长（只拨计数、不碰登记表）
        uint64_t sd = g_seen_dirty; g_seen_dirty = sd + 1; int seen_dirty = pool_gpu_settled(); g_seen_dirty = sd;
        uint64_t ss = g_seen_sub; g_seen_sub = ss + 1; int seen_sub = pool_gpu_settled(); g_seen_sub = ss;
        uint64_t sg = g_seen_ser; g_seen_ser = sg + 1; int seen_ser = pool_gpu_settled(); g_seen_ser = sg;
        uint32_t ln = g_pleft.n; uint64_t lf = g_left_frame; g_pleft.n = 1; g_left_frame = atomic_load(&g_cur_frame) + 1; int left = pool_gpu_settled();
        g_left_frame = atomic_load(&g_cur_frame); int left_same_frame = pool_gpu_settled(); g_pleft.n = ln; g_left_frame = lf;
        uint32_t uw = atomic_load(&g_pu_nwoken); atomic_store(&g_pu_nwoken, 1); int unw = pool_gpu_settled();   // 「等着被画」的目标有事件唤醒待判（11-30 起按事件，不再看代号）
        atomic_store(&g_pu_nwoken, 0); int unw_same = pool_gpu_settled(); atomic_store(&g_pu_nwoken, uw);
        uint32_t dn = g_pdirty[1].n; g_pdirty[1].n = 1; int dirty = pool_gpu_settled(); g_pdirty[1].n = dn;
        VERIFY(!grow && !seen_dirty && !seen_sub && !seen_ser && !left && left_same_frame && !unw && unw_same && !dirty && pool_gpu_settled(),
               "⑩ 表要补长 %d / 脏页代号变 %d / 换提交 %d / 渲染写代号变 %d / 挡下的条目换帧 %d（同帧 %d）/ 未写目标有待判 %d（无待判 %d）/ 脏条目 %d / 复原 %d（期望 0/0/0/0/0（1）/0（1）/0/1）",
               grow, seen_dirty, seen_sub, seen_ser, left, left_same_frame, unw, unw_same, dirty, pool_gpu_settled());
    }
    sampler_modes();
  }
    printf("%s t_nvn_args_patch：%u 项，失败 %u\n", failures ? "✗" : "✓", checks, failures); return failures ? 1 : 0;
}
