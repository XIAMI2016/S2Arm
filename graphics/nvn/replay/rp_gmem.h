// SPDX-License-Identifier: Apache-2.0
// 只由 rp_draw.c 包含。NVN_RB_GMEM / GMEML 回放沿用 GlobalToStorage 的二分查表和冷热协议。
// 表、访问位、写日志位、命中的数据在同一个 SSBO 内。差值指向表内偏移，绝不把 CPU 地址当 GPU 指针。
// 共享缓冲按提交轮换，栅栏完成前既不读反馈也不改写。所有状态只在提交线程触碰；唯一例外是写回回调 gm_writeback
// （完成回调线程，在栅栏发布之前跑：这期间 gm_take 不会把本槽交给提交线程改写），它只读槽、计数走原子，底本（内容、引用计数、释放）和补脏账走 gm_mu。
// 锁序：gm_mu → rp_buf 的锁。持 gm_mu 不录命令、不等栅栏。
#pragma once
#include <pthread.h>
#pragma weak rp_buf_gpu_pending_gmem
#pragma weak rp_buf_gpu_changed
#pragma weak rp_buf_gmem_pool
#pragma weak rp_buf_copy_gmem
#pragma weak rp_buf_gmem_spans
#pragma weak rp_buf_gmem_old_seq
#pragma weak rp_buf_gmem_aliased
#pragma weak rp_buf_gmem_own
#pragma weak rp_buf_gmem_copy
#pragma weak rp_buf_gmem_put
#pragma weak rp_gm_span_add
#pragma weak rp_gm_span_merge
#pragma weak rp_gm_mix_add
#pragma weak rp_gm_mix_end

enum {
    GM_ENTRIES = 1 << 13, GM_WORDS = 8, GM_TABLE = GM_ENTRIES * GM_WORDS * 4,
    GM_LOG = GM_TABLE + GM_ENTRIES / 8, GM_LOG_BYTES = GM_ENTRIES / 8,
    GM_HEADER = GM_LOG + GM_LOG_BYTES, GM_PIECE_MAX = 32 << 20, GM_SLOTS = 4, GM_SLOTS_MAX = 8,
    GM_UP_MAX = 1 << 14,
    GM_RUNS = 32,   // 一片一次同步最多录几段上传，再碎就换整片一次的办法
    GM_LATE = 64,   // 写回途中新到的记录攒到这么多再并进有序表
    GM_WB_STEP = 64 << 10   // 写回持 gm_mu 一次最多走多少字节
};
// 可写池表里每片一份客体底本：这一支（上一槽继承给下一槽）最近一次并进槽里的客体内容。各槽共用，
//   建立时整片取一次，之后只随补脏更新。稳定时多占一份热数据的内存（槽本身是 4 到 8 份）。
//   客体的字与底本不同 = CPU 改过，补进槽；槽里的字与客体不同、客体仍等于底本 = GMEM store，写回客体。
//   GPU 写和回放的 CPU 改写不比值（写回原值时比不出来），按登记区间认：在途的归镜像，落地的以客体为准、写回时让开。
// 全部由 gm_mu 保护（refs 为 1 的新底本还没有别人看得见，除外）。next 只在摘下来待释放时用。
struct gm_base { struct gm_base *next; unsigned refs; uint8_t data[]; };
struct gm_piece {
    struct rp_pool_range r;
    uint32_t offset;
    uint8_t unarmed;
    uint8_t inherit;   // 内容已从上一槽按 GPU 拷来（gm_inherit），首次同步按页补脏，不整片重取
    uint8_t retry;     // 解析镜像期间有缺页，下一笔不能沿用逐页同步的代号
    uint8_t gpu;       // 上次从镜像取，含版本为 0 的片
    uintptr_t pool_id;
    struct gm_base *base;
    uint64_t seen, gpu_ver;
};
struct gm_slot {
    nvn_gpu_buf buf;
    uint64_t capacity, used, fence, sub, epoch, dirty, cpu_gen, buf_gen, mapping, wmark;   // dirty / wmark 都在逐片检查之前取
    uint64_t wb_sub;   // 已经给哪一次提交挂过写回回调（同一次提交只挂一条）
    uint64_t serial;   // 建表次序
    uint64_t seq;      // 最近一次同步取登记区间时的先后号
    uint64_t armed_at;   // 这一支最近一次可写的建表次序
    int count, unarmed, armed, based;   // armed：做完要写回；based：有底本的片数
    uint8_t wb;   // gm_mu：写回回调还没跑完，底本要留着
    struct rp_gm_spans own;   // 没有底本的片从镜像取过的在途写，写回时让开
    struct gm_piece *pieces;
};
static pthread_mutex_t gm_mu = PTHREAD_MUTEX_INITIALIZER;
// 新槽补过的 CPU 改写（seq = 槽的建表次序，只增不减）。底本随之前移，还在飞的旧槽靠它认出自己手里的是旧值。
//   gen：累计记过几条，log 里是最后 log.n 条；lost：这个次序之前的槽账不全。
static struct { struct rp_gm_spans log; uint64_t gen, lost; } gm_up;
static struct gm_slot gm_slots[GM_SLOTS_MAX], *gm_current;
static struct gm_slot *gm_keep;   // gm_mu：底本还要被下一槽继承的槽。别的槽写回一完就放底本
static int gm_nslots = GM_SLOTS;   // 在用的槽数：起步 4 个，全被本次提交占着时 gm_grow 加到至多 GM_SLOTS_MAX
static struct gm_piece *gm_history;
static int gm_count;
static uint64_t gm_serial;
// 每次池表同步都要的两块临时内存（池范围清单 192 KB、按段取游戏内存的中转），跨调用复用：
// 这么大的块 malloc / free 每次都直接 mmap / prctl / munmap（Android scudo 大块分配），回放线程上剖面约占 9%。
static struct rp_pool_range *gm_ranges;
static void *gm_tmp;
static size_t gm_tmp_cap;
static struct rp_gm_spans gm_wr, gm_old;   // 本次同步取到的在途区间、落地区间
static uint32_t *gm_bits;   // 当前片要从客体补的字，一位一字
static size_t gm_bits_cap;
static void *gm_scratch(size_t n) {
    if (n > gm_tmp_cap) {
        void *p = realloc(gm_tmp, n);
        if (!p) return NULL;
        gm_tmp = p; gm_tmp_cap = n;
    }
    return gm_tmp;
}

// 按地址升序、互不重叠的区间表里，第一条还没走过 lo 的
static int gm_find(const struct rp_gm_spans *x, uint64_t lo) {
    int a = 0, b = x->n;
    while (a < b) { const int m = (a + b) / 2; if (x->v[m].hi > lo) b = m; else a = m + 1; }
    return a;
}
static int gm_hit(const struct rp_gm_spans *x, uint64_t lo, uint64_t hi) {
    const int i = gm_find(x, lo);
    return i < x->n && x->v[i].lo < hi;
}
// [lo, hi) 从 lo 起归属一致的一段到哪为止；*in = 这一段在不在表里
static uint64_t gm_cut(const struct rp_gm_spans *x, uint64_t lo, uint64_t hi, int *in) {
    const int i = gm_find(x, lo);
    *in = i < x->n && x->v[i].lo <= lo;
    const uint64_t e = i == x->n ? hi : *in ? x->v[i].hi : x->v[i].lo;
    return e < hi ? e : hi;
}
// 从 k 起第一个不同的 4 字节字，没有返回 n
static uint64_t gm_diff(const uint8_t *x, const uint8_t *y, uint64_t k, uint64_t n) {
    while (k + 64 <= n && !memcmp(x + k, y + k, 64)) k += 64;
    while (k < n && !memcmp(x + k, y + k, 4)) k += 4;
    return k;
}

