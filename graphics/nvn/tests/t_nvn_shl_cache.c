// g_shl 无锁快查表（hle_nvn.c shl_cache_*，#2947）：本测试链的是带 -DS2A_SHL_CACHE_TEST 另编的 hle_nvn.c（runtime/tests/mk/nvn_shl_cache.mk），
//   测试钩子 s2a_hle_test_shl_* 只在那份对象里有，生产库不带。
//   ① 活录制命中返回 0，热查 1 万次不走锁 + 大表；② 同地址重录返回 2 且指向新录制，旧录制死亡不删新录制；③ 覆盖删除后返回 1、宿主句柄复用返回 -1；
//   ④ 关会话清表；⑤ 同组 5 键只驻留 3 路、被淘汰的键慢路回填一次、之后同键 50 次更新不重复；⑥ 快照重装后热键作废、按恢复后的大表回填；
//   ⑦ 4 读者 × 16000 写轮（录制 / 覆写 / 删除 / 清空并发）：0 撕裂、0 陈旧（期望值按每轮写入的句柄公式算，不跑被测实现）
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern int nvn_cmd_call_resolve_rec(const void *, uint32_t, uint64_t *);
extern unsigned s2a_hle_test_shl_index(uint64_t dev);
extern unsigned s2a_hle_test_shl_matches(uint64_t dev);
extern uint64_t s2a_hle_test_shl_slow(void);
extern uint64_t s2a_hle_test_call_slow(void);
extern uint64_t s2a_hle_test_call_device(uint64_t handle);
extern void s2a_hle_test_shl_record(uint64_t dev, uint64_t handle, int end);
extern void s2a_hle_test_shl_shutdown(void);
extern uint64_t s2a_hle_test_control_publish(uint64_t, uint64_t, uint64_t);
extern void s2a_hle_test_control_forget(uint64_t);
extern uint64_t s2a_hle_test_control_slow(void);
extern uint64_t s2a_hle_test_control_target(uint64_t, uint64_t *);
extern int hle_snap_save(FILE *);
extern int hle_snap_restore(FILE *);
extern int hle_snap_ft_restore(const void *(*lookup)(uint64_t));

extern int s2a_hle_frame_commands_save(FILE *, void (*)(void *, const void *, size_t), void *);
extern int s2a_hle_frame_commands_load(FILE *);

static unsigned checks;
static const char *phase;
#define CHECK(expr) do { checks++; if (!(expr)) { \
    fprintf(stderr, "✗ t_nvn_shl_cache [%s] %s:%d：%s\n", phase, __FILE__, __LINE__, #expr); exit(1); \
} } while (0)

static int call_lookup(uint64_t handle, uint64_t dev, uint64_t *to) {
    const uint64_t args[2] = {handle, dev};
    return nvn_cmd_call_resolve_rec(args, 24, to);
}

static void call_expect(uint64_t handle, uint64_t dev, int rc, uint64_t target) {
    uint64_t to;
    const int got = call_lookup(handle, dev, &to);
    CHECK(got == rc && to == target);
}

enum { CACHE_TEST_WAYS = 3, CACHE_TEST_KEYS = 5 };
static void colliding_devs(uint64_t dev[CACHE_TEST_KEYS]) {
    dev[0] = 0x10000;
    const unsigned index = s2a_hle_test_shl_index(dev[0]);
    unsigned n = 1;
    for (uint64_t d = dev[0] + 8; d < 0x1000000 && n < CACHE_TEST_KEYS; d += 8)
        if (s2a_hle_test_shl_index(d) == index) dev[n++] = d;
    CHECK(n == CACHE_TEST_KEYS);
}

