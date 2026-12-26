// ---------------------------------------------------------------- 设备显存账（诊断，常开）
// 读档时 GL 显存一个取样间隔里从 ~125 MB 涨到 1–5 GB、被系统按 GPU_OVER_LIMIT 杀掉（Pura X，11-19），而日志里没有任何分配读数。
// 这里给每次 vkAllocateMemory / vkFreeMemory 按类别（nvn_vk_memacct.h）记存活字节，两种行（宿主日志里 grep "memacct"）：
//   memacct big  ：单笔 ≥ 64 MiB 的分配（每秒最多 8 行，超出的计数随下一行报）；
//   memacct step ：合计每越过一个新的 256 MiB 台阶报一行各类别现存量（高水位，回落再涨回不重报）。
// 句柄 → (字节, 类别) 用开放寻址表（删除做后移，不留墓碑），一把锁护；只在分配 / 释放时走，与驱动调用相比可忽略。
// 本文件在 nvn_vk_dq.inc 之后包含：下面的 vkFreeMemory 重定向接在两级回放的包装之上，后端（含后面的 .inc）每次释放都过账。
#include <stddef.h>
#define MA_BIG (64ull << 20)
#define MA_STEP (256ull << 20)
#define MA_SLOTS (1u << 17)
static const char *const ma_names[NVK_MA_N] = {
    "tex", "tex-bcdec", "bc-decode-dst", "bc-staging", "bc-shadow", "upload-staging", "frontend-buf", "wsi", "buf-pre", "other", "sparse",
};
static struct { VkDeviceMemory m; uint64_t bytes; uint32_t cat; } g_ma_tab[MA_SLOTS];
static pthread_mutex_t g_ma_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_ma_cur[NVK_MA_N], g_ma_live[NVK_MA_N], g_ma_total, g_ma_peak, g_ma_step, g_ma_n;
static uint64_t g_ma_untracked, g_ma_fails;
static uint64_t g_ma_win_ns; static uint32_t g_ma_win_n, g_ma_dropped;

static uint32_t ma_hash(VkDeviceMemory m) { return (uint32_t)(((uint64_t)(uintptr_t)m * 0x9E3779B97F4A7C15ull) >> 47) & (MA_SLOTS - 1); }
static uint64_t ma_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static int ma_big_ok_locked(void) {   // 大块行限速：每秒最多 8 行
    uint64_t now = ma_now_ns();
    if (now - g_ma_win_ns >= 1000000000ull) { g_ma_win_ns = now; g_ma_win_n = 0; }
    if (g_ma_win_n >= 8) { g_ma_dropped++; return 0; }
    g_ma_win_n++;
    return 1;
}
static int ma_cats_locked(char *b, size_t n) {   // 各类别现存量：名字=MiB/个数（空类别不列）
    int at = 0;
    for (int i = 0; i < NVK_MA_N && at >= 0 && (size_t)at < n; i++)
        if (g_ma_live[i])
            at += snprintf(b + at, n - (size_t)at, " %s=%.1fMiB/%llu", ma_names[i], (double)g_ma_cur[i] / 1048576.0, (unsigned long long)g_ma_live[i]);
    return at;
}

