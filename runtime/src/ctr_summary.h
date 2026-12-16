// 容器摘要（12-15 一款大型 3D 游戏：同一台 iPhone、同一存档、同一布局，旧容器 11–13 帧、清掉重装 39–50 帧；旧容器清了，慢因没留下证据）。
// 每局开局在宿主日志里写一行：Documents / Library/Application Support / Library/Caches / tmp 各自的文件数和字节数，
// 再列全容器字节数前 5 的目录（取各类根下第 3 层，不足 3 层的文件算到它所在的目录），下次哪台再慢，第一时间就有容器的样子。
// 只在 iOS 宿主后台线程上跑（launchctx.c），不挡起局；纯 C、不依赖别的运行时文件，单测在 Mac 上直接对临时目录跑（t_ctr_summary.c）。
#pragma once
#include <fts.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { S2A_CTR_KINDS = 4, S2A_CTR_TOP = 5, S2A_CTR_DEPTH = 3, S2A_CTR_MAXDIRS = 4096 };
static const char *const s2a_ctr_kind[S2A_CTR_KINDS] = {"Documents", "Library/Application Support", "Library/Caches", "tmp"};
typedef struct { char path[256]; uint64_t bytes; } s2a_ctr_dir;
typedef struct { uint64_t files[S2A_CTR_KINDS], bytes[S2A_CTR_KINDS]; s2a_ctr_dir top[S2A_CTR_TOP]; int ntop, truncated; } s2a_ctr_sum;

static int s2a_ctr_cmp(const void *a, const void *b) {
    uint64_t x = ((const s2a_ctr_dir *)a)->bytes, y = ((const s2a_ctr_dir *)b)->bytes;
    return x < y ? 1 : x > y ? -1 : strcmp(((const s2a_ctr_dir *)a)->path, ((const s2a_ctr_dir *)b)->path);
}
// home 下各类根逐一走一遍（不跟符号链接、不跨卷）。返回 0；home 太长返回 -1
static int s2a_ctr_summarize(const char *home, s2a_ctr_sum *s) {
    memset(s, 0, sizeof *s);
    s2a_ctr_dir *d = calloc(S2A_CTR_MAXDIRS, sizeof *d); int nd = 0, last = -1;   // last：上一个文件归到的目录（fts 同目录的文件挨着走）
    if (!d) return -1;
    for (int k = 0; k < S2A_CTR_KINDS; k++) {
        char root[1024]; if ((size_t)snprintf(root, sizeof root, "%s/%s", home, s2a_ctr_kind[k]) >= sizeof root) { free(d); return -1; }
        char *argv[] = {root, NULL}; FTS *f = fts_open(argv, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, NULL);
        if (!f) continue;
        size_t hl = strlen(home) + 1;
        for (FTSENT *e; (e = fts_read(f));) {
            if (e->fts_info != FTS_F && e->fts_info != FTS_SL && e->fts_info != FTS_DEFAULT) continue;
            uint64_t b = e->fts_statp ? (uint64_t)e->fts_statp->st_size : 0;
            s->files[k]++; s->bytes[k] += b;
            // 归到「类根下第 3 层目录」：文件在第 L 层（类根下直接的文件 L = 1），取前 min(L-1, 3) 层目录
            int keep = e->fts_level - 1 < S2A_CTR_DEPTH ? (int)e->fts_level - 1 : S2A_CTR_DEPTH;
            const char *rel = e->fts_path + hl, *p = rel + strlen(s2a_ctr_kind[k]);
            for (int i = 0; i < keep && p; i++) p = strchr(p + 1, '/');
            size_t n = p ? (size_t)(p - rel) : strlen(rel);
            char key[256]; snprintf(key, sizeof key, "%.*s", (int)(n < sizeof key ? n : sizeof key - 1), rel);
            int i = last;
            if (i < 0 || strcmp(d[i].path, key)) for (i = 0; i < nd && strcmp(d[i].path, key); i++) {}
            if (i == nd) { if (nd == S2A_CTR_MAXDIRS) { s->truncated = 1; continue; } snprintf(d[nd].path, sizeof d[nd].path, "%s", key); nd++; }
            d[i].bytes += b; last = i;
        }
        fts_close(f);
    }
    qsort(d, (size_t)nd, sizeof *d, s2a_ctr_cmp);
    s->ntop = nd < S2A_CTR_TOP ? nd : S2A_CTR_TOP;
    memcpy(s->top, d, (size_t)s->ntop * sizeof *d); free(d);
    return 0;
}
// 一行文字（MB 保留 1 位小数）
static void s2a_ctr_line(const s2a_ctr_sum *s, char *out, size_t n) {
    size_t o = (size_t)snprintf(out, n, "容器摘要：");
    for (int k = 0; k < S2A_CTR_KINDS && o < n; k++)
        o += (size_t)snprintf(out + o, n - o, "%s %llu 个 %.1f MB；", s2a_ctr_kind[k], (unsigned long long)s->files[k], s->bytes[k] / 1048576.0);
    if (o < n) o += (size_t)snprintf(out + o, n - o, "最大的目录");
    for (int i = 0; i < s->ntop && o < n; i++)
        o += (size_t)snprintf(out + o, n - o, "%s%s %.1f MB", i ? "，" : " ", s->top[i].path, s->top[i].bytes / 1048576.0);
    if (s->truncated && o < n) snprintf(out + o, n - o, "（目录超过 %d 个，其余没排进）", S2A_CTR_MAXDIRS);
}
