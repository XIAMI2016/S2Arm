// 手机机身传感器 → NS2 原始坐标（phone_motion.m 用；纯函数，Mac 单测 t_phone_axes）。
// 机身坐标（CoreMotion）：x 竖屏右、y 竖屏上、z 出屏；加速度为重力方向（静止平放屏幕朝上 z = −1 g），角速度 rad/s。
// NS2 原始坐标（= Ryujinx 坐标）以手柄正面为基：x 右、y 前（上沿）、z 正面法线，加速度报支撑反力——真报文静止放平读 (−0.02, 0.14, 1.01) g
//   （runtime/ns2pro/tests/test_captured_reports.c report05）。掌机的正面就是屏幕，所以 raw =（屏幕右、屏幕上、出屏）：
//   横屏右（顶端朝左）：右 = −y、上 = x；横屏左（顶端朝右）：右 = y、上 = −x；出屏 = z。真旋转，加速度与角速度同一变换；输出单位 g、度/秒
#include "phone_axes.h"
#include <math.h>
#include <stdlib.h>
// 一般形式：屏幕右 / 上在机身 x、y 里的方向由调用方给（iPhone Duo 内屏原生面板是横的，界面横屏时屏幕右就是机身 x，不能再按竖屏面板转 90°：#804）
void s2a_phone_axes_basis(const int right[2], const int up[2], const double acc_dev[3], const double gyr_dev[3], float acc_raw[3], float gyr_raw[3]) {
    const double deg = 57.29577951308232;
    double ax = right[0] * acc_dev[0] + right[1] * acc_dev[1], ay = up[0] * acc_dev[0] + up[1] * acc_dev[1], az = acc_dev[2];
    double rx = right[0] * gyr_dev[0] + right[1] * gyr_dev[1], ry = up[0] * gyr_dev[0] + up[1] * gyr_dev[1], rz = gyr_dev[2];
    acc_raw[0] = (float)-ax; acc_raw[1] = (float)-ay; acc_raw[2] = (float)-az;   // 重力方向 → 支撑反力
    gyr_raw[0] = (float)(rx * deg); gyr_raw[1] = (float)(ry * deg); gyr_raw[2] = (float)(rz * deg);
}
// 只给 iPhone（界面类型 phone）的近方形竖向面板补：折叠屏内屏（Duo 2007x2853）。iPad 的原生面板也近方形（iPad mini 1512x2316，高÷宽 1.53），
//   但 UIKit 算出的屏幕右 / 上本来就对，再转 90° 就错（#1360：0.4.2 起 iPad mini 拉弓准星沿斜线走）
void s2a_phone_panel_fix(int panel_w, int panel_h, int is_phone, int right[2], int up[2]) {
    if (!is_phone || panel_w <= 0 || panel_h <= panel_w || (double)panel_h / panel_w >= 1.6) return;
    int r0 = right[0], r1 = right[1], u0 = up[0], u1 = up[1];
    right[0] = r1; right[1] = -r0; up[0] = u1; up[1] = -u0;   // 顺时针 90°：(x, y) → (y, −x)
}
void s2a_phone_axes(int landscape_right, const double acc_dev[3], const double gyr_dev[3], float acc_raw[3], float gyr_raw[3]) {
    static const int rr[2] = {0, -1}, ru[2] = {1, 0}, lr[2] = {0, 1}, lu[2] = {-1, 0};
    s2a_phone_axes_basis(landscape_right ? rr : lr, landscape_right ? ru : lu, acc_dev, gyr_dev, acc_raw, gyr_raw);
}

// 测试注入角速度（S2A_TEST_GYRO，只给跑局台用）：跑局台上手机平放不动，验不了「转手机当体感指针」，用一段匀速转动代替真陀螺仪读数。
//   格式「<周期秒>;<起秒>,<止秒>,<wx>,<wy>,<wz>;…」：机身坐标 rad/s（同 CoreMotion rotationRate），时刻 t 按周期取余后落在哪一段就给那一段的角速度，
//   不在任何一段里给 0（静止）。周期 ≤ 0 或格式不对整串作废，返回 0（调用方照旧读真陀螺仪）；最多 16 段
int s2a_test_gyro_at(const char *spec, double t, double out[3]) {
    if (!spec || !*spec) return 0;
    char *end; double period = strtod(spec, &end);
    if (end == spec || !(period > 0)) return 0;
    double w[3] = {0, 0, 0}, ph = fmod(t < 0 ? 0 : t, period); int n = 0;
    for (const char *p = end; *p;) {
        if (*p != ';' || n >= 16) return 0;
        p++; double v[5];
        for (int i = 0; i < 5; i++) {
            v[i] = strtod(p, &end); if (end == p) return 0;
            p = end; if (i < 4) { if (*p != ',') return 0; p++; }
        }
        if (v[1] < v[0]) return 0;
        if (ph >= v[0] && ph < v[1]) { w[0] = v[2]; w[1] = v[3]; w[2] = v[4]; }
        n++;
    }
    if (!n) return 0;
    out[0] = w[0]; out[1] = w[1]; out[2] = w[2];
    return 1;
}
