// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 大池首镜像的未发布空壳（跨局预建共用层 backend_vulkan_pre.inc 的一类，类名 buf，清单 buf_pre.tsv）。
// 后台建由共用层的工作线程调 bp_build_one；共用层的工作线程存活即借用当前 VkDevice，close 在拆设备前等它退出。
// 票与清单持 bp_mu。工作线程在本类里不访问回放、guest 地址、g_bmu，也不跨 Vulkan/I/O 持 bp_mu。
// 预算：本类未认领项自己封顶 320 MiB（BP_LIMIT），再向共用层领（MemAvailable 与显存预算两条水位）。

#define BP_MIB (1024ull * 1024)
#define BP_MIN (4 * BP_MIB)
#define BP_LIMIT (320 * BP_MIB)
#define BP_TTL_NS UINT64_C(60000000000)
#define BP_POOLS 128
#define BP_ROWS 32

enum bp_state { BP_COLD, BP_QUEUED, BP_ALLOCATING, BP_READY, BP_DISPOSING, BP_SPENT };

struct bp_pool {
    uintptr_t addr;
    uint64_t bytes, token, registered_ns, begin_ns, finish_ns, held;
    uint32_t flags;
    enum bp_state state;
    int live, valid, policy;
    nvn_gpu_buf buf;
};

struct bp_row {
    uint64_t bytes, lead_ns;
    uint32_t flags;
    int blocked;
};

struct bp_attempt {
    struct bp_pool *pool;
    uint64_t create_ns, alloc_ns, bind_ns, map_ns, required;
    int diag;
};

static pthread_mutex_t bp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bp_cv;   // 只给前台等「同一份正在建」的领取者用；工作线程归共用层
static _Atomic int bp_active;
static int bp_cv_ready, bp_stopping, bp_diag;
static unsigned bp_saved_rows;
static uint64_t bp_token, bp_reserved;
static struct bp_pool bp_pools[BP_POOLS];
static struct bp_row bp_rows[BP_ROWS];
static const struct pre_kind bp_kind;
// 读数行计数（不开诊断也记）：读进的清单行、后台建好、前台领到、前台冷建（有上局记录却没赶上）、到期作废
enum { BP_STAT_MANIFEST, BP_STAT_PRE_OK, BP_STAT_PRE_HIT, BP_STAT_COLD, BP_STAT_EXPIRED, BP_STAT_N };
static uint64_t bp_stat[BP_STAT_N];

static int buf_memory_policy(int foreground);
static nvn_gpu_rc buf_create_storage(uint64_t bytes, int mem, const void *init, int policy, int publish, int ma_cat,
                                    struct bp_attempt *attempt, nvn_gpu_buf *out, nvn_gpu_err *err);
static int buf_publish(nvn_gpu_buf b);
static void buf_discard(nvn_gpu_buf b);

static void bp_log(const char *fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "buf_pre", line);
}

// 读数行：会话关闭打一次（"summary"）；局中在建好数 / 领到数每到 2 的幂各打一次——真机局大多强停进程、走不到关闭。
//   与 rp_pre / teximg_pre 两类的读数行同一形状（manifest / pre_ok / pre_hit），强停局靠它判跨局命中
static void bp_summary_log(const char *tag) {
    bp_log("%s: manifest=%llu pre_ok=%llu pre_hit=%llu cold=%llu expired=%llu", tag,
           (unsigned long long)__atomic_load_n(&bp_stat[BP_STAT_MANIFEST], __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&bp_stat[BP_STAT_PRE_OK], __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&bp_stat[BP_STAT_PRE_HIT], __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&bp_stat[BP_STAT_COLD], __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&bp_stat[BP_STAT_EXPIRED], __ATOMIC_RELAXED));
}

static void bp_stat_bump(int which, const char *tag) {
    const uint64_t n = __atomic_add_fetch(&bp_stat[which], 1, __ATOMIC_RELAXED);
    if (tag && !(n & (n - 1))) bp_summary_log(tag);
}