// 位图：第 k 位对应从片首起第 k 个 4 字节字
static uint32_t *gm_bits_get(uint64_t words) {
    const size_t n = (size_t)((words + 31) / 32);
    if (n > gm_bits_cap) {
        uint32_t *p = realloc(gm_bits, n * sizeof *p);
        if (!p) return NULL;
        gm_bits = p; gm_bits_cap = n;
    }
    memset(gm_bits, 0, n * sizeof *gm_bits);
    return gm_bits;
}
static void gm_bits_fill(uint32_t *b, uint64_t k, uint64_t n) {
    for (uint64_t e; k < n; k = e) {
        e = (k | 31) + 1 < n ? (k | 31) + 1 : n;
        b[k >> 5] |= UINT32_MAX >> (32 - (e - k)) << (k & 31);
    }
}
// [k, n) 里 x、y 不同的字置位
static void gm_bits_diff(uint32_t *b, const uint8_t *x, const uint8_t *y, uint64_t k, uint64_t n) {
    for (uint64_t e; k < n; k = e) {
        e = (k | 31) + 1 < n ? (k | 31) + 1 : n;
        if (!memcmp(x + k * 4, y + k * 4, (size_t)(e - k) * 4)) continue;
        uint32_t p[32] = {0}, q[32] = {0}, m = 0;
        memcpy(p + (k & 31), x + k * 4, (size_t)(e - k) * 4); memcpy(q + (k & 31), y + k * 4, (size_t)(e - k) * 4);
        for (int i = 0; i < 32; i++) m |= (uint32_t)(p[i] != q[i]) << i;
        b[k >> 5] |= m;
    }
}
// 从 k 起第一个置位（set）/ 没置位（!set）的字，没有返回 n
static uint64_t gm_bits_next(const uint32_t *b, uint64_t k, uint64_t n, int set) {
    for (; k < n; k = (k | 31) + 1) {
        const uint32_t w = (set ? b[k >> 5] : ~b[k >> 5]) >> (k & 31);
        if (w) { k += (uint64_t)__builtin_ctz(w); return k < n ? k : n; }
    }
    return n;
}
static uint64_t gm_bits_runs(const uint32_t *b, uint64_t words) {
    uint64_t n = 0;
    for (uint64_t i = 0, last = 0; i < (words + 31) / 32; last = b[i++] >> 31) n += (uint64_t)__builtin_popcount(b[i] & ~(b[i] << 1 | (uint32_t)last));
    return n;
}

// 摘下底本，最后一个引用的挂到 *dead 上，出了锁再放（一片一块，放一整套热集要好一阵）。持 gm_mu
static void gm_forget(struct gm_piece *v, struct gm_base **dead) {
    struct gm_base *const b = v->base;
    if (b && !--b->refs) { b->next = *dead; *dead = b; }
    v->base = NULL;
}
static void gm_drop(struct gm_slot *s, struct gm_base **dead) {
    for (int j = 1; j <= s->count; j++) gm_forget(&s->pieces[j], dead);
}
static void gm_free(struct gm_base *dead) {
    for (struct gm_base *next; dead; dead = next) { next = dead->next; free(dead); }
}
static void gm_forget1(struct gm_piece *v) {
    struct gm_base *dead = NULL;
    if (!v->base) return;
    pthread_mutex_lock(&gm_mu); gm_forget(v, &dead); pthread_mutex_unlock(&gm_mu);
    gm_free(dead);
}
static void gm_clear_base(struct gm_slot *s) {
    struct gm_base *dead = NULL;
    pthread_mutex_lock(&gm_mu); gm_drop(s, &dead); s->wb = 0; pthread_mutex_unlock(&gm_mu);
    gm_free(dead);
    s->seq = s->armed_at = 0; s->armed = s->based = s->own.n = 0;
}
// 底本只有两个用处：写回时核对客体、给下一槽继承。keep 之外的槽只剩头一个，写回也做完了的（或不用写回的）当场放掉，
//   还在飞的由写回回调放（gm_wb_done）。留到槽被重用才放的话，池反复销毁重建时每个槽都挂着一代热集。
static void gm_keep_only(struct gm_slot *keep) {
    struct gm_base *dead = NULL;
    pthread_mutex_lock(&gm_mu);
    gm_keep = keep;
    for (int i = 0; i < gm_nslots; i++) if (&gm_slots[i] != keep && !gm_slots[i].wb) gm_drop(&gm_slots[i], &dead);
    pthread_mutex_unlock(&gm_mu);
    gm_free(dead);
}
static void gm_wb_done(struct gm_slot *s) {
    struct gm_base *dead = NULL;
    pthread_mutex_lock(&gm_mu);
    s->wb = 0;
    if (s != gm_keep) gm_drop(s, &dead);
    pthread_mutex_unlock(&gm_mu);
    gm_free(dead);
}
static void gm_reset(void) {
    for (int i = 0; i < GM_SLOTS_MAX; i++) {
        if (gm_slots[i].buf) nvn_gpu_buf_release(gm_slots[i].buf, NULL, NULL);
        gm_clear_base(&gm_slots[i]);
        free(gm_slots[i].own.v); free(gm_slots[i].pieces);
    }
    memset(gm_slots, 0, sizeof gm_slots); gm_nslots = GM_SLOTS;
    free(gm_history); gm_history = NULL; gm_count = 0; gm_current = gm_keep = NULL; gm_serial = 0;
    free(gm_ranges); gm_ranges = NULL;
    free(gm_tmp); gm_tmp = NULL; gm_tmp_cap = 0;
    free(gm_wr.v); free(gm_old.v); gm_wr = gm_old = (struct rp_gm_spans){0};
    free(gm_bits); gm_bits = NULL; gm_bits_cap = 0;
    free(gm_up.log.v); memset(&gm_up, 0, sizeof gm_up);
}

static int gm_order(const void *a, const void *b) {
    const struct rp_pool_range *x = a, *y = b;
    if (x->guest != y->guest) return x->guest < y->guest ? -1 : 1;
    return x->bytes == y->bytes ? 0 : (x->bytes > y->bytes ? -1 : 1);
}
static int gm_same(const struct rp_pool_range *a, const struct rp_pool_range *b) {
    return a->guest == b->guest && a->cpu == b->cpu && a->bytes == b->bytes;
}

// 按实际地址复用热度，不跨池复用数据。大池切开，避免一次标量读取拖进数百 MiB。
// 向量读取最宽 16 字节，只能在自然边界切分；表放不下就增大粒度重算，禁止截断。
// 热数据合在一块共享缓冲里、按一个存储缓冲绑定交给着色器：总量上限就是设备的两条硬上限（描述符范围 maxStorageBufferRange、单次分配
//   maxMemoryAllocationSize，nvn_gpu_caps 的 max_ssbo_range / max_buf_bytes）取小，不另设固定预算。原先另卡 32 MiB（GM_LIMIT）：
//   一款大型 3D 游戏进局热数据 35–65 MB，超了就整笔跳过用裸全局内存的绘制 / 派发（一局 6501 笔，曝光归约、体积雾等输出一直是 0，整屏发白）。
//   GM_PIECE_MAX 只管单块粒度（切块步长上限、写回时单块长度核对），与总量无关
static uint64_t gm_budget(const nvn_gpu_caps *caps) {
    const uint64_t a = caps->max_ssbo_range, b = caps->max_buf_bytes;
    return a && b ? (a < b ? a : b) : a ? a : b;
}
static int gm_plan(struct gm_slot *s, struct rp_pool_range *p, int n, uint64_t limit) {
    qsort(p, (size_t)n, sizeof *p, gm_order);
    for (uint64_t step = 64u << 10; step <= GM_PIECE_MAX; step *= 2) {
        int j = 0, k = 0;
        uint64_t end = 0, used = GM_HEADER;
        for (int i = 0; i < n && j < GM_ENTRIES; i++) {
            uint64_t a = p[i].guest, hi = a + p[i].bytes;
            if (!a || hi < a || (a | p[i].cpu | hi) & 15u) return 0;
            if (a < end) a = end;
            while (a < hi && j < GM_ENTRIES) {
                uint64_t size = hi - a < step ? hi - a : step;
                if (++j == GM_ENTRIES) break;
                struct gm_piece *v = &s->pieces[j];
                *v = (struct gm_piece){.r = {a, p[i].cpu + (a-p[i].guest), size}};
                while (k < gm_count && gm_history[k+1].r.guest < a) k++;
                if (k < gm_count && gm_same(&gm_history[k+1].r, &v->r)) v->seen = gm_history[k+1].seen;
                // 只带着色器实际访问过的块，避免预读无关池或空洞。超过预算不能交一张假装完整的表。
                if (v->seen && gm_serial-v->seen <= 12) {
                    v->offset = (uint32_t)used;
                    used += size;
                }
                a += size;
            }
            end = a;
        }
        if (j < GM_ENTRIES) {
            if (used > limit) return 0;
            s->count = j; s->used = used;
            return 1;
        }
    }
    return 0;
}

