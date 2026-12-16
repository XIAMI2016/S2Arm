// #2382：虚拟（稀疏）池上 GPU 画、换一个描述采样，要读到画的内容。公开 NVN 接口 → 宿主 → 真实 Metal 读回，期望按 NVN 语义手写，不由被测实现推出。
//   Switch 上两张描述（同池同偏移同格式，只差用途位）指同一段内存：GPU 往其中一张画，另一张读到的就是画的。01007EF00011E000 足迹模式的路线：R8 渲染目标（COMPRESSIBLE）
//   画路线，界面用无用途位的另一张描述采样。宿主把稀疏池里无用途位的采样贴图当「CPU 写的」从页里读，页里没有 GPU 画的 → 读到 0，路线没了。
//   ⓪ 对照：物理池上同样两张描述，清写端成 191，读端读回 191（原先就对）
//   ① 虚拟池块 0 ← 物理块 3（每字节 0x35）：读端先读一次 = 0x35（页里的）；清写端成 191 后读端 = 191
//   ② 反例：虚拟块 0 改映射到物理块 7（每字节 0x75）：页换了，读端 = 0x75（新页的，不是先前画的 191）
//   ③ 改映射后再清写端成 64：读端 = 64
// 旧代码：① 后半读到 0x35、③ 读到 0x75，两项红；⓪ ② 绿
// 0.6.12 复测没修好（玩家 11-30）：游戏写端、读端都无用途位、各带自己的通道映射。下面写端 flags = 0（0.6.12 的代码：④ 两项、⑥ 后半读到页里旧值，红）
//   ④ 0 → 0：读端 = 0x35；清写端成 191 后读端 = 191；改映射到物理块 7 后读端 = 0x75；再清写端成 64，读端 = 64（不是先前画的 191）
//   ⑤ 画完 CPU 整块写 0x21：读端 = 0x21（页里更新的）
//   ⑥ 同一提交里 先读、再画、再读：第一次 = 页里的旧值，第二次 = 画的
//   ⑧ COMPRESSIBLE 写端画、CPU 写、再画、CPU 再写，中间没人读：读端 = CPU 最后写的（再画时不重新写保护就看不见第二次 CPU 写）
//   ⑦ 同一存储两个写端（COMPRESSIBLE 与无用途位）轮着画 10 / 20 / 30：读端每次 = 最后画的
#include "nvn_protos.h"
#include "nvn_obj.h"
#import <Foundation/Foundation.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

