// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 可选的上屏 EASU 放大（AMD FidelityFX FSR1，MIT；原文与被移植的函数见 nvn_vk_easu_license.txt）。
// 默认关：开关是 debug.s2a.nvk_upscale（nvn_plat_flag("nvk_upscale",0)），发布包恒取缺省 0。
// 这里只提供「把源图合成到一张颜色附件」的一段录制；交换链创建参数一个字都不动
// （ci.imageUsage 本来就带 COLOR_ATTACHMENT_BIT）。由 backend_vulkan_wsi.inc 的 present 决定开/关。
#include <dlfcn.h>
#include <math.h>
#include "nvn_vk_easu_spv.h"
#include "nvn_vk_wsi_rotate_spv.h"
#include "nvn_vk_wsi_single_pass_spv.h"

// 打包校验用的标记：libs2arm_android.so 里带上这串字符串就要求 APK 带 assets/licenses/easu-fsr1-LICENSE.txt；
// 不带就不求（见 android/verify-apk.py 的 LICENSE_MARKERS）。
__attribute__((used, retain)) static const char k_easu_license_marker[] = "S2ARM_EASU_ffx_fsr1_mit";

typedef struct {
    float con[4][4];
    float dstOrigin[2];
    float dstSize[2];
    uint32_t swap_rb;
    uint32_t encode_srgb;   // 1 = 目标是无编码语义的 UNORM 交换链图，按 sRGB 写编码字节
    float uprightSize[2];   // 旋转前逻辑窗口尺寸（与 wsi_single_pass.frag 同约定）
    uint32_t transform;     // VkSurfaceTransformFlagBitsKHR: 1=ID, 2=ROT90, 4=ROT180, 8=ROT270
    uint32_t _pad;
} easu_push;
_Static_assert(sizeof(easu_push) == 104, "push constant layout must match easu.frag");

// 8 位四通道（UNORM / SRGB）算同一个族：EASU 逐通道独立，字节序只影响写出时的分量次序。
static int easu_is_8bit_rgba(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_B8G8R8A8_UNORM ||
           f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
}
static int easu_is_srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
}
static int easu_is_bgr(VkFormat f) {
    return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}

// RCAS（FSR1 的第二趟，锐化）：读 EASU 输出（与目标矩形同尺寸的中间图），写交换链。与 rcas.frag 的推送常量一致。
typedef struct {
    float dstOrigin[2];
    float srcMax[2];
    float sharp;            // exp2(-锐化档位)；1 = 最锐
    uint32_t encode_srgb;
} rcas_push;
_Static_assert(sizeof(rcas_push) == 24, "push constant layout must match rcas.frag");

#define EASU_FB_N 8
enum present_pipe { PRESENT_EASU, PRESENT_ROTATE, PRESENT_SINGLE_PASS, PRESENT_PIPE_COUNT };

// 上屏放大快速路径优化开关：1 = 满屏跳清屏 + LOAD_OP_DONT_CARE + 精确 SHADER_READ_ONLY 屏障（保 UBWC）；0 = 回退旧路径。
static int easu_opt_on(void) {
    return nvn_plat_flag("nvk_easu_opt", 1) != 0;
}

// 上屏放大算法开关：1 = 5-tap Catmull-Rom + 邻域抗振铃 + 内联 CAS 锐化（默认）；0 = 回退 12-tap EASU。
static int easu_mode(void) {
    return nvn_plat_flag("nvk_easu_mode", 1) != 0;
}

static struct {
    VkShaderModule vs, fs[PRESENT_PIPE_COUNT], rcas_fs, mp_fs;
    VkShaderModule fs_easu_fast;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkSampler sampler, linear_sampler;
    VkRenderPass pass;
    VkRenderPass pass_dontcare;
    VkPipeline pipe[PRESENT_PIPE_COUNT], rcas_pipe, mp_pipe;   // 全部管线共用 layout / dsl / pass（RCAS 的推送常量落在 EASU 那段范围之内）；mp_pipe = 半精度 EASU（FSR 模式用）
    VkPipeline pipe_easu_fast[40];  // (tr_slot*8)|(full_cover<<2)|(encode_srgb<<1)|swap_rb
    VkFormat fmt;
    int failed[PRESENT_PIPE_COUNT];
    int fast_failed;
    // 交换链图是按 句柄+代 复用的：换代（重建交换链）时整表作废。
    struct { VkImage img; VkImageView view; VkFramebuffer fb; VkExtent2D ext; uint32_t level; } fb[EASU_FB_N];
    unsigned nfb, nextfb;
    uint32_t fgen;
} g_easu;
static pthread_mutex_t g_easu_mu = PTHREAD_MUTEX_INITIALIZER;

// 上屏 pass 的 GPU 时间（诊断）：一对时间戳包住这一 pass，隔一帧回读（不等待，不卡呈现线程）。
// 口径：只含这一 pass 的命令；不含取图等待、不含缓存刷新、不含呈现。
#define EASU_QSLOTS 8u
static struct {
    VkQueryPool pool;
    double period_ns;      // 每个时间戳计数换算成纳秒
    int inited;
    uint32_t slot;
    uint64_t sum_ns, n;
} g_easu_q;

static void easu_q_init_locked(void) {
    if (g_easu_q.inited) return;
    g_easu_q.inited = 1;
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(g.phys, &pp);
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, NULL);
    if (!nq) return;
    VkQueueFamilyProperties *qf = calloc(nq, sizeof *qf);
    if (!qf) return;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, qf);
    uint32_t bits = 0;
    for (uint32_t i = 0; i < nq; i++) if (qf[i].timestampValidBits > bits) bits = qf[i].timestampValidBits;
    free(qf);
    if (!bits || pp.limits.timestampPeriod <= 0.0f) return;   // 这个设备不记，上屏照旧
    VkQueryPoolCreateInfo ci; memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = EASU_QSLOTS * 2u;
    if (vkCreateQueryPool(g.d, &ci, NULL, &g_easu_q.pool) != VK_SUCCESS) { g_easu_q.pool = VK_NULL_HANDLE; return; }
    g_easu_q.period_ns = (double)pp.limits.timestampPeriod;
}

static uint64_t g_easu_hits;   // 诊断：真正走了 EASU 通道的上屏次数（测试与真机读数用）
uint64_t s2a_vk_easu_hits(void) { return __atomic_load_n(&g_easu_hits, __ATOMIC_RELAXED); }
static uint64_t g_rcas_hits;   // 诊断：FSR 第二趟 RCAS 真正录了的次数（宿主用例核 FSR 两趟都走了）
uint64_t s2a_vk_rcas_hits(void) { return __atomic_load_n(&g_rcas_hits, __ATOMIC_RELAXED); }

static void easu_fb_clear_locked(void) {
    for (unsigned i = 0; i < g_easu.nfb; i++) {
        if (g_easu.fb[i].fb) vkDestroyFramebuffer(g.d, g_easu.fb[i].fb, NULL);
        if (g_easu.fb[i].view) vkDestroyImageView(g.d, g_easu.fb[i].view, NULL);
    }
    memset(g_easu.fb, 0, sizeof g_easu.fb);
    g_easu.nfb = g_easu.nextfb = 0;
}

static void tensor_close_locked(void);
// ---------------------------------------------------------------- 中间图（EASU+RCAS 的 EASU 输出 / XEngine 的输出）
// 与目标矩形同尺寸、与交换链同格式。每帧复用：同一队列上，下一帧的首个屏障（源阶段 ALL_COMMANDS）已经排在上一帧全部命令之后。
// 尺寸 / 格式变了才换；换下来的那张可能还在 GPU 上用，先挂进退役表，关后端时统一销毁（表满了就不再回收，只打一行——窗口尺寸极少变）。
typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; VkFramebuffer fb; VkExtent2D ext; VkFormat fmt; int storage; } up_image;
static up_image g_upi;
#define UP_RETIRE_N 8
static up_image g_up_retired[UP_RETIRE_N];
static unsigned g_up_nretired;

static void up_image_destroy(up_image *u) {
    if (u->fb) vkDestroyFramebuffer(g.d, u->fb, NULL);
    if (u->view) vkDestroyImageView(g.d, u->view, NULL);
    if (u->img) vkDestroyImage(g.d, u->img, NULL);
    if (u->mem) vkFreeMemory(g.d, u->mem, NULL);
    memset(u, 0, sizeof *u);
}