static void gm_table(struct gm_slot *s, uint32_t *table) {
    memset(table, 0, GM_HEADER);
    table[4] = GM_TABLE;
    for (int i = 1; i < GM_ENTRIES; i++) {
        uint32_t *b = table + i * GM_WORDS;
        if (i > s->count) { b[0] = b[1] = UINT32_MAX; continue; }
        const struct gm_piece *v = &s->pieces[i];
        uint64_t start = v->r.guest, end = start + v->r.bytes;
        // 冷条目 end=start，差值字段存真实末端。热条目的差值要按无符号 64 位回绕。
        uint64_t stop = v->offset ? end : start, delta = v->offset ? v->offset - start : end;
        memcpy(b, &start, 8); memcpy(b+2, &stop, 8); memcpy(b+4, &delta, 8);
        b[7] = (uint32_t)i;   // 位号加一，0 保留给无效条目。提示为 0 强制走精确二分。
    }
}

// 只消费已完成提交的位图。旧表是不可变快照；同一地址重建池时也只能命中热度，内容总要重新同步。
// avoid：尽量不选它（上一槽，新槽要从它继承内容，原地继承做不到）；别的都不空才退回它。
// 槽全在飞时等谁：只等栅栏小于本次提交栅栏（cur = rp_sub_fence()）的槽里最小的那个——那些已交出去，等得到；
//   栅栏等于 cur 的槽被本次提交占着（本次建的表，或本次从它继承、拷贝要读它：gm_inherit 把上一槽的栅栏改成本次的，提交号却还是旧的），
//   本次没交出去之前等不得（会自锁），所以按栅栏判、不按提交号判。全被本次占着返回 0，由 gm_grow 加槽。
//   vivo 12-21：一次提交换了三回池纪元，本次三槽 + 被继承的上一槽（提交号 47615、栅栏已是本次的）占满四个，按提交号判去等它，等不到、整笔跳过
static uint64_t gm_wait_fence(uint64_t cur) {
    uint64_t f = 0;
    for (int i = 0; i < gm_nslots; i++) {
        const struct gm_slot *s = &gm_slots[i];
        if (s->fence && s->fence < cur && (!f || s->fence < f)) f = s->fence;
    }
    return f;
}
// 加一个槽（全零：没缓冲、没片表，gm_prepare 照首次建）；到 GM_SLOTS_MAX 返回 NULL，照旧具名跳过
static struct gm_slot *gm_grow(void) { return gm_nslots < GM_SLOTS_MAX ? &gm_slots[gm_nslots++] : NULL; }
static struct gm_slot *gm_take(const struct gm_slot *avoid) {
    struct gm_slot *free_slot = NULL, *fallback = NULL;
    for (int i = 0; i < gm_nslots; i++) {
        struct gm_slot *s = &gm_slots[i];
        if (s->fence && !rp_fence_done(s->fence)) continue;
        if (s == avoid) { if (!fallback) fallback = s; }
        else if (!free_slot) free_slot = s;
        if (!s->fence) continue;
        const uint8_t *bits = nvn_gpu_buf_cpu(s->buf) + GM_TABLE;
        int k = 0;
        for (int j = 1; j <= s->count; j++) {
            if (!(bits[(j-1)/8] & (1u << ((j-1)%8)))) continue;
            while (k < gm_count && gm_history[k+1].r.guest < s->pieces[j].r.guest) k++;
            if (k < gm_count && gm_same(&gm_history[k+1].r, &s->pieces[j].r)) gm_history[k+1].seen = gm_serial;
        }
        s->fence = 0;
    }
    return free_slot ? free_slot : fallback;
}

// 计数：每 5 秒一行。整片 = 首次 / 未布防 / 映射变；按页 = 只拷脏页与回放自写的页（并成连续段）；
// 「旧判法会整片拷」= 全局写代号或缓冲代号变了但本片没有脏页 / 自写页，旧代码会整片重拷、现在跳过的片与字节。
enum { GMW_PIECE, GMW_PAGE, GMW_BYTES, GMW_SKIP, GMW_BLIND, GMW_GONE, GMW_N };
static _Atomic uint64_t gmw[GMW_N];   // 写回：片 / 落页 / 落字节 / CPU 写过跳过的页 / 盲拷片 / 池已退役的片（完成回调 gm_writeback 累加，gms_flush 读走）
enum { GMS_CALL, GMS_EVAL, GMS_FULL, GMS_FULL_B, GMS_RUN, GMS_RUN_B, GMS_OLD, GMS_OLD_B, GMS_GPU, GMS_GPU_B,
       GMS_F_FIRST, GMS_F_UNARMED, GMS_F_MAP, GMS_F_UNREL, GMS_INH, GMS_INH_B, GMS_INH_CP, GMS_MIX, GMS_MIX_B, GMS_N };
