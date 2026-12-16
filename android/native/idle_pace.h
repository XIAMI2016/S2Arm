// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 闲时省电（#3035）：只在「没有输入」且「画面静止」时把上屏降到 30 帧，任何输入或画面变化立刻回满帧。
//   没有输入 = 手柄 / 虚拟键与摇杆、触屏都没动过 ≥ 5 秒（开局前 600 帧不算）；
//   画面静止 = 后端给的上屏画面签名（backend_vulkan_idle_sig.inc：源图逐级对半缩到 ≤ 64 宽读回再散列）连续 30 帧相同。
//   签名只在「已无输入 5 秒」时才要（s2a_idle_sig_wanted），游玩时后端一笔不多录。
//   关：S2A_IDLE_POWER_SAVE=0 或 debug.s2a.idle_save=0。
void s2a_idle_note_input(uint32_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);   // 手柄 / 虚拟键：按下或摇杆不在零位、或和上次不同，算一次输入
void s2a_idle_note_activity(void);                                                          // 触屏这类没有「静止值」的输入：来一次算一次
int s2a_idle_is_active(void);                 // 正按 30 帧节拍上屏
int s2a_idle_sig_wanted(void);                // 后端这一帧要不要录画面签名
void s2a_idle_note_sig(uint64_t sig, int ok); // 后端读回的签名（按上屏顺序）；ok=0 = 这帧签不了（源格式不能缩放等），按「变了」算
void s2a_idle_pace_after_present(double period_s);   // 上屏后调：闲时把这一帧补睡到 30 帧节拍，输入一来立刻醒

#ifdef S2A_IDLE_TEST
uint64_t s2a_idle_test_now(void);   // 测试给的单调钟
void s2a_idle_test_reset(void);
#endif

#ifdef __cplusplus
}
#endif
