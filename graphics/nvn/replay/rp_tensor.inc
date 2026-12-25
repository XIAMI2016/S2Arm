// 张量核超分网络顶替（安卓回放层；苹果对照 graphics/nvn/gfx/nvn/nvn_tensor.inc，来由与逐条依据见那个文件头）。rp_draw.c 在 rp_dispatch 里先调 tensor_take，再取程序。
// 一款 Switch 2 游戏自带的超分神经网络是十来个带 Ampere HMMA 的计算程序。逐线程标量地忠实跑它每次提交数百毫秒、冷编一两分钟，现编器还拒编这批程序
//   （派发被跳过、出口层的输出图从没写过，3D 全黑）。规则与 iOS 同一套，识别与三条规则只调两端共用的 tensor_rules.h：
//   · 识别在取程序之前：按计算阶段键从源快照里数游戏原始代码区（rp_shader_cs_tensor），结果按键缓存（rp_draw_reset 清）。网络的一层一律不走 rp_shader_resolve_compute、
//     不建计算管线、不现编、不出库编译。
//   · 绑定从反射来（rp_shader_reflect_compute）：只认在手的结果字节（来源缓存 / 离线库 / 跨局缓存 / 出包预编库）里解析出的绑定，不现编、不装着色器；出包预编库只取绑定表，
//     不核存储窗口变体 / 能力 / 共享内存这些执行闸（这层不执行）。拿不到反射分不出是哪一层：报红一次、不派发不写。
//   · 只写缓冲区的层（入口 / 中间层：没有绑着有效贴图的存储图像）直接跳过；写图的那一层（出口）不跑网络：输出 = 第一张绑着有效贴图的存储图像；
//     输入 = 读的二维贴图里 s2a_tensor_input_ok 成立、面积最大的一张；只读到一张二维贴图时按 s2a_tensor_rect_io 试分屏族；平方族按 s2a_tensor_rect 取有效区域；
//     输出域按 s2a_tensor_domain，非 0 先换域进 RGBA16F 临时图（nvn_gpu_tensor_domain）；再用 FSR1 EASU 放大进同样格式的临时图（nvn_gpu_easu），最后 nvn_gpu_blit 换格式落到输出图的区域。
//   · 缺省开；调试开关 nvn_tensor_standin=0（安卓 debug.s2a.nvn_tensor_standin，同 iOS DM_NVN_TENSOR_STANDIN=0）作诊断关：网络照旧不派发，出口层也不顶替，输出图不写。
// 苹果那边有、这里没做的：满屏放宽下挑不出输入时退回 16:9（#726，安卓回放层没有放宽）
#include "tensor_rules.h"
_Static_assert((int)S2A_TENSOR_PUSH_SLOTS == (int)NVN2_PUSH_SLOTS, "tensor_rules.h 的推常量槽数要等于 nvn2_cmd.h 的");
// 来源侧两件零件与后端两步（缺实现 = 这个平台不顶替，照旧走普通派发）
#pragma weak rp_shader_cs_tensor
#pragma weak rp_shader_reflect_compute
#pragma weak nvn_gpu_tensor_domain
#pragma weak nvn_gpu_easu

struct tensor_ent {
    unsigned hmma, hsq, srgb;          // 识别结果（hmma = 0：不是网络）
    const struct rp_prog *refl;        // 绑定反射（来源持有，到 rp_shader_reset 前有效）；NULL = 还没取 / 取不到
    uint8_t refl_tried, said;          // said：位 0 拿不到反射、1 挑不出输入、2 有效区域不成立、3 输出图格式落不了、4 临时图建不出、5 首次顶替 INFO、6 首次有效区域 INFO
};
static nvn_hmap g_tensor_map = {.klen = 8};   // 计算阶段键 → struct tensor_ent *（提交线程独占，rp_draw_reset 清）
static uint64_t g_tensor_skip, g_tensor_up, g_tensor_red, g_tensor_off;
static int g_tensor_on = -1;   // 开关会话打开后第一次遇到网络时读定
// 回放自持的 RGBA16F 临时图：0 = 换域结果（输入区域大小）、1 = 放大结果（输出区域大小）。动态分辨率下尺寸会变，各留最近 4 种；
//   换掉的那张交给后端释放（命令段还引用着就等它完成，同 rp_pass.c 的影子附件）
struct tensor_tmp { nvn_gpu_tex t; nvn_gpu_view v; uint32_t w, h; };
static struct tensor_tmp g_tensor_tmp[2][4]; static unsigned g_tensor_tmp_n[2];

