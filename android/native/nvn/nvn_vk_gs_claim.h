// GS 单次写认领（移植自 BananaNative / nxnative 的 dm/gfx/vk_android/vka_spvpatch.c `vka_spv_gs_claim`，MIT，
//   见该仓库 LICENSE；算法未改，只按本仓库命名与风格重写：GSC_ 前缀避免与同编译单元的其它 SPIR-V 改写头冲突）。
//
// 为什么：Adreno 840 对每个 primitive 会把几何着色器跑多次（三角形进、三个顶点出时实测 3 次），每次跑整段函数体，
//   内存写也跟着重复。一款 Switch 2 游戏的地形剔除 GS（5d537f7630ec3671）把存活三角形加进每个 chunk 的间接绘制记录、
//   并在记录后写三个下标；跑 3 次 → 计数 ×3、下标写穿到下一个 chunk 的缓冲 → 颜色 pass 画错三角形
//   （BananaNative 那边报为隧道远壁的黑洞）。Vulkan 没有规定几何着色器对同一 primitive 跑几次。
//
// 做法：写进内存的几何模块先"认领"自己的 primitive——set 0 binding `binding` 上绑一块存储缓冲，
//   每个 primitive 一个字（每次绘制前清零），进入时对该字做原子交换；只有换到 0 的那一次跑内存写。
//   每处存储 / 拷贝 / 图像写 / 原子写都包进这个条件的选支里（块在写处拆开），原子在其余那几次看到的是
//   内存现值（比较交换返回它的比较值，比较交换循环会因此结束）。shader 的输出不受影响：每次跑照旧发射。
//   Invocations > 1 的模块、PrimitiveId 不是 32 位 int 的模块、内存写在循环头块里的模块不改（具名拒绝）。
//
// 返回：>0 认领的写次数（*out 为改写后的模块，malloc；*out_nw 字数）；0 无需改（*out NULL）；-1 失败（err 里有原因）。

enum {
    GSC_OpUndef = 1, GSC_OpExecutionMode = 16, GSC_OpTypeRuntimeArray = 29, GSC_OpTypeStruct = 30, GSC_OpTypeForwardPointer = 39,
    GSC_OpFunctionEnd = 56, GSC_OpFunctionParameter = 55, GSC_OpImageTexelPointer = 60, GSC_OpStore = 62, GSC_OpCopyMemory = 63,
    GSC_OpCopyMemorySized = 64, GSC_OpPtrAccessChain = 67, GSC_OpInBoundsPtrAccessChain = 70, GSC_OpImageWrite = 99,
    GSC_OpConvertUToPtr = 120, GSC_OpIEqual = 170, GSC_OpPhi = 245, GSC_OpLoopMerge = 246, GSC_OpSelectionMerge = 247,
    GSC_OpLabel = 248, GSC_OpBranch = 249, GSC_OpBranchConditional = 250, GSC_OpSwitch = 251, GSC_OpKill = 252,
    GSC_OpReturn = 253, GSC_OpReturnValue = 254, GSC_OpUnreachable = 255, GSC_OpTerminateInvocation = 4416,
    GSC_OpAtomicStore = 228, GSC_OpAtomicExchange = 229, GSC_OpAtomicCompareExchange = 230, GSC_OpAtomicCompareExchangeWeak = 231,
    GSC_OpAtomicXor = 242, GSC_OpAtomicFMinEXT = 5614, GSC_OpAtomicFMaxEXT = 5615, GSC_OpAtomicFAddEXT = 6035,
    GSC_OpDecorationGroup = 73, GSC_OpGroupDecorate = 74, GSC_OpGroupMemberDecorate = 75,
    GSC_OpName = 5, GSC_OpMemberName = 6, GSC_OpExtInst = 12, GSC_OpEntryPoint = 15, GSC_OpTypeBool = 20, GSC_OpTypeInt = 21,
    GSC_OpTypeFloat = 22, GSC_OpTypeVector = 23, GSC_OpTypePointer = 32, GSC_OpFunction = 54, GSC_OpVariable = 59,
    GSC_OpLoad = 61, GSC_OpAccessChain = 65, GSC_OpInBoundsAccessChain = 66, GSC_OpDecorate = 71, GSC_OpMemberDecorate = 72,
    GSC_OpBitcast = 124, GSC_OpCopyObject = 83, GSC_OpConstant = 43, GSC_OpDecorateId = 332, GSC_OpDecorateString = 5632,
    GSC_OpMemberDecorateString = 5633,
    GSC_SCInput = 1, GSC_SCUniform = 2, GSC_SCPrivate = 6, GSC_SCImage = 11, GSC_SCStorageBuffer = 12,
    GSC_SCPhysicalStorageBuffer = 5349,
    GSC_DecBlock = 2, GSC_DecBufferBlock = 3, GSC_DecArrayStride = 6, GSC_DecBinding = 33, GSC_DecDescriptorSet = 34,
    GSC_DecOffset = 35, GSC_DecBuiltIn = 11, GSC_BIPrimitiveId = 7
};

