// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 手机出包的段结论行与降级提示（ios/onphone_verdict.m）：每段结束都经这里出一行结论进 pack.log / host.log，判断只在这一处。
//   纯 Foundation，不碰界面与编排状态：Mac 单测 tests/onphone_loud_test.py 直接编它、经 ctypes 核。
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// 段结论行。stage = 段名（ST[].key / Python 段名）；json = 该段交回的结论（UTF-8 JSON）：
//   {"items": [[名, 数] 或 [名, 数, 总数], …], "flags": [文字, …], "zero_why": 文字}
//   items[0] 是主要产物：它的数为 0 → 「【黄】段 <段> 零产出：<名> <数>[/<总数>]——<zero_why>」（zero_why 空写「段没交代为什么是 0」）；
//   否则 → 「【结论】段 <段>：<名> <数>[/<总数>]、…、<flags>…」。json 读不出 / 没有 items → 「【黄】段 <段> 没交结论（结果里没有 verdict）」。
//   返回写出的字节数（不含 NUL，按 cap 截断）。
int s2a_opp_verdict(const char *stage, const char *json, char *out, size_t cap);

// 完成页降级黄条：fmt = 字符串表 onphonePack.note.noPrecompile（一处 %s）；reason = 降级原因（具名、取自报错原文首行）。
//   reason 空 / NULL → out 置空、返回 0（正常出库不显示）；否则返回写出的字节数。
int s2a_opp_degrade_note(const char *fmt, const char *reason, char *out, size_t cap);

// 段 7 段内进度：进度文件一行的计数器名 + 已完成 / 总数 → 段内比例（按各计数器的实测时间占比拼成一条随时间走的）；不是段 7 出库的计数器 → -1。
//   keys 非空且这一行是「翻译与收尾」计数器：*keys = 它的总数（本单着色器数，段 7 先验用）
double s2a_opp_s7_frac(const char *phase, long done, long total, long *keys);

// 预计还要多少秒：n 段，prior[i] = 第 i 段先验秒数，done[i] = 已完成 / 跳过；cur = 当前段、frac 段内比例、cur_elapsed 本段已跑秒数。
//   当前段段内比例 ≥ 2% 且已跑 ≥ 20 秒：按实时速度推（已跑 × (1 − 比例) / 比例），*rated = 1；否则先验减已跑（至少留先验一成），*rated = 0。
//   后面没开始的段加先验。总进度 = 已用 / (已用 + 本值)：按时间算，不按固定权重
double s2a_opp_eta(int n, const double *prior, const int *done, int cur, double frac, double cur_elapsed, int *rated);

// 验收用测试开关 S2A_ONPHONE_ACTION（tests/真机契约.md；只有 devicectl 起 App 能带环境变量，玩家点开不会有）：解析成出包页上的一个按钮动作。
//   open = 游戏库「在这台 iPhone 上出包」；pack:<Documents 下相对路径> = 选好这个原件开始出包；keys:<相对路径> = 选好这份密钥；
//   resume = 出包页「继续 / 重试」；discard = 出包页「放弃 / 取消」并确认。pack / keys 把 docs/<相对路径> 写进 path。
//   v 空 / NULL → S2A_OPA_NONE；动作不认得、路径空 / 绝对 / 含 .. 段、path 放不下 → S2A_OPA_BAD（不猜，照原文报）。
enum { S2A_OPA_BAD = -1, S2A_OPA_NONE = 0, S2A_OPA_OPEN, S2A_OPA_PACK, S2A_OPA_KEYS, S2A_OPA_RESUME, S2A_OPA_DISCARD };
int s2a_opp_test_action(const char *v, const char *docs, char *path, size_t cap);
// 手机出包要不要关自动锁屏（12-11：出包在跑、App 在前台就不锁屏，不管出包页开没开——锁屏就等于暂停出包）：
//   state 是 onphone_pack.h 的 S2A_OPP_*；在跑 / 正在暂停（还没走到检查点）→ 1，其余（停着、出完、失败、取消、没活）→ 0
int s2a_opp_keep_awake(int state);
// 段 7 还要多少秒：phase 进度文件分步名，frac 分步完成比，rate 本分步近 300 秒每秒完成比（≤ 0 = 没测出），keys 着色器数，phase_elapsed 本分步已用秒；认不出 → −1
double s2a_opp_s7_rem(const char *phase, double frac, double rate, long keys, double phase_elapsed);
// 出包还要多少秒（总进度 = 已用 /（已用 + 它），只增不减；出包页「预计还要」也是它）。stage 当前段，running 它在不在跑，frac / stage_el 它的段内比例与已跑秒，
//   s7 段 7 的下标，s7_rem 段 7 按分步速度估的剩余（< 0 = 还没测出）。规则：
//   · 当前段没在跑：没做完就从它算起、按先验（续跑刚开始、段还没标在跑时也一样；12-11 真机：原先从下一段算起漏了段 7，1280 /（1280 + 26）= 98% 被锁死）
//   · 段 7 在跑：分步速度测出来用 s7_rem（*rated = 1），没测出来按先验 ×（1 − frac）——不按段内比例外推（续跑时已编批次命中缓存、几秒冲到一半，外推剩余近 0）
//   · 其余段在跑：s2a_opp_eta（有速度按速度、没速度按先验）
double s2a_opp_total_eta(int n, const double *prior, const int *done, int stage, int running, double frac, double stage_el, int s7, double s7_rem, int *rated);

// 出包终态文件 <工作目录>/pack.state（12-10）：脚本判「这一单出完没有、成没成」只认这个，不 grep 给人看的日志文案（文案一改就失效）。
//   一行 JSON：{"run_id":"<本单号>","state":"running|ok|fail|cancelled","gid":"<游戏号>","stage":<段序号，从 1 起>}。
//   run_id 每次「开始出包」新给一个、续跑沿用（存进续跑标记 job.json）；脚本起单前记下旧 run_id，只认 run_id 换了的终态，手机上留着的上一单不会误判。
//   state 取值以外 → 返回 -1、out 置空；成功返回写入字节数
int s2a_opp_state_json(const char *run_id, const char *state, const char *gid, int stage, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