static void call_cache_lifetime(const uint64_t dev[CACHE_TEST_KEYS]) {
    const uint64_t a = 0x12340, b = 0x32160;
    uint64_t slow;
    phase = "活录制命中 0，热查不走大表";
    s2a_hle_test_shl_record(dev[0], a, 1);
    slow = s2a_hle_test_shl_slow();
    for (unsigned i = 0; i < 10000; i++) call_expect(a, dev[0], 0, a);
    printf("热查 10000 次，慢查 %llu 次\n", (unsigned long long)(s2a_hle_test_shl_slow() - slow));
    CHECK(s2a_hle_test_shl_slow() == slow);

    phase = "覆写更新 2，旧录制死亡不删新录制";
    s2a_hle_test_shl_record(dev[0], b, 1);
    call_expect(a, dev[0], 2, b);
    CHECK(s2a_hle_test_shl_matches(dev[0]) == 1);
    s2a_hle_test_shl_record(dev[0], a, 0);
    call_expect(a, dev[0], 2, b);

    phase = "覆盖删除后隔离 1，宿主句柄复用 -1";
    s2a_hle_test_shl_record(dev[0], b, 0);
    call_expect(b, dev[0], 1, b);
    CHECK(s2a_hle_test_shl_matches(dev[0]) == 0);
    s2a_hle_test_shl_record(dev[1], b, 1);
    call_expect(b, dev[0], -1, b);
    call_expect(b, dev[1], 0, b);

    phase = "关闭清缓存";
    s2a_hle_test_shl_shutdown();
    call_expect(b, dev[1], -1, b);
    CHECK(s2a_hle_test_shl_matches(dev[1]) == 0);
}

static void call_cache_collisions(const uint64_t dev[CACHE_TEST_KEYS]) {
    phase = "同组淘汰、慢路回填、同键原地更新";
    for (unsigned i = 0; i < CACHE_TEST_KEYS; i++) s2a_hle_test_shl_record(dev[i], 0x20000 + 8 * i, 1);
    unsigned cached = 0;
    int evicted = -1;
    for (unsigned i = 0; i < CACHE_TEST_KEYS; i++) {
        const unsigned matches = s2a_hle_test_shl_matches(dev[i]);
        CHECK(matches <= 1);
        cached += matches;
        if (!matches) evicted = (int)i;
    }
    CHECK(cached == CACHE_TEST_WAYS && evicted >= 0);
    const uint64_t d = dev[evicted], h = 0x20000 + 8 * evicted;
    const uint64_t slow = s2a_hle_test_shl_slow();
    call_expect(h, d, 0, h);
    CHECK(s2a_hle_test_shl_slow() == slow + 1 && s2a_hle_test_shl_matches(d) == 1);
    for (unsigned i = 0; i < 50; i++) {
        const uint64_t next = 0x30000 + 8 * i;
        s2a_hle_test_shl_record(d, next, 1);
        call_expect(h, d, 2, next);
        CHECK(s2a_hle_test_shl_matches(d) == 1);
    }
    CHECK(s2a_hle_test_shl_slow() == slow + 1);
    printf("同组 %u 键，驻留 %u，回填后 50 次更新无重复\n", CACHE_TEST_KEYS, cached);
    s2a_hle_test_shl_shutdown();
}

static void call_device_hot(const uint64_t handles[CACHE_TEST_KEYS]) {
    phase = "CALL 录制侧，活句柄含地址为零的共享录制，热查不进锁";
    s2a_hle_test_shl_record(0, handles[0], 1);
    s2a_hle_test_shl_record(0x18000, handles[1], 1);
    uint64_t slow = s2a_hle_test_call_slow();
    for (int i = 0; i < 10000; i++) {
        CHECK(s2a_hle_test_call_device(handles[0]) == 0);
        CHECK(s2a_hle_test_call_device(handles[1]) == 0x18000);
    }
    CHECK(s2a_hle_test_call_slow() == slow);
    phase = "同组多句柄挤掉最早的条目，回填一次";
    for (unsigned i = 2; i < CACHE_TEST_KEYS; i++)
        s2a_hle_test_shl_record(0x18000 + i * 16, handles[i], 1);
    for (int i = 0; i < 50; i++) CHECK(s2a_hle_test_call_device(handles[1]) == 0x18000);
    CHECK(s2a_hle_test_call_slow() == slow + 1);
    s2a_hle_test_shl_record(0x18000, handles[1], 0);
    CHECK(s2a_hle_test_call_device(handles[1]) == 0);
    s2a_hle_test_shl_record(0x38000, handles[1], 1);
    CHECK(s2a_hle_test_call_device(handles[1]) == 0x38000);
    s2a_hle_test_shl_record(0, handles[1], 1);
    CHECK(s2a_hle_test_call_device(handles[1]) == 0);
    s2a_hle_test_shl_shutdown();
    CHECK(s2a_hle_test_call_device(handles[1]) == 0);
}