extern void *h_nvnBootstrapLoader(const char *name);
extern int mtl_last_commit_error(void);
int s2a_direct_fault(void *addr, int is_write, void *uctx);
static NVNdevice device;
static NVNqueue queue;
static NVNmemoryPool cmd_pool, phys, plain;
static NVNcommandBuffer commands;
static void *cmd_storage, *phys_storage, *plain_storage;
static unsigned cases, checks, fails;
static const char *phase = "初始化";
enum { BLOCK = 0x10000, PHYS_SIZE = 16 * BLOCK, CMD_SIZE = 4 << 20, COMMAND_SIZE = 1 << 20, READ_OFFSET = 2 << 20, W = 256, H = 128 };
#define REQUIRE(x) do { checks++; if (!(x)) { fprintf(stderr,"FAIL [%s] %s:%d: %s\n",phase,__FILE__,__LINE__,#x); exit(1); } } while (0)
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; printf("FAIL [%s] %s：",phase,#x); printf(__VA_ARGS__); putchar('\n'); } else { printf("PASS [%s] ",phase); printf(__VA_ARGS__); putchar('\n'); } } while (0)
static void *load(const char *name) { void *entry = h_nvnBootstrapLoader(name); REQUIRE(entry != NULL); return entry; }
#define API(name) ((NVNT_##name)load(#name))
typedef struct { NVNmemoryPool *phys; int64_t poff, voff; uint64_t size; int32_t storage_class, _pad; } map_req;   // NVNmappingRequest，0x28 字节
static uint8_t block_byte(int b) { return (uint8_t)(0x10 * b + 5); }   // 物理块 b 的每个字节
static void pool_init(NVNmemoryPool *p, void *storage, uint64_t size, int flags) {
    NVNmemoryPoolBuilder pb; API(nvnMemoryPoolBuilderSetDefaults)(&pb); API(nvnMemoryPoolBuilderSetDevice)(&pb,&device);
    API(nvnMemoryPoolBuilderSetStorage)(&pb,storage,size); API(nvnMemoryPoolBuilderSetFlags)(&pb,flags);
    REQUIRE(API(nvnMemoryPoolInitialize)(p,&pb));
}
static void on_sig(int s, siginfo_t *si, void *uc) { if (s2a_direct_fault(si->si_addr, 1, uc)) return; signal(s, SIG_DFL); }
static void setup(void) {
    struct sigaction sa = {0}; sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO; sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
    NVNdeviceBuilder db; API(nvnDeviceBuilderSetDefaults)(&db); REQUIRE(API(nvnDeviceInitialize)(&device,&db));
    NVNqueueBuilder qb; API(nvnQueueBuilderSetDefaults)(&qb); API(nvnQueueBuilderSetDevice)(&qb,&device); REQUIRE(API(nvnQueueInitialize)(&queue,&qb));
    REQUIRE(posix_memalign(&cmd_storage,65536,CMD_SIZE)==0); memset(cmd_storage,0,CMD_SIZE);
    pool_init(&cmd_pool,cmd_storage,CMD_SIZE,NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED|NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(posix_memalign(&phys_storage,65536,PHYS_SIZE)==0);
    for (int b=0; b<PHYS_SIZE/BLOCK; b++) memset((uint8_t *)phys_storage+(size_t)b*BLOCK,block_byte(b),BLOCK);
    pool_init(&phys,phys_storage,PHYS_SIZE,NVN_MEMORY_POOL_FLAGS_PHYSICAL|NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED|NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(posix_memalign(&plain_storage,65536,PHYS_SIZE)==0); memset(plain_storage,block_byte(2),PHYS_SIZE);
    pool_init(&plain,plain_storage,PHYS_SIZE,NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS|NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(API(nvnCommandBufferInitialize)(&commands,&device));
    static uint8_t control[16384]; API(nvnCommandBufferAddControlMemory)(&commands,control,sizeof control);
}
static void begin(void) { API(nvnCommandBufferAddCommandMemory)(&commands,&cmd_pool,0,COMMAND_SIZE); API(nvnCommandBufferBeginRecording)(&commands); }
static void submit(void) {
    NVNcommandHandle handle=API(nvnCommandBufferEndRecording)(&commands); REQUIRE(handle!=0);
    API(nvnQueueSubmitCommands)(&queue,1,&handle); API(nvnQueueFinish)(&queue); REQUIRE(mtl_last_commit_error()==0);
}
// R8 256x128：写端带 COMPRESSIBLE（渲染目标），读端无用途位；同池同偏移
static NVNtextureSwizzle g_sw[4]; static int g_sw_on;   // 下一张贴图的通道映射（g_sw_on 时）
static void tex_init(NVNtexture *t, NVNmemoryPool *p, int64_t off, int flags) {
    NVNtextureBuilder b; API(nvnTextureBuilderSetDefaults)(&b); API(nvnTextureBuilderSetDevice)(&b,&device); API(nvnTextureBuilderSetTarget)(&b,NVN_TEXTURE_TARGET_2D);
    API(nvnTextureBuilderSetSize2D)(&b,W,H); API(nvnTextureBuilderSetLevels)(&b,1); API(nvnTextureBuilderSetFormat)(&b,NVN_FORMAT_R8); API(nvnTextureBuilderSetFlags)(&b,flags);
    if (g_sw_on) API(nvnTextureBuilderSetSwizzle)(&b,g_sw[0],g_sw[1],g_sw[2],g_sw[3]);
    REQUIRE(API(nvnTextureBuilderGetStorageSize)(&b)<=BLOCK);
    API(nvnTextureBuilderSetStorage)(&b,p,(ptrdiff_t)off); REQUIRE(API(nvnTextureInitialize)(t,&b));
}
static void clear(NVNtexture *t, uint8_t v) {   // GPU 写：整张清成 v（R8 单位化：v / 255 回到 v）
    begin(); const NVNtexture *ts[1] = {t}; API(nvnCommandBufferSetRenderTargets)(&commands,1,ts,NULL,NULL,NULL);
    API(nvnCommandBufferSetScissor)(&commands,0,0,W,H); float c[4] = {v / 255.0f, 0, 0, 1}; API(nvnCommandBufferClearColor)(&commands,0,c,15); submit();
}
// GPU 把整张拷到命令池 READ_OFFSET，数等于 want 的纹素
static int count(NVNtexture *t, uint8_t want, int *first) {
    memset((uint8_t *)cmd_storage+READ_OFFSET,0xA5,W*H);
    NVNcopyRegion whole={0,0,0,W,H,1}; NVNbufferAddress dst=API(nvnMemoryPoolGetBufferAddress)(&cmd_pool)+READ_OFFSET;
    begin(); API(nvnCommandBufferCopyTextureToBuffer)(&commands,t,NULL,&whole,dst,0); submit();
    const uint8_t *p=(const uint8_t *)cmd_storage+READ_OFFSET; int n=0; for (int i=0; i<W*H; i++) n += p[i]==want;
    *first = p[0]; return n;
}
static void expect(NVNtexture *t, uint8_t want, const char *what) {
    int f, n = count(t,want,&f);
    CHECK(n==W*H,"%s：等于 %u 的纹素 %d / %d（第一个纹素 %d）",what,want,n,W*H,f);
}
static void physical_control(void) {
    phase="⓪ 对照：物理池"; NVNtexture wr, rd; tex_init(&wr,&plain,0,NVN_TEXTURE_FLAGS_COMPRESSIBLE); tex_init(&rd,&plain,0,0);
    clear(&wr,191); expect(&wr,191,"写端"); expect(&rd,191,"读端读到写端画的 191");
    API(nvnTextureFinalize)(&rd); API(nvnTextureFinalize)(&wr); cases++;
}
static void virtual_pool(void) {
    NVNmemoryPool v; memset(&v,0,sizeof v); pool_init(&v,NULL,4*BLOCK,NVN_MEMORY_POOL_FLAGS_VIRTUAL|NVN_MEMORY_POOL_FLAGS_GPU_CACHED|NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS);
    map_req r={&phys,3*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v,1,(const NVNmappingRequest *)&r));
    NVNtexture wr, rd; tex_init(&wr,&v,0,NVN_TEXTURE_FLAGS_COMPRESSIBLE); tex_init(&rd,&v,0,0);
    phase="① 虚拟池：先读、GPU 画后再读";
    expect(&rd,block_byte(3),"画之前读端 = 物理块 3 的字节");
    clear(&wr,191); expect(&wr,191,"写端");
    expect(&rd,191,"GPU 画后读端读到 191"); cases++;
    phase="② 反例：改映射到物理块 7";
    map_req r7={&phys,7*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v,1,(const NVNmappingRequest *)&r7));
    expect(&rd,block_byte(7),"改映射后读端 = 物理块 7 的字节（新页的，不是先前画的 191）"); cases++;
    phase="③ 改映射后再画";
    clear(&wr,64); expect(&rd,64,"读端读到新画的 64"); cases++;
    API(nvnTextureFinalize)(&rd); API(nvnTextureFinalize)(&wr); API(nvnMemoryPoolFinalize)(&v);
}
static void swz(int r, int g, int b, int a) { g_sw[0]=(NVNtextureSwizzle)r; g_sw[1]=(NVNtextureSwizzle)g; g_sw[2]=(NVNtextureSwizzle)b; g_sw[3]=(NVNtextureSwizzle)a; g_sw_on=1; }
static void pair(NVNmemoryPool *v, NVNtexture *wr, NVNtexture *rd, int block) {   // 写端 2001、读端 1112（NVN 通道号：0 = 零、1 = 一、2 = R），都无用途位
    memset(v,0,sizeof *v); pool_init(v,NULL,4*BLOCK,NVN_MEMORY_POOL_FLAGS_VIRTUAL|NVN_MEMORY_POOL_FLAGS_GPU_CACHED|NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS);
    map_req r={&phys,block*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(v,1,(const NVNmappingRequest *)&r));
    swz(2,0,0,1); tex_init(wr,v,0,0); swz(1,1,1,2); tex_init(rd,v,0,0); g_sw_on=0;
}
static void gone(NVNmemoryPool *v, NVNtexture *wr, NVNtexture *rd) { API(nvnTextureFinalize)(rd); API(nvnTextureFinalize)(wr); API(nvnMemoryPoolFinalize)(v); }
static void zero_flags(void) {
    NVNmemoryPool v; NVNtexture wr, rd;
    phase="④ 0→0"; pair(&v,&wr,&rd,3);
    expect(&rd,block_byte(3),"画之前读端 = 物理块 3 的字节");
    clear(&wr,191); expect(&wr,191,"写端"); expect(&rd,191,"GPU 画后读端");
    map_req r7={&phys,7*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v,1,(const NVNmappingRequest *)&r7));
    expect(&rd,block_byte(7),"改映射后读端 = 物理块 7 的字节");
    clear(&wr,64); expect(&rd,64,"再画后读端"); expect(&wr,64,"再画后写端"); cases++;
    phase="⑤ 画完 CPU 整块写";
    memset((uint8_t *)phys_storage+7*BLOCK,0x21,BLOCK); expect(&rd,0x21,"读端 = CPU 写的"); memset((uint8_t *)phys_storage+7*BLOCK,block_byte(7),BLOCK); cases++;
    gone(&v,&wr,&rd);
    phase="⑥ 同一提交先读、再画、再读"; pair(&v,&wr,&rd,4); NVNtexture other; tex_init(&other,&plain,0x20000,NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    uint8_t *o=(uint8_t *)cmd_storage+READ_OFFSET; memset(o,0xA5,2*W*H);
    NVNcopyRegion whole={0,0,0,W,H,1}; NVNbufferAddress dst=API(nvnMemoryPoolGetBufferAddress)(&cmd_pool)+READ_OFFSET;
    begin(); API(nvnCommandBufferCopyTextureToBuffer)(&commands,&rd,NULL,&whole,dst,0);
    API(nvnCommandBufferBarrier)(&commands,NVN_BARRIER_ORDER_PRIMITIVES_BIT|NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    const NVNtexture *ts[1]={&wr}; API(nvnCommandBufferSetRenderTargets)(&commands,1,ts,NULL,NULL,NULL); API(nvnCommandBufferSetScissor)(&commands,0,0,W,H);
    float c[4]={200/255.0f,0,0,1}; API(nvnCommandBufferClearColor)(&commands,0,c,15);
    API(nvnCommandBufferBarrier)(&commands,NVN_BARRIER_ORDER_FRAGMENTS_BIT|NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    const NVNtexture *os[1]={&other}; API(nvnCommandBufferSetRenderTargets)(&commands,1,os,NULL,NULL,NULL); API(nvnCommandBufferClearColor)(&commands,0,c,15);   // 换目标：上一个只清不画的通道到这里编码（同一提交里紧跟着拷的清除 main 上物理池也读旧值，另一处）
    API(nvnCommandBufferBarrier)(&commands,NVN_BARRIER_ORDER_FRAGMENTS_BIT|NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    API(nvnCommandBufferCopyTextureToBuffer)(&commands,&rd,NULL,&whole,dst+W*H,0); submit();
    int a=0,b=0; for (int i=0; i<W*H; i++) { a += o[i]==block_byte(4); b += o[W*H+i]==200; }
    CHECK(a==W*H,"画之前读到页里的 %u：%d / %d（第一个 %u）",block_byte(4),a,W*H,o[0]); CHECK(b==W*H,"画之后读到 200：%d / %d（第一个 %u）",b,W*H,o[W*H]); cases++;
    API(nvnTextureFinalize)(&other); gone(&v,&wr,&rd);
    phase="⑦ 两个写端轮着画"; pair(&v,&wr,&rd,5); NVNtexture cw; tex_init(&cw,&v,0,NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    clear(&cw,10); expect(&rd,10,"COMPRESSIBLE 写端画 10"); clear(&wr,20); expect(&rd,20,"无用途位写端画 20"); clear(&cw,30); expect(&rd,30,"COMPRESSIBLE 写端再画 30"); cases++;
    API(nvnTextureFinalize)(&cw); gone(&v,&wr,&rd);
    phase="⑧ 画、CPU 写、再画、CPU 再写，中间没人读"; pair(&v,&wr,&rd,6); tex_init(&cw,&v,0,NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    expect(&rd,block_byte(6),"画之前读端"); clear(&cw,10); expect(&rd,10,"画 10"); memset((uint8_t *)phys_storage+6*BLOCK,0x31,BLOCK); clear(&cw,20); memset((uint8_t *)phys_storage+6*BLOCK,0x41,BLOCK);
    expect(&rd,0x41,"读端 = CPU 最后写的"); memset((uint8_t *)phys_storage+6*BLOCK,block_byte(6),BLOCK); cases++;
    API(nvnTextureFinalize)(&cw); gone(&v,&wr,&rd);
}
// #2433：纹理覆盖的物理范围与相邻分配共用首尾宿主页。两个描述符仅通道映射不同。
static void partial_pages(void) {
    const int off = 12 * 1024;
    NVNmemoryPool v = {0};
    pool_init(&v, NULL, 4 * BLOCK, NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_GPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS);
    map_req map = {&phys, 9 * BLOCK, 0, BLOCK, 0, 0};
    REQUIRE(API(nvnMemoryPoolMapVirtual)(&v, 1, (const NVNmappingRequest *)&map));
    NVNtexture wr, rd;
    swz(2,0,0,1); tex_init(&wr, &v, off, 0);
    swz(1,1,1,2); tex_init(&rd, &v, off, 0); g_sw_on = 0;
    volatile uint8_t *bytes = (uint8_t *)phys_storage + map.poff + off;
    size_t n = ((tex_t *)&wr)->L.size;
    REQUIRE(n == W * H && off + n < BLOCK);
    phase = "⑨ 同页邻居的写入不能把绘制结果换回旧内容";
    clear(&wr, 191);
    bytes[-1] = 0x3c;
    expect(&rd, 191, "改变首前一字节");
    bytes[n] = 0x51;
    expect(&rd, 191, "已读过，再改变尾后一字节");
    clear(&wr, 117);
    bytes[n] = 0x52;
    expect(&rd, 117, "重画后只改变尾后一字节");
    clear(&wr, 89);
    bytes[-1] = 0x3c;
    expect(&rd, 89, "邻居原值重写");
    cases++;

    phase = "⑩ 同页内的真实改写、完整页改写和重新映射仍然生效";
    // 不重画：邻居已写过一次，再改同页里的纹理首字节，不能把这页永远当干净。
    bytes[0] = 123;
    int first, matches = count(&rd, 89, &first);
    CHECK(first == 123 && !matches, "改首纹素后首值 %d，残存绘制值 %d", first, matches);
    clear(&wr, 99);
    bytes[n-1] = 65;
    matches = count(&rd, 99, &first);
    CHECK(!matches, "改末字节后残存绘制值 %d", matches);
    clear(&wr, 104);
    bytes[n/2] = 34;
    matches = count(&rd, 104, &first);
    CHECK(!matches, "改中间完整页后残存绘制值 %d", matches);
    clear(&wr, 107);
    map.poff = 10 * BLOCK;
    REQUIRE(API(nvnMemoryPoolMapVirtual)(&v, 1, (const NVNmappingRequest *)&map));
    expect(&rd, block_byte(10), "重映射读新物理块");
    cases++;
    gone(&v, &wr, &rd);
}

int main(void) { @autoreleasepool {
    setup();
    physical_control();
    virtual_pool();
    zero_flags();
    partial_pages();
    printf("t_nvn_vpool_gpu_share：%u 例 %u 项，失败 %u\n",cases,checks,fails);
    return fails ? 1 : 0;
} }
