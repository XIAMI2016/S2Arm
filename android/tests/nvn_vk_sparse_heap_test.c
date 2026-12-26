// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 只替换驱动分配和提交。页、事务、尾部、在途引用走后端同一份实现。
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_backend.h"
#include "vk_device.h"
#include "nvn_vk_memacct.h"

static unsigned allocations, frees, errors;
static VkResult alloc_error;
#define VKLOG(...) do { errors++; fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
static VkResult ma_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, VkDeviceMemory *m, int cat) {
    (void)d;
    assert(cat == NVK_MA_SPARSE && ai->allocationSize == (32u << 20));
    if (alloc_error) return alloc_error;
    *m = (VkDeviceMemory)(uintptr_t)++allocations;
    return VK_SUCCESS;
}
static void dq_raw_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    assert(m);
    frees++;
}
static int64_t billed;
static void ma_sparse_delta(uint32_t bucket, int64_t delta) { (void)bucket; billed += delta; }
static int fail_bind, trace;
static VkResult dq_raw_queue_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    (void)q;
    assert(n == 1);
    if (!si->commandBufferCount) {
        assert(si->signalSemaphoreCount == 1 && !si->waitSemaphoreCount);
        assert((uintptr_t)si->pSignalSemaphores[0] == 1 && (uintptr_t)f == 3);
        trace = trace * 10 + 1;
    } else {
        assert(si->waitSemaphoreCount == 1 && (uintptr_t)si->pWaitSemaphores[0] == 2);
        assert(*si->pWaitDstStageMask == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT && (uintptr_t)f == 5);
        trace = trace * 10 + 3;
    }
    return VK_SUCCESS;
}
static VkResult dq_raw_queue_bind_sparse(VkQueue q, const VkBindSparseInfo *bi, VkFence f) {
    (void)q;
    assert(bi->waitSemaphoreCount == (trace == 1) && bi->signalSemaphoreCount == 1);
    if (trace) assert((uintptr_t)bi->pWaitSemaphores[0] == 1);
    assert((uintptr_t)bi->pSignalSemaphores[0] == 2 && (uintptr_t)f == 4);
    trace = trace * 10 + 2;
    return fail_bind ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}
#include "nvn_vk_sparse_heap.h"

// 负对照只接受命中预期断言的退出码，不把任意异常退出当成命中。
#define HEAP_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "【红】 %s:%d  %s\n", __FILE__, __LINE__, #cond); exit(1); \
} } while (0)

static void features(void) {
    for (unsigned bits = 0; bits < 32; bits++) {
        VkPhysicalDeviceFeatures hw = {.sparseBinding = bits & 1, .sparseResidencyImage2D = (bits >> 1) & 1,
                                       .sparseResidencyAliased = (bits >> 4) & 1}, on = {0};
        s2a_vk_sparse_features(&on, &hw, bits & 4 ? VK_QUEUE_SPARSE_BINDING_BIT : 0, (bits >> 3) & 1);
        assert(on.sparseBinding == ((bits & 15) == 15) && on.sparseResidencyImage2D == on.sparseBinding);
        assert(on.sparseResidencyAliased == (bits == 31));
    }
}

static void blocks(void) {
    struct sp_page *p[513];
    for (int i = 0; i < 513; i++) {
        p[i] = sp_alloc(0);
        assert(p[i] && sp_offset(p[i]) == (unsigned)(i % 512) * 65536u);
    }
    assert(allocations == 2 && !frees && sp.live == 513);
    struct sp_page *other = sp_alloc(1);
    assert(other && allocations == 3);
    for (int i = 0; i < 513; i++) sp_unref(p[i]);
    sp_unref(other);
    assert(sp.live == 0 && frees == 1 && sp.blocks == 2);
    sp_reset();
    assert(frees == allocations);
}

