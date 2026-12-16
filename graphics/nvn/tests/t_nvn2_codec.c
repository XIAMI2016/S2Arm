// nvn2_codec.c（Switch 2 直连档的视频解码接管）：经装载器同一个入口 s2a_codec_entry 取函数，照 subsdk2 movie 库的调用次序走一遍
//   （图像池 → 解码器初始化 → 登记缓冲 → 开始 → 提交 → 取缓冲 + 同步点事件等帧 → 帧属性 → 读像素 → 释放 → 结束）。
// 期望值不跑被测实现得出：
//   - 测试流是 ffmpeg 9 从同一份 64x64 原始 YUV（Y 81、U 90、V 240，两帧）编的：VP9 用 libvpx-vp9 -lossless 1（解出来 YUV 原样），
//     AV1 用 libsvtav1 -crf 10（有损，只比大致颜色）。BT.601 视频范围（片子没声明矩阵、64 行 < 720）手算：
//     R = 1.1644·(81−16) + 1.5960·(240−128) = 75.7 + 178.8 → 254；G = 75.7 − 0.3918·(90−128) − 0.8130·112 = 75.7 + 14.9 − 91.1 → 0（钳）；
//     B = 75.7 + 2.0172·(90−128) = 75.7 − 76.7 → 0（钳）。即 RGBA (254, 0, 0, 255)，容差 ±1。
//   - S2A_VP9_SYSTEM=1（macOS VideoToolbox）时同一对帧再走一遍系统后端，像素同样是 (254,0,0,255)；本机没有 VT VP9 时跳过并打印。
//   - 合成码流逐帧对拍：tests/data/vp9_synth/{adapt_720,fp_ragged}.ivf（与 #313 同一批码流）分别走 libvpx 与系统后端，整幅 RGBA MD5 逐帧相同。
//   - av1C：ffmpeg 把同一条 AV1 流封进 WebM 时写的 CodecPrivate（ffprobe -show_data 读出）= 81 00 0c 00 + 序列头 OBU（0a 0b …）。
//   - AV1 软件解码（dav1d，S2A_AV1_SOFT=1 强制）：解出的 YUV 逐帧 MD5 对 ffmpeg 9 + libdav1d 解同一条流的 framemd5（AV1 解码按标准逐位确定，参考与被测是两个程序）：
//     ts_av1 = ffmpeg -f lavfi -i testsrc2=size=96x64:rate=30 -frames:v 6 -pix_fmt yuv420p -c:v libsvtav1 -crf 30 -preset 8 -g 6 -f ivf，
//     red10_av1 = 上面那份红色原始 YUV 的 10 位版（Y 324、U 360、V 960）-pix_fmt yuv420p10le -c:v libsvtav1 -crf 10；
//     经整条接管路径（强制软解）出的像素：8 位、10 位都按上面手算的 (254, 0, 0, 255)，有损 ±3。
//   - H.264（VideoToolbox，诊断 #ea0964：原先宿主没接、初始化回失败，游戏的播放库随即中止）：同一份红色原始 YUV 用 libx264 编（命令见
//     t_nvn2_codec_h264.inc），起始码分隔与 4 字节长度前缀两种输入各走一遍整条接管路径，两帧像素都按上面手算的 (254, 0, 0, 255)，有损 ±3；
//     NAL 切分：帧 0 切出 SPS / PPS / IDR 三个（类型 7 / 8 / 5），长度前缀越界的包回 -1。
//   - HDR 布局码（10–13）建池（PR2）：同一对 VP9 红帧走整条接管路径，ReadDecoderOutputImageRgbaHdr 转发 Rgba 路径按 8 位读出同像素
//     （(254,0,0,255)±1，与 Rgba 路径逐字节一致）；ReadDecoderOutputImageRgbaHdrFloat 保持失败（float 读回布局未核，不编 fp16/fp32）。
//   - 同步句柄：模式 1 比 64 位、其它 32 位回绕比；全 0 句柄算达到。
// 可选参数 <时间单元文件> <av1C 文件>：再核一对真片子的数据（一次性核对用，不进门禁）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <unistd.h>
#include <time.h>
#include <sys/wait.h>
#include <pthread.h>
#include <VideoToolbox/VideoToolbox.h>
// ffmpeg framemd5 是 MD5：CommonCrypto 标了弃用（不作安全用途），本单测照用
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <CommonCrypto/CommonDigest.h>
#include "nvn_obj.h"
#include "t_nvn2_codec_av1.inc"
#include "t_nvn2_codec_h264.inc"
#include "t_nvn2_codec_avc.inc"
int nvn2_h264_nals(const uint8_t *p, size_t n, size_t (*nal)[2], int cap);

static unsigned checks;
#define CHECK(c) do { checks++; if (!(c)) { fprintf(stderr, "t_nvn2_codec:%d 失败：%s\n", __LINE__, #c); exit(1); } } while (0)

// ---------- 替身：原生层 / 直连层其余部分 / 游戏 SDK ----------
int g_s2a_logfd = 2, g_s2a_confd = -1;
int s2a_platform_ounce(void) { return 1; }
// nvn2.c 的 nn::vi 部分要它（本单测不用）
int dm_opmode(void) { return 0; }
uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
void s2a_core_block_begin(void) {}
void s2a_core_block_end(void) {}
uint8_t *s2a_far_g2h(uint64_t a) { (void)a; return NULL; }
void dm_guest_write_prepare(void *addr, size_t len) { (void)addr; (void)len; }
static _Atomic uint64_t g_ser;
uint64_t nvn_new_serial(void) { return ++g_ser; }
static int g_tex_inits, g_pool_adds, g_pool_dels, g_alias_drops;
static const void *g_alias_drop_last;
void nvn_be_tex_init(const tex_t *t) { (void)t; g_tex_inits++; }
void nvn_be_pool_add(const void *mem, uint64_t size) { (void)mem; (void)size; g_pool_adds++; }
void nvn_be_pool_del(const void *mem) { (void)mem; g_pool_dels++; }
void nvn_be_alias_drop_pool(const void *pool) { g_alias_drop_last = pool; g_alias_drops++; }
// 原生事件：事件号 = 下标 + 1；读端句柄 = 0x100 + 下标
static struct { _Atomic int sig; int refs; } g_ev[256]; static int g_nev;
uint64_t s2a_event_create(uint32_t *hr, uint32_t *hw) { int i = g_nev++; g_ev[i].refs = 2; *hr = 0x100 + (uint32_t)i; if (hw) *hw = 0; return (uint64_t)i + 1; }
// 读档自中止复现钩子（11-06 时之笛）：对 g_hook_ev 的下一次触发，先让 g_hook_fn 在另一条线程上跑、最多等它 300 ms，再真正置位。
//   旧实现在锁外触发，另一条线程这时能完成「取消 + 重新请求」，迟到的触发落在新请求上；修好后触发在锁内，另一条线程要等它
static _Atomic uint64_t g_hook_ev; static void *(*g_hook_fn)(void *); static _Atomic int g_hook_done, g_hook_fired;
// 出图节奏挂点（hle_nvn.c s2a_video_frame_pts 的替身）：数 Switch 2 解码交出的新帧
static _Atomic unsigned g_vframes;
void s2a_video_frame_pts(int64_t pts_ns) { (void)pts_ns; atomic_fetch_add(&g_vframes, 1); }
void s2a_event_signal(uint64_t ev) {
    if (ev && atomic_load(&g_hook_ev) == ev && atomic_exchange(&g_hook_ev, 0) == ev) {
        pthread_t th; CHECK(!pthread_create(&th, NULL, g_hook_fn, NULL)); pthread_detach(th);
        for (int t = 0; t < 300 && !atomic_load(&g_hook_done); t++) usleep(1000);   // 负对照短窗：给另一条线程 300 ms 去抢（修好后它被锁挡住）；负载高时它晚到只会漏检，不会假红
        atomic_store(&g_ev[ev - 1].sig, 1); atomic_store(&g_hook_fired, 1); return;
    }
    atomic_store(&g_ev[ev - 1].sig, 1);
}
void s2a_event_clear(uint64_t ev) { atomic_store(&g_ev[ev - 1].sig, 0); }
void s2a_event_release(uint64_t ev) { g_ev[ev - 1].refs--; }
static _Atomic unsigned g_gen = 1;   // 会话代号替身（runtime/src/session.c）：进程内重启 = 加一
unsigned s2a_session_generation(void) { return atomic_load(&g_gen); }
// 游戏 SDK 的 nn::os：SystemEventType 里只记读端句柄（替身自己的约定）；自动清除的事件 TryWait 后清掉
typedef struct { uint32_t handle, mode, destroyed; } fake_sev;
static int g_holders, g_destroys;
static void g_attach(void *sev, uint32_t h, int managed, int mode) { fake_sev *s = sev; s->handle = h; s->mode = (uint32_t)mode; s->destroyed = 0; CHECK(managed == 1); }
static void *g_sp_sev;
static void g_holder(void *holder, void *sev) { (void)holder; CHECK(((fake_sev *)sev)->handle >= 0x100); g_sp_sev = sev; g_holders++; }
static void g_destroy(void *sev) { ((fake_sev *)sev)->destroyed = 1; g_destroys++; }
static int g_trywait(void *sev) { fake_sev *s = sev; int i = (int)s->handle - 0x100; int v = atomic_load(&g_ev[i].sig); if (v && s->mode == 1) atomic_store(&g_ev[i].sig, 0); return v; }
void *guest_sym(const char *n) {
    if (strstr(n, "AttachReadableHandleToSystemEvent")) return (void *)g_attach;
    if (strstr(n, "InitializeMultiWaitHolder")) return (void *)g_holder;
    if (strstr(n, "DestroySystemEvent")) return (void *)g_destroy;
    if (strstr(n, "TryWaitSystemEvent")) return (void *)g_trywait;
    return NULL;
}

