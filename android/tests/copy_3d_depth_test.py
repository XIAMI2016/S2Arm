#!/usr/bin/env python3
"""Host contract for production 3D buffer/image copy bounds; Vulkan calls are recorded only."""
from pathlib import Path
import os
import re
import sys
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'android/core-link'))
import link_symbols
src = (root / 'android/native/nvn/backend_vulkan.c').read_text()
match = re.search(r'static void bc_readback\([^;]+\);', src)
if not match:
    raise RuntimeError('production bc_readback declaration not found')
bc_signature = match.group(0)[:-1]
match = re.search(r'static void bc_copy_from_buf\([^;]+\);', src)
if not match:
    raise RuntimeError('production bc_copy_from_buf declaration not found')
bc_upload_signature = match.group(0)[:-1]
d24 = (root / 'android/native/nvn/backend_vulkan_d24_readback.inc').read_text()
match = re.search(r'static void d24_readback_copy\([^)]*\) \{', d24)
if not match:
    raise RuntimeError('production d24_readback_copy definition not found')
d24_readback_signature = match.group(0)
ledger = (root / 'android/native/nvn/backend_vulkan_cold_ledger.inc').read_text()
match = re.search(r'static void cold_note_write\([^)]*\) \{', ledger)
if not match:
    raise RuntimeError('production cold_note_write definition not found')
cold_write_signature = match.group(0)
def function(signature):
    start = src.index(signature)
    brace = src.index('{', start)
    depth, pos = 1, brace + 1
    while depth:
        depth += (src[pos] == '{') - (src[pos] == '}')
        pos += 1
    return src[start:pos]

