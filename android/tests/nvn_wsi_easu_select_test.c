/* 独立 WSI 选择回归：生产函数原样编译，Vulkan 命令端点替身；不运行驱动。 */
#define _POSIX_C_SOURCE 200809L   /* setenv：Linux 门禁 -std=c11 下 glibc 要这个才声明 */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <vulkan/vulkan_core.h>
struct nvn_gpu_tex_s { uint32_t w,h; VkImage image; VkFormat format; };
struct nvn_gpu_view_s { struct nvn_gpu_tex_s *tex; uint32_t base_level,base_layer; };
struct nvn_gpu_cmd_s { VkCommandBuffer cb; };
struct nvn_gpu_surface_s {
 VkImage images[1],upright,encoded;
 VkExtent2D extent,logical_extent;
 VkFormat format;
 VkColorSpaceKHR color_space;
 VkSurfaceTransformFlagBitsKHR pretransform;
 uint32_t gen;
 uint32_t held,held_sem;
 int color_attachment;
};
typedef struct {struct nvn_gpu_view_s *src;int32_t crop[4],dst[4];uint32_t filter;double at;uint8_t flip_y,_rsv[7];} nvn_gpu_present_desc;
typedef int nvn_gpu_rc;
typedef int nvn_gpu_err;
#define REF_VIEW 1
#define NVN_PLAT_LOG_INFO 1
static int checks,failures,cases,easu_calls,clear_calls,barriers,ca_barriers,blits,copies,refs,logs,tick,clear_at,blit_at,present_at,restore_at,attempt_ok;
static int eligible,single_enabled,single_calls;
static int src_pct=100,fsr_crop[4];
static int upscale_flag=1,fsr_calls,xeg_calls,fsr_ok,xeg_ok,xeg_neural,easu_half;
static VkImageBlit observed_blit;static VkFilter observed_filter;
static const char *label;
#define CHECK(x) do{checks++;if(!(x)){failures++;printf("FAIL %s:%d %s\n",label,__LINE__,#x);}}while(0)
static int nvn_plat_flag(const char *key,int fallback){
 if(!strcmp(key,"nvk_upscale"))return upscale_flag;
 if(!strcmp(key,"nvk_upscale_src_pct"))return src_pct;
 if(!strcmp(key,"nvk_wsi_single_pass"))return single_enabled;
 return fallback;
}
static void nvn_plat_log(int level,const char *cls,const char *text){
 (void)level;(void)cls;
 if(strstr(text,"上屏放大读数：")||strstr(text,"上屏放大：画质提升=")||strstr(text,"上屏放大：交换链带预旋转")||strstr(text,"XEngine 不适用")||strstr(text,"上屏放大：调试只取源"))return;
 CHECK(strstr(text,"回落")!=NULL);logs++;
}
static int easu_eligible(struct nvn_gpu_tex_s *t,VkFormat format){(void)t;(void)format;return eligible;}
static int nvn_gpu_ok(nvn_gpu_rc rc){return rc==0;}
static nvn_gpu_rc wsi_encoded_target(struct nvn_gpu_surface_s *s,nvn_gpu_err *err){
 (void)err;s->encoded=(VkImage)(uintptr_t)3;return 0;
}
static nvn_gpu_rc wsi_prepare_rotation(struct nvn_gpu_surface_s *s,uint32_t idx,nvn_gpu_err *err){
 (void)s;(void)idx;(void)err;CHECK(0);return 1;
}
static void nvn_gpu_cmd_abort(struct nvn_gpu_cmd_s *c){(void)c;CHECK(0);}
static int wsi_compose_rotate(struct nvn_gpu_cmd_s *c,struct nvn_gpu_surface_s *s,uint32_t idx){
 (void)c;(void)s;(void)idx;CHECK(0);return 0;
}
#define wsi_single_fallback(reason,detail) ((void)(reason),(void)(detail))
static int wsi_compose_single_pass(struct nvn_gpu_cmd_s *c,struct nvn_gpu_surface_s *s,uint32_t idx,
                                  const nvn_gpu_present_desc *d,const VkFormatProperties *fp,int encode,uint8_t *hud_slot_out){
 (void)c;(void)s;(void)idx;(void)d;(void)fp;(void)encode;(void)hud_slot_out;single_calls++;present_at=++tick;return 1;
}
// HUD 抓取（backend_vulkan_hud_capture.inc）与空闲信号槽（idle_sig_record）不属于这里要测的选择：HUD 按没开（返回槽 0），空闲槽不录
struct isig_slot {int pending;};
static uint8_t hud_capture_record(struct nvn_gpu_cmd_s *c,struct nvn_gpu_surface_s *s,struct nvn_gpu_tex_s *st,
                                  const nvn_gpu_present_desc *d,const VkFormatProperties *fp,int keep_src_transfer_src){
 (void)c;(void)s;(void)st;(void)d;(void)fp;(void)keep_src_transfer_src;return 0;
}
static void cmd_ref(struct nvn_gpu_cmd_s *c,struct nvn_gpu_view_s *v,int kind){(void)c;(void)v;CHECK(kind==REF_VIEW);refs++;}
static void image_barrier(struct nvn_gpu_cmd_s *c,struct nvn_gpu_tex_s *t,VkImageLayout layout){(void)c;(void)t;if(layout==VK_IMAGE_LAYOUT_GENERAL)restore_at=++tick;else CHECK(layout==VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);}
static void wsi_swap_barrier(VkCommandBuffer cb,VkImage image,VkImageLayout old,VkImageLayout next,VkAccessFlags src,VkAccessFlags dst,VkPipelineStageFlags a,VkPipelineStageFlags b){(void)cb;(void)image;(void)old;(void)src;(void)dst;(void)a;(void)b;barriers++;tick++;if(next==VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)ca_barriers++;if(next==VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)present_at=tick;}
VKAPI_ATTR void VKAPI_CALL vkCmdClearColorImage(VkCommandBuffer c,VkImage i,VkImageLayout l,const VkClearColorValue *v,uint32_t n,const VkImageSubresourceRange *r){(void)c;(void)i;CHECK(l==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);CHECK(v->float32[0]==0&&v->float32[1]==0&&v->float32[2]==0&&v->float32[3]==1);CHECK(n==1&&r->aspectMask==VK_IMAGE_ASPECT_COLOR_BIT);clear_calls++;clear_at=++tick;}
VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage(VkCommandBuffer c,VkImage src,VkImageLayout sl,VkImage dst,VkImageLayout dl,uint32_t n,const VkImageBlit *r,VkFilter filter){(void)c;(void)src;(void)dst;CHECK(sl==VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL&&dl==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL&&n==1);observed_blit=*r;observed_filter=filter;blits++;blit_at=++tick;}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage(VkCommandBuffer c,VkImage src,VkImageLayout sl,VkImage dst,VkImageLayout dl,uint32_t n,const VkImageCopy *r){(void)c;(void)src;(void)dst;CHECK(sl==VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL&&dl==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL&&n==1);CHECK(r->extent.width>0&&r->extent.height>0);copies++;tick++;}
// 帧号条码诊断（nvk_diag_stamp，缺省关）：生产里 wsi_diag_stamp 先判开关、关着什么都不录；这里按缺省关替身
static int wsi_stamp_on(void){return 0;}
static void wsi_diag_stamp(struct nvn_gpu_cmd_s *c,VkImage target,VkExtent2D ext){(void)c;(void)target;(void)ext;}
struct easu_rects;
static VkRect2D wsi_present_scissor(const struct nvn_gpu_surface_s *s,const struct easu_rects *rect){
 (void)rect;return (VkRect2D){{0,0},s->extent};
}
static int easu_compose(struct nvn_gpu_cmd_s *c,VkImage image,VkExtent2D extent,VkExtent2D logical,
                        VkSurfaceTransformFlagBitsKHR transform,VkRect2D scissor,uint32_t level,
                        VkFormat fmt,struct nvn_gpu_view_s *sv,const struct easu_rects *rect,
                        int flip,uint32_t generation,int encode,VkFramebuffer fb_override,int timed,int half);
