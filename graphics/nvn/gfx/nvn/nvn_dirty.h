// Write-protect dirty-page tracking for guest memory (nvn_dirty.c)
#pragma once
#include <stddef.h>
#include <stdint.h>

extern int (*nvn_dirty_far_fn)(uint64_t a, uint64_t n);          // 远端别名区判定（宿主填）：登记时远端池不登记、不加写保护
void nvn_dirty_add_range(const void *mem, size_t size);           // Register a memory pool as a tracked range (the first call registers the page-fault hook and the host pre-write hook)
void nvn_dirty_stat(int *live, int *peak, int *cap);                // number of registered memory pools, peak, tracking table capacity (for the memory readout line)
void nvn_dirty_remove_range(const void *mem);                     // Pool destruction: restore protected pages to writable and mark invalid
int nvn_dirty_tracked(const void *addr, size_t len);
void nvn_dirty_protect(const void *addr, size_t len);              // Set the covered pages read-only
// 同 nvn_dirty_protect，但先做只读 acquire 预过滤避免已 PG_PROT 页发无谓 CAS RMW，
// 且返回 1 当且仅当 [addr, addr+len) 覆盖的每一页均已落锁 PG_PROT 且跟踪可靠（无并发 PG_BUSY / 无 mprotect 失败）。
int nvn_dirty_protect_armed(const void *addr, size_t len);
// 保护分块（页数，相对所属映射起点对齐）。0 = 逐页（共享默认，与 main 一致；Apple 路径也编本文件）。
// 安卓直连在第一次纹理上传前设 1 MiB（debug.s2a.chunk_kb 可调），避免逐页 mprotect 切碎 AHB 映射。
// 换底（AHB 换页）后重建跟踪：原地重置状态、发布新映射代际、按分块重新加保护。
// 返回 1 = 已替换；0 = 该地址本来没有跟踪条目（调用方应走 add_range）。
int nvn_dirty_replace_range(const void *mem, size_t size);
// 映射代际：每次 add/remove/replace 后变化，缓存据此重新验证句柄与保护状态。
uint64_t nvn_dirty_mapping_generation(void);
// 脏页追加日志（#1501 A②）：须在任何池登记前配置；失败（已有活池 / 原子操作非无锁）返回 0，调用方沿用逐页核对。
// 每次一页从只读变可写就追加一条 [a, b)（宿主页对齐地址，在页变可写之前发布）。
int nvn_dirty_log_configure(int enabled);
// 起游标：之后的事件才算。返回 0 = 这个范围没有可用日志（未启用 / 保留量用尽 / 与别的池重叠 / 换底过 / 跟踪不可靠）。
int nvn_dirty_log_open(const void *span, uint64_t *ident, uint64_t *cursor);
// 把游标之后的事件逐条交给 fn（可能重复，调用方按幂等处理），游标前移。返回 0 = 不可用或丢过事件（环绕）：
// 调用方必须按逐页代号重建自己的状态，再 nvn_dirty_log_open 重新起游标（先起游标、后读代号）。
int nvn_dirty_log_read(const void *span, uint64_t ident, uint64_t *cursor, void (*fn)(void *user, uintptr_t a, uintptr_t b), void *user);
// 日志事件序号（信号安全、无锁）：返回最新「已开始」的事件号；*settled = 1 表示没有事件正在追加（ser == pub 的同一快照）。
// 缺页路径先追加日志、后推页写代号，回放用它在两笔之间判断这段空窗里有没有事件，避免把「日志已记、代号还没推」误判成没变。
uint64_t nvn_dirty_log_serial(int *settled);
// addr 所在页此刻只读（之后的写必然缺页、必然进日志）：1 = 是。加保护被并发的解保护挡住时为 0，调用方不能当已同步。
int nvn_dirty_page_armed(const void *span, const void *addr);
void nvn_dirty_set_chunk_pages(uint32_t pages);
uint32_t nvn_dirty_chunk_pages(void);
// 冷池加保护（MP_REARM）自适应前瞻上限（单位：chunk，0 或 1 = 关闭扩窗，缺省 0，苹果/Mac 零影响；安卓 nvk_session 按 nvk_dirty_rearm_win 设 32）。
// 仅作用于独占大池（!aliases）；发生 MP_FAULT / MP_PROACTIVE 时立退 1 chunk，待冷却期连续无缺页重布防后再恢复冷扩（打中前瞻区则冷却指数翻倍）。
// MP_FAULT / MP_PROACTIVE 解防粒度严格保持 1 chunk 不变。
void nvn_dirty_set_rearm_max_chunks(uint32_t max_chunks);
uint32_t nvn_dirty_rearm_max_chunks(void);
// 代际此刻不可靠：整段解防重试在途或 mprotect 失败未恢复。为 1 时按保守路径查询（视为脏 / 代际 -1）。
int nvn_dirty_tracking_unreliable(void);
uint64_t nvn_dirty_now(void);                                      // Current generation: taken before upload, as the stamp of that content
int nvn_dirty_since(const void *addr, size_t len, uint64_t stamp); // Covered pages were written after the stamp -> 1
const void *nvn_dirty_span(const void *addr, size_t len);          // The tracked range holding the span (a handle to keep; NULL = untracked)
int nvn_dirty_since_span(const void *span, const void *addr, size_t len, uint64_t stamp);   // nvn_dirty_since through a kept handle (rechecked, scanned again only if it no longer holds the span)
long nvn_dirty_page_gens(const void *span, const void *addr, size_t len, uint64_t *gens, size_t n);   // write generation of each page of the span (0 = never written); page count, -1 = untracked / over n
// 取范围（find_span）走有序索引，答案与线性扫逐位相同（装得下的范围里槽号最小的），只是不再每问一次扫一遍整张表。
// 调用线程自己的累计：索引答的次数、退回线性扫的次数（写者正在改表 / 复查代际不一致 / 零长度 / 索引不可用）、索引答的那些次一共访问了多少个节点。
void nvn_dirty_span_stats(uint64_t *idx_hits, uint64_t *scans, uint64_t *nodes);
size_t nvn_dirty_page_size(void);                                  // Host page size the tracking works in (16 KB on Apple systems: one page can hold several 4 KB-aligned NVN resources)
long nvn_dirty_written_pages(const void *span, const void *addr, size_t len, uint64_t stamp, uint64_t *bits, size_t nbits);   // bit k = page k of the span written after stamp; returns the page count, -1 = untracked / over nbits
void nvn_dirty_stats(uint64_t *faults, uint64_t *preps);           // Cumulative: number of page faults triggered by game writes, number of pages unprotected before host writes
void nvn_dirty_mp_stats(uint64_t *calls, uint64_t *pages, uint64_t *ns);   // Cumulative: this module's mprotect call count, pages covered, time spent
typedef struct nvn_dirty_mp_breakdown {
    uint64_t rearm_calls, rearm_pages, rearm_ns;
    uint64_t fault_calls, fault_pages, fault_ns;
    uint64_t proact_calls, proact_pages, proact_ns;
    uint64_t widen_calls, widen_extra_chunks, widen_skip_cool, widen_skip_alias, widen_bad_hits;
} nvn_dirty_mp_breakdown;
void nvn_dirty_mp_breakdown_stats(nvn_dirty_mp_breakdown *out);            // Per-cause breakdown (rearm / fault / proact) for long-frame diagnostics
void nvn_dirty_slot_stats(int *live, int *used_slots, uint64_t *adds_total); // Currently live slots, slot table high-water mark, total number of registrations
// 回写读时等（开关 nvk_lwb_readwait，rp_exec.c 用；安卓缺省开，鸿蒙 / 苹果缺省关）：
//   enable 传「这次提交已做完且已落地」的判定，传 NULL = 关；arm 在跨帧重叠放行时给还没落地的小块回写目标所在页设 PROT_NONE，
//   游戏代码读到时在缺页里等到 fence 落地（上限 100 毫秒，超时报红后继续等——宁可慢，不静默读到旧值）；land 在 fence 那次提交的
//   回写落地前调，解除它的陷阱。宿主代码（含完成回调写事件 / 计数器 / 遮挡结果）碰到只解除、不等，写入照常落地。
enum { NVN_DIRTY_RW_ARM, NVN_DIRTY_RW_SKIP, NVN_DIRTY_RW_WAIT_N, NVN_DIRTY_RW_WAIT_US, NVN_DIRTY_RW_WAIT_MAX,
       NVN_DIRTY_RW_TIMEOUT, NVN_DIRTY_RW_HOST, NVN_DIRTY_RW_STALE, NVN_DIRTY_RW_ST_N };
void nvn_dirty_rw_enable(int (*done)(uint64_t fence));
int nvn_dirty_rw_arm(const void *addr, size_t len, uint64_t fence);
void nvn_dirty_rw_land(uint64_t fence);
void nvn_dirty_rw_stats(uint64_t *out);   // 累计：武装、没武装成、游戏代码真等次数 / 微秒 / 最长、超时、宿主代码只解除、过期缺页重执行
