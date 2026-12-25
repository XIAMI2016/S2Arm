// DLSS 求值（NVN2 OP_DLSS）的安卓回放：
//   · 有深度 / 运动向量且后端提供 nvn_gpu_dlss_temporal 时：时域超分（FSR1 EASU 空间核 + 按深度 / 运动向量重投影上一帧历史并夹取混合），
//     每次求值按 network 标识在两张 RGBA16F 历史纹理间轮换；jitter 折进空间采样，深度写入历史 alpha 供下一帧拒收遮挡切换。
//   · 缺深度 / 运动向量或后端不支持时：保留纯空间 FSR1 EASU 放大（画面更软 / 会随抖动闪，用于诊断与旧夹具）。
// 区域按 p_dlss 字段：输入 base[DLT_COLOR] + (in_w,in_h)，输出 base[DLT_OUTPUT] + (out_w,out_h)；0 的尺寸按整张图算，越界夹到图内。
// 只收单采样二维颜色图（输入可采样、非整数 / 深度模板；输出非整数 / 深度模板 / 块压缩且设备能 blit）。写完整输出子矩形后
// rp_tex_mark_gpu_written(输出图)，与透传 / 计算写同口径。视图带层级 / 层 / 格式字段时按 iOS 同口径只处理第 0 级第 0 层整张图（报一次告警）。
// 真机火纹（01004007EF01F8AE000）实测输入：色 / 深度 / 运动均 960x540（色 R11G11B10F、深度 D32F 反向、运动 RG16F，mv_scale=960,540），
//   jitter 为 Halton(2,3)-0.5 输入像素（内容按 +jitter 偏移，采样同向对齐），运动向量按「当前 → 上一帧」存（prev = cur + mvec）。
//   纯空间放大在静止场景仍逐帧随 jitter 抖动（真机 960x432 录像：相邻帧 >10 亮度差像素 8.5%），时域累积后 0.2%。
#pragma weak nvn_gpu_dlss_temporal

struct dlss_tmp { nvn_gpu_tex t; nvn_gpu_view v; uint32_t w, h; };
static struct dlss_tmp g_dlss_tmp[4];
static unsigned g_dlss_tmp_n;
static uint32_t g_dlss_said;   // 日志去重位：0/1 输入 / 输出视图、2 区域不成立、3 退线性 blit、4 首行空间、5 首行时域、6 时域回落空间

// 每个 DLSS 网络一份历史（最多 4 个网络 / 动态分辨率改尺寸时换图并清历史）。
//   cur = 最近一帧写出的槽（0/1）；-1 = 还没写过。每次求值读 cur、写 1-cur，再翻转。
struct dlss_hist {
    uint64_t network;
    uint32_t w, h;
    uint32_t np_flags, src_fmt, dst_fmt;
    nvn_gpu_tex t[2];
    nvn_gpu_view v[2];
    int cur;
    uint64_t uses;
};
static struct dlss_hist g_dlss_hist[4];

static void dlss_hist_release(struct dlss_hist *s) {
    for (int i = 0; i < 2; i++) {
        if (s->v[i]) nvn_gpu_view_release(s->v[i]);
        if (s->t[i]) nvn_gpu_tex_release(s->t[i]);
    }
    uint64_t u = s->uses;
    memset(s, 0, sizeof *s);
    s->cur = -1;
    s->uses = u;
}

static void rp_dlss_reset(void) {
    for (int i = 0; i < 4; i++) {
        if (g_dlss_tmp[i].v) nvn_gpu_view_release(g_dlss_tmp[i].v);
        if (g_dlss_tmp[i].t) nvn_gpu_tex_release(g_dlss_tmp[i].t);
        dlss_hist_release(&g_dlss_hist[i]);
    }
    memset(g_dlss_tmp, 0, sizeof g_dlss_tmp);
    memset(g_dlss_hist, 0, sizeof g_dlss_hist);
    g_dlss_tmp_n = 0; g_dlss_said = 0;
}