void *s2a_codec_entry(const char *name);
size_t nvn2_av1c_from_tu(const uint8_t *tu, size_t n, uint8_t *out, size_t cap);
// dav1d 垫片同 nvn2_codec.c 的弱链接：S2A_DAV1D 探测到本机有 AV1 硬解（tools/av1hw.sh）的单测构建不链 dav1d（nvn2_codec.mk），符号是 NULL——下面的 dav1d 软解小节按符号缺位跳过
void *s2a_av1_open(int threads) __attribute__((weak));
int s2a_av1_decode(void *h, const uint8_t *data, uint32_t len, uint8_t **planes, int32_t *strides, int32_t *info) __attribute__((weak));
void s2a_av1_close(void *h) __attribute__((weak));
typedef int (*s2a_av1_out_fn)(void *ctx, uint8_t **planes, int32_t *strides, int32_t *info, int64_t ts);
void *s2a_av1_open_mt(int threads, int frame_delay) __attribute__((weak));
int s2a_av1_send(void *h, const uint8_t *data, uint32_t len, int64_t ts, s2a_av1_out_fn out, void *ctx) __attribute__((weak));
int s2a_av1_flush(void *h, s2a_av1_out_fn out, void *ctx) __attribute__((weak));
void s2a_av1_reset(void *h) __attribute__((weak));
// 帧并行接口的出帧记录：每帧的 MD5 和时间戳（按出帧次序）
static void md5_420(uint8_t **pl, const int32_t *st, int w, int h, int bps, char out[33]);
typedef struct { int n; char md[8][33]; int64_t ts[8]; } av1_mt_rec;
typedef struct { char (*ref)[33]; int n, same; } av1_se_rec;
static int av1_se_take(void *ctx, uint8_t **pl, int32_t *st, int32_t *info, int64_t ts) {
    av1_se_rec *r = ctx; char md[33];
    if (info[0] == 64 && info[1] == 64 && r->n < 40) { md5_420(pl, st, 64, 64, 1, md); r->same += !strcmp(md, r->ref[r->n]) && ts == r->n; }
    r->n++;
    return 1;
}
static int av1_mt_take(void *ctx, uint8_t **pl, int32_t *st, int32_t *info, int64_t ts) {
    av1_mt_rec *r = ctx;
    if (r->n < 8 && info[0] == 96 && info[1] == 64 && info[2] == 8) { md5_420(pl, st, 96, 64, 1, r->md[r->n]); r->ts[r->n] = ts; }
    r->n++;
    return 1;
}
// 真 libvpx 链没链（真身 libs2a_vpx.a 回 1 / 空垫片 services/vpx/stub.c 回 0——本条单测照宿主同一口径链二者之一，见 nvn2_codec.mk）：
//   垫片时 VP9 系统小节照跑（nvn2_codec.c 见 0 默认走系统）、要真 libvpx 当参考的对拍跳过
int s2a_vpx_linked(void) __attribute__((weak));
int nvn2_vp9_vt_probe(void);
unsigned long long nvn2_vp9_vt_frames(void);
// 4:2:0 三平面按 ffmpeg framemd5 的字节序（行连续，Y 后 U 后 V；>8 位为 16 位小端）算 MD5，十六进制
static void md5_420(uint8_t **pl, const int32_t *st, int w, int h, int bps, char out[33]) {
    CC_MD5_CTX x; CC_MD5_Init(&x);
    for (int p = 0; p < 3; p++) { int pw = p ? (w + 1) / 2 : w, ph = p ? (h + 1) / 2 : h; for (int r = 0; r < ph; r++) CC_MD5_Update(&x, pl[p] + (size_t)r * st[p], (CC_LONG)(pw * bps)); }
    uint8_t md[16]; CC_MD5_Final(md, &x); for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", md[i]);
}
static void sha256_hex(const void *p, size_t n, char out[65]) { uint8_t md[32]; CC_SHA256(p, (CC_LONG)n, md); for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", md[i]); }
static void *E(const char *n) { void *f = s2a_codec_entry(n); if (!f) { fprintf(stderr, "t_nvn2_codec：入口没有 %s\n", n); exit(1); } return f; }

typedef uint32_t Result;
typedef struct { uint32_t id_inv, mode; uint64_t value; } sync_h;
typedef Result (*f_psize)(uint64_t *, uint64_t *, const uint32_t *, uint32_t);
typedef Result (*f_pinit)(void *, void *, uint64_t, const uint32_t *, uint32_t);
typedef void (*f_pfini)(void *);
typedef uint32_t (*f_phandle)(const void *, uint32_t);
typedef Result (*f_init_tm)(void *, void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint64_t, const void *, uint64_t);   // 末两个 = H.264 的参数集（指针、长度），别的编解码不读
typedef Result (*f_t)(void *);
typedef void (*f_v)(void *);
typedef void *(*f_ev)(void *);
typedef Result (*f_reg)(void *, uint32_t, void *, uint32_t);
typedef Result (*f_sub)(uint64_t *, void *, const void *, uint64_t, int64_t, uint32_t);
typedef Result (*f_acq)(uint32_t *, sync_h *, void *);
typedef void (*f_rel)(void *, uint32_t, uint64_t, uint64_t);
typedef Result (*f_props)(uint16_t *, uint16_t *, uint16_t *, uint16_t *, int64_t *, uint8_t *, void *, uint32_t);
typedef Result (*f_rgba)(const void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, uint64_t, uint64_t);
typedef Result (*f_spc)(uint32_t *);
typedef void (*f_spv)(uint32_t *);
typedef void (*f_spr)(uint32_t *, const sync_h *);
typedef void (*f_sph)(void *, uint32_t *);
typedef int (*f_gstw)(const sync_h *);
typedef Result (*f_enc_init)(uint64_t *, void *, uintptr_t, uint64_t, uint32_t, uint32_t, int32_t, int32_t,
                              uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef Result (*f_enc_reg)(void *, uint32_t, void *, uint32_t);
typedef void (*f_enc_unreg)(void *, uint32_t);
typedef Result (*f_enc_start)(void *);
typedef void (*f_enc_stop)(void *);
typedef Result (*f_enc_acq)(uint32_t *, sync_h *, void *);
typedef Result (*f_enc_sub)(void *, uint32_t, sync_h, int64_t, uint64_t);
typedef Result (*f_enc_sub_rect)(void *, uint32_t, sync_h, int64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef Result (*f_enc_blank)(void *, int64_t, uint64_t);
typedef Result (*f_enc_event_old)(void **, void *);
typedef void *(*f_enc_event_new)(void *);
typedef Result (*f_enc_out)(uint64_t *, uint64_t *, uint64_t *, void *, void *, uint64_t);
typedef Result (*f_enc_out_ts)(uint64_t *, uint64_t *, uint64_t *, int64_t *, void *, void *, uint64_t);
typedef Result (*f_enc_props_short)(void *, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint64_t);
typedef Result (*f_enc_props_full)(void *, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint64_t, uint64_t, uint64_t);
typedef Result (*f_write_rgba)(const void *, uint32_t, const void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef Result (*f_write_nv12)(const void *, uint32_t, const void *, uint64_t, uint64_t, const void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef Result (*f_enc_handle_old)(uint32_t *, const void *);
typedef uint32_t (*f_enc_handle_new)(const void *, uint32_t);

struct codec { const char *init, *fini, *reg, *start, *ready, *sub, *acq, *rel, *props; };
#define CODEC(C, L) { "_ZN2nn5codec" L "Initialize" C "DecoderByTransferMemoryEPNS0_14" C "DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE", \
    "_ZN2nn5codec18Finalize" C "DecoderEPNS0_14" C "DecoderTypeE", "_ZN2nn5codec24Register" C "DecoderBufferEPNS0_14" C "DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj", \
    "_ZN2nn5codec15Start" C "DecoderEPNS0_14" C "DecoderTypeE", "_ZN2nn5codec33Get" C "DecoderSubmissionReadyEventEPNS0_14" C "DecoderTypeE", \
    "_ZN2nn5codec27Submit" C "DecoderInputBufferEPmPNS0_14" C "DecoderTypeEPKvmNS_8TimeSpanEb", "_ZN2nn5codec29Acquire" C "DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14" C "DecoderTypeE", \
    "_ZN2nn5codec29Release" C "DecoderOutputBufferEPNS0_14" C "DecoderTypeEjNS_2gs16NativeSyncHandleE", "_ZN2nn5codec35Get" C "DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14" C "DecoderTypeEj" }
static const struct codec VP9 = CODEC("Vp9", "36"), AV1 = CODEC("Av1", "36");
static const struct codec H264 = { "_ZN2nn5codec37InitializeH264DecoderByTransferMemoryEPNS0_15H264DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeEPKvm",
    "_ZN2nn5codec19FinalizeH264DecoderEPNS0_15H264DecoderTypeE", "_ZN2nn5codec25RegisterH264DecoderBufferEPNS0_15H264DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj",
    "_ZN2nn5codec16StartH264DecoderEPNS0_15H264DecoderTypeE", "_ZN2nn5codec34GetH264DecoderSubmissionReadyEventEPNS0_15H264DecoderTypeE",
    "_ZN2nn5codec28SubmitH264DecoderInputBufferEPmPNS0_15H264DecoderTypeEPKvmNS_8TimeSpanEb", "_ZN2nn5codec30AcquireH264DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_15H264DecoderTypeE",
    "_ZN2nn5codec30ReleaseH264DecoderOutputBufferEPNS0_15H264DecoderTypeEjNS_2gs16NativeSyncHandleE", "_ZN2nn5codec36GetH264DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_15H264DecoderTypeEj" };
#define POOL_SIZE "_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj"
#define POOL_INIT "_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj"
#define POOL_FINI "_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE"
#define POOL_HANDLE "_ZN2nn5codec36GetDecoderImagePoolNativeImageHandleEPKNS0_25VideoDecoderImagePoolTypeEj"
#define READ_RGBA "_ZN2nn5codec26ReadDecoderOutputImageRgbaEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm"
#define READ_RGBA_HDR "_ZN2nn5codec29ReadDecoderOutputImageRgbaHdrEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm"
#define READ_NV12 "_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm"
#define READ_RGBA_HDR_FLOAT "_ZN2nn5codec34ReadDecoderOutputImageRgbaHdrFloatEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm"
#define SP_CREATE "_ZN2nn6syncpt3sdk20CreateSyncPointEventEPNS1_18SyncPointEventTypeE"
#define SP_DESTROY "_ZN2nn6syncpt3sdk21DestroySyncPointEventEPNS1_18SyncPointEventTypeE"
#define SP_REQUEST "_ZN2nn6syncpt3sdk21RequestSyncPointEventEPNS1_18SyncPointEventTypeERKNS1_15SyncPointHandleE"
#define SP_HOLDER "_ZN2nn6syncpt3sdk25InitializeMultiWaitHolderEPNS_2os19MultiWaitHolderTypeEPNS1_18SyncPointEventTypeE"
#define GS_TRYWAIT "_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE"

static const uint8_t red_vp9_0[] = {0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38, 0x24, 0x1c, 0x18, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x78, 0xb9, 0xff, 0xff, 0xfc, 0x8d, 0x78, 0x03, 0x1f, 0xff, 0xff, 0xfe, 0xcf, 0xc8, 0x70, 0xff, 0xff, 0xff, 0xf6, 0xc8, 0xc0, 0x33, 0x35, 0x88, 0x48, 0x00};
static const uint8_t red_vp9_1[] = {0x86, 0x00, 0x40, 0x92, 0x9c, 0x00, 0x40, 0x00, 0x00, 0x02, 0x00, 0x00, 0x54, 0x70};
static const uint8_t red_av1_0[] = {0x12, 0x00, 0x0a, 0x0b, 0x02, 0x00, 0x00, 0x05, 0x55, 0x7f, 0xfc, 0x6a, 0xf9, 0x80, 0x40, 0x32, 0x17, 0x10, 0x00, 0x88, 0x82, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x04, 0x90, 0x1c, 0xa6, 0x3c, 0xff, 0x00, 0x57, 0x0b, 0x7f, 0x53, 0x48};
static const uint8_t red_av1_1[] = {0x12, 0x00, 0x32, 0x11, 0x30, 0x02, 0x00, 0x00, 0x00, 0x00, 0x7a, 0x50, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x9c, 0x50};
static const uint8_t av1c_want[] = {0x81, 0x00, 0x0c, 0x00, 0x0a, 0x0b, 0x02, 0x00, 0x00, 0x05, 0x55, 0x7f, 0xfc, 0x6a, 0xf9, 0x80, 0x40};

// 一个解码器 + 2 张图像（各一个池，同火纹 subsdk2+0xf7a8 每池 1 张），偏好 = 图块模式 2、输出格式 2（布局码 kind：5 = RGBA，10–13 = HDR，cv_kind）
typedef struct { _Alignas(16) uint8_t obj[0x400]; _Alignas(16) uint8_t pool[2][0x20]; uint8_t *mem[2]; uint64_t size; } rig;
static void rig_up_ps(rig *r, const struct codec *c, uint32_t w, uint32_t h, uint32_t kind, const void *ps, uint64_t pn) {
    memset(r, 0, sizeof *r);
    uint32_t pref[16] = {0, kind, (w - 1) | (h - 1) << 16};
    uint64_t align = 0;
    CHECK(((f_psize)E(POOL_SIZE))(&r->size, &align, pref, 1) == 0 && align >= 0x1000 && r->size >= (uint64_t)w * h * (kind == 1 ? 3 : 8) / 2);   // NV12（布局码 1）每像素 1.5 字节，RGBA 4 字节
    for (int i = 0; i < 2; i++) {
        CHECK(!posix_memalign((void **)&r->mem[i], (size_t)align, (size_t)r->size)); memset(r->mem[i], 0xcd, (size_t)r->size);
        CHECK(((f_pinit)E(POOL_INIT))(r->pool[i], r->mem[i], r->size, pref, 1) == 0);
    }
    CHECK(((f_init_tm)E(c->init))(r->obj, NULL, 0, 0, w, h, 0, 0, 2, 0, ps, pn) == 0);
    for (uint32_t i = 0; i < 2; i++) CHECK(((f_reg)E(c->reg))(r->obj, i, r->pool[i], 0) == 0);
    CHECK(((f_reg)E(c->reg))(r->obj, 0, r->pool[0], 0) != 0);
    CHECK(((f_t)E(c->start))(r->obj) == 0);
    CHECK(((f_ev)E(c->ready))(r->obj) == r->obj + 8);
}
static void rig_up_kind(rig *r, const struct codec *c, uint32_t w, uint32_t h, uint32_t kind) { rig_up_ps(r, c, w, h, kind, NULL, 0); }
static void rig_up(rig *r, const struct codec *c, uint32_t w, uint32_t h) { rig_up_kind(r, c, w, h, 5); }
static void rig_down(rig *r, const struct codec *c) {
    int d0 = g_destroys;
    ((f_t)E(c->fini))(r->obj);
    CHECK(g_destroys == d0 + 1 && ((fake_sev *)(r->obj + 8))->destroyed);
    for (int i = 0; i < 2; i++) { ((f_pfini)E(POOL_FINI))(r->pool[i]); free(r->mem[i]); }
}
// 取一个缓冲并等它的帧：同 subsdk2——Acquire 拿序号与句柄，同步点事件 Request 这个句柄，等事件触发
static uint32_t take(rig *r, const struct codec *c, uint32_t *spev, sync_h *hout) {
    uint32_t idx = 99; sync_h h;
    CHECK(((f_acq)E(c->acq))(&idx, &h, r->obj) == 0 && idx < 2 && h.mode == 1);
    ((f_spr)E(SP_REQUEST))(spev, &h);
    // 槽的 SystemEventType 由 InitializeMultiWaitHolder 交给替身（g_sp_sev）；手动清除，TryWait 不清
    for (int t = 0; t < 30000 && !g_trywait(g_sp_sev); t++) usleep(1000);   // 等解码帧的事件，兜底 30 秒（原 2 秒：负载高时解码线程慢就假红）；等不到下一行判红
    CHECK(g_trywait(g_sp_sev) && ((f_gstw)E(GS_TRYWAIT))(&h));
    *hout = h;
    return idx;
}
static void px(rig *r, uint32_t img, uint8_t out[4]) { CHECK(((f_rgba)E(READ_RGBA))(r->pool[img], 0, 3, 5, 1, 1, out, 4, 4) == 0); }
#ifndef S2A_CV_NO_VT   // 只有 H.264 编码小节用（安卓档跳过）
static int enc_wait(void *sev) { for (int t = 0; t < 30000; t++) { if (g_trywait(sev)) return 1; usleep(1000); } return 0; }
#endif

// ---------- 合成码流逐帧对拍（tests/data/vp9_synth/*.ivf，与 #313 同一批码流）：libvpx 与系统后端整幅 RGBA MD5 逐帧相同 ----------
typedef struct { uint8_t *p; size_t n, off; uint32_t count, w, h; } ivf_s;
static int ivf_load(const char *path, ivf_s *s) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return 0; }
    fclose(f);
    if (n < 32 || memcmp(d, "DKIF", 4)) { free(d); return 0; }
    memcpy(&s->w, d + 12, 2); memcpy(&s->h, d + 14, 2); memcpy(&s->count, d + 24, 4);
    s->p = d; s->n = (size_t)n; s->off = 32;
    return 1;
}
static int ivf_next(ivf_s *s, const uint8_t **p, uint32_t *n, int64_t *pts) {
    if (s->off + 12 > s->n) return 0;
    uint32_t sz; uint64_t ts;
    memcpy(&sz, s->p + s->off, 4); memcpy(&ts, s->p + s->off + 4, 8);
    if (s->off + 12 + sz > s->n) return 0;
    *p = s->p + s->off + 12; *n = sz; *pts = (int64_t)ts * 1000000;   // IVF 时间戳按 ms 写
    s->off += 12 + sz;
    return 1;
}
static void md5_buf(const void *p, size_t n, char out[33]) {
    CC_MD5_CTX x; CC_MD5_Init(&x); CC_MD5_Update(&x, p, (CC_LONG)n);
    uint8_t md[16]; CC_MD5_Final(md, &x); for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", md[i]);
}
// 返回出帧数；hashes[i] = 第 i 帧整幅 RGBA 的 MD5；system = 0 libvpx / 1 系统后端
static int stream_hashes(const char *path, int system, uint32_t spev, char (*hashes)[33], int max) {
    ivf_s s;
    if (!ivf_load(path, &s)) return -1;
    if (system) setenv("S2A_VP9_SYSTEM", "1", 1); else unsetenv("S2A_VP9_SYSTEM");
    unsigned long long base = system ? nvn2_vp9_vt_frames() : 0;
    rig r; rig_up(&r, &VP9, s.w, s.h);
    uint64_t id; const uint8_t *p; uint32_t n; int64_t pts; uint32_t submitted = 0;
    while (submitted < s.count && ivf_next(&s, &p, &n, &pts)) {
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, p, n, pts, 0) == 0);
        submitted++;
    }
    int got = 0;
    uint8_t *buf = malloc((size_t)s.w * s.h * 4);
    CHECK(buf != NULL);
    while (got < (int)submitted && got < max) {
        sync_h h; uint32_t idx = take(&r, &VP9, &spev, &h);
        uint16_t w, hh, w2, h2; int64_t p2; uint8_t eos;
        CHECK(((f_props)E(VP9.props))(&w, &hh, &w2, &h2, &p2, &eos, r.obj, idx) == 0);
        CHECK(w == s.w && hh == s.h);
        CHECK(((f_rgba)E(READ_RGBA))(r.pool[idx], 0, 0, 0, w, hh, buf, (uint64_t)w * 4, (uint64_t)w * hh * 4) == 0);
        md5_buf(buf, (size_t)w * hh * 4, hashes[got]);
        ((f_rel)E(VP9.rel))(r.obj, idx, 0, 0);
        got++;
    }
    free(buf);
    if (system) {
        CHECK(nvn2_vp9_vt_frames() >= base + (unsigned long long)got);
        unsetenv("S2A_VP9_SYSTEM");
    }
    rig_down(&r, &VP9);
    free(s.p);
    return got;
}

