// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 计算着色器「提前退出后还有 barrier」改写。
//
// 来源：游戏着色器在 Maxwell 上可以先让一部分线程 EXIT，再对剩下的线程做 BAR.SYNC（硬件只等还活着的线程）。
// 翻成 SPIR-V 后变成入口函数里 `if (c) return;` 后面跟 OpControlBarrier：barrier 落在非一致控制流里，
// Vulkan 规范下是未定义行为。多数驱动放过，平板 935 GPU 直接报 MISC_CTRL FAULT_BARRIER 并重置 GPU（丢设备）。
//
// 改法（只在下面这种结构上动，别的形状一律原样返回）：
//   · 入口函数的「主干」：从首块起，每块有合并指令就跳到合并块，没有就跟 OpBranch，直到 OpReturn。
//     所有 OpControlBarrier 都必须在主干块上（循环里、分支里的 barrier 不处理）。
//   · 在某条 barrier 之前的提前 return，必须是主干上某个选择头直接分出去的块（`if (c) return;` 这一层）。
//     这条 return 改成「标记已退出，跳到该选择的合并块」。更深的嵌套 return 不处理（整份原样返回）。
//   · 从第一个被改的合并块起，主干上两两 barrier 之间的代码各包一层 `if (!已退出) { … }`，barrier 本身留在外面。
//     已退出的线程只走 barrier、不做别的事（不读写共享内存 / 缓冲 / 图像，不参与子组运算），和原来 EXIT 后一样；
//     没退出的线程执行的指令和原来完全一样。
//   · 跨 barrier 使用的 SSA 值（在某段里定义、在段外用）会破坏支配关系：发现就整份原样返回。
// 输入不改；返回 NULL 表示没动（不需要、不支持、或分配失败），*why 给原因（静态字符串）。
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    CXB_OpEntryPoint = 15, CXB_OpTypeBool = 20, CXB_OpTypePointer = 32, CXB_OpConstantTrue = 41, CXB_OpConstantFalse = 42,
    CXB_OpFunction = 54, CXB_OpFunctionEnd = 56, CXB_OpVariable = 59, CXB_OpLoad = 61, CXB_OpStore = 62,
    CXB_OpControlBarrier = 224, CXB_OpPhi = 245, CXB_OpLoopMerge = 246, CXB_OpSelectionMerge = 247, CXB_OpLabel = 248,
    CXB_OpBranch = 249, CXB_OpBranchConditional = 250, CXB_OpSwitch = 251, CXB_OpKill = 252, CXB_OpReturn = 253,
    CXB_OpReturnValue = 254, CXB_OpUnreachable = 255, CXB_OpTerminateInvocation = 4416,
};

// 函数体内的指令有没有结果 id、在第几个字（0 = 没有）。只用于跨段 SSA 检查：认错只会多报「跨段」而放弃改写，不会改坏。
static uint32_t cxb_result_word(uint32_t op) {
    switch (op) {
    case CXB_OpLabel: return 1;
    case 0: case 8: case 317: /* Nop / Line / NoLine */
    case CXB_OpStore: case 63: case 64: /* CopyMemory(Sized) */
    case 99: /* ImageWrite */ case 218: case 219: case 220: case 221: /* Emit/EndPrimitive(Stream) */
    case CXB_OpControlBarrier: case 225: /* MemoryBarrier */ case 228: /* AtomicStore */
    case CXB_OpLoopMerge: case CXB_OpSelectionMerge: case CXB_OpBranch: case CXB_OpBranchConditional: case CXB_OpSwitch:
    case CXB_OpKill: case CXB_OpReturn: case CXB_OpReturnValue: case CXB_OpUnreachable: case 256: case 257: /* Lifetime */
    case CXB_OpTerminateInvocation: case 5380: /* DemoteToHelper */ case 5364: case 5365: /* Interlock */
        return 0;
    default: return 2;
    }
}

struct cxb_blk { uint32_t label, at, term, merge_op, merge_to, spine, phi; };

static int cxb_find(const struct cxb_blk *b, uint32_t nb, const uint32_t *bix, uint32_t bound, uint32_t id) {
    (void)b; (void)nb;
    return id < bound && bix[id] ? (int)bix[id] - 1 : -1;
}

// 审计：返回入口函数里排在某条 barrier 之前的提前 return 个数（0 = 没有）；
// 结构不认识返回 -1。单测用它判先红后绿。
static int nvn_vk_cs_exit_barrier_audit(const uint32_t *w, uint32_t nw);

