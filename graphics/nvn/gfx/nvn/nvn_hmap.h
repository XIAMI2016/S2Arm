// Open-addressing hash table from fixed-length byte keys -> pointers (linear probing + backward shift on deletion, no tombstones).
// The replay hot path uses it instead of NSDictionary: keys are not boxed, no allocation, a lookup does only one hash + memcmp.
// No locking: callers protect it with their own locks. Ownership of values belongs to the caller (put / del return the replaced / deleted old value). Unit test tests/t_hmap.c.
// 槽位是 AoS：key 与 value 在同一个 stride 里（value 对齐到指针宽度），一次探测只碰一条 cache line；线性探测的相邻槽也在附近。
// 控制字节（ctrl）：同一块分配里、槽数组之后再放 cap 个字节，ctrl[i] = 0 表示空槽，否则 = 0x80 | 哈希高 7 位（标签）。
//   判空和逐槽探测只读 ctrl（一条 cache line 64 槽），标签相等才去读同槽的 key / value——未命中的探测链不再逐槽读 16+ 字节的槽。
//   契约不变：value == NULL ⇔ 空槽 ⇔ ctrl == 0；所有写槽路径（put / del 回移 / grow / clear / val_set）同步维护 ctrl。
//   free(m->slots) 连同 ctrl 一起释放：调用方现有的 free(x.slots); nvn_hm_init(...) 写法不变。
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t *slots; uint32_t klen, cap, n; uint8_t *ctrl; } nvn_hmap;   // slots[i] 里：key 在 0，value 在 stride - sizeof(void*)；ctrl = slots + cap * stride

static inline uint32_t nvn_hm_stride(uint32_t klen) {
    const uint32_t a = (uint32_t)sizeof(void *);
    return (klen + a - 1) / a * a + a;
}
static inline uint64_t nvn_hm_mix(uint64_t h, const uint8_t *p) {
    uint64_t w; memcpy(&w, p, 8);
    h = (h ^ w) * 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}