static void tails(void) {
    struct sp_image im = {.layers=2};
    struct sp_shape s = {.count=2, .req={
        {.formatProperties={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT},
         .imageMipTailOffset=65536, .imageMipTailStride=196608, .imageMipTailSize=65536},
        {.formatProperties={.aspectMask=VK_IMAGE_ASPECT_METADATA_BIT, .flags=VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT},
         .imageMipTailOffset=393216, .imageMipTailSize=65536}}};
    assert(sp_tails(&im, &s) && im.ntail == 3 && sp.live == 3);
    assert(im.opaque[1].resourceOffset == 262144 && im.opaque[2].flags == VK_SPARSE_MEMORY_BIND_METADATA_BIT);
    assert(im.tails[0] != im.tails[1] && im.tails[1] != im.tails[2] && !im.tails[0]->key && !im.tails[2]->key);
    sp_free_image(&im);
    sp_reset();
}

static void transactions(void) {
    struct sp_image im = {.w=256, .h=129, .layers=1, .format=37, .info={.tile_w=128, .tile_h=128,
        .tile_d=1, .miptail_first_lod=1, .aliased=1}};
    assert(sp_slots(&im));
    struct sp_batch a = {0}, b = {0}, c = {0};
    nvn_gpu_sparse_tile t[] = {{.share_key=65536}, {.share_key=131072, .flags=NVN_GPU_SPARSE_KEEP},
        {.tile_x=1, .share_key=131072}, {.tile_y=1}};
    assert(sp_stage(&a, &im, t, 4) == NVN_GPU_OK);
    assert(!t[0].flags && (t[1].flags & NVN_GPU_SPARSE_NEW) && (t[2].flags & NVN_GPU_SPARSE_REUSED));
    assert(sp.live == 2);
    sp_publish(&a);
    assert(!a.replace && a.groups->n == 3 && a.groups->binds[2].extent.height == 1);
    a.sent_bind = 1;
    sp_discard(&a);
    assert(billed == 131072);
    struct sp_page *old = im.slots[2].page;
    for (int i = 0; i < 4; i++) t[i].flags = NVN_GPU_SPARSE_UNMAP;
    uint64_t returned = nvn_gpu_sparse_return_gen();
    assert(sp_stage(&b, &im, t, 4) == NVN_GPU_OK);
    sp_publish(&b);
    assert(b.replace && sp.live == 2);
    assert(nvn_gpu_sparse_return_gen() == returned);
    struct sp_page *fresh = sp_alloc(0);
    assert(fresh != old); // 解除已发，段 fence 尚未退休
    sp_unref(fresh);
    returned = nvn_gpu_sparse_return_gen();
    b.sent_bind = 1;
    sp_discard(&b);
    HEAP_CHECK(nvn_gpu_sparse_return_gen() == returned + 1);
    assert(!billed);
    assert(sp.live == 1);
    t[0] = (nvn_gpu_sparse_tile){.share_key=131072};
    assert(sp_stage(&c, &im, t, 1) == NVN_GPU_OK && (t[0].flags & NVN_GPU_SPARSE_REUSED));
    sp_discard(&c); // abort 不发布
    assert(!im.slots[0].page && sp.live == 1);
    nvn_gpu_sparse_phys_drop(131072, 196608);
    assert(!sp.live);
    sp_free_image(&im);
    sp_reset();
}