static int dlss_view_size(nvn_gpu_view v, uint32_t *w, uint32_t *h) {
    nvn_gpu_tex t = v ? nvn_gpu_view_texture(v) : NULL;
    if (!t) return 0;
    nvn_gpu_tex_info i; memset(&i, 0, sizeof i);
    nvn_gpu_tex_info_get(t, &i);
    *w = i.w; *h = i.h;
    return i.w && i.h;
}

static struct dlss_tmp *dlss_tmp_get(uint32_t w, uint32_t h) {
    for (int i = 0; i < 4; i++)
        if (g_dlss_tmp[i].v && g_dlss_tmp[i].t && g_dlss_tmp[i].w == w && g_dlss_tmp[i].h == h) return &g_dlss_tmp[i];
    nvn_gpu_tex_desc d; memset(&d, 0, sizeof d);
    d.d.target = NVN_TEXTURE_TARGET_2D; d.d.format = NVN_FORMAT_RGBA16F; d.d.width = w; d.d.height = h;
    d.d.depth = 1; d.d.levels = 1;
    d.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_STORAGE;
    nvn_gpu_tex t = NULL; nvn_gpu_view v = NULL; nvn_gpu_err e = {0};
    if (!nvn_gpu_ok(nvn_gpu_tex_create(&d, &t, &e)) || !nvn_gpu_ok(nvn_gpu_view_create(t, NULL, &v, &e))) {
        if (v) nvn_gpu_view_release(v);
        if (t) nvn_gpu_tex_release(t);
        return NULL;
    }
    struct dlss_tmp *s = &g_dlss_tmp[g_dlss_tmp_n++ & 3];
    if (s->v) nvn_gpu_view_release(s->v);
    if (s->t) nvn_gpu_tex_release(s->t);
    s->t = t; s->v = v; s->w = w; s->h = h;
    return s;
}

// 游戏坐标矩形（原点 + 宽高）→ 宿主存储坐标；宽高 0 按整张图剩余算，越出图边夹到图内。0 = 空 / 非法。
static int dlss_map_rect(int32_t bx, int32_t by, int32_t bw, int32_t bh,
                         uint32_t gtw, uint32_t gth, uint32_t htw, uint32_t hth, int32_t out[4]) {
    if (!gtw || !gth || !htw || !hth || bx < 0 || by < 0) return 0;
    if (bw <= 0) bw = (int32_t)gtw - bx;
    if (bh <= 0) bh = (int32_t)gth - by;
    if ((uint64_t)bx >= gtw || (uint64_t)by >= gth) return 0;
    if ((uint64_t)bx + (uint64_t)bw > gtw) bw = (int32_t)gtw - bx;
    if ((uint64_t)by + (uint64_t)bh > gth) bh = (int32_t)gth - by;
    if (bw <= 0 || bh <= 0) return 0;
    const double sx = (double)htw / (double)gtw, sy = (double)hth / (double)gth;
    int64_t x0 = (int64_t)floor((double)bx * sx), y0 = (int64_t)floor((double)by * sy);
    int64_t x1 = (int64_t)ceil((double)(bx + bw) * sx - 1e-9), y1 = (int64_t)ceil((double)(by + bh) * sy - 1e-9);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int64_t)htw) x1 = htw;
    if (y1 > (int64_t)hth) y1 = hth;
    if (x1 <= x0 || y1 <= y0) return 0;
    out[0] = (int32_t)x0; out[1] = (int32_t)y0; out[2] = (int32_t)(x1 - x0); out[3] = (int32_t)(y1 - y0);
    return 1;
}

static int dlss_color_ok(uint32_t fmt) {
    nvn_fmt_info fi;
    return nvn_fmt_info_of(fmt, &fi) && !fi.depth && !fi.stencil &&
           fi.kind != NVN_FMT_UINT && fi.kind != NVN_FMT_SINT && fi.bw == 1 && fi.bh == 1 && !fi.expand;
}

static void dlss_view_note(int k, const view_t *v, int has) {
    if (!has || (g_dlss_said & (1u << k))) return;
    if (!v->set_levels && !v->set_layers && !v->set_format) return;
    g_dlss_said |= 1u << k;
    char b[180];
    snprintf(b, sizeof b, "DLSS：第 %d 张图带视图（级 %d/%d 层 %d/%d 格式 %#x），按整张第 0 级第 0 层做", k,
             v->set_levels ? v->base_level : 0, v->set_levels ? v->nlevels : 0,
             v->set_layers ? v->min_layer : 0, v->set_layers ? v->nlayers : 0,
             v->set_format ? (unsigned)v->format : 0u);
    nvn_plat_log(NVN_PLAT_LOG_WARN, "dlss", b);
}

