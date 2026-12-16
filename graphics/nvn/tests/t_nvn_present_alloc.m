// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 上屏分配器（票号 % 3 轮用）要等它上一次的命令缓冲在 GPU 上做完才能再用，不能按 g_pq_done（「已交出」）判。
//   显示链接回调取下一张时就把上一张记成交出（不等 GPU），GPU 落后三次上屏时按 g_pq_done 放行，Metal 4 上 reset 掉的分配器底下
//   还有在跑的命令缓冲 → GPU 地址缺页。直接包含生产 nvn_mtl.m，走真 present_now；用 Metal 3（没有分配器，等错了也不会缺页，判的是等不等）。
//   GPU 卡住的办法：上屏命令缓冲先等一个外部事件（ext_wait，同 Vulkan 层交来的帧），事件不发 GPU 就停在那里，发了才做完。
//   判据（期望值手写，不读被测的状态）：
//   ① 30 号票（槽 0）交出后 GPU 卡在外部事件上：在途 1 个
//   ② 照显示链接回调把 g_pq_done 推到 32（GPU 还没做完 30 号）后，同槽 33 号票 300 ms 内不得交出
//   ③ 发事件、30 号在 GPU 上做完后，33 号 2 s 内交出，在途归 0
//   不开抗锯齿 / MetalFX / FSR：那几样中间图各有自己的忙标记，会让 33 号因别的原因等住
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）
#include "s2a_t_result.h"

static int bad, checks;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) bad++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static CAMetalLayer *g_test_layer;
__attribute__((used, visibility("default"))) void *s2a_mac_front_layer(void) { return (__bridge void *)g_test_layer; }

static tex_t g_tex; static _Atomic int g_tk_ret = -1, g_tk_done;
static void *ticket_thread(void *a) {
    uint64_t tk = (uint64_t)(uintptr_t)a; int r;
    @autoreleasepool { r = present_now(&g_tex, 1 / 60.0, tk, tk, NULL, nil, 0); }
    atomic_store(&g_tk_ret, r); atomic_store(&g_tk_done, 1); return NULL;
}
static void ticket_start(uint64_t tk, pthread_t *th) { atomic_store(&g_tk_done, 0); atomic_store(&g_tk_ret, -1); pthread_create(th, NULL, ticket_thread, (void *)(uintptr_t)tk); }
static int ticket_wait(uint64_t ns) { uint64_t t0 = now_ns(); while (!atomic_load(&g_tk_done) && now_ns() - t0 < ns) usleep(1000); return atomic_load(&g_tk_done); }
static int inflight(void) { pthread_mutex_lock(&g_pq_mu); int n = g_pq_inflight; pthread_mutex_unlock(&g_pq_mu); return n; }
static int wait_inflight(int want, uint64_t ns) { uint64_t t0 = now_ns(); while (inflight() != want && now_ns() - t0 < ns) usleep(1000); return inflight() == want; }

int main(void) {
    @autoreleasepool {
        char map[] = "/tmp/t_present_alloc_map_XXXXXX"; int fd = mkstemp(map); if (fd < 0) return 2; close(fd); setenv("DM_NVN_SHMAP", map, 1);
        setenv("NXGAL_BE", "mtl3", 1); setenv("S2A_ANTI_ALIASING", "None", 1); setenv("S2A_SCALING_FILTER", "Bilinear", 1);
        mtl_init();
        VERIFY(g_m3, "Metal 3 后端（NXGAL_BE=mtl3）");
        pthread_mutex_lock(&g_pq_mu); g_link_owns_layer = 1; pthread_mutex_unlock(&g_pq_mu);   // 显示链接模式
        g_test_layer = [CAMetalLayer layer]; g_test_layer.drawableSize = CGSizeMake(128, 72);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:36 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> src = [g_dev newTextureWithDescriptor:td];
        memset(&g_tex, 0, sizeof g_tex); g_tex.magic = MAGIC('T', 'E', 'X', 0); g_tex.serial = mtl_ext_tex((__bridge void *)src);
        VERIFY(front_metal_layer() == (__bridge void *)g_test_layer, "无窗口出图层接上 front_metal_layer");
        g_present_stall_ns = 0;
        id<MTLSharedEvent> ev = [g_dev newSharedEvent]; ev.signaledValue = 0; g_ext_ev = ev;

        // ① 30 号票（30 % 3 = 槽 0）的上屏命令缓冲先等外部事件 5：GPU 卡住
        pthread_t t1; ext_wait(5); ticket_start(30, &t1);
        int ok1 = ticket_wait(2000000000ull); pthread_join(t1, NULL);
        VERIFY(ok1 && atomic_load(&g_tk_ret) == 1 && inflight() == 1, "30 号交出（返回 %d），GPU 卡在事件上：在途 %d 个（= 1）", atomic_load(&g_tk_ret), inflight());
        // ② 照显示链接回调取下一张时的写法：把 g_pq_done 推到 32（不等 GPU）
        pthread_mutex_lock(&g_pq_mu); if (g_pq_done < 32) g_pq_done = 32; pthread_cond_broadcast(&g_pq_cv); pthread_mutex_unlock(&g_pq_mu);
        pthread_t t2; ticket_start(33, &t2);
        int early = ticket_wait(300000000ull);
        VERIFY(!early && inflight() == 1, "同槽 33 号在 30 号的 GPU 工作做完前没交出（300 ms 内交出 %d，期望 0；在途 %d）", early, inflight());
        // ③ 发事件：30 号在 GPU 上做完，33 号随后交出
        ev.signaledValue = 5;
        int ok2 = ticket_wait(2000000000ull); pthread_join(t2, NULL);
        VERIFY(ok2 && atomic_load(&g_tk_ret) == 1 && wait_inflight(0, 2000000000ull), "发事件后 33 号交出（%d，返回 %d），在途归 0（%d）", ok2, atomic_load(&g_tk_ret), inflight());
        unlink(map);
    }
    return S2A_T_RESULT("t_nvn_present_alloc", bad);
}