preamble = r'''
#include <stdint.h>
#include <stdatomic.h>
#define PD_ALL 31u
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <vulkan/vulkan.h>
#include "nvn_backend.h"
#include "nvn_fmt_info.h"
#include "nvn_vk_copy_blocks.h"
#define REF_TEX 1
#define REF_BUF 2
struct nvn_gpu_tex_s { uint32_t w,h,depth,levels,target,layers,samples,format,nvn_format,aspect; VkImage image; void *sparse; int bc_decoded; };   /* bc_decoded：压缩贴图现解；本测试的贴图都不是 */
struct nvn_gpu_buf_s { VkBuffer buffer; uint64_t size; };
struct nvn_gpu_cmd_s { int sticky,recording,pd_reopen_bar,prefrag_war_owed,cs_owed,xfb_want,xfb_active,feedback_on,open_att_n,open_att_frag_dirty,open_att_bloom,gstore_cs_dirty,cold_barriers,in_pass,xfer_dirty,wb_active,tb_active,desw_n,bcb_active; uint32_t pd_begin; VkCommandBuffer cb; };   /* desw_n / bcb_active：批量去交织、BC 解码合批（#3054）——夹具置 0，不走合批 */
static const struct { VkPipeline pipe; } g_d24_readback = {.pipe = VK_NULL_HANDLE};
static struct mock_device { VkPhysicalDeviceFeatures core_features; int transform_feedback_enabled; } dev={.transform_feedback_enabled=1};
static struct { int barrier_opt, tex_upload_pool, xfer_general, cold_enabled, pd_occl_defer, cs_publish_split; struct mock_device *dev; } g = {.barrier_opt=1,.xfer_general=1,.cold_enabled=1,.dev=&dev};
enum { TP_UPLOADS = 0, TP_FULL_BAR = 1, TP_IMG_BAR = 2, TP_COPY_CMD = 3, TP_STAT_N = 4 };
static uint64_t g_tp_stat[TP_STAT_N];
static int copies, bc_calls, bc_upload_calls, xfer_batch_flushes, tex_batch_flushes, tex_batch_records; static VkBufferImageCopy last, staged_read;
static unsigned cold_writes;
static struct {
    nvn_gpu_cmd cmd;
    nvn_gpu_buf buf;
    uint64_t off, bytes;
    unsigned writer;
    int exact;
} last_cold_write;
static int nvn_vk_format_substituted(uint32_t f) { (void)f; return 0; }   /* #398 D24 换 D32：本测试的贴图都不换存储 */
static int rc_is(int got, int expected) { return got == expected; }
static void set_sticky(struct nvn_gpu_cmd_s *c, int rc, const char *why, ...) { (void)why; c->sticky = rc; }
static uint32_t fmt_bpp(uint32_t fmt) { (void)fmt; return 4; }
static int nvn_fmt_expand_target(uint32_t f, uint32_t *target, int *bpp) { (void)f; (void)target; (void)bpp; return 0; }
static int buf_range(struct nvn_gpu_buf_s *b, uint64_t off, uint64_t n) { return off <= b->size && n <= b->size-off; }
static unsigned barriers,images,regions,refs,bad_order;
static VkImageCopy saved[3];
static int pending,frag_pending,reads,mask_error;
static VkPipelineStageFlags seen_dst,seen_src,first_dst,first_src;
static VkAccessFlags seen_access,seen_from;
static _Atomic unsigned g_po_stat[1];
#include "nvn_vk_pass_dep.h"
struct nvn_gpu_pipe_s { int pd_store,pd_prefrag; };
static uint64_t g_pd_bars[3];
static uint32_t pd_get(VkCommandBuffer cb) { (void)cb; return pending; }
static void nvn_unimpl(const char *a,const char *b,void *d) { (void)a;(void)b;(void)d;mask_error++; }
static int pass_reopen(nvn_gpu_cmd c,int occlusion);
static void pd_clear_cmd(nvn_gpu_cmd c) { (void)c; pending=0; }
static void pd_clear_bits(VkCommandBuffer cb, uint32_t mask) { (void)cb; pending&=~mask; frag_pending&=~mask; }
static int pd_can_skip(nvn_gpu_cmd c, const struct nvn_gpu_pipe_s *p, int pay) { (void)c; (void)p; (void)pay; return 0; }
static void pd_stamp(nvn_gpu_cmd c, nvn_gpu_tex t) { (void)c; (void)t; }
static void pd_frag_clear(VkCommandBuffer cb) { (void)cb; frag_pending=0; }
static void open_rd_clear(nvn_gpu_cmd c) { (void)c; reads=0; }
static void mem_barrier(nvn_gpu_cmd c,VkPipelineStageFlags src,VkAccessFlags from,VkPipelineStageFlags dst,VkAccessFlags to) {
    (void)c;
    if (!barriers) { first_dst=dst; first_src=src; }
    if (src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT || from!=VK_ACCESS_MEMORY_WRITE_BIT) mask_error++;
    barriers++;
    seen_src=src; seen_from=from;
    seen_dst=dst;
    seen_access=to;
}

static int g_test_no_xfer_bar;
static unsigned dispatches;
#define mem_barrier_raw mem_barrier
static void open_att_flush(nvn_gpu_cmd c,int reason) { (void)c; (void)reason; }
enum { PO_STAT_FLUSH_OTHER=0 };
static int nvn_vk_format_is_compressed(uint32_t f) { return f == VK_FORMAT_ASTC_8x8_UNORM_BLOCK; }
static int nvn_vk_format_is_depth(uint32_t f) { (void)f; return 0; }
static unsigned edge_barriers;
static int arena_fail;
static struct nvn_gpu_buf_s scratch={.buffer=(VkBuffer)(uintptr_t)3,.size=32+92160};
nvn_gpu_rc nvn_gpu_arena_alloc(nvn_gpu_cmd c, uint64_t bytes, uint32_t align, nvn_gpu_slice *sl, nvn_gpu_err *err) {
    (void)c;
    if (arena_fail || bytes!=92160 || align!=16) {
        *err=(nvn_gpu_err){.rc={NVN_GPU_E_OOM}};
        return err->rc;
    }
    *sl=(nvn_gpu_slice){.buf=&scratch,.off=32};
    return (nvn_gpu_rc){NVN_GPU_OK};
}
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
    VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
    uint32_t ni, const VkImageMemoryBarrier *i) {
    (void)cb; (void)m; (void)i;
    if (copies==1 && src==VK_PIPELINE_STAGE_TRANSFER_BIT && dst==src && !dep && !nm && !ni && nb==1 &&
        b->srcAccessMask==VK_ACCESS_TRANSFER_WRITE_BIT && b->dstAccessMask==VK_ACCESS_TRANSFER_READ_BIT &&
        b->srcQueueFamilyIndex==VK_QUEUE_FAMILY_IGNORED && b->dstQueueFamilyIndex==VK_QUEUE_FAMILY_IGNORED &&
        b->buffer==scratch.buffer && b->offset==32 && b->size==92160) edge_barriers++;
}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage(VkCommandBuffer cb,VkImage src,VkImageLayout sl,VkImage dst,VkImageLayout dl,
                                          uint32_t n,const VkImageCopy *r) {
    (void)cb;
    if (src!=(VkImage)(uintptr_t)1 || dst!=(VkImage)(uintptr_t)2 || sl!=VK_IMAGE_LAYOUT_GENERAL ||
        dl!=VK_IMAGE_LAYOUT_GENERAL || barriers!=2*images+1) bad_order++;
    images++; regions=n;
    if (n==3) memcpy(saved,r,sizeof saved);
}
static void image_barrier(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t, int l) { (void)c; (void)t; (void)l; }
static void *ref_buf, *ref_tex;
static void cmd_ref(struct nvn_gpu_cmd_s *c, void *p, int type) {
    (void)c; refs++;
    if (type == REF_BUF) ref_buf = p;
    if (type == REF_TEX) ref_tex = p;
}
static void xfer_batch_flush(struct nvn_gpu_cmd_s *c) { (void)c; xfer_batch_flushes++; }
static void tex_batch_flush(struct nvn_gpu_cmd_s *c) { (void)c; tex_batch_flushes++; }
static void tex_batch_record(struct nvn_gpu_cmd_s *c, struct nvn_gpu_buf_s *b, struct nvn_gpu_tex_s *t, const VkBufferImageCopy *bc) { (void)c; (void)b; (void)t; (void)bc; tex_batch_records++; }
static int tex_batch_kept;
static void tex_batch_record_kept_tex(struct nvn_gpu_cmd_s *c, struct nvn_gpu_buf_s *b, struct nvn_gpu_tex_s *t, const VkBufferImageCopy *bc) { (void)c; (void)b; (void)t; (void)bc; tex_batch_kept++; }
static void desw_batch_flush(struct nvn_gpu_cmd_s *c) { (void)c; xfer_batch_flushes++; }
static void bc_batch_flush(struct nvn_gpu_cmd_s *c) { (void)c; xfer_batch_flushes++; }
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout layout, uint32_t n, const VkBufferImageCopy *r) { (void)cb; (void)b; (void)i; (void)layout; (void)n; copies++; last=*r; }
VKAPI_ATTR void VKAPI_CALL vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage i, VkImageLayout layout, VkBuffer b, uint32_t n, const VkBufferImageCopy *r) { (void)cb; (void)i; (void)layout; (void)b; (void)n; copies++; last=staged_read=*r; }
'''
# This test does not implement BC shadow readback; fail closed if it is reached.
bc_stub = bc_signature + r''' {
    (void)c; (void)t; (void)level; (void)layer; (void)r; (void)b; (void)off; (void)row_bytes; (void)image_bytes;
    bc_calls++; set_sticky(c, NVN_GPU_E_UNSUPPORTED, "BC readback not implemented by bounds fixture");
}
'''
# The new decoded-BC upload path is outside this bounds fixture too.
bc_upload_stub = bc_upload_signature + r''' {
    (void)c; (void)t; (void)level; (void)layer; (void)r; (void)b; (void)off; (void)row_bytes; (void)image_bytes;
    bc_upload_calls++; set_sticky(c, NVN_GPU_E_UNSUPPORTED, "BC upload not implemented by bounds fixture");
}
'''
# 夹具覆盖原生拷贝的深度边界，替换存储的转换由独立 Vulkan 用例覆盖。
d24_readback_stub = d24_readback_signature + r'''
    (void)t; (void)level; (void)layer; (void)region; (void)dst;
    (void)dst_off; (void)row; (void)image_bytes;
    set_sticky(c, NVN_GPU_E_UNSUPPORTED, "D24 conversion not implemented by bounds fixture");
}
'''
# Record production's handoff to the write ledger at the fixture boundary.
cold_write_stub = cold_write_signature + r'''
    cold_writes++;
    last_cold_write.cmd = c;
    last_cold_write.buf = buf;
    last_cold_write.off = off;
    last_cold_write.bytes = bytes;
    last_cold_write.writer = writer;
    last_cold_write.exact = exact;
}
'''
# #1581 K：一个拷贝区域只取一个面——面选择（copy_face_aspect）与 copy_buf_tex_impl 的 face / source_ready 取值在函数外，一起切出来
match = re.search(r'enum \{ COPY_FACE_DEFAULT[^}]*\};', src)
if not match:
    raise RuntimeError('production COPY_FACE_* enum not found')