static void call_cache_snapshot(uint64_t dev) {
    phase = "快照重装清热键，按恢复后的大表回填";
    const uint64_t before = 0x44440, after = 0x55550;
    FILE *f = tmpfile();
    CHECK(f != NULL);
    s2a_hle_test_shl_record(dev, before, 1);
    CHECK(hle_snap_save(f) == 0);
    s2a_hle_test_shl_record(dev, after, 1);
    // #1783：快照之后才登记的新段不能在同进程恢复时冒充控制描述原来指向的命令表。
    s2a_hle_test_shl_record(dev + 0x1000, 0x66660, 1);
    call_expect(0x66660, dev + 0x1000, 0, 0x66660);
    call_expect(before, dev, 2, after);
    rewind(f);
    CHECK(hle_snap_restore(f) == 0);
    CHECK(fclose(f) == 0);
    CHECK(hle_snap_ft_restore(NULL) == 0);   // 夹具没有 CPU 后填纹理。
    CHECK(s2a_hle_test_shl_matches(dev) == 0);
    call_expect(0x66660, dev + 0x1000, -1, 0x66660);
    CHECK(s2a_hle_test_call_device(0x66660) == 0);
    CHECK(s2a_hle_test_call_device(before) == dev);
    const uint64_t slow = s2a_hle_test_shl_slow();
    call_expect(before, dev, 0, before);
    call_expect(before, dev, 0, before);
    CHECK(s2a_hle_test_shl_slow() == slow + 1);
    s2a_hle_test_shl_shutdown();
}

static void no_chunks(void *ctx, const void *p, size_t n) {
    (void)ctx; (void)p; (void)n;
    CHECK(0);   // 合成句柄，不分配宿主块
}
static void frame_commands(const uint64_t dev[CACHE_TEST_KEYS]) {
    phase = "帧录带走三张命令表，按设备地址重定向和隔离状态重现";
    FILE *f = tmpfile();
    CHECK(f != NULL);
    const uint64_t first = 0x10100, next = 0x10200, retained = 0x10300;
    s2a_hle_test_shl_record(dev[0], first, 1);
    s2a_hle_test_shl_record(dev[0], first, 0);
    s2a_hle_test_shl_record(dev[0], next, 1);
    s2a_hle_test_shl_record(dev[1], retained, 1);
    s2a_hle_test_shl_record(dev[1], retained, 0);
    CHECK(s2a_hle_frame_commands_save(f, no_chunks, NULL) == 0);
    s2a_hle_test_shl_shutdown();
    call_expect(first, dev[0], -1, first);
    s2a_hle_test_shl_record(dev[0], first, 1);
    rewind(f);
    CHECK(s2a_hle_frame_commands_load(f) == 0);
    call_expect(first, dev[0], 2, next);
    call_expect(next, dev[0], 0, next);
    call_expect(retained, dev[1], 1, retained);
    uint64_t to = 0;
    CHECK(nvn_cmd_call_resolve_rec(&first, 16, &to) == 2 && to == next);   // 老记录没有设备起点，从句柄反查
    CHECK(nvn_cmd_call_resolve_rec(&retained, 16, &to) == 1 && to == retained);
    CHECK(fclose(f) == 0);
    phase = "截断的帧录不能替换现有命令表";
    f = tmpfile(); CHECK(f != NULL);
    uint32_t truncated[] = {0, 0, 0, 1};
    CHECK(fwrite(truncated, 1, sizeof truncated, f) == sizeof truncated);
    rewind(f);
    CHECK(s2a_hle_frame_commands_load(f) != 0);
    call_expect(first, dev[0], 2, next);
    CHECK(!fclose(f));
    s2a_hle_test_shl_shutdown();
}