static void pending(void) {
    struct sp_image im = {.w=128, .h=128, .layers=1, .info={.tile_w=128, .tile_h=128, .miptail_first_lod=1}};
    assert(sp_slots(&im));
    nvn_gpu_sparse_tile t = {.share_key=65536, .flags=NVN_GPU_SPARSE_KEEP};
    struct sp_batch failed = {0}, first = {0}, unmap = {0}, next = {0};
    assert(sp_stage(&failed, &im, &t, 1) == NVN_GPU_OK);
    sp_publish(&failed);
    sp_discard(&failed);
    assert(!sp.live && !im.slots[0].page); // 绑定失败的写页不能被当作有效内容留存
    assert(sp_stage(&first, &im, &t, 1) == NVN_GPU_OK && (t.flags & NVN_GPU_SPARSE_NEW));
    sp_publish(&first);
    first.sent_bind = 1;
    sp_discard(&first);
    nvn_gpu_sparse_tile off = {.flags=NVN_GPU_SPARSE_UNMAP};
    assert(sp_stage(&unmap, &im, &off, 1) == NVN_GPU_OK);
    sp_publish(&unmap);
    unmap.sent_bind = 1;
    nvn_gpu_sparse_tile other = {.share_key=131072};
    assert(sp_stage(&next, &im, &other, 1) == NVN_GPU_OK);
    sp_publish(&next);
    assert(next.replace && sp.live == 2); // 前次解除还在途，不能把这格当成从未绑定过
    sp_discard(&unmap);
    next.sent_bind = 1;
    sp_discard(&next);
    struct sp_batch back = {0};
    assert(sp_stage(&back, &im, &t, 1) == NVN_GPU_OK && (t.flags & NVN_GPU_SPARSE_REUSED));
    sp_publish(&back);
    back.sent_bind = 1;
    sp_discard(&back);
    sp_free_image(&im);
    nvn_gpu_sparse_phys_drop(65536, 131072);
    assert(!sp.live && !billed);
    sp_reset();
}

static void sequences(void) {
    VkSubmitInfo commands = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount=2};
    for (int replace = 0; replace < 2; replace++) {
        for (fail_bind = 0; fail_bind < 2; fail_bind++) {
            struct sp_batch b = {.ni=1, .before=(VkSemaphore)1, .ready=(VkSemaphore)2,
                                 .before_done=(VkFence)3, .bind_done=(VkFence)4, .replace=replace};
            trace = 0;
            VkResult r = sp_submit(&b, VK_NULL_HANDLE, &commands, (VkFence)5);
            assert(r == (fail_bind ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS));
            assert(trace == (replace ? (fail_bind ? 12 : 123) : (fail_bind ? 2 : 23)));
            assert(b.sent_before == replace && b.sent_bind == !fail_bind && b.bind_failed == fail_bind);
        }
    }
}

static void budget(void) {
    struct sp_image im = {.w=256, .h=128, .layers=1, .info={.tile_w=128, .tile_h=128, .miptail_first_lod=1}};
    assert(sp_slots(&im));
    sp.max_blocks = 1;
    struct sp_page *p[511];
    for (int i = 0; i < 511; i++) p[i] = sp_alloc(0);
    struct sp_batch b = {0};
    nvn_gpu_sparse_tile pair[] = {{0}, {.tile_x=1}};
    unsigned prior = errors;
    assert(sp_stage(&b, &im, pair, 2) == NVN_GPU_E_OOM);
    assert(sp.rejected == 1 && errors == prior + 1 && sp.live == 511);
    struct sp_batch next = {0};
    int result = sp_stage(&next, &im, pair, 1);
    printf("budget E_OOM=%d, next before retire=%d (want 0)\n", NVN_GPU_E_OOM, result);
    assert(result == NVN_GPU_OK && !b.groups && pair[0].flags == NVN_GPU_SPARSE_NEW && !pair[1].flags);
    sp_discard(&next);
    assert(!im.recording && sp.live == 511);
    nvn_gpu_sparse_tile invalid = {.level=2};
    assert(sp_stage(&b, &im, &invalid, 1) == NVN_GPU_E_ARG && !im.recording && !b.groups);
    sp_unref(p[510]);
    assert(sp_stage(&b, &im, pair, 2) == NVN_GPU_OK && sp.live == 512);
    sp_discard(&b);
    assert(sp.live == 510);
    for (int i = 0; i < 510; i++) sp_unref(p[i]);
    sp_free_image(&im);
    sp_reset();
}

