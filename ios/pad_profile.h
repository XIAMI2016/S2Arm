// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 只有通用物理描述（physicalInputProfile）、没有扩展手柄描述的系统手柄（#2244）：
//   系统把单只一代 Joy-Con 报成 productCategory「Nintendo Switch Joy-Con (L)」/「(R)」、只有 micro 档（D-9A2V 0007）；
//   iOS 里配成一对的报「Joy-Con (L/R)」、带扩展档，照旧走 sample_extended。原先 ios/controller.m 只收扩展档，单只整只进不了槽位。
// 这里按标准键名读，位序与 sample_extended 同一套（东 南 北 西、左右摇杆按下、L R ZL ZR、+ −、← ↑ → ↓，Home 放扩展位 16）。
//   单只横握视角由系统给：照通用手柄读（同 Mac front_mac.m sample_profile_state，单只一代 Joy-Con 在 Mac 上走原始 HID 才另做横握换算）。
//   单只只有一根摇杆：描述里没有左右摇杆、只有方向键（micro 档的 dpad 就是那根摇杆）时把它当左摇杆；只有右摇杆时也放到左摇杆（横握当一只小手柄，摇杆管移动）
// ios/controller.m 与单测 runtime/tests/t_pad_profile.m 共用；只依赖 Foundation / GameController 与 runtime/src/pad.c 的纯函数
#ifndef S2A_IOS_PAD_PROFILE_H
#define S2A_IOS_PAD_PROFILE_H
#import <GameController/GameController.h>
#include "s2a_pad.h"

// 单只一代 Joy-Con：左只 8、右只 16（Ryujinx ControllerType JoyconLeft / JoyconRight 的位），别的 0。带扩展档的（一对、Pro）不算
static inline int s2a_pad_single_joycon(NSString *category, BOOL extended) {
    if (extended || !category) return 0;
    if ([category hasPrefix:@"Nintendo Switch Joy-Con (L)"]) return 1 << 3;
    if ([category hasPrefix:@"Nintendo Switch Joy-Con (R)"]) return 1 << 4;
    return 0;
}
// 每一格的实体样式（服务层 InputPump 多手柄按它配格，s2a_vpad_slot_style；同 Mac front_mac.m 的口径）：单只左 8 / 右 16（同上），
//   iOS 里合起来的一代双 Joy-Con（productCategory「Nintendo Switch Joy-Con (L/R)」、带扩展档）报一对 4（Ryujinx JoyconPair），别的 0。
//   #2244 D-GKAP：原先合起来的一对报 0，服务层不重配，这一格停在拆开时的单只右只，宿主照单只横握换键，整只按什么都对不上
static inline int s2a_pad_slot_phys(NSString *category, BOOL extended) {
    if (!extended) return s2a_pad_single_joycon(category, NO);
    return category && [category hasPrefix:@"Nintendo Switch Joy-Con (L/R)"] ? 1 << 2 : 0;
}