enum { READERS = 4, WRITES = 16000, CLEAR_PERIOD = 17 };
struct cache_race {
    const uint64_t *dev;
    _Atomic uint64_t step;
    _Atomic unsigned ready;
    _Atomic int stop;
};
struct cache_reader {
    struct cache_race *race;
    unsigned lane;
    uint64_t stable, overlap, torn, stale;
};
static uint64_t race_handle(uint64_t round, unsigned lane) {
    return (round << 16) | ((lane + 1u) << 3);
}
static void *call_cache_reader(void *arg) {
    struct cache_reader *r = arg;
    struct cache_race *race = r->race;
    const uint64_t dev = race->dev[r->lane], missing = 1;
    atomic_fetch_add(&race->ready, 1);
    while (!atomic_load(&race->stop)) {
        const uint64_t first = atomic_load(&race->step);
        uint64_t target;
        const int rc = call_lookup(missing, dev, &target);
        const uint64_t device = s2a_hle_test_call_device(race_handle(first / 2, r->lane));
        if (device && device != dev) r->torn++;
        const uint64_t last = atomic_load(&race->step);
        if (!((rc == -1 && target == missing) ||
              (rc == 2 && (target & 0xffff) == (race_handle(0, r->lane) & 0xffff) &&
               (target >> 16) > 0 && (target >> 16) <= WRITES))) r->torn++;
        if (first != last || (first & 1)) { r->overlap++; continue; }
        r->stable++;
        const uint64_t round = first / 2;
        const int live = round % CLEAR_PERIOD && round % READERS != r->lane;
        if (device != (live ? dev : 0)) r->stale++;
        if (live ? rc != 2 || target != race_handle(round, r->lane) : rc != -1 || target != missing) r->stale++;
    }
    return NULL;
}
static void call_cache_stress(const uint64_t dev[CACHE_TEST_KEYS]) {
    phase = "并发录制、覆写、删除、清空";
    struct cache_race race = {.dev = dev};
    struct cache_reader r[READERS];
    pthread_t threads[READERS];
    for (unsigned i = 0; i < READERS; i++) {
        r[i] = (struct cache_reader){.race = &race, .lane = i};
        CHECK(pthread_create(&threads[i], NULL, call_cache_reader, &r[i]) == 0);
    }
    while (atomic_load(&race.ready) != READERS) sched_yield();
    for (uint64_t round = 1; round <= WRITES; round++) {
        atomic_store(&race.step, round * 2 - 1);
        if (round % CLEAR_PERIOD) {
            for (unsigned i = 0; i < READERS; i++) s2a_hle_test_shl_record(dev[i], race_handle(round, i), 1);
            const unsigned gone = round % READERS;
            s2a_hle_test_shl_record(dev[gone], race_handle(round, gone), 0);
        } else s2a_hle_test_shl_shutdown();
        atomic_store(&race.step, round * 2);
        if (!(round & 31)) sched_yield();
    }
    atomic_store(&race.stop, 1);
    uint64_t stable = 0, overlap = 0, torn = 0, stale = 0;
    for (unsigned i = 0; i < READERS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
        CHECK(r[i].stable && r[i].overlap);
        stable += r[i].stable; overlap += r[i].overlap; torn += r[i].torn; stale += r[i].stale;
    }
    printf("并发 %u 轮 / %u 读者：稳定 %llu、跨写 %llu、撕裂 %llu、陈旧 %llu\n", WRITES, READERS,
           (unsigned long long)stable, (unsigned long long)overlap,
           (unsigned long long)torn, (unsigned long long)stale);
    CHECK(torn == 0 && stale == 0);
    s2a_hle_test_shl_shutdown();
}

