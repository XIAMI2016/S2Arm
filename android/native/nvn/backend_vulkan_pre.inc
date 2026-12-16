// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 跨局预建共用层：按上局首用记录、开局后台预建的各类（渲染通道 backend_vulkan_rp_pre.inc、空白贴图 / RT backend_vulkan_teximg_pre.inc、
//   大池首份镜像 backend_vulkan_buf_pre.inc）共用一份作用域、清单落盘、显存预算、TTL 节拍和一条后台工作线程。接口说明见各函数注释。
//   各类自管：记录格式（load / save 只碰正文）、预建一项（build_one）、认领协议（READY / QUEUED / ALLOCATING 之类）、自己的锁。
//   共用层的锁 pre_mu 只护本层状态；调各类回调时不持 pre_mu（回调里会拿各类自己的锁、建 Vulkan 对象、读写盘）。
// 关闭：pre_stop_until 置停止、调各类 stop（唤醒各类自己的等待者）、有界等工作线程退出；工作线程退出前把脏清单落盘、调各类 drop_all。
#include "nvk_atomic_file.h"
#include "nvn_vk_thread.h"   // nvk_driver_thread_create（宿主单测直接 include 本文件，不经 backend_vulkan.c）

#define PRE_KINDS 8
#define PRE_MIB (1024ull * 1024)

struct pre_kind {
    const char *name;    // 类名：日志、清单头
    const char *file;    // 清单文件名（放会话缓存目录）；NULL = 不读写清单
    int order;           // 开局先后：0 渲染通道、1 管线、2 贴图 / RT 与大池镜像、3 固定预热；同 order 一组内轮转（每建一项换下一类先）
    uint64_t debounce_ns;                       // 打脏到落盘的防抖（记录少、变得慢的类给 0 = 下一轮就落）；关闭时一律立刻落
    void (*load)(const char *body, size_t n);   // 工作线程：头已核过，只给正文；作用域不符 / 格式旧给 (NULL, 0)（文件在、0 行），读不到文件不调
    void (*save)(FILE *out);                    // 工作线程：写正文（不含头）
    void (*saved)(int ok);                      // 工作线程：落盘结果（可空，给本类记日志 / 计数）
    int (*build_one)(uint64_t now);             // 工作线程：建一项。1 = 建了（或处理了一项），0 = 现在没活
    uint64_t (*expire)(uint64_t now);           // 工作线程：回收到期 / 作废的未认领项，回下一个到期时刻（UINT64_MAX = 没有）
    void (*stop)(void);                         // 任意线程：置本类停止、叫醒本类等待者（不等）
    void (*drop_all)(void);                     // 工作线程退出前：释放全部未认领项
};

struct pre_slot {
    const struct pre_kind *k;
    char path[600], scope[512];
    int loaded, dirty;
    uint64_t dirty_since;
};

static pthread_mutex_t pre_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pre_cv;
static pthread_t pre_thread;
static int pre_cv_ready, pre_started, pre_running, pre_stopping, pre_kicked, pre_nslot;
static uint64_t pre_reserved;   // 已领未还的预算（各类未认领项的显存）
static struct pre_slot pre_slots[PRE_KINDS];
static int pre_rr[PRE_KINDS];    // 同 order 一组内轮转的起点（按排序后组首下标记；只工作线程读写）
static char pre_fp[256];        // 设备 / 驱动指纹（nvn_gpu_open 时定）

int nvn_gpu_memory_budget(uint64_t *usage, uint64_t *budget);
const s2a_host_api_v1 *s2a_host_get(void) __attribute__((weak));
#if defined(S2A_PRE_TEST) || defined(S2A_BUF_PRE_TEST)
// 单测替身：返回 > 0 时用 *avail / *total 代替宿主读数、用 *use / *bud 代替显存预算读数；否则照常读
int pre_test_meminfo(uint64_t *avail, uint64_t *total) __attribute__((weak));
int pre_test_vk_budget(uint64_t *use, uint64_t *bud) __attribute__((weak));
#endif