// 块数尚未触顶，驱动拒绝下一块。先前预留的三页仍能提交，非 OOM 错误不能降级。
static void allocation_pressure(void) {
    struct sp_image im = {.w=512, .h=128, .layers=1, .info={.tile_w=128, .tile_h=128, .miptail_first_lod=1}};
    assert(sp_slots(&im));
    struct sp_page *busy[SP_PAGES-3];
    for (int i = 0; i < SP_PAGES-3; i++) busy[i] = sp_alloc(0);
    sp.max_blocks = 2;
    struct sp_batch b = {0};
    nvn_gpu_sparse_tile tiles[4];
    for (int i = 0; i < 4; ++i) tiles[i] = (nvn_gpu_sparse_tile){.tile_x=i, .flags=NVN_GPU_SPARSE_OPTIONAL};
    alloc_error = VK_ERROR_DEVICE_LOST;
    HEAP_CHECK(sp_stage(&b, &im, tiles, 4) != NVN_GPU_OK && !b.groups && sp.live == SP_PAGES-3);
    alloc_error = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (int i = 0; i < 4; ++i) tiles[i].flags = 0;
    HEAP_CHECK(sp_stage(&b, &im, tiles, 4) == NVN_GPU_E_OOM && !b.groups && sp.live == SP_PAGES-3);
    for (int i = 0; i < 4; ++i) tiles[i].flags = NVN_GPU_SPARSE_OPTIONAL;
    const int rc = sp_stage(&b, &im, tiles, 4);
    HEAP_CHECK(rc == NVN_GPU_OK && b.groups && b.groups->n == 3 && sp.blocks == 1);
    assert(tiles[3].flags == NVN_GPU_SPARSE_DEFERRED);
    sp_publish(&b); b.sent_bind = 1; sp_discard(&b);
    for (int i = 0; i < 3; ++i) assert(tiles[i].flags == NVN_GPU_SPARSE_NEW && im.slots[i].bound);
    assert(!im.slots[3].bound && sp.live == SP_PAGES);
    alloc_error = VK_SUCCESS;
    const uint64_t returned = nvn_gpu_sparse_return_gen();
    sp_free_image(&im);
    assert(nvn_gpu_sparse_return_gen() == returned + 3);
    for (int i = 0; i < SP_PAGES-3; ++i) sp_unref(busy[i]);
    assert(!sp.live && !billed);
    sp_reset();
}