face_enum = match.group(0)
match = re.search(r'enum \{ COPY_SRC_GPU[^}]*\};', src)
if not match:
    raise RuntimeError('production COPY_SRC_* enum not found')
src_enum = match.group(0)
mask_start = src.index('enum {\n    BAR_ATTACH =')
masks = src[mask_start:src.index('};', mask_start) + 2] + '\n'
production = masks + face_enum + '\n' + src_enum + '\n' + '\n'.join(function(x) for x in (
    'static VkImageAspectFlags copy_face_aspect(',
    'static const char *readback_refusal(',   # copy_tex_buf 先问它拒不拒收（展开格式 / 替换存储，#1715）；与 NVN_GPU_FMT_READBACK 同一个判断
    'static void copy_region_block_clamp(', 'static int copy_region(', 'static int check_copy_params(',   # block_clamp：#697 小 mip 整块区域裁边，copy_region 调它
    'static int bc_3d_layer_as_slice(',   # #3345：3D 现解贴图的 layer → 切片号，copy_buf_tex_impl 的现解分支调它
    'static void scoped_barrier(', 'static void full_barrier(', 'static void transfer_begin(', 'static void transfer_image_end(',
    'void nvn_gpu_barrier(',
    'static VkPipelineStageFlags pd_prefrag_stages(', 'static VkPipelineStageFlags pd_src_stages(',
    'static void prefrag_order(', 'void nvn_gpu_compute_to_graphics(', 'static void pd_vertex_barrier(', 'static void pd_pass_begin(', 'static int pd_draw_check(',
    'static VkImageLayout xfer_layout(', 'static void xfer_images_begin(', 'static void xfer_images_end(',
    'static VkExtent2D copy_mip_size(', 'static int copy_edge_region_matches(', 'static void copy_tex_blocks(',
    'static void copy_tex_region(', 'void nvn_gpu_copy_tex(',
    'int nvn_gpu_tex_copy_storage(',
    'static void copy_buf_tex_impl(', 'void nvn_gpu_copy_buf_tex(', 'void nvn_gpu_copy_tex_buf('))   # copy_buf_tex_impl：#422 起 nvn_gpu_copy_buf_tex 是它的薄壳
# 保留派发的空操作检查、批次刷新和派发前的生产屏障，仅略去管线绑定和时间戳等录制细节。
dispatch = function('void nvn_gpu_dispatch(')
production += (dispatch[:dispatch.index('    es_reset(c);')] +
               dispatch[dispatch.index('    const uint8_t had_xfer_bar'):dispatch.index('    const int rec_ts')] +
               '    (void)ph; (void)off; dispatches++;\n}\n')