// ---- 贴图分桶（诊断，常开）：读档时 tex 类一台阶一台阶涨到 3.3 GB，光看类别分不出是哪种贴图、哪条路建的、建了拆没拆。
// 按（vk 格式, 宽, 高, 层 / 深, 级, 采样, usage, 建图 flags, 来路）记存活张数与绑定字节（t->mem_size：含 texmem 池复用的块），
// 外加全局「按来路 建 / 拆」计数与「已 release 但还被引用（悬着）」的张数。宿主日志里 grep "memacct tex"：
//   memacct tex-top：每个新的 256 MiB 台阶（每秒最多一次，没赶上的下次补）一行汇总 + 按字节前 15 桶；
//   memacct tex-pad：单张绑定字节 > 理论字节 1.5 倍 + 64 KiB（驱动对齐垫得多 / 级数层数比客体声明的多），前 16 张逐张、之后每 64 张一张。
// 来路按建图描述推（后端看不到核心的调用点）：bc-decoded 计算解码；internal 不带 VIEW_FMT（核心建图一律带，不带的是后端 / 通道影子 / 零贴图）；
//   upload 带 CPU_UPLOAD（内容来自游戏内存）；storage / gpu-rt / gpu-sampled 归 GPU 的（rt = 能当附件，核心对可渲染格式一律带）。
// 理论字节 = Σ级（宽 × 高 × 深 / 块）× 每块字节 × 层 × 采样；BC 现解按解码后的格式，展开格式按展开后的每像素字节。
enum { MT_BC = 0, MT_INTERNAL, MT_UPLOAD, MT_STORAGE, MT_RT, MT_SAMPLED, MT_NREASON };
static const char *const mt_names[MT_NREASON] = { "bc-decoded", "internal", "upload", "storage", "gpu-rt", "gpu-sampled" };
enum { MT_BKT = 2048, MT_TOTAL = MT_BKT + 2 };   // 开放寻址，满后稠密 / 稀疏分开汇总，避免混算
typedef struct { int32_t vkfmt; uint32_t nvnfmt, w, h, d, levels, samples, usage, flags; uint8_t reason, used, sparse; } mt_key;
static struct { mt_key k; uint64_t live, bytes, nominal, created, destroyed, dangling, theo, req; } g_mt[MT_TOTAL];
// 每个真实物理页持有一份，初始清零。桶内按虚拟绑定量显示，共享页只在首绑 / 末解绑进出合计。
// PR-2 在映射提交成功后逐页调用，销图前先撤掉全部绑定。这里不动按物理堆块记的 g_ma_total。
typedef struct { uint64_t bytes, refs; } ma_sparse_page;
static uint64_t g_mt_sparse_bound;
static inline int ma_tex_sparse_page(uint32_t b, ma_sparse_page *page, uint64_t bytes, int bind) {
    if (!page || !bytes || b >= MT_TOTAL) return 0;
    pthread_mutex_lock(&g_ma_mu);
    int ok = g_mt[b].k.sparse && g_mt[b].live && (!page->refs || page->bytes == bytes);
    if (ok && bind) {
        if (!page->refs++) { page->bytes = bytes; g_mt_sparse_bound += bytes; }
        g_mt[b].bytes += bytes;
    } else if (ok && page->refs && g_mt[b].bytes >= bytes) {
        if (!--page->refs) g_mt_sparse_bound -= bytes;
        g_mt[b].bytes -= bytes;
    } else ok = 0;
    pthread_mutex_unlock(&g_ma_mu);
    return ok;
}
static uint64_t g_mt_created[MT_NREASON], g_mt_destroyed[MT_NREASON], g_mt_dangling, g_mt_dangling_bytes;
static uint64_t g_mt_pad_n, g_mt_pad_bytes, g_mt_dump_ns; static int g_mt_dump_pending;
static int g_mt_hold_pending;   // 台阶表报过且有悬着的贴图：下一次贴图 release 时做一遍持有者普查（backend_vulkan.c ma_holders_maybe）
static void ma_tex_dump_maybe(void);
static uint64_t texmem_bytes_now(void);   // texmem 池现存字节（定义在池那一节；拆掉的贴图显存留在池里时不在桶里）
void nvn_be_tex_counters(uint64_t *init, uint64_t *rel) __attribute__((weak));   // 回放核心（rp_entry.c）：游戏 Initialize / Finalize 的贴图累计数；没链进来时为空