// 读档自中止竞态的「Flush 一侧」（同 movie 库 subsdk0+0x36e0 → 0x45d0 → 0x4670）：环头 h1 达到就弹出，Cancel + Request 下一帧 h2
static uint32_t *g_race_spev; static sync_h g_race_h1, g_race_h2; static int g_race_saw_h1;
static void *race_flush_side(void *unused) {
    (void)unused;
    g_race_saw_h1 = ((f_gstw)E(GS_TRYWAIT))(&g_race_h1);
    ((f_spv)E("_ZN2nn6syncpt3sdk20CancelSyncPointEventEPNS1_18SyncPointEventTypeE"))(g_race_spev);
    ((f_spr)E(SP_REQUEST))(g_race_spev, &g_race_h2);
    atomic_store(&g_hook_done, 1);
    return NULL;
}
void *s2a_nv_entry(const char *name);
void *nvn2_vi_entry(const char *name);
void *nvn2_red(const char *name, const char *why);
const char *nvn2_red_of(const void *f);
int nvn2_gs_booted(void);
// 红桩 / 中止路径：子进程里调，期望非正常退出
static int dies1(void *f, uintptr_t a0, uintptr_t a1) { fflush(stdout); fflush(stderr); pid_t p = fork(); if (!p) { ((void (*)(uintptr_t, uintptr_t))f)(a0, a1); _exit(0); } int st = 0; waitpid(p, &st, 0); return !(WIFEXITED(st) && WEXITSTATUS(st) == 0); }
// 覆盖率统计（03_SDK接管层_报告）：--cover <名字表>，逐个按装载器同一次序问入口（runtime/src/gfxmode.c：nn::vi 先问显示层、再 nv、再视频解码），
//   每行出「名字<TAB>H|R|-」：H 宿主实现、R 红桩（宿主做不到，调用即中止点名）、- 回 NULL 照原路径。SetLayerCrop 由 host_adapt.m 接（本单测不链），记 H
static int cover(const char *path) {
    FILE *f = fopen(path, "r"); if (!f) { perror(path); return 2; }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0; if (!line[0]) continue;
        void *fn = NULL;
        if (!strcmp(line, "_ZN2nn2vi12SetLayerCropEPNS0_5LayerEiiii")) { printf("%s\tH\n", line); continue; }
        if (!strncmp(line, "_ZN2nn2vi", 9) || !strncmp(line, "_ZNK2nn2vi", 10)) fn = nvn2_vi_entry(line);
        if (!fn && (!strncmp(line, "_Z", 2) || !strncmp(line, "Nv", 2))) { fn = s2a_nv_entry(line); if (!fn) fn = s2a_codec_entry(line); }
        printf("%s\t%s\n", line, !fn ? "-" : nvn2_red_of(fn) ? "R" : "H");
    }
    fclose(f); return 0;
}
int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--cover")) return cover(argv[2]);
    // 下面各小节按「送几包取几帧」核像素与次序；单测线程取帧慢（软解 / 负载高）时追帧会丢过时的帧，这里关掉，只核解码本身
    setenv("S2A_VIDEO_CATCHUP", "0", 1);
    // ---------- av1C ----------
    uint8_t c[256];
    CHECK(nvn2_av1c_from_tu(red_av1_0, sizeof red_av1_0, c, sizeof c) == sizeof av1c_want && !memcmp(c, av1c_want, sizeof av1c_want));
    CHECK(nvn2_av1c_from_tu(red_av1_1, sizeof red_av1_1, c, sizeof c) == 0);
    if (argc == 3) {
        FILE *f = fopen(argv[1], "rb"), *g = fopen(argv[2], "rb"); CHECK(f && g);
        static uint8_t tu[1 << 22], want[512]; size_t n = fread(tu, 1, sizeof tu, f), wn = fread(want, 1, sizeof want, g); fclose(f); fclose(g);
        size_t got = nvn2_av1c_from_tu(tu, n, c, sizeof c);
        printf("真片子 av1C：%zu 字节（期望 %zu）%s\n", got, wn, got == wn && !memcmp(c, want, wn) ? "一致" : "不一致");
        CHECK(got == wn && !memcmp(c, want, wn));
    }

    // ---------- 入口：接管的名字有、偏好与音频照走 SDK ----------
    CHECK(s2a_codec_entry("_ZN2nn5codec5video10InitializeEv") && ((Result (*)(void))s2a_codec_entry("_ZN2nn5codec5video10InitializeEv"))() == 0);
    CHECK(!s2a_codec_entry("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_15ImageTilingModeE"));
    CHECK(!s2a_codec_entry("_ZN2nn5codec21InitializeOpusDecoderEPNS0_15OpusDecoderTypeEiiPvm"));
    // #679 nn::oe::SetGraphicsTargetFrameRate：sdk 内直接调 gs 帧长模式、碰直连档不存在的 gsv 会话。宿主接管：gs 没启动也回成功、不中止；按名字前缀认，改编名后缀不同照接
    {
        void *f1 = s2a_codec_entry("_ZN2nn2oe26SetGraphicsTargetFrameRateENS0_23GraphicsTargetFrameRateE"), *f2 = s2a_codec_entry("_ZN2nn2oe26SetGraphicsTargetFrameRateEi");
        CHECK(f1 && f1 == f2 && !nvn2_gs_booted() && ((Result (*)(int))f1)(30) == 0 && ((Result (*)(int))f1)(60) == 0);
        CHECK(!s2a_codec_entry("_ZN2nn2oe20SetAudioOutputPolicyENS0_17AudioOutputPolicyE"));   // 负对照：oe 的其余函数照走 sdk
        // D-SM6Y：自动档（无参数）同样在 sdk 内直调 gs 帧长模式；接管后 gs 没启动也回成功
        void *f3 = s2a_codec_entry("_ZN2nn2oe30SetGraphicsTargetFrameRateAutoEv");
        CHECK(f3 && f3 != f1 && !nvn2_gs_booted() && ((Result (*)(void))f3)() == 0);
    }
    // nn::vi::GetDisplayVsyncEvent（金刚 / raiders，11-04）：nvn2.c 的 vi 表弱引用到本文件实现；挂到游戏 SystemEvent（托管、自动清除），宿主线程按 60 Hz 触发
    {
        void *nvn2_vi_entry(const char *name);
        uint32_t (*vs)(void *, void *) = (uint32_t (*)(void *, void *))nvn2_vi_entry("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE");
        static fake_sev vsev; int e0 = g_nev;
        CHECK(vs && vs(&vsev, NULL) == 0 && vsev.handle == 0x100u + (uint32_t)e0 && vsev.mode == 1);
        atomic_store(&g_ev[e0].sig, 0);
        struct timespec ts = {0, 100000000};
        // 原先睡 100 ms 再看「被触发过」：负载高时 vsync 线程 100 ms 内轮不上就假红。改等到被触发（兜底 30 秒）
        for (int t = 0; t < 30000 && !atomic_load(&g_ev[e0].sig); t++) usleep(1000);
        CHECK(atomic_load(&g_ev[e0].sig) == 1);   // 被触发过（至少一次）
        // 审计 P1-80：线程随会话走。期望手写：起后活着 1 条；会话代号加一（进程内重启）后退出（活着 0 条）、放掉自己那份事件引用（2 → 1），
        //   之后不再触发（清掉标志再等 100 ms 仍是 0）。旧实现线程永不退出：活着仍 1 条、引用仍 2、标志又被置 1
        int nvn2_vi_vsync_live(void);
        CHECK(nvn2_vi_vsync_live() == 1);
        // 原先睡 100 ms 再看线程退出：改等到活着 0 条且放掉引用（兜底 30 秒）；旧实现线程永不退出，30 秒后仍判红
        atomic_fetch_add(&g_gen, 1); for (int t = 0; t < 30000 && (nvn2_vi_vsync_live() != 0 || g_ev[e0].refs != 1); t++) usleep(1000);
        printf("vsync 线程：会话结束后活着 %d 条（期望 0）、事件引用 %d（期望 1）\n", nvn2_vi_vsync_live(), g_ev[e0].refs);
        CHECK(nvn2_vi_vsync_live() == 0 && g_ev[e0].refs == 1);
        atomic_store(&g_ev[e0].sig, 0); nanosleep(&ts, NULL); CHECK(atomic_load(&g_ev[e0].sig) == 0);   // 负对照短窗：线程已退出，100 ms 内不该再触发（负载高时只会漏检）
    }
    // SDK 20（金刚）的旧版初始化名字：与 SDK 22 新版（带输出模式）接到同一个实现（名字照游戏导入表原样抄，期望不跑被测实现就能写出）
    {
        static const char *pairs[][2] = {
            {"_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
             "_ZN2nn5codec36InitializeVp9DecoderByTransferMemoryEPNS0_14Vp9DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE"},
            {"_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
             "_ZN2nn5codec34InitializeVp9DecoderByRemoteMemoryEPNS0_14Vp9DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE"},
            {"_ZN2nn5codec20InitializeVp8DecoderEPNS0_14Vp8DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
             "_ZN2nn5codec36InitializeVp8DecoderByTransferMemoryEPNS0_14Vp8DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE"},
            {"_ZN2nn5codec20InitializeAv1DecoderEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
             "_ZN2nn5codec34InitializeAv1DecoderByRemoteMemoryEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE"},
            {"_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEjNS0_9CodecModeE",
             "_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj"},
        };
        // H.264 有无输出模式两种写法参数集在栈上的位置不同，各是一个函数（#351），不在这张同名表里；位置由下面「参数集只在初始化里给」五个变体逐个解码核
        for (unsigned i = 0; i < sizeof pairs / sizeof *pairs; i++) { void *o = s2a_codec_entry(pairs[i][0]); CHECK(o && o == s2a_codec_entry(pairs[i][1])); }
        // 旧版可提交事件：出参写回对象 +8（新版返回值同一处）；工作缓冲大小 4 KB / 4 KB 对齐
        _Alignas(16) uint8_t obj[64]; void *ev = NULL;
        Result (*ro)(void **, void *) = (Result (*)(void **, void *))s2a_codec_entry("_ZN2nn5codec33GetVp9DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_14Vp9DecoderTypeE");
        CHECK(ro && ro(&ev, obj) == 0 && ev == obj + 8);
        CHECK(s2a_codec_entry("_ZN2nn5codec34GetH264DecoderSubmissionReadyEventEPPNS_2os15SystemEventTypeEPNS0_15H264DecoderTypeE") == (void *)ro);
        uint64_t wsz = 0, wal = 0; Result (*ws)(uint64_t *, uint64_t *, uint64_t, uint32_t, uint32_t) = (Result (*)(uint64_t *, uint64_t *, uint64_t, uint32_t, uint32_t))s2a_codec_entry("_ZN2nn5codec29CalculateAv1DecoderWorkBufferEPmS1_mtt");
        CHECK(ws && ws(&wsz, &wal, 0, 1920, 1080) == 0 && wsz == 0x1000 && wal == 0x1000);
        CHECK(s2a_codec_entry("_ZN2nn5codec30CalculateH264DecoderWorkBufferEPmS1_mtt") == (void *)ws && s2a_codec_entry("_ZN2nn5codec29CalculateVp8DecoderWorkBufferEPmS1_mtt") == (void *)ws);
    }
    // #955 SDK 19 的按远程内存初始化（`mmttj`：图像尺寸前两个大小参数）：宿主接管、建的是宿主的解码器（Finalize 走宿主、不报「不是宿主初始化的」），64x64
    {
        typedef Result (*f_init_mm)(void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
        static const char *const mm[] = {
            "_ZN2nn5codec20InitializeVp9DecoderEPNS0_14Vp9DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
            "_ZN2nn5codec20InitializeVp8DecoderEPNS0_14Vp8DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
            "_ZN2nn5codec20InitializeAv1DecoderEPNS0_14Av1DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatE",
            "_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatEPKvm" };
        for (unsigned k = 0; k < 4; k++) CHECK(s2a_codec_entry(mm[k]) != NULL);
        _Alignas(16) uint8_t o19[256]; memset(o19, 0, sizeof o19);
        CHECK(((f_init_mm)s2a_codec_entry(mm[0]))(o19, 0x8000, 0x1000, 64, 64, 30, 0, 2) == 0);
        CHECK(((f_t)E(VP9.fini))(o19) == 0);
    }
    CHECK(!s2a_codec_entry("_ZN5movie10VideoFrame20GetNativeImageHandleEPN2nn2gs17NativeImageHandleE"));

    // ---------- 同步句柄比较 ----------
    f_gstw tw = (f_gstw)E(GS_TRYWAIT);
    sync_h zero = {0, 0, 0}, alien = {~77u, 1, 5};
    CHECK(tw(&zero) && tw(&alien));

    // ---------- 同步点事件 ----------
    uint32_t spev = 0; int h0 = g_holders; uint8_t holder[0x40];
    CHECK(((f_spc)E(SP_CREATE))(&spev) == 0);
    ((f_sph)E(SP_HOLDER))(holder, &spev); CHECK(g_holders == h0 + 1);

    // ---------- VP9（libvpx，无损）：两帧红，按登记次序填 ----------
    {
        rig r; rig_up(&r, &VP9, 64, 64);
        uint64_t id = 0; unsigned vf0 = atomic_load(&g_vframes);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 33333000, 0) == 0 && id == 1);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_1, sizeof red_vp9_1, 66666999, 0) == 0 && id == 2);
        sync_h h1, h2; uint32_t i1 = take(&r, &VP9, &spev, &h1), i2 = take(&r, &VP9, &spev, &h2);
        CHECK(i1 == 0 && i2 == 1 && h2.value == h1.value + 1 && h1.id_inv == h2.id_inv);
        CHECK(atomic_load(&g_vframes) - vf0 == 2);   // 两帧新解码的画面各报一次出图节奏（nvn_vpace：≤30 帧片源据此封顶）
        uint16_t w, h, w2, h2_; int64_t pts; uint8_t eos;
        CHECK(((f_props)E(VP9.props))(&w, &h, &w2, &h2_, &pts, &eos, r.obj, i1) == 0 && w == 64 && h == 64 && w2 == 64 && h2_ == 64 && pts == 33333000 && !eos);
        CHECK(((f_props)E(VP9.props))(&w, &h, &w2, &h2_, &pts, &eos, r.obj, i2) == 0 && pts == 66666000 && !eos);
        // #955 SDK 19 的取属性（时间前多 ColorSpace*，9 个参数、序号在第一个栈槽）：同一帧同样的宽高 / 时间，颜色空间写 0（先填 0xdeadbeef）
        {
            typedef Result (*f_props19)(uint16_t *, uint16_t *, uint16_t *, uint16_t *, uint32_t *, int64_t *, uint8_t *, void *, uint64_t);
            f_props19 p19 = (f_props19)s2a_codec_entry("_ZN2nn5codec35GetVp9DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_5movie10ColorSpaceEPNS_8TimeSpanEPbPNS0_14Vp9DecoderTypeEj");
            uint32_t cs = 0xdeadbeef; w = h = w2 = h2_ = 0; pts = 0; eos = 9;
            CHECK(p19 && p19(&w, &h, &w2, &h2_, &cs, &pts, &eos, r.obj, i2) == 0 && w == 64 && h == 64 && w2 == 64 && h2_ == 64 && cs == 0 && pts == 66666000 && !eos);
            static const char *const p19n[] = {
                "_ZN2nn5codec35GetVp8DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_5movie10ColorSpaceEPNS_8TimeSpanEPbPNS0_14Vp8DecoderTypeEj",
                "_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_5movie10ColorSpaceEPNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj",
                "_ZN2nn5codec36GetH264DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_5movie10ColorSpaceEPNS_8TimeSpanEPbPNS0_15H264DecoderTypeEj" };
            for (unsigned k = 0; k < 3; k++) CHECK(s2a_codec_entry(p19n[k]) == (void *)p19);
        }
        uint8_t p[4];
        for (uint32_t k = 0; k < 2; k++) { px(&r, k, p); printf("VP9 第 %u 帧像素 (%u,%u,%u,%u)\n", k, p[0], p[1], p[2], p[3]); CHECK(p[0] >= 253 && p[1] <= 1 && p[2] <= 1 && p[3] == 255); }
        // 释放后再出一帧（流结束：上一帧再给一次带标记）：句柄接着往后
        ((f_rel)E(VP9.rel))(r.obj, i1, 0, 0);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, NULL, 0, 100000000, 1) == 0);
        sync_h h3; uint32_t i3 = take(&r, &VP9, &spev, &h3);
        CHECK(i3 == i1 && h3.value == h2.value + 1);
        CHECK(((f_props)E(VP9.props))(&w, &h, &w2, &h2_, &pts, &eos, r.obj, i3) == 0 && eos == 1 && w == 64);
        CHECK(atomic_load(&g_vframes) - vf0 == 2);   // 流结束标记（重复上一帧）不报
        rig_down(&r, &VP9);
    }

    // ---------- 同一块对象没 Finalize 又 Initialize（诊断「解码器初始化两次」12 份）：不中止，旧的收掉，新的照常出帧；
    //   Finalize 一次只销毁一次游戏事件（期望手写：重建不碰游戏事件，destroyed 仍 0；收尾 +1）。旧实现：第二次 Initialize 直接 die ----------
    {
        rig r; rig_up(&r, &VP9, 64, 64);
        uint64_t id = 0;
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 33333000, 0) == 0 && id == 1);   // 旧解码器里留一包没取
        int d0 = g_destroys;
        CHECK(((f_init_tm)E(VP9.init))(r.obj, NULL, 0, 0, 64, 64, 0, 0, 2, 0, NULL, 0) == 0);
        CHECK(g_destroys == d0 && !((fake_sev *)(r.obj + 8))->destroyed);
        for (uint32_t i = 0; i < 2; i++) CHECK(((f_reg)E(VP9.reg))(r.obj, i, r.pool[i], 0) == 0);
        CHECK(((f_t)E(VP9.start))(r.obj) == 0);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 33333000, 0) == 0 && id == 1);   // 新解码器从 1 数
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_1, sizeof red_vp9_1, 66666999, 0) == 0 && id == 2);
        sync_h h1, h2; uint32_t i1 = take(&r, &VP9, &spev, &h1), i2 = take(&r, &VP9, &spev, &h2);
        uint8_t p[4]; px(&r, i1, p);
        printf("重新初始化后第 1 帧像素 (%u,%u,%u,%u)，期望红 (255,0,0,255)\n", p[0], p[1], p[2], p[3]);
        CHECK(p[0] >= 253 && p[1] <= 1 && p[2] <= 1 && p[3] == 255);
        ((f_rel)E(VP9.rel))(r.obj, i1, 0, 0); ((f_rel)E(VP9.rel))(r.obj, i2, 0, 0);
        rig_down(&r, &VP9);   // 内含：Finalize 后 g_destroys 恰 +1、事件已销毁
    }

    // ---------- VP9 系统后端（S2A_VP9_SYSTEM=1，VideoToolbox）：同样的两帧红走整条接管路径 ----------
    if (nvn2_vp9_vt_probe()) {
        setenv("S2A_VP9_SYSTEM", "1", 1);
        unsigned long long base = nvn2_vp9_vt_frames();
        rig r; rig_up(&r, &VP9, 64, 64);
        uint64_t id = 0;
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 33333000, 0) == 0 && id == 1);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_1, sizeof red_vp9_1, 66666999, 0) == 0 && id == 2);
        sync_h h1, h2; uint32_t i1 = take(&r, &VP9, &spev, &h1), i2 = take(&r, &VP9, &spev, &h2);
        for (uint32_t k = 0; k < 2; k++) { uint8_t p[4]; px(&r, k, p); printf("VP9 系统后端 第 %u 帧像素 (%u,%u,%u,%u)\n", k, p[0], p[1], p[2], p[3]); CHECK(p[0] >= 253 && p[1] <= 1 && p[2] <= 1 && p[3] == 255); }
        printf("VP9 系统后端：VideoToolbox 出帧 %llu（期望 2）\n", nvn2_vp9_vt_frames() - base);
        CHECK(nvn2_vp9_vt_frames() >= base + 2);
        ((f_rel)E(VP9.rel))(r.obj, i1, 0, 0); ((f_rel)E(VP9.rel))(r.obj, i2, 0, 0);
        rig_down(&r, &VP9);
        unsetenv("S2A_VP9_SYSTEM");
    } else {
        printf("VP9 系统后端：本机 VideoToolbox 没有可用的 VP9 解码器，跳过（libvpx 路径仍全绿）\n");
    }

    // ---------- 合成码流逐帧对拍（与 #313 同一批码流）：libvpx 与系统后端整幅 RGBA MD5 逐帧相同 ----------
    //   对拍要真 libvpx 当参考：本机可走系统 VP9、宿主链的是空垫片（S2A_VPX，s2a_vpx_linked() = 0）时整段跳过——系统小节照跑
    if (nvn2_vp9_vt_probe() && s2a_vpx_linked && s2a_vpx_linked()) {
        const char *streams[] = { "tests/data/vp9_synth/adapt_720.ivf", "tests/data/vp9_synth/fp_ragged.ivf" };
        for (unsigned si = 0; si < sizeof streams / sizeof streams[0]; si++) {
            static char a[64][33], b[64][33];
            int na = stream_hashes(streams[si], 0, spev, a, 64);
            if (na < 0) { printf("合成码流 %s：文件不在，跳过\n", streams[si]); continue; }
            CHECK(na > 0);
            int nb = stream_hashes(streams[si], 1, spev, b, 64);
            CHECK(nb == na && !memcmp(a, b, (size_t)na * 33));
            b[0][0] ^= 1; CHECK(memcmp(a, b, (size_t)na * 33) != 0); b[0][0] ^= 1;   // 负对照：比的是内容不是指针
            printf("合成码流 %s：libvpx / 系统后端 %d 帧 RGBA MD5 全同\n", streams[si], na);
        }
    } else if (nvn2_vp9_vt_probe()) printf("合成码流对拍：宿主没链真 libvpx（本机可走系统 VP9，链空垫片），跳过（系统小节照跑）\n");

    // ---------- 11-04 接口面全量：BGRA 读法（SDK 20）、退登记、宿主句柄的阻塞 / 限时等待（gs 与 syncpt 同一实现）----------
    //   期望：红帧 RGBA (254,0,0,255)（上面手算）按 B G R A 存 → (0,0,254,255)；退登记的缓冲不再被 Acquire 给出（环空回 0x1c286f「还没有」），再退回失败，重登记后又给出；
    //   宿主计数器未到的句柄限时 10 ms 等不到（0）、已达到的立即 1
    {
        rig r; rig_up(&r, &VP9, 64, 64);
        uint64_t id = 0;
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 0, 0) == 0);
        sync_h h1; uint32_t i1 = take(&r, &VP9, &spev, &h1);
        uint8_t bg[4] = {9, 9, 9, 9};
        CHECK(((f_rgba)E("_ZN2nn5codec26ReadDecoderOutputImageBgraEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm"))(r.pool[i1], 0, 3, 5, 1, 1, bg, 4, 4) == 0);
        printf("BGRA 读法像素 (%u,%u,%u,%u)\n", bg[0], bg[1], bg[2], bg[3]);
        CHECK(bg[0] <= 1 && bg[1] <= 1 && bg[2] >= 253 && bg[3] == 255);
        Result (*unreg)(void *, uint32_t) = (Result (*)(void *, uint32_t))E("_ZN2nn5codec26UnregisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEj");
        CHECK(E("_ZN2nn5codec27UnregisterH264DecoderBufferEPNS0_15H264DecoderTypeEj") == (void *)unreg && E("_ZN2nn5codec26UnregisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEj") == (void *)unreg);
        uint32_t other = 1 - i1, idx = 99; sync_h hx;
        CHECK(unreg(r.obj, other) == 0 && ((f_acq)E(VP9.acq))(&idx, &hx, r.obj) == 0x1c286f && unreg(r.obj, other) != 0);
        CHECK(((f_reg)E(VP9.reg))(r.obj, other, r.pool[other], 0) == 0 && ((f_acq)E(VP9.acq))(&idx, &hx, r.obj) == 0 && idx == other);
        int (*tw2)(const sync_h *, int64_t) = (int (*)(const sync_h *, int64_t))E("_ZN2nn2gs19TimedWaitNativeSyncERKNS0_16NativeSyncHandleENS_8TimeSpanE");
        CHECK(E("_ZN2nn6syncpt3sdk18TimedWaitSyncPointERKNS1_15SyncPointHandleENS_8TimeSpanE") == (void *)tw2 && E("_ZN2nn6syncpt3sdk16TryWaitSyncPointERKNS1_15SyncPointHandleE") == E(GS_TRYWAIT)
              && E("_ZN2nn2gs14WaitNativeSyncERKNS0_16NativeSyncHandleE") == E("_ZN2nn6syncpt3sdk13WaitSyncPointERKNS1_15SyncPointHandleE"));
        sync_h far = {h1.id_inv, 1, h1.value + 100};
        uint64_t t0 = now_ns(); int got = tw2(&far, 10000000); uint64_t dt = now_ns() - t0;
        CHECK(!got && dt >= 9000000 && tw2(&h1, 0) == 1);
        ((void (*)(const sync_h *))E("_ZN2nn2gs14WaitNativeSyncERKNS0_16NativeSyncHandleE"))(&h1);   // 已达到：立即返回
        rig_down(&r, &VP9);
    }
    // ---------- PR2 HDR 视频读回非致命回退：HDR 布局码（10–13）建池 → 现有红色码流解码 → RgbaHdr 按 8 位 RGBA 读出 ----------
    //   池布局对 HDR 布局码本就按 8 位 RGBA 写出（cv_kind 记 IMG_HDR、cv_layout 非 NV12 一律 4 字节/像素行距）：ReadDecoderOutputImageRgbaHdr
    //   转发 cv_read_rgba，期望成功、像素与 Rgba 路径逐字节一致（红 (254,0,0,255)±1）；ReadDecoderOutputImageRgbaHdrFloat 保持失败
    //   （float 读回布局未核，不编 fp16/fp32）。真实 HDR 视频标题（火纹）的整链行为本机不可测：未测项，验收口径 = 单测 + 边界诚实。
    for (uint32_t code = 10; code <= 13; code++) {
        rig r; rig_up_kind(&r, &VP9, 64, 64, code);
        uint64_t id = 0;
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 33333000, 0) == 0);
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_1, sizeof red_vp9_1, 66666999, 0) == 0);
        sync_h h1, h2; take(&r, &VP9, &spev, &h1); take(&r, &VP9, &spev, &h2);
        for (uint32_t k = 0; k < 2; k++) {
            uint8_t q[4] = {9, 9, 9, 9}, p[4] = {9, 9, 9, 9};
            px(&r, k, p);   // Rgba 路径：同一张图像同一矩形
            CHECK(((f_rgba)E(READ_RGBA_HDR))(r.pool[k], 0, 3, 5, 1, 1, q, 4, 4) == 0);
            printf("VP9 HDR 布局码 %u 第 %u 帧 RgbaHdr 像素 (%u,%u,%u,%u)，Rgba 路径 (%u,%u,%u,%u)\n", code, k, q[0], q[1], q[2], q[3], p[0], p[1], p[2], p[3]);
            CHECK(!memcmp(p, q, 4) && q[0] >= 253 && q[1] <= 1 && q[2] <= 1 && q[3] == 255);
        }
        uint8_t qf[4] = {9, 9, 9, 9};
        CHECK(((f_rgba)E(READ_RGBA_HDR_FLOAT))(r.pool[0], 0, 3, 5, 1, 1, qf, 4, 4) != 0 && qf[0] == 9 && qf[3] == 9);   // float 读回保持失败：不写缓冲
        rig_down(&r, &VP9);
    }
    // ---------- 读档自中止（11-06 时之笛 Switch 2：subsdk0 movie 库 0x4480 取帧 TryWait 未达到 → AbortImpl，sdk+0x1a5560 Break）----------
    //   movie 的事件管理器线程只在同步点事件触发后取环头帧，环头的同步句柄必须已达到，否则中止。游戏 Flush 时另一条线程直接取环头
    //   （TryWaitNativeSync 达到就弹出，再 Cancel + Request 下一帧的句柄）。期望：解码线程「达到 h1」的触发与这次取消 + 请求 h2 无论怎么交错，
    //   事件只要是触发态，h2 就必须已达到（h2 的帧还没提交，绝不会达到 → 事件必须是清掉的）
    {
        rig r; rig_up(&r, &VP9, 64, 64);
        uint32_t i1 = 99, i2 = 99; sync_h h1, h2;
        CHECK(((f_acq)E(VP9.acq))(&i1, &h1, r.obj) == 0 && ((f_acq)E(VP9.acq))(&i2, &h2, r.obj) == 0 && h2.value == h1.value + 1);
        g_hook_fn = race_flush_side; g_race_spev = &spev; g_race_h1 = h1; g_race_h2 = h2;
        ((f_spr)E(SP_REQUEST))(&spev, &h1);
        uint64_t sev = (uint64_t)(((fake_sev *)g_sp_sev)->handle - 0x100) + 1;
        CHECK(atomic_load(&g_ev[sev - 1].sig) == 0);
        atomic_store(&g_hook_done, 0); atomic_store(&g_hook_fired, 0); atomic_store(&g_hook_ev, sev);
        uint64_t id = 0;
        CHECK(((f_sub)E(VP9.sub))(&id, r.obj, red_vp9_0, sizeof red_vp9_0, 0, 0) == 0);
        for (int t = 0; t < 30000 && !(atomic_load(&g_hook_fired) && atomic_load(&g_hook_done)); t++) usleep(1000);   // 兜底 30 秒（原 3 秒）
        CHECK(atomic_load(&g_hook_fired) && atomic_load(&g_hook_done) && g_race_saw_h1);
        int sig = atomic_load(&g_ev[sev - 1].sig), h2_ok = ((f_gstw)E(GS_TRYWAIT))(&h2);
        printf("读档自中止竞态：解码线程触发与取消 + 请求下一帧交错后，事件 %s、下一帧句柄 %s（期望：事件清着、句柄未达到）\n", sig ? "触发着" : "清着", h2_ok ? "已达到" : "未达到");
        CHECK(!sig || h2_ok);
        ((f_spv)E("_ZN2nn6syncpt3sdk20CancelSyncPointEventEPNS1_18SyncPointEventTypeE"))(&spev);
        rig_down(&r, &VP9);
    }
    // ---------- nn::gs 启动 / 检查 / 分配器（与 nv:: 同一份状态）：没启动时 Check 照 sdk 语义中止，BootGraphicsSystem 后放行 ----------
    {
        void *chk = E("_ZN2nn2gs3sdk30CheckGraphicsSystemInitializedEPKcm");
        CHECK(!nvn2_gs_booted() && dies1(chk, (uintptr_t)"t", 1));
        static uint8_t gpool[256];
        CHECK(((Result (*)(void *, uint64_t))E("_ZN2nn2gs3sdk18BootGraphicsSystemEPvm"))(gpool, sizeof gpool) == 0 && nvn2_gs_booted() && !dies1(chk, (uintptr_t)"t", 1));
        int A, F, R, U; void *a = 0, *f = 0, *rr = 0;
        ((void (*)(void *, void *, void *, void *))E("_ZN2nn2gs3sdk27InitializeGraphicsAllocatorEPFPvmmS2_EPFvS2_S2_EPFS2_S2_mS2_ES2_"))(&A, &F, &R, &U);
        ((void (*)(void **, void **, void **))E("_ZN2nn2gs3sdk20GetGraphicsAllocatorEPPFPvmmS2_EPPFvS2_S2_EPPFS2_S2_mS2_E"))(&a, &f, &rr);
        void *na = 0, *nf = 0, *nr = 0, *nu = 0;
        ((void (*)(void **, void **, void **, void **))s2a_nv_entry("_ZN2nv20GetGraphicsAllocatorEPPFPvmmS0_EPPFvS0_S0_EPPFS0_S0_mS0_EPS0_"))(&na, &nf, &nr, &nu);
        CHECK(a == &A && f == &F && rr == &R && na == &A && nu == &U);
        ((void (*)(void))E("_ZN2nn2gs8FinalizeEv"))(); CHECK(!nvn2_gs_booted());
    }
