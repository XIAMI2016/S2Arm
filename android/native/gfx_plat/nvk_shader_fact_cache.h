// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

/* Specialization reuse is restricted to complete, direct combined tables.
 * In this shape HasDirectTextureFact is invariant and TrySeparateC2 is false.
 * Separate tables, buffer facts, arrays and unknown dependency sources retain
 * the exact identity path. Query results select whole facts, not guessed fields.
 *
 * fact_wide() (nvk_shader.c, debug.s2a.nvk_fact_wide, default NVK_FACT_WIDE_DEFAULT) adds two things to that contract:
 *  - The complete combined table may be followed by high-slot direct facts (c2 words 72..86, cbuf -1; fill_facts'
 *    high-slot loop). They never reach a masked key. The compiler reads the fact set only through keyed lookups
 *    (DirectGpuAccessor.FindTexture / HasDirectTextureFact / HasTextureFact, keyed by stage + handle + cbuf):
 *    a lookup of handle >= 72 is either a recorded query (QuerySamplerType ... RegisterTexture, found or "unbound";
 *    fact_cache_mask refuses to register such a program) or comes from a reflected binding of that handle
 *    (fact_cache_mask refuses reflected texture slots >= 32, images and buffer textures). So no registered program
 *    ever looked at a high-slot fact, and their presence, absence or format cannot change a reused result.
 *  - request:requiresLinkedVaryingInterface is an accepted dependency source: the request flag is part of the
 *    identity (version byte 5, input_identity.c), so the base key and every masked key encode it. */

/* 探查键（12-12）：编译器每查一次贴图事实就在依赖里记一条 ProbeTexture（source「texture-probe:<阶段>:<句柄>:<cbuf>」，结果 hit / miss），
 * 同一 (阶段, 句柄, cbuf) 只记第一次（DirectGpuAccessor.Probe）。编译器读贴图事实只经 FindTexture / HasDirectTextureFact / HasTextureFact
 * 三个按 (阶段, 句柄, cbuf) 的查表，三者都先记探查，所以探查集合 = 结果依赖的全部贴图事实位置：查到的事实整条、查过却没有（也是依赖：
 * 有了就可能走另一条分支）。键 = 基键 + 这些位置上本身份的事实（没有就不出现）。没查过的位置——分离贴图表、高位槽、组合表里没用的槽——
 * 绑着什么都不进键，所以不要求表的形状（组合表齐整 / 没有分离表），分离表游戏也能复用；位置掩码那条老路照旧（没有探查记录的旧结果）。
 * 探查数组放在会话级的只增区里（fact_arena），程序条目与变体只存指针，fact_cache_reset 一并释放，不随条目逐个 free（条目会被按值拷）。 */
