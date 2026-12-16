// 手机出包内嵌 Python 的 RAW 域分配器（pack/onphone/phone_pack.py 开头经 ctypes 调 s2a_onphone_pymem_install，装一次）。
// 为什么：iOS / macOS 27 的 malloc（xzm）把释放掉的块（40 KB–64 MB 都实测过）留着备用、不还给系统，
//   malloc_zone_pressure_relief 与 malloc_memory_event_handler 都清不掉（12-09 Mac 判官实测 482→482 MB），只有启动环境变量 MallocLargeCache=0 能关，App 设不了；
//   出包各段的 Python 子步读大文件、拼大串，释放后的块整段留在 phys_footprint 里：判官同一起点，推导配置档段末 730 MB → 装上后 34 MB，
//   抽取段进段 701 → 24 MB、原生抽取峰值 3316 → 2552 MB（真机 combo3 段 5→6 同样多留了约 466 MB）。
// 做法：≥ 1 MB 的块用匿名 mmap 直接向内核要，释放时 munmap 当场还；小块仍交原分配器（pymalloc 的小对象池不走这里）。
//   装钩子前原分配器给出的指针照样认得：块头不是本模块的标记就交回原分配器释放。
// 判官（私仓 private-tools/onphone_sandbox_e2e 的宿主替身）编的也是这一份源文件，App 与判官同一份钩子、同一个装载时点。
#include <dlfcn.h>
#include <malloc/malloc.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {   // 同 CPython PyMemAllocatorEx（Include/cpython/pymem.h）
    void *ctx;
    void *(*malloc)(void *, size_t);
    void *(*calloc)(void *, size_t, size_t);
    void *(*realloc)(void *, void *, size_t);
    void (*free)(void *, void *);
} s2a_pymem_alloc_t;
enum { PYMEM_DOMAIN_RAW = 0 };   // pymalloc 放不下（> 512 字节）的对象也落到 RAW 域
#define HDR 16                   // 块头：标记 + 用户大小；用户指针 = 映射起点 + 16
#define MAGIC 0x53324150594D4D50ull
#define MIN_BYTES ((size_t)1 << 20)

static s2a_pymem_alloc_t g_old;
static uintptr_t g_pgmask;

static int ours(void *p) { return p && ((uintptr_t)p & g_pgmask) == HDR && ((uint64_t *)p)[-2] == MAGIC; }
static size_t mm_size(void *p) { return ((size_t *)p)[-1]; }
static void *mm_alloc(size_t n) {
    if (n > SIZE_MAX - HDR) return NULL;
    void *b = mmap(NULL, n + HDR, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);   // 匿名映射页本来就是零
    if (b == MAP_FAILED) return NULL;
    ((uint64_t *)b)[0] = MAGIC; ((size_t *)b)[1] = n;
    return (char *)b + HDR;
}
static void mm_free(void *p) { munmap((char *)p - HDR, mm_size(p) + HDR); }

static void *h_malloc(void *c, size_t n) { (void)c; return n >= MIN_BYTES ? mm_alloc(n) : g_old.malloc(g_old.ctx, n); }
static void *h_calloc(void *c, size_t a, size_t b) {
    (void)c; size_t n;
    if (__builtin_mul_overflow(a, b, &n)) return NULL;
    return n >= MIN_BYTES ? mm_alloc(n) : g_old.calloc(g_old.ctx, a, b);
}
static void h_free(void *c, void *p) { (void)c; if (ours(p)) mm_free(p); else g_old.free(g_old.ctx, p); }
static void *h_realloc(void *c, void *p, size_t n) {
    if (!p) return h_malloc(c, n);
    size_t o;
    if (ours(p)) {
        o = mm_size(p);
        if (n >= MIN_BYTES && n <= o && n >= o / 2) return p;   // 小幅缩：原块接着用（缩一半以上就搬，好把多出的页还掉）
    } else {
        if (n < MIN_BYTES) return g_old.realloc(g_old.ctx, p, n);
        o = malloc_size(p);   // 原分配器的块：可用大小 ≥ 当初要的，拷多了也在块内
    }
    void *q = h_malloc(c, n ? n : 1);
    if (!q) return NULL;
    memcpy(q, p, o < n ? o : n);
    h_free(c, p);
    return q;
}

// → 0 装上 / 1 已装过 / -1 进程里没有 Python（PyMem_GetAllocator 取不到）
int s2a_onphone_pymem_install(void) {
    static int done;
    if (done) return 1;
    void (*get)(int, s2a_pymem_alloc_t *) = (void (*)(int, s2a_pymem_alloc_t *))dlsym(RTLD_DEFAULT, "PyMem_GetAllocator");
    void (*set)(int, s2a_pymem_alloc_t *) = (void (*)(int, s2a_pymem_alloc_t *))dlsym(RTLD_DEFAULT, "PyMem_SetAllocator");
    if (!get || !set) return -1;
    g_pgmask = (uintptr_t)getpagesize() - 1;
    get(PYMEM_DOMAIN_RAW, &g_old);
    s2a_pymem_alloc_t n = {NULL, h_malloc, h_calloc, h_realloc, h_free};
    set(PYMEM_DOMAIN_RAW, &n);
    done = 1;
    return 0;
}
