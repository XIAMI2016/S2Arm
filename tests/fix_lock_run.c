/* 修补表可重入锁跳板真执行（tests/fix_rewrite_test.sh ⑦ 调，只在 arm64 上编）：把改写器产物 main.patched.bin 原样映射进来，
 * 代码页（代码段 + 补丁区）只读可执行、其余（含键页前的锁字）可读写，从 C 直接调合成函数 E（0x100）：
 *   E: stp x29, x30 / bl F（0x104，被改成锁跳板）/ ldp / ret；F（0x110）: ldr x16, [x0] / br x16 → 尾跳到 ctx->cb(ctx)。
 * 用法：fix_lock_run <main.patched.bin> <main.fixups.tsv> reent|mutex
 *   reent：同线程在回调里再调 E 三层 → 4 次进回调、不卡（5 秒闹钟），最里层看到锁 = 本线程、层数 3，出来后锁 0、层数 0
 *   mutex：4 线程各 20 万次，回调里查同时在里面的线程数、做非原子加；每 1000 次在锁里同线程重入一次 → 打「重叠 N 计数 M 锁 X 层 Y」 */
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

typedef struct Ctx { void (*cb)(struct Ctx*); } Ctx;
static void (*entry)(Ctx*);
static volatile uint64_t* lockw; /* +0 持有者、+8 层数（32 位） */
static uint64_t self_tid(void) {
  uint64_t t;
#ifdef __APPLE__
  __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(t));
#else
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t));
#endif
  return t;
}

static int depth, enters, inner_ok;
static void cb_reent(Ctx* c) {
  enters++;
  if (depth == 3) { inner_ok = lockw[0] == self_tid() && (uint32_t)lockw[1] == 3; return; }
  depth++;
  entry(c);
  depth--;
}

static atomic_int inside, overlap;
static volatile long counter;
static __thread int reenter_now;
static void cb_mutex(Ctx* c) {
  if (atomic_fetch_add(&inside, 1)) atomic_fetch_add(&overlap, 1);
  long v = counter;
  for (volatile int k = 0; k < 20; k++) {}
  counter = v + 1;
  atomic_fetch_sub(&inside, 1);
  if (reenter_now) { reenter_now = 0; entry(c); } /* 锁里同线程再进一次：可重入锁直接进，不自锁 */
}
static void* worker(void* p) {
  Ctx c = {cb_mutex};
  for (int i = 0; i < 200000; i++) {
    reenter_now = i % 1000 == 0;
    entry(&c);
  }
  return p;
}
static void on_alarm(int s) {
  (void)s;
  static const char m[] = "卡死：5 秒没回来（锁自锁或没放）\n";
  write(1, m, sizeof m - 1);
  _exit(4);
}

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  FILE* f = fopen(argv[1], "rb");
  if (!f) return 2;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint64_t key = 0, patch = 0, text_end = 0;
  char line[256];
  FILE* x = fopen(argv[2], "r");
  if (!x) return 2;
  while (fgets(line, sizeof line, x)) {
    unsigned long long v;
    if (sscanf(line, "# KEY_PAGE_OFF\t%llx", &v) == 1) key = v;
    if (sscanf(line, "# PATCH_OFF\t%llx", &v) == 1) patch = v;
    if (sscanf(line, "# TEXT_END\t%llx", &v) == 1) text_end = v;
  }
  fclose(x);
  long pg = sysconf(_SC_PAGESIZE);
  uint64_t lock = key - 0x10, size = ((uint64_t)n + pg - 1) & ~(uint64_t)(pg - 1);
  if (!key || !patch || !text_end || size < key) { printf("fixups 不全\n"); return 2; }
  /* 代码页与锁页在页粒度上不能重叠（否则锁页成了只读，stxr 会崩）：本夹具不处理重叠，直接报 */
  uint64_t lockpg = lock & ~(uint64_t)(pg - 1);
  if (lockpg < ((text_end + pg - 1) & ~(uint64_t)(pg - 1)) || lockpg >= (patch & ~(uint64_t)(pg - 1))) {
    printf("布局不合：锁页 %#llx 落在代码页里\n", (unsigned long long)lockpg);
    return 2;
  }
  uint8_t* m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (m == MAP_FAILED || fread(m, 1, n, f) != (size_t)n) return 2;
  fclose(f);
  uint64_t tx = (text_end + pg - 1) & ~(uint64_t)(pg - 1), px = patch & ~(uint64_t)(pg - 1);
  if (mprotect(m, tx, PROT_READ | PROT_EXEC) || mprotect(m + px, size - px, PROT_READ | PROT_EXEC)) { perror("mprotect"); return 2; }
#ifdef __APPLE__
  sys_icache_invalidate(m, size);
#else
  __builtin___clear_cache((char*)m, (char*)m + size);
#endif
  entry = (void (*)(Ctx*))(m + 0x100);
  lockw = (volatile uint64_t*)(m + lock);
  signal(SIGALRM, on_alarm);
  alarm(5);
  if (!strcmp(argv[3], "reent")) {
    Ctx c = {cb_reent};
    entry(&c);
    printf("进回调 %d 次，最里层锁=本线程且层数 3：%s，出来后锁 %#llx 层 %u\n", enters, inner_ok ? "是" : "否",
           (unsigned long long)lockw[0], (uint32_t)lockw[1]);
    return !(enters == 4 && inner_ok && lockw[0] == 0 && (uint32_t)lockw[1] == 0);
  }
  if (!strcmp(argv[3], "mutex")) {
    alarm(60);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    printf("重叠 %d 计数 %ld 锁 %#llx 层 %u\n", atomic_load(&overlap), counter, (unsigned long long)lockw[0], (uint32_t)lockw[1]);
    return 0;
  }
  return 2;
}