static void bp_timeline(const char *event, const struct bp_pool *p, uint64_t at) {
    if (bp_diag)
        bp_log("%s token=%llu bytes=%llu flags=0x%x registered_ns=%llu worker_begin_ns=%llu worker_end_ns=%llu at_ns=%llu",
               event, (unsigned long long)p->token, (unsigned long long)p->bytes, p->flags,
               (unsigned long long)p->registered_ns, (unsigned long long)p->begin_ns,
               (unsigned long long)p->finish_ns, (unsigned long long)at);
}

static void bp_phases(const char *lane, uint64_t token, uint64_t bytes, const struct bp_attempt *t, nvn_gpu_rc r) {
    if (t->diag)
        bp_log("%s token=%llu bytes=%llu req=%llu Create_ns=%llu Allocate_ns=%llu Bind_ns=%llu Map_ns=%llu rc=%d",
               lane, (unsigned long long)token, (unsigned long long)bytes, (unsigned long long)t->required,
               (unsigned long long)t->create_ns, (unsigned long long)t->alloc_ns,
               (unsigned long long)t->bind_ns, (unsigned long long)t->map_ns, (int)r.code);
}

static struct bp_pool *bp_find_locked(uintptr_t addr, int insert) {
    const uint64_t mix = ((uint64_t)addr >> 12) * UINT64_C(0x9e3779b97f4a7c15);
    const size_t slot = (size_t)(mix >> 57);
    struct bp_pool *reusable = NULL;
    for (size_t i = 0; i < BP_POOLS; ++i) {
        struct bp_pool *p = &bp_pools[(slot + i) % BP_POOLS];
        if (p->addr == addr) return p;
        if (!p->addr) return insert ? (reusable ? reusable : p) : NULL;
        if (!p->live && p->state == BP_SPENT && !reusable) reusable = p;
    }
    return insert ? reusable : NULL;
}

static struct bp_row *bp_row_locked(uint64_t bytes, uint32_t flags) {
    struct bp_row *empty = NULL;
    for (size_t i = 0; i < BP_ROWS; ++i) {
        struct bp_row *row = &bp_rows[i];
        if (row->bytes == bytes && row->flags == flags) return row;
        if (!row->bytes && !empty) empty = row;
    }
    return empty;
}

static void bp_cancel_locked(struct bp_pool *p) {
    p->valid = 0;
    if (p->state == BP_COLD || p->state == BP_QUEUED) p->state = BP_SPENT;
    pthread_cond_broadcast(&bp_cv);
    // 已建好的份要由共用层工作线程（bp_expire）拆：它等的是 pre_cv，不叫醒就要睡到票据过期（60 秒），
    //   同地址的前台新建在这期间一直等拆完
    if (p->state == BP_READY) pre_kick();
}

static void bp_schedule_locked(struct bp_pool *p) {
    if (!p->valid || p->state != BP_COLD || p->bytes > BP_LIMIT) return;
    const struct bp_row *row = bp_row_locked(p->bytes, p->flags);
    if (row && row->bytes && !row->blocked) {
        p->state = BP_QUEUED;
        pre_kick();
    }
}

int nvn_vk_buf_pre_enabled(void) {
    return atomic_load_explicit(&bp_active, memory_order_acquire);
}