// 调用者持 g_easu_mu，且 g_easu.pass 已按 fmt 建好。返回 1 = g_upi 可用。
static int up_target_locked(VkExtent2D ext, VkFormat fmt, int want_storage) {
    if (g_upi.img && g_upi.ext.width == ext.width && g_upi.ext.height == ext.height && g_upi.fmt == fmt &&
        (!want_storage || g_upi.storage)) return 1;
    if (g_upi.img) {
        if (g_up_nretired < UP_RETIRE_N) g_up_retired[g_up_nretired++] = g_upi;
        else { static int once; if (!once++) nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "上屏放大：中间图换得太频繁，旧图不再回收（只打一次）"); }
        memset(&g_upi, 0, sizeof g_upi);
    }
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g.phys, fmt, &fp);
    const int storage = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    if (want_storage && !storage) return 0;
    VkImageCreateInfo ci; memset(&ci, 0, sizeof ci); ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = (VkExtent3D){ext.width, ext.height, 1};
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    up_image u; memset(&u, 0, sizeof u);
    if (vkCreateImage(g.d, &ci, NULL, &u.img) != VK_SUCCESS) return 0;
    VkMemoryRequirements req; vkGetImageMemoryRequirements(g.d, u.img, &req);
    uint32_t type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (type == UINT32_MAX) type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, 0, NULL);
    VkMemoryAllocateInfo ai; memset(&ai, 0, sizeof ai); ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || ma_alloc(g.d, &ai, &u.mem, NVK_MA_WSI) != VK_SUCCESS ||
        vkBindImageMemory(g.d, u.img, u.mem, 0) != VK_SUCCESS) { up_image_destroy(&u); return 0; }
    VkImageViewCreateInfo vi; memset(&vi, 0, sizeof vi); vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = u.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(g.d, &vi, NULL, &u.view) != VK_SUCCESS) { up_image_destroy(&u); return 0; }
    VkFramebufferCreateInfo fi; memset(&fi, 0, sizeof fi); fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = g_easu.pass; fi.attachmentCount = 1; fi.pAttachments = &u.view;
    fi.width = ext.width; fi.height = ext.height; fi.layers = 1;
    if (vkCreateFramebuffer(g.d, &fi, NULL, &u.fb) != VK_SUCCESS) { up_image_destroy(&u); return 0; }
    u.ext = ext; u.fmt = fmt; u.storage = storage;
    g_upi = u;
    char b[160]; snprintf(b, sizeof b, "上屏放大：中间图 %ux%u 格式 %d（可存储 %d）", ext.width, ext.height, (int)fmt, storage);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
    return 1;
}

// ---------------------------------------------------------------- 华为 XEngine 空域 GPU 超分（Graphics Accelerate Kit，API 12 起）
// 运行期 dlopen libxengine.so（系统 NDK 库，不在链接期依赖：没有这个库或没有 XEG_spatial_upscale 扩展的机器照常回落 FSR）。
// 结构与函数签名照 SDK 头 xengine/xeg_vulkan_spatial_upscale.h / xeg_vulkan_extension.h（字段次序、类型逐个对过）。
typedef struct { char extensionName[256]; uint32_t version; } xeg_ext_props;
typedef struct {
    VkExtent2D inputSize; VkRect2D inputRegion; VkExtent2D outputSize; VkRect2D outputRegion; VkFormat format; float sharpness;
} xeg_su_create_info;
typedef struct { VkImageView inputImage; VkImageView outputImage; } xeg_su_desc;
typedef VkResult (VKAPI_PTR *pfn_xeg_enum)(VkPhysicalDevice, uint32_t *, xeg_ext_props *);
typedef VkResult (VKAPI_PTR *pfn_xeg_create)(VkDevice, const xeg_su_create_info *, void **);
typedef void (VKAPI_PTR *pfn_xeg_cmd)(VkCommandBuffer, void *, xeg_su_desc *);
typedef void (VKAPI_PTR *pfn_xeg_destroy)(void *);
// AI 超分（XEG_neural_upscale，API 26 起；结构照 xeg_vulkan_neural_upscale.h，sType 8 / 9）
typedef struct {
    int sType; const void *pNext;
    VkExtent2D inputSize; VkRect2D inputRegion; VkExtent2D outputSize; VkRect2D outputRegion; VkFormat outputFormat;
} xeg_nu_create_info;
typedef struct { int sType; const void *pNext; VkImageView inputImage; VkImageView outputImage; float sharpness; } xeg_nu_desc;
typedef VkResult (VKAPI_PTR *pfn_xeg_nu_create)(VkDevice, const xeg_nu_create_info *, void **);
typedef VkResult (VKAPI_PTR *pfn_xeg_nu_cmd)(VkCommandBuffer, void *, const xeg_nu_desc *);
#define XEG_RETIRE_N 8
static struct {
    int state;   // 0 没试过；1 可用；-1 不可用（已记原因）
    void *lib;
    pfn_xeg_enum enumerate; pfn_xeg_create create; pfn_xeg_cmd cmd; pfn_xeg_destroy destroy;
    void *obj; xeg_su_create_info key;
    void *retired[XEG_RETIRE_N]; unsigned nretired;
    int have_nu;   // 枚举到 XEG_neural_upscale(2) 且三个入口都在
    pfn_xeg_nu_create nu_create; pfn_xeg_nu_cmd nu_cmd; pfn_xeg_destroy nu_destroy;
    void *nu_obj; xeg_nu_create_info nu_key;
    void *nu_retired[XEG_RETIRE_N]; unsigned nu_nretired;
} g_xeg;

static int xeg_load_locked(void) {
    if (g_xeg.state) return g_xeg.state > 0;
    g_xeg.state = -1;
    char b[600];
    void *lib = dlopen("libxengine.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        const char *e = dlerror();
        snprintf(b, sizeof b, "XEngine：libxengine.so 打不开（%s），上屏放大按 FSR", e ? e : "?");
        nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", b); return 0;
    }
    g_xeg.enumerate = (pfn_xeg_enum)dlsym(lib, "HMS_XEG_EnumerateDeviceExtensionProperties");
    g_xeg.create = (pfn_xeg_create)dlsym(lib, "HMS_XEG_CreateSpatialUpscale");
    g_xeg.cmd = (pfn_xeg_cmd)dlsym(lib, "HMS_XEG_CmdRenderSpatialUpscale");
    g_xeg.destroy = (pfn_xeg_destroy)dlsym(lib, "HMS_XEG_DestroySpatialUpscale");
    if (!g_xeg.enumerate || !g_xeg.create || !g_xeg.cmd || !g_xeg.destroy) {
        nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "XEngine：libxengine.so 里缺空域超分入口，上屏放大按 FSR");
        dlclose(lib); return 0;
    }
    uint32_t n = 0;
    VkResult r = g_xeg.enumerate(g.phys, &n, NULL);
    xeg_ext_props *props = (r == VK_SUCCESS && n) ? calloc(n, sizeof *props) : NULL;
    if (props && g_xeg.enumerate(g.phys, &n, props) != VK_SUCCESS) n = 0;
    int have = 0; size_t o = 0;
    o += (size_t)snprintf(b, sizeof b, "XEngine 扩展（%u 个，枚举 %d）：", props ? n : 0, (int)r);
    for (uint32_t i = 0; props && i < n && o < sizeof b; i++) {
        props[i].extensionName[sizeof props[i].extensionName - 1] = 0;
        if (!strcmp(props[i].extensionName, "XEG_spatial_upscale")) have = 1;
        if (!strncmp(props[i].extensionName, "XEG_neural_upscale", 18)) g_xeg.have_nu = 1;
        o += (size_t)snprintf(b + o, sizeof b - o, "%s%s v%u", i ? "、" : "", props[i].extensionName, props[i].version);
    }
    free(props);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
    if (!have) { nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "XEngine：设备没有 XEG_spatial_upscale，上屏放大按 FSR"); dlclose(lib); return 0; }
    g_xeg.nu_create = (pfn_xeg_nu_create)dlsym(lib, "HMS_XEG_CreateNeuralUpscale");
    g_xeg.nu_cmd = (pfn_xeg_nu_cmd)dlsym(lib, "HMS_XEG_CmdRenderNeuralUpscale");
    g_xeg.nu_destroy = (pfn_xeg_destroy)dlsym(lib, "HMS_XEG_DestroyNeuralUpscale");
    if (!g_xeg.nu_create || !g_xeg.nu_cmd || !g_xeg.nu_destroy) g_xeg.have_nu = 0;
    g_xeg.lib = lib; g_xeg.state = 1;
    return 1;
}

static void *xeg_nu_object_locked(const xeg_nu_create_info *ci) {
    if (g_xeg.nu_obj && !memcmp(&g_xeg.nu_key, ci, sizeof *ci)) return g_xeg.nu_obj;
    if (g_xeg.nu_obj) {
        if (g_xeg.nu_nretired < XEG_RETIRE_N) g_xeg.nu_retired[g_xeg.nu_nretired++] = g_xeg.nu_obj;
        g_xeg.nu_obj = NULL;
    }
    void *obj = NULL;
    VkResult r = g_xeg.nu_create(g.d, ci, &obj);
    char b[240];
    snprintf(b, sizeof b, "XEngine AI 超分对象：输入 %ux%u 区域 (%d,%d %ux%u) → 输出 %ux%u，格式 %d：%s（%d）",
             ci->inputSize.width, ci->inputSize.height, ci->inputRegion.offset.x, ci->inputRegion.offset.y,
             ci->inputRegion.extent.width, ci->inputRegion.extent.height, ci->outputSize.width, ci->outputSize.height,
             (int)ci->outputFormat, r == VK_SUCCESS && obj ? "建好" : "失败", (int)r);
    nvn_plat_log(r == VK_SUCCESS && obj ? NVN_PLAT_LOG_INFO : NVN_PLAT_LOG_WARN, "gpu", b);
    if (r != VK_SUCCESS || !obj) return NULL;
    g_xeg.nu_obj = obj; g_xeg.nu_key = *ci;
    return obj;
}