#ifndef S2A_CV_NO_VT   // 安卓档（runtime/tests/mk/nvn2_codec_avc.mk）：H.264 编码器没有后端，入口不接管
    // ---------- H.264 编码（VideoToolbox）：SDK 20 真实导入名、0x140 字节客体、图像池 → 输入同步句柄 → 输出事件 → AVCC → 解码往返 ----------
    {
        static const char *const pool_size = "_ZN2nn5codec31CalculateEncoderImagePoolBufferEPmS1_RKNS0_27VideoEncoderImagePreferenceEj";
        static const char *const pool_init = "_ZN2nn5codec26InitializeEncoderImagePoolEPNS0_25VideoEncoderImagePoolTypeEPvmRKNS0_27VideoEncoderImagePreferenceEj";
        static const char *const pool_fini = "_ZN2nn5codec24FinalizeEncoderImagePoolEPNS0_25VideoEncoderImagePoolTypeE";
        static const char *const handle_old = "_ZN2nn5codec36GetEncoderImagePoolNativeImageHandleEPNS_2gs17NativeImageHandleEPKNS0_25VideoEncoderImagePoolTypeE";
        static const char *const handle_new = "_ZN2nn5codec36GetEncoderImagePoolNativeImageHandleEPKNS0_25VideoEncoderImagePoolTypeEj";
        static const char *const write_rgba = "_ZN2nn5codec26WriteEncoderInputImageRgbaEPKNS0_25VideoEncoderImagePoolTypeEjPKvmmtttt";
        static const char *const init = "_ZN2nn5codec21InitializeH264EncoderEPmPNS0_15H264EncoderTypeEPvmttiNS_5movie11BitRateModeENS5_10AvcProfileENS5_8AvcLevelEiiiiibbibNS0_15HardwareProfileEi";
        static const char *const init_new = "_ZN2nn5codec21InitializeH264EncoderEPmPNS0_15H264EncoderTypeEPvmttiNS_5movie11BitRateModeENS5_10AvcProfileENS5_8AvcLevelEiiiiibbibNS0_27VideoEncoderHardwareProfileEi";
        static const char *const fini = "_ZN2nn5codec19FinalizeH264EncoderEPNS0_15H264EncoderTypeE";
        static const char *const reg = "_ZN2nn5codec25RegisterH264EncoderBufferEPNS0_15H264EncoderTypeEjPNS0_25VideoEncoderImagePoolTypeEj";
        static const char *const unreg = "_ZN2nn5codec27UnregisterH264EncoderBufferEPNS0_15H264EncoderTypeEj";
        static const char *const start = "_ZN2nn5codec16StartH264EncoderEPNS0_15H264EncoderTypeE";
        static const char *const stop = "_ZN2nn5codec15StopH264EncoderEPNS0_15H264EncoderTypeE";
        static const char *const acq = "_ZN2nn5codec29AcquireH264EncoderInputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_15H264EncoderTypeE";
        static const char *const sub = "_ZN2nn5codec28SubmitH264EncoderInputBufferEPNS0_15H264EncoderTypeEjNS_2gs16NativeSyncHandleENS_8TimeSpanEb";
        static const char *const sub_rect = "_ZN2nn5codec28SubmitH264EncoderInputBufferEPNS0_15H264EncoderTypeEjNS_2gs16NativeSyncHandleENS_8TimeSpanEbtttt";
        static const char *const blank = "_ZN2nn5codec16BlankH264EncoderEPNS0_15H264EncoderTypeENS_8TimeSpanEb";
        static const char *const event_old = "_ZN2nn5codec30GetH264EncoderOutputReadyEventEPPNS_2os15SystemEventTypeEPNS0_15H264EncoderTypeE";
        static const char *const event_new = "_ZN2nn5codec30GetH264EncoderOutputReadyEventEPNS0_15H264EncoderTypeE";
        static const char *const out = "_ZN2nn5codec26GetH264EncoderOutputBufferEPmS1_S1_PNS0_15H264EncoderTypeEPvm";
        static const char *const out_ts = "_ZN2nn5codec26GetH264EncoderOutputBufferEPmS1_S1_PNS_8TimeSpanEPNS0_15H264EncoderTypeEPvm";
        static const char *const props_short = "_ZN2nn5codec24SetH264EncoderPropertiesEPNS0_15H264EncoderTypeEiiiiiiib";
        static const char *const props_full = "_ZN2nn5codec24SetH264EncoderPropertiesEPNS0_15H264EncoderTypeEiiiiiiiiib";
        _Alignas(16) uint8_t enc[0x140], pool[2][0x20];
        uint8_t *mem[2]; uint64_t size = 0, align = 0, out_size = 0;
        uint32_t pref[16] = {0, 2, 63 | 63 << 16};
        CHECK(((f_psize)E(pool_size))(&size, &align, pref, 2) == 0 && align >= 0x1000 && size >= 2ull * 64 * 64 * 4);
        for (int i = 0; i < 2; i++) { CHECK(!posix_memalign((void **)&mem[i], (size_t)align, (size_t)size)); CHECK(((f_pinit)E(pool_init))(pool[i], mem[i], size, pref, 1) == 0); }
        uint32_t h0 = 0;
        CHECK(((f_enc_handle_old)E(handle_old))(&h0, pool[0]) == 0 && h0 != 0);
        CHECK(((f_enc_handle_new)E(handle_new))(pool[0], 0) == h0 && ((f_enc_handle_new)E(handle_new))(pool[0], 1) == 0);
        CHECK(((f_enc_init)E(init))(&out_size, enc, 0, 0, 64, 64, 30, 0, 0, 0, 2000000, 30, 0, 0, 1, 0, 0, 0, 1, 0, 1) == 0 && out_size >= 4096);
        CHECK(E(init_new) == E(init));
        void *ev = NULL;
        CHECK(((f_enc_event_old)E(event_old))(&ev, enc) == 0 && ev == enc + 8);
        CHECK(((f_enc_event_new)E(event_new))(enc) == enc + 8);
        CHECK(((f_enc_reg)E(reg))(enc, 0, pool[0], 0) == 0 && ((f_enc_reg)E(reg))(enc, 1, pool[1], 0) == 0);
        CHECK(((f_enc_reg)E(reg))(enc, 0, pool[0], 0) == 0xfa26f);
        CHECK(((f_enc_start)E(start))(enc) == 0);
        CHECK(((f_enc_props_short)E(props_short))(enc, 2000000, 30, 30, 0, 0, 1, 1, 0) == 0);
        CHECK(((f_enc_props_full)E(props_full))(enc, 2000000, 30, 30, 0, 0, 1, 1, 0, 50, 0) == 0);
        uint8_t *rgba[2];
        for (int i = 0; i < 2; i++) { rgba[i] = malloc(64 * 64 * 4); CHECK(rgba[i]); for (int p = 0; p < 64 * 64; p++) { rgba[i][4*p] = i ? 0 : 255; rgba[i][4*p+1] = i ? 255 : 0; rgba[i][4*p+2] = 0; rgba[i][4*p+3] = 255; }
            CHECK(((f_write_rgba)E(write_rgba))(pool[i], 0, rgba[i], 64 * 64 * 4, 64 * 4, 0xaaaa0000ull, 0xbbbb0000ull, 0xcccc0000ull | 64, 0xdddd0000ull | 64) == 0); }
        uint8_t *encoded = malloc((size_t)out_size); CHECK(encoded);
        rig dec; rig_up(&dec, &H264, 64, 64);
        for (int frame = 0; frame < 2; frame++) {
            uint32_t idx = 99; sync_h sh;
            CHECK(((f_enc_acq)E(acq))(&idx, &sh, enc) == 0 && idx == (uint32_t)frame);
            if (frame) CHECK(((f_gstw)E(GS_TRYWAIT))(&sh));
            if (frame) CHECK(((f_enc_sub_rect)E(sub_rect))(enc, idx, sh, (int64_t)frame * 33333000, frame == 0, 0xaaaa0000ull, 0xbbbb0000ull, 0xcccc0000ull | 64, 0xdddd0000ull | 64) == 0);
            else CHECK(((f_enc_sub)E(sub))(enc, idx, sh, 0, 1) == 0);
            CHECK(enc_wait(ev));
            uint64_t off = ~0ull, n = 0, flags = 0; int64_t pts = -1;
            uint64_t short_off = 0, short_n = 0, short_flags = 0;
            CHECK(((f_enc_out_ts)E(out_ts))(&short_off, &short_n, &short_flags, &pts, enc, encoded, 1) != 0 && g_trywait(ev));
            CHECK(((f_enc_out_ts)E(out_ts))(&off, &n, &flags, &pts, enc, encoded, out_size) == 0 && off == 0 && n > 0 && n <= out_size && pts == frame * 33333000);
            CHECK(frame != 0 || (flags & 1));
            uint64_t id = 0; CHECK(((f_sub)E(H264.sub))(&id, dec.obj, encoded, n, (int64_t)frame * 33333000, 0) == 0);
            sync_h dh; uint32_t di = take(&dec, &H264, &spev, &dh); uint8_t p[4]; px(&dec, di, p);
            printf("H.264 编码第 %d 帧：%llu 字节 flags=%llu，解码像素 (%u,%u,%u,%u)\n", frame, (unsigned long long)n, (unsigned long long)flags, p[0], p[1], p[2], p[3]);
            CHECK(frame ? (p[1] >= 220 && p[0] <= 32 && p[2] <= 32) : (p[0] >= 220 && p[1] <= 32 && p[2] <= 32));
            ((f_rel)E(H264.rel))(dec.obj, di, 0, 0);
        }
        uint64_t off = 0, n = 0, flags = 0;
        uint32_t mi[2]; sync_h mh[2];
        for (int i = 0; i < 2; i++) {
            CHECK(((f_enc_acq)E(acq))(&mi[i], &mh[i], enc) == 0 && ((f_gstw)E(GS_TRYWAIT))(&mh[i]));
            CHECK(((f_enc_sub)E(sub))(enc, mi[i], mh[i], 100000000 + (int64_t)i * 33333000, 0) == 0);
        }
        sync_h *guest_sync0 = (sync_h *)((uint8_t *)enc + 0xc0 + (size_t)mi[0] * 16), *guest_sync1 = (sync_h *)((uint8_t *)enc + 0xc0 + (size_t)mi[1] * 16);
        CHECK(guest_sync1->value == guest_sync0->value + 1);
        for (int i = 0; i < 2; i++) { CHECK(enc_wait(ev)); CHECK(((f_enc_out)E(out))(&off, &n, &flags, enc, encoded, out_size) == 0 && n > 0); }
        CHECK(((f_enc_blank)E(blank))(enc, 66666000, 0) == 0 && enc_wait(ev));
        CHECK(((f_enc_out)E(out))(&off, &n, &flags, enc, encoded, out_size) == 0 && n > 0);
        uint32_t blocked_idx = 99; sync_h blocked;
        CHECK(((f_enc_acq)E(acq))(&blocked_idx, &blocked, enc) == 0 && blocked_idx < 2);
        blocked.value += 100; uint64_t wait0 = now_ns();
        CHECK(((f_enc_sub)E(sub))(enc, blocked_idx, blocked, 99999000, 0) != 0 && now_ns() - wait0 >= 90000000ull);
        uint32_t alien_idx = 99; sync_h alien_sh, alien = {~77u, 1, 5};
        CHECK(((f_enc_acq)E(acq))(&alien_idx, &alien_sh, enc) == 0);
        wait0 = now_ns(); CHECK(((f_enc_sub)E(sub))(enc, alien_idx, alien, 99999000, 0) != 0 && now_ns() - wait0 < 500000000ull);
        ((f_enc_unreg)E(unreg))(enc, 1); CHECK(((f_enc_reg)E(reg))(enc, 1, pool[1], 0) == 0);
        ((f_enc_stop)E(stop))(enc);
        int d0 = g_destroys; ((f_v)E(fini))(enc); CHECK(g_destroys == d0 + 1 && ((fake_sev *)ev)->destroyed);
        rig_down(&dec, &H264);
        uint32_t npref[16] = {0, 4, 63 | 63 << 16}; uint64_t nsize = 0, nalign = 0; uint8_t npool[0x20], nenc[0x140], *nvmem = NULL; void *nev = NULL;
        CHECK(((f_psize)E(pool_size))(&nsize, &nalign, npref, 1) == 0 && !posix_memalign((void **)&nvmem, (size_t)nalign, (size_t)nsize));
        CHECK(((f_pinit)E(pool_init))(npool, nvmem, nsize, npref, 1) == 0);
        CHECK(((f_enc_init)E(init_new))(&out_size, nenc, 0, 0, 64, 64, 30, 0, 0, 0, 2000000, 30, 0, 0, 1, 0, 0, 0, 1, 0, 1) == 0);
        CHECK(((f_enc_event_old)E(event_old))(&nev, nenc) == 0 && ((f_enc_reg)E(reg))(nenc, 0, npool, 0) == 0 && ((f_enc_start)E(start))(nenc) == 0);
        uint8_t y[64 * 64], uv[32 * 64]; memset(y, 145, sizeof y); for (int i = 0; i < 32 * 32; i++) { uv[2*i] = 54; uv[2*i+1] = 34; }
        CHECK(((f_write_nv12)E("_ZN2nn5codec26WriteEncoderInputImageNv12EPKNS0_25VideoEncoderImagePoolTypeEjPKvmmS5_mmtttt"))(npool, 0, y, sizeof y, 64, uv, sizeof uv, 64, 0, 0, 64, 64) == 0);
        uint8_t ry[48 * 48], ruv[24 * 48]; memset(ry, 81, sizeof ry); for (int i = 0; i < 24 * 24; i++) { ruv[2*i] = 90; ruv[2*i+1] = 240; }
        CHECK(((f_write_nv12)E("_ZN2nn5codec26WriteEncoderInputImageNv12EPKNS0_25VideoEncoderImagePoolTypeEjPKvmmS5_mmtttt"))(npool, 0, ry, sizeof ry, 48, ruv, sizeof ruv, 48, 8, 8, 48, 48) == 0);
        uint32_t ni = 99; sync_h nsh; CHECK(((f_enc_acq)E(acq))(&ni, &nsh, nenc) == 0 && ni == 0);
        CHECK(((f_enc_sub_rect)E(sub_rect))(nenc, ni, nsh, 0, 1, 8, 8, 48, 48) == 0 && enc_wait(nev));
        CHECK(((f_enc_out)E(out))(&off, &n, &flags, nenc, encoded, out_size) == 0 && n > 0);
        rig ndec; rig_up(&ndec, &H264, 64, 64); uint64_t nid = 0; CHECK(((f_sub)E(H264.sub))(&nid, ndec.obj, encoded, n, 0, 0) == 0);
        sync_h ndh; uint32_t ndi = take(&ndec, &H264, &spev, &ndh); uint8_t np[4]; px(&ndec, ndi, np);
        printf("H.264 NV12 编码：%llu 字节，解码像素 (%u,%u,%u,%u)\n", (unsigned long long)n, np[0], np[1], np[2], np[3]);
        CHECK(np[0] >= 220 && np[1] <= 32 && np[2] <= 32 && np[3] == 255);
        ((f_v)E(fini))(nenc); rig_down(&ndec, &H264); ((f_pfini)E(pool_fini))(npool); free(nvmem);
        free(encoded); free(rgba[0]); free(rgba[1]);
        for (int i = 0; i < 2; i++) { ((f_pfini)E(pool_fini))(pool[i]); free(mem[i]); }
    }