void nvn_vk_buf_pre_pool_add(const void *mem, uint64_t bytes, uint32_t flags) {
    if (!nvn_vk_buf_pre_enabled() || !mem || bytes <= BP_MIN) return;
    const uintptr_t addr = (uintptr_t)mem;
    pthread_mutex_lock(&bp_mu);
    if (bp_stopping) {
        pthread_mutex_unlock(&bp_mu);
        return;
    }
    int ambiguous = 0;
    for (size_t i = 0; i < BP_POOLS; ++i) {
        struct bp_pool *p = &bp_pools[i];
        if (p->live && p->bytes == bytes && p->flags == flags) {
            bp_cancel_locked(p);
            ambiguous = 1;
        }
    }
    if (ambiguous) {
        struct bp_row *row = bp_row_locked(bytes, flags);
        if (row) {
            if (row->bytes && !row->blocked) pre_dirty(&bp_kind);
            *row = (struct bp_row){.bytes = bytes, .flags = flags, .blocked = 1};
        }
    }
    struct bp_pool *p = bp_find_locked(addr, 1);
    if (p && !p->live && (!p->addr || p->state == BP_SPENT)) {
        *p = (struct bp_pool){.addr = addr, .bytes = bytes, .token = ++bp_token,
                             .registered_ns = now_ns(), .flags = flags,
                             .state = BP_COLD, .live = 1, .valid = !ambiguous};
        bp_timeline("register", p, p->registered_ns);
        bp_schedule_locked(p);
    }
    pthread_mutex_unlock(&bp_mu);
}

void nvn_vk_buf_pre_pool_invalidate(const void *mem, uint64_t bytes) {
    if (!nvn_vk_buf_pre_enabled()) return;
    const uint64_t lo = (uintptr_t)mem, hi = add_sat(lo, bytes);
    pthread_mutex_lock(&bp_mu);
    for (size_t i = 0; i < BP_POOLS; ++i) {
        struct bp_pool *p = &bp_pools[i];
        if (p->live && p->addr < hi && lo < add_sat(p->addr, p->bytes))
            bp_cancel_locked(p);
    }
    pthread_mutex_unlock(&bp_mu);
}

void nvn_vk_buf_pre_pool_del(const void *mem) {
    if (!nvn_vk_buf_pre_enabled()) return;
    pthread_mutex_lock(&bp_mu);
    struct bp_pool *p = bp_find_locked((uintptr_t)mem, 0);
    if (p && p->live) {
        bp_cancel_locked(p);
        p->live = 0;
    }
    pthread_mutex_unlock(&bp_mu);
}

void nvn_vk_buf_pre_used(const void *mem, uint64_t token) {
    if (!token) return;
    pthread_mutex_lock(&bp_mu);
    const struct bp_pool *p = bp_find_locked((uintptr_t)mem, 0);
    if (!bp_stopping && p && p->valid && p->token == token) {
        struct bp_row *row = bp_row_locked(p->bytes, p->flags);
        if (row && !row->bytes) {
            *row = (struct bp_row){.bytes = p->bytes, .lead_ns = now_ns() - p->registered_ns, .flags = p->flags};
            pre_dirty(&bp_kind);
        }
    }
    pthread_mutex_unlock(&bp_mu);
}

static int bp_reserve(struct bp_pool *p, uint64_t need) {
    pthread_mutex_lock(&bp_mu);
    const char *why = NULL;
    if (bp_stopping) why = "stopping";
    else if (!p->valid || now_ns() - p->registered_ns >= BP_TTL_NS) why = "stale";
    else if (!(need <= BP_LIMIT - bp_reserved)) why = "kind_cap";
    else {
        bp_reserved += need;   // 先占本类额度，共用层不给再退
        p->held = need;
    }
    pthread_mutex_unlock(&bp_mu);
    if (!why && !pre_budget_take(need, &why)) {
        pthread_mutex_lock(&bp_mu);
        bp_reserved -= need;
        p->held = 0;
        pthread_mutex_unlock(&bp_mu);
    }
    if (why && bp_diag)
        bp_log("reserve-denied token=%llu req=%llu why=%s reserved=%llu limit=%llu",
               (unsigned long long)p->token, (unsigned long long)need, why,
               (unsigned long long)bp_reserved, (unsigned long long)BP_LIMIT);
    return !why;
}