// 调用者持 g_easu_mu。参数变了就重建对象（头文件要求），旧对象可能还被在途命令用着，挂进退役表，关后端时销毁。
static void *xeg_object_locked(const xeg_su_create_info *ci) {
    if (g_xeg.obj && !memcmp(&g_xeg.key, ci, sizeof *ci)) return g_xeg.obj;
    if (g_xeg.obj) {
        if (g_xeg.nretired < XEG_RETIRE_N) g_xeg.retired[g_xeg.nretired++] = g_xeg.obj;
        g_xeg.obj = NULL;
    }
    void *obj = NULL;
    VkResult r = g_xeg.create(g.d, ci, &obj);
    char b[260];
    snprintf(b, sizeof b, "XEngine 空域超分对象：输入 %ux%u 区域 (%d,%d %ux%u) → 输出 %ux%u，格式 %d，锐度 %.2f：%s（%d）",
             ci->inputSize.width, ci->inputSize.height, ci->inputRegion.offset.x, ci->inputRegion.offset.y,
             ci->inputRegion.extent.width, ci->inputRegion.extent.height, ci->outputSize.width, ci->outputSize.height,
             (int)ci->format, (double)ci->sharpness, r == VK_SUCCESS && obj ? "建好" : "失败", (int)r);
    nvn_plat_log(r == VK_SUCCESS && obj ? NVN_PLAT_LOG_INFO : NVN_PLAT_LOG_WARN, "gpu", b);
    if (r != VK_SUCCESS || !obj) return NULL;
    g_xeg.obj = obj; g_xeg.key = *ci;
    return obj;
}

static void easu_close(void) {
    pthread_mutex_lock(&g_easu_mu);
    easu_fb_clear_locked();
    up_image_destroy(&g_upi);
    for (unsigned i = 0; i < g_up_nretired; i++) up_image_destroy(&g_up_retired[i]);
    g_up_nretired = 0;
    if (g_xeg.destroy) {
        if (g_xeg.obj) g_xeg.destroy(g_xeg.obj);
        for (unsigned i = 0; i < g_xeg.nretired; i++) g_xeg.destroy(g_xeg.retired[i]);
    }
    if (g_xeg.nu_destroy) {
        if (g_xeg.nu_obj) g_xeg.nu_destroy(g_xeg.nu_obj);
        for (unsigned i = 0; i < g_xeg.nu_nretired; i++) g_xeg.nu_destroy(g_xeg.nu_retired[i]);
    }
    g_xeg.nu_obj = NULL; g_xeg.nu_nretired = 0;
    g_xeg.obj = NULL; g_xeg.nretired = 0;   // 库和入口留着：同一进程再开后端时不用再探
    if (g_easu_q.pool) vkDestroyQueryPool(g.d, g_easu_q.pool, NULL);
    memset(&g_easu_q, 0, sizeof g_easu_q);
    if (g_easu.rcas_pipe) vkDestroyPipeline(g.d, g_easu.rcas_pipe, NULL);
    if (g_easu.mp_pipe) vkDestroyPipeline(g.d, g_easu.mp_pipe, NULL);
    if (g_easu.mp_fs) vkDestroyShaderModule(g.d, g_easu.mp_fs, NULL);
    for (unsigned i = 0; i < PRESENT_PIPE_COUNT; i++) if (g_easu.pipe[i]) vkDestroyPipeline(g.d, g_easu.pipe[i], NULL);
    for (unsigned i = 0; i < 40; i++) if (g_easu.pipe_easu_fast[i]) vkDestroyPipeline(g.d, g_easu.pipe_easu_fast[i], NULL);
    if (g_easu.pass_dontcare) vkDestroyRenderPass(g.d, g_easu.pass_dontcare, NULL);
    if (g_easu.pass) vkDestroyRenderPass(g.d, g_easu.pass, NULL);
    if (g_easu.rcas_fs) vkDestroyShaderModule(g.d, g_easu.rcas_fs, NULL);
    if (g_easu.fs_easu_fast) vkDestroyShaderModule(g.d, g_easu.fs_easu_fast, NULL);
    for (unsigned i = 0; i < PRESENT_PIPE_COUNT; i++) if (g_easu.fs[i]) vkDestroyShaderModule(g.d, g_easu.fs[i], NULL);
    if (g_easu.vs) vkDestroyShaderModule(g.d, g_easu.vs, NULL);
    if (g_easu.layout) vkDestroyPipelineLayout(g.d, g_easu.layout, NULL);
    if (g_easu.dsl) vkDestroyDescriptorSetLayout(g.d, g_easu.dsl, NULL);
    if (g_easu.linear_sampler) vkDestroySampler(g.d, g_easu.linear_sampler, NULL);
    if (g_easu.sampler) vkDestroySampler(g.d, g_easu.sampler, NULL);
    memset(&g_easu, 0, sizeof g_easu);
    tensor_close_locked();   // 张量核顶替的两个计算核（本文件末尾）
    pthread_mutex_unlock(&g_easu_mu);
}

static int easu_module(const uint32_t *words, size_t bytes, VkShaderModule *out) {
    VkShaderModuleCreateInfo ci; memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO; ci.codeSize = bytes; ci.pCode = words;
    return vkCreateShaderModule(g.d, &ci, NULL, out) == VK_SUCCESS;
}

