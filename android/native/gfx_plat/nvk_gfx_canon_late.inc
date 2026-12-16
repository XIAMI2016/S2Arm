// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// Keep one immutable snapshot for both the receipt and parsing. A missing
// companion leaves the revision's original receipt domain untouched.
static char *canon_late_read(int fd, size_t *bytes) {
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || st.st_size > (128 << 20)) return NULL;
    *bytes = (size_t)st.st_size;
    char *data = malloc(*bytes);
    if (!data) return NULL;
    size_t n = 0;
    while (n < *bytes) {
        ssize_t got = read(fd, data + n, *bytes - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += (size_t)got;
    }
    char extra;
    if (n == *bytes && read(fd, &extra, 1) == 0) return data;
    free(data);
    return NULL;
}

static void canon_late_mark(uint8_t mark[32], const char *data, size_t bytes) {
    static const char domain[] = "nvk-libpack-gfx-canon-v5/pso_late.tsv";
    s2a_sha256 sha;
    uint8_t tables_sha256[32];
    s2a_sha256_init(&sha);
    s2a_sha256_update(&sha, data, bytes);
    s2a_sha256_final(&sha, tables_sha256);
    s2a_sha256_init(&sha);
    s2a_sha256_update(&sha, domain, sizeof domain);
    s2a_sha256_update(&sha, mark, 32);
    s2a_sha256_update(&sha, tables_sha256, sizeof tables_sha256);
    s2a_sha256_final(&sha, mark);
}

static void canon_late_invalid(struct nvk_gfx_warm_plan *p) {
    p->late.status = LATE_INVALID;
    p->mark_dir[0] = 0;
    nvn_plat_log(NVN_PLAT_LOG_RED, "warm", "libpack_gfx_canon invalid pso_late.tsv, warming base tables only");
}

struct canon_late_key {
    struct canon_recipe_key recipe;
    uint8_t depth, stencil;
};

// The base table accepts mixed Metal records. Only the companion is R-only.
// Roll back every appended pair and link on error, even after a valid prefix.
static int canon_late_parse(struct nvk_gfx_warm_plan *p, nvn_hmap *pairs, const char *data, size_t bytes) {
    const size_t base_count = p->count;
    struct canon_late *l = &p->late;
    nvn_hmap keys, masks;
    nvn_hm_init(&keys, sizeof(struct canon_late_key));
    nvn_hm_init(&masks, 8);
    size_t capacity = 0;
    const char *end = data + bytes;
    int ok = 0;
    while (data < end && !canon_stopping(p)) {
        const char *nl = memchr(data, '\n', (size_t)(end - data));
        size_t len = (size_t)((nl ? nl : end) - data);
        if (len && data[len - 1] == '\r') --len;
        uint8_t stage[2][8];
        struct canon_recipe_hint hint;
        if (canon_decode_row(data, len, stage, &hint, 1) != CANON_ROW_RECIPE) goto done;
        data = nl ? nl + 1 : end;
        if (!hint.dfmt) {
            ++l->no_depth;
            continue;
        }
        const uint32_t pair = canon_pair_add(p, pairs, stage);
        if (!pair) goto done;
        if (hint.inst_locs) hint.inst_locs &= canon_vertex_mask(p->lp, &masks, stage[0]);
        struct canon_late_key key;
        memset(&key, 0, sizeof key);
        key.depth = hint.dfmt;
        key.stencil = hint.sfmt;
        key.recipe.pair = pair;
        key.recipe.inst_locs = hint.inst_locs;
        key.recipe.nan_guard = canon_nan_guard_slots(&hint);
        canon_blend_key(&key.recipe, &hint);
        if (nvn_hm_get(&keys, &key)) continue;
        if (l->count == capacity) {
            capacity = capacity ? 2 * capacity : 128;
            struct canon_recipe *next = realloc(l->recipes, capacity * sizeof *next);
            if (!next) goto done;
            l->recipes = next;
        }
        struct canon_pair *group = &p->pairs[pair - 1];
        l->recipes[l->count++] = (struct canon_recipe){.hint = hint};
        if (group->late_last)
            l->recipes[group->late_last - 1].next = (uint32_t)l->count;
        else
            group->late_first = (uint32_t)l->count;
        group->late_last = (uint32_t)l->count;
        nvn_hm_put(&keys, &key, l);
    }
    // Valid rows without depth are deterministic skips, including an all-skip table.
    ok = data == end && (l->count || l->no_depth);
done:
    free(masks.slots);
    free(keys.slots);
    if (!ok) {
        // The caller discards the pair index immediately after this final input.
        p->count = base_count;
        for (size_t i = 0; i < base_count; ++i) p->pairs[i].late_first = p->pairs[i].late_last = 0;
        free(l->recipes);
        l->recipes = NULL;
        l->count = 0;
    }
    return ok;
}

