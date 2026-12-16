// direct_meta.c 的宿主单测：meta.json 缺失 / 字段缺失 / 目录分隔符 / 过长 / 正常值。
// 驱动包由玩家带入，这些边界决定加载会不会拿一个坏 libraryName 去拼路径。
#define _GNU_SOURCE
#include "../native/direct_meta.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)

static char root[600];

static void write_meta(const char *text) {
    char path[700];
    snprintf(path, sizeof path, "%s/meta.json", root);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "open meta.json");
    if (!f) return;
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void remove_meta(void) {
    char path[700];
    snprintf(path, sizeof path, "%s/meta.json", root);
    remove(path);
}

int main(void) {
    char tmpl[] = "/tmp/s2a_meta_test.XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) { printf("FAIL mkdtemp\n"); return 1; }
    snprintf(root, sizeof root, "%s", dir);
    char out[32];

    // 没有 meta.json
    remove_meta();
    CHECK(s2a_meta_string(root, "libraryName", out, sizeof out) == -1, "missing meta.json");

    // 正常值
    write_meta("{\"driver\":{\"name\":\"Turnip\",\"driverVersion\":\"Mesa 26.0\",\"libraryName\":\"libvulkan_freedreno.so\"}}\n");
    CHECK(s2a_meta_string(root, "libraryName", out, sizeof out) == 0, "libraryName rc");
    CHECK(strcmp(out, "libvulkan_freedreno.so") == 0, "libraryName value");
    CHECK(s2a_meta_library(root, out, sizeof out) == 0, "meta_library rc");
    CHECK(s2a_meta_string(root, "name", out, sizeof out) == 0, "name rc");
    CHECK(strcmp(out, "Turnip") == 0, "name value");
    CHECK(s2a_meta_string(root, "driverVersion", out, sizeof out) == 0, "driverVersion rc");
    CHECK(strcmp(out, "Mesa 26.0") == 0, "driverVersion value");

    // 字段缺失
    CHECK(s2a_meta_string(root, "vendor", out, sizeof out) == -1, "absent field");

    // libraryName 带目录分隔符：拼路径前必须拒绝
    write_meta("{\"libraryName\":\"../libvulkan.so\"}\n");
    CHECK(s2a_meta_library(root, out, sizeof out) == -1, "slash in libraryName");
    CHECK(s2a_meta_string(root, "libraryName", out, sizeof out) == 0, "slash raw string still readable");

    // 空值 / 过长
    write_meta("{\"libraryName\":\"\"}\n");
    CHECK(s2a_meta_library(root, out, sizeof out) == -1, "empty libraryName");
    write_meta("{\"libraryName\":\"libvulkan_a_very_long_driver_library_name.so\"}\n");
    CHECK(s2a_meta_string(root, "libraryName", out, 8) == -1, "overlong libraryName");

    // 超大文件：只读前 8 KiB，不应崩
    {
        char path[700];
        snprintf(path, sizeof path, "%s/meta.json", root);
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL, "open big meta.json");
        if (f) {
            for (int i = 0; i < 20000; i++) fputc(' ', f);
            fclose(f);
        }
        CHECK(s2a_meta_string(root, "libraryName", out, sizeof out) == -1, "big meta without field");
    }

    remove_meta();
    rmdir(dir);
    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("direct_meta_test: ok\n");
    return 0;
}