// 调用者持 g_easu_mu。EASU 的 gather 和旋转共用最近邻采样器。
static VkSampler present_sampler_locked(VkFilter filter) {
    VkSampler *sampler = filter == VK_FILTER_LINEAR ? &g_easu.linear_sampler : &g_easu.sampler;
    if (!*sampler) {
        VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = filter, .minFilter = filter, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        if (vkCreateSampler(g.d, &ci, NULL, sampler) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    return *sampler;
}

// 调用者持 g_easu_mu。渲染通道只带一个颜色附件、开时清黑。
// 单遍呈现用全图 renderArea 清背景，用 scissor 限定画面。
// 首末布局都用 COLOR_ATTACHMENT_OPTIMAL：present 自己负责 UNDEFINED→附件、附件→PRESENT。
static int easu_pipelines_locked(VkFormat fmt, enum present_pipe mode) {
    if (g_easu.failed[mode]) return 0;
    if (mode == PRESENT_EASU) easu_q_init_locked();
    if (g_easu.fmt == fmt && g_easu.pipe[mode] && (mode != PRESENT_EASU || (g_easu.rcas_pipe && g_easu.mp_pipe))) return 1;
    if (g_easu.fmt != fmt) {
        for (unsigned i = 0; i < PRESENT_PIPE_COUNT; i++) if (g_easu.pipe[i]) {
            vkDestroyPipeline(g.d, g_easu.pipe[i], NULL); g_easu.pipe[i] = VK_NULL_HANDLE;
        }
        if (g_easu.rcas_pipe) { vkDestroyPipeline(g.d, g_easu.rcas_pipe, NULL); g_easu.rcas_pipe = VK_NULL_HANDLE; }
        if (g_easu.mp_pipe) { vkDestroyPipeline(g.d, g_easu.mp_pipe, NULL); g_easu.mp_pipe = VK_NULL_HANDLE; }
        for (unsigned i = 0; i < 40; i++) if (g_easu.pipe_easu_fast[i]) {
            vkDestroyPipeline(g.d, g_easu.pipe_easu_fast[i], NULL); g_easu.pipe_easu_fast[i] = VK_NULL_HANDLE;
        }
        easu_fb_clear_locked();   // 帧缓冲绑在旧通道上
        if (g_upi.img) {   // 中间图的帧缓冲也绑在旧通道上
            if (g_up_nretired < UP_RETIRE_N) g_up_retired[g_up_nretired++] = g_upi;
            memset(&g_upi, 0, sizeof g_upi);
        }
        if (g_easu.pass_dontcare) { vkDestroyRenderPass(g.d, g_easu.pass_dontcare, NULL); g_easu.pass_dontcare = VK_NULL_HANDLE; }
        if (g_easu.pass) { vkDestroyRenderPass(g.d, g_easu.pass, NULL); g_easu.pass = VK_NULL_HANDLE; }
        g_easu.fast_failed = 0;
    }
    if (!g_easu.vs && !easu_module(k_easu_vs, sizeof k_easu_vs, &g_easu.vs)) { g_easu.failed[mode] = 1; return 0; }
    static const struct { const uint32_t *words; size_t bytes; } shaders[PRESENT_PIPE_COUNT] = {
        [PRESENT_EASU] = {k_easu_fs, sizeof k_easu_fs},
        [PRESENT_ROTATE] = {k_wsi_rotate_fs, sizeof k_wsi_rotate_fs},
        [PRESENT_SINGLE_PASS] = {k_wsi_single_pass_fs, sizeof k_wsi_single_pass_fs},
    };
    if (!g_easu.fs[mode] && !easu_module(shaders[mode].words, shaders[mode].bytes, &g_easu.fs[mode])) { g_easu.failed[mode] = 1; return 0; }
    if (mode == PRESENT_EASU) {
        if (!g_easu.rcas_fs && !easu_module(k_rcas_fs, sizeof k_rcas_fs, &g_easu.rcas_fs)) { g_easu.failed[mode] = 1; return 0; }
        if (!g_easu.mp_fs && !easu_module(k_easu_mp_fs, sizeof k_easu_mp_fs, &g_easu.mp_fs)) { g_easu.failed[mode] = 1; return 0; }
    }
    if (!g_easu.dsl) {
        VkDescriptorSetLayoutBinding b; memset(&b, 0, sizeof b);
        b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; ci.bindingCount = 1; ci.pBindings = &b;
        if (vkCreateDescriptorSetLayout(g.d, &ci, NULL, &g_easu.dsl) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
    }
    if (!g_easu.layout) {
        VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(easu_push)};
        VkPipelineLayoutCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO; ci.setLayoutCount = 1; ci.pSetLayouts = &g_easu.dsl;
        ci.pushConstantRangeCount = 1; ci.pPushConstantRanges = &push;
        if (vkCreatePipelineLayout(g.d, &ci, NULL, &g_easu.layout) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
    }
    if (!present_sampler_locked(VK_FILTER_NEAREST)) { g_easu.failed[mode] = 1; return 0; }
    if (!g_easu.pass) {
        VkAttachmentDescription a; memset(&a, 0, sizeof a);
        a.format = fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp; memset(&sp, 0, sizeof sp);
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
        VkRenderPassCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO; ci.attachmentCount = 1; ci.pAttachments = &a;
        ci.subpassCount = 1; ci.pSubpasses = &sp;
        if (vkCreateRenderPass(g.d, &ci, NULL, &g_easu.pass) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
    }
    if (!g_easu.pass_dontcare) {
        VkAttachmentDescription a; memset(&a, 0, sizeof a);
        a.format = fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp; memset(&sp, 0, sizeof sp);
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
        VkRenderPassCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO; ci.attachmentCount = 1; ci.pAttachments = &a;
        ci.subpassCount = 1; ci.pSubpasses = &sp;
        (void)vkCreateRenderPass(g.d, &ci, NULL, &g_easu.pass_dontcare);
    }
    VkPipelineShaderStageCreateInfo stages[2]; memset(stages, 0, sizeof stages);
    for (unsigned i = 0; i < 2; i++) { stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stages[i].pName = "main"; }
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = g_easu.vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = g_easu.fs[mode];
    VkPipelineVertexInputStateCreateInfo vi; memset(&vi, 0, sizeof vi); vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia; memset(&ia, 0, sizeof ia); ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp; memset(&vp, 0, sizeof vp); vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs; memset(&rs, 0, sizeof rs); rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms; memset(&ms, 0, sizeof ms); ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb; memset(&cb, 0, sizeof cb); cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn; memset(&dyn, 0, sizeof dyn); dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dyns;
    VkGraphicsPipelineCreateInfo ci; memset(&ci, 0, sizeof ci); ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2; ci.pStages = stages; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pColorBlendState = &cb; ci.pDynamicState = &dyn;
    ci.layout = g_easu.layout; ci.renderPass = g_easu.pass;
    if (!g_easu.pipe[mode]) {
        if (vkCreateGraphicsPipelines(g.d, g_plc, 1, &ci, NULL, &g_easu.pipe[mode]) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
        plc_created();
    }
    if (mode == PRESENT_EASU && !g_easu.rcas_pipe) {
        stages[1].module = g_easu.rcas_fs;   // RCAS：同一套固定状态，只换片元着色器
        if (vkCreateGraphicsPipelines(g.d, g_plc, 1, &ci, NULL, &g_easu.rcas_pipe) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
        plc_created();
    }
    if (mode == PRESENT_EASU && !g_easu.mp_pipe) {
        stages[1].module = g_easu.mp_fs;
        if (vkCreateGraphicsPipelines(g.d, g_plc, 1, &ci, NULL, &g_easu.mp_pipe) != VK_SUCCESS) { g_easu.failed[mode] = 1; return 0; }
        plc_created();
    }
    g_easu.fmt = fmt;
    return 1;
}

// 调用者持 g_easu_mu。按 (swap_rb, encode_srgb, full_cover) 特化编译 5-tap Catmull-Rom + CAS 管线；失败返回 NULL 回退 12-tap EASU。
static unsigned easu_transform_slot(uint32_t tr) {
    if (tr == 1u) return 1u;
    if (tr == 2u) return 2u;
    if (tr == 4u) return 3u;
    if (tr == 8u) return 4u;
    return 0u;
}
static VkPipeline easu_fast_pipeline_locked(VkFormat fmt, uint32_t swap_rb, uint32_t encode_srgb, uint32_t full_cover, uint32_t transform) {
    if (g_easu.fast_failed || !easu_pipelines_locked(fmt, PRESENT_EASU)) return VK_NULL_HANDLE;
    const unsigned tslot = easu_transform_slot(transform);
    const uint32_t spec_tr = tslot ? transform : 0u;
    const unsigned idx = (tslot << 3) | ((full_cover ? 1u : 0u) << 2) | ((encode_srgb ? 1u : 0u) << 1) | (swap_rb ? 1u : 0u);
    if (g_easu.pipe_easu_fast[idx]) return g_easu.pipe_easu_fast[idx];
    if (!g_easu.fs_easu_fast && !easu_module(k_easu_fast_fs, sizeof k_easu_fast_fs, &g_easu.fs_easu_fast)) {
        g_easu.fast_failed = 1; return VK_NULL_HANDLE;
    }
    const uint32_t spec_vals[4] = { swap_rb ? 1u : 0u, encode_srgb ? 1u : 0u, full_cover ? 1u : 0u, spec_tr };
    const VkSpecializationMapEntry spec_map[4] = {
        { 0, 0 * sizeof(uint32_t), sizeof(uint32_t) },
        { 1, 1 * sizeof(uint32_t), sizeof(uint32_t) },
        { 2, 2 * sizeof(uint32_t), sizeof(uint32_t) },
        { 3, 3 * sizeof(uint32_t), sizeof(uint32_t) },
    };
    const VkSpecializationInfo spec = { 4, spec_map, sizeof spec_vals, spec_vals };
    VkPipelineShaderStageCreateInfo stages[2]; memset(stages, 0, sizeof stages);
    for (unsigned i = 0; i < 2; i++) { stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stages[i].pName = "main"; }
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = g_easu.vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = g_easu.fs_easu_fast; stages[1].pSpecializationInfo = &spec;
    VkPipelineVertexInputStateCreateInfo vi; memset(&vi, 0, sizeof vi); vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia; memset(&ia, 0, sizeof ia); ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp; memset(&vp, 0, sizeof vp); vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs; memset(&rs, 0, sizeof rs); rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms; memset(&ms, 0, sizeof ms); ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb; memset(&cb, 0, sizeof cb); cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn; memset(&dyn, 0, sizeof dyn); dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dyns;
    VkGraphicsPipelineCreateInfo ci; memset(&ci, 0, sizeof ci); ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.stageCount = 2; ci.pStages = stages; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pColorBlendState = &cb; ci.pDynamicState = &dyn;
    ci.layout = g_easu.layout; ci.renderPass = g_easu.pass;
    if (vkCreateGraphicsPipelines(g.d, g_plc, 1, &ci, NULL, &g_easu.pipe_easu_fast[idx]) != VK_SUCCESS) {
        g_easu.fast_failed = 1; return VK_NULL_HANDLE;
    }
    plc_created();
    return g_easu.pipe_easu_fast[idx];
}

// 调用者持 g_easu_mu。交换链图句柄+代相同就复用帧缓冲；换代时整表重建。
static VkFramebuffer easu_framebuffer_locked(VkImage img, VkExtent2D ext, uint32_t level, uint32_t gen) {
    if (gen != g_easu.fgen) { easu_fb_clear_locked(); g_easu.fgen = gen; }
    for (unsigned i = 0; i < g_easu.nfb; i++)
        if (g_easu.fb[i].img == img && g_easu.fb[i].level == level &&
            g_easu.fb[i].ext.width == ext.width && g_easu.fb[i].ext.height == ext.height) return g_easu.fb[i].fb;
    unsigned slot;
    if (g_easu.nfb < EASU_FB_N) slot = g_easu.nfb++;
    else { slot = g_easu.nextfb; g_easu.nextfb = (g_easu.nextfb + 1) % EASU_FB_N;
           if (g_easu.fb[slot].fb) vkDestroyFramebuffer(g.d, g_easu.fb[slot].fb, NULL);
           if (g_easu.fb[slot].view) vkDestroyImageView(g.d, g_easu.fb[slot].view, NULL);
           memset(&g_easu.fb[slot], 0, sizeof g_easu.fb[slot]); }
    VkImageViewCreateInfo vi; memset(&vi, 0, sizeof vi); vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g_easu.fmt;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1};
    if (vkCreateImageView(g.d, &vi, NULL, &g_easu.fb[slot].view) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkImageView att = g_easu.fb[slot].view;
    VkFramebufferCreateInfo fi; memset(&fi, 0, sizeof fi); fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = g_easu.pass; fi.attachmentCount = 1; fi.pAttachments = &att;
    fi.width = ext.width; fi.height = ext.height; fi.layers = 1;
    if (vkCreateFramebuffer(g.d, &fi, NULL, &g_easu.fb[slot].fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_easu.fb[slot].img = img; g_easu.fb[slot].ext = ext; g_easu.fb[slot].level = level;
    return g_easu.fb[slot].fb;
}

// 能走 EASU 的前提：源与目标同格式（两侧都是 8 位 RGBA/BGRA，通道序不会在采样与写出之间交叉）、
// 单采样、源可采样。不满足就返回 0，调用方回落 blit 并打日志。
static int easu_eligible(struct nvn_gpu_tex_s *st, VkFormat dstfmt) {
    if (!st || st->samples != 1) return 0;
    if (!easu_is_8bit_rgba(st->format) || !easu_is_8bit_rgba(dstfmt)) return 0;
    // sRGB 源 + UNORM 目标：采样自动线性化，写出时按 encode 谓词编码（见 easu_compose 的 encode_srgb），允许。
    // 反向（UNORM 源 + sRGB 目标）不做：那会把原始字节当线性再编码，颜色错。
    if (!easu_is_srgb(st->format) && easu_is_srgb(dstfmt)) return 0;
    if (!(st->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
    return 1;
}

// 上屏放大 pass 的 GPU 时间：隔一帧回读上一槽，池里两帧前的命令多半已完成，取不到就跳过，绝不等待。label 区分模式。
static void up_q_poll(VkQueryPool qp, const char *label) {
    if (!qp || g_easu_q.slot == 0) return;
    uint32_t prev = (g_easu_q.slot + EASU_QSLOTS - 1u) % EASU_QSLOTS;
    uint64_t r[2] = {0, 0};
    if (vkGetQueryPoolResults(g.d, qp, prev * 2u, 2, sizeof r, r, sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && r[1] > r[0]) {
        g_easu_q.sum_ns += (uint64_t)((double)(r[1] - r[0]) * g_easu_q.period_ns);
        if (++g_easu_q.n >= 300) {
            char b[240];
            snprintf(b, sizeof b, "%s 上屏 pass GPU 时间（近 %llu 帧平均）：%.3f 毫秒（只含该 pass，不含取图等待与缓存刷新）",
                     label, (unsigned long long)g_easu_q.n, (double)g_easu_q.sum_ns / (double)g_easu_q.n / 1e6);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
            g_easu_q.sum_ns = 0; g_easu_q.n = 0;
        }
    }
}
static void up_q_begin(struct nvn_gpu_cmd_s *c, VkQueryPool qp) {
    if (!qp) return;
    uint32_t qs = g_easu_q.slot % EASU_QSLOTS;
    vkCmdResetQueryPool(c->cb, qp, qs * 2u, 2);
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, qs * 2u);
}
static void up_q_end(struct nvn_gpu_cmd_s *c, VkQueryPool qp) {
    if (!qp) return;
    uint32_t qs = g_easu_q.slot % EASU_QSLOTS;
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, qs * 2u + 1u);
    g_easu_q.slot++;
}

// 与实际录制共用归一化矩形，WSI 可在任何临时 clear/barrier 前识别自然回退。
struct easu_rects {
    uint32_t lw, lh;
    int32_t sx, sy, sw, sh, dx, dy, dw, dh;
};
enum easu_rect_fit { EASU_RECT_INVALID, EASU_RECT_SKIP, EASU_RECT_ATTEMPT };
// 无效矩形仍按原失败路径诊断；同尺寸/双轴整数倍率自然跳过。
static int easu_rects_prepare(struct nvn_gpu_view_s *sv, VkExtent2D dstExtent,
                             const int32_t crop[4], const int32_t dstrect[4], struct easu_rects *out) {
    struct nvn_gpu_tex_s *st = sv->tex;
    uint32_t lw = st->w >> sv->base_level, lh = st->h >> sv->base_level;
    if (!lw) lw = 1;
    if (!lh) lh = 1;
    int32_t sx = crop[0], sy = crop[1], sw = crop[2], sh = crop[3];
    if (sw <= 0 || sh <= 0) { sx = 0; sy = 0; sw = (int32_t)lw; sh = (int32_t)lh; }
    int32_t dx = dstrect[0], dy = dstrect[1], dw = dstrect[2], dh = dstrect[3];
    if (dw <= 0 || dh <= 0) { dx = 0; dy = 0; dw = (int32_t)dstExtent.width; dh = (int32_t)dstExtent.height; }
    if (sx < 0 || sy < 0 || (uint32_t)(sx + sw) > lw || (uint32_t)(sy + sh) > lh ||
        dx < 0 || dy < 0 || (uint32_t)(dx + dw) > dstExtent.width || (uint32_t)(dy + dh) > dstExtent.height) return EASU_RECT_INVALID;
    *out = (struct easu_rects){lw, lh, sx, sy, sw, sh, dx, dy, dw, dh};
    // 整数倍或同尺寸没有上采样的余量，交给原来的 blit。
    if (sw == dw && sh == dh) return EASU_RECT_SKIP;
    if (dw % sw == 0 && dh % sh == 0) return EASU_RECT_SKIP;

    return EASU_RECT_ATTEMPT;
}

// 源裁剪与目标矩形（越界 / 没有上采样余量返回 0）。r = {sx, sy, sw, sh, dx, dy, dw, dh}；lw / lh 是源这一层的尺寸。
static int up_rects(struct nvn_gpu_view_s *sv, VkExtent2D dstExtent, const int32_t crop[4], const int32_t dstrect[4],
                    int32_t r[8], uint32_t *plw, uint32_t *plh) {
    struct easu_rects e;
    if (easu_rects_prepare(sv, dstExtent, crop, dstrect, &e) != EASU_RECT_ATTEMPT) return 0;
    r[0] = e.sx; r[1] = e.sy; r[2] = e.sw; r[3] = e.sh; r[4] = e.dx; r[5] = e.dy; r[6] = e.dw; r[7] = e.dh;
    if (plw) *plw = e.lw;
    if (plh) *plh = e.lh;
    return 1;
}

// 把 sv 按 crop→dst 放大画到 dstImg 的 dstrect 区域。返回 1 = 已录制；0 = 无法录制（调用方回落）。
// fb_override 非空：画进这个现成的帧缓冲（中间图），不走交换链图的帧缓冲缓存；timed = 0：计时由调用方包（多趟模式）。
static int easu_compose(struct nvn_gpu_cmd_s *c, VkImage dstImg, VkExtent2D dstExtent,
                        VkExtent2D logicalExtent, VkSurfaceTransformFlagBitsKHR transform,
                        VkRect2D physScissor, uint32_t dstLevel,
                        VkFormat dstfmt, struct nvn_gpu_view_s *sv, const struct easu_rects *rect,
                        int flip_y, uint32_t surface_gen, int encode_srgb,
                        VkFramebuffer fb_override, int timed, int half) {
    struct nvn_gpu_tex_s *st = sv->tex;
    uint32_t lw = rect->lw, lh = rect->lh;
    int32_t sx = rect->sx, sy = rect->sy, sw = rect->sw, sh = rect->sh;
    int32_t dx = rect->dx, dy = rect->dy, dw = rect->dw, dh = rect->dh;

    const int opt = easu_opt_on();
    const int emode = easu_mode();
    const uint32_t swap_rb = (easu_is_bgr(st->format) != easu_is_bgr(dstfmt)) ? 1u : 0u;
    const uint32_t enc = encode_srgb ? 1u : 0u;
    const uint32_t full_cover = (dx == 0 && dy == 0 && (uint32_t)dw == logicalExtent.width && (uint32_t)dh == logicalExtent.height) ? 1u : 0u;

    pthread_mutex_lock(&g_easu_mu);
    int ready = easu_pipelines_locked(dstfmt, PRESENT_EASU);   // 通道与管线按目标格式建（源可以是另一种字节序）
    // 单遍上屏（fb_override 为空）才用 5-tap FP16 + CAS（nvk_easu_mode）：FSR 两趟里的 EASU 那一趟要纯 EASU（后面 RCAS 再锐化，
    //   内联 CAS 会锐化两遍），half 走半精度 EASU、nvk_fsr_fp32 调试档走全精度 12-tap。
    VkPipeline fast_pipe = (ready && emode && !half && !fb_override) ? easu_fast_pipeline_locked(dstfmt, swap_rb, enc, full_cover, (uint32_t)transform) : VK_NULL_HANDLE;
    VkPipeline use_pipe = fast_pipe ? fast_pipe : half ? g_easu.mp_pipe : g_easu.pipe[PRESENT_EASU];
    const int using_fast = fast_pipe != VK_NULL_HANDLE;
    const char *mode_name = using_fast ? "5tap-fp16-cas" : half ? "12tap-fp16" : "12tap-fp32";
    VkSampler use_sampler = ready ? present_sampler_locked(using_fast ? VK_FILTER_LINEAR : VK_FILTER_NEAREST) : VK_NULL_HANDLE;
    VkRenderPass use_pass = (opt && full_cover && g_easu.pass_dontcare) ? g_easu.pass_dontcare : g_easu.pass;
    VkFramebuffer fb = !ready ? VK_NULL_HANDLE : fb_override ? fb_override
                     : easu_framebuffer_locked(dstImg, dstExtent, dstLevel, surface_gen);
    VkQueryPool qp = timed ? g_easu_q.pool : VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_easu_mu);
    {
        static int last_mode = -1;
        const int mode_tag = ((int)transform << 4) | (half ? 8 : 0) | (opt ? 4 : 0) | (using_fast ? 2 : 0) | (use_pass == g_easu.pass_dontcare ? 1 : 0);
        if (ready && mode_tag != last_mode) {
            last_mode = mode_tag;
            g_easu_q.sum_ns = 0; g_easu_q.n = 0;
            char b[256];
            snprintf(b, sizeof b, "EASU 管线模式：mode=%d(%s) opt=%d dontcare=%d full_cover=%u swap_rb=%u encode_srgb=%u prerot=0x%x",
                     using_fast ? 1 : 0, mode_name, opt,
                     use_pass == g_easu.pass_dontcare, full_cover, swap_rb, enc, (unsigned)transform);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
        }
    }
    {
        char label[64]; snprintf(label, sizeof label, "EASU（mode=%d(%s) opt=%d）", using_fast ? 1 : 0, mode_name, opt);
        up_q_poll(qp, label);
    }
    if (!fb || !use_pipe || !use_sampler) return 0;

    VkDescriptorSet set;
    if (!alloc_sets(c, &g_easu.dsl, 1, &set, NULL, 0, 0)) return 0;   // 超分自己的描述符组不属于任何管线，不进回收（#1096）
    VkDescriptorImageInfo img; memset(&img, 0, sizeof img);
    img.sampler = use_sampler; img.imageView = sv->view;
    img.imageLayout = opt ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet wr; memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr.dstSet = set; wr.dstBinding = 0;
    wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &img;
    vkUpdateDescriptorSets(g.d, 1, &wr, 0, NULL);
    cmd_ref(c, sv, REF_VIEW);

    easu_push p; memset(&p, 0, sizeof p);
    const float fw = (float)lw, fh = (float)lh;
    const float sx_scale = (float)sw / (float)dw, sy_scale = (float)sh / (float)dh;
    // 输出像素中心 -> 源存储坐标（y 向下），裁剪偏移与垂直翻转都折进这一条仿射。
    p.con[0][0] = sx_scale;
    p.con[0][2] = (float)sx + 0.5f * sx_scale - 0.5f;
    p.con[0][1] = flip_y ? -sy_scale : sy_scale;
    // 翻转在裁剪矩形内做：目标第 0 行取裁剪的末行（sy + sh − 1）。旧式按整图高度 lh−1−sy 锚定，
    //   裁剪没顶到图顶时（掌机 1280x720 裁进 1920x1080 的窗口图）取样带会整条下移 lh−sh−sy 行，
    //   上屏上下各半屏（2026-12-11 真机）；裁剪等于整图时两式相同，主机档不受影响
    p.con[0][3] = flip_y ? ((float)(sy + sh) - (0.5f * sy_scale + 0.5f))
                         : ((float)sy + 0.5f * sy_scale - 0.5f);
    p.con[1][0] = 1.0f / fw; p.con[1][1] = 1.0f / fh;
    p.con[1][2] = 1.0f / fw; p.con[1][3] = -1.0f / fh;
    p.con[2][0] = -1.0f / fw; p.con[2][1] = 2.0f / fh;
    p.con[2][2] = 1.0f / fw;  p.con[2][3] = 2.0f / fh;
    p.con[3][0] = 0.0f; p.con[3][1] = 4.0f / fh; p.con[3][2] = 0.0f; p.con[3][3] = 0.0f;
    p.dstOrigin[0] = (float)dx; p.dstOrigin[1] = (float)dy;
    p.dstSize[0] = (float)dw; p.dstSize[1] = (float)dh;
    p.swap_rb = swap_rb;
    // 与 backend_vulkan_wsi.inc 的 encode 谓词同一口径：sRGB 源 + 非线性 UNORM 交换链要写编码后的字节。
    p.encode_srgb = enc;
    p.uprightSize[0] = (float)logicalExtent.width;
    p.uprightSize[1] = (float)logicalExtent.height;
    p.transform = (uint32_t)transform;

    if (opt) {
        // 精确源图屏障：过渡至 SHADER_READ_ONLY_OPTIMAL（解锁只读硬件压缩采样，避免 ALL_COMMANDS 全管线停顿）
        image_barrier(c, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        full_barrier(c);
        image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);
    }
    VkViewport vp = {(float)physScissor.offset.x, (float)physScissor.offset.y,
                     (float)physScissor.extent.width, (float)physScissor.extent.height, 0.0f, 1.0f};
    VkRect2D sc = physScissor;
    VkClearValue clear; memset(&clear, 0, sizeof clear); clear.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rp; memset(&rp, 0, sizeof rp); rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = use_pass; rp.framebuffer = fb;
    rp.renderArea = sc;
    rp.clearValueCount = (use_pass == g_easu.pass_dontcare) ? 0u : 1u;
    rp.pClearValues = (use_pass == g_easu.pass_dontcare) ? NULL : &clear;
    up_q_begin(c, qp);
    vkCmdBeginRenderPass(c->cb, &rp, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, use_pipe);
    vkCmdSetViewport(c->cb, 0, 1, &vp);
    vkCmdSetScissor(c->cb, 0, 1, &sc);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g_easu.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);
    up_q_end(c, qp);
    // 抽象绑定/动态状态仍属于调用方；物理命令缓冲被辅助绘制改过，下一笔须全部重发。
    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); cmd_desc_invalidate(c, 3); c->desc_point = 0;
    __atomic_add_fetch(&g_easu_hits, 1, __ATOMIC_RELAXED);
    return 1;
}

// ---------- 张量核超分网络顶替（回放 rp_tensor.inc；nvn_backend.h nvn_gpu_tensor_domain / nvn_gpu_easu）----------
// 两个计算核（nvn_vk_tensor_spv.h，blit_shaders/tensor_dom.comp、easu.comp）：同一张描述符组布局（0 = 源的组合采样、1 = RGBA16F 存储图像）、各自的推常量。
//   管线首用时建（两个小核，驱动编毫秒级），挂在 g_easu_mu 下，随 easu_close 放。写的一律是回放自持的 RGBA16F 临时图：
//   落到游戏贴图那一步由回放走 nvn_gpu_blit（换格式、布局与读写跟踪照旧），这里不碰游戏贴图的写记账
#include "nvn_vk_tensor_spv.h"
enum { TENSOR_K_DOM, TENSOR_K_EASU, TENSOR_K_N };
static struct {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout[TENSOR_K_N];
    VkShaderModule mod[TENSOR_K_N];
    VkPipeline pipe[TENSOR_K_N];
    int failed;
} g_tensor;
static uint64_t g_tensor_runs[TENSOR_K_N];   // 诊断 / 单测：两个核各录了几次
uint64_t s2a_vk_tensor_runs(int k) { return k >= 0 && k < TENSOR_K_N ? __atomic_load_n(&g_tensor_runs[k], __ATOMIC_RELAXED) : 0; }

typedef struct { int32_t origin[2]; uint32_t size[2]; uint32_t dom; } tensor_dom_push;
typedef struct { float con[4][4]; uint32_t dst_size[2]; } tensor_easu_push;
_Static_assert(sizeof(tensor_dom_push) == 20, "push constant layout must match tensor_dom.comp");
_Static_assert(sizeof(tensor_easu_push) == 72, "push constant layout must match easu.comp");

static void tensor_close_locked(void) {
    for (int k = 0; k < TENSOR_K_N; k++) {
        if (g_tensor.pipe[k]) vkDestroyPipeline(g.d, g_tensor.pipe[k], NULL);
        if (g_tensor.layout[k]) vkDestroyPipelineLayout(g.d, g_tensor.layout[k], NULL);
        if (g_tensor.mod[k]) vkDestroyShaderModule(g.d, g_tensor.mod[k], NULL);
    }
    if (g_tensor.dsl) vkDestroyDescriptorSetLayout(g.d, g_tensor.dsl, NULL);
    memset(&g_tensor, 0, sizeof g_tensor);
}

// 调用者持 g_easu_mu
static int tensor_pipe_locked(int k) {
    if (g_tensor.failed) return 0;
    if (g_tensor.pipe[k]) return 1;
    static const struct { const uint32_t *words; size_t bytes; uint32_t push; } src[TENSOR_K_N] = {
        [TENSOR_K_DOM] = {k_tensor_dom_cs, sizeof k_tensor_dom_cs, sizeof(tensor_dom_push)},
        [TENSOR_K_EASU] = {k_tensor_easu_cs, sizeof k_tensor_easu_cs, sizeof(tensor_easu_push)},
    };
    if (!g_tensor.dsl) {
        VkDescriptorSetLayoutBinding b[2]; memset(b, 0, sizeof b);
        b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; ci.bindingCount = 2; ci.pBindings = b;
        if (vkCreateDescriptorSetLayout(g.d, &ci, NULL, &g_tensor.dsl) != VK_SUCCESS) { g_tensor.dsl = VK_NULL_HANDLE; g_tensor.failed = 1; return 0; }
    }
    if (!g_tensor.layout[k]) {
        VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, src[k].push};
        VkPipelineLayoutCreateInfo ci; memset(&ci, 0, sizeof ci);
        ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO; ci.setLayoutCount = 1; ci.pSetLayouts = &g_tensor.dsl;
        ci.pushConstantRangeCount = 1; ci.pPushConstantRanges = &push;
        if (vkCreatePipelineLayout(g.d, &ci, NULL, &g_tensor.layout[k]) != VK_SUCCESS) { g_tensor.layout[k] = VK_NULL_HANDLE; g_tensor.failed = 1; return 0; }
    }
    if (!g_tensor.mod[k] && !easu_module(src[k].words, src[k].bytes, &g_tensor.mod[k])) { g_tensor.mod[k] = VK_NULL_HANDLE; g_tensor.failed = 1; return 0; }
    VkComputePipelineCreateInfo ci; memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = g_tensor.mod[k]; ci.stage.pName = "main";
    ci.layout = g_tensor.layout[k];
    if (vkCreateComputePipelines(g.d, g_plc, 1, &ci, NULL, &g_tensor.pipe[k]) != VK_SUCCESS) { g_tensor.pipe[k] = VK_NULL_HANDLE; g_tensor.failed = 1; return 0; }
    plc_created();
    return 1;
}

// 一个核：sv 当组合采样读（任意可采样的二维视图），dv 当 RGBA16F 存储图像写；gw x gh 个线程（8 x 8 一组）。
//   前后各一道全屏障：之前的写对它可见、它写的对之后一切读可见（顶替一帧一两次，不值得算精确依赖）。录完把物理命令缓冲上的绑定状态作废（同 easu_compose）
static void tensor_kernel(struct nvn_gpu_cmd_s *c, int k, struct nvn_gpu_view_s *sv, struct nvn_gpu_view_s *dv, const void *push, uint32_t pbytes, uint32_t gw, uint32_t gh) {
    pthread_mutex_lock(&g_easu_mu);
    const int ready = tensor_pipe_locked(k);
    VkPipeline pipe = g_tensor.pipe[k]; VkPipelineLayout layout = g_tensor.layout[k];
    VkSampler samp = ready ? present_sampler_locked(VK_FILTER_NEAREST) : VK_NULL_HANDLE;   // 换域按纹素取、EASU 用 gather：过滤方式都不起作用
    pthread_mutex_unlock(&g_easu_mu);
    if (!ready || !samp) { set_sticky(c, NVN_GPU_E_UNSUPPORTED, "张量核顶替：计算核 %d 建不出", k); return; }
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_tensor.dsl, 1, &set, NULL, 0, 0)) { set_sticky(c, NVN_GPU_E_OOM, "张量核顶替：描述符组分配失败"); return; }   // 不属于任何管线，不进回收（同 easu_compose）
    VkDescriptorImageInfo ii[2]; memset(ii, 0, sizeof ii);
    ii[0].sampler = samp; ii[0].imageView = sv->view; ii[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ii[1].imageView = dv->view; ii[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet wr[2]; memset(wr, 0, sizeof wr);
    for (int i = 0; i < 2; i++) { wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = set; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1; wr[i].pImageInfo = &ii[i]; }
    wr[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    vkUpdateDescriptorSets(g.d, 2, wr, 0, NULL);
    if (c->wb_active) xfer_batch_flush(c);
    if (c->tb_active) tex_batch_flush(c);
    full_barrier(c);
    image_barrier(c, sv->tex, VK_IMAGE_LAYOUT_GENERAL);
    image_barrier(c, dv->tex, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pbytes, push);
    vkCmdDispatch(c->cb, (gw + 7) / 8, (gh + 7) / 8, 1);
    full_barrier(c);
    cmd_ref(c, sv, REF_VIEW); cmd_ref(c, dv, REF_VIEW);
    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); cmd_desc_invalidate(c, 3); c->desc_point = 0;   // 绑定 / 推常量被这一核改过：下一笔绘制 / 派发全部重发
    __atomic_add_fetch(&g_tensor_runs[k], 1, __ATOMIC_RELAXED);
}

// 两个入口共用的参数核对：sv 可采样的二维单级视图、区域在起始级内；dv 是 RGBA16F、可存储的二维单级视图。不成立置粘滞 ARG 返回 0
static int tensor_args_ok(struct nvn_gpu_cmd_s *c, struct nvn_gpu_view_s *sv, const int32_t sr[4], struct nvn_gpu_view_s *dv, uint32_t *lw, uint32_t *lh) {
    if (c->in_pass) { set_sticky(c, NVN_GPU_E_ORDER, "张量核顶替在通道内"); return 0; }
    if (!sv || !dv || !sv->tex || !dv->tex || !sr) { set_sticky(c, NVN_GPU_E_ARG, "张量核顶替：参数为空"); return 0; }
    if (sv->type != VK_IMAGE_VIEW_TYPE_2D || sv->tex->samples != 1 || !(sv->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) { set_sticky(c, NVN_GPU_E_ARG, "张量核顶替：源不是可采样的单采样二维视图"); return 0; }
    if (dv->type != VK_IMAGE_VIEW_TYPE_2D || dv->levels != 1 || dv->format != VK_FORMAT_R16G16B16A16_SFLOAT || !(dv->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { set_sticky(c, NVN_GPU_E_ARG, "张量核顶替：目标不是可存储的 RGBA16F 二维单级视图"); return 0; }
    uint32_t w = sv->tex->w >> sv->base_level, h = sv->tex->h >> sv->base_level;
    *lw = w ? w : 1; *lh = h ? h : 1;
    if (sr[0] < 0 || sr[1] < 0 || sr[2] <= 0 || sr[3] <= 0 || (uint64_t)sr[0] + (uint64_t)sr[2] > *lw || (uint64_t)sr[1] + (uint64_t)sr[3] > *lh) { set_sticky(c, NVN_GPU_E_ARG, "张量核顶替：源区域越界"); return 0; }
    return 1;
}

void nvn_gpu_tensor_domain(nvn_gpu_cmd ch, nvn_gpu_view src, const int32_t sr[4], nvn_gpu_view dst, int dom) {
    struct nvn_gpu_cmd_s *c = ch;
    if (!c || !rc_is(c->sticky, NVN_GPU_OK)) return;
    struct nvn_gpu_view_s *sv = src, *dv = dst; uint32_t lw, lh;
    if (!tensor_args_ok(c, sv, sr, dv, &lw, &lh)) return;
    uint32_t dw = dv->tex->w >> dv->base_level, dh = dv->tex->h >> dv->base_level;
    if ((dom != 1 && dom != 2) || (uint32_t)sr[2] > dw || (uint32_t)sr[3] > dh) { set_sticky(c, NVN_GPU_E_ARG, "张量核顶替：换域参数不成立（域 %d、区域 %dx%d、目标 %ux%u）", dom, sr[2], sr[3], dw, dh); return; }
    tensor_dom_push p = {{sr[0], sr[1]}, {(uint32_t)sr[2], (uint32_t)sr[3]}, (uint32_t)dom};
    tensor_kernel(c, TENSOR_K_DOM, sv, dv, &p, sizeof p, (uint32_t)sr[2], (uint32_t)sr[3]);
}

void nvn_gpu_easu(nvn_gpu_cmd ch, nvn_gpu_view src, const int32_t sr[4], nvn_gpu_view dst) {
    struct nvn_gpu_cmd_s *c = ch;
    if (!c || !rc_is(c->sticky, NVN_GPU_OK)) return;
    struct nvn_gpu_view_s *sv = src, *dv = dst; uint32_t lw, lh;
    if (!tensor_args_ok(c, sv, sr, dv, &lw, &lh)) return;
    uint32_t dw = dv->tex->w >> dv->base_level, dh = dv->tex->h >> dv->base_level;
    if (!dw) dw = 1;
    if (!dh) dh = 1;
    // 常量同 easu_compose（不翻转、目标起点 0）：输出像素中心 → 源存储坐标，源区域起点折进 con0
    tensor_easu_push p; memset(&p, 0, sizeof p);
    const float fw = (float)lw, fh = (float)lh, kx = (float)sr[2] / (float)dw, ky = (float)sr[3] / (float)dh;
    p.con[0][0] = kx; p.con[0][1] = ky;
    p.con[0][2] = (float)sr[0] + 0.5f * kx - 0.5f; p.con[0][3] = (float)sr[1] + 0.5f * ky - 0.5f;
    p.con[1][0] = 1.0f / fw; p.con[1][1] = 1.0f / fh; p.con[1][2] = 1.0f / fw; p.con[1][3] = -1.0f / fh;
    p.con[2][0] = -1.0f / fw; p.con[2][1] = 2.0f / fh; p.con[2][2] = 1.0f / fw; p.con[2][3] = 2.0f / fh;
    p.con[3][1] = 4.0f / fh;
    p.dst_size[0] = dw; p.dst_size[1] = dh;
    tensor_kernel(c, TENSOR_K_EASU, sv, dv, &p, sizeof p, dw, dh);
}

// 中间图布局切换（只管 g_upi.img 这一张）。
static void up_barrier(struct nvn_gpu_cmd_s *c, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                       VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = g_upi.img;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = sa; b.dstAccessMask = da;
    vkCmdPipelineBarrier(c->cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

// FSR1 两趟：EASU 把源放大进中间图（目标矩形大小），RCAS 从中间图锐化写进 dstImg 的 dstrect。
// dstImg 要已在 COLOR_ATTACHMENT_OPTIMAL。sharp_stops：AMD 的锐化档位（0 最锐，每加 1 减半）。
// border 非空：RCAS 这一趟的渲染区是整张图、开场按 border 清（铺块 GPU 上清屏几乎不花带宽），调用方不必先整张清黑；
// 为空：渲染区只是目标矩形，边框由调用方清过。
static int fsr_compose(struct nvn_gpu_cmd_s *c, VkImage dstImg, VkExtent2D dstExtent, VkFormat dstfmt,
                       struct nvn_gpu_view_s *sv, const int32_t crop[4], const int32_t dstrect[4], int flip_y,
                       uint32_t surface_gen, int encode_srgb, float sharp_stops, const VkClearColorValue *border) {
    int32_t rr[8];
    if (!up_rects(sv, dstExtent, crop, dstrect, rr, NULL, NULL)) return 0;
    const int32_t dx = rr[4], dy = rr[5], dw = rr[6], dh = rr[7];
    const VkExtent2D iext = {(uint32_t)dw, (uint32_t)dh};
    pthread_mutex_lock(&g_easu_mu);
    int ready = easu_pipelines_locked(dstfmt, PRESENT_EASU) && up_target_locked(iext, dstfmt, 0);
    VkFramebuffer ifb = ready ? g_upi.fb : VK_NULL_HANDLE;
    VkImageView iview = g_upi.view;
    VkFramebuffer fb = ready ? easu_framebuffer_locked(dstImg, dstExtent, 0, surface_gen) : VK_NULL_HANDLE;
    VkQueryPool qp = g_easu_q.pool;
    pthread_mutex_unlock(&g_easu_mu);
    if (!ifb || !fb) return 0;
    up_q_poll(qp, "FSR（EASU+RCAS）");
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_easu.dsl, 1, &set, NULL, 0, 0)) return 0;

    up_q_begin(c, qp);
    // 1) EASU → 中间图（不编码：RCAS 在同一数值空间里算，最后一趟再编码）
    up_barrier(c, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    const int32_t irect[4] = {0, 0, dw, dh};
    static int fp32 = -1; if (fp32 < 0) fp32 = nvn_plat_flag("nvk_fsr_fp32", 0) != 0;   // 调试：FSR 里的 EASU 改回全精度（A/B 用）
    struct easu_rects er;   // 中间图不旋转：逻辑尺寸 = 物理尺寸 = iext
    if (easu_rects_prepare(sv, iext, crop, irect, &er) != EASU_RECT_ATTEMPT ||
        !easu_compose(c, g_upi.img, iext, iext, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, (VkRect2D){{0, 0}, iext}, 0, dstfmt,
                      sv, &er, flip_y, 0, 0, ifb, 0, !fp32)) { g_easu_q.slot++; return 0; }
    up_barrier(c, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

    // 2) RCAS → 目标矩形
    VkDescriptorImageInfo img; memset(&img, 0, sizeof img);
    img.sampler = g_easu.sampler; img.imageView = iview; img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet wr; memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr.dstSet = set; wr.dstBinding = 0;
    wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &img;
    vkUpdateDescriptorSets(g.d, 1, &wr, 0, NULL);
    rcas_push p; memset(&p, 0, sizeof p);
    p.dstOrigin[0] = (float)dx; p.dstOrigin[1] = (float)dy;
    p.srcMax[0] = (float)(dw - 1); p.srcMax[1] = (float)(dh - 1);
    if (sharp_stops < 0.0f) sharp_stops = 0.0f;
    p.sharp = exp2f(-sharp_stops);
    p.encode_srgb = encode_srgb ? 1u : 0u;
    VkViewport vp = {(float)dx, (float)dy, (float)dw, (float)dh, 0.0f, 1.0f};
    VkRect2D sc = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
    VkClearValue clear; memset(&clear, 0, sizeof clear); clear.color.float32[3] = 1.0f;
    if (border) clear.color = *border;
    VkRenderPassBeginInfo rp; memset(&rp, 0, sizeof rp); rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = g_easu.pass; rp.framebuffer = fb; rp.clearValueCount = 1; rp.pClearValues = &clear;
    rp.renderArea = border ? (VkRect2D){{0, 0}, dstExtent} : sc;
    vkCmdBeginRenderPass(c->cb, &rp, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.rcas_pipe);
    vkCmdSetViewport(c->cb, 0, 1, &vp);
    vkCmdSetScissor(c->cb, 0, 1, &sc);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g_easu.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);
    up_q_end(c, qp);
    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); cmd_desc_invalidate(c, 3); c->desc_point = 0;
    __atomic_add_fetch(&g_rcas_hits, 1, __ATOMIC_RELAXED);
    return 1;
}

// XEngine 空域超分：源（GENERAL）→ 中间图（GENERAL），再整块拷进交换链图的 dstrect。返回后中间图在 TRANSFER_SRC。
// 调用方保证：不翻转、不编码、源与目标同格式（拷贝不换字节序）；交换链图已清黑并处于 TRANSFER_DST。
// XEngine 的一次录制（xeg_compose 里排给录制线程，或就地调）。arg 由 xeg_rec_run 释放。
struct xeg_rec { void *obj; int neural; pfn_xeg_cmd cmd; pfn_xeg_nu_cmd nu_cmd; xeg_su_desc desc; float sharpness; };
static void xeg_rec_run(void *arg, VkCommandBuffer cb) {   // 录制线程（vk_dq_call）或回放线程就地调
    struct xeg_rec *x = arg;
    if (x->neural) {
        xeg_nu_desc nd; memset(&nd, 0, sizeof nd);
        nd.sType = 9; nd.inputImage = x->desc.inputImage; nd.outputImage = x->desc.outputImage; nd.sharpness = x->sharpness;
        VkResult nr = x->nu_cmd(cb, x->obj, &nd);
        static VkResult last = VK_SUCCESS;
        if (nr != last) { last = nr; char b[120]; snprintf(b, sizeof b, "XEngine AI 超分录制返回 %d", (int)nr); nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", b); }
    } else x->cmd(cb, x->obj, &x->desc);
    free(x);
}
static int xeg_async_on(void) { static int on = -1; if (on < 0) { on = nvn_plat_flag("nvk_dq_async_xeg", 1) != 0; if (on) nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", "XEngine 超分录制交给录制线程（nvk_dq_async_xeg=1）"); } return on; }
static int xeg_compose(struct nvn_gpu_cmd_s *c, VkImage dstImg, VkExtent2D dstExtent, VkFormat dstfmt,
                       struct nvn_gpu_view_s *sv, const int32_t crop[4], const int32_t dstrect[4], float sharpness, int neural) {
    struct nvn_gpu_tex_s *st = sv->tex;
    int32_t rr[8]; uint32_t lw, lh;
    if (!up_rects(sv, dstExtent, crop, dstrect, rr, &lw, &lh)) return 0;
    const int32_t sx = rr[0], sy = rr[1], sw = rr[2], sh = rr[3], dx = rr[4], dy = rr[5], dw = rr[6], dh = rr[7];
    xeg_su_create_info ci; memset(&ci, 0, sizeof ci);
    ci.inputSize = (VkExtent2D){lw, lh};
    ci.inputRegion = (VkRect2D){{sx, sy}, {(uint32_t)sw, (uint32_t)sh}};
    ci.outputSize = (VkExtent2D){(uint32_t)dw, (uint32_t)dh};
    ci.outputRegion = (VkRect2D){{0, 0}, {(uint32_t)dw, (uint32_t)dh}};
    ci.format = st->format;
    ci.sharpness = sharpness;
    pthread_mutex_lock(&g_easu_mu);
    int ready = xeg_load_locked() && easu_pipelines_locked(dstfmt, PRESENT_EASU) && up_target_locked(ci.outputSize, dstfmt, 1);
    xeg_nu_create_info nci; memset(&nci, 0, sizeof nci);
    nci.sType = 8; nci.inputSize = ci.inputSize; nci.inputRegion = ci.inputRegion;
    nci.outputSize = ci.outputSize; nci.outputRegion = ci.outputRegion; nci.outputFormat = dstfmt;
    if (neural && ready && !g_xeg.have_nu) {
        static int once; if (!once++) nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "XEngine：没有 AI 超分（XEG_neural_upscale），改用空域超分");
        neural = 0;
    }
    void *obj = !ready ? NULL : neural ? xeg_nu_object_locked(&nci) : xeg_object_locked(&ci);
    pfn_xeg_nu_cmd nu_cmd = g_xeg.nu_cmd;
    VkImageView oview = g_upi.view;
    VkImage oimg = g_upi.img;
    VkQueryPool qp = g_easu_q.pool;
    pfn_xeg_cmd cmd = g_xeg.cmd;
    pthread_mutex_unlock(&g_easu_mu);
    if (!obj) return 0;
    up_q_poll(qp, neural ? "XEngine AI 超分" : "XEngine 空域超分");
    full_barrier(c);
    image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);
    up_q_begin(c, qp);
    up_barrier(c, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    cmd_ref(c, sv, REF_VIEW);
    xeg_su_desc desc = {sv->view, oview};
    // 第三方库直接往命令缓冲里录，必须排在两级回放前面的调用之后。
    //   缺省：先等录制线程把队列录完再就地录（与 DQ_DIRECT 同一做法）。
    //   nvk_dq_async_xeg（缺省 1，同异步提交 nvk_dq_async_submit；XEngine 只在鸿蒙有 libxengine）：把这次录制排进队列，由录制线程按次序调（11-28 Pura X 剖面：三个回放减负开关全开后，回放线程 7% 在这里等清空）。
    //   对象换参数时只挂退役表、关后端才销毁（xeg_object_locked），排着的调用拿到的对象一定还活着。
    struct xeg_rec *xr = malloc(sizeof *xr);
    if (xr) { xr->obj = obj; xr->neural = neural; xr->cmd = cmd; xr->nu_cmd = nu_cmd; xr->desc = desc; xr->sharpness = sharpness; }
    if (!xr || !xeg_async_on() || !vk_dq_call(c->cb, xeg_rec_run, xr)) {
        vk_dq_drain();
        if (xr) xeg_rec_run(xr, c->cb);
        else if (neural) { xeg_nu_desc nd; memset(&nd, 0, sizeof nd); nd.sType = 9; nd.inputImage = sv->view; nd.outputImage = oview; nd.sharpness = sharpness; (void)nu_cmd(c->cb, obj, &nd); }
        else cmd(c->cb, obj, &desc);
    }
    up_barrier(c, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy copy; memset(&copy, 0, sizeof copy);
    copy.srcSubresource = copy.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstOffset = (VkOffset3D){dx, dy, 0};
    copy.extent = (VkExtent3D){(uint32_t)dw, (uint32_t)dh, 1};
    vkCmdCopyImage(c->cb, oimg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    up_q_end(c, qp);
    // XEngine 自己绑过管线 / 描述符：物理命令缓冲的状态全部作废
    es_reset(c); memset(c->dsh_ok, 0, sizeof c->dsh_ok); cmd_desc_invalidate(c, 3); c->desc_point = 0;
    return 1;
}