#else
    printf("H.264 编码：安卓档没有编码后端（入口不接管），跳过\n");
#endif

    // ---------- 族内宿主做不到的：红桩（装载打红行，调用即中止点名）；族内纯函数 / 数据符号 / 族外：照原路径 ----------
    {
        // 红桩只给有实证的：gs 未启动模拟执行进了 gsv 会话（编码器图像池、别名池、gsv 视频服务会话）或经 syncpt 库表跳空（库表转发、NvRm 栅栏转同步句柄）
        static const char *const red[] = {
            "_ZN2nn5codec31InitializeDecoderAliasImagePoolEPNS0_25VideoDecoderImagePoolTypeENS_2gs17NativeImageHandleEj",
            "_ZN2nn5codec31InitializeEncoderAliasImagePoolEPNS0_25VideoEncoderImagePoolTypeENS_2gs17NativeImageHandleEj",
            "_ZN2nn5codec26InitializeEncoderImagePoolEPNS0_25VideoEncoderImagePoolTypeENS_5gsdrv16WeakNativeHandleEmRKNS0_27VideoEncoderImagePreferenceEj",
            "_ZN2nn6syncpt3sdk19MakeSyncPointHandleENS1_13SyncCounterIdEmNS1_13SyncValueModeE",
            "_ZN2nn6syncpt3sdk21CreateDebugSyncDeviceEPNS1_19DebugSyncDeviceTypeE",
            "_ZN2nn2gs8external32GetNativeSyncHandleFromNvRmFenceERKNS1_12NvRmFenceRecE",   // Pokopia subsdk0 导入
            "_ZN2nn5codec5video6detail17ShimLibraryGlobal10InitializeEv",
        };
        static const char *const why[] = { "别名", "别名", "远程", "库表", "调试", "NvRm", "gsv" };
        for (unsigned i = 0; i < sizeof red / sizeof *red; i++) { void *f = s2a_codec_entry(red[i]); CHECK(f && nvn2_red_of(f) && strstr(nvn2_red_of(f), why[i])); }
        // 族内没接、但没有原路径必中止实证的：照原路径（加密输入 / 原生窗口 / nvnSync 由原生同步句柄初始化）
        CHECK(!s2a_codec_entry("_ZN2nn5codec36SubmitEncryptedVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKNS0_18EncryptionPropertyEPKvmNS_8TimeSpanEb")
              && !s2a_codec_entry("_ZN2nn2gs3sdk19ConnectNativeWindowEPvPKcNS1_21NativeWindowAttributeE")
              && !s2a_codec_entry("_Z37nvnSyncInitializeFromNativeSyncHandleP7NVNsyncP9NVNdeviceN2nn2gs16NativeSyncHandleE"));
        CHECK(dies1(s2a_codec_entry(red[0]), 0, 0));
        static const char *const pass[] = {
            "_ZN2nn2gs3sdk17ReadUserImageRgbaEPvmmRKNS_3gsv7imgdesc4impl4user5ounce22CpuUserImageDescriptorEPKvtttt", "_ZN2nn2gs21EmptyNativeSyncHandleE",
            "_ZN2nn6syncpt3sdk39MakeSyncPointHandleFromNativeSyncHandleERKNS_2gs16NativeSyncHandleE", "_ZN2nn5codec25MakeEncodeImagePreferenceEtt",
            "_ZN2nn2gs35InstallIpcResultCheckForApplicationEv", "_ZN3nvn11NativeImageaSERKS0_", "_ZN2nn5codec4OpusEv" };
        for (unsigned i = 0; i < sizeof pass / sizeof *pass; i++) CHECK(!s2a_codec_entry(pass[i]));
        // NVN2 原生图像的 C++ 包装（this 在前）：与 C 版同一实现；InitializeTexture 参数次序反过来，单独一个
        CHECK(E("_ZN3nvn11NativeImage10InitializeEPKNS_18NativeImageBuilderE") == E("_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder"));
        CHECK(E("_ZNK3nvn18NativeImageBuilder9GetFormatEv") == E("_Z30nvnNativeImageBuilderGetFormatPK21NVNnativeImageBuilder"));
        void *it = E("_ZN3nvn11NativeImage17InitializeTextureEPNS_7TextureE"); CHECK(!nvn2_red_of(it) && it != E("_Z35nvnTextureInitializeFromNativeImageP10NVNtextureP14NVNnativeImage"));
    }

    // ---------- H.264（VideoToolbox）：NAL 切分、起始码 / 长度前缀两种输入各解两帧 ----------
    {
        size_t nal[8][2];
        int k = nvn2_h264_nals(h264_f0_ab, sizeof h264_f0_ab, nal, 8);
        CHECK(k == 3 && (h264_f0_ab[nal[0][0]] & 0x1f) == 7 && (h264_f0_ab[nal[1][0]] & 0x1f) == 8 && (h264_f0_ab[nal[2][0]] & 0x1f) == 5 && nal[2][1] == sizeof h264_f0_ab);
        k = nvn2_h264_nals(h264_f0_avcc, sizeof h264_f0_avcc, nal, 8);
        CHECK(k == 3 && (h264_f0_avcc[nal[0][0]] & 0x1f) == 7 && nal[0][1] - nal[0][0] == (size_t)h264_f0_avcc[3] && nal[2][1] == sizeof h264_f0_avcc);
        static const uint8_t bad[] = {0x00, 0x00, 0x10, 0x00, 0x65};   // 长度 0x1000 > 包长
        CHECK(nvn2_h264_nals(bad, sizeof bad, nal, 8) == -1);
        const uint8_t *f0[2] = {h264_f0_ab, h264_f0_avcc}, *f1[2] = {h264_f1_ab, h264_f1_avcc};
        size_t n0[2] = {sizeof h264_f0_ab, sizeof h264_f0_avcc}, n1[2] = {sizeof h264_f1_ab, sizeof h264_f1_avcc};
        for (int v = 0; v < 2; v++) {
            rig r; rig_up(&r, &H264, 64, 64);
            uint64_t id;
            CHECK(((f_sub)E(H264.sub))(&id, r.obj, f0[v], n0[v], 0, 0) == 0);
            CHECK(((f_sub)E(H264.sub))(&id, r.obj, f1[v], n1[v], 33333000, 0) == 0);
            sync_h a, b; take(&r, &H264, &spev, &a); take(&r, &H264, &spev, &b);
            uint8_t p[4];
            for (uint32_t i = 0; i < 2; i++) { px(&r, i, p); printf("H.264（%s）第 %u 帧像素 (%u,%u,%u,%u)\n", v ? "长度前缀" : "起始码", i, p[0], p[1], p[2], p[3]);
                CHECK(p[0] >= 251 && p[1] <= 3 && p[2] <= 3 && p[3] == 255); }
            rig_down(&r, &H264);
        }
    }

    // ---------- H.264 参数集只在初始化里给（#351：码流里从不带 SPS / PPS 的片头）----------
    //   期望：同一对红帧去掉 SPS / PPS 只送片数据，参数集改由初始化末尾的 (指针, 长度) 给，三种写法（avcC / 起始码 / 长度前缀）都解出 (254,0,0,255)±3。
    //   avcC 按 ISO 14496-15 手拼：01、profile 0x64、兼容 0x00、level 0x0a（= SPS 第 1–3 字节）、0xff（4 字节长度）、0xe1（1 个 SPS）、长度 23、SPS、01、长度 6、PPS。
    //   h264_f0_avcc 的布局（.inc 头注释）：[0,4) 长度 23、[4,27) SPS、[27,31) 长度 6、[31,37) PPS、[37,…) 长度前缀的 IDR。
    //   另外五个初始化变体（参数集在 x7 / 栈上不同位置）各走一遍 avcC：解出同像素即位置对；负对照是撤掉宿主读参数集的改动，这几项等 30 秒后红。
    {
        CHECK(h264_f0_avcc[3] == 23 && h264_f0_avcc[30] == 6 && (h264_f0_avcc[4] & 0x1f) == 7 && (h264_f0_avcc[31] & 0x1f) == 8 && (h264_f0_avcc[41] & 0x1f) == 5);
        const uint8_t *sps = h264_f0_avcc + 4, *pps = h264_f0_avcc + 31;
        uint8_t avcc[64]; size_t an = 0;
        avcc[an++] = 1; avcc[an++] = sps[1]; avcc[an++] = sps[2]; avcc[an++] = sps[3]; avcc[an++] = 0xff; avcc[an++] = 0xe1; avcc[an++] = 0; avcc[an++] = 23;
        memcpy(avcc + an, sps, 23); an += 23; avcc[an++] = 1; avcc[an++] = 0; avcc[an++] = 6; memcpy(avcc + an, pps, 6); an += 6;
        uint8_t ab[64]; size_t bn = 0;
        static const uint8_t sc[4] = {0, 0, 0, 1};
        memcpy(ab + bn, sc, 4); bn += 4; memcpy(ab + bn, sps, 23); bn += 23; memcpy(ab + bn, sc, 4); bn += 4; memcpy(ab + bn, pps, 6); bn += 6;
        const uint8_t *idr = h264_f0_avcc + 37; size_t idrn = sizeof h264_f0_avcc - 37;
        const uint8_t *pss[3] = {avcc, ab, h264_f0_avcc}; size_t psn[3] = {an, bn, 37}; const char *psname[3] = {"avcC", "起始码", "长度前缀"};
        for (int v = 0; v < 3; v++) {
            rig r; rig_up_ps(&r, &H264, 64, 64, 5, pss[v], psn[v]);
            uint64_t id;
            CHECK(((f_sub)E(H264.sub))(&id, r.obj, idr, idrn, 0, 0) == 0);
            CHECK(((f_sub)E(H264.sub))(&id, r.obj, h264_f1_avcc, sizeof h264_f1_avcc, 33333000, 0) == 0);
            sync_h a, b; take(&r, &H264, &spev, &a); take(&r, &H264, &spev, &b);
            uint8_t p[4];
            for (uint32_t i = 0; i < 2; i++) { px(&r, i, p); printf("H.264 参数集在初始化里（%s）第 %u 帧像素 (%u,%u,%u,%u)\n", psname[v], i, p[0], p[1], p[2], p[3]);
                CHECK(p[0] >= 251 && p[1] <= 3 && p[2] <= 3 && p[3] == 255); }
            rig_down(&r, &H264);
        }
        // 另五个变体：只换初始化，其余同 rig_up_ps（池、登记、开始）
        typedef Result (*f_tm11)(void *, void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, const void *, uint64_t);
        typedef Result (*f_rm9)(void *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint64_t);
        typedef Result (*f_rm10)(void *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint64_t);
        typedef Result (*f_mm10)(void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint64_t);
        static const char *const vn[5] = {
            "_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatEPKvm",
            "_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeEPKvm",
            "_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatEPKvm",
            "_ZN2nn5codec35InitializeH264DecoderByRemoteMemoryEPNS0_15H264DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeEPKvm",
            "_ZN2nn5codec21InitializeH264DecoderEPNS0_15H264DecoderTypeEmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatEPKvm" };
        for (int v = 0; v < 5; v++) {
            rig r; memset(&r, 0, sizeof r);
            uint32_t pref[16] = {0, 5, 63 | 63 << 16}; uint64_t align = 0;
            CHECK(((f_psize)E(POOL_SIZE))(&r.size, &align, pref, 1) == 0);
            for (int i = 0; i < 2; i++) { CHECK(!posix_memalign((void **)&r.mem[i], (size_t)align, (size_t)r.size)); CHECK(((f_pinit)E(POOL_INIT))(r.pool[i], r.mem[i], r.size, pref, 1) == 0); }
            void *fn = s2a_codec_entry(vn[v]); CHECK(fn != NULL);
            Result rr = v == 0 ? ((f_tm11)fn)(r.obj, NULL, 0, 0, 64, 64, 0, 0, 2, avcc, an)
                      : v == 1 ? ((f_init_tm)fn)(r.obj, NULL, 0, 0, 64, 64, 0, 0, 2, 0, avcc, an)
                      : v == 2 ? ((f_rm9)fn)(r.obj, 0, 64, 64, 0, 0, 2, avcc, an)
                      : v == 3 ? ((f_rm10)fn)(r.obj, 0, 64, 64, 0, 0, 2, 0, avcc, an)
                      : ((f_mm10)fn)(r.obj, 0, 0, 64, 64, 0, 0, 2, avcc, an);
            CHECK(rr == 0);
            for (uint32_t i = 0; i < 2; i++) CHECK(((f_reg)E(H264.reg))(r.obj, i, r.pool[i], 0) == 0);
            CHECK(((f_t)E(H264.start))(r.obj) == 0);
            uint64_t id; CHECK(((f_sub)E(H264.sub))(&id, r.obj, idr, idrn, 0, 0) == 0);
            sync_h a; uint32_t di = take(&r, &H264, &spev, &a); uint8_t p[4]; px(&r, di, p);
            printf("H.264 初始化变体 %d（参数集 avcC）像素 (%u,%u,%u,%u)\n", v, p[0], p[1], p[2], p[3]);
            CHECK(p[0] >= 251 && p[1] <= 3 && p[2] <= 3 && p[3] == 255);
            rig_down(&r, &H264);
        }
    }

    // ---------- H.264 逐帧对拍（android/codecs/tests/vectors，常量照抄夹具 json，见 t_nvn2_codec_avc.inc）----------
    //   cavlc：320x240、8 帧、每帧 3 片、CAVLC、只有 I / P；b-1080-crop：编码 1920x1088、SPS 裁成 1080、带 B 帧、CABAC（裁剪由宿主取图时做）。
    //   每个访问单元走整条接管路径出 NV12（布局码 1），ReadDecoderOutputImageNv12 读回、色度拆成 U / V，逐平面 SHA-256 对 FFmpeg 参考（期望值来自另一个解码器，不跑被测实现）；
    //   帧属性宽高 = 显示尺寸（json display_width / display_height）。
    //   显示次序：每包按显示时间戳提交（显示序号 × 33.333 ms，同容器给的 PTS），最后一包带流结束；出图必须按显示次序——第 k 帧 = 显示序号 k 的那一帧
    //   （json 的 presentation_index，FFmpeg 给的），帧属性时间戳 = k × 33.333 ms，之后再出一帧带结束标记。b-1080-crop 解码次序的显示序号是 0 4 2 1 3 8 6 5 7 11 9 10，
    //   按解码次序出图就红
    {
        typedef Result (*f_nv12)(const void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, uint64_t, uint64_t, void *, uint64_t, uint64_t);
        for (size_t si = 0; si < sizeof avc_refs / sizeof avc_refs[0]; si++) {
            const avc_ref *R = &avc_refs[si];
            FILE *fp = fopen(R->file, "rb"); CHECK(fp != NULL);
            CHECK(!fseek(fp, 0, SEEK_END)); long fl = ftell(fp); CHECK(fl > 0 && !fseek(fp, 0, SEEK_SET));
            uint8_t *data = malloc((size_t)fl); CHECK(data && fread(data, 1, (size_t)fl, fp) == (size_t)fl); fclose(fp);
            char hex[65]; sha256_hex(data, (size_t)fl, hex); CHECK(!strcmp(hex, R->sha));
            rig r; rig_up_kind(&r, &H264, R->dw, R->dh, 1);
            size_t ys = (size_t)R->dw * R->dh, cs = ys / 4; uint8_t *y = malloc(ys), *uv = malloc(cs * 2), *u = malloc(cs), *v = malloc(cs);
            CHECK(y && uv && u && v);
            int same = 0, cnt = 0;
            for (int i = 0; i < R->n; i++) { uint64_t id; CHECK(((f_sub)E(H264.sub))(&id, r.obj, data + R->f[i].off, R->f[i].len, (int64_t)R->f[i].pi * 33333000, i == R->n - 1) == 0); }
            for (int k = 0; k <= R->n; k++) {
                sync_h h; uint32_t bi = take(&r, &H264, &spev, &h);
                uint16_t w, hh, w2, h2; int64_t pts; uint8_t eos;
                CHECK(((f_props)E(H264.props))(&w, &hh, &w2, &h2, &pts, &eos, r.obj, bi) == 0 && w == R->dw && hh == R->dh);
                if (k == R->n) { CHECK(eos); ((f_rel)E(H264.rel))(r.obj, bi, 0, 0); break; }   // 结束标记那一帧
                CHECK(!eos); cnt++;
                const avc_ref_frame *F = NULL; for (int i = 0; i < R->n; i++) if (R->f[i].pi == (uint32_t)k) F = &R->f[i];
                CHECK(F != NULL);
                CHECK(((f_nv12)E(READ_NV12))(r.pool[bi], 0, 0, 0, R->dw, R->dh, y, R->dw, ys, uv, R->dw, cs * 2) == 0);
                for (size_t j = 0; j < cs; j++) { u[j] = uv[2 * j]; v[j] = uv[2 * j + 1]; }
                const uint8_t *pl[3] = { y, u, v }; size_t pn[3] = { ys, cs, cs }; int ok = pts == (int64_t)k * 33333000;
                if (!ok) printf("H.264 对拍 %s 显示第 %d 帧：时间戳 %lld ≠ %lld\n", R->file, k, (long long)pts, (long long)k * 33333000);
                for (int pi = 0; pi < 3; pi++) { sha256_hex(pl[pi], pn[pi], hex); if (strcmp(hex, F->sha[pi])) { ok = 0; printf("H.264 对拍 %s 显示第 %d 帧平面 %d：%s ≠ 参考 %s\n", R->file, k, pi, hex, F->sha[pi]); } }
                same += ok;
                ((f_rel)E(H264.rel))(r.obj, bi, 0, 0);
            }
            printf("H.264 对拍 %s：按显示次序 %d / %d 帧三平面与时间戳与 FFmpeg 参考相同（出图 %d 帧 + 结束标记；编码 %ux%u、显示 %ux%u）\n", R->file, same, R->n, cnt, R->w, R->h, R->dw, R->dh);
            CHECK(same == R->n && cnt == R->n);
            free(y); free(uv); free(u); free(v); free(data); rig_down(&r, &H264);
        }
    }

    // ---------- dav1d 垫片：逐帧 MD5 对 ffmpeg（libdav1d）参考（没链 dav1d——本机有 AV1 硬解、S2A_DAV1D 探测不链——时这段跳过）----------
    if (!s2a_av1_open) printf("dav1d：宿主没链 dav1d 垫片（本机走 AV1 硬解路线），软解 MD5 小节跳过\n");
    else {
        static const char *const want8[6] = { "7c445a3a2221f0a538414ba5fd2f2c41", "c259b2a6a3fe2b087a65f5056fe8f933", "446a8cdca368be75186776b8d24a3382",
                                              "6952b325b88908a2c5791874e0b5bd6f", "89ed6182b091a0c67511110af40fea1f", "88025e2b2d8ababb79a6c030aa34ec3c" };
        static const char *const want10 = "d3f13f6f8df70f77a54df0f91ef79a41";
        void *h = s2a_av1_open(2); CHECK(h);
        int same = 0; char md[33];
        for (int i = 0; i < 6; i++) {
            uint8_t *pl[3]; int32_t st[3], info[6];
            CHECK(s2a_av1_decode(h, ts_av1[i], (uint32_t)ts_av1_n[i], pl, st, info) == 0 && info[0] == 96 && info[1] == 64 && info[2] == 8 && info[3] == 1);
            md5_420(pl, st, 96, 64, 1, md); same += !strcmp(md, want8[i]);
        }
        s2a_av1_close(h);
        printf("dav1d 8 位：6 帧里 MD5 对上 %d 帧\n", same); CHECK(same == 6);
        h = s2a_av1_open(1); CHECK(h); same = 0;
        for (int i = 0; i < 2; i++) {
            uint8_t *pl[3]; int32_t st[3], info[6];
            CHECK(s2a_av1_decode(h, red10_av1[i], (uint32_t)red10_av1_n[i], pl, st, info) == 0 && info[0] == 64 && info[2] == 10);
            md5_420(pl, st, 64, 64, 2, md); same += !strcmp(md, want10);
        }
        s2a_av1_close(h);
        printf("dav1d 10 位：2 帧里 MD5 对上 %d 帧\n", same); CHECK(same == 2);
        uint8_t junk[16] = {0x32, 0x0e, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}; uint8_t *pl[3]; int32_t st[3], info[6];
        h = s2a_av1_open(1); CHECK(s2a_av1_decode(h, junk, sizeof junk, pl, st, info) != 0); s2a_av1_close(h);

        // 帧并行（最大帧延迟按线程数 / 指定 4）：同样 6 帧、同样 MD5、按次序出来，时间戳跟着帧；出帧比送包晚的在 flush 里取完
        for (int k = 0; k < 2 && s2a_av1_open_mt; k++) {
            void *m = s2a_av1_open_mt(k ? 8 : 6, k ? 4 : 0); CHECK(m);
            av1_mt_rec rec = { 0 }; int ok = 1;
            for (int i = 0; i < 6; i++) ok &= s2a_av1_send(m, ts_av1[i], (uint32_t)ts_av1_n[i], 1000 * (i + 1), av1_mt_take, &rec) == 0;
            int before = rec.n;
            ok &= s2a_av1_flush(m, av1_mt_take, &rec) == 0;
            s2a_av1_close(m);
            same = 0; for (int i = 0; i < 6 && i < rec.n; i++) same += !strcmp(rec.md[i], want8[i]) && rec.ts[i] == 1000 * (i + 1);
            printf("dav1d 帧并行（%s）：送完 6 包时出了 %d 帧、flush 后共 %d 帧，MD5 与时间戳都对上 %d 帧\n", k ? "延迟 4、8 线程" : "延迟自动、6 线程", before, rec.n, same);
            CHECK(ok && rec.n == 6 && same == 6);
        }
        // 换代（游戏 Flush / 跳转）：帧并行（延迟 4、8 线程）先送 3 包，再清（s2a_av1_reset），再从头送 6 包（时间戳换成 100000 起）。
        //   期望：清之后只出新送的 6 帧，MD5 同 want8、时间戳都是新的，没有一帧带着清之前的时间戳（不清时 dav1d 里压着的旧帧会先出来）
        if (s2a_av1_open_mt && s2a_av1_reset) {
            void *m = s2a_av1_open_mt(8, 4); CHECK(m);
            av1_mt_rec old = { 0 }, rec = { 0 }; int ok = 1;
            for (int i = 0; i < 3; i++) ok &= s2a_av1_send(m, ts_av1[i], (uint32_t)ts_av1_n[i], 1000 * (i + 1), av1_mt_take, &old) == 0;
            s2a_av1_reset(m);
            for (int i = 0; i < 6; i++) ok &= s2a_av1_send(m, ts_av1[i], (uint32_t)ts_av1_n[i], 100000 * (i + 1), av1_mt_take, &rec) == 0;
            ok &= s2a_av1_flush(m, av1_mt_take, &rec) == 0;
            s2a_av1_close(m);
            int stale = 0; same = 0;
            for (int i = 0; i < 6 && i < rec.n; i++) { stale += rec.ts[i] < 100000; same += !strcmp(rec.md[i], want8[i]) && rec.ts[i] == 100000 * (i + 1); }
            printf("dav1d 帧并行换代：清之前交出 %d 帧，清之后出 %d 帧、带旧时间戳 %d 帧、MD5 与新时间戳对上 %d 帧\n", old.n, rec.n, stale, same);
            CHECK(ok && rec.n == 6 && stale == 0 && same == 6);
        }
        // 「显示已有帧」小包：帧并行与一帧接一帧逐帧 MD5 相同、一帧不少（旧送包逻辑帧并行时这条流少 2 帧）
        if (s2a_av1_open_mt) {
            static char ref[SE_AV1_COUNT][33];
            void *h1 = s2a_av1_open(2); int n1 = 0; const uint8_t *q = se_av1_data;
            for (int i = 0; i < SE_AV1_COUNT; q += se_av1_n[i++]) { uint8_t *pl[3]; int32_t st[3], info[6];
                if (s2a_av1_decode(h1, q, se_av1_n[i], pl, st, info) == 0 && n1 < SE_AV1_COUNT) md5_420(pl, st, 64, 64, 1, ref[n1++]); }
            s2a_av1_close(h1);
            void *m = s2a_av1_open_mt(6, 0); av1_se_rec rec = { ref, 0, 0 }; int err = 0; q = se_av1_data;
            for (int i = 0; i < SE_AV1_COUNT; q += se_av1_n[i++]) err += s2a_av1_send(m, q, se_av1_n[i], i, av1_se_take, &rec) != 0;
            err += s2a_av1_flush(m, av1_se_take, &rec) != 0;
            s2a_av1_close(m);
            printf("dav1d 帧并行「显示已有帧」小包：%d 包，一帧接一帧出 %d 帧，帧并行出 %d 帧、MD5 对上 %d 帧、送包失败 %d\n", SE_AV1_COUNT, n1, rec.n, rec.same, err);
            CHECK(n1 == SE_AV1_COUNT && rec.n == SE_AV1_COUNT && rec.same == SE_AV1_COUNT && err == 0);
        }
    }

    // ---------- AV1 强制软解（S2A_AV1_SOFT=1）走整条接管路径：8 位、10 位红（没链 dav1d 时两段跳过：强制软解没兜底、垫片也没有）----------
    if (s2a_av1_open) {
        setenv("S2A_AV1_SOFT", "1", 1);
        {
            const uint8_t *const *fr[2] = { (const uint8_t *const[]){ red_av1_0, red_av1_1 }, red10_av1 };
            const size_t n8[2] = { sizeof red_av1_0, sizeof red_av1_1 };
            for (int pass = 0; pass < 2; pass++) {
                rig r; rig_up(&r, &AV1, 64, 64); uint64_t id;
                for (int i = 0; i < 2; i++) CHECK(((f_sub)E(AV1.sub))(&id, r.obj, fr[pass][i], pass ? red10_av1_n[i] : n8[i], (int64_t)i * 33333000, 0) == 0);
                sync_h a, b; take(&r, &AV1, &spev, &a); take(&r, &AV1, &spev, &b);
                uint8_t p[4];
                for (uint32_t k = 0; k < 2; k++) { px(&r, k, p); printf("AV1 软解 %d 位 第 %u 帧像素 (%u,%u,%u,%u)\n", pass ? 10 : 8, k, p[0], p[1], p[2], p[3]); CHECK(p[0] >= 251 && p[1] <= 3 && p[2] <= 3 && p[3] == 255); }
                rig_down(&r, &AV1);
            }
        }
        // 整条路径写出的 RGBA 逐像素对「同一帧的 YUV（经垫片另解一份）+ BT.601 视频范围公式（双精度）」，±1：核 NEON 与逐像素两段转换
        {
            void *h = s2a_av1_open(1); uint8_t *pl[3]; int32_t st[3], info[6];
            CHECK(s2a_av1_decode(h, ts_av1[0], (uint32_t)ts_av1_n[0], pl, st, info) == 0);
            rig r; rig_up(&r, &AV1, 96, 64); uint64_t id; sync_h a;
            CHECK(((f_sub)E(AV1.sub))(&id, r.obj, ts_av1[0], ts_av1_n[0], 0, 0) == 0);
            uint32_t idx = take(&r, &AV1, &spev, &a);
            static uint8_t got[96 * 64 * 4];
            CHECK(((f_rgba)E(READ_RGBA))(r.pool[idx], 0, 0, 0, 96, 64, got, 96 * 4, sizeof got) == 0);
            int bad = 0, maxd = 0;
            for (int y = 0; y < 64; y++) for (int x = 0; x < 96; x++) {
                double Y = (pl[0][y * st[0] + x] - 16) * 255.0 / 219.0, U = (pl[1][(y / 2) * st[1] + x / 2] - 128) * 255.0 / 224.0, V = (pl[2][(y / 2) * st[1] + x / 2] - 128) * 255.0 / 224.0;
                double want[3] = { Y + 1.402 * V, Y - 0.3441 * U - 0.7141 * V, Y + 1.772 * U };
                for (int c = 0; c < 3; c++) { int w = (int)(want[c] < 0 ? 0 : want[c] > 255 ? 255 : want[c] + 0.5), d = abs(w - got[(y * 96 + x) * 4 + c]); if (d > maxd) maxd = d; bad += d > 1; }
                bad += got[(y * 96 + x) * 4 + 3] != 255;
            }
            printf("AV1 软解整条路径 96x64：逐像素对公式最大差 %d、超 ±1 的 %d 个分量\n", maxd, bad); CHECK(bad == 0);
            s2a_av1_close(h); rig_down(&r, &AV1);
        }
        // 追帧：6 帧片源时间相隔 1 ms（送完就全都到时），最后一包带流结束。关追帧：6 帧照交；开追帧：游戏取得慢时丢过时的帧，
        //   交出的时间戳照样递增、最后一帧（下一格是结束标记）不丢、结束标记照样到——游戏靠它知道片子放完
        //   出图节奏（nvn_vpace）按解出来的帧计，追帧丢掉的帧也报：开 / 关两档报的帧数相同（只报交出的帧时，隔帧丢会让 60 帧片源看着像 30 帧、被封顶）
        unsigned reported[2] = {0, 0};
        for (int on = 0; on < 2; on++) {
            setenv("S2A_VIDEO_CATCHUP", on ? "1" : "0", 1);
            rig r; rig_up(&r, &AV1, 96, 64); uint64_t id; const unsigned vf0 = atomic_load(&g_vframes);
            for (int i = 0; i < 6; i++) CHECK(((f_sub)E(AV1.sub))(&id, r.obj, ts_av1[i], ts_av1_n[i], (int64_t)i * 1000000, i == 5) == 0);
            usleep(300000);   // 解码线程把 6 帧都解进先解队列；出帧线程先填满两格缓冲
            int frames = 0, mono = 1, eos_seen = 0; int64_t last = -1;
            for (int k = 0; k < 10 && !eos_seen; k++) {
                sync_h h; uint32_t idx = take(&r, &AV1, &spev, &h);
                uint16_t w, hh, w2, h2; int64_t pts; uint8_t eos;
                CHECK(((f_props)E(AV1.props))(&w, &hh, &w2, &h2, &pts, &eos, r.obj, idx) == 0);
                if (eos) eos_seen = 1; else { frames++; mono &= pts > last; last = pts; }
                ((f_rel)E(AV1.rel))(r.obj, idx, 0, 0);
                usleep(20000);   // 游戏取得慢：每格之间 20 ms，后面的帧早已到时
            }
            printf("AV1 追帧%s：交出 %d 帧（片源 6 帧），时间戳递增 %d，最后一帧片源 %.0f ms，结束标记 %d\n", on ? "开" : "关", frames, mono, last / 1e6, eos_seen);
            CHECK(eos_seen && mono && last == 5000000 && (on ? frames < 6 && frames >= 2 : frames == 6));
            rig_down(&r, &AV1);
            reported[on] = atomic_load(&g_vframes) - vf0;
        }
        printf("AV1 追帧报给出图节奏的帧数：关 %u、开 %u（期望相同：丢掉的帧也报）\n", reported[0], reported[1]);
        CHECK(reported[0] == reported[1] && reported[0] >= 5);
        setenv("S2A_VIDEO_CATCHUP", "0", 1);
        unsetenv("S2A_AV1_SOFT");
    } else printf("AV1 强制软解 / 整条路径：宿主没链 dav1d 垫片（本机走 AV1 硬解路线），两段跳过\n");

