// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "spirv_vs_link_pad.h"

#include <stdio.h>

static uint32_t *read_words(const char *path, size_t *bytes) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
    const long size = ftell(f);
    if (size <= 0 || fseek(f, 0, SEEK_SET)) { fclose(f); return NULL; }
    uint32_t *words = malloc((size_t)size);
    if (!words || fread(words, 1, (size_t)size, f) != (size_t)size) {
        free(words);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *bytes = (size_t)size;
    return words;
}

int main(int argc, char **argv) {
    if (argc != 6) return 2;
    size_t vs_bytes = 0, fs_bytes = 0, out_bytes = 0;
    uint32_t *vs = read_words(argv[1], &vs_bytes), *fs = read_words(argv[2], &fs_bytes);
    uint32_t *out = NULL;
    int status = 2;
    if (!vs || !fs) goto done;
    const uint64_t miss = strtoull(argv[3], NULL, 0);
    const uint32_t limit = (uint32_t)strtoul(argv[4], NULL, 0);
    int oom;
    const int accept = s2a_spirv_vs_link_pad(vs, vs_bytes, fs, fs_bytes, miss, limit, &out, &out_bytes, &oom);
    if (oom) goto done;
    if (!strcmp(argv[5], "-")) {
        status = accept || out || out_bytes;
    } else if (!accept) {
        status = 1;
    } else if (out && out_bytes > vs_bytes) {
        FILE *f = fopen(argv[5], "wb");
        if (f) {
            const int ok = fwrite(out, 1, out_bytes, f) == out_bytes;
            status = fclose(f) || !ok;
        }
    }
done:
    free(out);
    free(fs);
    free(vs);
    return status;
}