// FSR（EASU + RCAS 两趟）与 XEngine 的录制在 backend_vulkan_easu.inc；这里只看选择：调了谁、失败往哪回落
static int fsr_compose(struct nvn_gpu_cmd_s *c,VkImage dst,VkExtent2D ext,VkFormat fmt,struct nvn_gpu_view_s *sv,
                       const int32_t crop[4],const int32_t dstrect[4],int flip,uint32_t gen,int encode,float sharp,
                       const VkClearColorValue *border){
 (void)c;(void)dst;(void)ext;(void)fmt;(void)sv;(void)crop;(void)dstrect;(void)flip;(void)gen;(void)encode;(void)border;
 CHECK(sharp>0.19f&&sharp<0.21f);memcpy(fsr_crop,crop,sizeof fsr_crop);fsr_calls++;return fsr_ok;
}
static int xeg_compose(struct nvn_gpu_cmd_s *c,VkImage dst,VkExtent2D ext,VkFormat fmt,struct nvn_gpu_view_s *sv,
                       const int32_t crop[4],const int32_t dstrect[4],float sharp,int neural){
 (void)c;(void)dst;(void)ext;(void)fmt;(void)sv;(void)crop;(void)dstrect;
 CHECK(sharp>0.49f&&sharp<0.51f);xeg_calls++;xeg_neural=neural;return xeg_ok;
}