static uint64_t tensor_key_u64(const uint8_t k[8]) { uint64_t v = 0; for (int b = 0; b < 8; b++) v = v << 8 | k[b]; return v; }
static void tensor_log(int red, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tensor_log(int red, const char *fmt, ...) {
    char b[400]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    nvn_plat_log(red ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "tensor", b);
}
static void tensor_stats_line(const char *when) {
    if (!(g_tensor_skip | g_tensor_up | g_tensor_red | g_tensor_off)) return;
    tensor_log(0, "张量核网络顶替（%s）：跳过 %llu 次（入口 / 中间层）、顶替 %llu 次、报红 %llu 次、诊断关不派发 %llu 次", when,
               (unsigned long long)g_tensor_skip, (unsigned long long)g_tensor_up, (unsigned long long)g_tensor_red, (unsigned long long)g_tensor_off);
}
static void tensor_reset(void) {
    tensor_stats_line("局末");
    for (uint32_t i = 0; i < g_tensor_map.cap; i++) free(nvn_hm_val_at(&g_tensor_map, i));
    free(g_tensor_map.slots); nvn_hm_init(&g_tensor_map, 8);
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 4; i++) { if (g_tensor_tmp[k][i].v) nvn_gpu_view_release(g_tensor_tmp[k][i].v); if (g_tensor_tmp[k][i].t) nvn_gpu_tex_release(g_tensor_tmp[k][i].t); }
        g_tensor_tmp_n[k] = 0;
    }
    memset(g_tensor_tmp, 0, sizeof g_tensor_tmp);
    g_tensor_skip = g_tensor_up = g_tensor_red = g_tensor_off = 0; g_tensor_on = -1;
}
static struct tensor_tmp *tensor_tmp_get(int k, uint32_t w, uint32_t h) {
    for (int i = 0; i < 4; i++) { struct tensor_tmp *t = &g_tensor_tmp[k][i]; if (t->v && t->w == w && t->h == h) return t; }
    nvn_gpu_tex_desc d; memset(&d, 0, sizeof d);
    d.d.target = NVN_TEXTURE_TARGET_2D; d.d.format = NVN_FORMAT_RGBA16F; d.d.width = w; d.d.height = h; d.d.depth = 1; d.d.levels = 1;
    d.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_STORAGE;
    nvn_gpu_tex t = NULL; nvn_gpu_view v = NULL; nvn_gpu_err e = {0};
    if (!nvn_gpu_ok(nvn_gpu_tex_create(&d, &t, &e)) || !nvn_gpu_ok(nvn_gpu_view_create(t, NULL, &v, &e))) { if (t) nvn_gpu_tex_release(t); return NULL; }
    struct tensor_tmp *s = &g_tensor_tmp[k][g_tensor_tmp_n[k]++ % 4];
    if (s->v) nvn_gpu_view_release(s->v);
    if (s->t) nvn_gpu_tex_release(s->t);
    s->t = t; s->v = v; s->w = w; s->h = h;
    return s;
}
// 视图的宿主存储尺寸（起始级 0；宽屏放宽 / 内部分辨率下与游戏尺寸不同）
static int tensor_view_size(nvn_gpu_view v, uint32_t *w, uint32_t *h) {
    nvn_gpu_tex t = v ? nvn_gpu_view_texture(v) : NULL;
    if (!t) return 0;
    nvn_gpu_tex_info i; memset(&i, 0, sizeof i); nvn_gpu_tex_info_get(t, &i);
    *w = i.w; *h = i.h;
    return i.w && i.h;
}

