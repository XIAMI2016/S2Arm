// 出图补帧的逐帧判定（nvn_present_fi.inc 用，单测 graphics/nvn/tests/t_nvn_fi_rule.c）。
// 只给游戏自己按 30 帧档（交换间隔 2）或更低档推进、并且这一帧跑满了自己节拍的帧补到显示刷新率；游戏声明 60 帧档（交换间隔 1）的一律不补：
//   60 帧档实际跑不满（掉到 30–40）时补出来是更顺滑的慢动作，游戏节拍是错的。档位只看游戏声明的节拍（交换间隔折成的出图周期），不看实测帧率；
//   「跑满」看这一帧与上一帧游戏交帧的间隔是否在声明周期的 1.25 倍以内，跑不满的那一帧原图直接上屏、不补
// declared_period：游戏声明的出图节拍（秒，hle_nvn.c present_period：交换间隔 × 刷新周期）；gap：这一帧与上一帧游戏交帧的间隔（秒，第一帧给 0）
#pragma once
static inline int dm_fi_tier(double declared_period) { return declared_period >= 1.0 / 45; }   // 60 帧档（16.7 ms）及以上不补；30 帧档 33.3 ms、20 帧档 50 ms 补
static inline int dm_fi_should_interp(double declared_period, double gap) {
    if (!dm_fi_tier(declared_period)) return 0;
    return gap > 0 && gap <= declared_period * 1.25;
}
// GPU 预算（12-06 #2622 D-2ANW）：插值和游戏画面共用一块 GPU，一帧里「游戏画面 GPU + 一次插值 GPU」要装得进声明周期，否则补帧本身把游戏拖到跑不满
//   （iPad Air M4 30 帧档：游戏 27 ms + 插值 8.3 ms ≈ 35.3 ms > 33.3 ms，帧时 p50 35.2–36.0 ms、25–28 帧，游戏按帧推进 = 慢动作；间隔在 1.25 倍内，上面的跑满规则照补）。
//   超过周期的 FI_BUDGET_HI 就不补（也不为维持历史白编插值），回到 FI_BUDGET_LO 以下才恢复（迟滞：恢复后合计会再加上插值那一份，不来回跳）。
//   was_ok：上一帧是否在预算内；game_s / fi_s：游戏画面每帧 GPU / 每次插值 GPU 的近期均值（秒），任一还没有读数（≤ 0）就照补
#define FI_BUDGET_HI 0.95
#define FI_BUDGET_LO 0.85
static inline int dm_fi_budget_ok(int was_ok, double declared_period, double game_s, double fi_s) {
    if (declared_period <= 0 || game_s <= 0 || fi_s <= 0) return 1;
    return game_s + fi_s <= declared_period * (was_ok ? FI_BUDGET_HI : FI_BUDGET_LO);
}

// 停补期间退避试恢复（12-12 #3041 D-NA43：预算闸用的插值耗时是近期均值，只在真补时更新；开局加载那下 GPU 争用把它抬到 24.8 ms 停补后，
//   再没有新样本，均值冻在 24.8，恢复要游戏画面低于约 3.5 ms，整局九成以上时间锁在停补，实际插值稳态只有约 8 ms）。
//   停补满 retry_at 就「试恢复」：真补、真上屏 FI_TRIAL_FRAMES 帧，调用方在试恢复开头（*trial_start）把插值耗时均值清掉、用这几帧的新样本重算；
//   试满按恢复线（FI_BUDGET_LO）重判：够余量就恢复、退避归位；不够就再停，下次间隔加倍（FI_RETRY_FIRST 起、FI_RETRY_MAX 封顶），稳态超预算也不来回抖。
//   now：秒（单调钟）；game_s / fi_s 同 dm_fi_budget_ok。返回 1 = 这一帧可以补（含试恢复帧）
#define FI_RETRY_FIRST 2.0
#define FI_RETRY_MAX 16.0
#define FI_TRIAL_FRAMES 6
typedef struct { int over, trial_left; double retry_at, backoff, resumed_at; unsigned trials; } dm_fi_gate;
static inline int dm_fi_gate_step(dm_fi_gate *g, double now, double declared_period, double game_s, double fi_s, int *trial_start) {
    *trial_start = 0;
    if (g->backoff <= 0) g->backoff = FI_RETRY_FIRST;
    if (g->trial_left > 0) {
        if (--g->trial_left > 0) return 1;
        if (dm_fi_budget_ok(0, declared_period, game_s, fi_s)) { g->over = 0; g->resumed_at = now; return 1; }   // 恢复：退避先不归位，稳住 FI_RETRY_MAX 秒才算真恢复（见下）
        g->backoff = g->backoff * 2 > FI_RETRY_MAX ? FI_RETRY_MAX : g->backoff * 2; g->retry_at = now + g->backoff; return 0;
    }
    int ok = dm_fi_budget_ok(!g->over, declared_period, game_s, fi_s);
    if (!g->over) {
        if (ok) return 1;
        // 恢复后不到 FI_RETRY_MAX 秒又超：负载贴着预算线（试恢复用的轻负载样本过了、负载一上来又超），退避直接到封顶，之后每 FI_RETRY_MAX 秒最多一来一回；
        //   稳住过 FI_RETRY_MAX 秒（或从没恢复过）才从 FI_RETRY_FIRST 重新起（12-12 真机：恢复即归位 2 s，230 秒切 63 次）
        g->backoff = g->resumed_at > 0 && now - g->resumed_at < FI_RETRY_MAX ? FI_RETRY_MAX : FI_RETRY_FIRST;
        g->over = 1; g->retry_at = now + g->backoff; return 0;
    }
    if (ok) { g->over = 0; g->resumed_at = now; return 1; }
    if (now >= g->retry_at) { g->trial_left = FI_TRIAL_FRAMES; g->trials++; *trial_start = 1; return 1; }
    return 0;
}