/* FACT_PROBE_HARD / struct fact_probe / struct fact_probes 定义在 nvk_shader.c（struct entry 之前，条目要内嵌 fact_probes）。 */
static pthread_mutex_t g_fact_arena_mu = PTHREAD_MUTEX_INITIALIZER;
struct fact_arena_blk { struct fact_arena_blk *next; size_t used, cap; unsigned char b[]; };
static struct fact_arena_blk *g_fact_arena;
static void *fact_arena_alloc(size_t n) {
    n = (n + 7u) & ~(size_t)7u;
    pthread_mutex_lock(&g_fact_arena_mu);
    if (!g_fact_arena || g_fact_arena->cap - g_fact_arena->used < n) {
        const size_t cap = n > 65536 ? n : 65536;
        struct fact_arena_blk *k = malloc(sizeof *k + cap);
        if (!k) { pthread_mutex_unlock(&g_fact_arena_mu); return NULL; }
        k->next = g_fact_arena; k->used = 0; k->cap = cap; g_fact_arena = k;
    }
    void *r = g_fact_arena->b + g_fact_arena->used; g_fact_arena->used += n;
    pthread_mutex_unlock(&g_fact_arena_mu);
    return r;
}
static void fact_arena_reset(void) {
    pthread_mutex_lock(&g_fact_arena_mu);
    while (g_fact_arena) { struct fact_arena_blk *n = g_fact_arena->next; free(g_fact_arena); g_fact_arena = n; }
    pthread_mutex_unlock(&g_fact_arena_mu);
}
/* 探查记录与选中事实的线程内可增长缓冲（按程序真实需要长，不设固定容量；只增不减，线程退出随进程回收）。 */
static _Thread_local struct fact_probe *t_fp_pb, *t_fp_tf; static _Thread_local unsigned t_fp_pb_cap, t_fp_tf_cap;
static _Thread_local struct s2a_compile_texture_src *t_fp_tex; static _Thread_local unsigned t_fp_tex_cap;
static int fact_grow(void **buf, unsigned *cap, unsigned need, size_t elem) {
    if (need <= *cap) return 1;
    unsigned nc = *cap ? *cap : 64; while (nc < need) nc *= 2;
    void *nb = realloc(*buf, (size_t)nc * elem);
    if (!nb) return 0;
    *buf = nb; *cap = nc; return 1;
}
/* 每程序探查条数分布（实测最大值与 P99 进「程序累计」行）：下标 = 条数（> FACT_PROBE_HARD 记在最后一格）。 */
static _Atomic unsigned g_fp_hist[FACT_PROBE_HARD + 2];
static _Atomic unsigned long long g_n_probe_hard;   /* 超硬顶的程序数（打红） */
static unsigned g_fact_probe_hard = FACT_PROBE_HARD;   /* 硬顶的生效值：生产恒为 FACT_PROBE_HARD；单测经 nvk_shader_test_fact_probe_hard 调小来验超顶路径 */
static void fact_probe_dist(unsigned *maxv, unsigned *p99) {
    unsigned long long tot = 0; *maxv = *p99 = 0;
    for (unsigned i = 0; i <= FACT_PROBE_HARD + 1; i++) { const unsigned c = atomic_load_explicit(&g_fp_hist[i], memory_order_relaxed); tot += c; if (c) *maxv = i; }
    if (!tot) return;
    unsigned long long acc = 0; const unsigned long long want = (tot * 99 + 99) / 100;
    for (unsigned i = 0; i <= FACT_PROBE_HARD + 1; i++) { acc += atomic_load_explicit(&g_fp_hist[i], memory_order_relaxed); if (acc >= want) { *p99 = i; break; } }
}
/* 读数（「程序累计」行）：结果带探查记录的程序里，走上探查键的 / 点名事实没被探查覆盖退回的。 */
static _Atomic unsigned long long g_n_probe_ok, g_n_probe_uncovered;
/* 计算阶段只走探查键（掩码数组没有它的位）。编号同阶段键的下标。 */
enum { FACT_ST_CS = 5 };
static const char *fact_stage_name(unsigned st) { return st == 0 ? "vs" : st == 1 ? "fs" : st == 2 ? "gs" : st == FACT_ST_CS ? "cs" : NULL; }
static int fact_stage_of(const char *s) { return !strcmp(s, "vs") ? 0 : !strcmp(s, "fs") ? 1 : !strcmp(s, "gs") ? 2 : !strcmp(s, "cs") ? FACT_ST_CS : -1; }

static unsigned fact_cache_stages(const struct s2a_input_identity *id) {
    return id->stage_mask == 1 ? 1 : id->stage_mask == 3 ? 2 : id->stage_mask == 7 ? 3 : 0;
}