// 清单正文（头由共用层核过：设备指纹 + title / content / modules）：每行「字节数\t标志（8 位十六进制）\t首用前置纳秒」。
//   任一行不规范就整份不用（同原版：宁可这局不预建，不按半份猜）。
static void bp_parse(const char *body, size_t len, struct bp_row out[BP_ROWS]) {
    size_t n = 0;
    for (size_t at = 0; at < len;) {
        const char *nl = memchr(body + at, '\n', len - at);
        if (!nl) goto invalid;   // 最后一行也必须以换行结尾
        char line[96];
        const size_t ln = (size_t)(nl - (body + at)) + 1;
        if (ln >= sizeof line) goto invalid;
        memcpy(line, body + at, ln);
        line[ln] = 0;
        at += ln;
        unsigned long long bytes, lead;
        unsigned flags;
        int end = -1;
        if (n == BP_ROWS || sscanf(line, "%llu\t%x\t%llu%n", &bytes, &flags, &lead, &end) != 3 ||
            end < 0 || strcmp(line + end, "\n") || bytes <= BP_MIN || bytes > BP_LIMIT || lead == 0 ||
            lead > INT64_MAX)
            goto invalid;
        char canonical[96];
        snprintf(canonical, sizeof canonical, "%llu\t%08x\t%llu\n", bytes, flags, lead);
        if (strcmp(line, canonical)) goto invalid;
        for (size_t i = 0; i < n; ++i)
            if (out[i].bytes == bytes && out[i].flags == flags) goto invalid;
        out[n++] = (struct bp_row){.bytes = bytes, .lead_ns = lead, .flags = flags};
    }
    return;
invalid:
    memset(out, 0, BP_ROWS * sizeof *out);
    if (bp_diag) bp_log("manifest ignored: invalid rows");
}

// 共用层回调：读到清单 → 并进本局记录、按记录给已登记的池排队
static void bp_load(const char *body, size_t len) {
    struct bp_row disk[BP_ROWS] = {0};
    bp_parse(body, len, disk);
    uint64_t rows = 0;
    while (rows < BP_ROWS && disk[rows].bytes) rows++;
    __atomic_store_n(&bp_stat[BP_STAT_MANIFEST], rows, __ATOMIC_RELAXED);
    pthread_mutex_lock(&bp_mu);
    for (size_t i = 0; i < BP_ROWS && disk[i].bytes; ++i) {
        struct bp_row *r = bp_row_locked(disk[i].bytes, disk[i].flags);
        if (r && !r->bytes) *r = disk[i];
        else if (r && r->blocked) pre_dirty(&bp_kind);
    }
    if (!bp_stopping)
        for (size_t i = 0; i < BP_POOLS; ++i) bp_schedule_locked(&bp_pools[i]);
    pthread_mutex_unlock(&bp_mu);
}

static void bp_save(FILE *out) {
    struct bp_row rows[BP_ROWS];
    pthread_mutex_lock(&bp_mu);
    memcpy(rows, bp_rows, sizeof rows);
    pthread_mutex_unlock(&bp_mu);
    unsigned count = 0;
    for (size_t i = 0; i < BP_ROWS; ++i) {
        const struct bp_row *r = &rows[i];
        if (!r->bytes || r->blocked) continue;
        fprintf(out, "%llu\t%08x\t%llu\n", (unsigned long long)r->bytes, r->flags, (unsigned long long)r->lead_ns);
        ++count;
    }
    bp_saved_rows = count;
}

static void bp_saved(int ok) {
    if (bp_diag) {
        if (ok) bp_log("manifest published rows=%u", bp_saved_rows);
        else bp_log("manifest write failed");
    }
}

#ifdef S2A_BUF_PRE_TEST
// 只移动被测票的登记时刻，让真实 60 秒到期逻辑在一次短测试里执行。
void nvn_vk_buf_pre_test_expire(const void *mem) {
    pthread_mutex_lock(&bp_mu);
    struct bp_pool *p = bp_find_locked((uintptr_t)mem, 0);
    if (p && p->state == BP_READY) p->registered_ns = now_ns() - BP_TTL_NS;
    pthread_cond_broadcast(&bp_cv);
    pthread_mutex_unlock(&bp_mu);
    pre_kick();
}
#endif

