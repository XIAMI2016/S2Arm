// 系统手柄震动（GCDeviceHaptics / CHHapticEngine）失败之后的退避与判死——纯逻辑，不含 CoreHaptics /
//   GameController 依赖，放在头里是为了能在 Mac 宿主上单测（runtime/tests/t_haptic_retry.c）。
//
// 为什么要有这个头：真机日志（iPhone 15 Pro / iOS 27.0.1 / LiveContainer 里的包）里
//   「【红】系统手柄震动：创建播放器失败 Couldn't communicate with a helper application.」
//   在一局 35 分钟里出现 61,341 次，占整份 host.log 71,152 行的 86%，且整局一次都没播放成功过。
//   原因是旧实现失败即 system_reset_on_queue() 把 engine 与 player 一起清掉，下一个震动帧
//   （游戏每秒提交约 29 次）又从「建引擎 → 起引擎 → 建播放器」重来一遍：三次 XPC 往返、三次日志，
//   全在 g_system_haptics_queue 这条串行队列上。抖动本身不是缺陷，把抖动放大成每帧一次才是。
//
// 判据：这个错误是环境性的（CoreHaptics 连不上系统的 haptic helper），重建引擎不会让它变好。
//   所以连续失败 S2A_HP_MAX_FAILS 次就判死，本设备本局不再尝试；换手柄（system_select_device）
//   时重新发一张牌——那之后再失败也只再报一行。
#ifndef S2A_HAPTIC_RETRY_H
#define S2A_HAPTIC_RETRY_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// 连续失败多少次判死。3 次足够区分「开机瞬间抖动」（前两次会自愈）与「这个环境根本连不上」。
#define S2A_HP_MAX_FAILS 3
// 第 n 次失败后的退避：首次 1000 ms（等 helper 起来），之后 4000 ms。判死后不再退避（直接不试）。
#define S2A_HP_BACKOFF_MS(fails) ((fails) <= 1 ? 1000u : 4000u)

typedef struct {
    int fails;             // 连续失败次数（成功一次即清零）
    bool disabled;         // 已判死：本设备本局不再尝试
    bool reported;         // 已报过第一行红（之后只累计，不再逐次刷屏）
    bool diagnosed;        // 已打过一次引擎 / locality 诊断行
    uint64_t retry_at_ns;  // CLOCK_UPTIME_RAW 纳秒；早于此刻不重试。0 = 没有退避
} s2a_hp_state;

typedef enum {
    S2A_HP_TRY = 0,   // 允许这次尝试
    S2A_HP_SKIP,      // 退避期内或已判死：直接返回，一个 CoreHaptics 调用都不碰
} s2a_hp_action;

static inline s2a_hp_action s2a_hp_should_try(const s2a_hp_state *state, uint64_t now_ns) {
    if (state->disabled) return S2A_HP_SKIP;
    if (state->retry_at_ns && now_ns < state->retry_at_ns) return S2A_HP_SKIP;
    return S2A_HP_TRY;
}

// 记一次失败；返回 true 表示这一次把设备判死了。
static inline bool s2a_hp_on_fail(s2a_hp_state *state, uint64_t now_ns) {
    state->fails++;
    if (state->fails >= S2A_HP_MAX_FAILS) {
        state->disabled = true;
        state->retry_at_ns = 0;
        return true;
    }
    state->retry_at_ns = now_ns + (uint64_t)S2A_HP_BACKOFF_MS(state->fails) * 1000000ull;
    return false;
}

// 真的播起来了：撤掉退避与判死（引擎被系统复位后又自愈的路径）。
static inline void s2a_hp_on_ok(s2a_hp_state *state) {
    state->fails = 0;
    state->retry_at_ns = 0;
    state->disabled = false;
}

// 换手柄 / 手柄重新接入：给一次新机会。reported 不清——同一局里已经报过的问题不再刷屏。
static inline void s2a_hp_rearm(s2a_hp_state *state) {
    state->fails = 0;
    state->retry_at_ns = 0;
    state->disabled = false;
}

// 游戏振幅 → 系统手柄震动强度（Mac 宿主 macos/front_mac.m 用）。游戏给的是线性马达（HD 震动）的振幅，常见值很小；
//   系统手柄多是转子马达，按原值当强度几乎感觉不到（11-10 M1 Max / DualSense / 程序号 0400486024DEC000：游戏每秒给 0.002–0.191，
//   0.19 按 0.19 播没感觉，同一只手柄强度 1 明显）。小振幅抬高、单调不减、封顶 1：1.25·sqrt(a)·(3 − 2·a^0.15)，
//   0.064 → 0.53、0.191 → 0.79，a ≥ 0.45 起为 1。系数 1.25 是同一玩家同一场景试 0.63 / 0.79 两档后取的。
//   下限 S2A_HP_FLOOR（11-29 M1 Pro / DualSense / 一款平台动作游戏：角色走动时游戏一直给 0.001–0.02，HD 马达上只是很轻的触感，
//   没有下限时曲线抬成 0.10–0.33，一走就麻麻地震；下限 0.004 试过还是麻）：下限及以下当 0，下限到 2 倍下限之间按
//   (a − 下限) / 下限 线性接回原曲线（0.03 → 0.20），2 倍下限（0.04 → 0.44）起与原曲线一致。不用硬台阶：振幅在下限附近波动时
//   会「不震 / 明显震」反复切换。上面 11-10 调曲线时那款游戏的常见值 0.06–0.19 在 2 倍下限以上，换算不变。
#define S2A_HP_FLOOR 0.02f
static inline float s2a_hp_feel(float amplitude) {
    if (!(amplitude > S2A_HP_FLOOR)) return 0;
    float v = 1.25f * sqrtf(amplitude) * (3 - 2 * powf(amplitude, 0.15f));
    float ramp = (amplitude - S2A_HP_FLOOR) / S2A_HP_FLOOR;
    if (ramp < 1) v *= ramp;
    return v < 1 ? v : 1;
}

