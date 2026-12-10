// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package android.app;

public class GameState {
    public static final int MODE_NONE = 0;
    public static final int MODE_UNKNOWN = 1;
    public static final int MODE_GAMEPLAY_INTERRUPTIBLE = 2;
    public static final int MODE_GAMEPLAY_UNINTERRUPTIBLE = 3;
    public static final int MODE_CONTENT = 4;

    public final boolean isLoading;
    public final int mode;

    public GameState(boolean isLoading, int mode) {
        this.isLoading = isLoading;
        this.mode = mode;
    }
}
