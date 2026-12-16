// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// Debug switch nvk_spv_override=1 (default off): replace one shader stage's SPIR-V on a device, to bisect a rendering
// error (write an intermediate value out as a colour, read it back per draw). <cache dir>/spv-override/<program key as
// 16 hex digits>_<stage number>.spv, when present, replaces that stage. Its interface (sets / bindings / input and output
// locations) must equal the original's; only function bodies change — the binding table is still read from the original.
// The bytes are kept until the session ends (debug only, a handful of files).
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// Path of the override for (key, stage) under dir. 0 = written, -1 = does not fit.
static inline int nvk_spv_override_path(const char *dir, const uint8_t key[8], int stage, char *path, size_t cap) {
    int o = snprintf(path, cap, "%s/spv-override/", dir);
    if (o < 0 || (size_t)o >= cap) return -1;
    for (int i = 0; i < 8; i++) {
        int n = snprintf(path + o, cap - (size_t)o, "%02x", key[i]);
        if (n < 0 || (size_t)(o += n) >= cap) return -1;
    }
    int n = snprintf(path + o, cap - (size_t)o, "_%d.spv", stage);
    return n < 0 || (size_t)(o + n) >= cap ? -1 : 0;
}

// Read an override module. Returns malloc'd words (caller keeps them for the session) and their byte count, or NULL:
// *status = 0 no file, 1 read, -1 file present but not a SPIR-V module (size not a word multiple, shorter than the
// 5-word header, wrong magic, or unreadable) — the original stage is used then.
static inline uint32_t *nvk_spv_override_read(const char *path, size_t *bytes, int *status) {
    *bytes = 0; *status = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    *status = -1;
    uint32_t *b = NULL;
    long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (n >= 20 && n % 4 == 0 && fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)n)) &&
        fread(b, 1, (size_t)n, f) == (size_t)n && b[0] == 0x07230203u) {
        *bytes = (size_t)n; *status = 1;
    } else {
        free(b); b = NULL;
    }
    fclose(f);
    return b;
}
