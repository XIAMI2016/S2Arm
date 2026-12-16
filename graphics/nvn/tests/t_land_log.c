// 回写明细行的打印规则（graphics/nvn/gfx/nvn/nvn_land_log.h，#3028）。期望手写：
//   ① 前 256 次全打；257 次起只打 2 的幂次（512、1024）
//   ② 第 300 次起每次都慢（3 ms）：只有第一次（破纪录）单打，后面同样慢的不打；更慢的一次（5 ms）再单打
//   ③ 慢回写满 10 秒后的下一次调用交出汇总：次数、总耗时、最长与窗里实际一致，交完清零
//   ④ 快回写（1 ms）不进时间窗；窗里没有慢回写就不出汇总
//   ⑤ 旧规则下 300..1300 次每次都打（1001 行），新规则只打 2 的幂次 + 破纪录 + 汇总
#include "../gfx/nvn/nvn_land_log.h"
#include <stdio.h>

static int bad;
#define CK(c, ...) do { int ok_ = (c); printf("%s ", ok_ ? "✓" : "✗"); printf(__VA_ARGS__); printf("\n"); if (!ok_) bad++; } while (0)

int main(void) {
    land_log_win w = {0}; land_log_sum s;
    const uint64_t ms = 1000000ull;
    int lines = 0, sums = 0;
    for (uint64_t c = 1; c <= 256; c++) lines += (land_log_note(&w, c, c * ms, 1 * ms, &s) & LAND_LOG_LINE) != 0;
    CK(lines == 256, "① 前 256 次全打（实为 %d）", lines);
    int l257 = land_log_note(&w, 257, 257 * ms, 1 * ms, &s), l512 = land_log_note(&w, 512, 512 * ms, 1 * ms, &s);
    CK(!(l257 & LAND_LOG_LINE) && (l512 & LAND_LOG_LINE), "① 257 次不打、512 次打（%d / %d）", l257, l512);
    CK(w.n == 0 && !(l512 & LAND_LOG_SUM), "④ 1 ms 的快回写不进时间窗（窗里 %llu 次）", (unsigned long long)w.n);

    // ② ③：第 300..1300 次，每 10 ms 一次、每次 3 ms；第 700 次 5 ms
    land_log_win w2 = {0}; lines = sums = 0;
    uint64_t t0 = 1000 * ms, sum_n = 0, sum_ns = 0, sum_max = 0; int first = 0, at700 = 0, at701 = 0;
    for (uint64_t c = 300; c <= 1300; c++) {
        uint64_t dur = c == 700 ? 5 * ms : 3 * ms, now = t0 + (c - 300) * 10 * ms;
        int r = land_log_note(&w2, c, now, dur, &s);
        if (c == 300) first = r; if (c == 700) at700 = r; if (c == 701) at701 = r;
        if (r & LAND_LOG_LINE) lines++;
        if (r & LAND_LOG_SUM) { sums++; if (sums == 1) { sum_n = s.n; sum_ns = s.ns; sum_max = s.max; } }
    }
    CK((first & LAND_LOG_LINE) && !(at701 & LAND_LOG_LINE), "② 第一次慢回写破纪录单打，之后同样慢的不打（300：%d，701：%d）", first, at701);
    CK(at700 & LAND_LOG_LINE, "② 更慢的 5 ms 再单打（700：%d）", at700);
    // 第一个窗起于第 300 次（t0），第 1000 次时 now − t0 = 7000 ms，到 t0 + 10 s 是第 1300 次：那次先交出 300..1299 共 1000 次
    CK(sums == 1 && sum_n == 1000 && sum_ns == 999 * 3 * ms + 5 * ms && sum_max == 5 * ms,
       "③ 满 10 秒交一行汇总：1000 次、总 3002 ms、最长 5 ms（实为 %d 行，%llu 次、%llu ms、最长 %llu ms）",
       sums, (unsigned long long)sum_n, (unsigned long long)(sum_ns / ms), (unsigned long long)(sum_max / ms));
    CK(w2.n == 1, "③ 交完清零、第 1300 次进新窗（新窗 %llu 次）", (unsigned long long)w2.n);
    // 300..1300 里 2 的幂次只有 512、1024：单打 = 2 + 破纪录 2（300、700）
    CK(lines == 4, "⑤ 1001 次慢回写只单打 4 行（2 的幂次 2 + 破纪录 2），旧规则 1001 行（实为 %d）", lines);

    land_log_win w3 = {0};
    int r = land_log_note(&w3, 400, 0, 1 * ms, &s); r |= land_log_note(&w3, 401, 20000 * ms, 1 * ms, &s);
    CK(!(r & LAND_LOG_SUM), "④ 窗里没有慢回写，过了 10 秒也不出汇总");

    printf("%s t_land_log：%s\n", bad ? "✗" : "✓", bad ? "有不符" : "全过");   // 结论行带 ✓ / ✗（runtime/gate.sh 按「✓ t_」认结论）
    return bad != 0;
}
