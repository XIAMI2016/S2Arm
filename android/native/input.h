#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void s2a_android_input_set(uint32_t buttons, const int32_t sticks[4]);
void s2a_android_input_reset(void);
// The latest state and when it was set (CLOCK_MONOTONIC ns; 0 before the first set). Any thread.
// Buttons also carry presses released since the previous read (short-press latch, as runtime/src/pad.c);
// a read consumes them.
uint32_t s2a_android_input_read(int32_t sticks[4], uint64_t *timestamp_ns);
// Local multiplayer: slot 0 is player 1 (the calls above); slots 1..S2A_ANDROID_PADS-1 are further controllers, each with
// its own state and short-press latch. `connected` is the bit mask of slots >= 1 that have a controller; a slot leaving
// the mask is cleared. Same protocol as macos/front_mac.m / ios/controller.m, read by InputPump through s2a_android_pads.
#define S2A_ANDROID_PADS 8
void s2a_android_input_set_pad(int slot, uint32_t buttons, const int32_t sticks[4]);
void s2a_android_input_connected(uint32_t connected);
void s2a_android_input_set_cap(int players);   // players the game accepts (0: no limit); slots beyond it drive player 1
uint32_t s2a_android_input_read_pad(int slot, int32_t *sticks);
int s2a_android_input_pad_count(void);    // highest occupied slot + 1, at least 1
// -1 until a second controller has been seen in this process run of input (single-pad sessions keep the plain path),
// then bit 0 (player 1 always exists: touch pad) | the occupied slots.
int s2a_android_input_player_mask(void);
// Same ABI as ios/vpad.m, for the existing InputPump hook.
uint32_t s2a_vpad_read(int32_t sticks[4]);
#ifdef __cplusplus
}
#endif