static inline uint64_t nvn_hm_hash(const void *k, uint32_t len) {
    const uint8_t *p = k; uint64_t h = 0x9e3779b97f4a7c15ull ^ len;
    if (len == 8) {
        // 8 字节键（序号、地址）直接混一个字。16 字节走下面的循环：结果相同，
        // 而且不把 p + 8 写成常量偏移——GCC 13 在 8 字节键的调用点会把它当越界读报 -Warray-bounds。
        h = nvn_hm_mix(h, p);
    } else {
        // 长键按组读数，仍逐个 64 位字按原顺序混合，尾部不越过键的末端。
        for (; len >= 64; p += 64, len -= 64)
            for (unsigned i = 0; i < 64; i += 8) h = nvn_hm_mix(h, p + i);
        for (; len >= 8; p += 8, len -= 8) h = nvn_hm_mix(h, p);
        if (len) { uint64_t w = 0; memcpy(&w, p, len); h = (h ^ w) * 0xff51afd7ed558ccdull; }
    }
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull; h ^= h >> 33;
    return h;
}
// 占用槽的控制字节：最高位恒 1（与空槽 0 区分），低 7 位取哈希高位（槽号用的是低位，两者独立）
static inline uint8_t nvn_hm_tag(uint64_t h) { return (uint8_t)(0x80u | (uint32_t)(h >> 57)); }
static inline uint8_t *nvn_hm_key_at(nvn_hmap *m, uint32_t i) { return m->slots + (size_t)i * nvn_hm_stride(m->klen); }
static inline const uint8_t *nvn_hm_key_at_c(const nvn_hmap *m, uint32_t i) { return m->slots + (size_t)i * nvn_hm_stride(m->klen); }
static inline void *nvn_hm_val_at(const nvn_hmap *m, uint32_t i) {
    void *v; memcpy(&v, m->slots + (size_t)i * nvn_hm_stride(m->klen) + nvn_hm_stride(m->klen) - sizeof v, sizeof v); return v;
}
// 控制字节跟着值走：写 NULL 即空槽（ctrl 清 0），写非空按槽里的键重算标签
static inline void nvn_hm_val_set(nvn_hmap *m, uint32_t i, void *v) {
    uint8_t *s = m->slots + (size_t)i * nvn_hm_stride(m->klen);
    memcpy(s + nvn_hm_stride(m->klen) - sizeof v, &v, sizeof v);
    m->ctrl[i] = v ? nvn_hm_tag(nvn_hm_hash(s, m->klen)) : 0;
}
static inline void nvn_hm_init(nvn_hmap *m, uint32_t klen) { memset(m, 0, sizeof *m); m->klen = klen; }
// 仅供下方 get_and_mark 在同一调用内传递。槽号、探测链和键比较都由各表独立处理。
typedef struct { uint32_t len; uint64_t h; } nvn_hm_digest;
static inline void *nvn_hm_get_prehashed(const nvn_hmap *m, const void *k, const nvn_hm_digest *hash) {
    if (!m->n || (hash && hash->len != m->klen)) return NULL;
    const uint32_t stride = nvn_hm_stride(m->klen), mask = m->cap - 1;
    // 8 字节键（序号、活序号、幽灵、视图缓存、计算管线表，每次绘制查好几次）：按一个字比较，不调 memcmp（照 the reference port「Hash-table lookups of 8-byte keys」，MIT：
    //   M4 Pro 上 3000 项表 6000 万次查找 5.9 → 1.5 ns / 次）。哈希、探测顺序和答案不变
    if (m->klen == 8) {
        uint64_t kw; memcpy(&kw, k, 8);
        const uint64_t h = hash ? hash->h : nvn_hm_hash(k, 8); const uint8_t tag = nvn_hm_tag(h);
        for (uint32_t i = (uint32_t)h & mask;; i = (i + 1) & mask) {
            const uint8_t c = m->ctrl[i];
            if (!c) return NULL;
            if (c != tag) continue;
            const uint8_t *s = m->slots + (size_t)i * stride;
            uint64_t w; memcpy(&w, s, 8);
            if (w == kw) { void *v; memcpy(&v, s + stride - sizeof v, sizeof v); return v; }
        }
    }
    const uint64_t h = hash ? hash->h : nvn_hm_hash(k, m->klen); const uint8_t tag = nvn_hm_tag(h);
    for (uint32_t i = (uint32_t)h & mask;; i = (i + 1) & mask) {
        const uint8_t c = m->ctrl[i];
        if (!c) return NULL;
        if (c != tag) continue;
        const uint8_t *s = m->slots + (size_t)i * stride;
        if (!memcmp(s, k, m->klen)) { void *v; memcpy(&v, s + stride - sizeof v, sizeof v); return v; }
    }
}
static inline void *nvn_hm_get(const nvn_hmap *m, const void *k) {
    return nvn_hm_get_prehashed(m, k, NULL);
}
static inline void nvn_hm_grow(nvn_hmap *m) {
    nvn_hmap o = *m;
    const uint32_t stride = nvn_hm_stride(m->klen);
    m->cap = o.cap ? o.cap * 2 : 64; m->n = 0;
    m->slots = calloc(1, (size_t)m->cap * stride + m->cap);   // 槽 + 尾部控制字节，一块分配
    if (!m->slots) abort();
    m->ctrl = m->slots + (size_t)m->cap * stride;
    const uint32_t mask = m->cap - 1;
    for (uint32_t i = 0; i < o.cap; i++) {
        if (!o.ctrl[i]) continue;
        const uint8_t *s = o.slots + (size_t)i * stride;
        const uint64_t h = nvn_hm_hash(s, m->klen);
        uint32_t j = (uint32_t)h & mask;
        while (m->ctrl[j]) j = (j + 1) & mask;   // 旧表里的键两两不同：按 put 的探测顺序放进第一个空槽，不必再比键
        memcpy(m->slots + (size_t)j * stride, s, stride);
        m->ctrl[j] = nvn_hm_tag(h);
        m->n++;
    }
    free(o.slots);
}
// v must not be NULL; returns the old value for the same key (NULL if none)
static inline void *nvn_hm_put_hashed(nvn_hmap *m, const void *k, void *v, const nvn_hm_digest *hash) {
    if (hash && hash->len != m->klen) return NULL;
    if ((m->n + 1) * 4 > m->cap * 3) nvn_hm_grow(m);   // Load factor <= 3/4
    const uint32_t stride = nvn_hm_stride(m->klen), mask = m->cap - 1;
    const uint64_t h = hash ? hash->h : nvn_hm_hash(k, m->klen); const uint8_t tag = nvn_hm_tag(h);
    for (uint32_t i = (uint32_t)h & mask;; i = (i + 1) & mask) {
        const uint8_t c = m->ctrl[i];
        uint8_t *s = m->slots + (size_t)i * stride;
        if (!c) { memcpy(s, k, m->klen); memcpy(s + stride - sizeof v, &v, sizeof v); m->ctrl[i] = tag; m->n++; return NULL; }
        if (c == tag && !memcmp(s, k, m->klen)) { void *old; memcpy(&old, s + stride - sizeof old, sizeof old); memcpy(s + stride - sizeof v, &v, sizeof v); return old; }
    }
}
static inline void *nvn_hm_put(nvn_hmap *m, const void *k, void *v) {
    return nvn_hm_put_hashed(m, k, v, NULL);
}
// 查 src，命中才在另一张表 marks 写同一键的非空标记。参数不合约返回 0，不读键也不改表。
// 返回 1 时，*value 是 src 中的原值，未命中为 NULL。
static inline int nvn_hm_get_and_mark(const nvn_hmap *src, nvn_hmap *marks, const void *k,
                                      uint32_t len, void *mark, void **value) {
    *value = NULL;
    if (src == marks || !mark || src->klen != len || marks->klen != len) return 0;
    if (!src->n) return 1;
    const nvn_hm_digest hash = {len, nvn_hm_hash(k, len)};
    *value = nvn_hm_get_prehashed(src, k, &hash);
    if (*value) nvn_hm_put_hashed(marks, k, mark, &hash);
    return 1;
}
// After deletion, shift back later entries on the same probe chain to fill the hole, so that a lookup can stop at the first empty slot
static inline void *nvn_hm_del(nvn_hmap *m, const void *k) {
    if (!m->n) return NULL;
    const uint32_t stride = nvn_hm_stride(m->klen), mask = m->cap - 1;
    const uint64_t h = nvn_hm_hash(k, m->klen); const uint8_t tag = nvn_hm_tag(h);
    uint32_t i = (uint32_t)h & mask;
    for (;; i = (i + 1) & mask) {   // k 可能指向表内的键（如 nvn_hm_del(h, nvn_hm_key_at(h, i))）：只在下面回移之前用它
        const uint8_t c = m->ctrl[i];
        if (!c) return NULL;
        if (c == tag && !memcmp(m->slots + (size_t)i * stride, k, m->klen)) break;
    }
    void *old = nvn_hm_val_at(m, i);
    for (uint32_t j = i;;) {
        nvn_hm_val_set(m, i, NULL);
        for (;;) {
            j = (j + 1) & mask;
            if (!m->ctrl[j]) { m->n--; return old; }
            uint32_t hj = (uint32_t)nvn_hm_hash(m->slots + (size_t)j * stride, m->klen) & mask;
            if (i <= j ? (i < hj && hj <= j) : (i < hj || hj <= j)) continue;   // Ideal position is within (i, j]: cannot move forward
            break;
        }
        memcpy(m->slots + (size_t)i * stride, m->slots + (size_t)j * stride, stride);
        m->ctrl[i] = m->ctrl[j];
        i = j;
    }
}
// Clear; when rel is non-null, call it once for each value (releasing ownership)
static inline void nvn_hm_clear(nvn_hmap *m, void (*rel)(void *)) {
    for (uint32_t i = 0; i < m->cap; i++) {
        void *v = nvn_hm_val_at(m, i);
        if (v) { if (rel) rel(v); nvn_hm_val_set(m, i, NULL); }
    }
    m->n = 0;
}