static int mt_reason(int bc_decoded, uint32_t usage) {
    if (bc_decoded) return MT_BC;
    if (!(usage & NVN_GPU_TEX_VIEW_FMT)) return MT_INTERNAL;
    if (usage & NVN_GPU_TEX_CPU_UPLOAD) return MT_UPLOAD;
    if (usage & NVN_GPU_TEX_STORAGE) return MT_STORAGE;
    if (usage & NVN_GPU_TEX_RENDER) return MT_RT;
    return MT_SAMPLED;
}
static uint32_t mt_vk_texel_bytes(VkFormat f) {   // 只覆盖 BC 现解的输出格式
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_UINT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UINT: return 8;
    default: return 0;
    }
}
// 理论字节（0 = 算不出）。d3 = 3D 贴图的深度（每级减半），layers = 数组层数。
static uint64_t mt_theo_bytes(uint32_t nvn_format, VkFormat host_fmt, int bc_decoded, uint32_t w, uint32_t h, uint32_t d3,
                              uint32_t layers, uint32_t levels, uint32_t samples) {
    uint32_t bw = 1, bh = 1, bb = 0;
    if (bc_decoded) bb = mt_vk_texel_bytes(host_fmt);
    else {
        nvn_fmt_info fi; int ebpp = 0;
        if (!nvn_fmt_info_of(nvn_format, &fi)) return 0;
        if (fi.expand && nvn_fmt_expand_target(nvn_format, NULL, &ebpp) && ebpp > 0) bb = (uint32_t)ebpp;
        else { bb = fi.bytes; bw = fi.bw ? fi.bw : 1; bh = fi.bh ? fi.bh : 1; }
    }
    if (!bb) return 0;
    uint64_t sum = 0;
    for (uint32_t l = 0; l < levels && l < 32; l++) {
        uint64_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, ld = d3 >> l ? d3 >> l : 1;
        sum += ((lw + bw - 1) / bw) * ((lh + bh - 1) / bh) * ld * bb;
    }
    return sum * (layers ? layers : 1) * (samples ? samples : 1);
}
static uint32_t mt_hash(const mt_key *k) {
    const uint32_t *p = (const uint32_t *)k; uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(mt_key, reason) / 4; i++) h = (h ^ p[i]) * 16777619u;
    return ((h ^ k->reason) * 2654435761u) & (MT_BKT - 1);
}
// 建图成功后登记；返回桶号（存在贴图上，拆的时候按它出账）。
static uint32_t ma_tex_add(const mt_key *key, uint64_t bytes, uint64_t req, uint64_t theo, VkFormat fmt) {
    mt_key k; memcpy(&k, key, sizeof k); k.used = 1;   // 调用方整体清零过（填充字节参与比较）
    // flags 是建图时的后端标志。小稀疏图用稠密副本时仍按稠密图报。稀疏图 add/del 的 bytes 传名义字节。
    k.sparse = !!(k.flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT);
    char pad[240]; pad[0] = 0;
    pthread_mutex_lock(&g_ma_mu);
    uint32_t i = mt_hash(&k), n = 0;
    while (g_mt[i].k.used && memcmp(&g_mt[i].k, &k, sizeof k) && ++n < MT_BKT) i = (i + 1) & (MT_BKT - 1);
    if (n >= MT_BKT) i = MT_BKT + k.sparse;
    if (!g_mt[i].k.used) { g_mt[i].k = k; g_mt[i].theo = theo; g_mt[i].req = req; }
    g_mt[i].live++; g_mt[i].created++;
    if (k.sparse) g_mt[i].nominal += bytes; else g_mt[i].bytes += bytes;
    g_mt_created[k.reason]++;
    if (!k.sparse && theo && req > theo + theo / 2 + (64u << 10)) {
        g_mt_pad_n++; g_mt_pad_bytes += req - theo;
        if (g_mt_pad_n <= 16 || !(g_mt_pad_n & 63))
            snprintf(pad, sizeof pad, "memacct tex-pad #%llu: req=%.2fMiB theo=%.2fMiB (x%.2f) vk %d nvn %#x %ux%ux%u L%u S%u usage %#x flags %#x %s",
                     (unsigned long long)g_mt_pad_n, (double)req / 1048576.0, (double)theo / 1048576.0, (double)req / (double)theo,
                     (int)fmt, k.nvnfmt, k.w, k.h, k.d, k.levels, k.samples, k.usage, k.flags, mt_names[k.reason]);
    }
    pthread_mutex_unlock(&g_ma_mu);
    if (pad[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", pad);
    ma_tex_dump_maybe();   // 台阶在这张图的 vkAllocateMemory 里越过时，表里要带上它：登记完再补报
    return i;
}
// 稀疏图建图实付为零。共享物理页只在首次绑定 / 最后解除时进出一次账，按首个持有桶归属。
// 页堆按自己的 sp_page.bound 计首绑 / 末解：与 ma_tex_sparse_page 记进同一本账（桶内已绑 + 全局稀疏合计），多解不下溢。
static void ma_sparse_delta(uint32_t bucket, int64_t delta) {
    pthread_mutex_lock(&g_ma_mu);
    if (bucket < MT_TOTAL && (delta >= 0 || (g_mt[bucket].bytes >= (uint64_t)-delta && g_mt_sparse_bound >= (uint64_t)-delta))) {
        g_mt[bucket].bytes += (uint64_t)delta;
        g_mt_sparse_bound += (uint64_t)delta;
    }
    pthread_mutex_unlock(&g_ma_mu);
}
static void ma_tex_dangle(uint32_t b, uint64_t bytes) {   // release 时还被引用：悬着（段 / 视图还拿着）
    pthread_mutex_lock(&g_ma_mu);
    if (b < MT_TOTAL) g_mt[b].dangling++;
    g_mt_dangling++;
    if (b < MT_TOTAL && !g_mt[b].k.sparse) g_mt_dangling_bytes += bytes;   // 共享页不能按每图名义量计悬挂字节
    pthread_mutex_unlock(&g_ma_mu);
}
static void ma_tex_del(uint32_t b, uint64_t bytes, int dangled) {
    pthread_mutex_lock(&g_ma_mu);
    if (b < MT_TOTAL && g_mt[b].k.used) {
        if (g_mt[b].live) g_mt[b].live--;
        if (g_mt[b].k.sparse) {
            g_mt[b].nominal -= bytes < g_mt[b].nominal ? bytes : g_mt[b].nominal;
            bytes = 0;
        } else g_mt[b].bytes -= bytes < g_mt[b].bytes ? bytes : g_mt[b].bytes;
        g_mt[b].destroyed++;
        g_mt_destroyed[g_mt[b].k.reason]++;
        if (dangled) { if (g_mt[b].dangling) g_mt[b].dangling--; if (g_mt_dangling) g_mt_dangling--; g_mt_dangling_bytes -= bytes < g_mt_dangling_bytes ? bytes : g_mt_dangling_bytes; }
    }
    pthread_mutex_unlock(&g_ma_mu);
}
static _Atomic uint64_t g_mt_mut_saved;   // 建图时 nvk_rt_mutable_min 省掉 MUTABLE_FORMAT 的累计张数（backend_vulkan.c nvn_gpu_tex_create 加；tex-top 行 mut-min=）
static void ma_tex_dump_maybe(void) {
    enum { TOP = 15, LINE = 448 };
    static char buf[(TOP + 1) * LINE];   // 只在持 g_ma_mu 时写；打印在锁外，靠 dumping 标志防两个线程同时用
    static int dumping;
    int nl = 0;
    if (!__atomic_load_n(&g_mt_dump_pending, __ATOMIC_RELAXED)) return;   // 快路：没有待报的台阶（无锁读，下面持锁再判）
    const uint64_t pool = texmem_bytes_now();   // 先于 g_ma_mu 取：texmem_drain 持池锁时会 vkFreeMemory → 过账取 g_ma_mu，锁序不能反
    pthread_mutex_lock(&g_ma_mu);
    const uint64_t now = ma_now_ns();
    if (!g_mt_dump_pending || dumping || (g_mt_dump_ns && now - g_mt_dump_ns < 1000000000ull)) { pthread_mutex_unlock(&g_ma_mu); return; }
    g_mt_dump_pending = 0; g_mt_dump_ns = now; dumping = 1;
    uint64_t live = 0, bytes = g_mt_sparse_bound;
    for (uint32_t i = 0; i < MT_TOTAL; i++) if (g_mt[i].k.used) { live += g_mt[i].live; if (!g_mt[i].k.sparse) bytes += g_mt[i].bytes; }
    uint64_t gi = 0, gr = 0;
    if (nvn_be_tex_counters) nvn_be_tex_counters(&gi, &gr);
    int at = snprintf(buf, LINE, "memacct tex-top @%.0fMiB: live=%llu %.1fMiB dangling=%llu/%.1fMiB pad=%llu/%.1fMiB texmem-pool=%.1fMiB guest-init=%llu guest-rel=%llu mut-min=%llu |",
                      (double)g_ma_total / 1048576.0, (unsigned long long)live, (double)bytes / 1048576.0,
                      (unsigned long long)g_mt_dangling, (double)g_mt_dangling_bytes / 1048576.0,
                      (unsigned long long)g_mt_pad_n, (double)g_mt_pad_bytes / 1048576.0, (double)pool / 1048576.0,
                      (unsigned long long)gi, (unsigned long long)gr, (unsigned long long)atomic_load_explicit(&g_mt_mut_saved, memory_order_relaxed));
    for (int r = 0; r < MT_NREASON && at > 0 && at < LINE; r++)
        at += snprintf(buf + at, LINE - (size_t)at, " %s=+%llu/-%llu", mt_names[r], (unsigned long long)g_mt_created[r], (unsigned long long)g_mt_destroyed[r]);
    nl = 1;
    uint8_t taken[MT_TOTAL]; memset(taken, 0, sizeof taken);
    for (int t = 0; t < TOP; t++) {
        int best = -1;
        for (uint32_t i = 0; i < MT_TOTAL; i++)
            if (g_mt[i].k.used && !taken[i] && (g_mt[i].bytes || g_mt[i].nominal) && (best < 0 || g_mt[i].bytes > g_mt[best].bytes)) best = (int)i;
        if (best < 0) break;
        taken[best] = 1;
        const mt_key *k = &g_mt[best].k;
        char sparse[96] = "";
        if (k->sparse) snprintf(sparse, sizeof sparse, " sparse nominal=%.2fMiB bound=%.2fMiB",
                                (double)g_mt[best].nominal / 1048576.0, (double)g_mt[best].bytes / 1048576.0);
        snprintf(buf + (size_t)nl * LINE, LINE,
                 "memacct tex-top #%d: %.1fMiB live=%llu (+%llu/-%llu dangling %llu) vk %d nvn %#x %ux%ux%u L%u S%u usage %#x flags %#x[%s%s%s%s] %s req=%.2fMiB theo=%.2fMiB%s",
                 t + 1, (double)g_mt[best].bytes / 1048576.0, (unsigned long long)g_mt[best].live, (unsigned long long)g_mt[best].created,
                 (unsigned long long)g_mt[best].destroyed, (unsigned long long)g_mt[best].dangling, k->vkfmt, k->nvnfmt, k->w, k->h, k->d, k->levels,
                 k->samples, k->usage, k->flags,
                 (k->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ? "M" : "", (k->flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) ? "E" : "",
                 (k->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? "C" : "", (k->flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) ? "A" : "",
                 mt_names[k->reason], (double)g_mt[best].req / 1048576.0, (double)g_mt[best].theo / 1048576.0, sparse);
        nl++;
    }
    if (g_mt_dangling) __atomic_store_n(&g_mt_hold_pending, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_ma_mu);
    for (int i = 0; i < nl; i++) nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", buf + (size_t)i * LINE);
    pthread_mutex_lock(&g_ma_mu); dumping = 0; pthread_mutex_unlock(&g_ma_mu);
}

void nvn_vk_memacct_alloc(VkDeviceMemory m, uint64_t bytes, int cat) {
    if (!m) return;
    if (cat < 0 || cat >= NVK_MA_N) cat = NVK_MA_OTHER;
    char big[256], step[640]; big[0] = step[0] = 0;
    pthread_mutex_lock(&g_ma_mu);
    if (g_ma_n >= MA_SLOTS - MA_SLOTS / 8) { g_ma_untracked++; pthread_mutex_unlock(&g_ma_mu); return; }   // 表满：不记（释放时也查不到，账平）
    uint32_t i = ma_hash(m);
    while (g_ma_tab[i].m) i = (i + 1) & (MA_SLOTS - 1);
    g_ma_tab[i].m = m; g_ma_tab[i].bytes = bytes; g_ma_tab[i].cat = (uint32_t)cat; g_ma_n++;
    g_ma_cur[cat] += bytes; g_ma_live[cat]++; g_ma_total += bytes;
    if (g_ma_total > g_ma_peak) g_ma_peak = g_ma_total;
    if (bytes >= MA_BIG && ma_big_ok_locked()) {
        snprintf(big, sizeof big, "memacct big: %.1f MiB cat=%s total=%.1fMiB live=%llu dropped=%u",
                 (double)bytes / 1048576.0, ma_names[cat], (double)g_ma_total / 1048576.0, (unsigned long long)g_ma_n, g_ma_dropped);
        g_ma_dropped = 0;
    }
    if (g_ma_total >= (g_ma_step + 1) * MA_STEP) {
        g_ma_step = g_ma_total / MA_STEP;
        int at = snprintf(step, sizeof step, "memacct step %llu MiB: total=%.1fMiB peak=%.1fMiB live=%llu untracked=%llu fails=%llu |",
                          (unsigned long long)(g_ma_step * (MA_STEP >> 20)), (double)g_ma_total / 1048576.0, (double)g_ma_peak / 1048576.0,
                          (unsigned long long)g_ma_n, (unsigned long long)g_ma_untracked, (unsigned long long)g_ma_fails);
        if (at > 0 && (size_t)at < sizeof step) ma_cats_locked(step + at, sizeof step - (size_t)at);
        g_mt_dump_pending = 1;   // 贴图分桶表随台阶报（限速，见 ma_tex_dump_maybe）
    }
    pthread_mutex_unlock(&g_ma_mu);
    if (big[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", big);
    if (step[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", step);
    if (cat != NVK_MA_TEX && cat != NVK_MA_TEX_BC) ma_tex_dump_maybe();   // 贴图自己的分配：登记进桶之后由 ma_tex_add 报
}

void nvn_vk_memacct_free(VkDeviceMemory m) {
    if (!m) return;
    pthread_mutex_lock(&g_ma_mu);
    uint32_t i = ma_hash(m);
    while (g_ma_tab[i].m && g_ma_tab[i].m != m) i = (i + 1) & (MA_SLOTS - 1);
    if (g_ma_tab[i].m) {
        uint32_t cat = g_ma_tab[i].cat;
        g_ma_cur[cat] -= g_ma_tab[i].bytes; g_ma_live[cat]--; g_ma_total -= g_ma_tab[i].bytes; g_ma_n--;
        for (uint32_t j = i;;) {   // 后移删除：把探测链上后面能前移的项挪进空位
            j = (j + 1) & (MA_SLOTS - 1);
            if (!g_ma_tab[j].m) break;
            uint32_t k = ma_hash(g_ma_tab[j].m);
            if ((j > i && (k <= i || k > j)) || (j < i && k <= i && k > j)) { g_ma_tab[i] = g_ma_tab[j]; i = j; }
        }
        g_ma_tab[i].m = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_ma_mu);
}

// 分配失败也报一行（限速同大块行）：GPU_OVER_LIMIT 之前驱动若先拒了，能看到是哪一类。
static void ma_fail(uint64_t bytes, int cat, VkResult r) {
    char b[200]; b[0] = 0;
    pthread_mutex_lock(&g_ma_mu);
    g_ma_fails++;
    if (ma_big_ok_locked())
        snprintf(b, sizeof b, "memacct fail: %.1f MiB cat=%s rc=%d total=%.1fMiB", (double)bytes / 1048576.0,
                 ma_names[cat >= 0 && cat < NVK_MA_N ? cat : NVK_MA_OTHER], (int)r, (double)g_ma_total / 1048576.0);
    pthread_mutex_unlock(&g_ma_mu);
    if (b[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "mem", b);
}

static VkResult ma_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, VkDeviceMemory *m, int cat) {
    VkResult r = vkAllocateMemory(d, ai, NULL, m);
    if (r == VK_SUCCESS && *m) nvn_vk_memacct_alloc(*m, (uint64_t)ai->allocationSize, cat);
    else ma_fail((uint64_t)ai->allocationSize, cat, r);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ma_vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    if (m) nvn_vk_memacct_free(m);   // 先出账再真释放：释放之后同一句柄可能马上被别的线程分到
    vkFreeMemory(d, m, a);
}
#undef vkFreeMemory
#define vkFreeMemory ma_vkFreeMemory
// 放弃段的直接释放（nvn_vk_dq.inc 的 dq_raw_free_memory，绕过两级回放的包装）定义在本文件之前、不走上面的重定向：同样先出账，
//   否则放弃段里释放的缓冲显存永远留在账上，句柄被驱动再分出去时表里还多一条同句柄的旧项。
static void ma_dq_raw_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    if (m) nvn_vk_memacct_free(m);
    dq_raw_free_memory(d, m, a);
}
#define dq_raw_free_memory ma_dq_raw_free_memory
