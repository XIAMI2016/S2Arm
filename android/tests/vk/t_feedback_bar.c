// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 反馈快照「到屏障才重拍」（backend_vulkan_feedback.inc feedback_borrow，缺省就开、没有开关）的 lavapipe 夹具。
// 一张 4x4 RGBA8 图同时当 0 号颜色附件、又被片元着色器采样（feedback.frag：输出 = 采样值 + 0.25 红）。初始清成红 0.25。
// 每笔绘制前后端都要给采样的那一级拍快照；上一份快照之后附件只被绘制写过（没有游戏屏障、没有非绘制的写），就借上一份，不拷、不拆通道。
// 期望全部手算（红通道按 8 位取整：0.25 → 64、0.5 → 128、0.75 → 191 或 192 由驱动取整决定，用区间判）：
//   borrow 两笔：第 1 笔重拍（读 0.25 写 0.5），第 2 笔借第 1 笔的快照（仍读 0.25，写 0.5）。拷 1 份，通道开始 4。
//   barrier 笔 / 游戏屏障 / 笔：屏障之后必须重拍：第 1 笔读 0.25 写 0.5，第 2 笔读 0.5 写 0.75，拷 2，通道 2 + 1 + 2 = 5。
//   clear 笔 / 通道内清除成 0 / 笔：清除之后必须重拍，第 2 笔读 0 写 0.25 = 64（错借会读 0.25 写 0.5 = 128）。拷 2，通道 5。
//   three 三笔：后两笔都借第 1 笔的快照：0.5，拷 1，通道 4。
//   repass 笔 / 结束通道再 LOAD 开回同一附件 / 笔：通道切换不是 NVN 的可见性点、中间没有写，接着借：0.5，拷 1；通道 2 + 1 + 1（第 1 笔重拍）+ 1（重开）= 5。
//   xclear 笔 / 结束通道、通道外把附件清成 0（清图）、再开回 / 笔：源图被写过必须重拍：读 0 写 0.25 = 64，拷 2；通道 2 + 1 + 1 + 1 + 1 = 6。
// 每笔绘制时描述符里绑的都不能是附件本身（observed_overlap = 0），同步校验全开、零报错。
#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static nvn_gpu_err err;
static int dq_mode;
static int desc_memo = 1;
static unsigned failures, begins, ncases;
#define REQUIRE(x) do { if(!(x)){fprintf(stderr,"fixture failed line %d: %s rc=%d why=%s\n",__LINE__,#x,err.rc.code,err.why);s2a_vk_die(2);} } while(0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#include "feedback_observer.h"
static void on_begin(const VkRenderPassBeginInfo *p){(void)p;begins++;}
const char *const *nvn_plat_vk_instance_exts(uint32_t *n){*n=0;return NULL;}
VkResult nvn_plat_vk_surface_create(VkInstance i,void *w,VkSurfaceKHR *s){(void)i;(void)w;*s=VK_NULL_HANDLE;return VK_ERROR_EXTENSION_NOT_PRESENT;}
int nvn_plat_window_size(void *w,uint32_t *x,uint32_t *y){(void)w;(void)x;(void)y;return 0;}
void nvn_plat_safepoint(void){}
int nvn_plat_flag(const char *n,int d){if(!strcmp(n,"nvk_dq"))return dq_mode;if(!strcmp(n,"nvk_desc_memo"))return desc_memo;return d;}
void nvn_plat_log(int l,const char *c,const char *s){(void)l;fprintf(stderr,"[%s] %s\n",c?c:"",s?s:"");}
static void done(void *u,const nvn_gpu_done *d){(void)u;REQUIRE(d->status==NVN_GPU_DONE_OK);}
static nvn_gpu_shader shader(const char *dir,const char *name,nvn_gpu_stage stage,const nvn_gpu_layout *layout) {
    char path[1024];REQUIRE(snprintf(path,sizeof path,"%s/%s.spv",dir,name)<(int)sizeof path);
    FILE *f=fopen(path,"rb");REQUIRE(f);REQUIRE(!fseek(f,0,SEEK_END));long n=ftell(f);REQUIRE(n>0);rewind(f);
    void *data=malloc((size_t)n);REQUIRE(data);REQUIRE(fread(data,1,(size_t)n,f)==(size_t)n);fclose(f);
    nvn_gpu_shader_src s={0};s.stage=stage;s.kind=NVN_GPU_BLOB_SPIRV;s.entry="main";s.blob=data;s.bytes=(size_t)n;s.layout=layout;
    nvn_gpu_shader h=NULL;GPU(nvn_gpu_shader_load(&s,&h,&err));free(data);return h;
}
static void begin_color_pass(nvn_gpu_cmd c,nvn_gpu_view view,nvn_gpu_view other,int load,float red) {
    nvn_gpu_pass_desc p={0};p.ncolor=1;p.color[0].view=view;p.color[0].load=load;
    p.color[0].store=NVN_GPU_STORE_STORE;p.color[0].clear.f[0]=red;p.color[0].clear.f[3]=1;
    if (other) {
        p.ncolor = 2;
        p.color[1] = (nvn_gpu_att){.view=other, .load=NVN_GPU_LOAD_LOAD, .store=NVN_GPU_STORE_STORE};
    }
    p.w=p.h=4;p.layers=1;nvn_gpu_pass_begin(c,&p);
}
static void begin_pass(nvn_gpu_cmd c,nvn_gpu_view view,int load) {
    begin_color_pass(c, view, NULL, load, .25f);
}
enum { C_BORROW, C_BARRIER, C_CLEAR, C_THREE, C_REPASS, C_XCLEAR, C_CLEAR_OTHER, C_LOAD_CLEAR, C_PARTIAL, C_MIXED, C_DEPTH, C_ALT, C_CS, C_BAD_CLEAR, C_STENCIL, C_COLLIDE_ONE, C_EVICT_OLD, C_EVICT_UNKNOWN, C_EVICT_WRITTEN, C_N };
static const char *const names[C_N]={"borrow","barrier","clear","three","repass","xclear","clear-other","load-clear","partial-clear","mixed-clear","depth-clear","snap-recopy","compute-write","invalid-clear","stencil-clear","collide-one","evict-old","evict-unknown","evict-written"};
static void run_case(struct s2a_vk_device *device,const char *dir,int which) {
    observer_stop();begins=0;ncases++;
    nvn_gpu_open_desc od={0};od.host_device=device;od.app_label="feedback-bar";GPU(nvn_gpu_open(&od,&err));
    observer_reset();
    printf("feedback-bar begin dq=%d case=%s\n",dq_mode,names[which]);
    const int mixed = which == C_MIXED;
    observed_expect_samples = mixed ? 2 : 1;
    const int depth = which == C_DEPTH || which == C_STENCIL;
    const int depth_format = which == C_STENCIL ? NVN_FORMAT_DEPTH32F_STENCIL8 : NVN_FORMAT_DEPTH32F;
    nvn_gpu_layout_ent ent[3]={{0}};ent[0].cls=NVN_GPU_RES_TEX;ent[1].cls=NVN_GPU_RES_SAMP;ent[1].binding=1;
    for(unsigned i=0;i<2;i++){ent[i].access=NVN_GPU_ACC_R;ent[i].count=1;ent[i].stages=1u<<NVN_GPU_SH_FS;}
    ent[2] = ent[0]; ent[2].binding = 2;
    nvn_gpu_layout layout={0};layout.ent=ent;layout.nent=mixed ? 3 : 2;
    nvn_gpu_shader vs=shader(dir,"fullscreen.vert",NVN_GPU_SH_VS,NULL),fs=shader(dir,depth ? "depth.frag" : mixed ? "two.frag" : "feedback.frag",NVN_GPU_SH_FS,&layout);
    nvn_gpu_pipe_desc pd={0};pd.poly.mode=NVN_POLYGON_MODE_FILL;pd.color.logic_op=3;pd.prim=4;pd.samples=1;pd.chmask.mask=15;
    pd.st[NVN_GPU_SH_VS].sh=vs;pd.st[NVN_GPU_SH_FS].sh=fs;pd.cfmt[0]=NVN_FORMAT_RGBA8;
    if (which == C_CLEAR_OTHER || mixed) pd.cfmt[1] = NVN_FORMAT_RGBA8;
    if (mixed) pd.chmask.mask = 255;
    if (depth) {
        pd.dfmt = depth_format; pd.ds.dt = pd.ds.dw = 1; pd.ds.df = 8;
        if (which == C_STENCIL) pd.sfmt = depth_format;
    }
    nvn_gpu_pipe pipe=NULL;GPU(nvn_gpu_pipe_get(&pd,NVN_GPU_PIPE_SYNC,&pipe,&err));
    nvn_gpu_tex image=NULL;nvn_gpu_view att=NULL,sample=NULL;
    nvn_gpu_tex_desc td={0};td.d.target=NVN_TEXTURE_TARGET_2D;td.d.format=NVN_FORMAT_RGBA8;td.d.width=td.d.height=4;
    td.d.depth=1;td.d.levels=1;td.usage=NVN_GPU_TEX_RENDER|NVN_GPU_TEX_SAMPLED;
    view_t av={0};av.set_layers=1;av.nlayers=1;av.set_target=1;av.target=NVN_TEXTURE_TARGET_2D;
    GPU(nvn_gpu_tex_create(&td,&image,&err));GPU(nvn_gpu_view_create(image,&av,&att,&err));
    view_t v={0};v.set_levels=1;v.nlevels=1;GPU(nvn_gpu_view_create(image,&v,&sample,&err));
    samp_par sp={0};nvn_gpu_samp sampler=NULL;GPU(nvn_gpu_samp_create(&sp,&sampler,&err));
    unsigned char sentinel[144];memset(sentinel,0xa5,sizeof sentinel);nvn_gpu_buf rb=NULL;GPU(nvn_gpu_buf_create(sizeof sentinel,NVN_GPU_MEM_SHARED,sentinel,&rb,&err));
    nvn_gpu_cmd cmd=NULL;GPU(nvn_gpu_cmd_begin(NULL,&cmd,&err));
    begin_pass(cmd,att,NVN_GPU_LOAD_CLEAR);nvn_gpu_pass_end(cmd);          // 第 1 次通道开始：清成 0.25
    nvn_gpu_tex second;
    nvn_gpu_view other, alt = NULL, depth_sample = NULL;
    if (which == C_CS) td.usage |= NVN_GPU_TEX_STORAGE;
    if (depth) td.d.format = depth_format;
    GPU(nvn_gpu_tex_create(&td,&second,&err));
    GPU(nvn_gpu_view_create(second,&av,&other,&err));
    if (depth) {
        nvn_gpu_pass_desc dp = {.ncolor=1, .w=4, .h=4, .layers=1, .clear_depth=.25f};
        dp.color[0] = (nvn_gpu_att){.view=att,.load=NVN_GPU_LOAD_LOAD,.store=NVN_GPU_STORE_STORE};
        dp.depth = (nvn_gpu_att){.view=other,.load=NVN_GPU_LOAD_CLEAR,.store=NVN_GPU_STORE_STORE};
        if (which == C_STENCIL) dp.stencil = dp.depth;
        nvn_gpu_pass_begin(cmd,&dp);
        nvn_gpu_pass_end(cmd);
        dp.depth.load = dp.stencil.load = NVN_GPU_LOAD_LOAD;
        nvn_gpu_pass_begin(cmd,&dp);
        GPU(nvn_gpu_view_create(second,&v,&depth_sample,&err));
    } else {
        begin_pass(cmd,other,NVN_GPU_LOAD_CLEAR);
        nvn_gpu_pass_end(cmd);
        begin_color_pass(cmd,att,which == C_CLEAR_OTHER || mixed ? other : NULL,NVN_GPU_LOAD_LOAD,0);
    }
    if (which == C_ALT) {
        v.set_swizzle = 1;
        v.swz[0] = NVN_TEXTURE_SWIZZLE_R; v.swz[1] = NVN_TEXTURE_SWIZZLE_ZERO;
        v.swz[2] = NVN_TEXTURE_SWIZZLE_B; v.swz[3] = NVN_TEXTURE_SWIZZLE_A;
        GPU(nvn_gpu_view_create(image,&v,&alt,&err));
    }
    nvn_gpu_dyn dyn={0};dyn.nvp=1;dyn.vp[0][2]=dyn.vp[0][3]=4;dyn.vp[0][5]=1;dyn.has_sc=1;dyn.sc[2]=dyn.sc[3]=4;
    nvn_gpu_binding b[3]={{0}};b[0].cls=NVN_GPU_RES_TEX;b[0].u.view=depth ? depth_sample : sample;b[1].ent=1;b[1].cls=NVN_GPU_RES_SAMP;b[1].u.samp=sampler;
    if (mixed) b[2] = (nvn_gpu_binding){.ent=2,.cls=NVN_GPU_RES_TEX,.u.view=other};
    nvn_gpu_draw_args a={0};a.prim=4;a.count=3;a.instances=1;
    const unsigned draws=(which==C_THREE || which==C_ALT)?3:2;
    for(unsigned i=0;i<draws;i++){
        if(i==1&&which==C_BARRIER)nvn_gpu_note_texture_barrier(cmd);
        if (which == C_ALT) b[0].u.view = i == 1 ? alt : sample;
        if (i == 1 && (which == C_CLEAR || which == C_CLEAR_OTHER || which == C_PARTIAL || mixed || depth)) {
            nvn_gpu_clear cl = {.color=which == C_CLEAR_OTHER || mixed ? 1 : 0,
                .color_mask=which == C_PARTIAL ? 1 : 15, .w=which == C_PARTIAL ? 2 : 4, .h=4};
            cl.value.f[3] = 1;
            if (depth) {
                cl.color = -1; cl.depth = which == C_DEPTH; cl.stencil = which == C_STENCIL;
                cl.stencil_mask = 0xff;
            }
            nvn_gpu_clear_rect(cmd,&cl);
        }
        if (i == 1 && which == C_CS) {
            nvn_gpu_pass_end(cmd);
            nvn_gpu_layout_ent e = {.cls=NVN_GPU_RES_IMAGE,.count=1,.access=NVN_GPU_ACC_W,.stages=1u<<NVN_GPU_SH_CS};
            nvn_gpu_layout l = {.ent=&e,.nent=1};
            nvn_gpu_stage_desc cs = {.sh=shader(dir,"write.comp",NVN_GPU_SH_CS,&l)};
            nvn_gpu_pipe compute;
            GPU(nvn_gpu_cpipe_get(&cs,NVN_GPU_PIPE_SYNC,&compute,&err));
            nvn_gpu_binding dest = {.cls=NVN_GPU_RES_IMAGE,.u.view=other};
            nvn_gpu_set_pipe(cmd,compute);
            nvn_gpu_bind(cmd,NVN_GPU_SH_CS,&dest,1);
            nvn_gpu_dispatch(cmd,compute,1,1,1,NULL,0);
            nvn_gpu_shader_release(cs.sh);
            begin_pass(cmd,att,NVN_GPU_LOAD_LOAD);
        }
        if (i == 1 && which >= C_COLLIDE_ONE) {
            const float zero[4] = {0,0,0,1};
            const uint32_t uzero[4] = {0,0,0,1};
            nvn_gpu_pass_end(cmd);
            if (which == C_EVICT_WRITTEN) nvn_gpu_clear_view(cmd, att, zero, uzero, 0);
            // 只写 1 张：A 和快照仍可留在四路桶中。写 4 张：只逐出取样前的记录。
            // 第 5 张逐出了取样后的写；此时 A 若已被逐出，就不能再证明 A 干净。
            unsigned writes = which == C_COLLIDE_ONE ? 1 : which == C_EVICT_OLD ? 4 : 5;
            for (unsigned n = 0; n < writes; n++) {
                nvn_gpu_tex extra;
                nvn_gpu_view view;
                GPU(nvn_gpu_tex_create(&td, &extra, &err));
                GPU(nvn_gpu_view_create(extra, NULL, &view, &err));
                nvn_gpu_clear_view(cmd, view, zero, uzero, 0);
                nvn_gpu_view_release(view);
                nvn_gpu_tex_release(extra);  // 清除命令保活到 fence
            }
            begin_pass(cmd, att, NVN_GPU_LOAD_LOAD);
        }
        if (i == 1 && which == C_LOAD_CLEAR) {
            nvn_gpu_pass_end(cmd);
            begin_color_pass(cmd, att, NULL, NVN_GPU_LOAD_CLEAR, 0);
        }
        if(i==1&&which==C_REPASS){nvn_gpu_pass_end(cmd);begin_pass(cmd,att,NVN_GPU_LOAD_LOAD);}
        if(i==1&&which==C_XCLEAR){const float z[4]={0,0,0,1};const uint32_t zu[4]={0,0,0,1};nvn_gpu_pass_end(cmd);nvn_gpu_clear_view(cmd,att,z,zu,0);begin_pass(cmd,att,NVN_GPU_LOAD_LOAD);}
        nvn_gpu_set_pipe(cmd,pipe);nvn_gpu_set_dyn(cmd,&dyn);nvn_gpu_bind(cmd,NVN_GPU_SH_FS,b,mixed ? 3 : 2);
        nvn_gpu_draw(cmd,&a);
    }
    nvn_gpu_pass_end(cmd);nvn_gpu_copy_tex_buf(cmd,image,0,0,NULL,rb,0,16,64);
    if (mixed) nvn_gpu_copy_tex_buf(cmd,second,0,0,NULL,rb,64,16,64);
    if (alt) nvn_gpu_view_release(alt);
    if (depth_sample) nvn_gpu_view_release(depth_sample);
    nvn_gpu_view_release(other);nvn_gpu_tex_release(second);nvn_gpu_samp_release(sampler);nvn_gpu_view_release(sample);
    GPU(nvn_gpu_cmd_commit(cmd,1,done,NULL,&err));GPU(nvn_gpu_fence_wait(1,S2A_TEST_FENCE_NS,&err));
    REQUIRE(nvn_gpu_fence_failed()==0);REQUIRE(observed_draws==draws+(which==C_CLEAR || which==C_CLEAR_OTHER || which==C_PARTIAL || mixed || depth));   // 通道内清除由后端画一笔整屏三角形（nvn_gpu_clear_rect），也经过 vkCmdDraw
    const unsigned char *bytes=nvn_gpu_buf_cpu(rb);
    // 红通道期望区间（8 位 unorm 取整差 1 以内）：0.25 → 64，0.5 → 127–128，0.75 → 191–192
    unsigned lo=191, hi=192, copies_want=2, begins_want=4;   // 两个初始化 CLEAR，首张快照在物理开遍前拍
    switch (which) {
    case C_REPASS: case C_COLLIDE_ONE: case C_EVICT_OLD:
        lo=127; hi=128; copies_want=1; break;
    case C_BORROW: case C_THREE: case C_CLEAR_OTHER: case C_BAD_CLEAR:
        lo=127; hi=128; copies_want=1; begins_want=3; break;
    case C_CLEAR: case C_DEPTH: lo=63; hi=64; break;
    case C_XCLEAR: case C_EVICT_WRITTEN:
        lo=63; hi=64; break;
    case C_LOAD_CLEAR:
        lo=63; hi=64; begins_want=5; break;   // 第二个逻辑遍必须先清屏、再取源
    case C_MIXED: copies_want=4; break;  // 一图脏，两张都要重拍
    case C_ALT: lo=hi=255; copies_want=3; begins_want=5; break;
    }
    unsigned pixel_bad=0;
    for(unsigned i=0;i<16;i++) {
        int cleared = which == C_PARTIAL && i%4 < 2;
        unsigned min = cleared ? 63 : lo, max = cleared ? 64 : hi;
        if(bytes[i*4]<min||bytes[i*4]>max||bytes[i*4+1]||bytes[i*4+2]||bytes[i*4+3]!=255)pixel_bad++;
        if(mixed && (bytes[64+i*4]<63 || bytes[64+i*4]>64 || bytes[65+i*4] || bytes[66+i*4] || bytes[67+i*4]!=255))pixel_bad++;
    }
    for(unsigned i=mixed?128:64;i<sizeof sentinel;i++)if(bytes[i]!=0xa5)pixel_bad++;
    const unsigned copy_bad=observed_copies!=copies_want,begins_bad=begins!=begins_want,overlap_bad=observed_overlap!=0;
    printf("feedback-bar dq=%d case=%s draws=%u red=%u copies=%u/%u begins=%u/%u live-overlap=%u pixel-bad=%u copy-bad=%u begins-bad=%u overlap-bad=%u\n",
           dq_mode,names[which],draws,bytes[0],observed_copies,copies_want,begins,begins_want,observed_overlap,pixel_bad,copy_bad,begins_bad,overlap_bad);
    failures+=pixel_bad+copy_bad+begins_bad+overlap_bad;
    if (which == C_BAD_CLEAR) {
        GPU(nvn_gpu_cmd_begin(NULL,&cmd,&err));
        begin_pass(cmd,att,NVN_GPU_LOAD_LOAD);
        nvn_gpu_clear invalid = {.color=0,.color_mask=0,.w=4,.h=4};
        nvn_gpu_clear_rect(cmd,&invalid);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_rc rc = nvn_gpu_cmd_commit(cmd,2,NULL,NULL,&err);
        REQUIRE(rc.code == NVN_GPU_E_ARG && strstr(err.why,"clear_rect"));
    }
    nvn_gpu_view_release(att); nvn_gpu_tex_release(image);
    nvn_gpu_buf_release(rb,NULL,NULL);nvn_gpu_shader_release(vs);nvn_gpu_shader_release(fs);GPU(nvn_gpu_close(5000000000ull,&err));
    REQUIRE(observed_early_destroy==0);
}
int main(int argc,char **argv) {
    if(argc!=3 && (argc!=4 || strcmp(argv[3],"--collisions")))return 2;
    setvbuf(stdout,NULL,_IOLBF,0);
    dq_mode=atoi(argv[2]);REQUIRE(dq_mode==0||dq_mode==1);
    observed_on_begin=on_begin;
    struct s2a_vk_device device;char why[256];
    if(s2a_vk_device_create(&device,why,sizeof why)){fprintf(stderr,"%s\n",why);return 2;}
    const int start = argc == 4 ? C_COLLIDE_ONE : 0;
    const int end = argc == 4 ? C_N : C_COLLIDE_ONE;
    for(int c=start;c<end;c++)run_case(&device,argv[1],c);
    REQUIRE(!s2a_vk_device_destroy(&device,1));printf("feedback-bar cases=%u failures=%u\n",ncases,failures);return failures?1:0;
}
