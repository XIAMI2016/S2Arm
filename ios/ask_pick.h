// 开局前提示页两颗按钮（「仍然试试 / 返回」，ios/app.m ask_continue）共用的「只认第一次点」：
//   *picked 0 = 还没选；这次算数 → 记下 who（1 = 仍然试试、2 = 返回）、回 1；已经选过 → 原样不动、回 0（这次点击忽略）。
//   防的是点了「返回」（已发起收局）之后「仍然试试」再被点到：那会放宿主线程接着装模块、与收局并跑。两颗按钮的回调都在主线程，不用原子。
//   纯函数，runtime/tests/t_ask_pick.c 测
#pragma once
enum { S2A_ASK_GO = 1, S2A_ASK_BACK = 2 };
static inline int s2a_ask_pick(int *picked, int who) {
    if (!picked || *picked) return 0;
    *picked = who;
    return 1;
}
