// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 本库读文件的访问记录（只记不拦；量手机出包要带进 App 的仓库子集用，pack/onphone/audit_files.py 合并进审计表）。
//   做法：本文件在**本库镜像内**定义 open$NOCANCEL / opendir / fopen$DARWIN_EXTSN（隐藏可见性，不导出），静态链接进本库的 .NET 运行时
//   （System.Native）与原生代码对这三个符号的引用在链接时就落到这里，别的镜像（宿主、Python、系统库）照旧绑定 libSystem，不受影响。
//   这里每次先看记录是否打开，再经 dlsym 取到的真函数照原样转发（参数、返回值、errno 原样）。
//   S2A_AUDIT_LIST=<tsv 路径> 在本库加载前设了：加载时打开它，之后每次打开追加一行「文件|写|目录\t<绝对路径>」；
//   没设：每次打开只多一次判断，不写任何东西。
//   （试过运行期 dyld_dynamic_interpose：本机 macOS 上对本库镜像不生效、记录为空，改成链接期定义。）
// 覆盖：本库静态链接的全部 C#（nx_unpack、着色器抽取三件 UePak / ShaderSplit / NxshExtract 与编排、dsh 出库）经 .NET 运行时落到的 open / opendir，
//   以及库内原生代码的 fopen。口径同 audit_files.py 的 Python 钩子：打开即记（不论成败）、写模式记「写」、列目录记「目录」，stat / access 不记；
//   相对仓库根的换算在 audit_files.py 合并时做（同一个函数）。
// 取不到真函数写一行「坏\t<原因>」：审计表据此报红，不静默少记。
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HIDDEN __attribute__((visibility("hidden")))

static int g_fd = -1;
static int (*real_open)(const char *, int, ...);
static DIR *(*real_opendir)(const char *);
static FILE *(*real_fopen)(const char *, const char *);

static void resolve(void) {   // 首次用到时取真函数（dlsym 按导出表找：本镜像里这三个是隐藏的，取到的是 libSystem 那份）；并发取到的是同一个值
    if (!real_open) real_open = (int (*)(const char *, int, ...))dlsym(RTLD_DEFAULT, "open$NOCANCEL");
    if (!real_opendir) real_opendir = (DIR *(*)(const char *))dlsym(RTLD_DEFAULT, "opendir");
    if (!real_fopen) real_fopen = (FILE *(*)(const char *, const char *))dlsym(RTLD_DEFAULT, "fopen$DARWIN_EXTSN");
}

static void rec(const char *kind, const char *path) {
    if (g_fd < 0 || !path) return;
    int e = errno;
    char line[PATH_MAX * 2 + 16], cwd[PATH_MAX];
    int n = path[0] == '/' || !getcwd(cwd, sizeof cwd) ? snprintf(line, sizeof line, "%s\t%s\n", kind, path)
                                                     : snprintf(line, sizeof line, "%s\t%s/%s\n", kind, cwd, path);
    if (n > 0 && n < (int)sizeof line) (void)!write(g_fd, line, (size_t)n);   // O_APPEND 单次 write：多线程各行不交错
    errno = e;
}

HIDDEN int s2a_audit_open(const char *path, int flags, ...) __asm("_open$NOCANCEL");
HIDDEN int s2a_audit_open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    if (!real_open) resolve();
    if (!real_open) { errno = ENOSYS; return -1; }
    rec(flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND) ? "写" : "文件", path);
    return real_open(path, flags, mode);
}
HIDDEN DIR *s2a_audit_opendir(const char *path) __asm("_opendir");
HIDDEN DIR *s2a_audit_opendir(const char *path) {
    if (!real_opendir) resolve();
    if (!real_opendir) { errno = ENOSYS; return NULL; }
    rec("目录", path);
    return real_opendir(path);
}
HIDDEN FILE *s2a_audit_fopen(const char *path, const char *mode) __asm("_fopen$DARWIN_EXTSN");
HIDDEN FILE *s2a_audit_fopen(const char *path, const char *mode) {
    if (!real_fopen) resolve();
    if (!real_fopen) { errno = ENOSYS; return NULL; }
    rec(mode && strpbrk(mode, "wax+") ? "写" : "文件", path);
    return real_fopen(path, mode);
}

__attribute__((constructor)) static void s2a_audit_init(void) {
    const char *p = getenv("S2A_AUDIT_LIST");
    if (!p || !*p) return;
    resolve();
    if (!real_open) return;
    g_fd = real_open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (!real_opendir || !real_fopen) { rec("坏", "取不到 opendir / fopen$DARWIN_EXTSN"); close(g_fd); g_fd = -1; }
}
