// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 大内存池按块用到才包（马车世界缺口 ②，nvn_mtl.m big_pool / big_lookup，照上游参考实现（MIT））。期望按块的规则手算（BIG_S 16 MB、不知道长度给 64 MB、块盖到要读的末尾向上取步长再多一个步长），不由被测实现推出：
//   ① 640 MB 的池登记后：没有任何缓冲条目（大池记录 1 个）
//   ② GPU 查 100 MB + 16 起 64 字节：建 [96, 128) MB 的块，缓冲长 32 MB，偏移 4 MB + 16
//   ③ 同一步长查 100 MB 起 40 MB：同一条目加长到 [96, 160) MB（缓冲 64 MB），被替下的旧缓冲 1 个
//   ④ 查 300 MB 起长度 1（不知道读多远）：[288, 384) MB，96 MB
//   ⑤ CPU 读 500 MB 处（addr_cpu）：给游戏地址本身、不建块（条目数不变）
//   ⑥ 内容：CPU 在 100 MB + 16 写的 16 字节，GPU 经块的缓冲拷出来一样
//   ⑦ 池注销：当时照旧可查（记录 1、块 2、别名 1）；过两次提交（提交序号 +2、pool_reap）后大池记录、块条目、指着旧块的别名都没了
//   ⑩ 池表下标：④ 之前登记一个小池，④ 的块排在池表末尾；删掉小池（末尾那条挪进空位）、再登记一个小池占住块原来的下标后，再查 300 MB 处仍是 ④ 那块缓冲（块表下标跟着改）
//   ⑨ 虚拟池地址别名到块（#1143 nvn_be_pool_alias）：登记 1 条；块被 ③ 加长替换、池注销后这条也没了（旧块缓冲要算进「被放掉的」）
//   ⑧ DM_NVN_POOL_CHUNKS=0（子进程，对照）：登记即建整池一个缓冲，长 640 MB
//   ⑪ ⑫ 块范围里有脏页跟踪设成只读的页时建块：GPU 经块读出 CPU 写的数据、写进的数据落到游戏内存（期望 = CPU 写的常量）
//   ⑬ 浮层「GPU 已分配」不计零拷贝块（#1827，s2a_gpu_alloc_bytes）：② ③ 建块前后，设备总量至少涨 32 + 64 = 96 MB（② 的块被 ③ 替下、仍活着），浮层读数涨不到 1 MB
//   ⑭ 零拷贝缓冲放掉后减回：单建一个 16 MB 的零拷贝缓冲，记账 +16 MB；放掉后回到建前
//   ⑮ Vulkan 前端的入口 mtl_nocopy_buf（hle_vk.m / vk_snap.inc 用）：同一段 32 MB 内存上包两个重叠缓冲 [0, 32) MB、[16, 32) MB——设备总量涨 32 + 16 = 48 MB，
//     浮层读数涨不到 1 MB（这段内存只计一次：在进程实占里，不进 GPU 已分配）；两个都放掉后记账回到建前
//   ⑯ 零拷贝缓冲只有一个建法：nvn_mtl.m 里 newBufferWithBytesNoCopy: 只出现 1 次（nocopy_buf 里），hle_vk.m、vk_snap.inc 里 0 次
//   ⑱ 状态表存取（子进程；快照 gfx_state.bin / 帧录 state.bin）：640 MB 池查出两块 → fr_dump_state → 会话销毁 → fr_restore_state →
//      大池记录 1（整池）、池表 0 条；存之前没查到过的 500 MB 处按长度 1 查：查到、往后可读 ≥ 64 MB、不走地址兜底。反证：nvn_frame_rec.inc 照块写 → 两项红
//   ㉒ ㉓ 一个大池的零拷贝缓冲合计有上限（子进程）：块互相重叠、加长替下的旧缓冲也活着，设备的 GPU 已分配对每个按整块长度记。两条同时成立才改包整池一个缓冲（12-06 #2628）：
//      再建这一块会让设备 GPU 已分配越过门槛（big_budget，平时 = 建议上限的 90%；这里 g_big_budget_test 按手算的切换点设），且这个池的缓冲合计再加这一块超过池长。
//      ㉒ 896 MB 池 56 个步长跳着各查一次（长度 1）：10 块 960 MB 时记下要改，下次提交开头只剩整池 896 MB；㉓ 640 MB 池同一步长读 16、32 … 480 MB：同样只剩 640 MB。
//      切换时两份不许并存（0.7.3～0.8.2 当场建整池、块再活两次提交，8 GB 机一切换就越过上限停局）：㉒ 判切换后的设备总量。反证：切换处不先放块 → ㉒ 红（多 1856 MB）
//   ㉘ ㉙ 两份停局诊断的数（iPhone17,2；iPhone18,2 的四分之一）：切换全程设备总量不过建议上限；块上先建一张缓冲贴图和一张线性贴图，切换后都落在整池缓冲上。
//      反证：去掉 big_swap 里的 big_views_retire 或 tbuf_drop_range → 那一块放不掉，切换后多 96 MB，红
//   ㉗ 逼近门槛但块合计远小于池长时不改整池（#2628 iPhone Duo：块 1440 MB、池 3500 MB 时改整池，已分配 3822 → 7284 MB、换页、一帧 44 秒）：门槛已越过（查找前设备总量 + 48 MB），
//      896 MB 池查 5 个步长 → 5 块 480 MB、没有整池缓冲。反证：条件去掉「合计超过池长」→ 第 1 次查找就改整池，㉗ 红（1 个 896 MB、有）
//   ㉖ 离门槛远时不改整池（#2194 Mac 8 GB：改整池后锁页更多、60 → 44 帧）：门槛 = 查找前的设备总量 + 8 GB，896 MB 池同样 56 次查找 → 56 块 5136 MB、没有整池缓冲；
//      反证：门槛改回「池长一半」→ ㉖ 红（5 个 1280 MB、有整池）
//      反证：去掉 big_lookup 里改整池那段 → ㉒ 56 个 5136 MB、㉓ 480 + 3360 MB，两项红
//   ㉔ 改整池后再过两次提交（g_sub_serial += 2、pool_reap）：㉒ ㉓ 两个池各还是整池一个缓冲（896 / 640 MB）、旧缓冲 0，
//      没有新对象进延后释放队列；查找照常落到整池缓冲。
//      反证：去掉 big_swap 里放块那几行 → ㉒ 红（11 个 1856 MB、设备总量多 1856）
//   ㉕ 旧行为对照与上界：同样 56 次查找「不切换」（nofull，= 0.6.9）合计 5136 MB、没有上界；切换路 ≤ 它，再查一遍仍封顶在池长
//   反证：s2a_gpu_alloc_bytes 改回只读 currentAllocatedSize → ⑬ ⑮ 红（涨 96 / 48 MB）；nocopy_buf 的 deallocator 不减 → ⑭ ⑮ 红；hle_vk.m 改回直接建 → ⑯ 红
//   反证：去掉 nvn_be_pool_add_body 里登记大池那段 → ① ② ③ ④ 红（整池一个缓冲）；去掉注销时把旧块缓冲算进被放掉的那两行 → ⑨ 注销后 1 条红；去掉 big_new 建块前的 dm_guest_write_prepare → ⑫ 红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <sys/wait.h>

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr,"SETUP FAIL %s:%d %s\n",__FILE__,__LINE__,#c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int ok=!!(c); failures+=!ok; printf("%s ",ok?"✓":"✗"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
#define MB (1ull << 20)
static int aliases(void) { int n=0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) n+=g_pools[i].alias; pthread_mutex_unlock(&g_mu); return n; }
static int entries_of(const void *mem) { int n=0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) n+=g_pools[i].key==mem; pthread_mutex_unlock(&g_mu); return n; }

