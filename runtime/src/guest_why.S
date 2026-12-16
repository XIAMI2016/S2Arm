// 游戏 __cxa_throw 导入的接管入口（guest_why.c ②）：只记 (对象 x0, 类型信息 x1) 进 64 格环，尾跳游戏 sdk 的真 __cxa_throw。
//   不开帧、不调宿主函数：异常从调用方往上展开，中间不能多一帧没有展开信息的宿主帧。只动 x9..x11、x16（AAPCS 临时寄存器），x0..x2 原样交过去
#include "../../platform/plat_asm.h"

    .text
    .globl PLAT_ASM_SYM(s2a_why_throw)
    .p2align 2
PLAT_ASM_SYM(s2a_why_throw):
    PLAT_ASM_ADRP(x16, PLAT_ASM_SYM(g_why_throw_n))
    PLAT_ASM_ADD(x16, PLAT_ASM_SYM(g_why_throw_n))
1:  ldxr x9, [x16]
    add x10, x9, #1
    stxr w11, x10, [x16]
    cbnz w11, 1b
    and x9, x9, #63
    PLAT_ASM_ADRP(x16, PLAT_ASM_SYM(g_why_throw))
    PLAT_ASM_ADD(x16, PLAT_ASM_SYM(g_why_throw))
    add x16, x16, x9, lsl #4
    stp x0, x1, [x16]
    PLAT_ASM_ADRP(x16, PLAT_ASM_SYM(g_why_throw_real))
    PLAT_ASM_LDR(x16, x16, PLAT_ASM_SYM(g_why_throw_real))
    br x16
