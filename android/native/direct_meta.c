// 见 direct_meta.h：meta.json 的字段读取。刻意不做完整 JSON 解析——驱动包由玩家带入，
// 这里只需要 libraryName（拼路径）和 name / driverVersion（审计行），解析器越小越不容易被怪输入带偏。
#include "direct_meta.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

int s2a_meta_string(const char *dir, const char *field, char *out, size_t cap) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/meta.json", dir) >= (int)sizeof path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char key[64];
    if (snprintf(key, sizeof key, "\"%s\"", field) >= (int)sizeof key) return -1;
    const char *at = strstr(buf, key);
    if (!at) return -1;
    const char *colon = strchr(at + strlen(key), ':');
    if (!colon) return -1;
    const char *begin = strchr(colon, '"');
    if (!begin) return -1;
    const char *end = strchr(begin + 1, '"');
    if (!end || end == begin + 1 || (size_t)(end - begin - 1) >= cap) return -1;
    memcpy(out, begin + 1, (size_t)(end - begin - 1));
    out[end - begin - 1] = 0;
    return 0;
}

int s2a_meta_library(const char *dir, char *out, size_t cap) {
    if (s2a_meta_string(dir, "libraryName", out, cap) != 0) return -1;
    return strchr(out, '/') || strchr(out, '\\') ? -1 : 0;
}
