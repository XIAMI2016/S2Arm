# 编译 / 链接参数里的「产物不随检出位置与重编变」：顶层 Makefile 与 graphics/{nvn,metal,dsx}/Makefile 都 include 本文件，用 $(call s2a_pathfix,<仓库根>)。
#   -ffile-prefix-map：源码路径（__FILE__ / 调试信息）写成相对仓库根，发布的库不带出包机用户目录。
#   -Wl,-reproducible（只 Mac）：单步「编译+链接」带 -g 时，链接器把编译器的临时目标文件（/var/folders/…/<名>-<随机>.o）记进调试表，
#     UUID 每编一次就变——同一棵树同一份代码重编也变。进程一发日志（含 Metal 等系统框架代发）系统就按 UUID 在 /private/var/db/uuidtext
#     记一份字符串表，门禁机每次重编单测都多一份（12-08 门禁机系统盘：uuidtext 一周涨 40.8 GB）。-reproducible 让 UUID 只按内容算；
#     调试表和 dSYM 照旧，崩溃栈 atos 照样出文件行号。只改路径（-oso_prefix）不够：随机文件名不在仓库根下（12-08 实测）。
#   --start/--end-no-unused-arguments：同一组参数也进只编译（-c / -fsyntax-only）的行，-Werror 下链接项没用到会报错；这两个标记只放过夹在中间的项。逗号经变量写：$(if) 里的裸逗号会被当成参数分隔
s2a_pathfix = -ffile-prefix-map="$(1)"=. $(if $(filter Darwin,$(S2A_PATHFIX_UNAME)),--start-no-unused-arguments -Wl$(S2A_PATHFIX_COMMA)-reproducible --end-no-unused-arguments)
S2A_PATHFIX_COMMA := ,
S2A_PATHFIX_UNAME := $(or $(S2A_UNAME),$(shell uname -s))
# 只给单测链接（S2A_TESTLINK，只 Mac）：-Wl,-objc_stubs_small。链接器（ld-27037.1）缺省的「快」ObjC 选择子桩，桩里选择子槽的次序每次链接可能不同——
#   同一个 .o、同一条命令、同一个输出路径连链 30 次出 2 种 UUID（差 931 字节，全在桩里的槽偏移），-reproducible 管不到；小桩模式 30 次 1 种（12-08 实测）。
#   小桩每次 ObjC 消息发送多一次直接跳转：产品库是 Metal 后端热路径、每帧大量 objc_msgSend，不加（产品链接只带上面 s2a_pathfix）；单测为门禁机 uuidtext 加
#   用法：根 Makefile 给 $(BUILD)/tests/% 挂目标专属 CFLAGS；graphics/{nvn,metal}/Makefile 只在单测规则的 clang 行加 $(S2A_TESTLINK)
S2A_TESTLINK = $(if $(filter Darwin,$(S2A_PATHFIX_UNAME)),--start-no-unused-arguments -Wl$(S2A_PATHFIX_COMMA)-objc_stubs_small --end-no-unused-arguments)
