// SPDX-License-Identifier: Apache-2.0
// 仅由 libpack_vk.c 包含。旧库的整池数组没有固定槽号，反射里可能仍叫 tex / ?。
// 按 BindlessElimination 的两个 UMin 和 DirectShaderCompiler 的 pool 合同把数组收至本次请求的长度。
#pragma once
#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"

struct lp_tex_pool {
    char name[64];
    uint32_t binding, count, var, array, elem, limit, limit_id;
};

// Dsh 的整池句柄是 c0 + Direct(0,0)。只接受可逐条证明的独立 2D 纹理和采样器对。
static int lp_pool_half(const char *name, int stage) {
    if ((stage != 0 && stage != 4) || strncmp(name, stage ? "fp_" : "vp_", 3)) return -1;
    if (!strcmp(name+3, "s_cb0_40000000")) return 1;
    if (!strcmp(name+3, "t2d_cb0_40000000") || !strcmp(name+3, "t2ds_cb0_40000000")) return 0;
    return -1;
}

static int lp_pool_decl(const uint32_t *w, size_t n, struct lp_tex_pool *d, int sampler, uint32_t u32) {
    size_t len = strlen(d->name) + 1;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w+i;
        if (p[0] == ((4u << 16) | SpvOpDecorate) && p[2] == SpvDecorationBinding && p[3] == d->binding) {
            if (d->var || !p[1] || p[1] >= w[3]) return 0;
            d->var = p[1];
        }
    }
    if (!d->var) return 0;
    int sets = 0, bindings = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w+i;
        if (p[0] == ((4u << 16) | SpvOpDecorate) && p[1] == d->var && p[2] == SpvDecorationBinding) bindings++;
        if (p[0] == ((4u << 16) | SpvOpDecorate) && p[1] == d->var && p[2] == SpvDecorationDescriptorSet) {
            if (p[3]) return 0;
            sets++;
        }
    }
    const uint32_t *name = lp_spv_decl(w,n,SpvOpName,1,d->var);
    if (sets != 1 || bindings != 1 || !name || ((name[0] >> 16)-2)*4 < len || memcmp(name+2,d->name,len)) return 0;
    const uint32_t *v = lp_spv_decl(w,n,SpvOpVariable,2,d->var);
    if (!v || v[0] >> 16 != 4 || v[3] != SpvStorageClassUniformConstant) return 0;
    const uint32_t *ptr = lp_spv_decl(w,n,SpvOpTypePointer,1,v[1]);
    if (!ptr || ptr[0] >> 16 != 4 || ptr[2] != SpvStorageClassUniformConstant) return 0;
    // 整池的数组类型只能由该描述符使用，否则改小长度也会改变其它变量的布局。
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w+i;
        if (p[0] == ((4u<<16)|SpvOpTypePointer) && p[3] == ptr[3] && p != ptr) return 0;
        if ((*p & 65535) == SpvOpVariable && *p >> 16 >= 4 && p[1] == ptr[1] && p != v) return 0;
    }
    const uint32_t *a = lp_spv_decl(w,n,SpvOpTypeArray,1,ptr[3]);
    if (!a || a[0] >> 16 != 4) return 0;
    const uint32_t *c = lp_spv_decl(w,n,SpvOpConstant,2,a[3]);
    if (!c || c[0] >> 16 != 4 || c[1] != u32 || c[3] != (sampler ? 4096u : 1048576u)) return 0;
    d->array = a[1]; d->elem = a[2]; d->limit = c[3]-1;
    const uint32_t *t = lp_spv_decl(w,n,sampler ? SpvOpTypeSampler : SpvOpTypeImage,1,d->elem);
    if (sampler) return t && t[0] >> 16 == 2;
    if (!t || t[0] >> 16 != 9 || t[3] != SpvDim2D || t[4] != (uint32_t)(strstr(d->name,"_t2ds_") != NULL) ||
        t[5] || t[6] || t[7] != 1 || t[8] != SpvImageFormatUnknown) return 0;
    const uint32_t *scalar = lp_spv_decl(w,n,SpvOpTypeFloat,1,t[2]);
    return scalar && scalar[0] >> 16 == 3 && scalar[2] == 32;
}

