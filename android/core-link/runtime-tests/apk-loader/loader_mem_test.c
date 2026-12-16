// Host test: production Android mapper + shared loader/relocations + real Apple TSD.
// Authored module bytes contain no executable guest; this is not Bionic execution.
#include "native.h"
#include "loader.h"
#include "s2a_gfx_mode.h"
#include "patch.h"
#include <errno.h>
#include "platform/plat.h"
#include <assert.h>
#include <sys/stat.h>
#include <math.h>
// Real widen.c is linked; only unrelated patch/screen dependencies are controlled.
static int g_test_sw=1920,g_test_sh=1080;   // 归一后的屏幕尺寸（同 android/native/screen_metrics.c 口径：宽屏按 1080 高折算）
int s2a_android_screen_metrics(int *w,int *h) { *w=g_test_sw;*h=g_test_sh;return 1; }
int s2a_patch_widen_rows(const char *m,int d,const s2a_patch_wrow_t **r) { (void)m;(void)d;(void)r;return -1; }
int s2a_patch_widen_full(int d) { (void)d;return -1; }
const char *s2a_patch_build(void) { return ""; }
int s2a_patch_data_overlap(const char *m,uint64_t o,uint64_t n) { (void)m;(void)o;(void)n;return 0; }
void s2a_patch_count(int k) { (void)k; }
void s2a_patch_note(const char *f,...) { (void)f; }
void s2a_host_write_hook(uint64_t a,uint64_t n) { (void)a;(void)n; }
// 夹具没有直连图形层动态库；APK 内存装载路径按通用模式跑（gpu_drivers.tsv 也不存在）。
int s2a_gfx_mode(void) { return S2A_GFX_GENERIC; }
// Generic Android mode has no direct API interception (plat_android.c).
uint64_t s2a_direct_lookup(const char *name) { (void)name; return 0; }
void *s2a_libc_lookup(const char *name) { (void)name; return NULL; }
// loader.c 只在即时存档模式（s2a_snap_mode，本夹具恒关）下取地址窗口；关着走不到，给空窗口
void s2a_window_get(uint64_t *base, uint64_t *size) { *base = 0; *size = 0; }
void *sw_xstack_wrap(const char *name,void *fn) { (void)name;(void)fn; assert(0); return NULL; }
// svc_mem.c 的补绑写槽（游戏库链它，安卓版查 /proc/self/maps；本夹具不链）：夹具的槽都在可写数据段，直接写
int s2a_loader_store64(uint64_t *where,uint64_t v) { *where=v; return 0; }
void s2a_loader_store64_begin(void) {}
int s2a_nro_map(const uint8_t sha[32],uint64_t size,uint64_t bss,uint64_t *base);
int s2a_nro_unmap(uint64_t base);
int s2a_nro_keep(const uint8_t sha[32],const uint8_t *data,uint64_t size);
// 运行时现场改写的缓存根（bridge.cpp 的 files 目录）：本测由 run.py 每个用例给一个仓库外目录
const char *s2a_android_gpu_driver_files_dir(void) { return getenv("S2A_TEST_FILES"); }
unsigned s2a_unresolved_count(void);
const char *s2a_main_build_id(void);
struct asset { char filename[64]; unsigned char *bytes; size_t size; int reads, releases; };
static struct asset assets[16]; static int asset_count;
static const char *test_mode;
static void save(const char *dir,const char *name,const char *ext,const void *p,size_t n) {
    (void)dir;
    struct asset *a=&assets[asset_count++];
    assert(asset_count<=16);
    assert(snprintf(a->filename,sizeof a->filename,"%s.%s",name,ext)<(int)sizeof a->filename);
    a->bytes=malloc(n?n:1); assert(a->bytes); memcpy(a->bytes,p,n); a->size=n;
}
static int read_asset(void *context,const char *filename,struct s2a_loader_blob *out) {
    assert(context==assets);
    if (!strcmp(test_mode,"missing-sidecar") && !strcmp(filename,"main.gates.tsv")) return ENOENT;
    if (!strcmp(test_mode,"hash-rejected")) return EBADMSG;
    if (!strcmp(test_mode,"widen-rejected") && !strcmp(filename,"main.widen.tsv")) return EIO;
    if (!strcmp(test_mode,"cpatch-rejected") && !strcmp(filename,"cpatch.tsv")) return EIO;
    for(int i=0;i<asset_count;i++) if(!strcmp(assets[i].filename,filename)) {
        struct asset *a=&assets[i];
        if (!strncmp(filename,"nro/",4)) {   // NRO 子模块：运行中装、卸了再装会再读，每次读都配一次还
            assert(a->reads==a->releases); a->reads++;
            *out=(struct s2a_loader_blob){.bytes=a->bytes,.length=a->size,.lease=a};return 0;
        }
        assert(a->reads++==0 && a->releases==0);
        *out=(struct s2a_loader_blob){.bytes=a->bytes,.length=a->size,.lease=a};return 0;
    }
    return ENOENT;
}
static void release_asset(void *context,struct s2a_loader_blob *blob) {
    assert(context==assets);
    struct asset *a=blob->lease;
    if (a>=assets && a<assets+16 && !strncmp(a->filename,"nro/",4)) { assert(a->releases<a->reads); a->releases++; *blob=(struct s2a_loader_blob){0}; return; }
    assert(a>=assets && a<assets+16 && a->reads==1 && a->releases++==0);
    // 立即毒化和释放：后续符号 / 重定位必须只读映射副本。
    memset(a->bytes,0xa5,a->size);free(a->bytes);a->bytes=NULL;*blob=(struct s2a_loader_blob){0};
}
#include "runtime/src/s2a_sha256.h"
#include <dirent.h>
// 运行时现场改写（android/native/nro_rewrite.c，真改写器 + 真缓存）：S2A_TEST_NRO = 合成 NRO（android/tests/synth_nro.py）。
//   nro-rt：包里没有 → 1；交字节现场改写 → 3；再映射 → 0（登记成 nrort0、映像开头是 NRO 头），卸了再装原地址；登记哈希不符的字节不改写 → 1
//   nro-rt-cached：同一缓存根的新进程，不交字节第一次映射就 0（命中缓存，没有改写这一步）
//   nro-rt-corrupt：同一缓存根，先把缓存里的 patched.bin 改一个字节 → 映射 1、整份缓存删掉；交字节重做 → 3；再映射 → 0
static unsigned char *read_all(const char *p,size_t *n) {
    FILE *f=fopen(p,"rb"); if(!f) return NULL; fseek(f,0,SEEK_END); long l=ftell(f); fseek(f,0,SEEK_SET);
    unsigned char *b=malloc(l?(size_t)l:1); assert(b && fread(b,1,(size_t)l,f)==(size_t)l); fclose(f); *n=(size_t)l; return b;
}
static int cache_entry(const char *hex,char *out,size_t n) {   // <files>/nro_rewrite/<ABI>-<改写器指纹>/<hex>：缓存根下只该有一个版本目录
    char root[1024]; snprintf(root,sizeof root,"%s/nro_rewrite",getenv("S2A_TEST_FILES"));
    DIR *d=opendir(root); if(!d) return 0; struct dirent *x; int found=0;
    while((x=readdir(d))) if(x->d_name[0]!='.') { assert(!found++); snprintf(out,n,"%s/%s/%s",root,x->d_name,hex); }
    closedir(d); struct stat st; return found && !stat(out,&st);
}
static int rt_case(const char *mode) {
    size_t n; unsigned char *nro=read_all(getenv("S2A_TEST_NRO"),&n); assert(nro && n>0x80);
    uint8_t sha[32]; s2a_sha256 c; s2a_sha256_init(&c); s2a_sha256_update(&c,nro,n); s2a_sha256_final(&c,sha);
    char hex[65]; s2a_sha256_hex(sha,hex); char dir[1400];
    uint64_t bss=*(uint32_t *)(nro+0x38), base=0, again=0;
    assert(g_mod_cap==2+32);   // 本款没有 NRO 表：起局模块 2 + 运行时现场改写留位 32（loader.c S2A_NRO_RT_SLOTS）
    if (!strcmp(mode,"nro-rt")) {
        assert(!cache_entry(hex,dir,sizeof dir));
        assert(s2a_nro_map(sha,n,bss,&base)==1 && !base);              // 包里没有、缓存里也没有
        uint8_t other[32]; memcpy(other,sha,32); other[0]^=1;
        assert(s2a_nro_keep(other,nro,n)==1);                          // 字节与登记哈希不符：不改写
        // 同 ro 服务（IRoInterface.cs S2AMapNro）：NroKeep 回 3 才再映射；两个读数都打出来（负对照「去掉现场改写」时看得到再映射仍是 1）
        int kept=s2a_nro_keep(sha,nro,n), again_rc=kept==3?s2a_nro_map(sha,n,bss,&base):1;
        printf("LoadNro 序列：NroMap 1 → NroKeep %d → NroMap %d\n",kept,again_rc); fflush(stdout);
        assert(kept==3);                                               // 现场改写进缓存
        assert(cache_entry(hex,dir,sizeof dir));
        assert(again_rc==0 && base);                                   // 再映射：装上
        assert(g_nmod==3 && !strcmp(g_mod[2].name,"nrort0") && (uint64_t)g_mod[2].base==base);
        assert(!memcmp((uint8_t *)base+0x10,"NRO0",4));                // 映像开头是 NRO 头（改写器不动 [4,0x80)）
        assert(s2a_nro_map(sha,n,bss,&again)==3);                      // 装着再装
        assert(s2a_nro_unmap(base)==0);
        assert(s2a_nro_map(sha,n,bss,&again)==0 && again==base);       // 卸了再装：原地址（数据段从缓存产物重填）
        puts("PASS Android NRO rewritten in place + mapped + reset");return 0;
    }
    assert(cache_entry(hex,dir,sizeof dir));
    if (!strcmp(mode,"nro-rt-cached")) {
        assert(s2a_nro_map(sha,n,bss,&base)==0 && base);               // 不交字节：第一次映射就命中缓存
        assert(g_nmod==3 && !strcmp(g_mod[2].name,"nrort0"));
        puts("PASS Android NRO cache hit without rewrite");return 0;
    }
    assert(!strcmp(mode,"nro-rt-corrupt"));
    char p[1500]; snprintf(p,sizeof p,"%s/nro.patched.bin",dir);
    FILE *f=fopen(p,"r+b"); assert(f); fseek(f,0x100,SEEK_SET); int ch=fgetc(f); fseek(f,0x100,SEEK_SET); fputc(ch^0xff,f); fclose(f);
    assert(s2a_nro_map(sha,n,bss,&base)==1 && !base);                  // 缓存坏了：不装、当没有
    assert(!cache_entry(hex,dir,sizeof dir));                          // 整份删掉
    assert(s2a_nro_keep(sha,nro,n)==3);                                // 重做
    assert(s2a_nro_map(sha,n,bss,&base)==0 && base);
    puts("PASS Android NRO corrupt cache deleted + rebuilt");return 0;
}
static void module(const char *dir,const char *name,int provider,const char *mode) {
    static unsigned char b[0x14000]; memset(b,0,sizeof b);
    *(uint32_t *)(b+4)=0x100; memcpy(b+0x100,"MOD0",4); *(int32_t *)(b+0x104)=0x8200-0x100;
    *(int32_t *)(b+0x10c)=0x12f80-0x100;   // MOD0 的 bss 结尾 → 映像尾 4 KB 取整 0x13000
    Elf64_Sym *syms=(void *)(b+0x8000);
    syms[1]=(Elf64_Sym){.st_name=1,.st_info=0x10,.st_shndx=provider?1:0,.st_value=provider?0x8500:0};
    syms[2]=(Elf64_Sym){.st_name=8,.st_info=0x10,.st_shndx=1,.st_value=0x8600};
    if (!provider && !strcmp(mode,"weak")) syms[1].st_info=0x20;
    memcpy(b+0x8048,provider&&(!strcmp(mode,"missing") || !strcmp(mode,"weak"))?"\0absent\0anchor\0":"\0needed\0anchor\0",15);
    Elf64_Dyn *d=(void *)(b+0x8200);
    d[0]=(Elf64_Dyn){.d_tag=6,.d_un.d_ptr=0x8000}; d[1]=(Elf64_Dyn){.d_tag=5,.d_un.d_ptr=0x8048};
    d[2]=(Elf64_Dyn){.d_tag=7,.d_un.d_ptr=0x8300};d[3]=(Elf64_Dyn){.d_tag=8,.d_un.d_val=24};
    d[4]=(Elf64_Dyn){.d_tag=36,.d_un.d_ptr=0x8380};d[5]=(Elf64_Dyn){.d_tag=35,.d_un.d_val=8};
    Elf64_Rela *r=(void *)(b+0x8300); *r=(Elf64_Rela){.r_offset=0x8400,.r_info=provider?1027:((1ull<<32)|1025),.r_addend=provider?0x8500:0};
    *(uint64_t *)(b+0x8380)=0x8410; *(uint64_t *)(b+0x8410)=0x20;
    save(dir,name,"patched.bin",b,sizeof b);
    char header[1024]; int n=snprintf(header,sizeof header,
        "%s%s# PATCH_OFF\t%s\n# KEY_PAGE_OFF\tc000\n# KEY_PAGE_SIZE\t4000\n# TEXT_END\t%s\n# RO_OFF\t4000\n# DATA_OFF\t8000\n# KEY_K18_IDX\t0\n# KEY_KTLS_IDX\t1\n# KEY_KTLR_IDX\t2\n# KEY_KGATE_IDX\t3\n",
        !strcmp(mode,"apple")?"":!strcmp(mode,"wrong")?"# TARGET\tohos\n":"# TARGET\tandroid\n",
        !strcmp(mode,"missing-abi")?"":!strcmp(mode,"bad-abi")?"# REWRITE_ABI\tandroid-below-sp-v1\n":!strcmp(mode,"duplicate-abi")?"# REWRITE_ABI\tandroid-sp-safe-v1\n# REWRITE_ABI\tandroid-sp-safe-v1\n":"# REWRITE_ABI\tandroid-sp-safe-v1\n",
        !strcmp(mode,"nopatch")?"14000":"10000",!strcmp(mode,"tail-gate")||!strcmp(mode,"ro-gate")?"3f00":"4000");   // nopatch：改写不需要补丁，补丁区为空，PATCH_OFF 等于文件长度；tail-gate / ro-gate：代码段尾与只读段之间留一截填充
    if (!strcmp(mode,"widen-overlap")) {
        char *key = strstr(header, "# KEY_K18_IDX\t0\n"); assert(key);
        size_t off = (size_t)(key - header); memmove(header + off + 1, header + off, (size_t)n - off + 1); n++;
        memcpy(header + off, "# KEY_K18_IDX\t16\n", strlen("# KEY_K18_IDX\t16\n"));
    }
    if (!strcmp(mode,"zero-bias") || !strcmp(mode,"nonzero-bias"))
        n += snprintf(header+n,sizeof header-(size_t)n,"# LOAD_BIAS\t%s\n",!strcmp(mode,"zero-bias")?"0":"1000");
    save(dir,name,"fixups.tsv",header,(size_t)n);
    const char *row=!strcmp(mode,"bad-gates")?"garbage\n":!strcmp(mode,"outside-gate")?"20010 svc 30 120\n":!strcmp(mode,"tail-gate")?"10010 cntpct 2 3f10\n":!strcmp(mode,"ro-gate")?"10010 cntpct 2 4000\n":!strcmp(mode,"trailing-gate")?"10010 svc 30 120 junk\n":!strcmp(mode,"empty-gates")||!strcmp(mode,"nopatch")?"":"10010 svc 30 120\n";
    save(dir,name,"gates.tsv",row,strlen(row));
}
int main(int argc,char **argv) {
    assert(argc==2);const char *mode=argv[1],*dir="not-a-real-directory";test_mode=mode;
    module(dir,"main",0,!strcmp(mode,"nro")?"missing":mode);module(dir,"sdk",1,!strcmp(mode,"nro")?"missing":mode);
    if (!strncmp(mode,"widen",5)) {
        const char *rows = !strcmp(mode,"widen-malformed") ? "1\t0x10\tmovz\t5280a000\n" : "0\t0x10\tmovz\t5280a000\n";
        save(dir,"main","widen.tsv",rows,strlen(rows));
        if (!strcmp(mode,"widen-policy")) {
            const char *enable = "main\t0x10\tmovz\t1\n";
            save(dir,"widen_enable","handheld.tsv",enable,strlen(enable));
            const char *full = "0\n";
            save(dir,"widen_full","handheld.tsv",full,strlen(full));
            setenv("S2A_WIDEN_CAPS","1",1); setenv("S2A_SCREEN_W","2560",1);
            int s2a_widen_full(void); assert(s2a_widen_full() == 1); // pre-admission default must not mask the authenticated table

        }
    }
    if (!strncmp(mode,"cpatch",6)) {   // #48 D2：整包一张社区补丁表，两个模块各一行；main 的那份带数据写入 0x9000：00 → 7f
        const char *table="编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\n"
            "gfx:A\tmain\t0\tother-gfx\tA\t\ta.pchtxt\t9000:00:7f\t0\ngfx:S\tsdk\t1\tother-gfx\tS\t\ts.pchtxt\t\t0\n";
        save(dir,"cpatch","tsv",table,strlen(table));
        if (!strcmp(mode,"cpatch-nul")) assets[asset_count-1].bytes[20]=0;
        setenv("S2A_CPATCH_ON","gfx:A,gfx:S",1);   // 两份表里都是缺省关，显式开
    }
    if (!strncmp(mode,"wsp",3)) {   // 社区满屏补丁走 APK 读面：真屏 2376x1080（归一宽 2376、画幅 2.2），包里一份 21:9 定画幅变体（画幅 2.3333）+ 本款安卓宽屏验证标记
        g_test_sw=2376; g_test_sh=1080;
        const char *table="编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\t目标帧率\t画幅\n"
            "widescreen:W\tmain\t3\twidescreen\t21:9\t\tw.pchtxt\t\t0\t\t2.3333\n";
        save(dir,"cpatch","tsv",table,strlen(table));
        const char *verified="0100000000000F00\taaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\tt\tandroid\t2026-12-04\t单测\n";
        save(dir,"widen_verified","tsv",verified,strlen(verified));
        if (!strcmp(mode,"wsp-off")) setenv("S2A_CPATCH_ON","none",1); else unsetenv("S2A_CPATCH_ON");   // 没选过 = 开（同苹果）；none = 全关
        unsetenv("S2A_DOCKED");   // 起局前没给档位（缺省掌机）
    }
    if (!strcmp(mode,"nro")) {   // NRO 子模块：nro0 定义 main 起局没解析的 needed（main 照 missing 场景，sdk 不提供它）
        module(dir,"nro/nro0",1,"valid");
        module(dir,"nro/nro1",1,"nopatch");
        const char *table="# 名\tNRO SHA-256\tNRO 大小\tbss\n"
            "nro0\tabababababababababababababababababababababababababababababababab\t14000\t0\t-\t0\t-\t0\t-\t0\n"
            "nro1\teeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\t14000\t0\t-\t0\t-\t0\t-\t0\n";
        save(dir,"nro/nro_modules","tsv",table,strlen(table));
    }
    if (!strcmp(mode,"nul-fixups")) assets[1].bytes[3]=0;
    if (!strcmp(mode,"long-fixups")) {free(assets[1].bytes);assets[1].size=300;assets[1].bytes=malloc(300);memset(assets[1].bytes,'a',300);}
    const char *names[]={"main",!strcmp(mode,"duplicate-name")?"main":"sdk"};
    struct s2a_loader_source source={.context=assets,.read=read_asset,.release=release_asset};
    load_modules_from_source(&source,names,2);
    if (!strcmp(mode,"widen") || !strcmp(mode,"widen-policy")) {
        uint64_t *page = (uint64_t *)(g_mod[0].base + g_mod[0].key_page_off);
        assert(page[16] == (!strcmp(mode,"widen-policy") ? 1707u : 1280u));  // source sidecar restores MOVZ #1280 into value slot
        page[1024] = 1;            // rewritten guest hit counter must remain writable
        assert(page[1024] == 1);
        if (!strcmp(mode,"widen-policy")) { int s2a_widen_full(void); assert(s2a_widen_full() == 0); }
    }
    if (!strcmp(mode,"cpatch")) {   // 每个模块按同一张表各写自己的掩码槽 2046，数据写入在统一重定位前落到映射副本
        assert(((uint64_t *)(g_mod[0].base+g_mod[0].key_page_off))[2046]==1);
        assert(((uint64_t *)(g_mod[1].base+g_mod[1].key_page_off))[2046]==2);
        assert(g_mod[0].base[0x9000]==0x7f && g_mod[1].base[0x9000]==0);
    }
    if (!strncmp(mode,"wsp",3)) {
        // 期望按语义手写：补丁开着 → 装载时按真屏画幅 2.2 选开 21:9 那份（main 槽 2046 的位 3 = 0x8）、上屏按它的画幅 2.3333 拉满、我方满屏让位（屏幕宽 1920）；
        //   补丁全关（wsp-off）→ 位不开、上屏画幅 0、我方满屏按安卓验证标记放开（屏幕宽 = 真屏 2376）
        int off=!strcmp(mode,"wsp-off"); double s2a_cpatch_present_aspect(void); int s2a_screen_w(void);
        uint64_t slot=((uint64_t *)(g_mod[0].base+g_mod[0].key_page_off))[2046]; double pa=s2a_cpatch_present_aspect(); int sw=s2a_screen_w();
        const char *dk=getenv("S2A_DOCKED");   // 21:9 定画幅变体只改主机档渲染宽高（同苹果 s2a_cpatch_ws_needs_docked 口径）→ 装模块前切主机档；全关不切
        int s2a_cpatch_ws_source_needs_docked(void); int nd=s2a_cpatch_ws_source_needs_docked();
        printf("%s: slot=%#llx present_aspect=%.4f screen_w=%d needs_docked=%d S2A_DOCKED=%s expected %s\n",mode,(unsigned long long)slot,pa,sw,nd,dk?dk:"未设",
               off?"0/0.0000/2376/0/未设":"0x8/2.3333/1920/1/1");
        assert(off ? (slot==0 && pa==0 && sw==2376 && nd==0 && !dk) : (slot==8 && fabs(pa-2.3333)<1e-4 && sw==1920 && nd==1 && dk && !strcmp(dk,"1")));
    }
    for(int i=0;i<asset_count;i++) if (strncmp(assets[i].filename,"nro/",4)) assert(assets[i].reads==1 && assets[i].releases==1 && !assets[i].bytes);
    assert(!strcmp(s2a_main_build_id(),""));
    assert(strcmp(mode,"apple") && strcmp(mode,"wrong"));
    assert(g_nmod==2);
    assert(g_mod[0].size==0x14000 && g_mod[0].patch_len==0x4000);
    assert(*(uint64_t *)(g_mod[0].base+0x8410)==(uint64_t)g_mod[0].base+0x20);
    assert(*(uint64_t *)(g_mod[1].base+0x8400)==(uint64_t)g_mod[1].base+0x8500);
    {   // 金手指「main」区（#3163）：Horizon 首尾相接 = main [0,0x13000)、sdk [0x13000,0x26000)，再往后没有模块
        uint64_t main0=(uint64_t)g_mod[0].base, sdk0=(uint64_t)g_mod[1].base;
        assert(s2a_main_region_va(0x8410)==main0+0x8410 && s2a_main_region_va(0x12fff)==main0+0x12fff);
        assert(s2a_main_region_va(0x13000)==sdk0 && s2a_main_region_va(0x13000+0x8410)==sdk0+0x8410);
        assert(s2a_main_region_va(0x26000)==0);
    }
    if (!strncmp(mode,"nro-rt",6)) return rt_case(mode);
    if (!strcmp(mode,"nro")) {
        // 起局：needed 没解析（绑报错桩），NRO 表已读、模块表留了它的位置
        assert(s2a_unresolved_count()==1 && g_nmod==2 && g_mod_cap==4+32);   // 起局 2 + NRO 表 2 + 运行时现场改写留位 32
        uint8_t sha[32]; memset(sha,0xab,32); uint8_t other[32]; memset(other,0xcd,32); uint64_t base=0, again=0, unk=0;
        assert(s2a_nro_map(other,0x14000,0,&unk)==1);              // 不在表里
        assert(s2a_nro_map(sha,0x14001,0,&unk)==2);                // 大小与表不符
        assert(s2a_nro_map(sha,0x14000,0,&base)==0 && base);      // 第一次装：映射 + 补绑
        assert(g_nmod==3 && (uint64_t)g_mod[2].base==base && !strcmp(g_mod[2].name,"nro0"));
        assert(s2a_main_region_va(0x26000)==0);                    // 后装的 NRO 不进金手指「main」区
        assert(*(uint64_t *)(g_mod[0].base+0x8400)==base+0x8500);  // main 起局没解析的 needed 补绑到 NRO 里的定义
        assert(s2a_nro_map(sha,0x14000,0,&again)==3);             // 装着再装
        uint8_t *data=(uint8_t *)base+0x9000; data[0]=0x5a; data[0x1000]=0x5b;   // 游戏写脏数据段
        assert(s2a_nro_unmap(base)==0);
        assert(s2a_nro_map(sha,0x14000,0,&again)==0 && again==base);   // 卸了再装：原地址
        assert(data[0]==0 && data[0x1000]==0);                    // 数据段复原成包里的干净副本
        assert(*(uint64_t *)((uint8_t *)base+0x8410)==0x20);      // 未重定位的包内原值（NRO 重定位由游戏 nn::ro 做）
        uint8_t sha1[32]; memset(sha1,0xee,32); uint64_t b1=0;     // 补丁区为空的 NRO（PATCH_OFF = 文件长度）照常映射
        assert(s2a_nro_map(sha1,0x14000,0,&b1)==0 && b1 && b1!=base && g_nmod==4 && !strcmp(g_mod[3].name,"nro1"));
        for(int i=0;i<asset_count;i++) if (!strncmp(assets[i].filename,"nro/",4)) assert(assets[i].reads==assets[i].releases);
        puts("PASS actual Android NRO map + rebind + reset");return 0;
    }
    if (!strcmp(mode,"missing")) assert(s2a_unresolved_count()==1);
    else {assert(!s2a_unresolved_count());assert(*(uint64_t *)(g_mod[0].base+0x8400)==(!strcmp(mode,"weak")?0:(uint64_t)g_mod[1].base+0x8500));}
    uint64_t off;assert(!plat_tsd_offset((uint32_t)g_keytls,&off));assert(((uint64_t *)(g_mod[0].base+0xc000))[1]==off);
    if (!strcmp(mode,"duplicate-gate")) gate_register((uint64_t)g_mod[0].base + 0x10010, "svc", 30, (uint64_t)g_mod[0].base + 0x120);
    if (!strcmp(mode,"load-twice")) load_modules_from_source(&source,names,2);
    puts("PASS actual memory-only loader + Android mapper + cross-module RELA/RELR/gates");return 0;
}