static uint32_t *cxb_run(const uint32_t *w, uint32_t nw, uint32_t *onw, uint32_t *nret, const char **why, int *audit) {
    *onw = nw; *nret = 0; *why = "";
    if (audit) *audit = -1;
    if (!w || nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > (1u << 22)) { *why = "不是 SPIR-V"; return NULL; }
    uint32_t bound = w[3], ep = 0, neps = 0, tbool = 0, pbool = 0, nbar = 0, fs = 0, fe = 0, first_fn = 0;
    for (uint32_t p = 5; p < nw;) {
        uint32_t wc = w[p] >> 16, op = w[p] & 65535;
        if (!wc || wc > nw - p) { *why = "指令长度不对"; return NULL; }
        if (op == CXB_OpEntryPoint && wc >= 3) { neps++; if (w[p + 1] == 5 /* GLCompute */) ep = w[p + 2]; }
        if (op == CXB_OpTypeBool && wc == 2 && !tbool) tbool = w[p + 1];
        if (op == CXB_OpTypePointer && wc == 4 && w[p + 2] == 7 /* Function */ && tbool && w[p + 3] == tbool && !pbool) pbool = w[p + 1];
        if (op == CXB_OpControlBarrier) nbar++;
        if (op == CXB_OpFunction && wc == 5) {
            if (!first_fn) first_fn = p;
            if (w[p + 2] == ep && ep) fs = p;
        }
        if (op == CXB_OpFunctionEnd && fs && !fe) fe = p;
        p += wc;
    }
    if (!nbar) { *why = "没有 barrier"; if (audit) *audit = 0; return NULL; }
    if (neps != 1 || !ep || !fs || !fe) { *why = "不是单入口计算着色器"; return NULL; }
    // 入口函数之外有 barrier：不处理
    for (uint32_t p = 5; p < nw; p += w[p] >> 16)
        if ((w[p] & 65535) == CXB_OpControlBarrier && (p < fs || p > fe)) { *why = "入口函数外有 barrier"; return NULL; }
    // 块表
    uint32_t nblk = 0;
    for (uint32_t p = fs; p < fe; p += w[p] >> 16) if ((w[p] & 65535) == CXB_OpLabel) nblk++;
    if (!nblk) { *why = "入口函数没有块"; return NULL; }
    struct cxb_blk *b = calloc(nblk, sizeof *b);
    uint32_t *bix = calloc(bound, sizeof *bix), *spine = calloc(nblk, sizeof *spine);
    uint32_t *out = NULL;
    if (!b || !bix || !spine) { *why = "分配失败"; goto done; }
    {
        int k = -1;
        for (uint32_t p = fs; p < fe; p += w[p] >> 16) {
            uint32_t op = w[p] & 65535, wc = w[p] >> 16;
            if (op == CXB_OpLabel) {
                if (wc != 2 || w[p + 1] >= bound) { *why = "标签不对"; goto done; }
                k++; b[k].label = w[p + 1]; b[k].at = p; bix[w[p + 1]] = (uint32_t)k + 1;
            } else if (k >= 0) {
                if ((op == CXB_OpLoopMerge || op == CXB_OpSelectionMerge) && wc >= 3) { b[k].merge_op = op; b[k].merge_to = w[p + 1]; }
                if (op == CXB_OpPhi) b[k].phi = 1;
                if (op == CXB_OpBranch || op == CXB_OpBranchConditional || op == CXB_OpSwitch || op == CXB_OpKill || op == CXB_OpReturn ||
                    op == CXB_OpReturnValue || op == CXB_OpUnreachable || op == CXB_OpTerminateInvocation) b[k].term = p;
            }
        }
        for (uint32_t i = 0; i < nblk; i++) if (!b[i].term) { *why = "块没有终结指令"; goto done; }
    }
    // 主干
    uint32_t ns = 0;
    for (int cur = 0;;) {
        if (b[cur].spine) { *why = "主干成环"; goto done; }
        b[cur].spine = ns + 1; spine[ns++] = (uint32_t)cur;
        uint32_t t = b[cur].term, op = w[t] & 65535;
        int nx;
        if (b[cur].merge_op) nx = cxb_find(b, nblk, bix, bound, b[cur].merge_to);
        else if (op == CXB_OpBranch) nx = cxb_find(b, nblk, bix, bound, w[t + 1]);
        else if (op == CXB_OpReturn) break;
        else { *why = "主干在非 return 处结束"; goto done; }
        if (nx < 0 || nx <= cur) { *why = "主干不按布局顺序"; goto done; }
        cur = nx;
    }
    // 布局分区：块 i 属于区 r（spine[r] <= i < spine[r+1]）；区内块的跳转目标只能在 [spine[r], spine[r+1]] 内
    uint32_t *reg = calloc(nblk, sizeof *reg);
    if (!reg) { *why = "分配失败"; goto done; }
    for (uint32_t i = 0, r = 0; i < nblk; i++) {
        while (r + 1 < ns && spine[r + 1] <= i) r++;
        reg[i] = r;
        uint32_t lo = spine[r], hi = r + 1 < ns ? spine[r + 1] : nblk - 1, t = b[i].term, op = w[t] & 65535, wc = w[t] >> 16;
        uint32_t tg[3] = {0}, ntg = 0;
        if (op == CXB_OpBranch) tg[ntg++] = w[t + 1];
        else if (op == CXB_OpBranchConditional) { tg[ntg++] = w[t + 2]; tg[ntg++] = w[t + 3]; }
        else if (op == CXB_OpSwitch) {   // 选择子、default，然后 (32 位字面量, 标签) 对；更宽的字面量对不上就会判成跳出区而放弃
            if (wc < 3) { free(reg); *why = "switch 不对"; goto done; }
            tg[ntg++] = w[t + 2];
            for (uint32_t q = t + 3; q + 1 < t + wc; q += 2) {
                int x = cxb_find(b, nblk, bix, bound, w[q + 1]);
                if (x < 0 || (uint32_t)x < lo || (uint32_t)x > hi) { free(reg); *why = "分支跳出所在区"; goto done; }
            }
        }
        if (b[i].merge_op) tg[ntg++] = b[i].merge_to;
        for (uint32_t j = 0; j < ntg; j++) {
            int x = cxb_find(b, nblk, bix, bound, tg[j]);
            if (x < 0 || (uint32_t)x < lo || (uint32_t)x > hi) { free(reg); *why = "分支跳出所在区"; goto done; }
        }
    }
    // barrier 都在主干上，且所在块不是循环头
    uint32_t last_bar = 0;
    {
        int k = -1;
        for (uint32_t p = fs; p < fe; p += w[p] >> 16) {
            uint32_t op = w[p] & 65535;
            if (op == CXB_OpLabel) k++;
            if (op != CXB_OpControlBarrier) continue;
            if (k < 0 || !b[k].spine) { free(reg); *why = "barrier 不在主干上"; goto done; }
            if (b[k].merge_op == CXB_OpLoopMerge) { free(reg); *why = "barrier 在循环头块"; goto done; }
            uint32_t s = b[k].spine - 1;
            if (s > last_bar) last_bar = s;
        }
    }
    // 提前 return：区 r < last_bar 的非主干块里的 OpReturn
    uint32_t nconv = 0, nbad = 0;
    for (uint32_t i = 0; i < nblk; i++) {
        if (b[i].spine || (w[b[i].term] & 65535) != CXB_OpReturn || reg[i] >= last_bar) continue;
        uint32_t h = spine[reg[i]], t = b[h].term;
        int ok = b[h].merge_op == CXB_OpSelectionMerge && (w[t] & 65535) == CXB_OpBranchConditional &&
                 (w[t + 2] == b[i].label || w[t + 3] == b[i].label) && reg[i] + 1 < ns;
        if (ok) {
            uint32_t m = spine[reg[i] + 1];
            if (b[m].phi || b[m].merge_op == CXB_OpLoopMerge) ok = 0;
        }
        if (ok) nconv++; else nbad++;
    }
    if (audit) *audit = (int)(nconv + nbad) ? (int)(nconv + nbad) : 0;
    if (nbad) { free(reg); *why = "barrier 前有更深嵌套的 return"; goto done; }
    if (!nconv) { free(reg); *why = "barrier 前没有提前 return"; goto done; }
    if (audit) { free(reg); goto done; }   // 只审计
    // 改写
    {
        uint64_t cap = (uint64_t)nw + 16 + (uint64_t)nconv * 8 + (uint64_t)(nbar + nconv + 2) * 24 + 64;
        out = malloc((size_t)cap * 4);
        uint32_t *defseg = calloc(bound, sizeof *defseg);
        uint8_t *conv = calloc(nblk, 1), *open_at = calloc(nblk, 1);
        if (!out || !defseg || !conv || !open_at) { free(out); out = NULL; free(defseg); free(conv); free(open_at); free(reg); *why = "分配失败"; goto done; }
        uint32_t first_open = ~0u;
        for (uint32_t i = 0; i < nblk; i++) {
            if (b[i].spine || (w[b[i].term] & 65535) != CXB_OpReturn || reg[i] >= last_bar) continue;
            conv[i] = 1; open_at[spine[reg[i] + 1]] = 1;
            if (spine[reg[i] + 1] < first_open) first_open = spine[reg[i] + 1];
        }
        uint32_t nb = bound, n = 5, ntb = 0, npb = 0;
        if (!tbool) tbool = ntb = nb++;
        if (!pbool) pbool = npb = nb++;
        uint32_t ctrue = nb++, cfalse = nb++, dead = nb++;
        memcpy(out, w, 20);
#define CXB_PUT(x) (out[n++] = (x))
        int k = -1, armed = 0, bad = 0; uint32_t seg = 0, nseg = 0, jm = 0;
#define CXB_OPEN() do { uint32_t _d = nb++, _s = nb++; jm = nb++; \
        CXB_PUT(4u << 16 | CXB_OpLoad); CXB_PUT(tbool); CXB_PUT(_d); CXB_PUT(dead); \
        CXB_PUT(3u << 16 | CXB_OpSelectionMerge); CXB_PUT(jm); CXB_PUT(0); \
        CXB_PUT(4u << 16 | CXB_OpBranchConditional); CXB_PUT(_d); CXB_PUT(jm); CXB_PUT(_s); \
        CXB_PUT(2u << 16 | CXB_OpLabel); CXB_PUT(_s); seg = ++nseg; } while (0)
#define CXB_CLOSE() do { if (seg) { CXB_PUT(2u << 16 | CXB_OpBranch); CXB_PUT(jm); CXB_PUT(2u << 16 | CXB_OpLabel); CXB_PUT(jm); seg = 0; } } while (0)
        for (uint32_t p = 5; p < nw; p += w[p] >> 16) {
            uint32_t op = w[p] & 65535, wc = w[p] >> 16;
            if (n + wc + 32 > cap) { bad = 1; break; }
            if (p == first_fn) {
                if (ntb) { CXB_PUT(2u << 16 | CXB_OpTypeBool); CXB_PUT(ntb); }
                if (npb) { CXB_PUT(4u << 16 | CXB_OpTypePointer); CXB_PUT(npb); CXB_PUT(7); CXB_PUT(tbool); }
                CXB_PUT(3u << 16 | CXB_OpConstantTrue); CXB_PUT(tbool); CXB_PUT(ctrue);
                CXB_PUT(3u << 16 | CXB_OpConstantFalse); CXB_PUT(tbool); CXB_PUT(cfalse);
            }
            int in_ep = p > fs && p < fe;
            if (in_ep && op == CXB_OpLabel) {
                k++;
                memcpy(out + n, w + p, (size_t)wc * 4); n += wc;
                if (k == 0) { CXB_PUT(5u << 16 | CXB_OpVariable); CXB_PUT(pbool); CXB_PUT(dead); CXB_PUT(7); CXB_PUT(cfalse); }
                if (open_at[k]) { armed = 1; CXB_CLOSE(); CXB_OPEN(); }
                continue;
            }
            if (in_ep && k >= 0 && op == CXB_OpReturn && conv[k]) {
                CXB_PUT(3u << 16 | CXB_OpStore); CXB_PUT(dead); CXB_PUT(ctrue);
                CXB_PUT(2u << 16 | CXB_OpBranch); CXB_PUT(spine[reg[k] + 1] < nblk ? b[spine[reg[k] + 1]].label : 0);
                (*nret)++;
                continue;
            }
            if (in_ep && armed && op == CXB_OpControlBarrier) {
                CXB_CLOSE();
                memcpy(out + n, w + p, (size_t)wc * 4); n += wc;
                CXB_OPEN();
                continue;
            }
            if (in_ep && seg && op == CXB_OpReturn && b[k].spine) CXB_CLOSE();
            // 跨段 SSA：用到的 id 在别的段里定义 → 放弃
            if (in_ep && k >= 0) {
                uint32_t rw = cxb_result_word(op);
                for (uint32_t j = 1; j < wc; j++) {
                    if (j == rw) continue;
                    uint32_t v = w[p + j];
                    if (v < bound && defseg[v] && defseg[v] != seg) { bad = 2; break; }
                }
                if (bad) break;
                if (rw && rw < wc && w[p + rw] < bound && seg) defseg[w[p + rw]] = seg;
            }
            memcpy(out + n, w + p, (size_t)wc * 4); n += wc;
        }
#undef CXB_OPEN
#undef CXB_CLOSE
#undef CXB_PUT
        free(defseg); free(conv); free(open_at); free(reg);
        if (bad || seg) { free(out); out = NULL; *nret = 0; *why = bad == 2 ? "有跨 barrier 使用的 SSA 值" : "改写收尾不对"; goto done; }
        out[3] = nb; *onw = n; *why = "已改写";
    }
done:
    free(b); free(bix); free(spine);
    return out;
}

static uint32_t *nvn_vk_cs_exit_barrier(const uint32_t *w, uint32_t nw, uint32_t *onw, uint32_t *nret, const char **why) {
    return cxb_run(w, nw, onw, nret, why, NULL);
}

static int nvn_vk_cs_exit_barrier_audit(const uint32_t *w, uint32_t nw) {
    uint32_t onw, nret; const char *why; int a = -1;
    uint32_t *o = cxb_run(w, nw, &onw, &nret, &why, &a);
    free(o);
    return a;
}
