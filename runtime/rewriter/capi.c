/* 进程内调用入口（App 内出包实验，pack/onphone）：与 main.c 同一套参数与环境读法，只是不起进程——
 * iOS 不能 fork / exec，App 里的 Python 用 ctypes 调这个导出函数代替「起一个 s2a-rewrite 进程」。
 * argv 含 argv[0]（同 main），log_path = 改写日志（同命令行重定向的 stdout）；NULL 写 stdout。
 * 可重入：改写库每次调用自带分析与缓冲（rewriter.h），模块级状态按调用复位 / 线程局部。 */
#include "rewriter.h"
#include <capstone/capstone.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
__attribute__((visibility("default"))) int s2a_rewrite_cli(int argc, const char** argv, const char* log_path) {
  if (argc < 4 || argc > 5) return 1;
  FILE* log = log_path ? fopen(log_path, "w") : stdout;
  if (!log) return 1;
  const char* spin = getenv("S2A_REWRITE_SPIN");
  s2a_rewrite_request r = {argv[1], argv[2], argv[3], getenv("S2A_TARGET"), argc == 5 ? argv[4] : NULL,
                           spin && !strcmp(spin, "1"), getenv("S2A_FPS_TSV"), getenv("S2A_CPATCH_TSV"),
                           getenv("S2A_CODE_PATCH"), getenv("S2A_CODE_BUILD"), getenv("S2A_FIX_TSV")};
  const char* cut = getenv("S2A_SDK_ADDR_CUT");
  const char* sj = getenv("S2A_REWRITE_SIGNED_JT");
  const char* acq = getenv("S2A_REWRITE_ACQ");
  const char* rel = getenv("S2A_REWRITE_REL");
  s2a_rewrite_options options = {!cut || strcmp(cut, "0") != 0, sj && !strcmp(sj, "1"), acq && !strcmp(acq, "0"),
                                 rel && !strcmp(rel, "0")};
  int rc = s2a_rewrite_files_with_options(&r, &options, log);
  if (log_path) fclose(log); else fflush(log);
  return rc;
}
__attribute__((visibility("default"))) const char* s2a_rewrite_version(void) {
  static char v[64];
  int maj, min;
  cs_version(&maj, &min);
  snprintf(v, sizeof v, "s2a-rewrite capstone %d.%d", maj, min);
  return v;
}

/* 界面布局（graphics/widen/scan/ui_lyt.py）在手机上进程内用的 Yaz0 编解码：电脑上是现编的 yaz0enc 程序与 libyaz0dec，同一份源码。 */
#pragma GCC visibility push(default)
#define YAZ0ENC_NO_MAIN
#include "../../graphics/widen/scan/yaz0enc.c"
#include "../../graphics/tools/yaz0dec.c"
#pragma GCC visibility pop