#ifndef S2A_CV_NO_VT   // 安卓档：没有 VideoToolbox
    // ---------- AV1（VideoToolbox 硬件解码；没有 AV1 硬件解码的机器上这段跳过并说明）----------
    if (VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)) {
        rig r; rig_up(&r, &AV1, 64, 64);
        uint64_t id;
        CHECK(((f_sub)E(AV1.sub))(&id, r.obj, red_av1_0, sizeof red_av1_0, 0, 0) == 0);
        // 诊断 #4ddff2：只有时间分隔（0x12 0x00）+ 无长度填充 OBU 头（类型 15 = 0x78）的 3 字节包没有帧数据：跳过、不报「解码失败」，后面的帧照常出。
        //   解码在后台按序做：日志收到取完第二帧为止
        static const uint8_t frameless[] = {0x12, 0x00, 0x78};
        char tmpl[] = "/tmp/t_nvn2_codec_av1_XXXXXX"; int lfd = mkstemp(tmpl), keep = g_s2a_logfd; CHECK(lfd >= 0); g_s2a_logfd = lfd;
        CHECK(((f_sub)E(AV1.sub))(&id, r.obj, frameless, sizeof frameless, 16666000, 0) == 0);
        CHECK(((f_sub)E(AV1.sub))(&id, r.obj, red_av1_1, sizeof red_av1_1, 33333000, 0) == 0);
        sync_h a, b; take(&r, &AV1, &spev, &a); take(&r, &AV1, &spev, &b);
        {   g_s2a_logfd = keep; char lg[8192] = {0}; lseek(lfd, 0, SEEK_SET); ssize_t ln = read(lfd, lg, sizeof lg - 1); close(lfd); unlink(tmpl);
            int skipped = ln > 0 && strstr(lg, "没有帧数据") != NULL, failed = ln > 0 && strstr(lg, "解码失败") != NULL;
            printf("AV1 无帧数据的 3 字节包：跳过 %d、报解码失败 %d（期望 1 / 0）\n", skipped, failed); CHECK(skipped && !failed); }
        uint8_t p[4];
        for (uint32_t k = 0; k < 2; k++) { px(&r, k, p); printf("AV1 第 %u 帧像素 (%u,%u,%u,%u)\n", k, p[0], p[1], p[2], p[3]); CHECK(p[0] >= 230 && p[1] <= 25 && p[2] <= 25 && p[3] == 255); }
        rig_down(&r, &AV1);
    } else printf("AV1：本机没有 AV1 硬件解码（VTIsHardwareDecodeSupported = 否），跳过这段\n");
