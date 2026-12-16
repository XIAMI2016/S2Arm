// 管线预热进度的公开接口（宿主 / 平台壳读）：结构、阶段与原因枚举、s2a_warm_progress。两端同一份：
//   iOS 由 nvn_mtl.m 实现，安卓由 android/native/nvn/nvn_warm.c 实现；图形内部的预热细节（种子下标、速率窗口等）在 nvn_warm.h。
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int phase;       // WARM_*：没有清单 / 加载页（首帧在等）/ 后台继续 / 全部完成
    int why;         // 转后台的原因 WARM_WHY_*（phase 为后台或完成时有意义）
    long total;      // 本款预热清单的行数（管线 / 着色器）
    long done;       // 已完成的行数
    double rate;     // 本机实测速率：最近 WARM_RATE_WIN_NS 内每秒完成几行（窗口内样本不足时按已有样本算，没有样本 0）
    double elapsed;  // 预热开始以来的秒数
    long pending_first;  // 首遇在编（#502 局内菜单「+ 首遇 n」）：清单之外、已派到后台还没编完的支数——首遇管线、归约 / 顶点补齐 / 高级混合变体、云端种子按需建；与 phase 无关，没有清单时也照填
} s2a_warm_state;
enum { WARM_NONE, WARM_FRONT, WARM_BG, WARM_DONE };
// NOMARK（12-12）：清单里一条首帧标记都没有，首帧前不知道开局要哪几条：不等，整张清单转后台（标记机制关着 DM_PSO_MARK_FRAMES=0 时照旧等）
enum { WARM_WHY_NONE, WARM_WHY_PLAYER, WARM_WHY_STALL, WARM_WHY_LIMIT, WARM_WHY_CONFIG, WARM_WHY_TAIL, WARM_WHY_LATER, WARM_WHY_FRONT, WARM_WHY_MARK, WARM_WHY_NOMARK };   // MARK（12-10）：上一局首帧用到的行（pso_front.tsv）都领走了，其余转后台（nvn_mtl.m warm_front_apply）   // FRONT（11-28）：加载页前端放行（原因在它自己的「加载页：不再等预热（…）」行：首装开局那一段到点 / 长时间没进展等），原先一律记成 PLAYER   // LATER（11-27）：之后的启动、前端说本包已完整预热过，首帧前不等（nvn_mtl.m warm_prepare）；TAIL（11-06）：清单都已领走、只剩在编的几条，不再挡首帧（nvn_mtl.m warm_prepare）；CONFIG：DM_PSO_PREPARE=0（11-05 起缺省开、上限 15 s；11-02–11-05 曾缺省不开）一开始就在后台

int s2a_warm_progress(s2a_warm_state *out);   // 1 = 填好；out 为空返回 0

#ifdef __cplusplus
}
#endif
