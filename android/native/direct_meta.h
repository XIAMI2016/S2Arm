// meta.json 的最小字段读取：驱动加载要 libraryName，[auto] 审计行要 name / driverVersion。
// 只取第一次出现的 "field": "value"，不做完整 JSON 解析。direct_session.c 与宿主测试共用。
#ifndef S2A_ANDROID_DIRECT_META_H
#define S2A_ANDROID_DIRECT_META_H

#include <stddef.h>

// 成功 0；meta.json 缺失 / 字段缺失 / 值空或过长（>= cap）-1。
int s2a_meta_string(const char *dir, const char *field, char *out, size_t cap);

// meta.json 的 libraryName，此外拒绝目录分隔符（这个值要拼路径）。
int s2a_meta_library(const char *dir, char *out, size_t cap);

#endif
