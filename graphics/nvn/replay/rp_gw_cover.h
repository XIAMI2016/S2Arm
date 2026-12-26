// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#ifndef RP_GW_COVER_H
#define RP_GW_COVER_H

#include <stdint.h>

// off/len 是镜像持有的完整区间；copy_len 是从 off 起需要回写到客体的字节数。只在同次提交、同一镜像内合并。
// seq / first：最近 / 最早一次登记（含并进来的）的先后号，池表按它判「上次同步之后又写过」「上次同步时已登记」。
// st/lg：nvk_land_check 开时登记那刻的脏页代号与池落地代号（合并登记取最早的）；sources：登记来源（安卓诊断，见 rp_buf_gpu_write_note_source）
struct gpu_write { uint64_t off, len, id; uint8_t mi, landing, sources, compute_only; uint64_t sub, copy_len; uint64_t st; uint32_t lg; uint64_t seq, first; };

// 有效前提：仅在持 g_bmu 的同一次解析内、针对同一份镜像、期间登记表不变、且按页地址递增查询。
// end 之前已走过的覆盖段可以跳过；若 next > end，则 [end,next) 没有登记。
struct gw_cursor { uint64_t end, next; };

static inline int gw_covers(struct gw_cursor *cursor, const struct gpu_write *writes, int count,
                            int mi, uint64_t lo, uint64_t hi) {
    while (lo < hi) {
        if (lo < cursor->end) {
            lo = cursor->end;
            continue;
        }
        if (lo < cursor->next) return 0;

        uint64_t end = lo, next = UINT64_MAX;
        for (int i = 0; i < count; i++) {
            const struct gpu_write *w = &writes[i];
            if (w->mi != mi) continue;
            if (w->off <= lo) {
                if (w->off + w->len > end) end = w->off + w->len;
            } else if (w->off < next) {
                next = w->off;
            }
        }
        cursor->end = end;
        cursor->next = next;
        if (end == lo) return 0;
        lo = end;
    }
    return 1;
}

#endif
