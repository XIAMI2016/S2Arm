// nvn_hmap（graphics/nvn/gfx/nvn/nvn_hmap.h）对拍：8 字节键（10-29 起 nvn_hm_get 走按字比较的快路）和 20 字节键，随机 put / 覆盖 / del / clear，
//   每步后对全部候选键查 get，与朴素模型（线性数组：有没有、值是多少）逐个比。期望不依赖被测实现：模型只做数组查找。
//   控制字节（ctrl）：每一步操作后全表逐槽校验「ctrl 非 0 ⇔ value 非空」且占用槽的 ctrl = 0x80 | 该槽键哈希的高 7 位（删除回移、扩容、清空都在随机序列里）；
//   另测调用方直接 nvn_hm_val_set 写 NULL / 改值（nvk_shader 收尾去重、nvn_mtl 换别名对象的真实写法）后 ctrl 仍一致。
//   另测 8 字节键的「连续序号」形态（贴图序号集合 g_cpu_tex 的真实用法）：6442 个连续序号进表，100 万次查不在表里的序号全部未命中
#include "../gfx/nvn/nvn_hmap.h"
#include <stdio.h>

enum { NK = 512 };
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; if (fails < 20) { printf("✗ "); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// 逐槽核 ctrl 与 value：期望只用「value 非空 ⇔ 占用」的对外契约 + 文档规定的标签公式（哈希函数本身不在本次改动内）
static uint64_t ctrl_checks;
static void check_ctrl(const nvn_hmap *m, const char *where, uint32_t klen) {
    uint32_t occ = 0;
    for (uint32_t i = 0; i < m->cap; i++) {
        const void *v = nvn_hm_val_at(m, i); const uint8_t c = m->ctrl[i];
        CHECK((c != 0) == (v != NULL), "klen %u %s：槽 %u ctrl=%#x 而 value %s", klen, where, i, c, v ? "非空" : "为空");
        if (v) { occ++; const uint8_t want = (uint8_t)(0x80u | (uint32_t)(nvn_hm_hash(nvn_hm_key_at_c(m, i), m->klen) >> 57)); CHECK(c == want, "klen %u %s：槽 %u 标签 %#x ≠ 键哈希高位 %#x", klen, where, i, c, want); }
    }
    CHECK(occ == m->n, "klen %u %s：占用槽 %u ≠ n %u", klen, where, occ, m->n);
    ctrl_checks++;
}

static uint64_t rng = 0x243f6a8885a308d3ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void run(uint32_t klen) {
    static uint8_t keys[NK][32]; static void *model[NK];
    for (int i = 0; i < NK; i++) { for (uint32_t b = 0; b < klen; b++) keys[i][b] = (uint8_t)rnd(); model[i] = NULL; }
    for (int i = 1; i < NK; i++) if (!memcmp(keys[i], keys[i - 1], klen)) keys[i][0] ^= 0x5a;   // 防随机撞键（撞了模型就不对）
    nvn_hmap m; nvn_hm_init(&m, klen); uint64_t steps = 0;
    for (int round = 0; round < 40; round++) {
        for (int op = 0; op < 400; op++, steps++) {
            int k = (int)(rnd() % NK); uint64_t r = rnd() % 10;
            if (r < 6) { void *v = (void *)(uintptr_t)(rnd() | 1); void *old = nvn_hm_put(&m, keys[k], v); CHECK(old == model[k], "klen %u put 旧值不符（键 %d）", klen, k); model[k] = v; check_ctrl(&m, "put 后", klen); }
            else { void *old = nvn_hm_del(&m, keys[k]); CHECK(old == model[k], "klen %u del 旧值不符（键 %d）", klen, k); model[k] = NULL; check_ctrl(&m, "del 后", klen); }
            if (fails) { free(m.slots); printf("  klen %u：第 %llu 步起表已不一致，停止本组（坏表继续探测可能死循环）\n", klen, (unsigned long long)steps); return; }
        }
        uint32_t n = 0;
        for (int k = 0; k < NK; k++) { CHECK(nvn_hm_get(&m, keys[k]) == model[k], "klen %u 第 %d 轮 get 不符（键 %d）", klen, round, k); n += model[k] != NULL; }
        CHECK(m.n == n, "klen %u 第 %d 轮项数 %u ≠ 模型 %u", klen, round, m.n, n);
        // 槽位布局：每个占用槽的 key / value 都能和模型对上，且每个模型项恰好出现一次（值偏移、扩容搬值、删除清值走错都会红）
        static uint8_t seen[NK]; memset(seen, 0, sizeof seen); uint32_t occ = 0;
        for (uint32_t i = 0; i < m.cap; i++) {
            void *v = nvn_hm_val_at(&m, i); if (!v) continue;
            occ++; int k = 0;
            for (; k < NK; k++) if (!memcmp(nvn_hm_key_at_c(&m, i), keys[k], klen)) break;
            CHECK(k < NK, "klen %u 第 %d 轮槽 %u 的键不在候选集里", klen, round, i);
            if (k < NK) { CHECK(!seen[k], "klen %u 第 %d 轮键 %d 占了多个槽", klen, round, k); seen[k] = 1; CHECK(v == model[k], "klen %u 第 %d 轮槽 %u 的值不符（键 %d）", klen, round, i, k); }
        }
        CHECK(occ == n, "klen %u 第 %d 轮占用槽 %u ≠ 模型 %u", klen, round, occ, n);
        for (int k = 0; k < NK; k++) CHECK(seen[k] == (model[k] != NULL), "klen %u 第 %d 轮键 %d 漏槽", klen, round, k);
        if (round == 20) { nvn_hm_clear(&m, NULL); for (int k = 0; k < NK; k++) model[k] = NULL; check_ctrl(&m, "clear 后", klen); }
    }
    // 调用方直接写槽：改值（非空 → 非空）后 get 拿到新值；写 NULL（不回移，收尾去重的用法）后该槽 ctrl 清 0
    uint32_t vs_new = 0, vs_null = 0;
    for (uint32_t i = 0; i < m.cap; i++) if (nvn_hm_val_at(&m, i)) {
        void *nv = (void *)(uintptr_t)((uintptr_t)nvn_hm_val_at(&m, i) + 2); nvn_hm_val_set(&m, i, nv);
        CHECK(nvn_hm_get(&m, nvn_hm_key_at_c(&m, i)) == nv, "klen %u val_set 改值后 get 不是新值（槽 %u）", klen, i); vs_new++;
    }
    check_ctrl(&m, "val_set 改值后", klen);
    for (uint32_t i = 0; i < m.cap; i += 2) if (nvn_hm_val_at(&m, i)) { nvn_hm_val_set(&m, i, NULL); m.n--; vs_null++; }
    check_ctrl(&m, "val_set 写 NULL 后", klen);
    CHECK(vs_new > 0 && vs_null > 0, "klen %u val_set 段没覆盖到（改值 %u、写 NULL %u）", klen, vs_new, vs_null);
    free(m.slots);
    printf("  klen %u：%llu 步随机 put / del + 每轮全键对拍；ctrl 全表校验累计 %llu 次（cap %u）\n", klen, (unsigned long long)steps, (unsigned long long)ctrl_checks, m.cap);
}

// 共用散列只适用于相同键长。用低 6 位和标签相同的两个键，迫使两表各自走探测链。
static void shared_probe(void) {
    nvn_hmap src, marks, other;
    nvn_hm_init(&src, 8); nvn_hm_init(&marks, 8); nvn_hm_init(&other, 4);
    uint64_t seen[64 * 128] = {0}, a = 0, b = 0;
    for (uint64_t i = 1; i <= 64 * 128 + 1; i++) {
        uint64_t h = nvn_hm_hash(&i, sizeof i);
        unsigned ix = (unsigned)(h & 63) * 128 + (nvn_hm_tag(h) & 127);
        if (seen[ix]) { a = seen[ix]; b = i; break; }
        seen[ix] = i;
    }
    CHECK(a && b && a != b, "没有找到同槽同标签的两个键");
    void *v = NULL;
    nvn_hm_put(&src, &a, (void *)11);
    CHECK(!nvn_hm_get_and_mark(&src, &src, &a, sizeof a, (void *)1, &v) && nvn_hm_get(&src, &a) == (void *)11,
          "不允许用标记覆盖源表");
    CHECK(!nvn_hm_get_and_mark(&src, &marks, &a, sizeof a, NULL, &v) && !marks.cap,
          "不允许写入空标记");
    CHECK(!nvn_hm_get_and_mark(&src, &other, &a, sizeof a, (void *)1, &v) && !v && !other.cap,
          "目标表键短，应拒绝且不扩表");
    CHECK(!nvn_hm_get_and_mark(&other, &marks, &a, sizeof a, (void *)1, &v) && !v && !marks.cap,
          "源表键短，应拒绝且不写使用表");
    CHECK(!nvn_hm_get_and_mark(&src, &marks, &a, sizeof a - 1, (void *)1, &v) && !v && !marks.cap,
          "实参键长错误，应在读键前拒绝");
    CHECK(nvn_hm_get_and_mark(&src, &marks, &b, sizeof b, (void *)1, &v) && !v && !marks.n,
          "同槽同标签但键不同，不应命中或登记");
    nvn_hm_put(&src, &b, (void *)12);
    nvn_hm_put(&marks, &b, (void *)1);   // 反序插入，槽号不同
    CHECK(nvn_hm_get_and_mark(&src, &marks, &a, sizeof a, (void *)2, &v) && v == (void *)11 &&
          nvn_hm_get(&marks, &a) == (void *)2 && nvn_hm_get(&marks, &b) == (void *)1,
          "发生冲突时两表应各自比完整键");
    nvn_hm_grow(&marks);
    CHECK(marks.cap != src.cap && nvn_hm_get_and_mark(&src, &marks, &b, sizeof b, (void *)3, &v) &&
          v == (void *)12 && nvn_hm_get(&marks, &b) == (void *)3, "目标扩容后命中应更新原键");
    nvn_hm_del(&src, &a);
    CHECK(nvn_hm_get_and_mark(&src, &marks, &a, sizeof a, (void *)4, &v) && !v &&
          nvn_hm_get(&marks, &a) == (void *)2, "源表删除后未命中不更新使用帧");
    CHECK(nvn_hm_get_and_mark(&src, &marks, &b, sizeof b, (void *)5, &v) && v == (void *)12 &&
          nvn_hm_get(&marks, &b) == (void *)5, "碰撞链删除回移后，另一键仍应命中");
    nvn_hm_clear(&src, NULL); nvn_hm_clear(&marks, NULL); nvn_hm_clear(&other, NULL);

    // 直接向探测层传入完全相同的 64 位散列，单独验证长键的比较。扩容、删除仍用上面的真实散列。
    uint32_t x[5] = {1, 2, 3, 4, 5}, y[5] = {1, 2, 3, 4, 6};
    const nvn_hm_digest same = {sizeof x, 123};
    nvn_hmap collide;
    nvn_hm_init(&collide, sizeof x);
    nvn_hm_put_hashed(&collide, x, (void *)7, &same);
    CHECK(!nvn_hm_get_prehashed(&collide, y, &same), "长键同散列、末字不同，不能误命中");
    nvn_hm_put_hashed(&collide, y, (void *)8, &same);
    CHECK(collide.n == 2 && nvn_hm_get_prehashed(&collide, x, &same) == (void *)7 &&
          nvn_hm_get_prehashed(&collide, y, &same) == (void *)8, "长键散列完全相同仍独立存取");
    nvn_hm_clear(&collide, NULL);
}

// 按原定义逐字节组装，独立核对长键的每个完整字和不足八字节的尾部。
static uint64_t reference_words(const uint8_t *p, uint32_t n) {
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15) ^ n;
    for (uint32_t i = 0; i < n; i += 8) {
        uint64_t w = 0;
        unsigned count = n - i < 8 ? n - i : 8;
        for (unsigned j = 0; j < count; j++) ((uint8_t *)&w)[j] = p[i + j];
        h = (h ^ w) * UINT64_C(0xff51afd7ed558ccd);
        if (count == 8) h ^= h >> 32;
    }
    h ^= h >> 33; h *= UINT64_C(0xc4ceb9fe1a85ec53); return h ^ (h >> 33);
}
static void hash_lengths(void) {
    uint8_t src[1024 + 16];
    for (unsigned i = 0; i < sizeof src; i++) src[i] = (uint8_t)(31 * i + i / 7 + i / 43);
    for (unsigned a = 0; a < 16; a++) for (uint32_t n = 0; n <= 1024; n++) {
        uint64_t want = reference_words(src + a, n);
        CHECK(nvn_hm_hash(src + a, n) == want, "散列不符：长度 %u，起点偏移 %u", n, a);
    }
}

int main(void) {
    hash_lengths();
    shared_probe();
    run(8); run(20); run(32);
    nvn_hmap s; nvn_hm_init(&s, 8);
    for (uint64_t v = 1000; v < 1000 + 6442; v++) nvn_hm_put(&s, &v, (void *)1);
    uint64_t hit = 0, miss_bad = 0;
    for (uint64_t v = 1000; v < 1000 + 6442; v++) hit += nvn_hm_get(&s, &v) != NULL;
    for (uint64_t i = 0; i < 1000000; i++) { uint64_t v = 1000 + 6442 + i; miss_bad += nvn_hm_get(&s, &v) != NULL; }
    check_ctrl(&s, "连续序号", 8);
    CHECK(hit == 6442 && miss_bad == 0, "连续序号：命中 %llu（应 6442）、不在表里却命中 %llu（应 0）", (unsigned long long)hit, (unsigned long long)miss_bad);
    free(s.slots);
    if (fails) { printf("✗ t_hmap：%d 处不符\n", fails); return 1; }
    printf("✓ t_hmap：8 / 20 / 32 字节键随机对拍全符、ctrl 与 value 逐槽一致；连续序号 6442 进表、100 万次未命中全对\n");
    return 0;
}