static int fact_cache_shape(const struct s2a_input_identity *id) {
    const unsigned stages = fact_cache_stages(id);
    if (!stages) return 0;
    const int combined = (int)(stages * 32);
    if (id->texture_count < combined || (id->texture_count != combined && !fact_wide())) return 0;
    for (unsigned st = 0; st < stages; st++) for (unsigned slot = 0; slot < 32; slot++) {
        const struct s2a_compile_texture_src *t = &id->textures[st * 32 + slot];
        if (!t->stage || strcmp(t->stage, (const char *const[]){"vs", "fs", "gs"}[st]) ||
            t->handle != 8 + 2 * slot || t->cbuf_slot != -1 || t->separate || t->is_buffer) return 0;
        /* array_length is not a shape condition: for 1d/2d-array targets it carries the texture's layer count
         * (texture_facts.c LAYERS_COUNT), and the compiler never reads it from a fact (DirectGpuAccessor reads
         * SamplerType / IsBuffer / Normalized / Format through recorded queries only). A queried slot's whole fact,
         * array_length included, is still part of the masked key. Rejecting it here turned reuse off for every
         * program of a title that keeps a 2d-array texture in any of the 64 slots. */
    }
    /* After the complete table only high-slot direct facts are tolerated. Separate-table facts (cbuf 2), facts learned
     * from user constant buffers (cbuf >= 3) and buffer textures still send the whole identity down the exact path. */
    for (int i = combined; i < id->texture_count; i++) {
        const struct s2a_compile_texture_src *t = &id->textures[i];
        if (!t->stage || (strcmp(t->stage, "vs") && strcmp(t->stage, "fs") && strcmp(t->stage, "gs")) ||
            t->handle < 72 || t->handle > 86 || (t->handle & 1) || t->cbuf_slot != -1 || t->separate || t->is_buffer) return 0;
    }
    return 1;
}

/* A query whose arguments name a handle ("handle=N,cbufSlot=M") with N >= 72 reads outside the combined table. */
static int fact_args_high_handle(const char *args) {
    for (const char *p = args; (p = strstr(p, "handle=")) != NULL; p += 7)
        if ((p == args || p[-1] == ',') && strtoul(p + 7, NULL, 10) >= 72) return 1;
    return 0;
}

static int fact_cache_hash(const struct s2a_input_identity *id, const uint32_t mask[4], uint8_t out[32]) {
    struct s2a_input_identity selected = *id;
    struct s2a_compile_texture_src tex[96];
    struct s2a_compile_graphics_src graphics = *id->gfx;
    /* rt_count is native bookkeeping; the compiler receives all eight output
     * types, which remain in the identity regardless of attachment count. */
    graphics.rt_count = 0; selected.gfx = &graphics;
    // Active-stage UBO masks remain strict even when no query is recorded.
    // fill_facts already omits stages not submitted to the compiler.
    selected.texture_count = 0; selected.textures = tex;
    /* Only the complete combined table (stages * 32 <= 96 entries) is selectable: trailing high-slot facts never reach
     * a key, and indexing mask[i / 32] past the table would alias mask[3] (the constant-buffer use bits). */
    const int combined = (int)(fact_cache_stages(id) * 32);
    if (mask) for (int i = 0; i < id->texture_count && i < combined; i++)
        if (mask[i / 32] & (1u << (i % 32))) tex[selected.texture_count++] = id->textures[i];
    uint8_t encoded[S2A_INPUT_IDENTITY_MAX]; size_t n;
    if (s2a_input_identity_encode(&selected, encoded, sizeof encoded, &n)) return 0;
    sha256(encoded, n, out);
    return 1;
}

/* 探查键：基键的同一份编码，贴图事实只放「探查过的位置上本身份的那条事实」（按探查记录的顺序；同位置多条取第一条，同 FindTexture）。 */
static int fact_cache_hash_probe(const struct s2a_input_identity *id, const struct fact_probes *pr, uint8_t out[32]) {
    if (!pr || !pr->on || pr->n > FACT_PROBE_HARD) return 0;
    struct s2a_input_identity selected = *id;
    if (!fact_grow((void **)&t_fp_tex, &t_fp_tex_cap, pr->n ? pr->n : 1, sizeof *t_fp_tex)) return 0;
    struct s2a_compile_texture_src *tex = t_fp_tex;
    struct s2a_compile_graphics_src graphics = *id->gfx;
    graphics.rt_count = 0; selected.gfx = &graphics;
    selected.texture_count = 0; selected.textures = tex;
    for (unsigned k = 0; k < pr->n; k++) {
        const char *sn = fact_stage_name(pr->p[k].st);
        if (!sn) return 0;
        for (int i = 0; i < id->texture_count; i++) {
            const struct s2a_compile_texture_src *t = &id->textures[i];
            if (t->stage && !strcmp(t->stage, sn) && t->handle == pr->p[k].handle && t->cbuf_slot == pr->p[k].cb) {
                tex[selected.texture_count++] = *t; break;
            }
        }
    }
    uint8_t encoded[S2A_INPUT_IDENTITY_MAX]; size_t n;
    if (s2a_input_identity_encode(&selected, encoded, sizeof encoded, &n)) return 0;
    sha256(encoded, n, out);
    return 1;
}