// The control handle remains the same when a descriptor is reused. Its
// device can change, and the recording at each device changes independently.
static void control_lifetime(const uint64_t dev[CACHE_TEST_KEYS]) {
    phase = "控制描述复用、地址换录与清空";
    const uint64_t base = 0x20000, a = 0x8100, b = 0x8200, c = 0x8300;
    uint64_t d;
    s2a_hle_test_shl_record(dev[0], a, 1);
    uint64_t h = s2a_hle_test_control_publish(base, a, dev[0]);
    CHECK(h & 1);
    call_expect(h, 0, 2, a);
    uint64_t before = s2a_hle_test_control_slow();
    for (int i = 0; i < 10000; ++i)
        CHECK(s2a_hle_test_control_target(h, &d) == a && d == dev[0]);
    CHECK(s2a_hle_test_control_slow() == before);
    s2a_hle_test_shl_record(dev[0], b, 1);
    s2a_hle_test_shl_record(dev[0], a, 0);
    CHECK(s2a_hle_test_control_target(h, &d) == b && d == dev[0]);

    FILE *f = tmpfile();
    CHECK(f && !s2a_hle_frame_commands_save(f, no_chunks, NULL));
    s2a_hle_test_shl_record(dev[1], c, 1);
    CHECK(h == s2a_hle_test_control_publish(base, c, dev[1]));
    CHECK(s2a_hle_test_control_target(h, &d) == c && d == dev[1]);
    rewind(f);
    CHECK(!s2a_hle_frame_commands_load(f) && !fclose(f));
    CHECK(s2a_hle_test_control_target(h, &d) == b && d == dev[0]);
    s2a_hle_test_shl_record(0, c, 1);
    CHECK(h == s2a_hle_test_control_publish(base, c, 0));
    CHECK(s2a_hle_test_control_target(h, &d) == c && !d);
    CHECK(h == s2a_hle_test_control_publish(base, b, dev[0]));
    CHECK(s2a_hle_test_control_target(h, &d) == b && d == dev[0]);
    s2a_hle_test_control_forget(h);
    CHECK(!s2a_hle_test_control_target(h, &d) && !d);
    CHECK(h == s2a_hle_test_control_publish(base, b, dev[0]));
    s2a_hle_test_shl_shutdown();
    CHECK(!s2a_hle_test_control_target(h, &d) && !d);
}

struct control_lane {
    struct cache_race *race;
    uint64_t h, current, overlap, error;
};
static void *control_reader(void *arg) {
    struct control_lane *lane = arg;
    struct cache_race *race = lane->race;
    atomic_fetch_add(&race->ready, 1);
    while (!atomic_load(&race->stop)) {
        uint64_t step = atomic_load(&race->step), d;
        uint64_t target = s2a_hle_test_control_target(lane->h, &d);
        uint64_t end = atomic_load(&race->step);
        if (target ? d != race->dev[(target >> 16) & 1] : d != 0) lane->error++;
        if (step != end || (step & 1)) { lane->overlap++; continue; }
        lane->current++;
        uint64_t round = step >> 1;
        uint64_t want = round % CLEAR_PERIOD ? race_handle(round, round & 1) : 0;
        if (target != want) lane->error++;
    }
    return NULL;
}
static void control_stress(const uint64_t dev[CACHE_TEST_KEYS]) {
    phase = "控制描述发布、撤销、同地址重录并发";
    const uint64_t base = 0x18000;
    struct cache_race race = {.dev = dev};
    pthread_t threads[READERS];
    struct control_lane lane[READERS];
    uint64_t h = s2a_hle_test_control_publish(base, 8, 0);
    s2a_hle_test_control_forget(h);
    for (unsigned i = 0; i < READERS; i++) {
        lane[i] = (struct control_lane){.race = &race, .h = h};
        CHECK(!pthread_create(&threads[i], NULL, control_reader, &lane[i]));
    }
    while (atomic_load(&race.ready) < READERS) sched_yield();
    for (uint64_t round = 1; round <= WRITES; round++) {
        atomic_store(&race.step, 2 * round - 1);
        unsigned idx = round & 1;
        uint64_t raw = race_handle(round, idx);
        if (round % CLEAR_PERIOD) {
            s2a_hle_test_shl_record(dev[idx], raw, 1);
            CHECK(s2a_hle_test_control_publish(base, raw, dev[idx]) == h);
        } else s2a_hle_test_control_forget(h);
        atomic_store(&race.step, 2 * round);
        if (!(round & 31)) sched_yield();
    }
    atomic_store(&race.stop, 1);
    uint64_t current = 0, overlap = 0;
    for (unsigned i = 0; i < READERS; i++) {
        CHECK(!pthread_join(threads[i], NULL));
        CHECK(!lane[i].error);
        current += lane[i].current; overlap += lane[i].overlap;
    }
    CHECK(current && overlap);
    printf("控制描述并发 %u 轮 / %u 读者，稳定 %llu 次、跨写 %llu 次\n", WRITES, READERS,
           (unsigned long long)current, (unsigned long long)overlap);
    s2a_hle_test_shl_shutdown();
}