// 游戏收下单只样式的那一格（服务层 InputPump 经 s2a_vpad_set_slot_style 告诉宿主：JoyconLeft 8 / JoyconRight 16，同 s2a_pad_single_joycon 的值）：
//   真机上 HID 报这只的物理键、游戏按 NpadJoyHoldType 自己转；系统给的是横握视角（上面 s2a_pad_profile_sample 的结果），这里换回物理键位。
//   换法 = 服务层 InputPump.RotateSideways（横握视角 → 物理）与 runtime/ns2pro/NS2JoyCon.c ns2_joycon_sideways（物理 → 横握）的逆，三处同一张表：
//   左只：A → ↓、B → ←、X → →、Y → ↑；摇杆按下照旧；L / R（横握的 SL / SR）→ SL 24 / SR 25（左只那一对）；+（横握的开始键 = 物理 −）→ −；摇杆 (x, y) → 物理左摇杆 (y, −x)
//   右只：A → X、B → A、X → Y、Y → B；左摇杆按下 → 右摇杆按下；L / R → SL 26 / SR 27（右只那一对）；+ 照旧；摇杆 (x, y) → 物理右摇杆 (−y, x)
//   Home 扩展位 16 照旧（宿主菜单用）；style 不是 8 / 16 不动（游戏不收单只样式、退回 Pro 时照横握视角给，同改前）
static inline void s2a_pad_single_physical(int style, uint32_t *buttons, int32_t axes[4]) {
    if (style != 1 << 3 && style != 1 << 4) return;
    const uint32_t in = *buttons; uint32_t out = in & 1u << 16;
#define S2A_SP(n) ((in >> (n)) & 1u)
    const int32_t x = axes[0], y = axes[1];
    if (style == 1 << 3) {
        out |= S2A_SP(0) << 15 | S2A_SP(1) << 12 | S2A_SP(2) << 14 | S2A_SP(3) << 13 | S2A_SP(4) << 4 | S2A_SP(6) << 24 | S2A_SP(7) << 25 | S2A_SP(10) << 11;
        axes[0] = y; axes[1] = -x; axes[2] = 0; axes[3] = 0;
    } else {
        out |= S2A_SP(0) << 2 | S2A_SP(1) << 0 | S2A_SP(2) << 3 | S2A_SP(3) << 1 | S2A_SP(4) << 5 | S2A_SP(6) << 26 | S2A_SP(7) << 27 | S2A_SP(10) << 10;
        axes[0] = 0; axes[1] = 0; axes[2] = -y; axes[3] = x;
    }
#undef S2A_SP
    *buttons = out;
}

static inline void s2a_pad_profile_sample(GCPhysicalInputProfile *p, NSString *category, uint32_t *out_buttons, int32_t axes[4]) {
    GCControllerButtonInput *face[4] = {p.buttons[GCInputButtonA], p.buttons[GCInputButtonB], p.buttons[GCInputButtonX], p.buttons[GCInputButtonY]};
    int order[4]; s2a_pad_abxy_order(s2a_pad_kind(category.UTF8String, 0, 0), s2a_pad_layout(), order);
    GCControllerDirectionPad *ls = p.dpads[GCInputLeftThumbstick], *rs = p.dpads[GCInputRightThumbstick], *dpad = p.dpads[GCInputDirectionPad];
    if (!ls && !rs) { ls = dpad; dpad = nil; }   // micro 档：方向键就是那根摇杆
    else if (!ls) { ls = rs; rs = nil; }
    GCControllerButtonInput *keys[16] = {face[order[0]], face[order[1]], face[order[2]], face[order[3]],
        p.buttons[GCInputLeftThumbstickButton], p.buttons[GCInputRightThumbstickButton], p.buttons[GCInputLeftShoulder], p.buttons[GCInputRightShoulder],
        p.buttons[GCInputLeftTrigger], p.buttons[GCInputRightTrigger], p.buttons[GCInputButtonMenu], p.buttons[GCInputButtonOptions],
        dpad.left, dpad.up, dpad.right, dpad.down};
    uint32_t buttons = 0;
    for (int i = 0; i < 16; i++) if (keys[i].isPressed) buttons |= 1u << i;
    if (p.buttons[GCInputButtonHome].isPressed) buttons |= 1u << 16;
    for (int i = 0; i < 4; i++) axes[i] = 0;
    if (ls) s2a_pad_stick(ls.xAxis.value, ls.yAxis.value, axes);
    if (rs) s2a_pad_stick(rs.xAxis.value, rs.yAxis.value, axes + 2);
    *out_buttons = buttons;
}

// 首连诊断：描述里全部键名 / 方向键名 / 轴名（单只没有实物核过，靠这一行核真实键名）
static inline NSString *s2a_pad_profile_names(GCPhysicalInputProfile *p) {
    NSArray *b = [p.buttons.allKeys sortedArrayUsingSelector:@selector(compare:)], *d = [p.dpads.allKeys sortedArrayUsingSelector:@selector(compare:)],
            *a = [p.axes.allKeys sortedArrayUsingSelector:@selector(compare:)];
    return [NSString stringWithFormat:@"键 [%@]；方向 [%@]；轴 [%@]", [b componentsJoinedByString:@", "], [d componentsJoinedByString:@", "], [a componentsJoinedByString:@", "]];
}
#endif