static int fact_cache_mask(const uint8_t *bytes, size_t len, const struct rp_prog *pg, uint32_t mask[4], struct fact_probes *probes) {
    struct s2a_jv doc = {(const char *)bytes, len}, content, deps, v;
    char text[128];
    memset(mask, 0, 4 * sizeof *mask);
    if (probes) { probes->n = 0; probes->on = 0; probes->p = NULL; }
    if (s2a_jv_obj_find(doc, "content", &content) || s2a_jv_obj_find(content, "contract", &v) ||
        s2a_jv_str(v, text, sizeof text) ||
        (strcmp(text, "s2a-direct-program-content-v1") && strcmp(text, "s2a-direct-program-content-v2")) ||
        s2a_jv_obj_find(content, "dependencies", &deps) || !s2a_jv_is_array(deps)) return 0;
    /* v2 内容契约（分离采样器 / 常量采样器 / 整池绑定的程序，DirectShaderCompiler 按绑定新字段写 v2）只走探查键：
     * 多出的字段都是编译期从结果定的绑定，探查集合覆盖了结果依赖的全部贴图事实；位置掩码那条老路照旧只认 v1（12-12：
     * 真机分离表程序全是 v2，原先在这里整份拒收，探查记录一条都数不到）。 */
    const int contract_v2 = !strcmp(text, "s2a-direct-program-content-v2");
    /* 位置掩码这条路（没有探查记录的结果）的额外条件记在 pos_ok，探查键不看它：探查集合本身就是全部依赖。 */
    int pos_ok = !pg->is_compute;
    /* Reflected resource use is included even if a future translator elides a
     * redundant query. Indirect/array resources need a separate contract. */
    for (unsigned st = 0; st < 3; st++) for (unsigned i = 0; i < pg->nent[st]; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
        if (e->src_kind == NVN_RB_TEX) {
            if (e->count != 1 || e->src_reg >= 32 || e->src_reg2 != UINT16_MAX) pos_ok = 0;
            else mask[st] |= 1u << e->src_reg;
        } else if (e->src_kind == NVN_RB_TBUF || e->src_kind == NVN_RB_TBUFU || e->cls == NVN_GPU_RES_IMAGE || e->cls == NVN_GPU_RES_IMAGE_TBUF) pos_ok = 0;
    }
    unsigned npb = 0, ntf = 0; int pb_over = 0;   /* 探查 / 点名事实：线程内可增长缓冲（t_fp_pb / t_fp_tf），没有固定容量 */   /* texture-fact 来源点名的 (阶段, 句柄, cbuf)：探查键要求它们都在探查集合里 */
    /* Walk once: arr_item for every query would repeatedly scan long code-read
     * traces. No dependency string or game code is retained by this cache. */
    const char *p = s2a_jv_ws(deps.p + 1, deps.p + deps.n), *end = deps.p + deps.n;
    unsigned code_reads = 0;
    while (p < end && *p != ']') {
        const char *next;
        if (s2a_jv_scan(p, end, &next)) return 0;
        struct s2a_jv item = {p, (size_t)(next - p)};
        if (s2a_jv_obj_find(item, "method", &v) || s2a_jv_str(v, text, sizeof text)) return 0;
        if (!strcmp(text, "GetCode")) code_reads++;
        if (!strcmp(text, "QueryConstantBufferUse")) {
            if (s2a_jv_obj_find(item, "arguments", &v) || s2a_jv_str(v, text, sizeof text)) return 0;
            int st = strncmp(text, "stage=", 6) ? -1 : fact_stage_of(text + 6);
            if (st < 0 || (st == FACT_ST_CS) != !!pg->is_compute) return 0;
            mask[3] |= 1u << st;
        }
        /* The compile named a handle outside the combined table (found or unbound). High-slot facts are in no key, so such a
         * program must not be reused for identities that differ in them; it keeps the exact identity path. */
        if (fact_wide() && !s2a_jv_obj_find(item, "arguments", &v) && !s2a_jv_str(v, text, sizeof text) &&
            fact_args_high_handle(text)) pos_ok = 0;
        if (s2a_jv_obj_find(item, "source", &v) || s2a_jv_str(v, text, sizeof text)) return 0;
        if (!strncmp(text, "texture-probe:", 14)) {
            char stage[3]; long long handle; int cb, consumed = 0;
            if (sscanf(text + 14, "%2[^:]:%lld:%d%n", stage, &handle, &cb, &consumed) != 3 || text[14 + consumed] ||
                handle < 0 || handle > 0xffffffffLL || cb < -1) return 0;
            int st = fact_stage_of(stage);
            if (st < 0 || (st == FACT_ST_CS) != !!pg->is_compute) return 0;
            if (npb < g_fact_probe_hard && fact_grow((void **)&t_fp_pb, &t_fp_pb_cap, npb + 1, sizeof *t_fp_pb)) t_fp_pb[npb++] = (struct fact_probe){(uint32_t)handle, (int32_t)cb, (uint8_t)st};
            else pb_over = 1;
        } else if (!strncmp(text, "texture-fact:", 13)) {
            char stage[3]; long long handle; int cb, consumed = 0;
            if (sscanf(text + 13, "%2[^:]:%lld:%d%n", stage, &handle, &cb, &consumed) != 3 || text[13 + consumed] ||
                handle < 0 || handle > 0xffffffffLL) return 0;
            int st = fact_stage_of(stage);
            if (st < 0 || (st == FACT_ST_CS) != !!pg->is_compute) return 0;
            /* 同一条事实被读几次就记几条（真机一支计算程序 5286 条、只有 5 个位置）：只留不同的位置，重复的不占硬顶。 */
            unsigned dup = 0;
            while (dup < ntf && !(t_fp_tf[dup].st == st && t_fp_tf[dup].handle == (uint32_t)handle && t_fp_tf[dup].cb == cb)) dup++;
            if (dup < ntf) { }
            else if (ntf < g_fact_probe_hard && fact_grow((void **)&t_fp_tf, &t_fp_tf_cap, ntf + 1, sizeof *t_fp_tf)) t_fp_tf[ntf++] = (struct fact_probe){(uint32_t)handle, (int32_t)cb, (uint8_t)st};
            else pb_over = 1;
            if (st == FACT_ST_CS || (cb != -1 && cb != 2) || handle < 8 || handle > 70 || (handle & 1)) pos_ok = 0;
            else mask[st] |= 1u << ((handle - 8) / 2);
        } else if (fact_wide() && !strcmp(text, "request:requiresLinkedVaryingInterface")) {
            /* QueryHostRequiresLinkedVaryingInterface: the request flag is part of the identity (version byte 5), hence of the
             * base key and every masked key, so a hit carries the same value. Other request:* sources need their own contract. */
        } else if (pg->is_compute && !strcmp(text, "computeState")) {
            /* 局部尺寸 / 共享内存 / 局部内存都从控制段解出，控制段随源内容摘要在基键里。 */
        } else if (strncmp(text, "code:sha256:", 12) && strncmp(text, "c1:sha256:", 10) &&
                   strncmp(text, "profile:", 8) && strncmp(text, "direct-v1:", 10) &&
                   strcmp(text, "graphicsState") && strcmp(text, "transformFeedbackEnabled") &&
                   strcmp(text, "binding-allocator") && strcmp(text, "translator") && strcmp(text, "unbound") &&
                   strcmp(text, "translator:phi-see-through (same as dmsh_xlate)") &&   /* QueryBindlessPhiSeeThrough: constant true */
                   strcmp(text, "texture-pool-capacity") && strcmp(text, "sampler-pool-capacity") &&
                   strcmp(text, "first-version-four-sets") && strcmp(text, "first-version-no-transform-feedback")) {
            /* A new source needs an explicit identity contract before reuse. */
            return 0;
        }
        p = s2a_jv_ws(next, end);
        if (p < end && *p == ',') p = s2a_jv_ws(p + 1, end);
        else if (p >= end || *p != ']') return 0;
    }
    if (!code_reads || p >= end || *p != ']') return 0;
    /* 探查键：结果带探查记录（新编译器），点名的事实位置都被探查过、没超容量。旧结果（没有探查记录）照位置掩码老路。 */
    if (probes && npb) atomic_fetch_add_explicit(&g_fp_hist[npb > FACT_PROBE_HARD ? FACT_PROBE_HARD + 1 : npb], 1, memory_order_relaxed);
    if (probes && npb && pb_over) {   /* 超硬顶（或内存不够）：打红计数，整程序不进复用（不悄悄退回位置掩码） */
        const unsigned long long k = atomic_fetch_add_explicit(&g_n_probe_hard, 1, memory_order_relaxed);
        if (k < 4) { char m[160]; snprintf(m, sizeof m, "事实复用：一个程序的探查记录超过硬顶 %u 条（或内存不够），整程序不进复用（本局第 %llu 个）", g_fact_probe_hard, k + 1); nvn_plat_log(NVN_PLAT_LOG_RED, "shader", m); }
        return 0;
    }
    if (probes && npb && !pb_over) {
        int covered = 1;
        for (unsigned i = 0; i < ntf && covered; i++) {
            int f = 0;
            for (unsigned k = 0; k < npb && !f; k++) f = t_fp_pb[k].st == t_fp_tf[i].st && t_fp_pb[k].handle == t_fp_tf[i].handle && t_fp_pb[k].cb == t_fp_tf[i].cb;
            covered = f;
        }
        if (!covered) atomic_fetch_add_explicit(&g_n_probe_uncovered, 1, memory_order_relaxed);
        if (covered) {
            atomic_fetch_add_explicit(&g_n_probe_ok, 1, memory_order_relaxed);
            struct fact_probe *keep = fact_arena_alloc(npb * sizeof *keep);
            if (keep) { memcpy(keep, t_fp_pb, npb * sizeof *keep); probes->p = keep; probes->n = (uint16_t)npb; probes->on = 1; return 1; }
        }
    }
    if (contract_v2) { return 0; }   /* v2 没走上探查键：位置掩码不认 v2 */
    return pos_ok;
}