extern void s2a_hle_test_index_span(uintptr_t lo, uintptr_t hi);
extern int s2a_hle_test_span_probe(uintptr_t lo, uintptr_t hi);
extern void s2a_hle_test_span_write(uintptr_t lo, uintptr_t hi);
extern uint64_t s2a_hle_cmdshadow_live(void);

static void span_lifetime(void) {
    phase = "命令区间：同页、哈希碰撞、跨页、重录";
    // Distinct 4 KiB pages in the same sh_hash bucket. All ranges below are half-open.
    const uintptr_t a = 0x2000u << 12, b = 0x14511u << 12;
    CHECK(!s2a_hle_test_span_probe(a, a));
    CHECK(s2a_hle_test_span_probe(a, a + (1u << 28) + 1));
    s2a_hle_test_index_span(a + 63, a + 65);
    s2a_hle_test_index_span(b + 192, b + 256);
    CHECK(s2a_hle_cmdshadow_live() == 2);
    CHECK(s2a_hle_test_span_probe(a, a + 1));   // possible overlap in the same 64-byte block
    s2a_hle_test_span_write(a, a + 63);
    CHECK(s2a_hle_cmdshadow_live() == 2);
    CHECK(!s2a_hle_test_span_probe(a + 128, a + 192));
    CHECK(s2a_hle_test_span_probe(a + 192, a + 193));   // hash collision alone must not kill the other recording
    s2a_hle_test_span_write(a + 192, a + 193);
    CHECK(s2a_hle_cmdshadow_live() == 2);
    s2a_hle_test_span_write(a + 64, a + 65);
    CHECK(s2a_hle_cmdshadow_live() == 1);
    CHECK(!s2a_hle_test_span_probe(a + 63, a + 64));
    s2a_hle_test_span_write(b + 255, b + 256);
    CHECK(s2a_hle_cmdshadow_live() == 0);

    s2a_hle_test_index_span(a + 4095, a + 8193);
    CHECK(s2a_hle_test_span_probe(a + 4095, a + 4096));
    CHECK(s2a_hle_test_span_probe(a + 4130, a + 4140));
    CHECK(s2a_hle_test_span_probe(a + 8192, a + 8193));
    s2a_hle_test_span_write(a + 8193, a + 8256);
    CHECK(s2a_hle_cmdshadow_live() == 1);
    s2a_hle_test_span_write(a + 4094, a + 4097);
    CHECK(s2a_hle_cmdshadow_live() == 0);
    s2a_hle_test_index_span(a + 4094, a + 4095);
    s2a_hle_test_span_write(a + 4094, a + 4096);
    CHECK(s2a_hle_cmdshadow_live() == 0);
    s2a_hle_test_index_span(a + 1, a + 128);
    s2a_hle_test_shl_shutdown();
    CHECK(!s2a_hle_test_span_probe(a + 2, a + 3));
}