#include "nvn_wsi_easu_production.inc"
static int easu_compose(struct nvn_gpu_cmd_s *c,VkImage image,VkExtent2D extent,VkExtent2D logical,
                        VkSurfaceTransformFlagBitsKHR transform,VkRect2D scissor,uint32_t level,
                        VkFormat fmt,struct nvn_gpu_view_s *sv,const struct easu_rects *rect,
                        int flip,uint32_t generation,int encode,VkFramebuffer fb_override,int timed,int half){
 (void)c;(void)image;(void)extent;(void)level;(void)fmt;(void)sv;(void)flip;(void)generation;(void)encode;
 (void)logical;(void)transform;(void)scissor;CHECK(fb_override==VK_NULL_HANDLE);CHECK(timed==1);easu_half=half;
 CHECK(rect->sw>0&&rect->sh>0&&rect->dw>0&&rect->dh>0);easu_calls++;return attempt_ok;
}
struct scenario {const char *name;int sw,sh,dw,dh,eligible,succeeds,want_attempt,mip,flip,encode,defaults,linear,invalid,single;};
// 画质提升 → 上屏放大模式（argv：环境值 期望模式 期望缩放拷贝是否最近邻）。环境进程内只读一次，所以每组一个进程。
static int env_case(const char *filter,const char *hq,int want_mode,int want_nearest){
 label=filter;upscale_flag=-1;
 if(strcmp(filter,"-"))setenv("S2A_SCALING_FILTER",filter,1);
 if(strcmp(hq,"-"))setenv("S2A_HIGH_QUALITY",hq,1);
 int m=wsi_upscale_mode();CHECK(m==want_mode);
 nvn_gpu_present_desc d={.filter=1};VkFormatProperties fp={.optimalTilingFeatures=VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT};
 CHECK(wsi_blit_filter(&d,&fp)==(want_nearest?VK_FILTER_NEAREST:VK_FILTER_LINEAR));
 upscale_flag=2;CHECK(wsi_upscale_mode()==2);   // 调试开关设了就以它为准
 printf("ENV filter=%s hq=%s mode=%d checks=%d failures=%d\n",filter,hq,m,checks,failures);return failures?1:0;
}
// 模式 2–4 的选择：直接调 wsi_compose_easu，看调了 FSR / XEngine / EASU 里的哪个、失败往哪回落
struct mode_case {const char *name;int mode,prerot,flip,encode,fsr_ok,xeg_ok,want_er,want_fsr,want_xeg,want_easu,want_neural;};
static void run_mode_cases(void){
 const struct mode_case m[]={
 {"fsr",2,0,0,0,1,0,1,1,0,0,0},
 {"fsr-fails",2,0,0,0,0,0,0,1,0,0,0},
 {"xengine",3,0,0,0,1,1,1,0,1,0,0},
 {"xengine-fails-to-fsr",3,0,0,0,1,0,1,1,1,0,0},
 {"xengine-flip-to-fsr",3,0,1,0,1,1,1,1,0,0,0},
 {"xengine-encode-to-fsr",3,0,0,1,1,1,1,1,0,0,0},
 {"xengine-neural",4,0,0,0,1,1,1,0,1,0,1},
 {"fsr-prerotated-to-easu",2,1,0,0,1,1,1,0,0,1,0},
 {"xengine-prerotated-to-easu",3,1,0,0,1,1,1,0,0,1,0}};
 for(unsigned i=0;i<sizeof m/sizeof m[0];i++){
  const struct mode_case *q=&m[i];label=q->name;cases++;
  fsr_ok=q->fsr_ok;xeg_ok=q->xeg_ok;attempt_ok=1;fsr_calls=xeg_calls=easu_calls=xeg_neural=0;easu_half=-1;
  struct nvn_gpu_tex_s t={.w=64,.h=32,.image=(VkImage)(uintptr_t)1,.format=VK_FORMAT_R8G8B8A8_UNORM};
  struct nvn_gpu_view_s v={.tex=&t};struct nvn_gpu_cmd_s c={0};
  struct nvn_gpu_surface_s s={.images={(VkImage)(uintptr_t)2},.extent={96,48},.logical_extent={96,48},
   .format=VK_FORMAT_R8G8B8A8_UNORM,.gen=1,.color_attachment=1,
   .pretransform=q->prerot?VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
  nvn_gpu_present_desc d={.src=&v,.crop={0,0,64,32},.dst={0,0,96,48},.filter=1,.flip_y=q->flip};
  int er=wsi_compose_easu(&c,&s,0,&d,q->encode,q->mode);
  CHECK(er==q->want_er);CHECK(fsr_calls==q->want_fsr);CHECK(xeg_calls==q->want_xeg);CHECK(easu_calls==q->want_easu);
  if(q->want_xeg)CHECK(xeg_neural==q->want_neural);
  if(q->want_easu)CHECK(easu_half==0);
  printf("MODE %s er=%d fsr=%d xeg=%d easu=%d\n",label,er,fsr_calls,xeg_calls,easu_calls);
 }
 // 走整条上屏选择：调试开关 nvk_upscale=2 → 上屏放大按 FSR，成了就不再缩放拷贝
 label="dispatch-fsr";cases++;upscale_flag=2;eligible=1;single_enabled=0;fsr_ok=1;fsr_calls=blits=0;
 struct nvn_gpu_tex_s t={.w=64,.h=32,.image=(VkImage)(uintptr_t)1,.format=VK_FORMAT_R8G8B8A8_UNORM};
 struct nvn_gpu_view_s v={.tex=&t};struct nvn_gpu_cmd_s c={0};
 struct nvn_gpu_surface_s s={.images={(VkImage)(uintptr_t)2},.extent={96,48},.logical_extent={96,48},
  .format=VK_FORMAT_R8G8B8A8_UNORM,.gen=1,.color_attachment=1,.pretransform=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
 nvn_gpu_present_desc d={.src=&v,.crop={0,0,64,32},.dst={0,0,96,48},.filter=1};
 VkFormatProperties fp={.optimalTilingFeatures=VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT};
 int upscaled=-1;run_present_selection(&c,&s,0,&t,&d,fp,0,0,&upscaled);
 CHECK(upscaled==1);CHECK(fsr_calls==1);CHECK(blits==0);
 printf("MODE dispatch-fsr upscaled=%d fsr=%d blit=%d\n",upscaled,fsr_calls,blits);
 // 调试 nvk_upscale_src_pct：源与目标同尺寸（缺省按「没有放大余量」跳过，返回 -1）；取源 75% → 48x32 的 75% 即 48x24 → 1.33 倍，走 FSR，裁剪框原样交给 FSR
 label="src-pct";cases++;fsr_ok=1;
 struct nvn_gpu_tex_s t2={.w=64,.h=32,.image=(VkImage)(uintptr_t)1,.format=VK_FORMAT_R8G8B8A8_UNORM};
 struct nvn_gpu_view_s v2={.tex=&t2};
 struct nvn_gpu_surface_s s2={.images={(VkImage)(uintptr_t)2},.extent={64,32},.logical_extent={64,32},
  .format=VK_FORMAT_R8G8B8A8_UNORM,.gen=1,.color_attachment=1,.pretransform=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
 nvn_gpu_present_desc d2={.src=&v2,.crop={0,0,0,0},.dst={0,0,64,32},.filter=1};
 src_pct=100;fsr_calls=0;CHECK(wsi_compose_easu(&c,&s2,0,&d2,0,2)==-1);CHECK(fsr_calls==0);
 src_pct=75;fsr_calls=0;memset(fsr_crop,0,sizeof fsr_crop);
 CHECK(wsi_compose_easu(&c,&s2,0,&d2,0,2)==1);CHECK(fsr_calls==1);   // 1 = 已录制（同 fsr 用例）
 CHECK(fsr_crop[0]==0&&fsr_crop[1]==0&&fsr_crop[2]==48&&fsr_crop[3]==24);
 printf("MODE src-pct fsr=%d crop=%dx%d\n",fsr_calls,fsr_crop[2],fsr_crop[3]);
 src_pct=100;upscale_flag=1;
}
int main(int argc,char **argv){
 if(argc==5)return env_case(argv[1],argv[2],atoi(argv[3]),atoi(argv[4]));
 const struct scenario scenarios[]={
 {"same",64,32,64,32,1,1,0,0,0,0,0,1,0,0},
 {"integers-2x3",32,16,64,48,1,1,0,0,0,0,0,1,0,0},
 {"default-full-same",64,32,64,32,1,1,0,0,0,0,1,1,0,0},
 {"mip-flip-encode-same",32,16,32,16,1,1,0,1,1,1,1,1,0,0},
 {"fractional",64,32,96,48,1,1,1,0,0,0,0,1,0,0},
 {"mixed-fractional",64,32,128,48,1,1,1,0,0,0,0,1,0,0},
 {"downscale-preserved",64,32,48,24,1,1,1,0,0,0,0,1,0,0},
 {"fractional-failure",64,32,96,48,1,0,1,0,1,0,0,1,0,0},
 {"fractional-encode-failure",64,32,96,48,1,0,1,0,0,1,0,1,0,0},
 {"not-eligible",64,32,96,48,0,1,0,0,0,0,0,1,0,0},
 {"nearest-fallback",64,32,64,32,1,1,0,0,0,0,0,0,0,0},
 {"ordinary-outside-rect",64,32,96,48,1,0,0,0,0,0,0,1,1,0},
 {"integers-single",32,16,64,48,1,1,0,0,0,1,0,1,0,1},
 {"fractional-failure-bypasses-single",64,32,96,48,1,0,1,0,0,1,0,1,0,1}};
 for(unsigned i=0;i<sizeof scenarios/sizeof scenarios[0];i++){
 const struct scenario *q=&scenarios[i];label=q->name;cases++;
 attempt_ok=q->succeeds;eligible=q->eligible;single_enabled=q->single;
 struct nvn_gpu_tex_s t={.w=(uint32_t)q->sw<<q->mip,.h=(uint32_t)q->sh<<q->mip,
  .image=(VkImage)(uintptr_t)1,.format=VK_FORMAT_R8G8B8A8_UNORM};
 struct nvn_gpu_view_s v={.tex=&t,.base_level=q->mip,.base_layer=2};
 struct nvn_gpu_cmd_s c={0};
 struct nvn_gpu_surface_s s={.images={(VkImage)(uintptr_t)2},.extent={q->dw,q->dh},
  .logical_extent={q->dw,q->dh},.format=VK_FORMAT_R8G8B8A8_UNORM,.gen=1,
  .pretransform=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,.color_attachment=1};
 nvn_gpu_present_desc d={.src=&v,.crop={0,0,q->sw,q->sh},.dst={0,0,q->dw,q->dh},.filter=1,.flip_y=q->flip};
 if(q->invalid)d.crop[0]=1;
 if(q->defaults){memset(d.crop,0,sizeof d.crop);memset(d.dst,0,sizeof d.dst);}
 VkFormatProperties fp={.optimalTilingFeatures=q->linear?VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT:0};
 int success=q->want_attempt&&q->succeeds;
 int failed=(q->want_attempt&&!q->succeeds)||q->invalid;
 int er=0;
 if(q->eligible){
  er=wsi_compose_easu(&c,&s,0,&d,q->encode,1);
  if(success)CHECK(er>0);
  else if(failed)CHECK(er==0);
  else CHECK(er==-1);
 }
 easu_calls=clear_calls=barriers=ca_barriers=blits=copies=refs=logs=tick=clear_at=blit_at=present_at=restore_at=single_calls=0;
 int upscaled=-1;int ok=run_present_selection(&c,&s,0,&t,&d,fp,q->encode,0,&upscaled);
 int want_single=q->single&&!success&&!failed;
 int fallback=!success&&!want_single;
 CHECK(ok==!q->invalid);CHECK(upscaled==success);CHECK(easu_calls==q->want_attempt);
 int provisional=q->want_attempt||q->invalid;
 CHECK(logs==failed);CHECK(ca_barriers==provisional);CHECK(single_calls==want_single);
 CHECK(clear_calls==q->invalid+fallback);CHECK(blits==(fallback&&!q->invalid));CHECK(refs==fallback);
 CHECK(copies==(fallback&&q->encode));CHECK(present_at>0);
 CHECK(barriers==provisional+success+q->invalid+(fallback?(q->encode?5:3):0));
 if(fallback&&!q->invalid){CHECK(clear_at<blit_at&&blit_at<present_at&&present_at<restore_at);
 CHECK(observed_blit.srcSubresource.mipLevel==(uint32_t)q->mip);CHECK(observed_blit.srcSubresource.baseArrayLayer==2);
 CHECK(observed_blit.srcOffsets[0].y==(q->flip?q->sh:0));CHECK(observed_blit.srcOffsets[1].y==(q->flip?0:q->sh));
 CHECK(observed_blit.srcOffsets[1].x==q->sw);CHECK(observed_blit.dstOffsets[1].x==q->dw&&observed_blit.dstOffsets[1].y==q->dh);
 CHECK(observed_filter==(q->linear?VK_FILTER_LINEAR:VK_FILTER_NEAREST));}
 char status[16]="n/a";
 if(q->eligible)snprintf(status,sizeof status,"%d",er);
 printf("CASE %s er=%s attempts=%d clear=%d blit=%d copy=%d failure_log=%d upscaled=%d single=%d\n",
        label,status,easu_calls,clear_calls,blits,copies,logs,upscaled,single_calls);
 }
 run_mode_cases();
 printf("TOTAL cases=%d checks=%d failures=%d\n",cases,checks,failures);return failures?1:0;
}