// 出口层：不派发，把读到的低分辨率画面放大写进输出图（规则见文件头；苹果 nvn_tensor.inc tensor_standin）
static void tensor_standin(nvn_gpu_cmd c, struct tensor_ent *t, const uint8_t key[8]) {
    struct rp_rec *const R = rp_rec_cur;
    const uint64_t k64 = tensor_key_u64(key);
    if (!t->refl_tried) {
        t->refl_tried = 1;
        const struct rp_prog *p = NULL;
        if (rp_shader_reflect_compute && !rp_shader_reflect_compute(&p) && p) t->refl = p;
    }
    if (!t->refl) {
        g_tensor_red++;
        if (!(t->said & 1)) { t->said |= 1; tensor_log(1, "张量核网络顶替：程序键 %016llx 拿不到绑定反射（来源缓存、离线库、跨局缓存、出包预编库都没取到，出包预编库的原因见同键前一行 shader 日志；不现编），分不出入口 / 中间层还是出口层：这一层不派发、不写", (unsigned long long)k64); }
        return;
    }
    const struct rp_prog *pg = t->refl;
    int otid = -1, ntex = 0, nimg = 0, pslot = -1;
    tex_t os, cs, s1; view_t ovw; int ohv = 0;
    memset(&os, 0, sizeof os); memset(&cs, 0, sizeof cs); memset(&s1, 0, sizeof s1);
    for (uint32_t i = 0; i < pg->nent[0]; i++) {
        const nvn_gpu_layout_ent *e = &pg->ent[0][i];
        if (e->src_kind == NVN_RB_PUSH) pslot = pslot < 0 ? e->src_reg : 99;
        else if (e->src_kind == NVN_RB_TEX || e->src_kind == NVN_RB_TEXU) ntex++;
        else if (e->src_kind == NVN_RB_IMG) {
            nimg++;
            if (otid < 0 && e->cls == NVN_GPU_RES_IMAGE && e->src_reg < 32) {
                const int tid = (int)(rp_S.img[5][e->src_reg] & 0xFFFFF);
                if (tid > 0 && rp_tex_snap_by_id(tid, &os, &ovw, &ohv)) otid = tid;
            }
        }
    }
    if (otid < 0) { g_tensor_skip++; return; }   // 只写缓冲区的一层（网络入口 / 中间层）
    if (rp_sparse_blocked(&os)) { sparse_skip(1); return; }
    rp_view_pin_begin();   // 连取好几个视图：取后面的不能把前面的轮转放掉
    view_t vd; memset(&vd, 0, sizeof vd);
    vd.set_levels = 1; vd.base_level = 0; vd.nlevels = 1; vd.set_layers = 1; vd.min_layer = 0; vd.nlayers = 1;
    nvn_gpu_view ov = os.d.target == NVN_TEXTURE_TARGET_2D ? rp_view_for_plain(&os, &vd, c) : NULL;   // 落地目标：按存储格式的单级单层视图（nvn_gpu_blit 要视图格式等于存储格式）
    uint32_t how = 0, hoh = 0;
    if (ov && !tensor_view_size(ov, &how, &hoh)) ov = NULL;
    // 输入：读的二维贴图里宽高比一致、放大 1–4 倍、面积最大的一张；只读到一张二维贴图时记下它给分屏族
    nvn_gpu_view cv = NULL, v1 = NULL; uint32_t ciw = 0, cih = 0, i1w = 0, i1h = 0; int n2d = 0;
    for (uint32_t i = 0; ov && i < pg->nent[0]; i++) {
        const nvn_gpu_layout_ent *e = &pg->ent[0][i];
        int tid = 0;
        if (e->src_kind == NVN_RB_TEXU) { int sid = 0; if (e->src_reg2 >= pg->nusrc || usrc_ids(5, &pg->usrc[e->src_reg2], &tid, &sid)) continue; }
        else if (e->src_kind == NVN_RB_TEX) {
            if (e->count > 1 || e->src_reg >= RP_NTEX) continue;
            const uint64_t h = e->src_reg >= 32 && e->src_reg < 40 ? rp_S.img[5][e->src_reg - 32] : rp_S.tex[5][e->src_reg];   // 槽 32..39 = c2 图像句柄表（同 compute_views）
            tid = h ? (int)(h & 0xFFFFF) : rp_S.tex_base;
        } else continue;
        tex_t s; view_t sv; int shv = 0;
        if (tid <= 0 || tid == otid || !rp_tex_snap_by_id(tid, &s, &sv, &shv)) continue;
        if (rp_sparse_blocked(&s)) { rp_view_pin_end(); sparse_skip(1); return; }
        if ((shv && sv.set_target ? sv.target : s.d.target) != NVN_TEXTURE_TARGET_2D || s.d.samples > 1) continue;
        nvn_gpu_view v = rp_view_by_id(tid, c, &s);
        uint32_t iw, ih;
        if (!v || !tensor_view_size(v, &iw, &ih)) continue;
        if (n2d++ == 0) { v1 = v; s1 = s; i1w = iw; i1h = ih; }
        if (!s2a_tensor_input_ok(how, hoh, iw, ih)) continue;
        if (!cv || (uint64_t)iw * ih > (uint64_t)ciw * cih) { cv = v; cs = s; ciw = iw; cih = ih; }
    }
    const int slot = s2a_tensor_push_family(ntex, nimg, pslot);
    const uint8_t *push = slot >= 0 ? rp_S.push[1][slot] : NULL;   // 计算阶段的推常量槽（同 NVN_RB_PUSH 绑定那一份）
    uint32_t rio[8]; int io = 0;
    // 分屏族（不带平方）：两块区域成立、而且输出只占一块（或按整张输出图挑不出输入）才用；单人整屏照旧
    if (ov && n2d == 1 && !t->hsq && push && s2a_tensor_rect_io(push, s1.d.width, s1.d.height, i1w, i1h, os.d.width, os.d.height, how, hoh, rio) &&
        (!cv || rio[2] || rio[3] || rio[4] != how || rio[5] != hoh)) { io = 1; cv = v1; cs = s1; ciw = i1w; cih = i1h; }
    if (!ov || !cv) {
        rp_view_pin_end(); g_tensor_red++;
        if (!(t->said & 2)) { t->said |= 2; tensor_log(1, "张量核网络顶替：程序键 %016llx 写图 %ux%u，读的贴图里没有宽高比一致、放大 1–4 倍的低分辨率画面%s，这一遍不写",
            (unsigned long long)k64, how, hoh, ov ? "" : "（输出图不是二维或取不到视图）"); }
        return;
    }
    const int dom = s2a_tensor_domain(t->hsq, t->srgb);
    uint32_t rc[6] = {ciw, cih, 0, 0, how, hoh};   // 输入内容宽高、输出区域（宿主存储尺寸）
    int rect = 0;
    if (io) { memcpy(rc, rio, sizeof rc); rect = 1; }
    else if (t->hsq && push) {
        int32_t dbg[4]; float kk[2];
        rect = s2a_tensor_rect(push, os.d.width, os.d.height, how, hoh, ciw, cih, rc, kk, dbg);
        if (!rect) {
            rc[0] = ciw; rc[1] = cih; rc[2] = rc[3] = 0; rc[4] = how; rc[5] = hoh;
            if (!(t->said & 4)) { t->said |= 4; tensor_log(1, "张量核网络顶替：程序键 %016llx 推常量槽 %d 的有效区域不成立（输出起点 %d,%d 宽高 %d x %d，步长 %g / %g，输入图 %ux%u、输出图 %ux%u），照整张图放大",
                (unsigned long long)k64, slot, dbg[0], dbg[1], dbg[2], dbg[3], (double)kk[0], (double)kk[1], ciw, cih, how, hoh); }
        }
    }
    // 落地是 nvn_gpu_blit（RGBA16F → 输出图格式）：整数 / 深度 / 块压缩格式、设备不能 blit 的格式落不了，事先拦下（后端置粘滞错会废掉整段命令）
    nvn_fmt_info fi; nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
    if (!nvn_fmt_info_of((uint32_t)os.d.format, &fi) || fi.kind == NVN_FMT_UINT || fi.kind == NVN_FMT_SINT || fi.depth || fi.stencil || fi.bw != 1 || fi.bh != 1 ||
        !(nvn_gpu_format_caps((uint32_t)os.d.format) & NVN_GPU_FMT_BLIT) || !(caps.caps & NVN_GPU_CAP_BLIT_SCALED) || !nvn_gpu_tensor_domain || !nvn_gpu_easu) {
        rp_view_pin_end(); g_tensor_red++;
        if (!(t->said & 8)) { t->said |= 8; tensor_log(1, "张量核网络顶替：程序键 %016llx 输出图格式 %#x 落不了（要非整数、非深度、非块压缩、设备能 blit 的颜色格式，且后端有放大接口），这一遍不写", (unsigned long long)k64, (unsigned)os.d.format); }
        return;
    }
    int32_t sr[4] = {io ? (int32_t)rio[6] : 0, io ? (int32_t)rio[7] : 0, (int32_t)rc[0], (int32_t)rc[1]};
    struct tensor_tmp *dt = dom ? tensor_tmp_get(0, rc[0], rc[1]) : NULL, *ut = tensor_tmp_get(1, rc[4], rc[5]);
    if ((dom && !dt) || !ut) {
        rp_view_pin_end(); g_tensor_red++;
        if (!(t->said & 16)) { t->said |= 16; tensor_log(1, "张量核网络顶替：程序键 %016llx 建 RGBA16F 临时图失败（换域 %ux%u、放大 %ux%u），这一遍不写", (unsigned long long)k64, rc[0], rc[1], rc[4], rc[5]); }
        return;
    }
    if (!(t->said & 32)) { t->said |= 32; tensor_log(0, "张量核网络顶替：程序键 %016llx 不派发，读 %ux%u（格式 %#x）→ 写 %ux%u（格式 %#x）用 FSR1 EASU 放大%s", (unsigned long long)k64, ciw, cih, (unsigned)cs.d.format, how, hoh, (unsigned)os.d.format,
        dom == S2A_TENSOR_DOM_SQ ? "；它的输出是读的画面逐分量带符号平方加残差（HMUL2 R, R, |R|），放大前先把输入平方" :
        dom == S2A_TENSOR_DOM_SRGB ? "；它的输出是读的画面加残差后从 sRGB 解码成线性（HSETP2 R, 0.04045），放大前先把输入 sRGB 解码" : ""); }
    if (rect && !(t->said & 64)) { t->said |= 64; tensor_log(0, "张量核网络顶替：程序键 %016llx 按本次推常量取有效区域：输入 %ux%u 里 (%d,%d) 起的 %ux%u → 输出 %ux%u 的 (%u,%u) 起 %ux%u",
        (unsigned long long)k64, ciw, cih, sr[0], sr[1], rc[0], rc[1], how, hoh, rc[2], rc[3], rc[4], rc[5]); }
    rp_pass_flush(c);   // 顶替在通道外（同派发）
    nvn_gpu_view src = cv;
    if (dom) { nvn_gpu_tensor_domain(c, src, sr, dt->v, dom); src = dt->v; sr[0] = sr[1] = 0; }   // 换域：区域写进临时图左上角，之后从它整块放大
    nvn_gpu_easu(c, src, sr, ut->v);
    NVNcopyRegion a = {0, 0, 0, (int)rc[4], (int)rc[5], 1}, b = {(int)rc[2], (int)rc[3], 0, (int)rc[4], (int)rc[5], 1};
    nvn_gpu_blit(c, ut->v, &a, ov, &b, 0);
    rp_view_pin_end();
    rp_tex_mark_gpu_written(&os);   // 输出图的内容从此以 GPU 为准（同派发写存储图像）
    g_pipe = NULL; g_pipe_cmd = NULL; g_pipe_seg = 0; rp_dirty_all();   // 后端的物理绑定被顶替的计算核改过：下一笔绘制全部重发（同派发）
    if (!(++g_tensor_up % 1800)) tensor_stats_line("累计");
}

