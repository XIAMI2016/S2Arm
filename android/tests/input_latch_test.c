// 短按锁存：按下与松开落在两次 HID 读之间（adb input tap / 玩家快点）时，游戏仍读到一次按下。
#include "input.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "input latch: %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
enum { A = 1u << 0, B = 1u << 1 };

int main(void) {
    const int32_t zero[4] = {0};
    int32_t s[4];
    // 读之间按下又松开：下一次读到 A，再下一次没有
    s2a_android_input_set(A, zero); s2a_android_input_set(0, zero);
    CHECK(s2a_vpad_read(s) == A);
    CHECK(s2a_vpad_read(s) == 0);
    // 按住：每次都读到；松开后不残留
    s2a_android_input_set(A, zero);
    CHECK(s2a_vpad_read(s) == A);
    CHECK(s2a_vpad_read(s) == A);
    s2a_android_input_set(0, zero);
    CHECK(s2a_vpad_read(s) == 0);
    // 失焦 / 换局：排队的短按一起清
    s2a_android_input_set(A, zero); s2a_android_input_set(0, zero); s2a_android_input_reset();
    CHECK(s2a_vpad_read(s) == 0);
    // 两键按着、先松 A：这次读到 A|B，下次只剩 B
    s2a_android_input_set(A | B, zero); s2a_android_input_set(B, zero);
    CHECK(s2a_vpad_read(s) == (A | B));
    CHECK(s2a_vpad_read(s) == B);
    s2a_android_input_reset();
    // 本地多手柄：只有一只时不报位图（走单手柄原路径）；第二只接上后各读各的，拔掉清空、位图仍报
    const int32_t left[4] = {-20000, 0, 0, 0}, right[4] = {30000, 0, 0, 5};
    CHECK(s2a_android_input_player_mask() == -1 && s2a_android_input_pad_count() == 1);
    s2a_android_input_set_pad(1, B, right);                       // 没接上的槽不收
    CHECK(s2a_android_input_read_pad(1, s) == 0 && s[0] == 0);
    s2a_android_input_connected(1u << 1);
    s2a_android_input_set(A, left); s2a_android_input_set_pad(1, B, right); s2a_android_input_set_pad(1, 0, right);
    CHECK(s2a_android_input_player_mask() == 3 && s2a_android_input_pad_count() == 2);
    CHECK(s2a_vpad_read(s) == A && s[0] == -20000);                 // 一号不混进二号的键和摇杆
    CHECK(s2a_android_input_read_pad(1, s) == B && s[0] == 30000);  // 二号短按也锁存一次
    CHECK(s2a_android_input_read_pad(1, s) == 0);
    s2a_android_input_set_cap(1);                                   // 单人游戏：二号并回一号，不再算玩家
    s2a_android_input_set_pad(1, B, right);
    CHECK(s2a_android_input_player_mask() == 1 && s2a_android_input_pad_count() == 1);
    CHECK(s2a_vpad_read(s) == (A | B) && s[0] == 30000 && s[3] == 5);
    s2a_android_input_set_cap(0);
    s2a_android_input_connected(1u << 3);                           // 二号拔掉、四号接上：中间空槽
    CHECK(s2a_android_input_player_mask() == 9 && s2a_android_input_pad_count() == 4);
    CHECK(s2a_android_input_read_pad(1, s) == 0 && s[0] == 0);
    s2a_android_input_connected(0);
    CHECK(s2a_android_input_player_mask() == 1 && s2a_android_input_pad_count() == 1);
    CHECK(s2a_android_input_read_pad(0, s) == 0 && s2a_android_input_read_pad(8, s) == 0);
    puts("android input latch ok");
    return 0;
}