/* 出包预编库程序（lib_sourced）没有编译依赖记录，掩码取它的反射绑定：库件命中的两道核对——
 * lib_sampled_numeric（按反射出的贴图绑定读该槽格式）与 lib_outputs_ok（读 gfx 输出类型，在基键里；写掩码不在基键里，
 * resolve_slow 对每次返回的库件按本次事实重核，事实复用命中也过这一道）——读的贴图事实只在反射出的组合表槽上。
 * 所以掩码 = 反射出的组合表槽，规则与 fact_cache_mask 的反射段一致；核对会读到组合表之外的绑定（贴图缓冲、用户常量缓冲句柄、
 * 整池、数组、图像）一律不收。调用方只在两道核对都过之后登记，同掩码键的下一个身份反射槽事实逐字节相同，取样核对结论必然相同
 * （numeric_checked 记在程序上，复用时不重核）。走位置掩码键：探查记录为空，要求事实表形状合格（fact_cache_keep_mask）。
 * 调试开关 nvk_fact_lib=0 关。 */
static int fact_cache_mask_lib(const struct rp_prog *pg, uint32_t mask[4]) {
    memset(mask, 0, 4 * sizeof *mask);
    if (!pg->lib_sourced || pg->is_compute) return 0;
    for (unsigned st = 0; st < 3; st++) for (unsigned i = 0; i < pg->nent[st]; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
        if (e->src_kind == NVN_RB_TEX) {
            if (e->count != 1 || e->src_reg >= 32 || e->src_reg2 != UINT16_MAX) return 0;
            mask[st] |= 1u << e->src_reg;
        } else if (e->src_kind == NVN_RB_TBUF || e->src_kind == NVN_RB_TEXU || e->src_kind == NVN_RB_TBUFU ||
                   e->src_kind == NVN_RB_TEXP || e->src_kind == NVN_RB_SAMPP ||
                   e->cls == NVN_GPU_RES_IMAGE || e->cls == NVN_GPU_RES_IMAGE_TBUF) return 0;
    }
    return 1;
}

