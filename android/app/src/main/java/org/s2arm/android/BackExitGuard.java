// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

/** 游戏内返回键防误触状态机：确认窗口内连续按两次返回键才放行退出。 */
public final class BackExitGuard {
    public static final long WINDOW_MS = 2000L;

    private boolean armed;
    private long armedAtMs;

    /**
     * 记录一次返回键按下事件（传入单调时钟毫秒数）。
     * 返回 true 表示确认窗口内二次按下、可退出；false 表示首次按下或已超时、需提示玩家。
     */
    public boolean onBack(long nowMs) {
        if (armed && nowMs >= armedAtMs && (nowMs - armedAtMs) <= WINDOW_MS) {
            armed = false;
            return true;
        }
        armed = true;
        armedAtMs = nowMs;
        return false;
    }

    /** 切后台或开始收局时清除待确认状态，避免回到前台后误触一次直接退出。 */
    public void reset() {
        armed = false;
    }
}
