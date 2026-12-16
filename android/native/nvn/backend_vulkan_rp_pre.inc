// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// RenderPass 跨局轻清单异步预暖（rp_pre.tsv，Step 2D4-B）：
//   1. 动机：Mali 9400 进景长帧实测后端 vkCreateRenderPass 占 12.01 + 8.29 = 20.30 ms；
//      VkRenderPass 不占显存（仅几十 KiB 驱动元数据），且完全由 (natt, ncol, has_depth, att[], col[], dref)
//      与 pass_deps(g.rp_dep_narrow) 唯一确定，无客体地址或像素依赖。
//   2. 做法：记录本局缓存入 g_pc_rp 的唯一 RenderPass 描述符（上限 256 条），挂在跨局预建共用层（backend_vulkan_pre.inc，
//      order 0 = 各类里最先建）：2 秒防抖 + 关闭时落盘 <cache_dir>/rp_pre.tsv（作用域 = 共用层设备指纹 + rp_dep_narrow）；
//      下局共用层工作线程读清单后逐条在 g_pc_mu 锁外 vkCreateRenderPass 并装入 g_pc_rp，前台 pc_pass() 散列快检零创建命中；
//      会话收尾 pre_stop_until 等工作线程退出，句柄由既有 pc_destroy_all() 统一销毁。
//   3. 开关：nvk_rp_pre=1（缺省开；0 = 不登记、不读写盘），nvk_pass_cache=0 时自动关闭。

#define RPP_MAX_ROWS          256u
#define RPP_SAVE_DEBOUNCE_NS  UINT64_C(2000000000)

enum {
    RPP_STAT_MANIFEST_ROWS,
    RPP_STAT_PRE_OK,
    RPP_STAT_PRE_HIT,
    RPP_STAT_SAVED_ROWS,
    RPP_STAT_N
};


struct rpp_key {
    uint32_t natt, ncol;
    int has_depth;
    VkAttachmentDescription att[9];
    VkAttachmentReference col[8], dref;
    uint64_t hash;
};

static pthread_mutex_t g_rpp_mu = PTHREAD_MUTEX_INITIALIZER;   // 护下面除统计外的全部状态
static int g_rpp_on, g_rpp_stopping;
static struct rpp_key g_rpp_rows[RPP_MAX_ROWS];   // 本局记录（含读进来的清单行），落盘用
static uint32_t g_rpp_nrow, g_rpp_saving_n;
static struct rpp_key *g_rpp_disk;                // 清单行（load 时读入），build_one 逐条预暖，做完释放
static uint32_t g_rpp_ndisk, g_rpp_next;
static uint64_t g_rpp_stat[RPP_STAT_N];
static const struct pre_kind rpp_kind;

// 读数行：会话关闭时打一次（tag "summary"）；局中命中数每到 2 的幂、预暖做完各打一次（tag「summary（…）」）——
//   真机局大多强停进程收尾、走不到关闭（12-12 安卓真机：N1 / N2 一行都没有）。
static void rpp_summary_log(const char *tag) {
    char b[220];
    snprintf(b, sizeof b, "%s: manifest=%llu pre_ok=%llu pre_hit=%llu saved=%llu", tag,
             (unsigned long long)__atomic_load_n(&g_rpp_stat[RPP_STAT_MANIFEST_ROWS], __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&g_rpp_stat[RPP_STAT_PRE_OK], __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&g_rpp_stat[RPP_STAT_PRE_HIT], __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&g_rpp_stat[RPP_STAT_SAVED_ROWS], __ATOMIC_RELAXED));
    nvn_plat_log(NVN_PLAT_LOG_INFO, "rp_pre", b);
}