// 计算阶段键 key 的识别结果（第一次见到当场认、记进 g_tensor_map）；NULL = 认不出（没有源快照 / 不是 NVN2 程序：不记，下次再认）。[提交线程]
static struct tensor_ent *tensor_ent_of(const uint8_t key[8]) {
    if (!rp_shader_cs_tensor) return NULL;
    struct tensor_ent *t = (struct tensor_ent *)nvn_hm_get(&g_tensor_map, key);
    if (!t) {
        unsigned cls[3] = {0, 0, 0};
        if (!rp_shader_cs_tensor(key, cls)) return NULL;
        if (!(t = calloc(1, sizeof *t))) return NULL;
        t->hmma = cls[0]; t->hsq = cls[1]; t->srgb = cls[2];
        (void)nvn_hm_put(&g_tensor_map, key, t);
        if (t->hmma) tensor_log(0, "张量核网络：程序键 %016llx 带 HMMA %u 条、带符号平方 %u 条、sRGB 门限 %u 条，是游戏自带的超分网络的一层：不派发、不编译（rp_tensor.inc）",
                                (unsigned long long)tensor_key_u64(key), t->hmma, t->hsq, t->srgb);
    }
    return t;
}
// 这一层是张量核网络（真派发由 tensor_take 接走、永不执行）：首遇推演（rp_peek.inc pk_dispatch）据此不推演取库 / 现编它。[提交线程]
static int tensor_net(const uint8_t key[8]) { const struct tensor_ent *t = tensor_ent_of(key); return t && t->hmma; }

// rp_dispatch 取程序之前调：1 = 这是张量核网络的一层，已处理（跳过 / 顶替 / 报红 / 诊断关），调用方不再派发；0 = 不是（或认不出），照普通程序走
static int tensor_take(nvn_gpu_cmd c) {
    if (!(rp_S.skey_ok >> 5 & 1)) return 0;
    const uint8_t *key = rp_S.skey[5];
    struct tensor_ent *t = tensor_ent_of(key);
    if (!t || !t->hmma) return 0;
    if (g_tensor_on < 0) {
        g_tensor_on = nvn_plat_flag("nvn_tensor_standin", 1) != 0;
        tensor_log(0, "张量核网络顶替：%s（nvn_tensor_standin）", g_tensor_on ? "开，出口层用 FSR1 EASU 放大写输出图" : "关（诊断）：网络不派发，出口层不顶替，输出图不写");
    }
    if (!g_tensor_on) { g_tensor_off++; return 1; }
    tensor_standin(c, t, key);
    return 1;
}