static void t_win(uint64_t *b, uint64_t *s) { *b = 0; *s = ~0ull >> 1; }   // ⑱ 地址兜底的客体窗口：全放开（照块写的旧行为下兜底能成，读数才对得上真机）
// ㉘ ㉙ 一份诊断的数：池长 P、切换前 GPU 已分配 B、建议上限 L（MB）。块各 96 MB（跳着查、不知道读多远），建到合计刚过池长；其余 B 用一个没碰过的私有缓冲占着
static void diag_case(const char *tag, uint64_t P, uint64_t B, uint64_t L) {
    uint8_t *m = NULL; REQUIRE(!posix_memalign((void **)&m, 16*MB, P*MB)); memset(m, 0, 16384); nvn_be_pool_add(m, P*MB);
    uint64_t nb = P / 96 + 1, dev0 = (uint64_t)g_dev.currentAllocatedSize / MB, rest = B - dev0 - (nb - 1)*96, peak = 0; REQUIRE(B > dev0 + (nb - 1)*96);
    @autoreleasepool { id<MTLBuffer> hold = [g_dev newBufferWithLength:rest*MB options:MTLResourceStorageModePrivate]; REQUIRE(hold);
    g_big_limit_test = L*MB; g_big_budget_test = L*MB / 10 * 9;
    pool_t pl = {.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = m, .size = P*MB};
    tex_t tb, tl; memset(&tb, 0, sizeof tb); memset(&tl, 0, sizeof tl); tb.magic = tl.magic = MAGIC('T', 'E', 'X', 0); tb.serial = nvn_new_serial(); tl.serial = nvn_new_serial();
    tb.d = (nvn_texdesc){.target = 10, .format = NVN_FORMAT_R32UI, .width = 256, .height = 1, .depth = 1, .levels = 1}; tb.pool = &pl; tb.off = 8*MB; tb.mem = m + 8*MB; nvn_tex_layout(&tb.d, &tb.L);
    tl.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = 256, .height = 16, .depth = 1, .levels = 1, .flags = NVN_TEXTURE_FLAGS_LINEAR, .stride = 1024}; tl.pool = &pl; tl.off = 9*MB; tl.mem = m + 9*MB; nvn_tex_layout(&tl.d, &tl.L);
    int onchunk = 0;
    for (uint64_t j = 0; j < nb; j++) { @autoreleasepool { void *bp; uint64_t off, gpu, q = j < (nb + 1) / 2 ? 2*j : 2*(j - (nb + 1) / 2) + 1;   // 先偶后奇：不落在上一次查到的那块里
        REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m + q * 80*MB + 8*MB, 1, &bp, &off, &gpu));
        if (!j) { nvn_be_tex_init(&tb); nvn_be_tex_init(&tl); id<MTLTexture> a = tex_mtl(&tb), b = tex_mtl(&tl); REQUIRE(a && b); onchunk = a.buffer.length == 96*MB && b.buffer.length == 96*MB; }
        peak = MAX(peak, (uint64_t)g_dev.currentAllocatedSize / MB); } }
    uint64_t before = (uint64_t)g_dev.currentAllocatedSize / MB; nvn_be_sub_begin(); nvn_be_sub_commit(); uint64_t after = (uint64_t)g_dev.currentAllocatedSize / MB; peak = MAX(peak, after);
    int full = 0; pthread_mutex_lock(&g_mu); for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m) full = g_big[q].full; pthread_mutex_unlock(&g_mu);
    CHECK(onchunk && full && before >= B && before <= B + 98 && peak <= L && after >= B - (nb - 1)*96 + P && after <= B - (nb - 1)*96 + P + 4,"%s 池 %llu MB、切换前 %llu MB、上限 %llu MB：切换后 %llu MB、最高 %llu MB、整池缓冲 %s（期望切换后 %llu～+4、最高不过上限、有；新旧并存是 %llu）",tag,
          (unsigned long long)P,(unsigned long long)before,(unsigned long long)L,(unsigned long long)after,(unsigned long long)peak,full?"有":"无",(unsigned long long)(B - (nb - 1)*96 + P),(unsigned long long)(before + P));
    @autoreleasepool { id<MTLTexture> a = tex_mtl(&tb), b = tex_mtl(&tl); REQUIRE(a && b);
        CHECK(a.buffer.length == P*MB && b.buffer.length == P*MB && (uint8_t *)a.buffer.contents + a.bufferOffset == tb.mem && (uint8_t *)b.buffer.contents + b.bufferOffset == tl.mem,"%s 建在旧块上的缓冲贴图、线性贴图：切换后再解析落在整池缓冲（%llu、%llu MB）、指着原来的游戏内存",tag,(unsigned long long)(a.buffer.length/MB),(unsigned long long)(b.buffer.length/MB)); }
    nvn_be_tex_release(&tb); nvn_be_tex_release(&tl); nvn_be_pool_del(m); }
    for (int i = 0; i < 4; i++) @autoreleasepool { nvn_be_sub_begin(); nvn_be_wait(nvn_be_sub_commit(), 10000000000ull); }
    g_big_limit_test = g_big_budget_test = 0; free(m);
}
static int child(int chunks) {
    alarm(60); unsetenv("NXGAL_BE");
    if (chunks) unsetenv("DM_NVN_POOL_CHUNKS"); else setenv("DM_NVN_POOL_CHUNKS","0",1);
    mtl_init();
    if (chunks >= 4) {   // 各一个子进程：已释放的贴图还在回收环里攥着上一例的整池缓冲，设备总量起点不干净
        if (chunks == 4) diag_case("㉘", 1450, 4895, 5461);   // iPhone17,2：原先 4896 + 1450 = 6346
        else diag_case("㉙", 875, 1842, 2048);   // iPhone18,2 的四分之一（池 3500、切换前 7370、上限 8192）：原先 10870 / 4 = 2717
        printf("%s t_nvn_big_pool 子进程（诊断的数）：%u 项，%u 项失败\n",failures?"✗":"✓",checks,failures); return failures!=0; }
    const uint64_t SZ = 640 * MB; uint8_t *mem = NULL; REQUIRE(!posix_memalign((void **)&mem, 16*MB, SZ));   // 16 MB 对齐：块按绝对地址取步长，期望好手算
    nvn_be_pool_add(mem, SZ);
    if (chunks == 3) {   // ㉒ ㉓ 一个大池的零拷贝缓冲合计有上限（块互相重叠、加长替下的旧缓冲也活着，各自整块记进设备的 GPU 已分配）
        const uint64_t P = 896 * MB; uint8_t *m = NULL; REQUIRE(!posix_memalign((void **)&m, 16*MB, P)); memset(m, 0, 16384); nvn_be_pool_add(m, P);
        uint64_t dev0 = (uint64_t)g_dev.currentAllocatedSize; int wrong = 0, miss = 0; void *bp; uint64_t off, gpu;
        g_big_budget_test = dev0 + 864*MB + 48*MB;   // 第 9 块建前 768 + 96 = 864 ≤ 912 照建；第 10 块 864 + 96 = 960 > 912，合计 864 + 96 = 960 > 池长 896 → 改整池
        for (int j = 0; j < 56; j++) { int k = j * 23 % 56; @autoreleasepool {   // 释放池：生产里每次提交各有一个（nvn_be_sub_begin 之前已排空）。56 个步长各查一次步长中间、不知道读多远；每次跳开 368 MB（23 与 56 互质：每个步长正好一次），不落在上一次查到的那块里
            uint64_t a = (uint64_t)(uintptr_t)m + (uint64_t)k * 16*MB + 8*MB;
            if (!mtl_gpu_addr(a, 1, &bp, &off, &gpu)) { miss++; continue; }
            id<MTLBuffer> bb = (__bridge id<MTLBuffer>)bp; wrong += (uintptr_t)bb.contents + off != (uintptr_t)a || gpu != bb.gpuAddress + off || bb.length - off < (P - ((uint64_t)k * 16*MB + 8*MB) < 64*MB ? P - ((uint64_t)k * 16*MB + 8*MB) : 64*MB); }
            if (j == 9) { uint64_t sb = 0; int nb = 0, fb = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m) { nb++; sb += g_pools[i].buf.length; } for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m) fb = g_big[q].full; pthread_mutex_unlock(&g_mu);
                CHECK(nb == 10 && sb == 960*MB && !fb,"㉒ 第 10 次查找（两条成立，提交没完）：%d 个 %llu MB、整池缓冲 %s（期望 10 个 960 MB、无：块还在用，不许两份并存）",nb,(unsigned long long)(sb/MB),fb?"有":"无");
                nvn_be_sub_begin(); nvn_be_sub_commit(); uint64_t da = (uint64_t)g_dev.currentAllocatedSize - dev0;
                CHECK(da >= P && da < P + 64*MB,"㉒ 下次提交开头改整池：设备总量比建块前多 %llu MB（期望 896～960：块先放掉再建整池；并存是 960 + 896 = 1856）",(unsigned long long)(da/MB)); }
        }
        uint64_t sum = 0, olds = 0; int n = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m) { n++; sum += g_pools[i].buf.length; }
        int full = 0; for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m) { full = g_big[q].full; for (id<MTLBuffer> o in g_big[q].old) olds += o.length; } pthread_mutex_unlock(&g_mu);
        uint64_t dd = (uint64_t)g_dev.currentAllocatedSize - dev0;
        CHECK(!miss && !wrong,"㉒ 896 MB 池 56 个步长各查一次（长度 1）：查不到 %d、地址不对或往后读不到 64 MB 的 %d（期望 0、0）",miss,wrong);
        // 手算：前 9 次各建一块 96 MB（步长 0、23、46、13、36、3、26、49、16，都不到池尾截断处，合计 864 MB），第 10 块时两条都成立（见上）→ 改整池：
        //   这次照建（10 块 960 MB），下次提交开头块全放掉、只剩整池 896 MB，后 46 次查找都落到它。设备总量涨幅在切换那一刻判（见上）
        CHECK(sum + olds == 896*MB && n == 1 && full,"㉒ 查完：这个池的零拷贝缓冲 %d 个合计 %llu MB + 旧缓冲 %llu MB、整池缓冲 %s（期望 1 个 896 MB、有；不设上限是 56 个 5136 MB）；设备总量涨 %llu MB",n,(unsigned long long)(sum/MB),(unsigned long long)(olds/MB),full?"有":"无",(unsigned long long)(dd/MB));
        const uint64_t P2 = 640 * MB; uint8_t *m2 = NULL; REQUIRE(!posix_memalign((void **)&m2, 16*MB, P2)); nvn_be_pool_add(m2, P2);   // ㉓ 同一步长越读越远：每次加长都替下一个旧缓冲
        dev0 = (uint64_t)g_dev.currentAllocatedSize; miss = wrong = 0;
        g_big_budget_test = dev0 + 576*MB;   // 读 144 MB 建 160 时 320 + 160 = 480 ≤ 576 照建；读 176 MB 要 192 时 480 + 192 = 672 > 576，合计 672 > 池长 640 → 改整池
        for (int j = 1; j <= 30; j++) { @autoreleasepool { uint64_t a = (uint64_t)(uintptr_t)m2, len = (uint64_t)j * 16*MB;
            if (!mtl_gpu_addr(a, len, &bp, &off, &gpu)) { miss++; continue; }
            id<MTLBuffer> bb = (__bridge id<MTLBuffer>)bp; wrong += (uintptr_t)bb.contents + off != (uintptr_t)a || bb.length - off < len; } if (j == 11) { nvn_be_sub_begin(); nvn_be_sub_commit(); } }
        sum = olds = 0; n = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m2) { n++; sum += g_pools[i].buf.length; }
        full = 0; for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m2) { full = g_big[q].full; for (id<MTLBuffer> o in g_big[q].old) olds += o.length; } pthread_mutex_unlock(&g_mu);
        dd = (uint64_t)g_dev.currentAllocatedSize - dev0;
        // 手算（块长 = 要读的长度向上取步长再多一个步长；已有的块够长就用它）：读 16 MB 建 32 MB，读 32 MB 用它；读 48 MB 建 64 MB（32 被替下），读 64 MB 用它；读 80 MB 建 96 MB；
        //   读 112 MB 建 128 MB、读 144 MB 建 160 MB（合计 32 + 64 + 96 + 128 + 160 = 480，没越过门槛也没超过池长，照建）；读 176 MB 要 192 MB、两条都成立 → 这次照建，
        //   下次提交开头块与 5 个旧缓冲（32 + 64 + 96 + 128 + 160）全放掉，只剩整池 640 MB
        CHECK(!miss && !wrong && sum == 640*MB && olds == 0 && n == 1 && full,"㉓ 640 MB 池同一步长读 16、32 … 480 MB：查不到 %d、不对 %d；缓冲 %d 个合计 %llu MB + 旧缓冲 %llu MB、整池缓冲 %s（期望 1 个 640 MB + 0、有；不设上限是 480 + 3360 MB）；设备总量涨 %llu MB",miss,wrong,n,(unsigned long long)(sum/MB),(unsigned long long)(olds/MB),full?"有":"无",(unsigned long long)(dd/MB));
        // ㉔ 改整池后再过两次提交：还是整池一个缓冲，没有新的进延后释放
        pthread_mutex_lock(&g_deferred_mu); unsigned long d0 = (unsigned long)g_deferred.count; pthread_mutex_unlock(&g_deferred_mu);
        pthread_mutex_lock(&g_mu); g_sub_serial += 2; pool_reap(0, 0); pthread_mutex_unlock(&g_mu);
        pthread_mutex_lock(&g_deferred_mu); unsigned long d1 = (unsigned long)g_deferred.count; pthread_mutex_unlock(&g_deferred_mu);
        uint64_t s1 = 0, s2 = 0, o1 = 0, o2 = 0; int n1 = 0, n2 = 0; pthread_mutex_lock(&g_mu);
        for (int i=0;i<g_npool;i++) { if (g_pools[i].key==m) { n1++; s1 += g_pools[i].buf.length; } if (g_pools[i].key==m2) { n2++; s2 += g_pools[i].buf.length; } }
        for (int q=0;q<g_nbig;q++) { for (id<MTLBuffer> o in g_big[q].old) { if (g_big[q].mem==m) o1 += o.length; if (g_big[q].mem==m2) o2 += o.length; } } pthread_mutex_unlock(&g_mu);
        int hit1 = mtl_gpu_addr((uint64_t)(uintptr_t)m + 700*MB, 64, &bp, &off, &gpu) && ((__bridge id<MTLBuffer>)bp).length == P && off == 700*MB;
        int hit2 = mtl_gpu_addr((uint64_t)(uintptr_t)m2 + 16, 64, &bp, &off, &gpu) && ((__bridge id<MTLBuffer>)bp).length == P2 && off == 16;
        CHECK(n1 == 1 && s1 == P && o1 == 0 && n2 == 1 && s2 == P2 && o2 == 0 && d1 - d0 == 0 && hit1 && hit2,
              "㉔ 过两次提交：896 MB 池 %d 个 %llu MB + 旧 %llu MB、640 MB 池 %d 个 %llu MB + 旧 %llu MB、进延后释放 %lu 个、查找落到整池 %d %d（期望 1 个 896 + 0、1 个 640 + 0、0、1 1）",
              n1,(unsigned long long)(s1/MB),(unsigned long long)(o1/MB),n2,(unsigned long long)(s2/MB),(unsigned long long)(o2/MB),d1 - d0,hit1,hit2);
        // ㉕ 拿旧行为作对照（11-24 坑记录：只验新机制自洽会漏「改了反而更糟」）：同样 896 MB、同样 56 次查找，「不切换、只建块」（该池 nofull，等于 0.6.9 的行为）
        //   每块盖到要读的末尾再多一个步长、不知道读多远的给 64 MB，跳开 368 MB 的 56 次查找各建一块（32～96 MB，
        //   末尾不足按池尾截），合计照 ㉒ 注释的旧行为读数 5136 MB。断言：① 对照路合计 = 5136 MB（旧行为没有上界、随查找次数涨）；② 切换路（m，㉔ 到期后）合计 ≤ 对照路；
        //   ③ 上界：切换路再把 56 个步长各查一遍、隔两次提交，缓冲个数与合计不变（= 池长 896 MB），不随游戏时长涨
        const uint64_t P3 = 896 * MB; uint8_t *m3 = NULL; REQUIRE(!posix_memalign((void **)&m3, 16*MB, P3)); memset(m3, 0, 16384); nvn_be_pool_add(m3, P3);
        pthread_mutex_lock(&g_mu); int nb3 = 0; for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m3) { g_big[q].nofull = 1; nb3++; } pthread_mutex_unlock(&g_mu); REQUIRE(nb3 == 1);
        for (int j = 0; j < 56; j++) { int k = j * 23 % 56; REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m3 + (uint64_t)k * 16*MB + 8*MB, 1, &bp, &off, &gpu)); }
        uint64_t s3 = 0, o3 = 0; int n3 = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m3) { n3++; s3 += g_pools[i].buf.length; }
        for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m3) for (id<MTLBuffer> o in g_big[q].old) o3 += o.length; pthread_mutex_unlock(&g_mu);
        CHECK(n3 == 56 && s3 + o3 == 5136*MB,"㉕① 不切换对照（0.6.9 行为）：896 MB 池同样 56 次查找 %d 个 %llu MB + 旧 %llu MB（期望 56 个 5136 MB：没有上界）",n3,(unsigned long long)(s3/MB),(unsigned long long)(o3/MB));
        CHECK(s1 + o1 <= s3 + o3,"㉕② 同一组查找：切换路合计 %llu MB ≤ 不切换 %llu MB",(unsigned long long)((s1 + o1)/MB),(unsigned long long)((s3 + o3)/MB));
        for (int j = 0; j < 56; j++) { int k = j * 23 % 56; REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m + (uint64_t)k * 16*MB + 8*MB, 1, &bp, &off, &gpu)); }
        pthread_mutex_lock(&g_mu); g_sub_serial += 2; pool_reap(0, 0); pthread_mutex_unlock(&g_mu);
        uint64_t s1b = 0, o1b = 0; int n1b = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m) { n1b++; s1b += g_pools[i].buf.length; }
        for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m) for (id<MTLBuffer> o in g_big[q].old) o1b += o.length; pthread_mutex_unlock(&g_mu);
        CHECK(n1b == 1 && s1b == P && o1b == 0,"㉕③ 上界：切换路再查一遍 56 个步长、隔两次提交：%d 个 %llu MB + 旧 %llu MB（期望 1 个 896 MB + 0：封顶在池长、不随时长涨）",n1b,(unsigned long long)(s1b/MB),(unsigned long long)(o1b/MB));
        { const uint64_t P4 = 896 * MB; uint8_t *m4 = NULL; REQUIRE(!posix_memalign((void **)&m4, 16*MB, P4)); memset(m4, 0, 16384); nvn_be_pool_add(m4, P4);
          g_big_budget_test = (uint64_t)g_dev.currentAllocatedSize + 8192*MB;   // ㉖ 门槛远在 8 GB 外：56 块合计 5136 MB + 整池 896 都到不了，一直建块
          for (int j = 0; j < 56; j++) { int k = j * 23 % 56; REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m4 + (uint64_t)k * 16*MB + 8*MB, 1, &bp, &off, &gpu)); }
          uint64_t s4 = 0, o4 = 0; int n4 = 0, full4 = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m4) { n4++; s4 += g_pools[i].buf.length; }
          for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m4) { full4 = g_big[q].full; for (id<MTLBuffer> o in g_big[q].old) o4 += o.length; } pthread_mutex_unlock(&g_mu);
          CHECK(n4 == 56 && s4 + o4 == 5136*MB && !full4,"㉖ 离门槛远（+8 GB）：896 MB 池 56 次查找 %d 个 %llu MB + 旧 %llu MB、整池缓冲 %s（期望 56 个 5136 MB、无；按池长一半改是 5 个 1280 MB、有）",
                n4,(unsigned long long)(s4/MB),(unsigned long long)(o4/MB),full4?"有":"无"); g_big_budget_test = 0; }
        { const uint64_t P5 = 896 * MB; uint8_t *m5 = NULL; REQUIRE(!posix_memalign((void **)&m5, 16*MB, P5)); memset(m5, 0, 16384); nvn_be_pool_add(m5, P5);
          g_big_budget_test = (uint64_t)g_dev.currentAllocatedSize + 48*MB;   // ㉗ 门槛已越过：每块 96 MB 都会越过，但 5 块合计 480 MB 远小于池长 896 → 一直建块
          for (int j = 0; j < 5; j++) { int k = j * 23 % 56; REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m5 + (uint64_t)k * 16*MB + 8*MB, 1, &bp, &off, &gpu)); }
          uint64_t s5 = 0, o5 = 0; int n5 = 0, full5 = 0; pthread_mutex_lock(&g_mu); for (int i=0;i<g_npool;i++) if (g_pools[i].key==m5) { n5++; s5 += g_pools[i].buf.length; }
          for (int q=0;q<g_nbig;q++) if (g_big[q].mem==m5) { full5 = g_big[q].full; for (id<MTLBuffer> o in g_big[q].old) o5 += o.length; } pthread_mutex_unlock(&g_mu);
          CHECK(n5 == 5 && s5 + o5 == 480*MB && !full5,"㉗ 逼近门槛、块合计远小于池长（#2628）：896 MB 池查 5 个步长 %d 个 %llu MB + 旧 %llu MB、整池缓冲 %s（期望 5 个 480 MB、无；照旧条件第 1 次查找就改整池是 1 个 896 MB、有）",
                n5,(unsigned long long)(s5/MB),(unsigned long long)(o5/MB),full5?"有":"无"); g_big_budget_test = 0; }
        {   // ㉚ 门槛留的余量 = 上限的 10% 与池长四分之三里大的（手算，MB）。反证：改成池长一半 → 前 4 行红（4736、7373、6442、4915）
          static const struct { uint64_t lim, pool, want; } t[] = {{5461, 1450, 4374}, {8192, 1450, 7105}, {8192, 3500, 5567}, {5461, 896, 4789}, {600, 1450, 0}};
          g_big_budget_test = 0;
          for (unsigned i = 0; i < sizeof t / sizeof *t; i++) { g_big_limit_test = t[i].lim*MB; uint64_t got = (big_budget(t[i].pool*MB) + MB/2) / MB;
            CHECK(got == t[i].want, "㉚ 上限 %llu、池 %llu MB：门槛 %llu MB（期望 %llu）", (unsigned long long)t[i].lim, (unsigned long long)t[i].pool, (unsigned long long)got, (unsigned long long)t[i].want); }
          g_big_limit_test = 0; }
        printf("%s t_nvn_big_pool 子进程（缓冲合计上限）：%u 项，%u 项失败\n",failures?"✗":"✓",checks,failures); return failures!=0;
    }
    if (chunks == 2) {   // ⑱ 状态表（快照 gfx_state.bin / 帧录 state.bin）存取大池：存整池一条、不存块
        g_adhoc_win = t_win;
        void *bp0; uint64_t off0, gpu0; REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 100*MB + 16, 64, &bp0, &off0, &gpu0));
        REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 300*MB, 1, &bp0, &off0, &gpu0));
        char path[256]; snprintf(path, sizeof path, "%s/t_nvn_big_pool.%d.bin", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
        REQUIRE(entries_of(mem)==2 && fr_dump_state(path));
        REQUIRE(!nvn_be_shutdown_session()); nvn_be_begin_session();
        int ntex = 0; REQUIRE(fr_restore_state(path, &ntex)); unlink(path);
        uint64_t ad0 = atomic_load(&g_adhoc_n);
        { pthread_mutex_lock(&g_mu); int nb = g_nbig, ne = g_npool; uintptr_t blo = nb ? g_big[0].lo : 0, bhi = nb ? g_big[0].hi : 0; pthread_mutex_unlock(&g_mu);
          CHECK(nb==1 && ne==0 && blo==(uintptr_t)mem && bhi==(uintptr_t)mem + SZ,"⑱ 放回后：大池记录 %d、池表 %d 条、记录范围 %s（期望 1、0、整池 640 MB；照块写则记录 0、池表 2 条）",nb,ne,blo==(uintptr_t)mem && bhi==(uintptr_t)mem + SZ?"整池":"不对"); }
        void *bp1; uint64_t off1, gpu1; int got = mtl_gpu_addr((uint64_t)(uintptr_t)mem + 500*MB + 0xbf00, 1, &bp1, &off1, &gpu1);   // 存之前没查到过的一段，不知道读多远
        uint64_t room = got ? ((__bridge id<MTLBuffer>)bp1).length - off1 : 0;
        CHECK(got && room >= 64*MB && atomic_load(&g_adhoc_n)==ad0,"⑱ 放回后查没碰过的 500 MB 处（长度 1）：查到 %d、往后可读 %llu MB、走地址兜底 %llu 次（期望 1、≥ 64、0；照块写则兜底 1 次、可读不到 64 KB）",got,(unsigned long long)(room/MB),(unsigned long long)(atomic_load(&g_adhoc_n)-ad0));
        printf("%s t_nvn_big_pool 子进程（状态表存取）：%u 项，%u 项失败\n",failures?"✗":"✓",checks,failures); return failures!=0;
    }
    if (!chunks) {
        pthread_mutex_lock(&g_mu); uint64_t len = 0; int n = 0; for (int i=0;i<g_npool;i++) if (g_pools[i].key==mem) { n++; len = g_pools[i].buf.length; } int nb = g_nbig; pthread_mutex_unlock(&g_mu);
        CHECK(nb==0 && n==1 && len==SZ,"⑧ DM_NVN_POOL_CHUNKS=0：大池记录 %d（期望 0）、整池缓冲 %d 个长 %llu MB（期望 1 个 640）",nb,n,(unsigned long long)(len/MB));
        printf("%s t_nvn_big_pool 子进程（DM_NVN_POOL_CHUNKS=0）：%u 项，%u 项失败\n",failures?"✗":"✓",checks,failures); return failures!=0;
    }
    { pthread_mutex_lock(&g_mu); int nb = g_nbig; pthread_mutex_unlock(&g_mu);
      CHECK(nb==1 && entries_of(mem)==0,"① 640 MB 池登记后：大池记录 %d（期望 1）、缓冲条目 %d（期望 0）",nb,entries_of(mem)); }
    void *bp; uint64_t off, gpu;
    uint64_t dev0 = (uint64_t)g_dev.currentAllocatedSize, hud0 = s2a_gpu_alloc_bytes();
    REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 100*MB + 16, 64, &bp, &off, &gpu));
    id<MTLBuffer> b1 = (__bridge id<MTLBuffer>)bp;
    CHECK(b1.length==32*MB && off==4*MB+16 && entries_of(mem)==1,"② 查 100 MB+16 起 64 字节：块缓冲 %llu MB（期望 32）、偏移 %#llx（期望 %#llx）、条目 %d（期望 1）",(unsigned long long)(b1.length/MB),(unsigned long long)off,(unsigned long long)(4*MB+16),entries_of(mem));
    const uint64_t VA = 0x10000100000ull; int aok = nvn_be_pool_alias(VA, 64, (uint64_t)(uintptr_t)mem + 100*MB + 16);   // ⑨ 虚拟池地址别名到 ② 的块（#1143）
    CHECK(aok && aliases()==1,"⑨ 虚拟池地址别名到 ② 的块：登记 %d、别名条目 %d（期望 1、1）",aok,aliases());
    REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 100*MB, 40*MB, &bp, &off, &gpu));
    id<MTLBuffer> b2 = (__bridge id<MTLBuffer>)bp; int nold; pthread_mutex_lock(&g_mu); nold = (int)g_big[0].old.count; pthread_mutex_unlock(&g_mu);
    CHECK(b2.length==64*MB && off==4*MB && entries_of(mem)==1 && nold==1,"③ 同步长查 100 MB 起 40 MB：缓冲 %llu MB（期望 64）、偏移 %#llx（期望 %#llx）、条目 %d（期望 1）、旧缓冲 %d（期望 1）",(unsigned long long)(b2.length/MB),(unsigned long long)off,(unsigned long long)(4*MB),entries_of(mem),nold);
    { uint64_t dd = (uint64_t)g_dev.currentAllocatedSize - dev0, dh = s2a_gpu_alloc_bytes() - hud0;
      CHECK(dd >= 96*MB && dh < MB,"⑬ ② ③ 建块：设备总量涨 %llu MB（期望 ≥ 96）、浮层 GPU 已分配涨 %llu KB（期望 < 1024，零拷贝块不计）",(unsigned long long)(dd/MB),(unsigned long long)(dh>>10)); }
    { uint64_t z0 = atomic_load(&g_nocopy_bytes), z1; uint8_t *m16 = NULL; REQUIRE(!posix_memalign((void **)&m16, 16384, 16*MB));
      @autoreleasepool { id<MTLBuffer> nb = nocopy_buf(m16, 16*MB, nil); REQUIRE(nb); z1 = atomic_load(&g_nocopy_bytes); nb = nil; }
      uint64_t z2 = atomic_load(&g_nocopy_bytes);
      CHECK(z1 - z0 == 16*MB && z2 == z0,"⑭ 单建 16 MB 零拷贝缓冲：记账 +%llu MB（期望 16）；放掉后与建前差 %lld 字节（期望 0）",(unsigned long long)((z1-z0)/MB),(long long)(z2-z0));
      free(m16); }
    { uint8_t *m32 = NULL; REQUIRE(!posix_memalign((void **)&m32, 16384, 32*MB)); uint64_t z0 = atomic_load(&g_nocopy_bytes), d0, d1, h0, h1;
      @autoreleasepool { d0 = (uint64_t)g_dev.currentAllocatedSize; h0 = s2a_gpu_alloc_bytes();
        id<MTLBuffer> x = (__bridge_transfer id<MTLBuffer>)mtl_nocopy_buf(m32, 32*MB), y = (__bridge_transfer id<MTLBuffer>)mtl_nocopy_buf(m32 + 16*MB, 16*MB); REQUIRE(x && y);
        d1 = (uint64_t)g_dev.currentAllocatedSize; h1 = s2a_gpu_alloc_bytes(); x = nil; y = nil; }
      uint64_t z2 = atomic_load(&g_nocopy_bytes);
      CHECK(d1 - d0 == 48*MB && h1 - h0 < MB && z2 == z0,"⑮ Vulkan 入口包两个重叠缓冲（32 + 16 MB）：设备总量涨 %llu MB（期望 48）、浮层涨 %llu KB（期望 < 1024）、放掉后记账差 %lld 字节（期望 0）",
            (unsigned long long)((d1-d0)/MB),(unsigned long long)((h1-h0)>>10),(long long)(z2-z0));
      free(m32); }
    { static const char *const fs[3] = {"nvn_mtl.m","../vk/hle_vk.m","../vk/vk_snap.inc"}; static const int want[3] = {1,0,0}; int got[3], same = 1;
      char dir[1024]; snprintf(dir, sizeof dir, "%s", __FILE__); char *sl = strrchr(dir, '/'); if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
      for (int i = 0; i < 3; i++) { char p[1200]; snprintf(p, sizeof p, "%s/../gfx/nvn/%s", dir, fs[i]); NSString *t = [NSString stringWithContentsOfFile:@(p) encoding:NSUTF8StringEncoding error:nil]; REQUIRE(t);
        got[i] = (int)[t componentsSeparatedByString:@"newBufferWithBytesNoCopy:"].count - 1; same &= got[i] == want[i]; }
      CHECK(same,"⑯ 零拷贝缓冲只有一个建法：nvn_mtl.m %d 处（期望 1）、hle_vk.m %d 处、vk_snap.inc %d 处（期望 0、0）",got[0],got[1],got[2]); }
    uint8_t *small = NULL; REQUIRE(!posix_memalign((void **)&small, 16384, 65536)); nvn_be_pool_add(small, 65536);   // ⑩：块建在它之后、排在末尾
    REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 300*MB, 1, &bp, &off, &gpu));
    id<MTLBuffer> b3 = (__bridge id<MTLBuffer>)bp;
    CHECK(b3.length==96*MB && off==12*MB && entries_of(mem)==2,"④ 查 300 MB 起长度 1：缓冲 %llu MB（期望 96）、偏移 %#llx（期望 %#llx）、条目 %d（期望 2）",(unsigned long long)(b3.length/MB),(unsigned long long)off,(unsigned long long)(12*MB),entries_of(mem));
    { pthread_mutex_lock(&g_mu); int is = -1, last_is_b3 = g_npool > 0 && g_pools[g_npool - 1].buf == b3; for (int i = 0; i < g_npool; i++) if (g_pools[i].key == small) is = i;
      REQUIRE(is >= 0 && last_is_b3); pool_remove_at(is); pthread_mutex_unlock(&g_mu);
      uint8_t *small2 = NULL; REQUIRE(!posix_memalign((void **)&small2, 16384, 65536)); nvn_be_pool_add(small2, 65536);   // 新池占住块原来的下标（末尾）
      REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 300*MB, 1, &bp, &off, &gpu));
      CHECK((__bridge id<MTLBuffer>)bp == b3 && off == 12*MB && entries_of(mem) == 2, "⑩ 删掉排在前面的小池（④ 的块挪进它的位置）后再查 300 MB 处：同一块缓冲 %d、偏移 %#llx（期望 1、%#llx）、条目 %d（期望 2，不另建）",
            (__bridge id<MTLBuffer>)bp == b3, (unsigned long long)off, (unsigned long long)(12*MB), entries_of(mem)); }
    const uint8_t *c = addr_cpu((uint64_t)(uintptr_t)mem + 500*MB, 4);
    CHECK(c==mem+500*MB && entries_of(mem)==2,"⑤ CPU 读 500 MB 处：给游戏地址本身 %d、条目 %d（期望 2，不建块）",c==mem+500*MB,entries_of(mem));
    { uint32_t pat[4]={0x11223344,0x55667788,0x99aabbcc,0xddeeff00}; memcpy(mem+100*MB+16,pat,16);
      REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)mem + 100*MB + 16, 16, &bp, &off, &gpu)); id<MTLBuffer> src=(__bridge id<MTLBuffer>)bp;
      id<MTLBuffer> dst=[g_dev newBufferWithLength:16 options:MTLResourceStorageModeShared]; id<MTLCommandQueue> q=[g_dev newCommandQueue];
      id<MTLCommandBuffer> cb=[q commandBuffer]; id<MTLBlitCommandEncoder> be=[cb blitCommandEncoder];
      [be copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:0 size:16]; [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
      CHECK(!memcmp(dst.contents,pat,16),"⑥ GPU 经块的缓冲拷出 CPU 写的 16 字节：一致 %d",!memcmp(dst.contents,pat,16)); }
    // ⑪ ⑫ 块范围里有被脏页跟踪设成只读的页（上传过的贴图存储）时建块：GPU 读、写这块缓冲都要落到游戏内存（11-19：建块时范围里有只读页，GPU 写整块无声丢失）
    { nvn_dirty_add_range(mem, SZ); uint8_t *ro = mem + 196*MB, *in = mem + 200*MB, *outp = mem + 204*MB;   // 同在 [192, 208) MB 这一步长
      const uint32_t pin[4]={0x0badf00d,0x12345678,0x9abcdef0,0x0f1e2d3c}, pout[4]={0xcafebabe,0x31415926,0x27182818,0x16180339}; memcpy(in,pin,16); memset(outp,0,16);
      nvn_dirty_protect(ro, nvn_dirty_page_size());
      CHECK(nvn_dirty_page_armed(nvn_dirty_span(ro, 1), ro),"⑪ 前提：196 MB 那页已设只读（脏页跟踪）");
      REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)in, 16, &bp, &off, &gpu)); id<MTLBuffer> ch=(__bridge id<MTLBuffer>)bp; uint64_t base=(uint64_t)((uintptr_t)in - off);
      CHECK(base <= (uint64_t)(uintptr_t)ro && (uint64_t)(uintptr_t)ro < base + ch.length,"⑪ 前提：新建的块盖住那页只读页（块 [%+lld, +%llu MB)）",(long long)(base - (uint64_t)(uintptr_t)mem)/(long long)MB,(unsigned long long)(ch.length/MB));
      id<MTLBuffer> dst=[g_dev newBufferWithLength:16 options:MTLResourceStorageModeShared], src=[g_dev newBufferWithBytes:pout length:16 options:MTLResourceStorageModeShared];
      id<MTLCommandQueue> q=[g_dev newCommandQueue]; id<MTLCommandBuffer> cb=[q commandBuffer]; id<MTLBlitCommandEncoder> be=[cb blitCommandEncoder];
      [be copyFromBuffer:ch sourceOffset:off toBuffer:dst destinationOffset:0 size:16];
      [be copyFromBuffer:src sourceOffset:0 toBuffer:ch destinationOffset:off + 4*MB size:16]; [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
      CHECK(cb.status==MTLCommandBufferStatusCompleted && !memcmp(dst.contents,pin,16),"⑪ GPU 经这块读 CPU 写的 16 字节：一致 %d（命令缓冲状态 %ld）",!memcmp(dst.contents,pin,16),(long)cb.status);
      CHECK(!memcmp(outp,pout,16),"⑫ GPU 经这块写的 16 字节落到游戏内存：一致 %d（读回 %08x…，期望 %08x…）",!memcmp(outp,pout,16),((uint32_t *)outp)[0],pout[0]);
      nvn_dirty_remove_range(mem); }
    nvn_be_pool_del(mem);
    { pthread_mutex_lock(&g_mu); int nb = g_nbig; pthread_mutex_unlock(&g_mu);   // 注销按回放顺序：游戏释放后再过两次提交才回收（pool_reap），期间照旧可查
      CHECK(nb==1 && entries_of(mem)==3 && aliases()==1,"⑦ 刚注销：大池记录 %d、块条目 %d、别名 %d（期望 1、3、1：[96, 160)、[288, 384)、⑪ 的 [192, 224) 三块，到期前照旧可查）",nb,entries_of(mem),aliases()); }
    pthread_mutex_lock(&g_mu); g_sub_serial += 2; pool_reap(0, 0); pthread_mutex_unlock(&g_mu);   // 过两次提交：nvn_be_sub_begin 里回收的那一步（它本身要配对的提交收尾，这里直接走回收）
    { pthread_mutex_lock(&g_mu); int nb = g_nbig; pthread_mutex_unlock(&g_mu);
      CHECK(nb==0 && entries_of(mem)==0,"⑦ 池注销：大池记录 %d、块条目 %d（期望都 0）",nb,entries_of(mem)); }
    CHECK(aliases()==0,"⑨ 池注销后：指着被 ③ 加长替下的旧块缓冲的别名条目 %d（期望 0；旧块不在池表里，原先留下指向已放缓冲的条目）",aliases());
    // ⑰ 进程内重开一局（会话关 → 开）后大池记录要清（D-Q349 等 8 份诊断「insertObject:atIndex: object cannot be nil」，都在重开后的那局）：期望手写——
    //   重开前登记一个 640 MB 大池、查 100 MB 处建块；重开后大池记录 0；同一块内存重新登记、查同一处建块、再按 40 MB 查（加长）都成功、条目 1、旧块缓冲 1。
    //   旧实现：重开后大池记录仍 1，块表指着旧池表下标，重新登记后查同一处直接用旧下标读新表，加长时把空缓冲塞进 old 抛异常
    { uint8_t *m2 = NULL; REQUIRE(!posix_memalign((void **)&m2, 16*MB, SZ)); nvn_be_pool_add(m2, SZ);
      REQUIRE(mtl_gpu_addr((uint64_t)(uintptr_t)m2 + 100*MB, 64, &bp, &off, &gpu));
      REQUIRE(!nvn_be_shutdown_session()); nvn_be_begin_session();
      pthread_mutex_lock(&g_mu); int nb = g_nbig; pthread_mutex_unlock(&g_mu);
      CHECK(nb==0,"⑰ 重开后大池记录 %d（期望 0）",nb);
      nvn_be_pool_add(m2, SZ);
      int a1 = mtl_gpu_addr((uint64_t)(uintptr_t)m2 + 100*MB, 64, &bp, &off, &gpu), a2 = mtl_gpu_addr((uint64_t)(uintptr_t)m2 + 100*MB, 40*MB, &bp, &off, &gpu);
      pthread_mutex_lock(&g_mu); int nold = g_nbig ? (int)g_big[0].old.count : -1; nb = g_nbig; pthread_mutex_unlock(&g_mu);
      CHECK(a1 && a2 && nb==1 && entries_of(m2)==1 && nold==1,"⑰ 重开后同一块内存重新登记：查 %d、加长 %d、大池记录 %d、条目 %d、旧块缓冲 %d（期望 1 1 1 1 1）",a1,a2,nb,entries_of(m2),nold); }
    printf("%s t_nvn_big_pool 子进程（缺省）：%u 项，%u 项失败\n",failures?"✗":"✓",checks,failures);
    return failures!=0;
}
int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout,NULL,_IOLBF,0);
    if (argc==3 && !strcmp(argv[1],"--child")) return child(atoi(argv[2]));
    unsigned bad=0; static const char *const modes[6]={"1","0","2","3","4","5"};   // "3" = ㉒ ㉓，"4" = ㉘，"5" = ㉙
    for (int m=0; m<6; m++) {
        fflush(NULL); pid_t pid=fork(); REQUIRE(pid>=0);
        if (!pid) { execl(argv[0],argv[0],"--child",modes[m],(char *)NULL); _exit(127); }
        int st=0; pid_t w; do { w=waitpid(pid,&st,0); } while (w<0 && errno==EINTR); REQUIRE(w==pid);
        bad+=!(WIFEXITED(st) && WEXITSTATUS(st)==0);
    }
    printf("%s t_nvn_big_pool：缺省 / DM_NVN_POOL_CHUNKS=0 / 状态表存取 / 缓冲合计上限 / 诊断的数六个子进程，%u 个不过（大内存池按块用到才包）\n",bad?"✗":"✓",bad);
    return bad!=0;
} }
