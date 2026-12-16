#include "native.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../native/runtime/platform/layout_android.inc"

int main(int argc, char **argv) {
    assert(argc == 6);
    const char *why = NULL;
    s2a_layout_requirements r;
    s2a_layout l;
    char note[256];
    assert(s2a_android_layout_requirements_read(argv[1], 0x0100000000abcdefull, &r, &why) == 0);
    assert(!s2a_android_layout_split(&r, 0, &why, note, sizeof note));
    if (atoi(argv[5])) {
        s2a_layout_requirements too_large = r;
        too_large.heap_size = 8ull << 30;   // 上限不定档：72 GiB − 固定 2146 MiB − 63 GiB = 7070 MiB 放不下
        assert(s2a_android_layout_split(&too_large, 0, &why, note, sizeof note) == -1);
        assert(too_large.heap_size == 8ull << 30); // 超预算不悄悄截堆
        assert(s2a_android_layout_compute(3, 16ull << 20, &r, 0x6000000000ull, 64ull << 30, &l) == -2);
    }
    assert(!s2a_android_layout_compute(3, 16ull << 20, &r, 0x6000000000ull, 72ull << 30, &l));
    const uint64_t gb = 1ull << 30;
    // 36 位老款（NPDM 地址空间类型 1）：期望按 Horizon 36 位布局手算，窗口 72 GiB 起在 2^36，只许用这一块（64 GiB）里的；与需求表无关
    {
        const uint64_t W = 1ull << 36; s2a_layout a;
        assert(s2a_android_layout_need(1, 0, &r) == 32 * gb && s2a_android_layout_need(0, 0, &r) == 0);
        assert(!s2a_android_layout_compute(1, 0, &r, W, 72 * gb, &a));
        assert(a.as_type == 1 && a.win_base == W && a.win_size == 32 * gb && a.aslr_base == W && a.aslr_size == 32 * gb);
        assert(a.tlsio_base == W && a.tlsio_size == (2ull << 20) && a.stack_base == W + (2ull << 20) && a.stack_base + a.stack_size == W + 0x78000000);
        assert(a.heap_base == W + 2 * gb && a.heap_size == 6 * gb && a.alias_base == W + 8 * gb && a.alias_size == 6 * gb);
        assert(!s2a_android_layout_compute(1, 0, &r, W + 40 * gb, 72 * gb, &a) && a.aslr_base + a.aslr_size <= 2 * W);   // 起点靠块尾：不越过块末
        assert(s2a_android_layout_compute(0, 0, &r, W, 72 * gb, &a) == -1 && s2a_android_layout_compute(2, 0, &r, W, 72 * gb, &a) == -1);   // 32 位款仍不支持
    }
    uint64_t start = (l.alias_base + 0x3fe00000ull + (gb | 0xfff)) & ~(gb - 1);
    int fits = start + 62 * gb <= l.alias_base + l.alias_size - 0x1000;
    printf("pack layout: alias=%uGiB heap=%lluMiB SDK62fit=%d\n", r.alias_gb, (unsigned long long)(l.heap_size >> 20), fits);
    assert(r.alias_gb == (unsigned)atoi(argv[2]));
    assert((l.heap_size >> 20) == strtoull(argv[3], NULL, 10));
    assert(fits == atoi(argv[4]));
    return 0;
}