main = r'''
static int reopens;
static int pass_reopen(nvn_gpu_cmd c,int occlusion) {
    reopens++;
    pd_pass_begin(c,occlusion);
    return 1;
}
static int check_order(int writer,int xfb) {
    struct nvn_gpu_cmd_s c={.feedback_on=1};
    struct nvn_gpu_pipe_s p={.pd_store=writer,.pd_prefrag=1};
    pending=frag_pending=barriers=mask_error=reopens=0;
    nvn_gpu_barrier(&c,NVN_BARRIER_ORDER_PRIMITIVES_BIT);
    c.xfb_want=xfb;
    pd_pass_begin(&c,0);
    if (!pd_draw_check(&c,&p)) return 1;
    if (!writer && !xfb) {
        if (barriers!=1 || reopens) { fprintf(stderr,"FAIL read-only VS paid WAR\n"); return 1; }
        return 0;
    }
    const VkPipelineStageFlags stages=VK_PIPELINE_STAGE_VERTEX_INPUT_BIT|VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT|
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
    if (barriers!=2 || reopens!=!xfb || seen_dst!=stages || seen_src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
        seen_from!=(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT) || c.prefrag_war_owed ||
        !pd_draw_check(&c,&p) || barriers!=2) {
        fprintf(stderr,"FAIL prefrag WAR writer=%d xfb=%d barriers=%u reopens=%d\n",writer,xfb,barriers,reopens);
        return 1;
    }
    return 0;
}
static int check_scope(unsigned bits, VkPipelineStageFlags dst, int mode) {
    struct nvn_gpu_cmd_s c={.recording=1,.open_att_n=1,.open_att_bloom=1,.open_att_frag_dirty=1,.xfer_dirty=1,.gstore_cs_dirty=1};
    pending=frag_pending=reads=1;
    barriers=mask_error=0;
    if (mode==1) xfer_images_begin(&c,NULL,NULL,1);
    else if (mode==2) xfer_images_end(&c,NULL,NULL);
    else nvn_gpu_barrier(&c,bits);
    int full=dst==VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    int xfer=dst==VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkAccessFlags want=xfer?VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT:
                            VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    if (barriers!=1 || mask_error || seen_dst!=dst || seen_access!=want ||
        c.cold_barriers!=full || pending!=!full || frag_pending!=xfer || c.open_att_frag_dirty!=xfer || reads!=xfer ||
        c.xfer_dirty!=!full || c.gstore_cs_dirty!=!full ||
        c.open_att_n!=(!full && mode!=2) || c.open_att_bloom!=c.open_att_n) {
        fprintf(stderr,"FAIL scope mode=%d bits=%#x dst=%#x expected=%#x pending=%d frag=%d reads=%d xfer=%d gs=%d open=%d\n",
                mode,bits,seen_dst,dst,pending,frag_pending,reads,c.xfer_dirty,c.gstore_cs_dirty,c.open_att_n);
        return 1;
    }
    return 0;
}
static int check_settle(void) {
    struct nvn_gpu_cmd_s c={.feedback_on=1};
    // 已有计算→图形依赖的源只含计算，不应在没覆盖片元读取时把欠账清掉。
    nvn_gpu_barrier(&c,NVN_BARRIER_ORDER_PRIMITIVES_BIT);
    nvn_gpu_compute_to_graphics(&c);
    if (c.prefrag_war_owed || seen_src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
        !(seen_from&VK_ACCESS_MEMORY_READ_BIT) || !(seen_dst&VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) ||
        !(seen_dst&VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT)) {
        fprintf(stderr,"FAIL compute publication missed earlier reads\n"); return 1;
    }
    nvn_gpu_barrier(&c,NVN_BARRIER_ORDER_PRIMITIVES_BIT);
    nvn_gpu_barrier(&c,NVN_BARRIER_INVALIDATE_SHADER_BIT);
    if (c.prefrag_war_owed) { fprintf(stderr,"FAIL full barrier still owes WAR\n"); return 1; }
    // 命令缓冲切段后不继承上一段的 owed，段首已有的 PD_ALL 屏障要覆盖 XFB。
    for (int enabled=0;enabled<=1;enabled++) {
        dev.transform_feedback_enabled=enabled;
        pending=PD_ALL;
        barriers=0;
        pd_pass_begin(&c,0);
        if (barriers!=1 || seen_src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
            !!(seen_dst&VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT)!=enabled) {
            fprintf(stderr,"FAIL segment XFB enabled=%d\n",enabled); return 1;
        }
    }
    return 0;
}
static int check_dispatch(int full, int dirty) {
    struct nvn_gpu_cmd_s c={.recording=1,.feedback_on=1};
    const VkPipelineStageFlags cs=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    dispatches=barriers=mask_error=0;
    nvn_gpu_barrier(&c,NVN_BARRIER_ORDER_PRIMITIVES_BIT);
    if (full) nvn_gpu_barrier(&c,NVN_BARRIER_INVALIDATE_SHADER_BIT);
    c.xfer_dirty=c.gstore_cs_dirty=dirty;
    unsigned before=barriers;
    nvn_gpu_dispatch(&c,NULL,0,1,1,NULL,0);
    if (barriers!=before || dispatches) return 1;
    nvn_gpu_dispatch(&c,NULL,1,1,1,NULL,0);
    nvn_gpu_dispatch(&c,NULL,1,1,1,NULL,0);
    const int pay=g.barrier_opt && !full;
    if (mask_error || dispatches!=2 || barriers!=before+pay || c.cs_owed || c.xfer_dirty || c.gstore_cs_dirty ||
        c.prefrag_war_owed!=pay || seen_dst!=(pay?cs:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) ||
        seen_access!=(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT)) {
        fprintf(stderr,"FAIL dispatch opt=%d full=%d dirty=%d extra=%u dst=%#x\n",
                g.barrier_opt,full,dirty,barriers-before,seen_dst); return 1;
    }
    return 0;
}
// 传输到计算仅清本次派发所欠的写，图形、片元和 WAR 仍欠。混合时须一并覆盖存储和变换反馈。
static int check_xfer_dispatch(int store, int xfb) {
    struct nvn_gpu_cmd_s c={.recording=1,.xfer_dirty=1,.gstore_cs_dirty=store,.prefrag_war_owed=1};
    dev.transform_feedback_enabled=xfb;
    pending=frag_pending=PD_ALL;
    barriers=dispatches=0;
    nvn_gpu_dispatch(&c,NULL,1,1,1,NULL,0);
    nvn_gpu_dispatch(&c,NULL,1,1,1,NULL,0);
    VkPipelineStageFlags src=VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkAccessFlags access=VK_ACCESS_TRANSFER_WRITE_BIT;
    if(store){src|=VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;access|=VK_ACCESS_SHADER_WRITE_BIT;}
    if(store && xfb){
        src|=VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT;
        access|=VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT|VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;
    }
    if (!g.barrier_opt) {src=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;access=VK_ACCESS_MEMORY_WRITE_BIT;}
    if (dispatches!=2 || barriers!=1 || c.xfer_dirty || c.gstore_cs_dirty ||
        seen_src!=src || seen_from!=access ||
        seen_dst!=(g.barrier_opt ? BAR_DISPATCH : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) ||
        seen_access!=(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT) ||
        pending!=(int)(g.barrier_opt?PD_ALL:0u) || frag_pending!=pending ||
        c.prefrag_war_owed!=g.barrier_opt || c.cold_barriers!=!g.barrier_opt) {
        fprintf(stderr,"FAIL transfer dispatch opt=%d store=%d xfb=%d stages=%#x->%#x pd=%d/%d\n",
                g.barrier_opt,store,xfb,seen_src,seen_dst,pending,frag_pending);
        return 1;
    }
    return 0;
}
static int check_publish(void) {
    struct nvn_gpu_cmd_s c={.xfer_dirty=1,.open_att_n=1};
    g.cs_publish_split=1;
    pending=frag_pending=NVK_PD_W_ATTACH|NVK_PD_W_XFER|NVK_PD_W_XFER_IMG|NVK_PD_W_COMPUTE;
    barriers=0;
    nvn_gpu_barrier(&c,0x3b);
    g.cs_publish_split=0;
    if (barriers!=2 || first_src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
        first_dst!=(BAR_FRAG|VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT) ||
        seen_src!=(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT) ||
        seen_dst!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT || seen_from!=VK_ACCESS_MEMORY_WRITE_BIT ||
        seen_access!=(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT) ||
        pending!=NVK_PD_W_ATTACH || frag_pending || !c.cs_owed || !c.prefrag_war_owed ||
        c.xfer_dirty || !c.open_att_n || c.cold_barriers) {
        fprintf(stderr,"FAIL publish barriers=%u pending=%#x cs_owed=%d\n",barriers,pending,c.cs_owed);
        return 1;
    }
    for (int i=0; i<7; ++i) {
        struct nvn_gpu_cmd_s guard={.in_pass=i==0,.gstore_cs_dirty=i==1,.xfb_active=i==3,.xfb_want=i==4};
        pending=frag_pending=i==2 ? NVK_PD_W_GSTORE : 0;
        barriers=0; g.cs_publish_split=1; g.barrier_opt=i!=5;
        nvn_gpu_barrier(&guard,i==6 ? 0x132 : 0x32);
        g.cs_publish_split=0; g.barrier_opt=1;
        if (barriers!=1 || seen_src!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
            seen_dst!=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT || !guard.cold_barriers || guard.cs_owed) {
            fprintf(stderr,"FAIL publish fallback guard=%d\n",i);
            return 1;
        }
    }
    return 0;
}
static int check_scopes(void) {
    const VkPipelineStageFlags frag=VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT|VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|
        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkPipelineStageFlags all=VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    int errors=check_scope(0,VK_PIPELINE_STAGE_TRANSFER_BIT,1);
    errors+=check_scope(0,frag|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,2);
    errors+=check_scope(NVN_BARRIER_ORDER_PRIMITIVES_BIT,frag,0);
    errors+=check_scope(NVN_BARRIER_ORDER_FRAGMENTS_BIT,frag,0);
    errors+=check_scope(NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT|NVN_BARRIER_INVALIDATE_TEXTURE_BIT,frag,0);
    errors+=check_scope(NVN_BARRIER_ORDER_INDIRECT_DATA_BIT|NVN_BARRIER_ORDER_PRIMITIVES_BIT,
                        frag|VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,0);
    errors+=check_scope(NVN_BARRIER_INVALIDATE_SHADER_BIT|NVN_BARRIER_ORDER_FRAGMENTS_BIT,all,0);
    errors+=check_scope(0,all,0);
    errors+=check_scope(0x100,all,0);
    errors+=check_dispatch(0,0);
    errors+=check_dispatch(0,1);
    errors+=check_dispatch(1,0);
    errors+=check_xfer_dispatch(0,0);
    errors+=check_xfer_dispatch(1,0);
    errors+=check_xfer_dispatch(1,1);
    g.barrier_opt=0;
    errors+=check_scope(0,all,1);
    errors+=check_scope(0,all,2);
    errors+=check_scope(NVN_BARRIER_ORDER_PRIMITIVES_BIT,all,0);
    errors+=check_dispatch(0,0);
    errors+=check_xfer_dispatch(1,1);
    g.barrier_opt=1;
    return errors;
}
static int check_storage(int volume) {
    struct nvn_gpu_tex_s a={.w=9,.h=3,.depth=volume?5:1,.levels=3,.layers=volume?1:6,.samples=1,
        .target=volume?NVN_TEXTURE_TARGET_3D:NVN_TEXTURE_TARGET_2D_ARRAY,.aspect=VK_IMAGE_ASPECT_COLOR_BIT,
        .format=VK_FORMAT_R8G8B8A8_UNORM,.image=(VkImage)(uintptr_t)1};
    struct nvn_gpu_tex_s b=a;
    b.image=(VkImage)(uintptr_t)2;
    struct nvn_gpu_cmd_s c={.recording=1};
    barriers=images=refs=bad_order=0;
    b.w++;
    if (nvn_gpu_tex_copy_storage(&c,&a,&b) || images || barriers) return 1;
    b.w--;
    if (!g.barrier_opt) {
        unsigned n=a.levels*a.layers;
        if (!nvn_gpu_tex_copy_storage(&c,&a,&b) || images!=n || barriers!=2*n || refs!=2*n || bad_order || regions!=1) {
            fprintf(stderr,"FAIL disabled: expected %u separate copies, got %u\n", n,images);
            return 1;
        }
        return 0;
    }
    if (!nvn_gpu_tex_copy_storage(&c,&a,&b) || images!=1 || barriers!=2 || refs!=2 || bad_order || regions!=3) {
        fprintf(stderr,"FAIL storage volume=%d: expected 1 copy, 2 barriers, 2 refs, 3 regions; got %u/%u/%u/%u\n",
                volume,images,barriers,refs,regions);
        return 1;
    }
    const uint32_t widths[]={9,4,2}, heights[]={3,1,1}, depths[]={5,2,1};
    for (unsigned i=0;i<3;i++) {
        const VkImageCopy *r=&saved[i];
        if (r->srcSubresource.aspectMask!=VK_IMAGE_ASPECT_COLOR_BIT || r->srcSubresource.mipLevel!=i ||
            r->srcSubresource.baseArrayLayer || r->srcSubresource.layerCount!=a.layers ||
            memcmp(&r->srcSubresource,&r->dstSubresource,sizeof r->srcSubresource) ||
            r->extent.width!=widths[i] || r->extent.height!=heights[i] || r->extent.depth!=(volume?depths[i]:1)) {
            fprintf(stderr,"FAIL storage subresource %u\n",i); return 1;
        }
    }
    return 0;
}
static int check_edge(void) {
    struct nvn_gpu_tex_s a={.w=1020,.h=358,.depth=1,.levels=1,.layers=4,.samples=1,
        .target=NVN_TEXTURE_TARGET_2D_ARRAY,.aspect=VK_IMAGE_ASPECT_COLOR_BIT,.nvn_format=NVN_FORMAT_RGBA_ASTC_8x8,
        .format=VK_FORMAT_ASTC_8x8_UNORM_BLOCK,.image=(VkImage)(uintptr_t)1};
    struct nvn_gpu_tex_s b=a;
    b.w=b.h=8192; b.levels=4; b.image=(VkImage)(uintptr_t)2;
    struct nvn_gpu_cmd_s c={.recording=1};
    NVNcopyRegion r={0,0,0,1020,358,1};
    barriers=copies=images=refs=0;
    nvn_gpu_copy_tex(&c,&a,0,1,NULL,&b,3,2,&r);
    if (c.sticky || images || copies!=2 || refs!=2 || edge_barriers!=1 || barriers!=2 ||
        staged_read.bufferOffset!=32 || last.bufferOffset!=32 || staged_read.bufferRowLength!=1024 ||
        last.bufferRowLength!=1024 || staged_read.bufferImageHeight!=360 || last.bufferImageHeight!=360 ||
        staged_read.imageExtent.width!=1020 ||
        staged_read.imageExtent.height!=358 || staged_read.imageSubresource.baseArrayLayer!=1 ||
        last.imageExtent.width!=1024 || last.imageExtent.height!=360 ||
        last.imageSubresource.mipLevel!=3 || last.imageSubresource.baseArrayLayer!=2) {
        fprintf(stderr,"FAIL ASTC edge 1020x358 -> mip 3: sticky=%d image=%u buffer=%d\n",c.sticky,images,copies);
        return 1;
    }
    barriers=copies=refs=edge_barriers=0;
    nvn_gpu_copy_tex(&c,&b,3,2,&r,&a,0,1,NULL);
    if (c.sticky || images || copies!=2 || refs!=2 || edge_barriers!=1 || barriers!=2 ||
        staged_read.imageExtent.width!=1024 || staged_read.imageExtent.height!=360 ||
        last.imageExtent.width!=1020 || last.imageExtent.height!=358) {
        fprintf(stderr,"FAIL ASTC reverse edge\n"); return 1;
    }
    // 同样 128×45 块：3D 一次搬 3 片，每片高 15 块；cube 的面号仍是数组层。
    struct nvn_gpu_tex_s vol=a, out=b;
    vol.target=out.target=NVN_TEXTURE_TARGET_3D;
    vol.layers=out.layers=1; vol.depth=4; vol.h=118; out.depth=5;
    NVNcopyRegion slice={.zoffset=1,.depth=3}, target={0,0,2,1020,118,3};
    barriers=copies=refs=edge_barriers=0;
    nvn_gpu_copy_tex(&c,&vol,0,0,&slice,&out,0,0,&target);
    if (c.sticky || copies!=2 || edge_barriers!=1 || staged_read.imageOffset.z!=1 ||
        staged_read.imageExtent.depth!=3 || last.imageOffset.z!=2 || last.imageExtent.depth!=3 ||
        last.bufferImageHeight!=120 || last.imageExtent.height!=120 || last.imageSubresource.layerCount!=1) {
        fprintf(stderr,"FAIL ASTC volume edge\n"); return 1;
    }
    vol.target=out.target=NVN_TEXTURE_TARGET_CUBEMAP;
    vol.layers=out.layers=6; vol.depth=out.depth=1; vol.h=vol.w;
    NVNcopyRegion face={0,0,0,1020,360,1};
    barriers=copies=refs=edge_barriers=0;
    nvn_gpu_copy_tex(&c,&vol,0,5,&face,&out,3,4,&face);
    if (c.sticky || copies!=2 || edge_barriers!=1 || staged_read.imageSubresource.baseArrayLayer!=5 ||
        last.imageSubresource.baseArrayLayer!=4 || last.imageExtent.depth!=1 || last.imageSubresource.layerCount!=1) {
        fprintf(stderr,"FAIL ASTC cube edge\n"); return 1;
    }
    for (int k=0;k<7;k++) {
        struct nvn_gpu_tex_s dst=b;
        NVNcopyRegion src_region=r;
        if (k==0) dst.format=VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
        if (k==1) dst.layers=2;
        if (k==2) src_region.depth=2;
        if (k==3) src_region.width=1024;  // 不能把裁边后的源当成单端贴边
        if (k==4) scratch.size--;
        arena_fail=k==5;
        if (k==6) dst.samples=4;
        barriers=copies=refs=edge_barriers=0; c.sticky=NVN_GPU_OK;
        nvn_gpu_copy_tex(&c,&a,0,1,&src_region,&dst,3,2,&r);
        if (k==4) scratch.size++;
        if (c.sticky!=(arena_fail?NVN_GPU_E_OOM:NVN_GPU_E_ARG) || copies || images || refs || barriers || edge_barriers) {
            fprintf(stderr,"FAIL ASTC reject %d sticky=%d\n",k,c.sticky); return 1;
        }
    }
    arena_fail=0;
    puts("PASS ASTC edge 1020x358 <-> mip 3: 92160 bytes, transfer barrier, array, 3D, cube and rejects");
    return 0;
}
static int check_copy_refs(int source, int pool) {
    struct nvn_gpu_tex_s t = {.w=4,.h=4,.depth=1,.levels=1,.target=NVN_TEXTURE_TARGET_2D,.layers=1};
    struct nvn_gpu_buf_s b = {.size=64};
    struct nvn_gpu_cmd_s c = {0};
    const int held = source == COPY_SRC_DESWIZZLE_BATCH;
    const int pooled = pool && (held || source == COPY_SRC_HOST_UPLOAD);
    g.tex_upload_pool = pool;
    refs = copies = tex_batch_records = tex_batch_kept = 0;
    ref_buf = ref_tex = NULL;
    copy_buf_tex_impl(&c, &b, 0, 16, 64, &t, 0, 0, NULL, COPY_FACE_DEFAULT, source);
    g.tex_upload_pool = 0;
    if (c.sticky || copies != !pooled || tex_batch_records != (pooled && !held) || tex_batch_kept != (pooled && held) ||
        (pooled ? refs != 0 : (refs != (held ? 1u : 2u) || ref_buf != &b || ref_tex != (held ? NULL : &t)))) {
        fprintf(stderr, "FAIL copy refs source=%d pool=%d refs=%u copies=%d batched=%d kept=%d\n",
                source, pool, refs, copies, tex_batch_records, tex_batch_kept);
        return 1;
    }
    return 0;
}
static int check_case(int direction, unsigned layer, const NVNcopyRegion *region, int expected, const char *name) {
    struct nvn_gpu_tex_s t = {.w=4,.h=4,.depth=4,.levels=3,.target=NVN_TEXTURE_TARGET_3D,.layers=1};
    struct nvn_gpu_buf_s b = {.size=128}; struct nvn_gpu_cmd_s c = {0};
    copies = 0; cold_writes = 0; xfer_batch_flushes = 0; tex_batch_flushes = 0; tex_batch_records = 0; memset(&last, 0, sizeof last);
    if (direction == 0) nvn_gpu_copy_buf_tex(&c, &b, 4, 8, 32, &t, 1, layer, region);
    else nvn_gpu_copy_tex_buf(&c, &t, 1, layer, region, &b, 4, 8, 32);
    if (xfer_batch_flushes != 0 || tex_batch_flushes != 0 || tex_batch_records != 0) {
        fprintf(stderr, "%s direction=%d: unexpected batch activity xfer=%d tex_flushes=%d tex_records=%d\n", name, direction, xfer_batch_flushes, tex_batch_flushes, tex_batch_records); return 1;
    }
    if (expected) {
        if (c.sticky != NVN_GPU_OK || copies != 1 || last.imageOffset.z != (int)layer ||
            last.imageExtent.width != 2 || last.imageExtent.height != 2 ||
            last.imageExtent.depth != (uint32_t)(region && region->depth > 0 ? region->depth : 1)) {
            fprintf(stderr, "%s direction=%d: expected valid copy, sticky=%d calls=%d\n", name, direction, c.sticky, copies); return 1;
        }
    } else if (c.sticky != NVN_GPU_E_ARG || copies != 0) {
        fprintf(stderr, "%s direction=%d: expected E_ARG and no Vulkan copy, sticky=%d calls=%d\n", name, direction, c.sticky, copies); return 1;
    }
    unsigned expected_writes = expected && direction == 1;
    if (cold_writes != expected_writes ||
        (expected_writes && (last_cold_write.cmd != &c || last_cold_write.buf != &b ||
         last_cold_write.off != 4 || last_cold_write.bytes != 32 ||
         last_cold_write.writer != 0 || last_cold_write.exact))) {
        fprintf(stderr, "%s direction=%d: copy write ledger does not match the destination span\n", name, direction); return 1;
    }
    return 0;
}
int main(void) {
    NVNcopyRegion two_slices = {.depth=2}; int errors = 0;
    for (int pool=0; pool<2; pool++) {
        errors += check_copy_refs(COPY_SRC_GPU, pool);
        errors += check_copy_refs(COPY_SRC_HOST_UPLOAD, pool);
        errors += check_copy_refs(COPY_SRC_DESWIZZLE, pool);
        errors += check_copy_refs(COPY_SRC_DESWIZZLE_BATCH, pool);
    }
    for (int dir=0; dir<2; dir++) {
        errors += check_case(dir, 1, NULL, 1, "last mip slice");
        errors += check_case(dir, 2, NULL, 0, "slice beyond mip");
        errors += check_case(dir, 0, &two_slices, 1, "two slices end at mip limit");
        errors += check_case(dir, 1, &two_slices, 0, "depth crosses mip limit");
    }
    struct nvn_gpu_tex_s bc = {.w=4,.h=4,.depth=4,.levels=3,.target=NVN_TEXTURE_TARGET_3D,.layers=1,.bc_decoded=1};
    struct nvn_gpu_buf_s b = {.size=128}; struct nvn_gpu_cmd_s c = {0}; copies=0; bc_calls=0;
    nvn_gpu_copy_tex_buf(&c, &bc, 1, 0, NULL, &b, 0, 8, 32);
    if (bc_calls != 1 || copies || c.sticky != NVN_GPU_E_UNSUPPORTED) {
        fprintf(stderr,"FAIL BC boundary must report unsupported without a Vulkan copy\n"); errors++;
    }
    c.sticky=NVN_GPU_OK; copies=0; bc_upload_calls=0;
    nvn_gpu_copy_buf_tex(&c, &b, 0, 8, 32, &bc, 1, 0, NULL);
    if (bc_upload_calls != 1 || copies || c.sticky != NVN_GPU_E_UNSUPPORTED) {
        fprintf(stderr,"FAIL BC upload boundary must report unsupported without a Vulkan copy\n"); errors++;
    }
    errors += check_publish(); errors += check_scopes(); errors += check_settle();
    errors += check_order(1,0); errors += check_order(0,1); errors += check_order(0,0);
    errors += check_storage(0); errors += check_storage(1);
    g.barrier_opt=0; errors += check_storage(0); errors += check_storage(1); g.barrier_opt=1;
    errors += check_edge();
    if (errors) return 1;
    puts("PASS barrier scopes, dispatch, opt=0, VS/XFB WAR and read-only VS control");
    puts("Storage mip/layer regions and 3D copy mip depth bounds: both directions, valid controls and BC boundaries passed"); return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='copy-3d-depth-') as path:
    d = Path(path)
    ndk = link_symbols.find_ndk()
    if ndk is None: raise RuntimeError('NDK 29 headers required')
    host = 'darwin-x86_64' if sys.platform == 'darwin' else 'linux-x86_64'
    sysinc = ndk / 'toolchains/llvm/prebuilt' / host / 'sysroot/usr/include'
    inc = d / 'include'; inc.mkdir()
    for name in ('vulkan', 'vk_video'):
        if (sysinc / name).exists(): (inc / name).symlink_to(sysinc / name)
    def run(name, stub, body, expected=None):
        c_file = d / (name + '.c'); exe = d / name
        c_file.write_text(preamble + stub + bc_upload_stub + d24_readback_stub + cold_write_stub + body + main)
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-I' + str(inc), '-I' + str(root/'android/native/nvn'), '-I' + str(root/'graphics/nvn/gfx/nvn'),
                        '-I' + str(root/'graphics/nvn/gfx/nvn/include'),
                        str(c_file), '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        output = result.stdout + result.stderr
        if expected is None:
            if result.returncode: raise RuntimeError('positive behavior failed: ' + output)
            print(output, end='')
        elif result.returncode != 1 or expected not in output:
            raise RuntimeError(name + ': mutation did not fail expected assertion: ' + output)
        else:
            print(name + ': expected assertion failure: ' + expected)
    run('positive', bc_stub, production)
    original = 'set_sticky(c, NVN_GPU_E_UNSUPPORTED, "BC readback not implemented by bounds fixture");'
    assert bc_stub.count(original) == 1
    run('withdraw-bc-error', bc_stub.replace(original, '(void)c;'), production,
        'FAIL BC boundary must report unsupported without a Vulkan copy')
    original = 'if (off->z < 0 || (uint32_t)off->z >= d || ext->depth > d - (uint32_t)off->z) return -1;'
    assert production.count(original) == 1
    run('withdraw-depth-bounds', bc_stub, production.replace(original, 'if (0 && (off->z < 0 || (uint32_t)off->z >= d || ext->depth > d - (uint32_t)off->z)) return -1;'),
        'expected E_ARG and no Vulkan copy')
    original = 'cold_note_write(c, b, off, image_bytes, 0, 0);'
    assert production.count(original) == 1
    run('move-ledger-span', bc_stub, production.replace(original, 'cold_note_write(c, b, off + 4, image_bytes, 0, 0);'),
        'copy write ledger does not match the destination span')
    original = 'src->aspect, level, 0, src->layers'
    assert production.count(original) == 1
    run('drop-array-layers', bc_stub, production.replace(original, 'src->aspect, level, 0, 1'),
        'FAIL storage subresource 0')
    # 每个跟踪器独立误清，以及省略结账/误收只读路径，都必须各自触发行为断言。
    mutations = [
        ('edge-wrong-extent', 'plan->round_src ? ic->extent : plan->padded', 'ic->extent', 'FAIL ASTC edge'),
        ('edge-wrong-range', '.size = plan->bytes', '.size = plan->bytes - 1', 'FAIL ASTC edge'),
        ('recheck-queued-tex', 'if (!tex_kept) cmd_ref(c, t, REF_TEX);', 'cmd_ref(c, t, REF_TEX);', 'FAIL copy refs source=3 pool=0'),
        ('skip-immediate-tex', 'if (!tex_kept) cmd_ref(c, t, REF_TEX);', 'if (!desw) cmd_ref(c, t, REF_TEX);', 'FAIL copy refs source=1 pool=0'),
        ('recheck-pooled-tex', 'if (tex_kept) tex_batch_record_kept_tex(', 'if (0 && tex_kept) tex_batch_record_kept_tex(', 'FAIL copy refs source=3 pool=1'),
        ('overclaim-epoch', 'if (all && g.cold_enabled)', 'if (g.cold_enabled)', 'FAIL scope mode=1'),
        ('clear-pending-xfer', 'if (had_xfer_bar) c->xfer_dirty = 0;', 'if (had_xfer_bar) {c->xfer_dirty=0; pd_clear_bits(c->cb,NVK_PD_W_XFER);}', 'FAIL transfer dispatch opt=1 store=0'),
        ('miss-mixed-store', 'if (c->gstore_cs_dirty) {', 'if (!had_xfer_bar && c->gstore_cs_dirty) {', 'FAIL transfer dispatch opt=1 store=1'),
        ('miss-xfer-access', 'had_xfer_bar ? VK_ACCESS_TRANSFER_WRITE_BIT : 0', '0', 'FAIL transfer dispatch opt=1 store=0'),
        ('miss-xfb-counter', 'VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;', '0;', 'FAIL transfer dispatch opt=1 store=1 xfb=1'),
        ('drop-dispatch', 'c->cs_owed = 1;', 'c->cs_owed = 0;', 'FAIL dispatch opt=1 full=0 dirty=0'),
        ('overpay-dispatch', 'c->cs_owed = 0;', 'c->cs_owed = 1;', 'FAIL dispatch opt=1 full=1'),
        ('ignore-opt', '!g.barrier_opt || !nvn_bits', '!nvn_bits', 'FAIL dispatch opt=0'),
        ('clear-vertex', '    if (all) {', '    if (1) {', 'FAIL scope mode=1'),
        ('clear-frag', 'if (all || (dst & BAR_FRAG) == BAR_FRAG)', 'if (1)', 'FAIL scope mode=1'),
        ('clear-read', 'if (all || (dst & BAR_ATTACH) == BAR_ATTACH)', 'if (1)', 'FAIL scope mode=1'),
        ('clear-compute', 'if (all || (dst & BAR_DISPATCH) == BAR_DISPATCH)', 'if (1)', 'FAIL scope mode=1'),
        ('clear-open', 'c->open_att_n && (all || (dst & BAR_IMAGE) == BAR_IMAGE)', 'c->open_att_n', 'FAIL scope mode=1'),
        ('drop-segment-xfb', 'if (g.dev->transform_feedback_enabled && (pend & (NVK_PD_W_XFER | NVK_PD_W_COMPUTE | NVK_PD_W_GSTORE)))', 'if (0)', 'FAIL segment XFB enabled=1'),
        ('drop-vs-war', '(p->pd_store && p->pd_prefrag)', '0', 'FAIL prefrag WAR writer=1'),
        ('drop-xfb-stage', 'if (g.dev->transform_feedback_enabled) dst |=', 'if (0) dst |=', 'FAIL prefrag WAR writer=0 xfb=1'),
        ('overpay-vs', '(p->pd_store && p->pd_prefrag)', 'p->pd_prefrag', 'FAIL read-only VS paid WAR'),
        ('drop-source-reads', 'VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, rw, dst, rw', 'VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, dst, rw', 'FAIL prefrag WAR writer=1'),
        ('clear-war-on-frag', 'if (nvn_bits & NVN_BARRIER_ORDER_PRIMITIVES_BIT) c->prefrag_war_owed = 1;', 'c->prefrag_war_owed = 0;', 'FAIL prefrag WAR writer=1'),
    ]
    for name, old, new, want in mutations:
        assert production.count(old) == 1, name
        run(name, bc_stub, production.replace(old, new), want)
