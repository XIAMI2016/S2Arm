// 宿主内存看门狗上限（graphics/nvn/gfx/nvn/mem_cap.h，#3005）：玩家包缺省不设上限、不退出；设了 DM_MEM_CAP_GB 照旧按上限退出。
//   期望手写：没设 / 空串 / 0 → 上限 0，足迹 1 TB 也不判超；设 24 → 24576 MB 不超、24577 MB 超（足迹严格大于 24 × 1024 才退）
#include <stdio.h>
#include "../../graphics/nvn/gfx/nvn/mem_cap.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("✗ "); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main(void) {
    const unsigned long long tb = 1024ull * 1024;   // 1 TB，单位 MB
    CHECK(dm_mem_cap_gb(NULL) == 0, "没设 DM_MEM_CAP_GB → 上限 0（实际 %ld）", dm_mem_cap_gb(NULL));
    CHECK(!dm_mem_over(tb, dm_mem_cap_gb(NULL)), "玩家包（没设）足迹 1 TB 也不退出");
    CHECK(!dm_mem_over(24577, dm_mem_cap_gb(NULL)), "玩家包（没设）足迹 24577 MB 不退出（#3005 24 GB 的 Mac）");
    CHECK(dm_mem_cap_gb("") == 0 && !dm_mem_over(tb, dm_mem_cap_gb("")), "设成空串 = 没设");
    CHECK(dm_mem_cap_gb("0") == 0 && !dm_mem_over(tb, dm_mem_cap_gb("0")), "设 0 = 不设上限");
    CHECK(dm_mem_cap_gb("24") == 24, "设 24 → 上限 24 GB");
    CHECK(!dm_mem_over(24576, dm_mem_cap_gb("24")), "设 24：足迹 24576 MB（正好 24 GB）不退出");
    CHECK(dm_mem_over(24577, dm_mem_cap_gb("24")), "设 24：足迹 24577 MB 退出");
    printf("%s t_mem_cap：%d 处不符\n", bad ? "✗" : "✓", bad);
    return bad ? 1 : 0;
}