static void pre_log(const char *fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pre", line);
}

static struct pre_slot *pre_slot_locked(const struct pre_kind *k) {
    for (int i = 0; i < pre_nslot; i++) if (pre_slots[i].k == k) return &pre_slots[i];
    return NULL;
}

// 没有宿主内存接口时（宿主单测、未接宿主表的进程）直接读 /proc/meminfo，与安卓 / 鸿蒙宿主 meminfo_query 同一来源
static int pre_proc_meminfo(uint64_t *avail, uint64_t *total) {
    FILE *f = fopen("/proc/meminfo", "re");
    if (!f) return 0;
    unsigned long long t = 0, a = 0, kb;
    char line[160];
    while ((!t || !a) && fgets(line, sizeof line, f)) {
        if (!t && sscanf(line, "MemTotal: %llu kB", &kb) == 1) t = kb * 1024ull;
        else if (!a && sscanf(line, "MemAvailable: %llu kB", &kb) == 1) a = kb * 1024ull;
    }
    fclose(f);
    if (!t || !a) return 0;
    *total = t; *avail = a;
    return 1;
}

// 清单正文逐行读：把 body[*at..] 的下一行（含结尾换行）拷进 line。1 = 读到一行，0 = 读完，-1 = 行太长或最后一行没换行
static int pre_body_line(const char *body, size_t n, size_t *at, char *line, size_t cap) {
    if (*at >= n) return 0;
    const char *nl = memchr(body + *at, '\n', n - *at);
    if (!nl) return -1;
    const size_t ln = (size_t)(nl - (body + *at)) + 1;
    if (ln >= cap) return -1;
    memcpy(line, body + *at, ln);
    line[ln] = 0;
    *at += ln;
    return 1;
}

// 预算：两条水位都过才给。① 宿主 MemAvailable ≥ need + clamp(MemTotal / 12, 512 MiB, 1 GiB)（已领的显存已经算在
//   MemAvailable 里，不再另加）；② VK_EXT_memory_budget 用量 + need ≤ 预算的 85%（扩展没启用就只看①）。
//   没有固定合计上限（四类开局同时在建的峰值没有实测，写死会互挤）；nvk_pre_mb > 0 时作诊断用硬上限。
//   成功返回 1 并记账；失败返回 0，*why 给原因（mem_unknown / mem_low / vk_budget / cap / stopping）。
static int pre_budget_take(uint64_t bytes, const char **why) {
    const char *reason = NULL;
    uint64_t avail = 0, total = 0, use = 0, bud = 0;
    int mem_ok = 0, vk_ok = 0;
#if defined(S2A_PRE_TEST) || defined(S2A_BUF_PRE_TEST)
    if (pre_test_meminfo && pre_test_meminfo(&avail, &total)) mem_ok = 1;
    else
#endif
    {
        const s2a_host_api_v1 *host = s2a_host_get ? s2a_host_get() : NULL;
        s2a_host_meminfo memory = {.size = sizeof memory};
        if (host && host->meminfo && host->meminfo->query && host->meminfo->query(host->host, &memory) == 0 && memory.total_bytes) {
            avail = memory.available_bytes; total = memory.total_bytes; mem_ok = 1;
        } else mem_ok = pre_proc_meminfo(&avail, &total);
    }
#if defined(S2A_PRE_TEST) || defined(S2A_BUF_PRE_TEST)
    if (pre_test_vk_budget && pre_test_vk_budget(&use, &bud) > 0) vk_ok = 1;
    else
#endif
    vk_ok = nvn_gpu_memory_budget(&use, &bud) && bud;
    uint64_t headroom = total / 12;
    if (headroom < 512 * PRE_MIB) headroom = 512 * PRE_MIB;
    if (headroom > 1024 * PRE_MIB) headroom = 1024 * PRE_MIB;
    const int cap_mb = nvn_plat_flag("nvk_pre_mb", 0);
    pthread_mutex_lock(&pre_mu);
    if (pre_stopping) reason = "stopping";
    else if (!mem_ok) reason = "mem_unknown";
    else if (avail < add_sat(headroom, bytes)) reason = "mem_low";
    else if (vk_ok && add_sat(use, bytes) > bud / 100 * 85) reason = "vk_budget";
    else if (cap_mb > 0 && add_sat(pre_reserved, bytes) > (uint64_t)cap_mb * PRE_MIB) reason = "cap";
    if (!reason) pre_reserved += bytes;
    pthread_mutex_unlock(&pre_mu);
    if (why) *why = reason;
    return !reason;
}