// 新建常量：4096 还可能是常量块长度，0xfffff 还负责取句柄低 20 位。只换数组和对应 UMin 的操作数。
// 只改这次读出的私有副本，任一检查失败由调用者丢弃整段，不能交出只改过反射的模块。
static int lp_pool_specialize(uint8_t **bytes, size_t *size, struct lp_tex_pool pool[2],
                              const struct s2a_libpack_gfx *gfx) {
    struct s2a_jv caps;
    uint32_t enabled = 0;
    if (!gfx || !gfx->profile_json || !pool[0].count || !pool[1].count ||
        s2a_jv_obj_find((struct s2a_jv){gfx->profile_json,gfx->profile_bytes},"capabilities",&caps) ||
        jf_bool(caps,"supportsShaderNonUniformIndexing",&enabled) || !enabled) return 0;
    uint32_t *w = (uint32_t *)*bytes;
    size_t n = *size/4, cap_end = 5, annotations = 0, types = 0;
    uint32_t glsl = 0, u32 = 0, i32 = 0, base = w[3];
    if (!base || base > 4194303u-4 || n > SIZE_MAX/16-64) return 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w+i;
        uint32_t c = *p >> 16, op = *p & 65535;
        if (!c || c > n-i) return 0;
        if (op == SpvOpCapability) {
            if (c != 2 || p[1] == SpvCapabilityShaderNonUniform) return 0;
            cap_end = i+c;
        }
        if (op == SpvOpDecorate && c >= 3 && p[2] == SpvDecorationNonUniform) return 0;
        if (op == SpvOpExtInstImport && c == 6 && !memcmp(p+2,"GLSL.std.450",13)) glsl = p[1];
        if (op == SpvOpDecorate && !annotations) annotations = i;
        if (op == SpvOpTypeInt && c == 4 && p[2] == 32) {
            if (!p[3]) { u32 = p[1]; types = i+c; }
            else i32 = p[1];
        }
    }
    if (!glsl || !u32 || !i32 || !annotations || cap_end > annotations || annotations >= types ||
        !lp_pool_decl(w,n,&pool[0],0,u32) || !lp_pool_decl(w,n,&pool[1],1,u32)) return 0;

    // 每个访问产生两个 NonUniform 标记，组合采样再加一个。标记字数不超过对应原指令的字数。
    uint32_t *marks = malloc(n*sizeof *marks);
    if (!marks) return 0;
    size_t nm = 0;
    uint32_t loaded[2] = {0};
    int ok = 0;
    size_t prev = 0, prev2 = 0;
    for (size_t i = 5; i < n; prev2 = prev, prev = i, i += w[i] >> 16) {
        uint32_t *p = w+i;
        uint32_t op = *p & 65535, c = *p >> 16;
        if (op == SpvOpTypeArray && c == 4) {
            for (int k = 0; k < 2; k++) if (p[1] == pool[k].array) {
                if (i < types) goto done;
                p[3] = base+2*k;
            }
        }
        if (op == SpvOpAccessChain && c >= 4 && (p[3] == pool[0].var || p[3] == pool[1].var)) {
            int k = p[3] == pool[1].var;
            uint32_t *min = w+prev2, *cast = w+prev;
            // 索引经有符号位转换再取元素，链上任一处不符就保留现编回退。
            if (loaded[k] || c != 5 || !prev2 || min[0] != ((7u<<16)|SpvOpExtInst) ||
                min[1] != u32 || min[3] != glsl || min[4] != GLSLstd450UMin ||
                cast[0] != ((4u<<16)|SpvOpBitcast) || cast[1] != i32 || cast[3] != min[2] || cast[2] != p[4] ||
                n-i < 9 || p[5] != ((4u<<16)|SpvOpLoad) || p[6] != pool[k].elem || p[8] != p[2]) goto done;
            // 翻译器复用同一个上限常量。一个片元程序可有数十次采样，常量定义只查一次。
            if (!pool[k].limit_id) {
                const uint32_t *limit = lp_spv_decl(w,n,SpvOpConstant,2,min[6]);
                if (!min[6] || !limit || limit[0] >> 16 != 4 || limit[1] != u32 || limit[3] != pool[k].limit) goto done;
                pool[k].limit_id = min[6];
            }
            if (min[6] != pool[k].limit_id) goto done;
            min[6] = base+2*k+1;
            loaded[k] = p[7];
            marks[nm++] = p[2]; marks[nm++] = p[7];
        } else if (op == SpvOpSampledImage && c == 5 && (loaded[0] || loaded[1])) {
            if (!loaded[0] || !loaded[1] || loaded[0] != p[3] || loaded[1] != p[4]) goto done;
            marks[nm++] = p[2]; loaded[0] = loaded[1] = 0;
        } else if (c >= 4 && (op == SpvOpInBoundsAccessChain || op == SpvOpPtrAccessChain ||
                   op == SpvOpCopyObject || op == SpvOpLoad) && (p[3] == pool[0].var || p[3] == pool[1].var)) goto done;
    }
    if (!nm || loaded[0] || loaded[1]) goto done;
    static const char ext[] = "SPV_EXT_descriptor_indexing";
    enum { ext_words = 1+(sizeof ext+3)/4 };
    size_t words = n+4+ext_words+nm*3+16;
    uint32_t *out = calloc(words, sizeof *out);
    if (!out) goto done;
    memcpy(out,w,cap_end*4); out[3] = base+4;
    size_t j = cap_end;
    out[j++] = (2u<<16)|SpvOpCapability; out[j++] = SpvCapabilityShaderNonUniform;
    out[j++] = (2u<<16)|SpvOpCapability; out[j++] = SpvCapabilitySampledImageArrayNonUniformIndexing;
    out[j] = (ext_words<<16)|SpvOpExtension;
    memcpy(out+j+1,ext,sizeof ext); j += ext_words;
    memcpy(out+j,w+cap_end,(annotations-cap_end)*4); j += annotations-cap_end;
    for (size_t k = 0; k < nm; k++) {
        out[j++] = (3u<<16)|SpvOpDecorate; out[j++] = marks[k]; out[j++] = SpvDecorationNonUniform;
    }
    memcpy(out+j,w+annotations,(types-annotations)*4); j += types-annotations;
    for (unsigned k = 0; k < 4; k++) {
        out[j++] = (4u<<16)|SpvOpConstant; out[j++] = u32; out[j++] = base+k; out[j++] = pool[k/2].count-(k&1);
    }
    memcpy(out+j,w+types,(n-types)*4);
    free(w); *bytes = (uint8_t *)out; *size = words*4; ok = 1;
done:
    free(marks);
    return ok;
}
