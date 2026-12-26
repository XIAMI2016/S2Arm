// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 回放夹具也定义了写跟踪接口。仅将重名符号隔离，分块、保护、故障处理和判脏均走生产实现。
#define nvn_dirty_log_open sparse_real_log_open
#define nvn_dirty_log_read sparse_real_log_read
#define nvn_dirty_log_serial sparse_real_log_serial
#define nvn_dirty_mapping_generation sparse_real_mapping_generation
#define nvn_dirty_mp_stats sparse_real_mp_stats
#define nvn_dirty_now sparse_real_now
#define nvn_dirty_page_armed sparse_real_page_armed
#define nvn_dirty_page_gens sparse_real_page_gens
#define nvn_dirty_page_size sparse_real_page_size
#define nvn_dirty_protect sparse_real_protect
#define nvn_dirty_rw_alias sparse_real_rw_alias
#define nvn_dirty_rw_arm sparse_real_rw_arm
#define nvn_dirty_rw_enable sparse_real_rw_enable
#define nvn_dirty_rw_land sparse_real_rw_land
#define nvn_dirty_rw_nowait sparse_real_rw_nowait
#define nvn_dirty_rw_stats sparse_real_rw_stats
#define nvn_dirty_rw_written sparse_real_rw_written
#define nvn_dirty_since sparse_real_since
#define nvn_dirty_slot_stats sparse_real_slot_stats
#define nvn_dirty_span sparse_real_span
#define nvn_dirty_span_stats sparse_real_span_stats
#define nvn_dirty_stats sparse_real_stats
#define nvn_dirty_tracked sparse_real_tracked
#define nvn_dirty_tracking_unreliable sparse_real_tracking_unreliable
#define nvn_dirty_written_pages sparse_real_written_pages
#include "../gfx/nvn/nvn_dirty.c"

module_t *module_of(const void *p) { (void)p; return NULL; }
static int (*write_fault)(void *, int, void *);
void dm_fault_hook_register(int (*fn)(void *, int, void *)) { write_fault = fn; }
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { (void)fn; }
int sparse_real_write(uint8_t *p, uint8_t v) {
    // 直接送入已登记的缺页入口，避免在消毒器上替换进程信号处理器。
    if (!write_fault || !write_fault(p, 1, NULL)) return 0;
    *p = v;
    return 1;
}