// 还额度：本类账与共用层账一起还（共用层只在 pre_mu 下记账，bp_mu → pre_mu 的顺序全文一致）
static void bp_give_locked(struct bp_pool *p) {
    bp_reserved -= p->held;
    pre_budget_give(p->held);
    p->held = 0;
}

static void bp_drop_locked(struct bp_pool *p) {
    nvn_gpu_buf b = p->buf;
    p->buf = NULL;
    p->state = BP_DISPOSING;
    pthread_mutex_unlock(&bp_mu);
    if (b) buf_discard(b);
    pthread_mutex_lock(&bp_mu);
    bp_give_locked(p);
    p->state = BP_SPENT;
    pthread_cond_broadcast(&bp_cv);
}

// 共用层回调：回收作废 / 到期 / 停止时的就绪项，到期的排队项作废；回下一个就绪项到期时刻
static uint64_t bp_expire(uint64_t now) {
    uint64_t next = UINT64_MAX;
    pthread_mutex_lock(&bp_mu);
    for (size_t i = 0; i < BP_POOLS; ++i) {
        struct bp_pool *p = &bp_pools[i];
        const uint64_t expires = add_sat(p->registered_ns, BP_TTL_NS);
        if (p->state == BP_READY) {
            if (!p->valid || bp_stopping || now >= expires) {
                bp_timeline(now >= expires ? "expire" : "discard", p, now);
                if (now >= expires) bp_stat_bump(BP_STAT_EXPIRED, NULL);
                bp_drop_locked(p);   // 中途放锁：表可能变，从头再扫
                i = (size_t)-1;
                next = UINT64_MAX;
                continue;
            }
            if (expires < next) next = expires;
        } else if (p->state == BP_QUEUED && !bp_stopping && now >= expires) p->state = BP_SPENT;
    }
    pthread_mutex_unlock(&bp_mu);
    return next;
}

// 共用层回调：按「首用预计时刻 = 登记 + 上局前置时长」最早的排队项建一份；没有排队项回 0
static int bp_build_one(uint64_t now) {
    pthread_mutex_lock(&bp_mu);
    struct bp_pool *work = NULL;
    uint64_t best = UINT64_MAX;
    for (size_t i = 0; i < BP_POOLS && !bp_stopping; ++i) {
        struct bp_pool *p = &bp_pools[i];
        if (p->state != BP_QUEUED || now >= add_sat(p->registered_ns, BP_TTL_NS)) continue;
        const struct bp_row *row = bp_row_locked(p->bytes, p->flags);
        if (row && row->bytes && !row->blocked) {
            const uint64_t expected = add_sat(p->registered_ns, row->lead_ns);
            if (expected < best) { work = p; best = expected; }
        }
    }
    if (!work) { pthread_mutex_unlock(&bp_mu); return 0; }
    work->state = BP_ALLOCATING;
    work->policy = buf_memory_policy(0);
    work->begin_ns = now_ns();
    bp_timeline("worker-begin", work, work->begin_ns);
    struct bp_attempt attempt = {.pool = work, .diag = bp_diag};
    pthread_mutex_unlock(&bp_mu);
    nvn_gpu_buf b = NULL;
    nvn_gpu_err err;
    nvn_gpu_rc r = buf_create_storage(work->bytes, NVN_GPU_MEM_SHARED, NULL, work->policy, 0,
                                     NVK_MA_BUF_PRE, &attempt, &b, &err);
    bp_phases("worker-cold", work->token, work->bytes, &attempt, r);
    pthread_mutex_lock(&bp_mu);
    work->buf = b;
    work->finish_ns = now_ns();
    bp_timeline(nvn_gpu_ok(r) ? "worker-end" : "worker-rejected", work, work->finish_ns);
    if (b && work->valid && !bp_stopping && work->finish_ns - work->registered_ns < BP_TTL_NS) {
        work->state = BP_READY;
        bp_timeline("worker-ready", work, work->finish_ns);
        bp_stat_bump(BP_STAT_PRE_OK, "summary（局中：建好到 2 的幂）");
        pthread_cond_broadcast(&bp_cv);
    } else {
        if (b) bp_timeline("worker-discard", work, work->finish_ns);
        bp_drop_locked(work);
    }
    pthread_mutex_unlock(&bp_mu);
    return 1;
}