// 直接逐条比半开区间。在索引上交替写入并登记新录制，逐步核对仍存活的数量。
// 两个起点落到同一桶，序列固定，包含目录重建后跨页段留下的多余标记。
static void span_sequence(void) {
    phase = "覆盖索引与逐段扫描一致";
    enum { N = 64 };
    struct { uintptr_t lo, hi; } active[N];
    uint32_t seed = 7;
    unsigned n = 0, hits = 0;
    for (unsigned step = 0; step < 4096; step++) {
        seed = 1664525u * seed + 1013904223u;
        uintptr_t lo = ((seed & 1 ? 0x2000u : 0x14511u) << 12) + ((seed >> 1) & 8191);
        uintptr_t hi = lo + 1 + ((seed >> 14) & 511);
        unsigned keep = 0;
        for (unsigned i = 0; i < n; i++)
            if (lo >= active[i].hi || hi <= active[i].lo) active[keep++] = active[i];
        if (keep < n) { CHECK(s2a_hle_test_span_probe(lo, hi)); hits++; }
        s2a_hle_test_span_write(lo, hi);
        CHECK(s2a_hle_cmdshadow_live() == keep);
        n = keep;
        if (n < N && (seed >> 30)) {
            s2a_hle_test_index_span(lo, hi);
            active[n].lo = lo; active[n++].hi = hi;
        }
    }
    CHECK(hits > 1000);
    printf("区间对照 4096 轮，精确相交 %u 轮\n", hits);
    s2a_hle_test_shl_shutdown();
}

// 同一批命令的公开控制描述与原始录制块共用正向缓存。交错读取两种引用后，
// 覆写其中一部分设备位置，检查还指向活录制，失效后不能靠旧缓存继续命中。
static void control_working_set(void) {
    phase = "多批命令交错，控制描述、活录制和重用";
    enum { N = 4096 };
    uint64_t h[N];
    for (unsigned i = 0; i < N; i++) {
        uint64_t dev = 0x1800000 + 176 * i, raw = 0x2000000 + 128 * i;
        s2a_hle_test_shl_record(dev, raw, 1);
        h[i] = s2a_hle_test_control_publish(0x3000000 + 256 * i, raw, dev);
        CHECK(h[i] & 1);
    }
    uint64_t c0 = s2a_hle_test_control_slow(), r0 = s2a_hle_test_shl_slow();
    for (unsigned i = 0; i < N; i++) {
        uint64_t dev = 0x1800000 + 176 * i, raw = 0x2000000 + 128 * i, d;
        CHECK(s2a_hle_test_control_target(h[i], &d) == raw && d == dev);
        call_expect(raw, dev, 0, raw);
    }
    uint64_t slow = s2a_hle_test_control_slow() - c0, record = s2a_hle_test_shl_slow() - r0;
    printf("工作集 %u，控制描述慢查 %llu，活录制慢查 %llu\n", N, (unsigned long long)slow, (unsigned long long)record);
    for (unsigned i = 0; i < N; i += 3) {
        uint64_t dev = 0x1800000 + 176 * i, raw = 0x2000000 + 128 * i;
        s2a_hle_test_shl_record(dev, raw + 64, 1);
        s2a_hle_test_shl_record(dev, raw, 0);
    }
    for (unsigned i = 0; i < N; i++) {
        uint64_t dev = 0x1800000 + 176 * i, raw = 0x2000000 + 128 * i, d;
        uint64_t now = i % 3 ? raw : raw + 64;
        CHECK(s2a_hle_test_control_target(h[i], &d) == now && d == dev);
        call_expect(raw, dev, i % 3 ? 0 : 2, now);
        s2a_hle_test_control_forget(h[i]);
        CHECK(!s2a_hle_test_control_target(h[i], &d));
    }
    s2a_hle_test_shl_shutdown();
    // 这组输入在两张缓存中都应有九成以上直接命中。
    CHECK(slow < N / 10 && record < N / 10);
}


int main(void) {
    uint64_t dev[CACHE_TEST_KEYS];
    phase = "同组地址夹具";
    colliding_devs(dev);
    call_cache_lifetime(dev);
    call_cache_collisions(dev);
    call_device_hot(dev);
    call_cache_snapshot(dev[0]);
    frame_commands(dev);
    call_cache_stress(dev);
    control_lifetime(dev);
    control_stress(dev);
    control_working_set();
    span_lifetime();
    span_sequence();
    printf("✓ t_nvn_shl_cache：%u 项，0 不符\n", checks);
    return 0;
}