static void retained(void) {
    unsigned wrong = 0;
    for (int alias = 0; alias <= 1; alias++) {
        struct sp_image a = {.w=512, .h=512, .layers=2, .image=(VkImage)1,
            .info={.tile_w=128, .tile_h=128, .miptail_first_lod=2, .aliased=alias}};
        struct sp_image b = a;
        b.image = (VkImage)2;
        assert(sp_slots(&a) && sp_slots(&b));
        struct sp_batch first = {0}, off = {0}, conflict = {0};
        nvn_gpu_sparse_tile page = {.share_key=SP_PAGE, .flags=NVN_GPU_SPARSE_KEEP};
        assert(sp_stage(&first, &a, &page, 1) == NVN_GPU_OK);
        assert(sp_stage(&conflict, &a, &page, 1) == NVN_GPU_E_ORDER);
        assert(sp_stage(&conflict, &b, &page, 1) == NVN_GPU_E_ORDER);
        sp_discard(&conflict);
        sp_publish(&first);
        first.sent_bind = 1;
        sp_discard(&first);
        nvn_gpu_sparse_tile unmap = {.flags=NVN_GPU_SPARSE_UNMAP};
        assert(sp_stage(&off, &a, &unmap, 1) == NVN_GPU_OK);
        sp_publish(&off);
        off.sent_bind = 1;
        sp_discard(&off);
        nvn_gpu_sparse_tile cases[] = {{0}, {.tile_x=1}, {.tile_y=1}, {.level=1}, {.layer=1}, {0}, {0}};
        for (unsigned i=0; i<7; i++) {
            struct sp_batch next = {0};
            if (i == 6) { // 销毁重建，连 VkImage 句柄和宿主结构地址都复用。
                sp_free_image(&a);
                a.slots = NULL;
                assert(sp_slots(&a));
            }
            cases[i].share_key = SP_PAGE;
            assert(sp_stage(&next, i == 5 ? &b : &a, &cases[i], 1) == NVN_GPU_OK);
            unsigned expected = (alias || !i) ? NVN_GPU_SPARSE_REUSED : NVN_GPU_SPARSE_NEW;
            if (cases[i].flags != expected) {
                fprintf(stderr, "FAIL retained alias=%d case=%u want=%u got=%u\n", alias, i, expected, cases[i].flags);
                wrong++;
            }
            sp_discard(&next); // 放弃不改上次实际绑定的位置
        }
        // 解绑还在途时换格再换回（P1-2 回归）：段1 键 K→格0，段2 解绑格0+改绑格1（旧页在途，新分配一页），
        // 段3 解绑格1+换回格0；无别名设备上旧页必须失效，段3 只能返回 NEW，不得误返 REUSED。
        {
            const unsigned mask = NVN_GPU_SPARSE_NEW | NVN_GPU_SPARSE_REUSED;
            struct sp_batch s1 = {0}, s2 = {0}, s3 = {0};
            nvn_gpu_sparse_tile t1 = {.tile_x=0, .share_key=SP_PAGE * 2, .flags=NVN_GPU_SPARSE_KEEP};
            assert(sp_stage(&s1, &a, &t1, 1) == NVN_GPU_OK && (t1.flags & mask) == NVN_GPU_SPARSE_NEW);
            sp_publish(&s1);
            s1.sent_bind = 1;
            nvn_gpu_sparse_tile t2[2] = {
                {.tile_x=0, .flags=NVN_GPU_SPARSE_UNMAP},
                {.tile_x=1, .share_key=SP_PAGE * 2, .flags=NVN_GPU_SPARSE_KEEP},
            };
            assert(sp_stage(&s2, &a, t2, 2) == NVN_GPU_OK);
            assert((t2[1].flags & mask) == (alias ? NVN_GPU_SPARSE_REUSED : NVN_GPU_SPARSE_NEW));
            sp_publish(&s2);
            s2.sent_bind = 1;
            // 段1、段2 退休后旧页引用归零（新页仍被格1 引用），若未从键表摘除，段3 换回格0 会命中旧页误返 REUSED。
            sp_discard(&s1);
            sp_discard(&s2);
            nvn_gpu_sparse_tile t3[2] = {
                {.tile_x=1, .flags=NVN_GPU_SPARSE_UNMAP},
                {.tile_x=0, .share_key=SP_PAGE * 2, .flags=NVN_GPU_SPARSE_KEEP},
            };
            assert(sp_stage(&s3, &a, t3, 2) == NVN_GPU_OK);
            unsigned expect3 = alias ? NVN_GPU_SPARSE_REUSED : NVN_GPU_SPARSE_NEW;
            if ((t3[1].flags & mask) != expect3) {
                fprintf(stderr, "FAIL inflight-unmap alias=%d want=%u got=%u\n", alias, expect3, t3[1].flags & mask);
                wrong++;
            }
            sp_publish(&s3);
            s3.sent_bind = 1;
            sp_discard(&s3);
        }
        sp_free_image(&a);
        sp_free_image(&b);
        nvn_gpu_sparse_phys_drop(SP_PAGE, 3*SP_PAGE);
        assert(!sp.live && !billed);
        sp_reset();
    }
    assert(!wrong);
}

