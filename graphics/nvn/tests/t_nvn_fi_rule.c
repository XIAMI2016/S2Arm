// 出图补帧逐帧判定（graphics/nvn/gfx/nvn/nvn_fi_rule.h）。期望按规则手写（维护者 11-13：只给按 30 帧档或更低档推进、并且跑满的帧补；60 帧档一律不补）：
#include <stdio.h>
#include "../gfx/nvn/nvn_fi_rule.h"
int main(void) {
    static const struct { const char *name; double period, gap; int want; } c[] = {
        {"30 帧档跑满（间隔 33.3 ms）→ 补", 1.0 / 30, 1.0 / 30, 1},
        {"30 帧档略有抖动（36 ms，在 1.25 倍内）→ 补", 1.0 / 30, 0.036, 1},
        {"30 帧档跑不满（50 ms）→ 不补", 1.0 / 30, 0.050, 0},
        {"20 帧档跑满（50 ms）→ 补", 1.0 / 20, 0.050, 1},
        {"60 帧档跑不满（实际 33 ms，掉到 30 帧）→ 不补", 1.0 / 60, 1.0 / 30, 0},
        {"60 帧档跑不满（实际 25 ms，40 帧）→ 不补", 1.0 / 60, 0.025, 0},
        {"60 帧档跑满（16.7 ms）→ 不补", 1.0 / 60, 1.0 / 60, 0},
        {"第一帧（没有上一帧）→ 不补", 1.0 / 30, 0, 0},
    };
    int bad = 0, n = (int)(sizeof c / sizeof *c);
    for (int i = 0; i < n; i++) {
        int got = dm_fi_should_interp(c[i].period, c[i].gap);
        printf("%s %s：期望 %d → 真结果 %d\n", got == c[i].want ? "PASS" : "FAIL", c[i].name, c[i].want, got); bad += got != c[i].want;
    }
    // GPU 预算（dm_fi_budget_ok）：30 帧档周期 33.3 ms，出界线 0.95 × 33.3 = 31.67 ms，回界线 0.85 × 33.3 = 28.33 ms
    static const struct { const char *name; int was; double game, fi; int want; } b[] = {
        {"#2622 实测：游戏 27 + 插值 8.3 = 35.3 > 31.67 → 不补", 1, 0.027, 0.0083, 0},
        {"游戏 20 + 插值 8.3 = 28.3 ≤ 31.67 → 补", 1, 0.020, 0.0083, 1},
        {"在预算内、合计 31.5（贴近出界线）→ 补", 1, 0.0232, 0.0083, 1},
        {"已超预算、合计 30（在两线之间）→ 仍不补（迟滞）", 0, 0.0217, 0.0083, 0},
        {"已超预算、合计 28（低于回界线 28.33）→ 恢复", 0, 0.0197, 0.0083, 1},
        {"游戏还没有 GPU 读数 → 照补", 1, 0, 0.0083, 1},
        {"插值还没有 GPU 读数 → 照补", 0, 0.040, 0, 1},
    };
    int nb = (int)(sizeof b / sizeof *b);
    for (int i = 0; i < nb; i++) {
        int got = dm_fi_budget_ok(b[i].was, 1.0 / 30, b[i].game, b[i].fi);
        printf("%s %s：期望 %d → 真结果 %d\n", got == b[i].want ? "PASS" : "FAIL", b[i].name, b[i].want, got); bad += got != b[i].want;
    }
    n += nb;
    // 停补期间退避试恢复（dm_fi_gate_step，#3041 D-NA43）：30 帧档，每帧 1/30 s；插值耗时均值按真实实现的语义喂——停补期间没有新样本、冻在停补时的值，
    //   试恢复开头（trial_start）清掉、之后几帧用当时的真实值。期望按规则手算：
    //   ① 开局尖峰（游戏 26.9 + 插值 26，第 0–29 帧）后稳态游戏 18 + 插值 8 = 26 ≤ 28.33 → 停补在第 1 帧（第 0 帧均值还没读数照补），第 2 秒（第 60 帧）试恢复、试满 6 帧重判恢复，
    //      3 秒内恢复且之后一直补；负对照（只用 dm_fi_budget_ok、均值冻住）→ 永不恢复
    //   ② 稳态游戏 26.9 + 插值 20 = 46.9 > 28.33 → 一直停补，60 秒内试恢复次数 = 2,4,8,16,16,16… 间隔的次数（2+4+8+16+16 = 46 s 内 5 次，第 62 s 才第 6 次）→ 5 次，不来回抖
    {
        dm_fi_gate g = {0}; double ema = 0, P = 1.0 / 30; int resumed_at = -1, paused_after = 0, ever_paused = 0;
        for (int fr = 0; fr < 30 * 30; fr++) {
            double t = fr * P, real_game = fr < 30 ? 0.0269 : 0.018, real_fi = fr < 30 ? 0.026 : 0.008;
            int ts = 0, ok = dm_fi_gate_step(&g, t, P, real_game, ema, &ts);
            if (ts) ema = 0;
            if (ok) ema = ema > 0 ? ema * 0.9 + real_fi * 0.1 : real_fi;   // 这一帧补了：真实实现在补完回调里更新均值
            if (!ok) ever_paused = 1;
            if (ever_paused && !g.over && resumed_at < 0) resumed_at = fr;
            if (resumed_at >= 0 && !ok) paused_after++;
        }
        int okA = ever_paused && resumed_at >= 0 && resumed_at <= 90 && paused_after == 0;
        printf("%s 停补退避① 开局尖峰后稳态 8 ms：停补后第 %d 帧恢复（期望 ≤ 90 帧 = 3 秒），恢复后又停 %d 帧（期望 0）\n", okA ? "PASS" : "FAIL", resumed_at, paused_after); bad += !okA; n++;
        int neg_ever = 0, neg_resumed = 0, was_ok = 1; double nema = 0;   // 负对照：旧逻辑（dm_fi_budget_ok + 冻住的均值）
        for (int fr = 0; fr < 30 * 30; fr++) {
            double real_game = fr < 30 ? 0.0269 : 0.018, real_fi = fr < 30 ? 0.026 : 0.008;
            int ok = dm_fi_budget_ok(was_ok, P, real_game, nema); was_ok = ok;
            if (ok) nema = nema > 0 ? nema * 0.9 + real_fi * 0.1 : real_fi; else neg_ever = 1;
            if (neg_ever && ok) neg_resumed = 1;
        }
        int okN = neg_ever && !neg_resumed;
        printf("%s 停补退避负对照：旧逻辑尖峰后停补（%d）且 30 秒内永不恢复（恢复过 %d，期望 0）\n", okN ? "PASS" : "FAIL", neg_ever, neg_resumed); bad += !okN; n++;
    }
    {
        dm_fi_gate g = {0}; double ema = 0.020, P = 1.0 / 30; int interp_frames = 0, resumes = 0;
        for (int fr = 0; fr < 30 * 60; fr++) {
            int ts = 0, was = g.over, ok = dm_fi_gate_step(&g, fr * P, P, 0.0269, ema, &ts);
            if (ts) ema = 0;
            if (ok) { ema = ema > 0 ? ema * 0.9 + 0.020 * 0.1 : 0.020; interp_frames++; }
            if (was && !g.over) resumes++;
        }
        int okB = g.trials == 5 && resumes == 0 && interp_frames <= 1 + 5 * FI_TRIAL_FRAMES;
        printf("%s 停补退避② 稳态超预算（26.9 + 20）：60 秒试恢复 %u 次（期望 5）、恢复 %d 次（期望 0）、补帧 %d 帧（期望 ≤ %d）\n", okB ? "PASS" : "FAIL", g.trials, resumes, interp_frames, 1 + 5 * FI_TRIAL_FRAMES); bad += !okB; n++;
    }
    {   // ③ 负载贴着预算线（12-12 真机来回抖）：试恢复的头几帧轻（游戏 18 + 插值 5 = 23 ≤ 28.33 → 恢复），恢复 3 秒后负载回到 22 + 11 = 33 > 31.67 → 又停。
        //   期望：恢复后 16 秒内又停 → 退避直接到 16 s 封顶：第 0 s 停、2 s 试恢复（恢复）、5 s 又停，之后每 16 s 一来一回（21/24、40/43、59 恢复）→ 60 秒切换 ≤ 8 次；
        //   负对照：恢复即把退避归位 2 s（cd637ab0d 的逻辑）→ 约每 5 秒一轮，60 秒切换超过 8 次
        for (int variant = 0; variant < 2; variant++) {
            dm_fi_gate g = {0}; double P = 1.0 / 30, ema = 0.011, since = -1; int switches = 0;
            for (int fr = 0; fr < 30 * 60; fr++) {
                double t = fr * P; int light = since >= 0 && t - since < 3.0;   // 刚恢复 / 正在试恢复的 3 秒内负载轻
                double game = light ? 0.018 : 0.022, fi = light ? 0.005 : 0.011;
                int ts = 0, was = g.over, ok = dm_fi_gate_step(&g, t, P, game, ema, &ts);
                if (ts) { ema = 0; since = t; }
                if (ok) ema = ema > 0 ? ema * 0.5 + fi * 0.5 : fi;
                if (was != g.over) { switches++; if (!g.over) since = t; if (variant == 1 && !g.over) { g.backoff = FI_RETRY_FIRST; g.resumed_at = 0; } }   // variant 1 = 负对照：恢复即归位（= cd637ab0d：再停时按 2 s 起）
            }
            int okC = variant == 0 ? switches <= 8 : switches > 8;
            printf("%s 停补退避③%s 负载贴线：60 秒切换 %d 次（期望 %s 8）\n", okC ? "PASS" : "FAIL", variant ? "负对照（恢复即归位）" : "", switches, variant ? ">" : "≤"); bad += !okC; n++;
        }
    }
    if (bad) { printf("✗ t_nvn_fi_rule：%d 项里 %d 项不符\n", n, bad); return 1; }
    printf("✓ t_nvn_fi_rule：%d 项全过\n", n); return 0;
}
