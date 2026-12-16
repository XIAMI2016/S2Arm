package org.s2arm.android;

/**
 * Which controller is which player. A controller takes the lowest free slot with its first input, not when it connects:
 * a handheld's built-in pad that nobody touches must not push the Bluetooth pad to player 2. It keeps the slot until it
 * disconnects, so the others stay where they are and it gets the free slot back when it returns. No Android types.
 */
final class PadSlots {
    static final int MAX = 8, NONE = -1;   // input.h S2A_ANDROID_PADS
    private final int[] device = new int[MAX];
    PadSlots() { java.util.Arrays.fill(device, NONE); }

    /** The slot this controller already has, or NONE. */
    int find(int id) {
        for (int i = 0; i < MAX; i++) if (id != NONE && device[i] == id) return i;
        return NONE;
    }
    /** The controller's slot, taking the lowest free one; NONE when all are taken. */
    int take(int id) {
        int slot = find(id);
        for (int i = 0; slot == NONE && i < MAX; i++) if (device[i] == NONE) { device[i] = id; slot = i; }
        return slot;
    }
    void remove(int id) { int slot = find(id); if (slot != NONE) device[slot] = NONE; }
    /** Bit mask of occupied slots. */
    int occupied() {
        int mask = 0;
        for (int i = 0; i < MAX; i++) if (device[i] != NONE) mask |= 1 << i;
        return mask;
    }
}