typedef struct { uint32_t *w; size_t n, cap; } gsc_vec;
static int gsc_put(gsc_vec *v, uint32_t x) {
    if (v->n == v->cap) { size_t c = v->cap ? 2 * v->cap : 4096; uint32_t *p = realloc(v->w, c * 4); if (!p) return 0; v->w = p; v->cap = c; }
    v->w[v->n++] = x; return 1;
}
static int gsc_put_n(gsc_vec *v, const uint32_t *x, size_t n) { for (size_t i = 0; i < n; i++) if (!gsc_put(v, x[i])) return 0; return 1; }
static int gsc_sc_mem(uint32_t sc) {
    return sc == GSC_SCUniform || sc == GSC_SCImage || sc == GSC_SCStorageBuffer || sc == GSC_SCPhysicalStorageBuffer;
}
static int gsc_is_term(uint32_t op) {
    return op == GSC_OpBranch || op == GSC_OpBranchConditional || op == GSC_OpSwitch || op == GSC_OpKill ||
           op == GSC_OpReturn || op == GSC_OpReturnValue || op == GSC_OpUnreachable || op == GSC_OpTerminateInvocation;
}
static int gsc_is_annot(uint32_t op) {
    return op == GSC_OpDecorate || op == GSC_OpMemberDecorate || op == GSC_OpDecorationGroup || op == GSC_OpGroupDecorate ||
           op == GSC_OpGroupMemberDecorate || op == GSC_OpDecorateId || op == GSC_OpDecorateString || op == GSC_OpMemberDecorateString;
}
// 一遍改写，跑两次：第一次把每个被拆开的块的新结尾记进 rec，第二次喂给以这些块为父的 phi（两遍的新 id 相同）
static int gsc_claim_pass(const uint32_t *w, size_t nw, uint32_t binding, const uint32_t *last, uint32_t *rec, gsc_vec *o,
                          int *found, char *err, size_t errn) {
#define GSC_FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t bound = w[3], nb = bound;
    const int v14 = w[1] >= 0x10400;
    const uint32_t scb = v14 ? GSC_SCStorageBuffer : GSC_SCUniform, blk = v14 ? GSC_DecBlock : GSC_DecBufferBlock;
    uint32_t *psc = calloc(bound, 4), *ty = calloc(bound, 4);
    if (!psc || !ty) GSC_FAIL("out of memory");
    uint32_t t_bool = 0, t_u32 = 0, t_i32 = 0, p_in_i32 = 0, p_priv_bool = 0, p_uni_u32 = 0, main_fn = 0, prim_var = 0;
    size_t first_fn = nw, first_annot = nw, ep_at = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) GSC_FAIL("bad instruction at word %zu", i);
        if ((op == GSC_OpTypePointer || op == GSC_OpTypeForwardPointer) && len >= 3 && w[i + 1] < bound) psc[w[i + 1]] = w[i + 2] + 1;
        if (op == GSC_OpTypePointer && len >= 4) {
            if (w[i + 2] == GSC_SCInput && w[i + 3] && w[i + 3] == t_i32) p_in_i32 = w[i + 1];
            if (w[i + 2] == GSC_SCPrivate && w[i + 3] && w[i + 3] == t_bool) p_priv_bool = w[i + 1];
            if (w[i + 2] == scb && w[i + 3] && w[i + 3] == t_u32) p_uni_u32 = w[i + 1];
        } else if ((op == GSC_OpVariable || op == GSC_OpAccessChain || op == GSC_OpInBoundsAccessChain || op == GSC_OpPtrAccessChain ||
                    op == GSC_OpInBoundsPtrAccessChain || op == GSC_OpConvertUToPtr || op == GSC_OpBitcast || op == GSC_OpCopyObject ||
                    op == GSC_OpImageTexelPointer || op == GSC_OpFunctionParameter) && len >= 3 && w[i + 2] < bound)
            ty[w[i + 2]] = w[i + 1];
        if (op == GSC_OpTypeBool) t_bool = w[i + 1];
        else if (op == GSC_OpTypeInt && len >= 4 && w[i + 2] == 32) { if (w[i + 3]) t_i32 = w[i + 1]; else t_u32 = w[i + 1]; }
        else if (op == GSC_OpEntryPoint && len >= 3) { if (main_fn) GSC_FAIL("more than one entry point"); main_fn = w[i + 2]; ep_at = i; }
        else if (op == GSC_OpDecorate && len >= 4 && w[i + 2] == GSC_DecBuiltIn && w[i + 3] == GSC_BIPrimitiveId) prim_var = w[i + 1];
        else if (op == GSC_OpExecutionMode && len >= 4 && w[i + 2] == 0 && w[i + 3] > 1) GSC_FAIL("%u invocations a primitive: they would share its claim", w[i + 3]);
        if (gsc_is_annot(op) && first_annot == nw) first_annot = i;
        if (op == GSC_OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    if (!main_fn || first_fn == nw || !t_u32) GSC_FAIL("no entry point, function or 32-bit unsigned type");
    if (first_annot > first_fn) first_annot = first_fn;
    if (prim_var && (!p_in_i32 || ty[prim_var] != p_in_i32)) GSC_FAIL("a PrimitiveId input that is not a 32-bit int");
    uint32_t mk_bool = t_bool ? 0 : nb++, mk_i32 = t_i32 ? 0 : nb++;
    if (!t_bool) t_bool = mk_bool;
    if (!t_i32) t_i32 = mk_i32;
    uint32_t mk_pin = (p_in_i32 && !mk_i32) ? 0 : nb++, mk_ppb = (p_priv_bool && !mk_bool) ? 0 : nb++, mk_pu = p_uni_u32 ? 0 : nb++;
    if (mk_pin) p_in_i32 = mk_pin;
    if (mk_ppb) p_priv_bool = mk_ppb;
    if (mk_pu) p_uni_u32 = mk_pu;
    uint32_t mk_prim = prim_var ? 0 : nb++;
    if (!prim_var) prim_var = mk_prim;
    uint32_t rta = nb++, st = nb++, pst = nb++, cvar = nb++, c0 = nb++, c1 = nb++, gvar = nb++;
    if (!gsc_put_n(o, w, 5)) GSC_FAIL("out of memory");
    uint32_t cur = 0, cur_orig = 0; int in_fn = 0, in_main_entry = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == ep_at) {
            size_t at = o->n;
            if (!gsc_put_n(o, in, len) || (mk_prim && !gsc_put(o, prim_var)) || (v14 && (!gsc_put(o, cvar) || !gsc_put(o, gvar)))) GSC_FAIL("out of memory");
            o->w[at] = (uint32_t)(o->n - at) << 16 | GSC_OpEntryPoint; i += len; continue;
        }
        if (i == first_annot) {
            uint32_t x[] = {4u << 16 | GSC_OpDecorate, rta, GSC_DecArrayStride, 4,
                            3u << 16 | GSC_OpDecorate, st, blk,
                            5u << 16 | GSC_OpMemberDecorate, st, 0, GSC_DecOffset, 0,
                            4u << 16 | GSC_OpDecorate, cvar, GSC_DecDescriptorSet, 0,
                            4u << 16 | GSC_OpDecorate, cvar, GSC_DecBinding, binding};
            if (!gsc_put_n(o, x, sizeof x / 4)) GSC_FAIL("out of memory");
            if (mk_prim) { uint32_t y[] = {4u << 16 | GSC_OpDecorate, mk_prim, GSC_DecBuiltIn, GSC_BIPrimitiveId}; if (!gsc_put_n(o, y, 4)) GSC_FAIL("out of memory"); }
        }
        if (i == first_fn) {
            if (mk_bool) { uint32_t x[] = {2u << 16 | GSC_OpTypeBool, mk_bool}; if (!gsc_put_n(o, x, 2)) GSC_FAIL("out of memory"); }
            if (mk_i32) { uint32_t x[] = {4u << 16 | GSC_OpTypeInt, mk_i32, 32, 1}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
            if (mk_pin) { uint32_t x[] = {4u << 16 | GSC_OpTypePointer, mk_pin, GSC_SCInput, t_i32}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
            if (mk_ppb) { uint32_t x[] = {4u << 16 | GSC_OpTypePointer, mk_ppb, GSC_SCPrivate, t_bool}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
            if (mk_pu) { uint32_t x[] = {4u << 16 | GSC_OpTypePointer, mk_pu, scb, t_u32}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
            if (mk_prim) { uint32_t x[] = {4u << 16 | GSC_OpVariable, p_in_i32, mk_prim, GSC_SCInput}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
            uint32_t x[] = {3u << 16 | GSC_OpTypeRuntimeArray, rta, t_u32,
                            3u << 16 | GSC_OpTypeStruct, st, rta,
                            4u << 16 | GSC_OpTypePointer, pst, scb, st,
                            4u << 16 | GSC_OpVariable, pst, cvar, scb,
                            4u << 16 | GSC_OpConstant, t_u32, c0, 0,
                            4u << 16 | GSC_OpConstant, t_u32, c1, 1,
                            4u << 16 | GSC_OpVariable, p_priv_bool, gvar, GSC_SCPrivate};
            if (!gsc_put_n(o, x, sizeof x / 4)) GSC_FAIL("out of memory");
        }
        if (op == GSC_OpFunction) { in_fn = 1; in_main_entry = w[i + 2] == main_fn ? 1 : 0; }
        else if (op == GSC_OpFunctionEnd) in_fn = 0;
        if (op == GSC_OpLabel) { cur = cur_orig = w[i + 1]; if (!gsc_put_n(o, in, len)) GSC_FAIL("out of memory"); i += len; continue; }
        if (in_main_entry == 1 && op != GSC_OpVariable && cur) {
            uint32_t pid = nb++, ptr = nb++, old = nb++, first = nb++;
            uint32_t x[] = {4u << 16 | GSC_OpLoad, t_i32, pid, prim_var,
                            6u << 16 | GSC_OpAccessChain, p_uni_u32, ptr, cvar, c0, pid,
                            7u << 16 | GSC_OpAtomicExchange, t_u32, old, ptr, c1, c0, c1,
                            5u << 16 | GSC_OpIEqual, t_bool, first, old, c0,
                            3u << 16 | GSC_OpStore, gvar, first};
            if (!gsc_put_n(o, x, sizeof x / 4)) GSC_FAIL("out of memory");
            in_main_entry = 2;
        }
        if (op == GSC_OpPhi && last) {
            if (!gsc_put_n(o, in, 3)) GSC_FAIL("out of memory");
            for (uint32_t k = 3; k + 1 < len; k += 2) {
                uint32_t par = in[k + 1];
                if (!gsc_put(o, in[k]) || !gsc_put(o, par < bound && last[par] ? last[par] : par)) GSC_FAIL("out of memory");
            }
            i += len; continue;
        }
        #define GSC_SC(id) ((id) < bound && ty[id] < bound && psc[ty[id]] ? psc[ty[id]] - 1 : 0u)
        int drop = 0, atomic = 0;
        if (in_fn && (op == GSC_OpStore || op == GSC_OpCopyMemory || op == GSC_OpCopyMemorySized || op == GSC_OpAtomicStore) && len >= 2 && gsc_sc_mem(GSC_SC(in[1]))) drop = 1;
        else if (in_fn && op == GSC_OpImageWrite) drop = 1;
        else if (in_fn && ((op >= GSC_OpAtomicExchange && op <= GSC_OpAtomicXor) || op == GSC_OpAtomicFMinEXT || op == GSC_OpAtomicFMaxEXT || op == GSC_OpAtomicFAddEXT) &&
                 len >= 4 && gsc_sc_mem(GSC_SC(in[3]))) atomic = 1;
        if (drop || atomic) {
            (*found)++;
            for (size_t j = i; j < nw;) { uint32_t oj = w[j] & 0xffff; if (oj == GSC_OpLoopMerge) GSC_FAIL("a memory write in a loop header block"); if (gsc_is_term(oj)) break; j += w[j] >> 16; }
            uint32_t g = nb++, a = nb++, l = nb++, fb = 0;
            if (atomic) {
                uint32_t sc = GSC_SC(in[3]);
                if ((op == GSC_OpAtomicCompareExchange || op == GSC_OpAtomicCompareExchangeWeak) && len >= 9) fb = in[8];
                else {
                    fb = nb++;
                    if (sc == GSC_SCImage) { uint32_t x[] = {3u << 16 | GSC_OpUndef, in[1], fb}; if (!gsc_put_n(o, x, 3)) GSC_FAIL("out of memory"); }
                    else if (sc == GSC_SCPhysicalStorageBuffer) { uint32_t x[] = {6u << 16 | GSC_OpLoad, in[1], fb, in[3], 2, 4}; if (!gsc_put_n(o, x, 6)) GSC_FAIL("out of memory"); }
                    else { uint32_t x[] = {4u << 16 | GSC_OpLoad, in[1], fb, in[3]}; if (!gsc_put_n(o, x, 4)) GSC_FAIL("out of memory"); }
                }
            }
            uint32_t x[] = {4u << 16 | GSC_OpLoad, t_bool, g, gvar,
                            3u << 16 | GSC_OpSelectionMerge, l, 0,
                            4u << 16 | GSC_OpBranchConditional, g, a, l,
                            2u << 16 | GSC_OpLabel, a};
            if (!gsc_put_n(o, x, sizeof x / 4)) GSC_FAIL("out of memory");
            if (atomic) {
                uint32_t r = in[2];
                if (!gsc_put(o, in[0]) || !gsc_put(o, in[1]) || !gsc_put(o, nb) || !gsc_put_n(o, in + 3, len - 3)) GSC_FAIL("out of memory");
                uint32_t ra = nb++, y[] = {2u << 16 | GSC_OpBranch, l, 2u << 16 | GSC_OpLabel, l, 7u << 16 | GSC_OpPhi, in[1], r, ra, a, fb, cur};
                if (!gsc_put_n(o, y, sizeof y / 4)) GSC_FAIL("out of memory");
            } else {
                if (!gsc_put_n(o, in, len)) GSC_FAIL("out of memory");
                uint32_t y[] = {2u << 16 | GSC_OpBranch, l, 2u << 16 | GSC_OpLabel, l};
                if (!gsc_put_n(o, y, 4)) GSC_FAIL("out of memory");
            }
            cur = l; if (rec && cur_orig < bound) rec[cur_orig] = l;
            i += len; continue;
        }
        #undef GSC_SC
        if (!gsc_put_n(o, in, len)) GSC_FAIL("out of memory");
        i += len;
    }
    o->w[3] = nb;
    free(psc); free(ty);
    return 0;
fail:
    free(psc); free(ty);
    return -1;
#undef GSC_FAIL
}
// 返回认领的写次数（>0 且 out 非空时给出改写后的模块）；0 = 没有要认领的写；-1 = 失败
static int nvn_vk_gs_claim(const uint32_t *w, size_t nw, uint32_t binding, uint32_t **out, size_t *out_nw, char *err, size_t errn) {
    if (out) *out = NULL;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return -1; }
    uint32_t *rec = calloc(w[3], 4); gsc_vec o = {0}; int found = 0;
    if (!rec) { snprintf(err, errn, "out of memory"); return -1; }
    if (gsc_claim_pass(w, nw, binding, NULL, rec, &o, &found, err, errn)) { free(rec); free(o.w); return -1; }
    if (found && out) {
        free(o.w); o = (gsc_vec){0}; int f2 = 0;
        if (gsc_claim_pass(w, nw, binding, rec, NULL, &o, &f2, err, errn)) { free(rec); free(o.w); return -1; }
        *out = o.w; *out_nw = o.n; o.w = NULL;
    }
    free(rec); free(o.w);
    return found;
}