// 共用层回调：停止。置停止、叫醒前台等待者（它们回「正在关闭」）
void nvn_vk_buf_pre_stop(void) {
    pthread_mutex_lock(&bp_mu);
    bp_stopping = 1;
    if (bp_cv_ready) pthread_cond_broadcast(&bp_cv);
    pthread_mutex_unlock(&bp_mu);
}

// 共用层回调：工作线程退出前放掉全部未认领的就绪项
static void bp_drop_all(void) {
    pthread_mutex_lock(&bp_mu);
    for (size_t i = 0; i < BP_POOLS; ++i) {
        struct bp_pool *p = &bp_pools[i];
        if (p->state == BP_READY) {
            bp_timeline("discard", p, now_ns());
            bp_drop_locked(p);
            i = (size_t)-1;
        }
    }
    pthread_mutex_unlock(&bp_mu);
}

static const struct pre_kind bp_kind = {
    .name = "buf", .file = "buf_pre.tsv", .order = 2, .debounce_ns = 0,
    .load = bp_load, .save = bp_save, .saved = bp_saved, .build_one = bp_build_one,
    .expire = bp_expire, .stop = nvn_vk_buf_pre_stop, .drop_all = bp_drop_all,
};

// 会话开始（provider_nvk.c，带游戏身份）：登记本类。作用域 = 设备指纹（共用层）+ title / content / modules
void nvn_vk_buf_pre_start(const char *dir, const char *title, const char *content, const char *modules) {
    if (!dir || !title || !*title || !content || !*content || !modules || !*modules ||
        !nvn_plat_flag("nvk_buf_pre", 1)) return;
    char extra[384];
    if (snprintf(extra, sizeof extra, "%s/%s/%s", title, content, modules) >= (int)sizeof extra) return;
    pthread_mutex_lock(&bp_mu);
    const int ok = bp_cv_ready && !bp_stopping;
    if (ok) bp_diag = nvn_plat_flag("nvk_buf_pre_diag", 0) != 0;
    pthread_mutex_unlock(&bp_mu);
    if (ok && pre_activate(&bp_kind, dir, extra)) atomic_store_explicit(&bp_active, 1, memory_order_release);
}

static void bp_open(void) {
    pthread_mutex_lock(&bp_mu);
    if (!bp_cv_ready) {
        pthread_condattr_t attr;
        if (pthread_condattr_init(&attr) == 0) {
            if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0)
                bp_cv_ready = pthread_cond_init(&bp_cv, &attr) == 0;
            pthread_condattr_destroy(&attr);
        }
    }
    memset(bp_pools, 0, sizeof bp_pools);
    memset(bp_rows, 0, sizeof bp_rows);
    bp_stopping = bp_diag = 0;
    bp_reserved = 0;
    memset(bp_stat, 0, sizeof bp_stat);
    atomic_store_explicit(&bp_active, 0, memory_order_release);
    pthread_mutex_unlock(&bp_mu);
}

// close：共用层工作线程已退出（pre_stop_until 成功）之后调
static void bp_close(void) {
    const int was = atomic_exchange_explicit(&bp_active, 0, memory_order_acq_rel);
    if (was && (__atomic_load_n(&bp_stat[BP_STAT_MANIFEST], __ATOMIC_RELAXED) ||
                __atomic_load_n(&bp_stat[BP_STAT_PRE_OK], __ATOMIC_RELAXED) ||
                __atomic_load_n(&bp_stat[BP_STAT_COLD], __ATOMIC_RELAXED)))
        bp_summary_log("summary");
}