static void pre_budget_give(uint64_t bytes) {
    pthread_mutex_lock(&pre_mu);
    pre_reserved = bytes > pre_reserved ? 0 : pre_reserved - bytes;
    pthread_mutex_unlock(&pre_mu);
}

// 叫醒工作线程（各类有新活、有新到期时刻时调）
static void *pre_worker(void *unused);

// 工作线程按需起（同各类合一前的做法）：登记时只有读得到清单才起，否则等第一次打脏 / 踢醒（有活了）再起；
//   没清单也没新键的会话不多起线程。调用方持 pre_mu。返回 0 = 起线程失败
static int pre_ensure_locked(void) {
    if (pre_started || pre_stopping || !pre_cv_ready || !pre_nslot) return 1;
    if (nvk_driver_thread_create(&pre_thread, pre_worker, NULL, 0) != 0) return 0;   // 按清单预建管线：会进驱动编译器，8 MiB 栈
    pre_started = pre_running = 1;
    return 1;
}

static void pre_kick(void) {
    pthread_mutex_lock(&pre_mu);
    pre_ensure_locked();
    pre_kicked = 1;
    if (pre_cv_ready) pthread_cond_signal(&pre_cv);
    pthread_mutex_unlock(&pre_mu);
}

// 打脏：工作线程按本类 debounce_ns 防抖后落盘，关闭时立刻落盘
static void pre_dirty(const struct pre_kind *k) {
    pthread_mutex_lock(&pre_mu);
    struct pre_slot *s = pre_slot_locked(k);
    if (s && s->k->file && !s->dirty) { s->dirty = 1; s->dirty_since = now_ns(); }
    pre_ensure_locked();
    pre_kicked = 1;
    if (pre_cv_ready) pthread_cond_signal(&pre_cv);
    pthread_mutex_unlock(&pre_mu);
}

static void pre_header(const struct pre_slot *s, char *out, size_t n) {
    snprintf(out, n, "S2A_PRE_V1\t%s\t%s\n", s->k->name, s->scope);
}

static void pre_load(struct pre_slot *s) {
    if (!s->k->file || !s->k->load) return;
    FILE *f = fopen(s->path, "r");
    if (!f) return;
    char *body = NULL; size_t cap = 0, n = 0;
    char head[sizeof s->scope + 64], want[sizeof head];
    pre_header(s, want, sizeof want);
    if (!fgets(head, sizeof head, f) || strcmp(head, want)) {
        fclose(f);
        pre_log("%s：清单作用域不符或格式旧，整份不用（%s）", s->k->name, s->path);
        s->k->load(NULL, 0);   // 文件在、按 0 行算：各类照旧打「局中：…做完」读数行（manifest=0），读数脚本不断档
        return;
    }
    for (;;) {
        if (n + 4096 > cap) { char *nb = realloc(body, cap = cap ? cap * 2 : 8192); if (!nb) break; body = nb; }
        const size_t got = fread(body + n, 1, cap - n, f);
        n += got;
        if (got == 0) break;
    }
    const int bad = ferror(f);
    fclose(f);
    if (!bad && body) s->k->load(body, n);
    free(body);
}

static void pre_save(struct pre_slot *s) {
    if (!s->k->file || !s->k->save) return;
    char *buf = NULL; size_t n = 0;
    FILE *m = open_memstream(&buf, &n);
    if (!m) return;
    char head[sizeof s->scope + 64];
    pre_header(s, head, sizeof head);
    fputs(head, m);
    s->k->save(m);
    int ok = fclose(m) == 0;
    if (ok && nvk_atomic_write(s->path, buf, n) != 0) { ok = 0; pre_log("%s：清单落盘失败（%s）", s->k->name, s->path); }
    free(buf);
    if (s->k->saved) s->k->saved(ok);
}

