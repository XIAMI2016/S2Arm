// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

/** 宿主单测：BackExitGuard 的时间窗口、边界、超时重武装、reset 与时钟回拨保护。 */
public final class BackExitGuardTest {
    private static void check(boolean ok, String why) {
        if (!ok) throw new AssertionError(why);
    }

    public static void main(String[] args) {
        BackExitGuard guard = new BackExitGuard();

        // 首次按下只武装、不退出
        check(!guard.onBack(1000L), "first back must not exit");
        // 窗口内再按放行退出，并自动解除武装
        check(guard.onBack(1000L + 500L), "second back within window must exit");
        check(!guard.onBack(1000L + 600L), "third back after confirm must re-arm instead of exiting");

        // 精确边界（+WINDOW_MS）放行
        guard.reset();
        check(!guard.onBack(5000L), "first back at 5000 must not exit");
        check(guard.onBack(5000L + BackExitGuard.WINDOW_MS), "back at exact window boundary must exit");

        // 超出窗口（+WINDOW_MS + 1）不退出，且重新武装，之后窗口内再按才退出
        guard.reset();
        check(!guard.onBack(10000L), "first back at 10000 must not exit");
        check(!guard.onBack(10000L + BackExitGuard.WINDOW_MS + 1L), "back past window must not exit");
        check(guard.onBack(10000L + BackExitGuard.WINDOW_MS + 1001L), "back within new window must exit");

        // reset（如 onPause 切后台）清除待确认状态
        guard.reset();
        check(!guard.onBack(20000L), "arm before reset");
        guard.reset();
        check(!guard.onBack(20500L), "back after reset must not exit");

        // 时钟回拨保护（nowMs < armedAtMs 不误退出，重新武装）
        guard.reset();
        check(!guard.onBack(30000L), "arm at 30000");
        check(!guard.onBack(29999L), "clock rollback must not exit");
        check(guard.onBack(30500L), "subsequent back within window from rolled-back timestamp must exit");

        // 手柄返回键：有 BUTTON_B 的手柄吞掉，没有的当 Switch B（位 0），两种都不进退出确认
        check(BackExitGuard.padBackBit(true) == -1, "pad with BUTTON_B: back must be swallowed");
        check(BackExitGuard.padBackBit(false) == 0, "pad without BUTTON_B: back is its B (Switch bit 0)");

        System.out.println("BackExitGuardTest: PASS");
    }
}