static struct dlss_hist *dlss_hist_get(uint64_t network, uint32_t w, uint32_t h, uint32_t np_flags, uint32_t src_fmt, uint32_t dst_fmt) {
    struct dlss_hist *s = NULL, *empty = NULL, *oldest = NULL;
    for (int i = 0; i < 4; i++) {
        struct dlss_hist *e = &g_dlss_hist[i];
        if (e->network == network && (e->t[0] || e->cur >= 0)) { s = e; break; }
        if (!e->t[0] && e->cur < 0 && !e->network && !empty) empty = e;
        if ((e->t[0] || e->cur >= 0) && (!oldest || e->uses < oldest->uses)) oldest = e;
    }
    if (!s) s = empty ? empty : (oldest ? oldest : &g_dlss_hist[0]);
    if (s->t[0] && (s->network != network || s->w != w || s->h != h || s->np_flags != np_flags || s->src_fmt != src_fmt || s->dst_fmt != dst_fmt))
        dlss_hist_release(s);
    s->network = network; s->w = w; s->h = h; s->np_flags = np_flags; s->src_fmt = src_fmt; s->dst_fmt = dst_fmt;
    if (!s->t[0]) {
        nvn_gpu_tex_desc d; memset(&d, 0, sizeof d);
        d.d.target = NVN_TEXTURE_TARGET_2D; d.d.format = NVN_FORMAT_RGBA16F; d.d.width = w; d.d.height = h;
        d.d.depth = 1; d.d.levels = 1;
        d.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_STORAGE;
        for (int i = 0; i < 2; i++) {
            nvn_gpu_err e = {0};
            if (!nvn_gpu_ok(nvn_gpu_tex_create(&d, &s->t[i], &e)) || !nvn_gpu_ok(nvn_gpu_view_create(s->t[i], NULL, &s->v[i], &e))) {
                s->cur = -1;
                if (s->v[i]) { nvn_gpu_view_release(s->v[i]); s->v[i] = NULL; }
                if (s->t[i]) { nvn_gpu_tex_release(s->t[i]); s->t[i] = NULL; }
                dlss_hist_release(s);
                return NULL;
            }
        }
        s->cur = -1;
    }
    s->uses++;
    return s;
}