static void keys(void) {
    struct sp_image a = {.w=256, .h=128, .layers=1, .format=1,
        .info={.tile_w=128, .tile_h=128, .miptail_first_lod=1}};
    struct sp_image b = a;
    b.format = 2;
    assert(sp_slots(&a) && sp_slots(&b));
    struct sp_batch batch = {0};
    nvn_gpu_sparse_tile pair[] = {{.share_key=65536, .flags=NVN_GPU_SPARSE_KEEP},
                                  {.tile_x=1, .share_key=65536, .flags=NVN_GPU_SPARSE_KEEP}};
    assert(sp_stage(&batch, &a, pair, 2) == NVN_GPU_OK);
    assert(sp.live == 2 && sp.conflicts == 1 && (pair[1].flags & NVN_GPU_SPARSE_NEW));
    sp_discard(&batch);
    a.info.aliased = b.info.aliased = 1;
    assert(sp_stage(&batch, &a, pair, 2) == NVN_GPU_OK);
    assert(sp_stage(&batch, &b, pair, 1) == NVN_GPU_OK && (pair[0].flags & NVN_GPU_SPARSE_NEW));
    assert(sp.live == 2); // 同键异格式
    sp_publish(&batch);
    batch.sent_bind = 1;
    sp_discard(&batch);
    assert(billed == 2*65536);
    nvn_gpu_sparse_phys_drop(65536, 131072);
    assert(sp.live == 2); // 在用引用都还在
    struct sp_batch replacement = {0};
    assert(sp_stage(&replacement, &a, pair, 1) == NVN_GPU_OK && (pair[0].flags & NVN_GPU_SPARSE_NEW));
    assert(sp.live == 3);
    nvn_gpu_sparse_tile unmap = {.flags=NVN_GPU_SPARSE_UNMAP};
    assert(sp_stage(&replacement, &a, &unmap, 1) == NVN_GPU_OK && replacement.groups->n == 1);
    assert(sp.live == 2 && !replacement.groups->binds[0].memory);
    sp_publish(&replacement);
    sp_discard(&replacement); // 注入绑定失败，原绑定仍存活
    assert(a.slots[0].page == a.slots[0].bound && a.slots[0].bound && billed == 2*65536);
    sp_free_image(&a);
    sp_free_image(&b);
    assert(!sp.live && !billed);
    sp_reset();
}

static void *drop_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 256; i++) nvn_gpu_sparse_phys_drop(65536, 131072);
    return NULL;
}
static void race(void) {
    pthread_t th;
    assert(!pthread_create(&th, NULL, drop_thread, NULL));
    struct sp_image im = {.w=128, .h=128, .layers=1, .info={.tile_w=128, .tile_h=128, .miptail_first_lod=1, .aliased=1}};
    assert(sp_slots(&im));
    for (int i = 0; i < 256; i++) {
        struct sp_batch b = {0};
        nvn_gpu_sparse_tile t = {.share_key=65536, .flags=NVN_GPU_SPARSE_KEEP};
        pthread_mutex_lock(&sp_mu);
        assert(sp_stage(&b, &im, &t, 1) == NVN_GPU_OK);
        pthread_mutex_unlock(&sp_mu);
        pthread_mutex_lock(&sp_mu);
        sp_publish(&b);
        b.sent_bind = 1;
        sp_discard(&b);
        pthread_mutex_unlock(&sp_mu);
    }
    assert(!pthread_join(th, NULL));
    nvn_gpu_sparse_phys_drop(65536, 131072);
    sp_free_image(&im);
    assert(!sp.live && !billed);
    sp_reset();
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    features();
    blocks();
    tails();
    transactions();
    pending();
    puts("【负对照开始】拒绝超预算、无别名 GPU 写页冲突、两种绑定失败");
    budget();
    allocation_pressure();
    retained();
    keys();
    sequences();
    puts("【负对照结束】");
    race();
    assert(frees == allocations);
    puts("sparse PASS features=32 heap=513+1 tails transactions budget allocation-pressure delayed-return keys submit=4 concurrent-drop=256");
}