struct fact_variant {
    struct fact_variant *next;
    const struct rp_prog *prog;
    uint32_t mask[4];
    struct fact_probes probes;   /* on = 1：探查键（不看形状）；0：位置掩码键（要求形状合格） */
    uint8_t key[32];
};
static int fact_cache_key(const struct s2a_input_identity *id, const uint32_t mask[4], const struct fact_probes *pr, uint8_t out[32]) {
    return pr && pr->on ? fact_cache_hash_probe(id, pr, out) : fact_cache_hash(id, mask, out);
}
static nvn_hmap g_fact_variants = {.klen = 32};
/* Exact aliases are non-owning; only g_progs releases backend programs. */
static nvn_hmap g_fact_aliases = {.klen = 32};

/* shape_ok：本身份的贴图事实表形状合格（fact_cache_shape）——只有位置掩码变体要它；探查变体不看形状。 */
static const struct rp_prog *fact_cache_find(const struct s2a_input_identity *id, const uint8_t base[32], int shape_ok) {
    for (struct fact_variant *v = nvn_hm_get(&g_fact_variants, base); v; v = v->next) {
        uint8_t key[32];
        if (!v->probes.on && !shape_ok) continue;
        if (fact_cache_key(id, v->mask, &v->probes, key) && !memcmp(key, v->key, 32)) {
            return v->prog;
        }
    }
    return NULL;
}