// 这只手柄的震动要不要改走手机（#1974）：有的夹持手柄没有马达，却以带震动的手柄身份接入——系统照样给 haptics、
//   引擎起得来、播放不报错，上面的判死碰不到它，游戏震动全发给了一只不会震的手柄。系统问不出来，只有两个来源：
//   玩家试震后答过的（answer：1 手柄震了、0 没震、-1 没答过）优先；没答过再看已知没有马达的型号。
static inline bool s2a_hp_known_no_motor(const char *name) { return name && strstr(name, "GameSir-X5 Lite") != NULL; }
static inline bool s2a_hp_use_phone(int answer, const char *name) { return answer >= 0 ? answer == 0 : s2a_hp_known_no_motor(name); }
// 震动分左右马达（11-16）：游戏给的是左右两侧 HD 震动（s2a_pad_vibration[2]：[0] 左、[1] 右）。
//   手柄的 GCDeviceHaptics 同时支持 LeftHandle / RightHandle 两个 locality（Xbox / DualSense / DualShock 等双转子马达）时，
//   左右各建一个引擎、各播各的；只有 Default 的（单马达 / 系统不报分侧）照旧两侧合成一路。返回 true = 分两路
static inline bool s2a_hp_split(bool has_left_handle, bool has_right_handle) { return has_left_handle && has_right_handle; }
// 左右两侧各用哪个 locality（#2697）：先认系统的 LeftHandle / RightHandle；没有就认 "JoyCon (L)" / "JoyCon (R)"——
//   一对第三方分体手柄（两只都报 057e:2009）系统合成一只时只报这两个名字，原先当「不分侧」两侧一起震。
//   names[n] 是手柄报的 locality 名，left_handle / right_handle 是系统常量的字符串值（纯 C 里不写死）。
//   out[0] / out[1] = 左 / 右在 names 里的下标，缺一侧两个都 -1（合成一路）
static inline void s2a_hp_pick_sides(const char *const names[], int n, const char *left_handle, const char *right_handle, int out[2]) {
    int hand[2] = {-1, -1}, joycon[2] = {-1, -1};
    for (int i = 0; i < n; i++) {
        const char *s = names[i]; if (!s) continue;
        if (left_handle && !strcmp(s, left_handle)) hand[0] = i;
        else if (right_handle && !strcmp(s, right_handle)) hand[1] = i;
        else if (!strcmp(s, "JoyCon (L)")) joycon[0] = i;
        else if (!strcmp(s, "JoyCon (R)")) joycon[1] = i;
    }
    if (hand[0] >= 0 && hand[1] >= 0) { out[0] = hand[0]; out[1] = hand[1]; }
    else if (joycon[0] >= 0 && joycon[1] >= 0) { out[0] = joycon[0]; out[1] = joycon[1]; }
    else out[0] = out[1] = -1;
}
#ifdef __OBJC__
// 上面的 Objective-C 包装（Mac 前端 / iOS 两处共用）：side[0] / side[1] 填左 / 右 locality，返回是否分两路
static inline bool s2a_hp_sides(NSSet<GCHapticsLocality> *loc, GCHapticsLocality __strong side[2]) {
    NSArray<GCHapticsLocality> *all = loc.allObjects; const char *names[16]; int n = 0;
    for (GCHapticsLocality l in all) { if (n == 16) break; names[n++] = l.UTF8String; }
    int out[2]; s2a_hp_pick_sides(names, n, GCHapticsLocalityLeftHandle.UTF8String, GCHapticsLocalityRightHandle.UTF8String, out);
    side[0] = out[0] >= 0 ? all[out[0]] : GCHapticsLocalityDefault;
    side[1] = out[1] >= 0 ? all[out[1]] : GCHapticsLocalityDefault;
    return s2a_hp_split(out[0] >= 0, out[1] >= 0);
}
#endif
// n 侧（1 = 单侧，2 = 左右合成）的低 / 高频振幅与频率 → 一路的强度与锐度（合成算法与之前三处一致：强度取最大振幅，
//   频率按振幅加权平均后映射到锐度 0–1，160 Hz 处 0.3，每高 160 Hz 加 0.5）。强度是原始振幅，手感曲线与档位倍率由调用方再乘
static inline void s2a_hp_mix(int n, const float lo_amp[], const float hi_amp[], const float lo_hz[], const float hi_hz[], float *amplitude, float *sharpness) {
    float amp = 0, weighted = 0, weights = 0;
    for (int i = 0; i < n; i++) {
        float lo = isfinite(lo_amp[i]) ? fminf(1, fmaxf(0, lo_amp[i])) : 0, hi = isfinite(hi_amp[i]) ? fminf(1, fmaxf(0, hi_amp[i])) : 0;
        float lh = isfinite(lo_hz[i]) ? fminf(1250, fmaxf(0, lo_hz[i])) : 0, hh = isfinite(hi_hz[i]) ? fminf(1250, fmaxf(0, hi_hz[i])) : 0;
        amp = fmaxf(amp, fmaxf(lo, hi)); weighted += lo * lh + hi * hh; weights += lo + hi;
    }
    float hz = weights > 0 ? weighted / weights : 160, sh = (hz - 160) / 160 * 0.5f + 0.3f;
    *amplitude = amp; *sharpness = isfinite(sh) ? fminf(1, fmaxf(0, sh)) : 0.3f;
}

#endif
