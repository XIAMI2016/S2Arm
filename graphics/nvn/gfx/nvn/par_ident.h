// 本机管线归档身份里不开 Metal 设备也拿得到的部分：归档格式号、直连翻译链、系统版本与构建号（纯 C，宿主运行时与直连层共用）。
//   pso_archive.h：完整身份另带 GPU 名，写在 pipelines/identity.json，不符就整份清空重编（换代）。
//   runtime/src/loadprog.c：warm_done 记「出包指纹<TAB>本串」，s2a_load_first_run 两项都比——「本包完整预热过」说的是「这个包、在这份归档身份下」；
//   归档因换代被清空后，本串跟着变，下一次开局（就是换代那一局）判首次，走首帧标记 / 预热等待，不按「之后的启动」直接放行（12-10）
#ifndef PAR_IDENT_H
#define PAR_IDENT_H
#include <stdio.h>
#include "dmsh_chain.h"
#if defined(__APPLE__)
#include <sys/sysctl.h>
#else
#include <sys/utsname.h>
#endif
#define PAR_SCHEMA 2   // 归档格式号：键或文件格式改了就 +1（2 = 12-10 渲染 / 网格键带深度模式）
static inline void par_ident_lite(char *out, size_t n) {
    char v[64] = "?", b[64] = "?";
#if defined(__APPLE__)
    size_t l = sizeof v; if (sysctlbyname("kern.osproductversion", v, &l, NULL, 0)) snprintf(v, sizeof v, "?");
    l = sizeof b; if (sysctlbyname("kern.osversion", b, &l, NULL, 0)) snprintf(b, sizeof b, "?");
#else
    struct utsname u; if (!uname(&u)) { snprintf(v, sizeof v, "%s", u.release); snprintf(b, sizeof b, "%s", u.version); }
#endif
    snprintf(out, n, "s%d/%s/%s(%s)", PAR_SCHEMA, DMSH_CHAIN, v, b);
}
#endif