/* Mask already computed from the result bytes (the caller may have freed them). */
static void fact_cache_keep_mask(const struct s2a_input_identity *id, const uint8_t base[32],
                                 const uint32_t mask[4], const struct fact_probes *pr, int shape_ok, const struct rp_prog *pg) {
    if (!(pr && pr->on) && !shape_ok) return;   /* 位置掩码只对形状合格的事实表成立 */
    struct fact_variant *v = calloc(1, sizeof *v);
    if (!v) return;
    if (!fact_cache_key(id, mask, pr, v->key)) { free(v); return; }
    memcpy(v->mask, mask, sizeof v->mask); v->prog = pg;
    if (pr) v->probes = *pr;   /* p 指向会话级只增区，随 fact_cache_reset 释放 */
    v->next = nvn_hm_get(&g_fact_variants, base);
    nvn_hm_put(&g_fact_variants, base, v);
}

/* 已算好键的登记（预热带发布的程序，键在后台算好、由提交线程入表）。 */
static void fact_cache_put(const uint8_t base[32], const uint8_t key[32], const uint32_t mask[4],
                           const struct fact_probes *pr, const struct rp_prog *pg) {
    struct fact_variant *v = calloc(1, sizeof *v);
    if (!v) return;
    memcpy(v->key, key, 32); memcpy(v->mask, mask, sizeof v->mask); v->prog = pg;
    if (pr) v->probes = *pr;
    v->next = nvn_hm_get(&g_fact_variants, base);
    nvn_hm_put(&g_fact_variants, base, v);
}

static void fact_cache_reset(void) {
    for (uint32_t i = 0; i < g_fact_variants.cap; i++) {
        struct fact_variant *v = nvn_hm_val_at(&g_fact_variants, i);
        while (v) { struct fact_variant *next = v->next; free(v); v = next; }
    }
    free(g_fact_variants.slots); nvn_hm_init(&g_fact_variants, 32);
    free(g_fact_aliases.slots); nvn_hm_init(&g_fact_aliases, 32);
    fact_arena_reset();
}
