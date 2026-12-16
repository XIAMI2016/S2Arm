#include "input.h"
#include <pthread.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t current_buttons;
// 短按锁存（同 runtime/src/pad.c、iOS 用的那份）：按下与松开落在两次 HID 读之间时，
// 读取方仍能看到一次按下；读一次就清。
static uint32_t latch;
static int32_t current_sticks[4];
static uint64_t current_ns;

// 本地多手柄：1 号起各槽一份（0 号就是上面那份）。一把锁管全部槽，读写都只拷几个字。
static struct { uint32_t buttons, latch; int32_t sticks[4]; } pads[S2A_ANDROID_PADS];
static uint32_t pads_live;
static int pads_seen;   // 这一局接过第二只：之后一直报位图，拔掉时服务层才会把那一格断开
static int pads_cap;    // 游戏收几人（0 = 不限）：超出的槽不当玩家，它们的输入并回玩家 1（单人游戏里哪只手柄都能玩）
static int slot_is_player(int slot) { return !pads_cap || slot < pads_cap; }
static int64_t deflection(const int32_t *s) { return (int64_t)s[0] * s[0] + (int64_t)s[1] * s[1]; }

void s2a_android_input_set(uint32_t buttons, const int32_t sticks[4]) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&lock);
    latch |= buttons & ~current_buttons;
    current_buttons = buttons;
    memcpy(current_sticks, sticks, sizeof current_sticks);
    current_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    pthread_mutex_unlock(&lock);
}
void s2a_android_input_reset(void) {   // 失焦 / 换局：连排队的短按一起清，不给下一次读留看不见的按下
    const int32_t zero[4] = {0}; s2a_android_input_set(0, zero);
    pthread_mutex_lock(&lock); latch = 0;
    for (int i = 0; i < S2A_ANDROID_PADS; i++) memset(&pads[i], 0, sizeof pads[i]);   // 接着的槽不变，只清按键
    pthread_mutex_unlock(&lock);
}
uint32_t s2a_android_input_read(int32_t sticks[4], uint64_t *timestamp_ns) {
    pthread_mutex_lock(&lock);
    uint32_t buttons = current_buttons | latch;
    latch = 0;
    memcpy(sticks, current_sticks, sizeof current_sticks);
    for (int i = 1; i < S2A_ANDROID_PADS; i++) {
        if (!(pads_live >> i & 1) || slot_is_player(i)) continue;
        buttons |= pads[i].buttons | pads[i].latch;
        pads[i].latch = 0;
        for (int k = 0; k < 4; k += 2)
            if (deflection(pads[i].sticks + k) > deflection(sticks + k)) memcpy(sticks + k, pads[i].sticks + k, 2 * sizeof *sticks);
    }
    if (timestamp_ns) *timestamp_ns = current_ns;
    pthread_mutex_unlock(&lock);
    return buttons;
}
static int slot_ok(int slot) { return slot >= 1 && slot < S2A_ANDROID_PADS; }
void s2a_android_input_set_pad(int slot, uint32_t buttons, const int32_t sticks[4]) {
    if (!slot_ok(slot)) return;
    pthread_mutex_lock(&lock);
    if (pads_live >> slot & 1) {
        pads[slot].latch |= buttons & ~pads[slot].buttons;
        pads[slot].buttons = buttons;
        memcpy(pads[slot].sticks, sticks, sizeof pads[slot].sticks);
    }
    pthread_mutex_unlock(&lock);
}
void s2a_android_input_connected(uint32_t connected) {
    connected &= ((1u << S2A_ANDROID_PADS) - 1) & ~1u;
    pthread_mutex_lock(&lock);
    for (int i = 1; i < S2A_ANDROID_PADS; i++)
        if (!(connected >> i & 1)) memset(&pads[i], 0, sizeof pads[i]);
    pads_live = connected;
    if (connected) pads_seen = 1;
    pthread_mutex_unlock(&lock);
}
void s2a_android_input_set_cap(int players) {
    pthread_mutex_lock(&lock);
    pads_cap = players > 0 && players < S2A_ANDROID_PADS ? players : 0;
    pthread_mutex_unlock(&lock);
}
uint32_t s2a_android_input_read_pad(int slot, int32_t *sticks) {
    memset(sticks, 0, 4 * sizeof *sticks);
    if (!slot_ok(slot)) return 0;
    pthread_mutex_lock(&lock);
    uint32_t buttons = pads[slot].buttons | pads[slot].latch;
    pads[slot].latch = 0;
    memcpy(sticks, pads[slot].sticks, sizeof pads[slot].sticks);
    pthread_mutex_unlock(&lock);
    return buttons;
}
int s2a_android_input_pad_count(void) {
    pthread_mutex_lock(&lock);
    int n = 1;
    for (int i = 1; i < S2A_ANDROID_PADS; i++) if ((pads_live >> i & 1) && slot_is_player(i)) n = i + 1;
    pthread_mutex_unlock(&lock);
    return n;
}
int s2a_android_input_player_mask(void) {
    pthread_mutex_lock(&lock);
    uint32_t players = pads_cap ? (1u << pads_cap) - 1 : ~0u;
    int mask = pads_seen ? (int)((pads_live & players) | 1u) : -1;
    pthread_mutex_unlock(&lock);
    return mask;
}
uint32_t s2a_vpad_read(int32_t sticks[4]) { return s2a_android_input_read(sticks, NULL); }