// Admission is best effort: live driver size may change between measurements.
// The hard payload limit and the complete-snapshot receipt remain independent.
// Count the union of parallel late work, excluding gaps between pairs.
static pthread_mutex_t canon_late_mu = PTHREAD_MUTEX_INITIALIZER;
static const uint64_t canon_late_limit_ns = 60000000000ull;

// Called under canon_late_mu. Even the last job can cross the limit with
// no remaining candidates to charge. Warn once and withhold the receipt.
static void canon_late_check_time(struct canon_late *l, uint64_t now) {
    if (!l->timed_out && l->wall_ns + (l->active ? now - l->start : 0) >= canon_late_limit_ns) {
        l->timed_out = 1;
        nvn_plat_log(NVN_PLAT_LOG_RED, "warm", "libpack_gfx_canon late_time_limit_s=60 reached, admission closed");
    }
}

static int canon_late_admit(struct nvk_gfx_warm_plan *p) {
    struct canon_late *l = &p->late;
    pthread_mutex_lock(&canon_late_mu);
    uint64_t now = now_ns();
    canon_late_check_time(l, now);
    int admitted = !l->cache_full && !l->timed_out;
    if (l->cache_full)
        ++l->cache_full;
    else if (l->timed_out)
        ++l->budget_time;
    else if (!l->active++)
        l->start = now;
    pthread_mutex_unlock(&canon_late_mu);
    return admitted;
}

static void canon_late_leave(struct canon_late *l, int cache_full) {
    pthread_mutex_lock(&canon_late_mu);
    uint64_t now = now_ns();
    if (!--l->active) l->wall_ns += now - l->start;
    if (cache_full) ++l->cache_full;
    canon_late_check_time(l, now);
    pthread_mutex_unlock(&canon_late_mu);
}

static void canon_late_build(struct nvk_gfx_warm_plan *p, const struct canon_pair *pair,
                             const nvn_gpu_pipe_desc *base, uint32_t color_out_mask) {
    struct canon_late *l = &p->late;
    for (uint32_t i = pair->late_first; i; i = l->recipes[i - 1].next) {
        if (l->stopped || canon_stopping(p)) {
            ++l->stopped;
            continue;
        }
        if (!canon_late_admit(p)) continue;
        struct nvk_driver_cache_status cache = {0};
        // Leave 1/8 of the persistence cap for in-flight and runtime work.
        if (!nvn_gpu_vk_pipe_cache_status(&cache, 1) || cache.epoch != p->before.epoch || cache.partial ||
            cache.live_bytes >= NVK_DRIVER_CACHE_LIMIT() - NVK_DRIVER_CACHE_LIMIT() / 8) {
            canon_late_leave(l, 1);
            continue;
        }
        nvn_gpu_pipe_desc d = *base;
        if (!canon_apply_hint(&d, &l->recipes[i - 1].hint, color_out_mask) || !d.dfmt) {
            ++l->unsupported;
            canon_late_leave(l, 0);
            continue;
        }
        d.ds = (ds_st){.dt = 1, .df = NVN_DEPTH_FUNC_LEQUAL};
        d.late_depth = 1;
        // The backend owns the FS safety check, guard specialization and
        // combined rewrite. Never install a speculative object for replay.
        if (canon_stopping(p))
            ++l->stopped;
        else {
            nvn_gpu_rc r = nvn_gpu_vk_gfx_warm_pipeline(&d, 0, NULL);
            if (r.code == NVN_GPU_E_STOPPED || canon_stopping(p))
                ++l->stopped;
            else if (nvn_gpu_ok(r))
                ++l->compiled;
            else if (r.code == NVN_GPU_E_UNSUPPORTED || r.code == NVN_GPU_E_LAYOUT)
                ++l->unsupported;
            else
                ++l->failed;
        }
        canon_late_leave(l, 0);
    }
}

static size_t canon_late_remaining(const struct canon_late *l) {
    size_t done = l->compiled + l->unsupported + l->pair_unavailable + l->failed + l->stopped + l->budget_time +
                  l->cache_full;
    return done < l->count ? l->count - done : 0;
}