void rp_op_dlss(nvn_gpu_cmd c, const p_dlss *d, const void *rec) {
    struct rp_rec *const R = rp_rec_cur;
    if (!c) return;
    const tex_t *tc = d ? d->tex[DLT_COLOR] : NULL, *to = d ? d->tex[DLT_OUTPUT] : NULL;
    if (!tc || !to || !tc->serial || !to->serial) { nvn_unimpl("dlss", "missing_texture", rec); return; }
    for (int i = 0; i < DLT_N; i++) if (rp_sparse_blocked(d->tex[i])) { sparse_skip(1); return; }
    if (rp_fold_1d_target(tc->d.target) != NVN_TEXTURE_TARGET_2D || tc->d.samples > 1 ||
        rp_fold_1d_target(to->d.target) != NVN_TEXTURE_TARGET_2D || to->d.samples > 1) {
        nvn_unimpl("dlss", "target_not_2d", rec); return;
    }
    if (!dlss_color_ok(tc->d.format)) { nvn_unimpl("dlss", "input_format", rec); return; }
    if (!dlss_color_ok(to->d.format)) { nvn_unimpl("dlss", "output_format", rec); return; }
    nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
    const uint32_t ocaps = nvn_gpu_format_caps(to->d.format);
    if (!(caps.caps & NVN_GPU_CAP_BLIT_SCALED) || !(ocaps & NVN_GPU_FMT_BLIT)) { nvn_unimpl("dlss", "output_format", rec); return; }

    // 内部分辨率（rp_rscale.h）：S1 不做缩放存储与超分混在一起，碰到缩放存储先换回原尺寸（通道已由回放循环收掉）
    if (rp_rs_on() && rp_rs_native) {
        rp_rs_native(c, tc, "DLSS 求值的输入");
        rp_rs_native(c, to, "DLSS 求值的输出");
    }
    dlss_view_note(DLT_COLOR, &d->view[DLT_COLOR], d->has_view[DLT_COLOR]);
    dlss_view_note(DLT_OUTPUT, &d->view[DLT_OUTPUT], d->has_view[DLT_OUTPUT]);

    view_t vk; memset(&vk, 0, sizeof vk);
    vk.set_levels = 1; vk.base_level = 0; vk.nlevels = 1;
    vk.set_layers = 1; vk.min_layer = 0; vk.nlayers = 1;
    rp_view_pin_begin();
    nvn_gpu_view sv = rp_view_for_plain(tc, &vk, c), ov = rp_view_for_plain(to, &vk, c);
    uint32_t iw = 0, ih = 0, ow_tex = 0, oh_tex = 0;
    if (!sv || !ov || !dlss_view_size(sv, &iw, &ih) || !dlss_view_size(ov, &ow_tex, &oh_tex)) {
        rp_view_pin_end(); nvn_unimpl("dlss", "texture_view", rec); return;
    }
    const int32_t gtw = tc->d.width, gth = tc->d.height, otw = to->d.width, oth = to->d.height;
    int32_t sr[4], dr[4];
    if (!gtw || !gth || !otw || !oth ||
        !dlss_map_rect(d->base[DLT_COLOR][0], d->base[DLT_COLOR][1], d->in_w, d->in_h,
                       (uint32_t)gtw, (uint32_t)gth, iw, ih, sr) ||
        !dlss_map_rect(d->base[DLT_OUTPUT][0], d->base[DLT_OUTPUT][1], d->out_w, d->out_h,
                       (uint32_t)otw, (uint32_t)oth, ow_tex, oh_tex, dr)) {
        rp_view_pin_end();
        if (!(g_dlss_said & (1u << 2))) {
            g_dlss_said |= 1u << 2;
            char b[220];
            snprintf(b, sizeof b, "DLSS：子矩形不成立（输入 %dx%d 基准 %d,%d、内容 %dx%d；输出 %dx%d 基准 %d,%d、内容 %dx%d），这一遍不做",
                     gtw, gth, d->base[DLT_COLOR][0], d->base[DLT_COLOR][1], d->in_w, d->in_h,
                     otw, oth, d->base[DLT_OUTPUT][0], d->base[DLT_OUTPUT][1], d->out_w, d->out_h);
            nvn_plat_log(NVN_PLAT_LOG_RED, "dlss", b);
        }
        nvn_unimpl("dlss", "region", rec);
        return;
    }

    int done = 0, via_temporal = 0;
    // ---------- 时域超分：深度 / 运动向量 / 历史 ----------
    const tex_t *td = d->tex[DLT_DEPTH], *tm = d->tex[DLT_MOTION];
    nvn_gpu_view dv = NULL, mv = NULL;
    int32_t drect[4] = {0}, mrect[4] = {0};
    uint32_t diw = 0, dih = 0, miw = 0, mih = 0;
    if (nvn_gpu_dlss_temporal && td && tm && td->serial && tm->serial &&
        rp_fold_1d_target(td->d.target) == NVN_TEXTURE_TARGET_2D && td->d.samples <= 1 &&
        rp_fold_1d_target(tm->d.target) == NVN_TEXTURE_TARGET_2D && tm->d.samples <= 1) {
        nvn_fmt_info dfi, mfi;
        const int depth_fmt_ok = nvn_fmt_info_of((uint32_t)td->d.format, &dfi) && dfi.depth && dfi.bw == 1 && dfi.bh == 1;
        const int motion_fmt_ok = nvn_fmt_info_of((uint32_t)tm->d.format, &mfi) && mfi.channels >= 2 && !mfi.depth && !mfi.stencil &&
                                  (mfi.kind == NVN_FMT_FLOAT || mfi.kind == NVN_FMT_UNORM || mfi.kind == NVN_FMT_SNORM) && mfi.bw == 1 && mfi.bh == 1;
        if (depth_fmt_ok && motion_fmt_ok) {
            nvn_gpu_view tdv = rp_view_for_plain(td, &vk, c), tmv = rp_view_for_plain(tm, &vk, c);
            if (tdv && tmv && dlss_view_size(tdv, &diw, &dih) && dlss_view_size(tmv, &miw, &mih) &&
                dlss_map_rect(d->base[DLT_DEPTH][0], d->base[DLT_DEPTH][1], d->in_w, d->in_h,
                              (uint32_t)td->d.width, (uint32_t)td->d.height, diw, dih, drect) &&
                dlss_map_rect(d->base[DLT_MOTION][0], d->base[DLT_MOTION][1], d->in_w, d->in_h,
                              (uint32_t)tm->d.width, (uint32_t)tm->d.height, miw, mih, mrect)) {
                dv = tdv; mv = tmv;
            }
        }
        if (dv && mv) {
            struct dlss_hist *hs = dlss_hist_get(d->network, (uint32_t)dr[2], (uint32_t)dr[3],
                                                 d->flags, (uint32_t)tc->d.format, (uint32_t)to->d.format);
            if (hs) {
                nvn_gpu_dlss_params dp; memset(&dp, 0, sizeof dp);
                memcpy(dp.color_rect, sr, sizeof sr);
                memcpy(dp.depth_rect, drect, sizeof drect);
                memcpy(dp.motion_rect, mrect, sizeof mrect);
                dp.dst_w = (uint32_t)dr[2]; dp.dst_h = (uint32_t)dr[3];
                dp.in_w = d->in_w > 0 && (uint32_t)d->in_w <= (uint32_t)gtw ? (uint32_t)d->in_w : (uint32_t)gtw;
                dp.in_h = d->in_h > 0 && (uint32_t)d->in_h <= (uint32_t)gth ? (uint32_t)d->in_h : (uint32_t)gth;
                dp.jitter[0] = d->jitter[0]; dp.jitter[1] = d->jitter[1];   // 真机实测：内容按 +jitter 偏移，EASU 采样同向对齐
                dp.mv_scale[0] = d->mv_scale[0]; dp.mv_scale[1] = d->mv_scale[1];   // 核内按真机实测方向 cur + mv 重投影
                dp.pre_exposure = d->pre_exposure > 0.0f ? d->pre_exposure : 1.0f;
                dp.flags = (d->reset || hs->cur < 0 ? 1u : 0u);
                const int dst = hs->cur == 0 ? 1 : 0;
                const int src = hs->cur >= 0 ? hs->cur : 1 - dst;
                if (nvn_gpu_dlss_temporal(c, sv, dv, mv, hs->v[src], hs->v[dst], &dp)) {
                    NVNcopyRegion a = {0, 0, 0, dr[2], dr[3], 1}, b = {dr[0], dr[1], 0, dr[2], dr[3], 1};
                    nvn_gpu_blit(c, hs->v[dst], &a, ov, &b, 0);
                    hs->cur = dst;
                    done = 1; via_temporal = 1;
                    if (!(g_dlss_said & (1u << 5))) {
                        g_dlss_said |= 1u << 5;
                        char b[260];
                        snprintf(b, sizeof b, "DLSS 求值：时域超分 %dx%d → %dx%d（FSR1 EASU + 深度 / 运动向量历史重投影；jitter %.3f,%.3f mvscale %.1f,%.1f flags %#x，格式 %#x → %#x）",
                                 sr[2], sr[3], dr[2], dr[3], d->jitter[0], d->jitter[1], d->mv_scale[0], d->mv_scale[1], d->flags,
                                 (unsigned)tc->d.format, (unsigned)to->d.format);
                        nvn_plat_log(NVN_PLAT_LOG_INFO, "dlss", b);
                    }
                } else if (!(g_dlss_said & (1u << 6))) {
                    g_dlss_said |= 1u << 6;
                    nvn_plat_log(NVN_PLAT_LOG_WARN, "dlss", "DLSS：时域超分核不可用（管线 / 描述符建不出或参数被拒），回落纯空间 EASU（会随抖动闪）");
                }
            } else if (!(g_dlss_said & (1u << 6))) {
                g_dlss_said |= 1u << 6;
                nvn_plat_log(NVN_PLAT_LOG_RED, "dlss", "DLSS：历史纹理（RGBA16F 可采样 + 可存储）建不出，回落纯空间 EASU（会随抖动闪）");
            }
        } else if (!(g_dlss_said & (1u << 6))) {
            g_dlss_said |= 1u << 6;
            nvn_plat_log(NVN_PLAT_LOG_WARN, "dlss", "DLSS：深度 / 运动向量取不到可采样视图或子矩形不成立，退回纯空间 EASU（会随抖动闪）");
        }
    } else if (!nvn_gpu_dlss_temporal && !(g_dlss_said & (1u << 6))) {
        g_dlss_said |= 1u << 6;
        nvn_plat_log(NVN_PLAT_LOG_WARN, "dlss", "DLSS：后端没有 nvn_gpu_dlss_temporal，退回纯空间 EASU（会随抖动闪）");
    }

    // 1:1 同格式直拷最省也保 alpha；缩放 / 换格式走 EASU + blit。
    const int same_size = sr[2] == dr[2] && sr[3] == dr[3];
    const int same_fmt = tc->d.format == to->d.format;
    const uint32_t icaps = nvn_gpu_format_caps(tc->d.format);
    if (!done && same_size && same_fmt && (icaps & NVN_GPU_FMT_BLIT)) {
        NVNcopyRegion a = {sr[0], sr[1], 0, sr[2], sr[3], 1}, b = {dr[0], dr[1], 0, dr[2], dr[3], 1};
        nvn_gpu_blit(c, sv, &a, ov, &b, 0);
        done = 1;
    }
    if (!done && nvn_gpu_easu) {
        struct dlss_tmp *ut = dlss_tmp_get((uint32_t)dr[2], (uint32_t)dr[3]);
        if (ut) {
            const int32_t ir[4] = {sr[0], sr[1], sr[2], sr[3]};
            nvn_gpu_easu(c, sv, ir, ut->v);
            NVNcopyRegion a = {0, 0, 0, dr[2], dr[3], 1}, b = {dr[0], dr[1], 0, dr[2], dr[3], 1};
            nvn_gpu_blit(c, ut->v, &a, ov, &b, 0);
            done = 1;
        }
    }
    if (!done) {
        // EASU / 临时图不可用：退同格式/可 blit 的线性 blit（画面软，但不是黑屏）
        if ((icaps & NVN_GPU_FMT_BLIT) && (ocaps & NVN_GPU_FMT_BLIT)) {
            NVNcopyRegion a = {sr[0], sr[1], 0, sr[2], sr[3], 1}, b = {dr[0], dr[1], 0, dr[2], dr[3], 1};
            nvn_gpu_blit(c, sv, &a, ov, &b, same_size ? 0 : 1);
            done = 1;
            if (!(g_dlss_said & (1u << 3))) {
                g_dlss_said |= 1u << 3;
                nvn_plat_log(NVN_PLAT_LOG_WARN, "dlss", "DLSS：EASU 核或临时图不可用，退回直拷 / 线性 blit");
            }
        }
    }
    rp_view_pin_end();
    if (!done) { nvn_unimpl("dlss", "no_blit", rec); return; }
    rp_tex_mark_gpu_written(to);
    g_pipe = NULL; g_pipe_cmd = NULL; g_pipe_seg = 0; rp_dirty_all();   // 后端刚录了 EASU 计算核 / 时分核 / blit：下一笔绘制全部重发
    if (!via_temporal && !(g_dlss_said & (1u << 4))) {
        g_dlss_said |= 1u << 4;
        char b[240];
        snprintf(b, sizeof b, "DLSS 求值：FSR1 EASU 空间放大 %dx%d → %dx%d（格式 %#x → %#x；不累计历史 / 不看深度运动）",
                 sr[2], sr[3], dr[2], dr[3], (unsigned)tc->d.format, (unsigned)to->d.format);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "dlss", b);
    }
}