nvn_gpu_rc nvn_vk_buf_pre_mirror_create(const void *mem, uint64_t bytes, uint64_t *proof,
                                        nvn_gpu_buf *out, nvn_gpu_err *err) {
    *proof = 0;
    if (bytes <= BP_MIN || !nvn_vk_buf_pre_enabled())
        return nvn_gpu_buf_create(bytes, NVN_GPU_MEM_SHARED, NULL, out, err);
    *out = NULL;
    const int policy = buf_memory_policy(1);
    uint64_t token = 0;
    pthread_mutex_lock(&bp_mu);
    struct bp_pool *p = bp_find_locked((uintptr_t)mem, 0);
    int waited = 0;
    for (;;) {
        if (bp_stopping) {
            pthread_mutex_unlock(&bp_mu);
            return fail(err, NVN_GPU_E_STOPPED, "buf_pre 正在关闭");
        }
        if (!p || p->addr != (uintptr_t)mem) break;
        if (p->state == BP_READY) {
            if (p->live && p->valid && p->bytes == bytes && p->policy == policy &&
                now_ns() - p->registered_ns < BP_TTL_NS) {
                if (!buf_publish(p->buf)) {
                    pthread_mutex_unlock(&bp_mu);
                    return fail(err, NVN_GPU_E_STOPPED, "buf_pre 领取时后端正在关闭");
                }
                *out = p->buf;
                p->buf = NULL;
                bp_give_locked(p);
                p->state = BP_SPENT;
                bp_timeline(waited ? "claim-waited" : "claim-ready", p, bp_diag ? now_ns() : 0);
                bp_stat_bump(BP_STAT_PRE_HIT, "summary（局中：命中到 2 的幂）");
                pthread_mutex_unlock(&bp_mu);
                return rc(NVN_GPU_OK);
            }
            // 回收完成前仍由 worker 独占，包含换代、过期或内存策略变化。
            bp_cancel_locked(p);
        } else if (p->state != BP_ALLOCATING && p->state != BP_DISPOSING) {
            if (p->live && p->valid && p->bytes == bytes) token = p->token;
            p->state = BP_SPENT;
            bp_timeline(waited ? "fallback-after-wait" : "foreground", p, bp_diag ? now_ns() : 0);
            break;
        }
        if (!waited) bp_timeline("foreground-wait", p, bp_diag ? now_ns() : 0);
        waited = 1;
        pthread_cond_wait(&bp_cv, &bp_mu);
        p = bp_find_locked((uintptr_t)mem, 0);
    }
    struct bp_attempt attempt = {.diag = bp_diag};
    pthread_mutex_unlock(&bp_mu);
    const uint64_t begin = token && bytes < 8 * BP_MIB ? now_ns() : 0;
    nvn_gpu_buf b = NULL;
    nvn_gpu_rc r = buf_create_storage(bytes, NVN_GPU_MEM_SHARED, NULL, policy, 0, NVK_MA_FRONT_BUF, &attempt, &b, err);
    const uint64_t elapsed = begin ? now_ns() - begin : 0;
    bp_phases("foreground-cold", token, bytes, &attempt, r);
    if (token) bp_stat_bump(BP_STAT_COLD, NULL);
    if (!nvn_gpu_ok(r)) return r;
    if (!buf_publish(b)) {
        buf_discard(b);
        return fail(err, NVN_GPU_E_STOPPED, "buf_pre 首用时后端正在关闭");
    }
    *out = b;
    if (bytes <= BP_LIMIT && (bytes >= 8 * BP_MIB || elapsed >= 3000000)) *proof = token;
    return r;
}