#else
    printf("AV1 硬件解码：安卓档没有 VideoToolbox，跳过\n");
#endif

    // ---------- NVN2 原生图像 → 线性纹理（零拷贝在解码图像内存上）----------
    {
        _Alignas(16) uint8_t pool[0x20], b[0x100], ni[0x200], tx[0x80], *mem; uint64_t size, align;
        uint32_t pref[16] = {0, 5, (1280 - 1) | (720 - 1) << 16}, prefnv[16] = {0, 4, (64 - 1) | (64 - 1) << 16};
        CHECK(((f_psize)E(POOL_SIZE))(&size, &align, pref, 1) == 0);
        CHECK(!posix_memalign((void **)&mem, (size_t)align, (size_t)size));
        CHECK(((f_pinit)E(POOL_INIT))(pool, mem, size, pref, 1) == 0);
        uint32_t hd = ((f_phandle)E(POOL_HANDLE))(pool, 0);
        void (*setdev)(void *, void *) = E("_Z30nvnNativeImageBuilderSetDeviceP21NVNnativeImageBuilderP9NVNdevice");
        void (*setdef)(void *) = E("_Z32nvnNativeImageBuilderSetDefaultsP21NVNnativeImageBuilder");
        void (*seth)(void *, uint32_t) = E("_Z41nvnNativeImageBuilderSetNativeImageHandleP21NVNnativeImageBuilderN2nn2gs17NativeImageHandleE");
        void (*setf)(void *, int) = E("_Z30nvnNativeImageBuilderSetFormatP21NVNnativeImageBuilder9NVNformat");
        void *(*getdev)(const void *) = E("_Z30nvnNativeImageBuilderGetDevicePK21NVNnativeImageBuilder");
        int (*niinit)(void *, const void *) = E("_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder");
        int (*tinit)(void *, const void *) = E("_Z35nvnTextureInitializeFromNativeImageP10NVNtextureP14NVNnativeImage");
        void *dev = (void *)0x1234;
        setdev(b, dev); setdef(b); seth(b, hd); setf(b, 0x38);
        CHECK(getdev(b) == dev);
        CHECK(niinit(ni, b) == 1);
        int a0 = g_pool_adds, t0 = g_tex_inits;
        CHECK(tinit(tx, ni) == 1 && tinit(tx, ni) == 1);
        const tex_t *t = (const tex_t *)tx;
        // 行距 1280×4 = 5120（已是 256 的倍数）；线性、2D、存储就是解码图像的内存；同一个池只登记一次
        CHECK(t->d.flags == NVN_TEXTURE_FLAGS_LINEAR && t->d.target == NVN_TEXTURE_TARGET_2D && t->d.width == 1280 && t->d.height == 720 && t->d.stride == 5120 && t->d.format == 0x38);
        CHECK(t->mem == mem && t->pool && t->pool->mem == mem && t->off == 0 && t->serial);
        CHECK(g_pool_adds == a0 + 1 && g_tex_inits == t0 + 2);
        seth(b, 0xfff0); CHECK(niinit(ni, b) == 0);
        // NV12 图像不能按四字节格式建纹理
        _Alignas(16) uint8_t pool2[0x20], ni2[0x200]; uint8_t *mem2; uint64_t s2;
        CHECK(((f_psize)E(POOL_SIZE))(&s2, &align, prefnv, 1) == 0 && !posix_memalign((void **)&mem2, (size_t)align, (size_t)s2));
        CHECK(((f_pinit)E(POOL_INIT))(pool2, mem2, s2, prefnv, 1) == 0);
        seth(b, ((f_phandle)E(POOL_HANDLE))(pool2, 0)); CHECK(niinit(ni2, b) == 1 && tinit(tx, ni2) == 0);
        int d0 = g_pool_dels, dr0 = g_alias_drops;
        const void *nv0 = ((const tex_t *)tx)->pool;   // 建纹理时的 pool_t 地址
        ((f_pfini)E(POOL_FINI))(pool); CHECK(g_pool_dels == d0 + 1 && g_alias_drops == dr0 + 1 && g_alias_drop_last == nv0);
        ((f_pfini)E(POOL_FINI))(pool2); CHECK(g_pool_dels == d0 + 1);   // pool2 没建过 NVN 纹理，不登记、不调 alias_drop
        free(mem); free(mem2);
    }

    // ---------- 句柄复用：建池 → 建纹理 → 释放池 → 新池复用同句柄 → 纹理指向新内存 ----------
    // 复现花屏根因：释放池未清 g_alias，新池同 pool_t 地址命中旧 MTLTexture 条目
    {
        f_psize  psz  = (f_psize)E(POOL_SIZE);
        f_pinit  pini = (f_pinit)E(POOL_INIT);
        f_pfini  pfin = (f_pfini)E(POOL_FINI);
        f_phandle phd = (f_phandle)E(POOL_HANDLE);
        int (*niinit)(void *, const void *) = E("_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder");
        int (*tinit)(void *, const void *)  = E("_Z35nvnTextureInitializeFromNativeImageP10NVNtextureP14NVNnativeImage");
        void (*setdev)(void *, void *) = E("_Z30nvnNativeImageBuilderSetDeviceP21NVNnativeImageBuilderP9NVNdevice");
        void (*setdef)(void *)         = E("_Z32nvnNativeImageBuilderSetDefaultsP21NVNnativeImageBuilder");
        void (*seth)(void *, uint32_t) = E("_Z41nvnNativeImageBuilderSetNativeImageHandleP21NVNnativeImageBuilderN2nn2gs17NativeImageHandleE");
        void (*setf)(void *, int)      = E("_Z30nvnNativeImageBuilderSetFormatP21NVNnativeImageBuilder9NVNformat");
        uint32_t pref[16] = {0, 5, (64 - 1) | (64 - 1) << 16};
        uint64_t sz = 0, al = 0;
        CHECK(psz(&sz, &al, pref, 1) == 0);

        // 第一个池：建池 → 原生图像 → 建纹理 → 记下内存地址
        _Alignas(16) uint8_t poolA[0x20], bA[0x100], niA[0x200], txA[0x80]; uint8_t *memA;
        CHECK(!posix_memalign((void **)&memA, (size_t)al, (size_t)sz));
        CHECK(pini(poolA, memA, sz, pref, 1) == 0);
        setdev(bA, (void *)0x1); setdef(bA); seth(bA, phd(poolA, 0)); setf(bA, 0x38);
        CHECK(niinit(niA, bA) == 1 && tinit(txA, niA) == 1);
        const tex_t *tA = (const tex_t *)txA;
        const void *pool_t_a = tA->pool;   // pool_t 地址（g_cvp 槽内嵌）

        // 释放第一个池：alias_drop_pool 必须被调用，pool_t 地址相同
        int dr1 = g_alias_drops;
        pfin(poolA);
        CHECK(g_alias_drops == dr1 + 1 && g_alias_drop_last == pool_t_a);

        // 第二个池：分配不同内存，建同尺寸池；g_cvp 槽被复用 → pool_t 地址与 pool_t_a 相同
        _Alignas(16) uint8_t poolB[0x20], bB[0x100], niB[0x200], txB[0x80]; uint8_t *memB;
        CHECK(!posix_memalign((void **)&memB, (size_t)al, (size_t)sz));
        CHECK(memB != memA);   // 两块不同内存
        CHECK(pini(poolB, memB, sz, pref, 1) == 0);
        setdev(bB, (void *)0x1); setdef(bB); seth(bB, phd(poolB, 0)); setf(bB, 0x38);
        CHECK(niinit(niB, bB) == 1 && tinit(txB, niB) == 1);
        const tex_t *tB = (const tex_t *)txB;

        // 核心断言：新纹理的内存指针必须是新池的内存，不能是旧池的
        // 期望：tB->mem == memB；旧代码（漏 alias_drop_pool）下 g_alias 命中旧条目，tB->mem 仍为 memA → 花屏
        CHECK(tB->mem == memB && tB->mem != memA);
        CHECK(tB->pool && tB->pool->mem == memB);   // pool_t 的 mem 字段也已更新

        pfin(poolB); free(memA); free(memB);
    }

    {   // #116 GameChat 摄像头视频存储（nvn2_chat_video_*，nvn2.c chat_entry 经登记取）。期望按 Splatoon Raiders sdk 反汇编的语义手写：
        //   Calculate(宽, 高, 张数) 范围 宽 32–1920 / 高 32–1080 / 1–4 张，超了回 0；大小按 4 KB 对齐、放得下 张数 × 宽 × 高 × 4 字节；
        //   Initialize 要缓冲与大小 4 KB 对齐，建成后 Get(i) 给出各不相同、非 0 的宿主句柄，越界序号回 0；这些句柄能建原生图像（nvnNativeImageInitialize 认）；
        //   Finalize 后句柄失效（nvnNativeImageInitialize 不认）；登记把这四个实现交给了 nvn2.c（马车世界原先拿到 0 → 中止）
        uint64_t nvn2_chat_video_size(int, int, int); uint32_t nvn2_chat_video_init(void *, int, int, int, void *, uint64_t);
        void nvn2_chat_video_fini(void *); uint32_t nvn2_chat_video_handle(const void *, int);
        CHECK(nvn2_chat_video_size(384, 216, 0) == 0 && nvn2_chat_video_size(16, 216, 4) == 0 && nvn2_chat_video_size(384, 2000, 4) == 0 && nvn2_chat_video_size(384, 216, 5) == 0);
        uint64_t sz = nvn2_chat_video_size(384, 216, 4);
        CHECK(sz && !(sz & 0xfff) && sz >= 4ull * 384 * 216 * 4);
        uint8_t *buf = NULL; CHECK(!posix_memalign((void **)&buf, 0x1000, (size_t)sz)); memset(buf, 0, (size_t)sz);
        _Alignas(16) uint8_t type[224], bad[224];
        CHECK(nvn2_chat_video_init(bad, 384, 216, 4, buf + 0x10, sz) != 0);   // 缓冲没 4 KB 对齐：失败
        CHECK(nvn2_chat_video_init(type, 384, 216, 4, buf, sz) == 0);
        uint32_t h[4]; for (int i = 0; i < 4; i++) h[i] = nvn2_chat_video_handle(type, i);
        CHECK(h[0] && h[1] && h[2] && h[3] && h[0] != h[1] && h[1] != h[2] && h[2] != h[3] && h[0] != h[3]);
        CHECK(nvn2_chat_video_handle(type, 4) == 0 && nvn2_chat_video_handle(type, -1) == 0);
        void (*setdef)(void *) = E("_Z32nvnNativeImageBuilderSetDefaultsP21NVNnativeImageBuilder");
        void (*seth)(void *, uint32_t) = E("_Z41nvnNativeImageBuilderSetNativeImageHandleP21NVNnativeImageBuilderN2nn2gs17NativeImageHandleE");
        int (*niinit)(void *, const void *) = E("_Z24nvnNativeImageInitializeP14NVNnativeImagePK21NVNnativeImageBuilder");
        _Alignas(16) uint8_t b[0x100], ni[0x200];
        memset(b, 0, sizeof b); setdef(b); seth(b, h[3]); CHECK(niinit(ni, b) == 1);   // 宿主发的句柄：原生图像建得出（马车世界原先拿 0，这里中止）
        nvn2_chat_video_fini(type);
        seth(b, h[0]); CHECK(niinit(ni, b) == 0);   // 放掉后句柄失效
        free(buf);
    }
    ((f_spv)E(SP_DESTROY))(&spev);
    // ---------- 11-14 进程内重启（D-VHSE）：同步点事件不能沿用上一局挂的读端句柄 ----------
    //   期望：换局（会话代号 +1）后再建同步点事件，挂到游戏 SystemEventType 上的是新事件的新句柄；上一局那个事件宿主那份引用放掉（refs −1）。
    //   反证：去掉 sp_create 里的 sp_slots_for_session_locked，换局后拿到的还是上一局的句柄，本项红
    {
        uint32_t a = 0; uint8_t ho[0x40];
        CHECK(((f_spc)E(SP_CREATE))(&a) == 0); ((f_sph)E(SP_HOLDER))(ho, &a);
        uint32_t h1 = ((fake_sev *)g_sp_sev)->handle; int e1 = (int)h1 - 0x100, r1 = g_ev[e1].refs;
        ((f_spv)E(SP_DESTROY))(&a);
        atomic_fetch_add(&g_gen, 1);
        uint32_t b2 = 0; CHECK(((f_spc)E(SP_CREATE))(&b2) == 0); ((f_sph)E(SP_HOLDER))(ho, &b2);
        uint32_t h2 = ((fake_sev *)g_sp_sev)->handle;
        if (h2 == h1 || g_ev[e1].refs != r1 - 1) fprintf(stderr, "换局后同步点事件：句柄 %#x → %#x，上一局事件引用 %d → %d\n", h1, h2, r1, g_ev[e1].refs);
        CHECK(h2 != h1 && g_ev[e1].refs == r1 - 1);
        ((f_spv)E(SP_DESTROY))(&b2);
    }
    printf("✓ t_nvn2_codec：%u 项检查全过\n", checks);
    return 0;
}