static void *pre_worker(void *unused) {
    (void)unused;
    pthread_mutex_lock(&pre_mu);
    for (;;) {
        // 新登记的类先读清单（各类只在 load 之后才有跨局记录可建）
        struct pre_slot *need = NULL;
        for (int i = 0; i < pre_nslot && !need; i++) if (!pre_slots[i].loaded) need = &pre_slots[i];
        if (need) {
            need->loaded = 1;
            pthread_mutex_unlock(&pre_mu);
            pre_load(need);
            pthread_mutex_lock(&pre_mu);
            continue;
        }
        const uint64_t now = now_ns();
        // 防抖到点的清单落盘（停止时不等防抖）
        struct pre_slot *save = NULL;
        uint64_t next = UINT64_MAX;
        for (int i = 0; i < pre_nslot; i++) {
            struct pre_slot *s = &pre_slots[i];
            if (!s->dirty) continue;
            const uint64_t due = add_sat(s->dirty_since, s->k->debounce_ns);
            if (pre_stopping || now >= due) { save = s; break; }
            if (due < next) next = due;
        }
        if (save) {
            save->dirty = 0;
            pthread_mutex_unlock(&pre_mu);
            pre_save(save);
            pthread_mutex_lock(&pre_mu);
            continue;
        }
        if (pre_stopping) break;
        pre_kicked = 0;
        const int n = pre_nslot;
        struct pre_slot *order[PRE_KINDS];
        for (int i = 0; i < n; i++) order[i] = &pre_slots[i];
        for (int i = 1; i < n; i++) for (int j = i; j > 0 && order[j - 1]->k->order > order[j]->k->order; j--) {
            struct pre_slot *t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
        pthread_mutex_unlock(&pre_mu);
        for (int i = 0; i < n; i++) if (order[i]->k->expire) {
            const uint64_t d = order[i]->k->expire(now);
            if (d < next) next = d;
        }
        // 低 order 一组有活先做；同 order 一组内轮转：上次建了第 x 类，这次从 x 的下一类先问（大池镜像与贴图 / RT 同在 2，
        //   不轮转则镜像要等贴图整轮建完、续建时又被插队）
        int did = 0;
        for (int i = 0; i < n && !did;) {
            int j = i;
            while (j < n && order[j]->k->order == order[i]->k->order) j++;
            const int m = j - i, start = pre_rr[i] % m;
            for (int t = 0; t < m && !did; t++) {
                const int x = i + (start + t) % m;
                if (order[x]->k->build_one && (did = order[x]->k->build_one(now))) pre_rr[i] = (start + t + 1) % m;
            }
            i = j;
        }
        pthread_mutex_lock(&pre_mu);
        if (did || pre_kicked || pre_stopping) continue;
        if (next != UINT64_MAX) {
            const struct timespec ts = {.tv_sec = (time_t)(next / 1000000000ull), .tv_nsec = (long)(next % 1000000000ull)};
            pthread_cond_timedwait(&pre_cv, &pre_mu, &ts);
        } else pthread_cond_wait(&pre_cv, &pre_mu);
    }
    const int n = pre_nslot;
    pthread_mutex_unlock(&pre_mu);
    for (int i = 0; i < n; i++) if (pre_slots[i].k->drop_all) pre_slots[i].k->drop_all();
    pthread_mutex_lock(&pre_mu);
    pre_running = 0;
    pthread_cond_broadcast(&pre_cv);
    pthread_mutex_unlock(&pre_mu);
    return NULL;
}

// 登记一类（读得到清单时顺带起工作线程）。dir = 会话缓存目录（按游戏分）；scope_extra = 本类追加在设备指纹后的作用域（可空）。
//   同一类重复登记只更新路径与作用域（还没读清单时）。返回 1 = 已登记（有清单时工作线程已起，否则等有活再起）。
static int pre_activate(const struct pre_kind *k, const char *dir, const char *scope_extra) {
    int ok = 0;
    pthread_mutex_lock(&pre_mu);
    if (!pre_cv_ready || pre_stopping || !pre_fp[0]) goto done;
    struct pre_slot *s = pre_slot_locked(k);
    if (!s) {
        if (pre_nslot == PRE_KINDS) goto done;
        s = &pre_slots[pre_nslot++];
        memset(s, 0, sizeof *s);
        s->k = k;
    }
    if (!s->loaded) {
        if (k->file) {
            if (!dir || dir[0] != '/' || snprintf(s->path, sizeof s->path, "%s/%s", dir, k->file) >= (int)sizeof s->path) {
                s->path[0] = 0;
                goto done;
            }
        }
        if (snprintf(s->scope, sizeof s->scope, "%s%s%s", pre_fp, scope_extra && *scope_extra ? "/" : "",
                     scope_extra ? scope_extra : "") >= (int)sizeof s->scope) goto done;
    }
    if (!s->loaded && s->path[0] && access(s->path, R_OK) == 0 && !pre_ensure_locked()) goto done;
    pre_kicked = 1;
    pthread_cond_signal(&pre_cv);
    ok = 1;
done:
    pthread_mutex_unlock(&pre_mu);
    return ok;
}

// nvn_gpu_open：重置本层状态、定设备指纹（同一台设备同一驱动才沿用清单：厂商 / 设备 / 驱动版本 / API 版本 / 变换反馈 / 管线缓存 UUID）
static void pre_open(void) {
    pthread_mutex_lock(&pre_mu);
    if (!pre_cv_ready) {
        pthread_condattr_t attr;
        if (pthread_condattr_init(&attr) == 0) {
            if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) pre_cv_ready = pthread_cond_init(&pre_cv, &attr) == 0;
            pthread_condattr_destroy(&attr);
        }
    }
    pre_nslot = 0;
    memset(pre_slots, 0, sizeof pre_slots);
    memset(pre_rr, 0, sizeof pre_rr);
    pre_stopping = pre_kicked = 0;
    pre_reserved = 0;
    pre_fp[0] = 0;
    if (g.dev) {
        const VkPhysicalDeviceProperties *prop = &g.dev->properties;
        char uuid[2 * VK_UUID_SIZE + 1];
        for (size_t i = 0; i < VK_UUID_SIZE; ++i) snprintf(uuid + 2 * i, 3, "%02x", prop->pipelineCacheUUID[i]);
        snprintf(pre_fp, sizeof pre_fp, "%x/%x/%x/%x/%d/%s", prop->vendorID, prop->deviceID, prop->driverVersion,
                 prop->apiVersion, g.dev->transform_feedback_enabled != 0, uuid);
    }
    pthread_mutex_unlock(&pre_mu);
}

// nvn_gpu_close：置停止、通知各类、有界等工作线程退出（它会先落盘再 drop_all）。超时返回 0，可再调一次
static int pre_stop_until(uint64_t deadline) {
    pthread_mutex_lock(&pre_mu);
    pre_stopping = 1;
    const int n = pre_nslot;
    if (pre_cv_ready) pthread_cond_broadcast(&pre_cv);
    pthread_mutex_unlock(&pre_mu);
    for (int i = 0; i < n; i++) if (pre_slots[i].k->stop) pre_slots[i].k->stop();
    pthread_mutex_lock(&pre_mu);
    while (pre_running) {
        const uint64_t now = now_ns();
        if (now >= deadline) { pthread_mutex_unlock(&pre_mu); return 0; }
        struct timespec ts;
        deadline_after(&ts, deadline - now);
        pthread_cond_timedwait(&pre_cv, &pre_mu, &ts);
    }
    const int started = pre_started;
    pre_started = 0;
    pthread_mutex_unlock(&pre_mu);
    if (started) pthread_join(pre_thread, NULL);
    return 1;
}
