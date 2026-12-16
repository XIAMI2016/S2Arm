// 开局前提示页「只认第一次点」（ios/ask_pick.h s2a_ask_pick）：点了「返回」后再点「仍然试试」无效，反过来也一样；期望按规则手写
#include <stdio.h>
#include "../../ios/ask_pick.h"
static int bad;
#define CHECK(c, ...) do { if (c) printf("✓ " __VA_ARGS__); else { printf("✗ " __VA_ARGS__); bad++; } printf("\n"); } while (0)
int main(void) {
    { int p = 0; int a = s2a_ask_pick(&p, S2A_ASK_BACK), b = s2a_ask_pick(&p, S2A_ASK_GO);
      CHECK(a == 1 && b == 0 && p == S2A_ASK_BACK, "① 先点返回（%d，期望 1）、再点仍然试试（%d，期望 0 = 无效），记下的是返回（%d，期望 2）", a, b, p); }
    { int p = 0; int a = s2a_ask_pick(&p, S2A_ASK_GO), b = s2a_ask_pick(&p, S2A_ASK_BACK);
      CHECK(a == 1 && b == 0 && p == S2A_ASK_GO, "② 先点仍然试试（%d）、再点返回（%d，期望 0），记下的是仍然试试（%d，期望 1）", a, b, p); }
    { int p = 0; int a = s2a_ask_pick(&p, S2A_ASK_GO), b = s2a_ask_pick(&p, S2A_ASK_GO);
      CHECK(a == 1 && b == 0, "③ 仍然试试连点两次：第二次无效（%d %d，期望 1 0）——宿主线程只放一次", a, b); }
    { int p = 0; int a = s2a_ask_pick(&p, S2A_ASK_BACK), b = s2a_ask_pick(&p, S2A_ASK_BACK);
      CHECK(a == 1 && b == 0, "④ 返回连点两次：第二次无效（%d %d，期望 1 0）——收局只发起一次", a, b); }
    CHECK(s2a_ask_pick(NULL, S2A_ASK_GO) == 0, "⑤ 没有状态（NULL）：不算数");
    printf("%s t_ask_pick：%d 项不符\n", bad ? "✗" : "✓", bad);
    return bad != 0;
}