static uint64_t gms[GMS_N], gms_at;
static void gms_flush(void) {
    const uint64_t now = rp_fu_now();
    if (!gms_at) { gms_at = now; return; }
    if (now - gms_at < 5000000000ull) return;
    char b[560];
    snprintf(b, sizeof b, "池表同步 %.1f 秒：调用 %llu 次、看片 %llu 次；整片拷 %llu 次 %.1f MB，按页拷 %llu 段 %.1f MB；"
             "旧判法会整片拷、现在跳过 %llu 片 %.1f MB；GPU 在途拷 %llu 次 %.1f MB；整片原因 首次 %llu 未布防 %llu 映射变 %llu 跟踪不可靠 %llu；"
             "新槽继承 %llu 片 %.1f MB（%llu 次 GPU 拷）；按位图补 %llu 片 %.1f MB", (double)(now - gms_at) / 1e9,
             (unsigned long long)gms[GMS_CALL], (unsigned long long)gms[GMS_EVAL], (unsigned long long)gms[GMS_FULL], (double)gms[GMS_FULL_B] / 1048576.0,
             (unsigned long long)gms[GMS_RUN], (double)gms[GMS_RUN_B] / 1048576.0, (unsigned long long)gms[GMS_OLD], (double)gms[GMS_OLD_B] / 1048576.0,
             (unsigned long long)gms[GMS_GPU], (double)gms[GMS_GPU_B] / 1048576.0,
             (unsigned long long)gms[GMS_F_FIRST], (unsigned long long)gms[GMS_F_UNARMED], (unsigned long long)gms[GMS_F_MAP], (unsigned long long)gms[GMS_F_UNREL],
             (unsigned long long)gms[GMS_INH], (double)gms[GMS_INH_B] / 1048576.0, (unsigned long long)gms[GMS_INH_CP],
             (unsigned long long)gms[GMS_MIX], (double)gms[GMS_MIX_B] / 1048576.0);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
    uint64_t w[GMW_N]; int any = 0;
    for (int k = 0; k < GMW_N; k++) { w[k] = atomic_exchange_explicit(&gmw[k], 0, memory_order_relaxed); any |= w[k] != 0; }
    if (any) {
        snprintf(b, sizeof b, "池表写回 %.1f 秒：片 %llu、落 %llu 段 %.1f MB、CPU 同步后写过跳过 %llu 页、未布防整片比对 %llu 片、池已退役 %llu 片",
                 (double)(now - gms_at) / 1e9, (unsigned long long)w[GMW_PIECE], (unsigned long long)w[GMW_PAGE], (double)w[GMW_BYTES] / 1048576.0,
                 (unsigned long long)w[GMW_SKIP], (unsigned long long)w[GMW_BLIND], (unsigned long long)w[GMW_GONE]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
    }
    memset(gms, 0, sizeof gms); gms_at = now;
}

// 片 [a, a+size) 按页（ps 为 2 的幂）切，dirty(lo, n) 为真的页并成连续段写进 rlo/rhi（首尾页截到片内）。
// 返回段数；超过 max 段返回 -1（调用方退整片）。纯函数，单测 graphics/nvn/tests/gm_dirty_runs_test.py。
typedef int (*gm_dirty_fn)(uint64_t lo, uint64_t n, const void *ctx);
static int gm_dirty_runs(uint64_t a, uint64_t size, uint64_t ps, gm_dirty_fn dirty, const void *ctx, uint64_t *rlo, uint64_t *rhi, int max) {
    const uint64_t end = a + size;
    uint64_t run_lo = 0; int on = 0, nr = 0;
    for (uint64_t pg = a & ~(ps - 1); pg < end; pg += ps) {
        const uint64_t lo = pg < a ? a : pg, hi = pg + ps > end ? end : pg + ps;
        const int d = dirty(lo, hi - lo, ctx) != 0;
        if (d && !on) { run_lo = lo; on = 1; }
        if (on && (!d || hi == end)) {
            if (nr == max) return -1;
            rlo[nr] = run_lo; rhi[nr] = d ? hi : lo; nr++; on = 0;
        }
    }
    return nr;
}
struct gm_dirty_ctx { uint64_t stamp, wmark, gen; int gpu; };
static int gm_page_dirty(uint64_t lo, uint64_t n, const void *ctx) {
    const struct gm_dirty_ctx *x = ctx;
    return nvn_dirty_since((const void *)(uintptr_t)lo, (size_t)n, x->stamp) || rp_write_touched(x->wmark, lo, n) ||
           (x->gpu && rp_buf_gpu_changed(lo, n, x->gen));
}

// 把游戏内存 [lo, hi)（在片 v 内）安全取快照，录成对本片表内偏移的有序更新。
static const char *gm_copy_run(nvn_gpu_cmd c, struct gm_slot *s, const struct gm_piece *v, uint64_t lo, uint64_t hi, int *flushed) {
    const uint64_t n = hi - lo;
    void *tmp = gm_scratch((size_t)n);
    if (!tmp || !rp_cpu_peek((const void *)(uintptr_t)lo, tmp, (size_t)n)) return "pool_map_cpu_unreadable";
    if (!*flushed) { rp_pass_flush(c); *flushed = 1; }
    nvn_gpu_buf_write(c, s->buf, v->offset + (lo - v->r.cpu), tmp, n);
    return NULL;
}

struct gm_pass {
    uint64_t gen;
    int first, remap, unrel;
    int lost;      // 落地记录不全：脏页一律以客体为准
    int older;     // 还有要写回的旧槽在飞
    int flushed;
    struct rp_gm_span copy; uint64_t dst;   // 攒着的镜像拷贝：两边都连续就并成一次，少打屏障
};
// 还在飞、要写回的旧槽里最早的先后号和建表次序；更早的账没人再查。没有这样的槽返回 0
static int gm_older(const struct gm_slot *s, uint64_t *seq, uint64_t *serial) {
    int any = 0;
    *seq = s->seq; *serial = UINT64_MAX;
    for (int i = 0; i < gm_nslots; i++) {
        const struct gm_slot *t = &gm_slots[i];
        if (t == s || !t->armed || !t->fence || rp_fence_done(t->fence)) continue;
        if (t->seq < *seq) *seq = t->seq;
        if (t->serial < *serial) *serial = t->serial;
        any = 1;
    }
    return any;
}
static void gm_up_prune(uint64_t serial) {
    struct rp_gm_spans *const x = &gm_up.log;
    int n = 0;
    if (!x->n) return;
    pthread_mutex_lock(&gm_mu);
    for (int i = 0; i < x->n; i++) if (x->v[i].seq > serial) x->v[n++] = x->v[i];
    x->n = n;
    pthread_mutex_unlock(&gm_mu);
}
// 位图点到的字记进补脏账。记不下就当之前的槽账都不全。持 gm_mu
static void gm_up_add(const uint32_t *bits, uint64_t words, uint64_t runs, uint64_t a, uint64_t serial) {
    struct rp_gm_spans *const x = &gm_up.log;
    int ok = runs <= (uint64_t)(GM_UP_MAX - x->n);
    if (gm_up.lost == serial) return;   // 旧槽已经都不看这份账了
    for (uint64_t k = 0, e; ok && (k = gm_bits_next(bits, k, words, 1)) < words; k = e) {
        e = gm_bits_next(bits, k, words, 0);
        ok = rp_gm_span_add(x, a + k * 4, a + e * 4, serial);
        gm_up.gen++;
    }
    if (!ok) { x->n = 0; gm_up.lost = serial; gm_up.gen++; }
}
static void gm_own_drop(struct gm_slot *s, uint64_t lo, uint64_t hi) {
    int n = 0;
    for (int i = 0; i < s->own.n; i++) if (s->own.v[i].hi <= lo || s->own.v[i].lo >= hi) s->own.v[n++] = s->own.v[i];
    s->own.n = n;
}
// 取客体快照。在途页可能被读等待保护，走别名、不等读回：持 gm_mu 时完成线程可能正等这把锁。
static int gm_peek(uint64_t lo, void *dst, uint64_t n) {
    rp_rw_scope(1);
    const int ok = rp_cpu_peek(rp_rw_ptr((const void *)(uintptr_t)lo, (size_t)n), dst, (size_t)n);
    rp_rw_scope(-1);
    return ok;
}
// 挑出 [lo, hi) 里要从客体补的字。now / old：片（从 a 起）的客体快照 / 底本；old 为空 = 没有可比的，脏页全补
static void gm_pick(uint32_t *bits, uint64_t a, uint64_t lo, uint64_t hi, int dirty, const uint8_t *now, const uint8_t *old) {
    for (uint64_t x = lo, e; x < hi; x = e) {
        int in;
        e = gm_cut(&gm_wr, x, hi, &in);
        if (in) continue;   // 还没落地，归镜像
        e = gm_cut(&gm_old, x, e, &in);
        if (in || (dirty && !old)) gm_bits_fill(bits, (x - a) / 4, (e - a) / 4);
        else if (dirty) gm_bits_diff(bits, now, old, (x - a) / 4, (e - a) / 4);
    }
}
// 底本收下位图点到的字
static void gm_take_in(uint8_t *old, const uint8_t *now, const uint32_t *bits, uint64_t words) {
    for (uint64_t i = 0; i < words; i += 32) {
        const uint32_t m = bits[i / 32];
        const size_t n = words - i < 32 ? (size_t)(words - i) : 32;
        if (!m) continue;
        if (m == UINT32_MAX) { memcpy(old + i * 4, now + i * 4, 128); continue; }
        uint32_t p[32] = {0}, q[32] = {0};
        memcpy(p, old + i * 4, n * 4); memcpy(q, now + i * 4, n * 4);
        for (int k = 0; k < 32; k++) p[k] = m >> k & 1 ? q[k] : p[k];
        memcpy(old + i * 4, p, n * 4);
    }
}
static const char *gm_copy_flush(nvn_gpu_cmd c, struct gm_slot *s, struct gm_pass *p) {
    const uint64_t n = p->copy.hi - p->copy.lo;
    if (!n) return NULL;
    if (!p->flushed) { rp_pass_flush(c); p->flushed = 1; }
    gms[GMS_GPU]++; gms[GMS_GPU_B] += n;
    const int ok = rp_buf_gmem_copy(c, &p->copy, s->buf, p->dst);
    p->copy.hi = p->copy.lo;
    return ok ? NULL : "pool_map_gpu_unresolved";
}
// 片内在途的字节从镜像拷。since 之前登记的上次同步已经拷过，再拷会抹掉其后写进槽的 GMEM store。
static const char *gm_copy_pending(nvn_gpu_cmd c, struct gm_slot *s, const struct gm_piece *v, uint64_t since, struct gm_pass *p) {
    const uint64_t a = v->r.cpu, end = a + v->r.bytes;
    for (int i = gm_find(&gm_wr, a); i < gm_wr.n && gm_wr.v[i].lo < end; i++) {
        struct rp_gm_span w = gm_wr.v[i];
        if (w.seq <= since && !w.unaligned) continue;   // 端点不在字边界的，同一个字里还有 CPU 的字节，每次都取
        if (w.lo < a) w.lo = a;
        if (w.hi > end) w.hi = end;
        const uint64_t dst = v->offset + (w.lo - a);
        if (p->copy.hi > p->copy.lo && p->copy.hi == w.lo && p->copy.buf == w.buf && p->dst + (p->copy.hi - p->copy.lo) == dst &&
            !p->copy.unaligned && !w.unaligned) { p->copy.hi = w.hi; continue; }
        const char *why = gm_copy_flush(c, s, p);
        if (why) return why;
        p->copy = w; p->dst = dst;
    }
    return NULL;
}
static int gm_base_new(struct gm_piece *v) {
    if (!(v->base = malloc(sizeof *v->base + v->r.bytes))) return 0;
    v->base->refs = 1;
    return 1;
}
// 把位图点到的字录进槽。段数不多就一段一次；碎成很多段时整片交给 GPU 按位图挑——段间的字可能是在飞的派发刚写的，不能一起盖过去。
static void gm_put(nvn_gpu_cmd c, struct gm_slot *s, const struct gm_piece *v, struct gm_pass *p, const uint8_t *now, const uint32_t *bits, uint64_t runs) {
    const uint64_t words = v->r.bytes / 4;
    if (!p->flushed) { rp_pass_flush(c); p->flushed = 1; }
    if (runs > GM_RUNS && rp_gm_mix_add) {
        const uint64_t lo = gm_bits_next(bits, 0, words, 1) & ~31ull;
        uint64_t hi = words;
        while (hi - lo > 32 && !bits[(hi - 1) / 32]) hi = (hi - 1) & ~31ull;
        if (rp_gm_mix_add(c, s->buf, v->offset + lo * 4, now + lo * 4, bits + lo / 32, (hi - lo) * 4)) {
            gms[GMS_MIX]++; gms[GMS_MIX_B] += (hi - lo) * 4;
            return;
        }
    }
    for (uint64_t k = 0, e; (k = gm_bits_next(bits, k, words, 1)) < words; k = e) {
        e = gm_bits_next(bits, k, words, 0);
        nvn_gpu_buf_write(c, s->buf, v->offset + k * 4, now + k * 4, (e - k) * 4);
        gms[GMS_RUN]++; gms[GMS_RUN_B] += (e - k) * 4;
    }
}
// 从客体补一片。补进槽的和记进底本的是同一份快照，两者之间没有别的写插得进来。
static const char *gm_merge(nvn_gpu_cmd c, struct gm_slot *s, struct gm_piece *v, struct gm_pass *p, int fresh, int all, int gpu) {
    const uint64_t a = v->r.cpu, size = v->r.bytes, end = a + size, words = size / 4, ps = nvn_dirty_page_size();
    const struct gm_dirty_ctx x = {s->dirty, s->wmark, s->buf_gen, gpu && p->gen != s->buf_gen && rp_buf_gpu_changed(a, size, s->buf_gen)};
    uint8_t *const old = v->base->data, *const now = fresh ? old : gm_scratch((size_t)size);   // 新底本还没有别的槽看得见，直接读进去
    const char *why = NULL;
    if (!now) return "pool_map_alloc";
    if (fresh) {
        if (!gm_peek(a, old, size)) return "pool_map_cpu_unreadable";
        if (p->first && !v->inherit) {   // 本槽还没有命令读它，整片直写
            gms[GMS_FULL]++; gms[GMS_FULL_B] += size;
            memcpy(nvn_gpu_buf_cpu(s->buf) + v->offset, old, (size_t)size);
            return NULL;
        }
        // 布防之后、快照之前插进来的写已在底本里、不在槽里。快照之后再核布防、再看页代号，它必然露面，那一页整页补。
        all |= !nvn_dirty_protect_armed((const void *)(uintptr_t)a, (size_t)size);
    }
    uint32_t *const bits = gm_bits_get(words);
    if (!bits) return "pool_map_alloc";
    pthread_mutex_lock(&gm_mu);   // 完成线程写回时一起改客体和底本：快照、比较、更新要在同一段锁里
    for (uint64_t lo = a, hi, next; lo < end && !why; lo = hi) {
        int kind = -1;   // 判法相同的页连成一段：0 = 没变过，1 = 只有落地的字，2 = 脏页
        for (hi = lo; hi < end; hi = next) {
            next = all ? end : (hi & ~(ps - 1)) + ps;
            if (next > end) next = end;
            const int k = all || gm_page_dirty(hi, next - hi, &x) ? 2 : gm_hit(&gm_old, hi, next);
            if (kind < 0) kind = k;
            if (k != kind) break;
        }
        if (!kind) continue;
        if (!fresh && !gm_peek(lo, now + (lo - a), hi - lo)) why = "pool_map_cpu_unreadable";
        else gm_pick(bits, a, lo, hi, kind == 2, now, fresh || p->lost ? NULL : old);
    }
    const uint64_t runs = why ? 0 : gm_bits_runs(bits, words);
    if (runs && !fresh) {
        gm_take_in(old, now, bits, words);
        if (p->older) gm_up_add(bits, words, runs, a, s->serial);
    }
    pthread_mutex_unlock(&gm_mu);
    if (runs) gm_put(c, s, v, p, now, bits, runs);
    return why;
}
// 有底本的片：只补 CPU 改过的字和落地的区间，只从镜像拷新登记的区间，槽里还没写回的 GMEM store 原样留着。
static const char *gm_sync_base(nvn_gpu_cmd c, struct gm_slot *s, struct gm_piece *v, struct gm_pass *p, int fresh) {
    const uint64_t a = v->r.cpu, size = v->r.bytes, end = a + size, ps = nvn_dirty_page_size();
    const struct gm_dirty_ctx x = {s->dirty, s->wmark, 0, 0};
    // 先布防再取快照：快照之后的 CPU 写必然留下更新的页代号，下一次同步补得到。
    const int armed = nvn_dirty_protect_armed && nvn_dirty_protect_armed((const void *)(uintptr_t)a, (size_t)size);
    const int all = !armed || v->unarmed || v->retry || p->remap || p->unrel || !ps || (ps & (ps - 1));
    const int gpu = v->gpu || p->lost;   // 上次整片取自镜像，或落地记录不全：另按镜像版本找变过的页
    gms[GMS_EVAL]++;
    v->unarmed = !armed; v->gpu = 0; v->gpu_ver = 0;
    if (fresh || all || p->lost || gm_hit(&gm_old, a, end) || gm_page_dirty(a, size, &x)) {
        const char *why = gm_merge(c, s, v, p, fresh, all, gpu);
        if (why) { if (fresh) gm_forget1(v); v->retry = 1; return why; }
    }
    v->retry = 0;
    const char *why = gm_copy_pending(c, s, v, fresh ? 0 : s->seq, p);
    return why || !fresh ? why : gm_copy_flush(c, s, p);   // 新底本只有这一次从头拷，不能攒着等后面的片
}

static int gm_identify(struct gm_piece *v) {
    const uint8_t *mem;
    return v->pool_id || (rp_pool_find(v->r.cpu, v->r.bytes, &mem, NULL) && (v->pool_id = rp_buf_gmem_pool(mem, 1)));
}
// arm：本笔会写池表，做完要写回
static const char *gm_sync(nvn_gpu_cmd c, struct gm_slot *s, int first, int arm) {
    uint64_t dirty = nvn_dirty_now(), mapping = nvn_dirty_mapping_generation();
    uint64_t gen = rp_buf_epoch(), cpu_gen = rp_cpu_write_gen;
    const uint64_t wmark = rp_write_mark();
    gms[GMS_CALL]++; gms_flush();
    const int arming = arm && !s->armed;   // 本槽第一次要写回：逐片认归属
    if (!first && !arming && !s->unarmed && dirty == s->dirty && mapping == s->mapping && gen == s->buf_gen &&
        cpu_gen == s->cpu_gen && wmark == s->wmark && !nvn_dirty_tracking_unreliable() &&
        (!s->based || rp_buf_gmem_old_seq() <= s->seq)) return NULL;
    int unarmed = 0, based = 0, exact = 0, alias = 0;
    uint64_t seq = s->seq;
    const uint8_t *alias_mem = NULL;
    struct gm_pass p = {.gen = gen, .first = first, .remap = mapping != s->mapping, .unrel = nvn_dirty_tracking_unreliable()};
    if (arm || s->based) {
        uint64_t floor, serial;
        // 区间只收取过身份号的池：新热的片要先取号
        if (first || arming) for (int j = 1; j <= s->count; j++) if (s->pieces[j].offset && !gm_identify(&s->pieces[j])) return "pool_map_range_retired";
        p.older = gm_older(s, &floor, &serial);
        gm_up_prune(serial);
        exact = rp_buf_gmem_spans(&gm_wr, &gm_old, s->seq, floor, &seq);
        p.lost = exact != 1;
    }
    for (int j = 1; j <= s->count; j++) {
        struct gm_piece *v = &s->pieces[j];
        if (!v->offset) continue;
        uint64_t a = v->r.cpu, size = v->r.bytes;
        const uint8_t *mem;
        if (!rp_pool_find(a, size, &mem, NULL)) return "pool_map_range_retired";
        if (!gm_identify(v)) return "pool_map_range_retired";
        if (exact && mem != alias_mem) { alias = rp_buf_gmem_aliased(a, size); alias_mem = mem; }
        if (!exact || alias) gm_forget1(v);   // 逐字认不出归属，退回按页
        const int fresh = exact && !alias && arm && !v->base && gm_base_new(v);
        if (v->base) {
            const char *why = gm_sync_base(c, s, v, &p, fresh);
            if (why) { if (rp_gm_mix_end) rp_gm_mix_end(c); return why; }
            unarmed |= v->unarmed; based++;
            continue;
        }
        const int own = arm && (!exact || alias);
        const void *src = (const void *)(uintptr_t)a;
        // 有未落地的 GPU 写时，从原镜像按命令顺序拷；否则只读这一片，不为裸读取另建整池镜像。
        uint64_t ver;
        int fallback;
        if (rp_buf_gpu_pending_gmem(a, size, &ver, &fallback)) {
            const int touched = rp_write_touched(s->wmark, a, size);
            // 未跟踪池与 page_fresh 一致：本次提交内靠自写日志，换提交必须重取。
            const int untracked = fallback == RP_GM_UNTRACKED;
            const int global = fallback && !first && v->gpu && gen == s->buf_gen && cpu_gen == s->cpu_gen;
            const int same = !(own && arming) && ((ver && ver == v->gpu_ver) || global) && (!v->unarmed || untracked) && !v->retry &&
                             mapping == s->mapping && !touched && !nvn_dirty_tracking_unreliable();
            if (same && (untracked || dirty == s->dirty)) continue;   // 上次已布防，没有新的解保护
            // 推进共用戳之前先确认本片仍已布防，再按旧戳查脏。解保护中（已取代号、尚未发布页代号）会答未布防。
            // 同步前也要布防：镜像已有的页、整页在途的页都可能不经过镜像同步的布防。
            const int armed = nvn_dirty_protect_armed && nvn_dirty_protect_armed(src, (size_t)size);
            if (same && armed && !nvn_dirty_since(src, size, s->dirty)) continue;
            const int refresh = !untracked && (!armed || v->unarmed || v->retry || touched || ((!first || v->inherit) && mapping != s->mapping));
            gms[GMS_GPU]++; gms[GMS_GPU_B] += size;
            rp_pass_flush(c);
            if (own) {   // 记在拷贝之前：之后落地的也在表里
                gm_own_drop(s, a, a + size);
                if (!rp_buf_gmem_own(a, size, &s->own) && !rp_gm_span_add(&s->own, a, a + size, 0)) return "pool_map_alloc";
            }
            if (!rp_buf_copy_gmem(c, a, size, s->buf, v->offset, refresh)) return "pool_map_gpu_unresolved";
            // 逐页镜像可能在布防后取到并发缺页的新代号，却还没读到触发缺页的写。
            // 只有同步窗口内代号变化才需重试；不把已布防的片标成可盲写回。
            v->retry = !untracked && nvn_dirty_now() != dirty;
            v->gpu = 1; v->gpu_ver = ver; v->unarmed = !armed;
            unarmed |= v->retry || (!armed && !untracked) || (!ver && !fallback);
        } else {
            // 成功落地不改变已经录入槽的镜像内容。两次取槽之间新登记又落地的写另按页补，
            // 即使客体别名没有产生缺页也不能漏。不能把「曾有在途」当成整片失效。
            // 所以按页判：只拷脏页和回放自写过的页。全局代号 rp_cpu_write_gen / rp_buf_epoch 任何一处写或换帧都会变，
            // 拿它们判会让每次计算派发都把所有热片整片重拷（安卓提交线程剖面 gm_sync 占 34.65%），这里不再用。
            v->retry = 0;
            gm_own_drop(s, a, a + size);
            gms[GMS_EVAL]++;
            // 段太多（> GM_RUNS）退整片。
            uint64_t rlo[GM_RUNS], rhi[GM_RUNS]; int nr = 0;
            // 继承来的片（gm_inherit）内容是上一槽最后一次同步时的样子、戳也随之继承：按非首次判，只补脏页
            const int pf = first && !v->inherit, unrel = nvn_dirty_tracking_unreliable();
            int full = pf || v->unarmed || mapping != s->mapping || unrel;
            // 先布防再读页代号。缺页可能已推进全局代号、还没发布页代号，未布防时不能凭空日志跳过。
            v->unarmed = !nvn_dirty_protect_armed || !nvn_dirty_protect_armed(src, (size_t)size);
            unarmed |= v->unarmed;
            full |= v->unarmed;
            if (full) { gms[GMS_F_FIRST] += pf; gms[GMS_F_UNARMED] += v->unarmed != 0 && !pf; gms[GMS_F_MAP] += mapping != s->mapping && !pf; gms[GMS_F_UNREL] += unrel && !pf; }
            if (!full) {
                const int changed = gen != s->buf_gen && rp_buf_gpu_changed(a, size, s->buf_gen);
                const struct gm_dirty_ctx x = {s->dirty, s->wmark, s->buf_gen, changed};
                nr = gm_dirty_runs(a, size, nvn_dirty_page_size(), gm_page_dirty, &x, rlo, rhi, GM_RUNS);
                if (nr < 0) { full = 1; nr = 0; }
                if (!full && !nr) {
                    if (cpu_gen != s->cpu_gen || gen != s->buf_gen) { gms[GMS_OLD]++; gms[GMS_OLD_B] += size; }
                    v->gpu = 0; v->gpu_ver = 0;
                    continue;
                }
            }
            if (pf) {
                gms[GMS_FULL]++; gms[GMS_FULL_B] += size;
                if (!rp_cpu_peek(src, nvn_gpu_buf_cpu(s->buf)+v->offset, size)) return "pool_map_cpu_unreadable";
                continue;
            }
            // 同一提交内已经有命令在读它，不能再直写。先安全取快照，再录有序更新。
            int flushed = 0;
            if (full) {
                rlo[0] = a; rhi[0] = a + size; nr = 1;
                gms[GMS_FULL]++; gms[GMS_FULL_B] += size;
            } else for (int k = 0; k < nr; k++) { gms[GMS_RUN]++; gms[GMS_RUN_B] += rhi[k] - rlo[k]; }
            for (int k = 0; k < nr; k++) {
                const char *why = gm_copy_run(c, s, v, rlo[k], rhi[k], &flushed);
                if (why) return why;
            }
            v->gpu = 0; v->gpu_ver = 0;
        }
    }
    const char *why = gm_copy_flush(c, s, &p);
    if (rp_gm_mix_end) rp_gm_mix_end(c);
    if (why) return why;
    // 只发布入口快照。逐片检查或录拷贝期间发生的后续写仍在下一次的查询区间内。
    s->unarmed = unarmed; s->dirty = dirty; s->mapping = mapping; s->buf_gen = gen; s->cpu_gen = cpu_gen; s->wmark = wmark;
    s->based = based; s->seq = seq;
    if (arm) { s->armed = 1; s->armed_at = gm_serial; }
    return NULL;
}

// 新槽从上一槽继承：两槽里范围相同（guest / cpu / 字节都同）的热片，用 GPU 从上一槽拷到新槽，
// 新槽的戳（脏页 / 写入记号 / 映射 / 代号）取上一槽最后一次同步时的值，首次同步对这些片只补脏页。
// 每换一次提交就把所有热片整片从游戏内存重取一遍，是池表同步剩下的大头。
// 片按地址顺序紧挨着排（gm_plan），两边都连续的继承片并成一次拷贝，少打屏障。片 16 字节对齐，满足 copy_buf 的 4 字节要求。
// 上一槽的栅栏延到本次提交：拷贝在本次提交里，GPU 读完前 gm_take 不能把上一槽拿去 CPU 改写。
static int gm_inherit(nvn_gpu_cmd c, struct gm_slot *s, struct gm_slot *prev) {
    if (!prev || prev == s || !prev->buf || !prev->pieces || !prev->count) return 0;
    const int warm = gm_serial - prev->armed_at <= 12;   // 久不可写的一支不再养底本：早先的 store 都已写回
    int n = 0, k = 1, flushed = 0;
    uint64_t rs = 0, rd = 0, rl = 0;
    for (int j = 1; j <= s->count; j++) {
        struct gm_piece *v = &s->pieces[j];
        if (!v->offset) continue;
        while (k <= prev->count && prev->pieces[k].r.guest < v->r.guest) k++;
        if (k > prev->count) break;
        const struct gm_piece *pv = &prev->pieces[k];
        if (!pv->offset || !gm_same(&pv->r, &v->r)) continue;
        if (v->pool_id && v->pool_id != pv->pool_id) continue;
        v->pool_id = pv->pool_id;
        v->inherit = 1; v->unarmed = pv->unarmed; n++;
        v->gpu = pv->gpu; v->gpu_ver = pv->gpu_ver; v->retry = pv->retry;
        if (warm && pv->base) { v->base = pv->base; s->based++; }
        gms[GMS_INH]++; gms[GMS_INH_B] += v->r.bytes;
        if (rl && rs + rl == pv->offset && rd + rl == v->offset) { rl += v->r.bytes; continue; }
        if (rl) { if (!flushed) { rp_pass_flush(c); flushed = 1; } nvn_gpu_copy_buf(c, prev->buf, rs, s->buf, rd, rl); gms[GMS_INH_CP]++; }
        rs = pv->offset; rd = v->offset; rl = v->r.bytes;
    }
    if (rl) { if (!flushed) rp_pass_flush(c); nvn_gpu_copy_buf(c, prev->buf, rs, s->buf, rd, rl); gms[GMS_INH_CP]++; }
    if (s->based) {   // 更早的槽写回完也在减同一批引用
        pthread_mutex_lock(&gm_mu);
        for (int j = 1; j <= s->count; j++) if (s->pieces[j].base) s->pieces[j].base->refs++;
        pthread_mutex_unlock(&gm_mu);
    }
    if (n) {
        s->dirty = prev->dirty; s->wmark = prev->wmark; s->mapping = prev->mapping; s->buf_gen = prev->buf_gen; s->cpu_gen = prev->cpu_gen;
        s->seq = prev->seq; s->armed_at = prev->armed_at;
        prev->fence = s->fence;
    }
    return n;
}


// 本次提交做完（完成回调线程，栅栏发布之前：gm_take 要等栅栏，回调跑完之前本槽不会被改写）后，按写日志位把 GPU 写过的池片写回游戏内存。
// 写日志是池表 SSBO 里访问位图后的一段位图（绑定偏移 1），每位对应一个片号，由着色器的 Store / 原子置位。
// 写回的目的地是片的宿主地址 r.cpu（同 gm_sync 读的那一处）；r.guest 是 GPU 地址，只用于着色器查表。
// 位只说「这一片 GPU 写过」，不说写了哪几个字节，一片可以有几十 MB。有底本的片逐字认（见 gm_base）：
//   客体仍等于底本、槽与客体不同的字才写回；gm_wb 列出的区间一律让开。
// 没有底本的片（与虚拟映射共用字节、登记取不全、内存不足）和落地记录不全时，按页落：
//   - 同步之后 CPU 没写过的页（脏页戳 s->dirty 之后没脏）：游戏内存这页仍是上传时的内容，和镜像不同的字节只能是 GPU 写的，
//     先比再拷，相同的页不拷（拷了会把整页标脏、下一次同步白传一遍）；
//   - 同步之后 CPU 写过的页：分不出哪些字节是谁写的，整页拷会把游戏刚写的数据倒回旧值。跳过不落，计数并具名打前几条；
//   - 片未布防 / 跟踪不可靠：脏页戳不可信，只能整片比对后拷（计数为盲拷）。
// 读写游戏内存都经 rp_rw 别名：完成回调里同页可能还有别的回写没落地（sub_release 已开 rp_rw_scope）。
int nvn_gpu_buf_invalidate_cpu(nvn_gpu_buf b, uint64_t offset, uint64_t bytes) __attribute__((weak));
// 本槽写回时要让开的字节：最近一次同步之后落地的 GPU 写和回放的 CPU 改写、没有底本的片从镜像取过的在途写、更新的槽补过的 CPU 改写。
struct gm_wb { const struct gm_slot *s; struct rp_gm_spans skip, late; uint64_t seen, up; int lost, init; };
static void gm_wb_collect(struct gm_wb *w) {   // 持 gm_mu
    const struct gm_slot *const s = w->s;
    if (!w->init) {
        w->seen = s->seq;
        int ok = rp_buf_gmem_spans(NULL, &w->skip, s->seq, 0, &w->seen) == 1 && gm_up.lost <= s->serial;
        for (int i = 0; i < s->own.n; i++) ok &= rp_gm_span_add(&w->skip, s->own.v[i].lo, s->own.v[i].hi, 0);
        for (int i = 0; i < gm_up.log.n; i++) if (gm_up.log.v[i].seq > s->serial) ok &= rp_gm_span_add(&w->skip, gm_up.log.v[i].lo, gm_up.log.v[i].hi, 0);
        rp_gm_span_merge(&w->skip);
        w->up = gm_up.gen; w->lost = !ok; w->init = 1;
        return;
    }
    int ok = rp_buf_gmem_spans(NULL, &w->late, s->seq, 0, &w->seen) == 1 && gm_up.lost <= s->serial;
    if (gm_up.gen > w->up) {
        const uint64_t delta = gm_up.gen - w->up;
        const int from = (uint64_t)gm_up.log.n > delta ? gm_up.log.n - (int)delta : 0;
        for (int i = from; i < gm_up.log.n; i++)
            if (gm_up.log.v[i].seq > s->serial) ok &= rp_gm_span_add(&w->late, gm_up.log.v[i].lo, gm_up.log.v[i].hi, 0);
        w->up = gm_up.gen;
    }
    if (w->late.n >= GM_LATE) {
        for (int i = 0; i < w->late.n; i++) ok &= rp_gm_span_add(&w->skip, w->late.v[i].lo, w->late.v[i].hi, 0);
        w->late.n = 0;
        rp_gm_span_merge(&w->skip);
    }
    w->lost |= !ok;
}
static uint64_t gm_wb_cut(const struct gm_wb *w, uint64_t lo, uint64_t hi, int *in) {
    uint64_t e = gm_cut(&w->skip, lo, hi, in);
    if (*in) return e;
    for (int i = 0; i < w->late.n; i++) {
        const struct rp_gm_span *r = &w->late.v[i];
        if (r->hi <= lo || r->lo >= e) continue;
        if (r->lo <= lo) { *in = 1; return r->hi < hi ? r->hi : hi; }
        e = r->lo;
    }
    return e;
}
// [lo, hi) 里槽与客体不同的字写回。base 非空时只写客体仍等于底本的字，并把底本一起前移。持 gm_mu。
static void gm_wb_span(struct gm_wb *w, struct gm_base *base, uint64_t a, const uint8_t *src, uint64_t lo, uint64_t hi) {
    while (lo < hi) {
        int in;
        const uint64_t e = gm_wb_cut(w, lo, hi, &in), n = e - lo;
        if (in) { lo = e; continue; }
        const uint8_t *now = rp_rw_ptr((void *)(uintptr_t)lo, (size_t)n), *out = src + (lo - a);
        uint8_t *old = base ? base->data + (lo - a) : NULL;
        uint64_t k = gm_diff(now, out, 0, n);
        while (k < n && old && memcmp(now + k, old + k, 4)) k = gm_diff(now, out, k + 4, n);   // CPU 又改过，留客体的
        if (k == n) { lo = e; continue; }
        const uint64_t start = k;
        do k += 4; while (k < n && memcmp(now + k, out + k, 4) && (!old || !memcmp(now + k, old + k, 4)));
        lo += start;
        const uint64_t want = k - start, done = rp_buf_gmem_put(lo, out + start, want, w->seen);
        if (done) {
            if (old) memcpy(old + start, out + start, (size_t)done);
            atomic_fetch_add_explicit(&gmw[GMW_PAGE], 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&gmw[GMW_BYTES], done, memory_order_relaxed);
            lo += done;
        }
        if (done < want) {   // 刚有重叠的新落地或回放改写，增量并入让开的区间再从这里接着
            gm_wb_collect(w);
            if (base && w->lost) return;
        }
    }
}
static void gm_writeback(void *arg, int ok) {
    struct gm_slot *s = (struct gm_slot *)arg;
    if (!ok || !s || !s->buf || !s->pieces) { if (s) gm_wb_done(s); return; }
    if (nvn_gpu_buf_invalidate_cpu && !nvn_gpu_buf_invalidate_cpu(s->buf, 0, s->used)) { gm_wb_done(s); return; }
    const uint8_t *cpu = nvn_gpu_buf_cpu(s->buf);
    if (!cpu) { gm_wb_done(s); return; }
    const uint64_t ps = nvn_dirty_page_size();
    const int unrel = nvn_dirty_tracking_unreliable();
    struct gm_wb w = {.s = s};
    for (int i = 1; i <= s->count; i++) {
        if (!(cpu[GM_LOG + (i >> 3)] & (1u << (i & 7)))) continue;
        const struct gm_piece *v = &s->pieces[i];
        if (!v->offset || !v->r.bytes || v->r.bytes > GM_PIECE_MAX) continue;
        const uint64_t a = v->r.cpu, end = a + v->r.bytes;
        const uint8_t *mem;
        if (!rp_pool_find(a, v->r.bytes, &mem, NULL) || v->pool_id != rp_buf_gmem_pool(mem, 0)) {   // 池在提交期间退役：不写已还给系统的地址
            atomic_fetch_add_explicit(&gmw[GMW_GONE], 1, memory_order_relaxed);
            continue;
        }
        atomic_fetch_add_explicit(&gmw[GMW_PIECE], 1, memory_order_relaxed);
        const uint8_t *src = cpu + v->offset;
        const int blind = v->unarmed || unrel || !ps || (ps & (ps - 1));
        int blind_counted = 0;
        for (uint64_t lo = a, hi; lo < end; lo = hi) {
            pthread_mutex_lock(&gm_mu);
            if (!w.init || w.up != gm_up.gen) gm_wb_collect(&w);
            if (blind && !v->base && !blind_counted) { atomic_fetch_add_explicit(&gmw[GMW_BLIND], 1, memory_order_relaxed); blind_counted = 1; }
            const int exact = v->base && !w.lost;   // 逐字认得出归属，不看页
            if (exact || blind) {
                hi = lo + GM_WB_STEP;
                if (hi > end) hi = end;
            } else {
                hi = (lo & ~(ps - 1)) + ps;
                if (hi > end) hi = end;
            }
            if (exact) { gm_wb_span(&w, v->base, a, src, lo, hi); pthread_mutex_unlock(&gm_mu); continue; }
            if (blind && v->base) { pthread_mutex_unlock(&gm_mu); break; }   // 账不全又没有可信的页代号：分不清新旧，不落
            if (!blind && nvn_dirty_since((const void *)(uintptr_t)lo, (size_t)(hi - lo), s->dirty)) {
                const uint64_t k = atomic_fetch_add_explicit(&gmw[GMW_SKIP], 1, memory_order_relaxed);
                if (k < 8) {
                    char b[240];
                    snprintf(b, sizeof b, "池表写回跳过一页：片 %d（GPU 地址 0x%llx）宿主页 0x%llx 长 %llu 在同步之后被 CPU 写过，"
                             "这页上 GPU 的写不落（整页拷会把 CPU 刚写的数据倒回旧值）", i,
                             (unsigned long long)(v->r.guest + (lo - a)), (unsigned long long)lo, (unsigned long long)(hi - lo));
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
                }
                pthread_mutex_unlock(&gm_mu);
                continue;
            }
            gm_wb_span(&w, NULL, a, src, lo, hi);
            pthread_mutex_unlock(&gm_mu);
        }
    }
    free(w.skip.v); free(w.late.v);
    gm_wb_done(s);
}

static const char *gm_arm_writeback(struct gm_slot *s, uint64_t sub) {
    if (s->wb_sub == sub) return NULL;
    pthread_mutex_lock(&gm_mu); s->wb = 1; pthread_mutex_unlock(&gm_mu);
    if (!rp_sub_defer(gm_writeback, s)) {
        pthread_mutex_lock(&gm_mu); s->wb = 0; pthread_mutex_unlock(&gm_mu);
        return "pool_map_writeback_register";
    }
    s->wb_sub = sub;
    return NULL;
}

static const char *gm_prepare(nvn_gpu_cmd c, unsigned st, int writes) {
    const nvn_gpu_caps *caps = caps_cached();
    if (!(caps->storage_stages & (1u << st))) return "pool_map_stage_atomics_unsupported";
    // 回放核心的部分夹具只链绘制模块。没有提交完成、脏页或池快照钩子时，不能使用裸池表。
    if (!rp_pool_mirror_epoch || !rp_pool_ranges || !rp_sub_fence || !rp_fence_done || !nvn_dirty_since ||
        !rp_buf_gpu_pending_gmem || !rp_buf_gmem_pool || !rp_buf_gpu_changed || !rp_buf_copy_gmem || !rp_buf_gmem_spans)
        return "pool_map_optional_hooks_missing";
    uint64_t sub = rp_sub_serial(), epoch = rp_pool_mirror_epoch(NULL, 0);
    if (gm_current && gm_current->sub == sub && gm_current->epoch == epoch) {
        const char *why = gm_sync(c, gm_current, 0, writes || gm_current->armed);   // 写过的槽到提交结束都按可写同步
        return why || !writes ? why : gm_arm_writeback(gm_current, sub);
    }

    struct gm_slot *const prev = gm_current;
    gm_current = NULL;
    gm_serial++;
    struct gm_slot *s = gm_take(prev);
    if (!s) {   // 没有空槽：等最早一个已交出的槽做完再取，不整笔跳过（原先这里直接 pool_map_in_flight，一局跳过 25–162 笔）
        const uint64_t f = gm_wait_fence(rp_sub_fence());
        if (f && nvn_gpu_ok(nvn_gpu_fence_wait(f, 5000000000ull, NULL))) s = gm_take(prev);
    }
    if (!s) s = gm_grow();   // 全被本次提交占着：加槽
    if (!s) return "pool_map_in_flight";
    gm_clear_base(s); s->serial = gm_serial;
    if (!s->pieces) s->pieces = calloc(GM_ENTRIES, sizeof *s->pieces);
    if (!gm_history) gm_history = calloc(GM_ENTRIES, sizeof *gm_history);
    if (!gm_ranges) gm_ranges = malloc(GM_ENTRIES * sizeof *gm_ranges);
    struct rp_pool_range *const ranges = gm_ranges;
    if (!ranges || !s->pieces || !gm_history) return "pool_map_alloc";
    int n = rp_pool_ranges(ranges, GM_ENTRIES-1, &s->epoch);
    int ok = n >= 0 && gm_plan(s, ranges, n, gm_budget(caps));
    if (!ok) return n < 0 ? "pool_map_snapshot" : "pool_map_size_or_alignment";
    if (s->capacity < s->used) {
        if (s->buf) nvn_gpu_buf_release(s->buf, NULL, NULL);
        s->buf = NULL; s->capacity = 0;
        nvn_gpu_err err = {0};
        if (!nvn_gpu_ok(nvn_gpu_buf_create(s->used, NVN_GPU_MEM_SHARED, NULL, &s->buf, &err))) return "pool_map_gpu_alloc";
        s->capacity = s->used;
    }
    uint8_t *cpu = nvn_gpu_buf_cpu(s->buf);
    if (!cpu) return "pool_map_not_shared";
    gm_table(s, (uint32_t *)cpu);
    // 即使中途失败，之前已录的有序拷贝也可能引用本缓冲，必须等它们的栅栏。
    s->sub = sub; s->fence = rp_sub_fence();
    // 池表换代才逐片核对身份。未换代时沿用上一槽的身份，新热片在 gm_sync 首次查池时取号。
    if (prev && prev->epoch != s->epoch) {
        for (int j = 1; j <= s->count; j++) {
            struct gm_piece *v = &s->pieces[j];
            const uint8_t *mem;
            if (!v->offset) continue;
            if (!rp_pool_find(v->r.cpu, v->r.bytes, &mem, NULL) || !(v->pool_id = rp_buf_gmem_pool(mem, 1)))
                return "pool_map_range_retired";
        }
    }
    gm_inherit(c, s, prev);
    const char *why = gm_sync(c, s, 1, writes);
    if (why) return why;
    if (s->epoch != rp_pool_mirror_epoch(NULL, 0)) return "pool_map_range_retired";
    memcpy(gm_history+1, s->pieces+1, (size_t)s->count * sizeof *s->pieces);
    if (writes) {
        const char *why = gm_arm_writeback(s, sub);
        if (why) return why;
    }
    gm_count = s->count; gm_current = s;
    gm_keep_only(s);
    return NULL;
}
