// 跨局清单的原子落盘：渲染通道预暖（backend_vulkan_rp_pre.inc）、贴图与专用 RT 预建（backend_vulkan_teximg_pre.inc）、
// 管线预热（nvn_vk_pipe_warm.c）三份清单共用这一份，落盘语义只在这里定。
// 做法：缺目录就建（最多补一级父目录：缓存根在、会话子目录还没建是常态）→ 同目录 mkstemp 临时文件 → 整份写 → fsync →
//   rename 覆盖 → 目录 fsync。掉电后要么是旧文件、要么是新文件，不会留半个；并发写者各用各的临时名，互不踩。
// 只含头文件、全是 static：用的地方直接包含，不进链接清单（vk 夹具按文件列源码，不用逐个补）。
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int nvk_atomic_mkdir(const char *dir) {   // 1 = 目录在（原有或新建）
    if (!dir || !*dir) return 0;
    if (mkdir(dir, 0700) == 0 || errno == EEXIST) return 1;
    if (errno != ENOENT) return 0;
    char parent[1024];
    if (snprintf(parent, sizeof parent, "%s", dir) >= (int)sizeof parent) return 0;
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return 0;
    *slash = 0;
    if (mkdir(parent, 0700) != 0 && errno != EEXIST) return 0;
    return mkdir(dir, 0700) == 0 || errno == EEXIST;
}

// 把 buf[0..n) 原子写到 path。0 = 成功；-1 = 失败（旧文件原样保留，临时文件已删）
static inline int nvk_atomic_write(const char *path, const void *buf, size_t n) {
    char dir[1024], tmp[1100];
    if (!path || snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir) return -1;
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return -1;
    *slash = 0;
    if (!nvk_atomic_mkdir(dir)) return -1;
    snprintf(tmp, sizeof tmp, "%s.tmp.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    if (fsync(fd) != 0) { close(fd); unlink(tmp); return -1; }
    if (close(fd) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    int dfd = open(dir, O_RDONLY | O_CLOEXEC);   // 目录项也要落盘：rename 之后文件才算真的在那儿
    if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
    return 0;
}