static uint64_t pc_rp_hash_bytes(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (; n >= 8; b += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    if (n) {
        uint64_t w = 0;
        memcpy(&w, b, n);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

static uint64_t pc_rp_key_hash(const struct pc_rp *k) {
    return pc_rp_hash_bytes(k, offsetof(struct pc_rp, rp));
}

static void rpp_key_from_pc(struct rpp_key *dst, const struct pc_rp *src) {
    memset(dst, 0, sizeof *dst);
    dst->natt = src->natt;
    dst->ncol = src->ncol;
    dst->has_depth = src->has_depth;
    if (src->natt) memcpy(dst->att, src->att, src->natt * sizeof src->att[0]);
    if (src->ncol) memcpy(dst->col, src->col, src->ncol * sizeof src->col[0]);
    if (src->has_depth) dst->dref = src->dref;
    dst->hash = src->hash;
}

static void pc_from_rpp_key(struct pc_rp *dst, const struct rpp_key *src) {
    memset(dst, 0, sizeof *dst);
    dst->natt = src->natt;
    dst->ncol = src->ncol;
    dst->has_depth = src->has_depth;
    if (src->natt) memcpy(dst->att, src->att, src->natt * sizeof src->att[0]);
    if (src->ncol) memcpy(dst->col, src->col, src->ncol * sizeof src->col[0]);
    if (src->has_depth) dst->dref = src->dref;
    dst->hash = pc_rp_key_hash(dst);
}

static int rpp_key_eq(const struct rpp_key *a, const struct rpp_key *b) {
    return a->hash == b->hash &&
           a->natt == b->natt && a->ncol == b->ncol && a->has_depth == b->has_depth &&
           (!a->natt || memcmp(a->att, b->att, a->natt * sizeof a->att[0]) == 0) &&
           (!a->ncol || memcmp(a->col, b->col, a->ncol * sizeof a->col[0]) == 0) &&
           (!a->has_depth || memcmp(&a->dref, &b->dref, sizeof a->dref) == 0);
}

static int rpp_parse_u32(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return 0;
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 10);
    if (!end || end == p) return 0;
    *out = (uint32_t)v;
    *pp = end;
    return 1;
}

// 共用层回调（工作线程）：解析正文。任何一行不合格整份不用（与旧格式同一判据）
static uint32_t rpp_parse(const char *body, size_t len, struct rpp_key out[RPP_MAX_ROWS]) {
    uint32_t n = 0;
    size_t at = 0;
    char line[1536];
    int got = 0;
    while (n < RPP_MAX_ROWS && (got = pre_body_line(body, len, &at, line, sizeof line)) == 1) {
        const char *p = line;
        uint32_t natt = 0, ncol = 0, hd = 0;
        if (!rpp_parse_u32(&p, &natt) || !rpp_parse_u32(&p, &ncol) || !rpp_parse_u32(&p, &hd) ||
            natt == 0 || natt > 9 || ncol > 8 || hd > 1)
            return 0;
        struct pc_rp tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.natt = natt;
        tmp.ncol = ncol;
        tmp.has_depth = (int)hd;
        int ok = 1;
        for (uint32_t i = 0; ok && i < natt; i++) {
            uint32_t v[9];
            for (int k = 0; k < 9; k++) if (!rpp_parse_u32(&p, &v[k])) { ok = 0; break; }
            if (!ok) break;
            tmp.att[i].flags = (VkAttachmentDescriptionFlags)v[0];
            tmp.att[i].format = (VkFormat)v[1];
            tmp.att[i].samples = (VkSampleCountFlagBits)v[2];
            tmp.att[i].loadOp = (VkAttachmentLoadOp)v[3];
            tmp.att[i].storeOp = (VkAttachmentStoreOp)v[4];
            tmp.att[i].stencilLoadOp = (VkAttachmentLoadOp)v[5];
            tmp.att[i].stencilStoreOp = (VkAttachmentStoreOp)v[6];
            tmp.att[i].initialLayout = (VkImageLayout)v[7];
            tmp.att[i].finalLayout = (VkImageLayout)v[8];
        }
        for (uint32_t i = 0; ok && i < ncol; i++) {
            uint32_t a = 0, l = 0;
            if (!rpp_parse_u32(&p, &a) || !rpp_parse_u32(&p, &l)) { ok = 0; break; }
            tmp.col[i].attachment = a;
            tmp.col[i].layout = (VkImageLayout)l;
        }
        if (ok && hd) {
            uint32_t a = 0, l = 0;
            if (!rpp_parse_u32(&p, &a) || !rpp_parse_u32(&p, &l)) ok = 0;
            else { tmp.dref.attachment = a; tmp.dref.layout = (VkImageLayout)l; }
        }
        while (*p == ' ' || *p == '\t') p++;
        if (!ok || *p != '\n') return 0;
        tmp.hash = pc_rp_key_hash(&tmp);
        rpp_key_from_pc(&out[n++], &tmp);
    }
    return got < 0 ? 0 : n;
}

static void rpp_load(const char *body, size_t len) {
    struct rpp_key *disk = calloc(RPP_MAX_ROWS, sizeof *disk);
    if (!disk) return;
    const uint32_t n = body && len ? rpp_parse(body, len, disk) : 0;
    __atomic_store_n(&g_rpp_stat[RPP_STAT_MANIFEST_ROWS], n, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_rpp_mu);
    for (uint32_t i = 0; i < n && g_rpp_nrow < RPP_MAX_ROWS; i++) {
        int found = 0;
        for (uint32_t j = 0; j < g_rpp_nrow; j++) {
            if (rpp_key_eq(&g_rpp_rows[j], &disk[i])) { found = 1; break; }
        }
        if (!found) g_rpp_rows[g_rpp_nrow++] = disk[i];
    }
    if (n && !g_rpp_stopping && !g_rpp_disk) {
        g_rpp_disk = disk;
        g_rpp_ndisk = n;
        g_rpp_next = 0;
        disk = NULL;
    }
    pthread_mutex_unlock(&g_rpp_mu);
    free(disk);
    if (!n) rpp_summary_log("summary（局中：预暖做完）");   // 清单文件在、0 行（含旧格式整份弃用）：同改前照打，manifest=0
}

static void rpp_save(FILE *out) {
    pthread_mutex_lock(&g_rpp_mu);
    const uint32_t n = g_rpp_nrow;
    struct rpp_key *rows = n ? malloc(n * sizeof *rows) : NULL;
    if (rows) memcpy(rows, g_rpp_rows, n * sizeof *rows);
    pthread_mutex_unlock(&g_rpp_mu);
    for (uint32_t i = 0; rows && i < n; i++) {
        const struct rpp_key *r = &rows[i];
        fprintf(out, "%u %u %u", r->natt, r->ncol, r->has_depth ? 1u : 0u);
        for (uint32_t j = 0; j < r->natt; j++) {
            const VkAttachmentDescription *a = &r->att[j];
            fprintf(out, " %u %u %u %u %u %u %u %u %u",
                    (unsigned)a->flags, (unsigned)a->format, (unsigned)a->samples,
                    (unsigned)a->loadOp, (unsigned)a->storeOp,
                    (unsigned)a->stencilLoadOp, (unsigned)a->stencilStoreOp,
                    (unsigned)a->initialLayout, (unsigned)a->finalLayout);
        }
        for (uint32_t j = 0; j < r->ncol; j++)
            fprintf(out, " %u %u", (unsigned)r->col[j].attachment, (unsigned)r->col[j].layout);
        if (r->has_depth) fprintf(out, " %u %u", (unsigned)r->dref.attachment, (unsigned)r->dref.layout);
        fputc('\n', out);
    }
    free(rows);
    g_rpp_saving_n = rows ? n : 0;   // 只在工作线程读写（save → saved 紧挨着调）
}

static void rpp_saved(int ok) {
    if (ok && g_rpp_saving_n) __atomic_store_n(&g_rpp_stat[RPP_STAT_SAVED_ROWS], g_rpp_saving_n, __ATOMIC_RELAXED);
}

static void rpp_prewarm_one(const struct rpp_key *rk) {
    struct pc_rp k;
    pc_from_rpp_key(&k, rk);

    // 先查 g_pc_rp，前台已建则跳过
    pthread_mutex_lock(&g_pc_mu);
    for (uint32_t i = 0; i < g_pc_nrp; i++) {
        if (g_pc_rp[i].hash == k.hash && memcmp(&g_pc_rp[i], &k, offsetof(struct pc_rp, rp)) == 0) {
            pthread_mutex_unlock(&g_pc_mu);
            return;
        }
    }
    pthread_mutex_unlock(&g_pc_mu);

    VkSubpassDescription sp;
    memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = k.ncol;
    sp.pColorAttachments = k.ncol ? k.col : NULL;
    sp.pDepthStencilAttachment = k.has_depth ? &k.dref : NULL;
    // 依赖条数与现建通道 / 建管线模板同口径（backend_vulkan.c：nvk_pass_overlap 开时 0 条外部依赖，屏障放在通道外）。
    //   缓存键（附件 / 引用）不含依赖：预暖若照旧按 2 条建，现建同键命中后与 0 条依赖的管线模板不兼容（VUID-vkCmdDraw-renderPass-02684，
    //   12-12 main 910937020 合入后 pipe-cache-ctl 夹具红）。重叠开关整局不变，所以按本局取值建即可。
    VkSubpassDependency dep[2];
    const uint32_t ndep = g.pass_overlap ? 0u : 2u;
    if (ndep) pass_deps(dep);
    VkRenderPassCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = k.natt;
    ci.pAttachments = k.att;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    ci.dependencyCount = ndep;
    ci.pDependencies = ndep ? dep : NULL;

    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(g.d, &ci, NULL, &pass) != VK_SUCCESS) return;

    int inserted = 0;
    pthread_mutex_lock(&g_pc_mu);
    int dup = 0;
    for (uint32_t i = 0; i < g_pc_nrp; i++) {
        if (g_pc_rp[i].hash == k.hash && memcmp(&g_pc_rp[i], &k, offsetof(struct pc_rp, rp)) == 0) {
            dup = 1;
            break;
        }
    }
    if (!dup) {
        if (g_pc_nrp == g_pc_rpcap) {
            uint32_t cap = g_pc_rpcap ? g_pc_rpcap * 2 : 64;
            struct pc_rp *n = realloc(g_pc_rp, cap * sizeof *n);
            if (n) { g_pc_rp = n; g_pc_rpcap = cap; }
        }
        if (g_pc_nrp < g_pc_rpcap) {
            k.rp = pass;
            k.prewarmed = 1;
            g_pc_rp[g_pc_nrp++] = k;
            inserted = 1;
        }
    }
    pthread_mutex_unlock(&g_pc_mu);

    if (inserted) {
        __atomic_fetch_add(&g_rpp_stat[RPP_STAT_PRE_OK], 1, __ATOMIC_RELAXED);
    } else {
        vkDestroyRenderPass(g.d, pass, NULL);
    }
}

// 共用层回调（工作线程）：预暖下一条清单行。全部做完打一次局中读数行、释放清单
static int rpp_build_one(uint64_t now) {
    (void)now;
    pthread_mutex_lock(&g_rpp_mu);
    if (!g_rpp_disk || g_rpp_stopping) {
        pthread_mutex_unlock(&g_rpp_mu);
        return 0;
    }
    if (g_rpp_next == g_rpp_ndisk) {
        struct rpp_key *done = g_rpp_disk;
        g_rpp_disk = NULL;
        g_rpp_ndisk = g_rpp_next = 0;
        pthread_mutex_unlock(&g_rpp_mu);
        free(done);
        rpp_summary_log("summary（局中：预暖做完）");
        return 1;
    }
    const struct rpp_key row = g_rpp_disk[g_rpp_next++];
    pthread_mutex_unlock(&g_rpp_mu);
    rpp_prewarm_one(&row);
    return 1;
}

static void rpp_stop(void) {
    pthread_mutex_lock(&g_rpp_mu);
    g_rpp_stopping = 1;
    pthread_mutex_unlock(&g_rpp_mu);
}

static void rpp_drop_all(void) {
    pthread_mutex_lock(&g_rpp_mu);
    struct rpp_key *disk = g_rpp_disk;
    g_rpp_disk = NULL;
    g_rpp_ndisk = g_rpp_next = 0;
    pthread_mutex_unlock(&g_rpp_mu);
    free(disk);
}

static const struct pre_kind rpp_kind = {
    .name = "rp", .file = "rp_pre.tsv", .order = 0, .debounce_ns = RPP_SAVE_DEBOUNCE_NS,
    .load = rpp_load, .save = rpp_save, .saved = rpp_saved, .build_one = rpp_build_one,
    .stop = rpp_stop, .drop_all = rpp_drop_all,
};

static void rpp_note_new(const struct pc_rp *k) {
    if (!g_rpp_on) return;
    struct rpp_key rk;
    rpp_key_from_pc(&rk, k);
    int added = 0;
    pthread_mutex_lock(&g_rpp_mu);
    if (!g_rpp_stopping && g_rpp_nrow < RPP_MAX_ROWS) {
        int found = 0;
        for (uint32_t i = 0; i < g_rpp_nrow; i++) {
            if (rpp_key_eq(&g_rpp_rows[i], &rk)) { found = 1; break; }
        }
        if (!found) {
            g_rpp_rows[g_rpp_nrow++] = rk;
            added = 1;
        }
    }
    pthread_mutex_unlock(&g_rpp_mu);
    if (added) pre_dirty(&rpp_kind);
}

// nvn_gpu_open（pre_open 之后）：清本局状态、登记到共用层
static void rpp_open(const char *cache_dir) {
    pthread_mutex_lock(&g_rpp_mu);
    memset(g_rpp_rows, 0, sizeof g_rpp_rows);
    g_rpp_nrow = g_rpp_saving_n = 0;
    free(g_rpp_disk);
    g_rpp_disk = NULL;
    g_rpp_ndisk = g_rpp_next = 0;
    memset(g_rpp_stat, 0, sizeof g_rpp_stat);
    g_rpp_stopping = 0;
    g_rpp_on = !g.dynrender && (nvn_plat_flag("nvk_rp_pre", 1) != 0) && (nvn_plat_flag("nvk_pass_cache", 1) != 0);
    pthread_mutex_unlock(&g_rpp_mu);
    char extra[32];
    snprintf(extra, sizeof extra, "dep%u", (unsigned)g.rp_dep_narrow);
    if (g_rpp_on && cache_dir && cache_dir[0] && !pre_activate(&rpp_kind, cache_dir, extra)) g_rpp_on = 0;
}

// nvn_gpu_close：共用层工作线程已退出（pre_stop_until 成功）之后调，打会话读数行
static void rpp_close(void) {
    uint64_t st[RPP_STAT_N];
    for (int i = 0; i < RPP_STAT_N; i++) st[i] = __atomic_load_n(&g_rpp_stat[i], __ATOMIC_RELAXED);
    if (g_rpp_on && (st[RPP_STAT_MANIFEST_ROWS] || st[RPP_STAT_PRE_OK] || st[RPP_STAT_SAVED_ROWS])) rpp_summary_log("summary");
}

void nvn_vk_rp_pre_stats(uint64_t out[RPP_STAT_N]) {
    if (!out) return;
    for (int i = 0; i < RPP_STAT_N; i++) out[i] = __atomic_load_n(&g_rpp_stat[i], __ATOMIC_RELAXED);
}
