// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../../graphics/third_party/spirv_cross/spirv.h"

enum {
    LINK_PAD_LOCATIONS = 32,
    LINK_PAD_MAX_BYTES = 512 * 1024,
    LINK_PAD_ENTRY = 1 << 0,
    LINK_PAD_LOCATION = 1 << 1,
    LINK_PAD_BUILTIN = 1 << 2,
    LINK_PAD_FLAT = 1 << 3,
    LINK_PAD_NOPERSPECTIVE = 1 << 4,
    LINK_PAD_CENTROID = 1 << 5,
    LINK_PAD_SAMPLE = 1 << 6,
    LINK_PAD_BLOCK = 1 << 7,
    LINK_PAD_OTHER = 1 << 8,
};

struct link_pad_id {
    const uint32_t *def;
    uint32_t location;
    uint16_t flags, member_builtins;
};

struct link_pad_module {
    size_t entry_at, types_at, functions_at, store_at;
    uint32_t f32, vectors[5], pointers[5];
};

struct link_pad_slot {
    uint16_t flags;
    uint8_t components;
};

static int link_pad_read(const uint32_t *w, size_t words, int vertex,
                         struct link_pad_id *ids, struct link_pad_module *m) {
    const uint32_t bound = w[3];
    uint32_t entry = 0, function = 0;
    int memory_model = 0, need_label = 0;
    for (size_t at = 5; at < words;) {
        const uint32_t *q = w + at;
        const uint32_t wc = q[0] >> 16, op = q[0] & 0xffff;
        if (!wc || wc > words - at) return 0;
        if (op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer && !m->types_at)
            m->types_at = at;
        if (function && function == entry && !m->store_at &&
            op != SpvOpLine && op != SpvOpNoLine && op != SpvOpNop) {
            if (need_label) {
                if (op != SpvOpLabel || wc != 2 || !q[1] || q[1] >= bound) return 0;
                need_label = 0;
            } else if (op != SpvOpVariable) {
                if (op == SpvOpLabel || op == SpvOpFunctionEnd) return 0;
                m->store_at = at;
            }
        }
        uint32_t result = 0;
        switch (op) {
        case SpvOpCapability:
            if (wc != 2 || (vertex && q[1] == SpvCapabilityTransformFeedback)) return 0;
            break;
        case SpvOpMemoryModel:
            if (wc != 3 || memory_model || m->types_at || entry || q[1] != SpvAddressingModelLogical ||
                (q[2] != SpvMemoryModelGLSL450 && q[2] != SpvMemoryModelVulkan)) return 0;
            memory_model = 1;
            break;
        case SpvOpEntryPoint:
            if (!memory_model || entry || m->types_at || wc < 5 ||
                q[1] != (vertex ? SpvExecutionModelVertex : SpvExecutionModelFragment) ||
                !q[2] || q[2] >= bound || q[3] != 0x6e69616du || q[4]) return 0;
            entry = q[2];
            m->entry_at = at;
            for (uint32_t i = 5; i < wc; ++i) {
                if (!q[i] || q[i] >= bound || (ids[q[i]].flags & LINK_PAD_ENTRY)) return 0;
                ids[q[i]].flags |= LINK_PAD_ENTRY;
            }
            break;
        case SpvOpExecutionMode:
        case SpvOpExecutionModeId:
            if (wc < 3 || !entry || q[1] != entry || m->types_at ||
                (vertex && q[2] == SpvExecutionModeXfb)) return 0;
            break;
        case SpvOpDecorationGroup:
        case SpvOpGroupDecorate:
        case SpvOpGroupMemberDecorate:
        case SpvOpDecorateId:
        case SpvOpDecorateString:
        case SpvOpMemberDecorateString:
            // All interface decorations in this subset are direct.
            return 0;
        case SpvOpDecorate: {
            if (wc < 3 || !q[1] || q[1] >= bound || !entry || m->types_at) return 0;
            struct link_pad_id *id = &ids[q[1]];
            uint16_t flag;
            switch (q[2]) {
            case SpvDecorationLocation:
            case SpvDecorationBuiltIn:
                if (wc != 4) return 0;
                flag = q[2] == SpvDecorationLocation ? LINK_PAD_LOCATION : LINK_PAD_BUILTIN;
                if (flag == LINK_PAD_LOCATION) id->location = q[3];
                break;
            case SpvDecorationFlat: flag = LINK_PAD_FLAT; break;
            case SpvDecorationNoPerspective: flag = LINK_PAD_NOPERSPECTIVE; break;
            case SpvDecorationCentroid: flag = LINK_PAD_CENTROID; break;
            case SpvDecorationSample: flag = LINK_PAD_SAMPLE; break;
            case SpvDecorationBlock: flag = LINK_PAD_BLOCK; break;
            case SpvDecorationXfbBuffer:
            case SpvDecorationXfbStride:
                if (vertex) return 0;
                flag = LINK_PAD_OTHER;
                break;
            default: flag = LINK_PAD_OTHER; break;
            }
            if (flag != LINK_PAD_OTHER) {
                const uint32_t expected = flag & (LINK_PAD_LOCATION | LINK_PAD_BUILTIN) ? 4 : 3;
                if (id->flags & flag || wc != expected) return 0;
            }
            id->flags |= flag;
            break;
        }
        case SpvOpMemberDecorate: {
            if (wc < 4 || !q[1] || q[1] >= bound || !entry || m->types_at) return 0;
            struct link_pad_id *id = &ids[q[1]];
            if (vertex && (q[3] == SpvDecorationXfbBuffer || q[3] == SpvDecorationXfbStride)) return 0;
            if (q[3] == SpvDecorationBuiltIn && wc == 5 && q[2] < 4 && q[4] <= SpvBuiltInCullDistance) {
                // BuiltIn Position, PointSize, ClipDistance, CullDistance, at most four members.
                const unsigned shift = 4 * q[2];
                if (id->member_builtins & (15u << shift)) return 0;
                id->member_builtins |= (uint16_t)((q[4] + 1) << shift);
            } else if (q[3] != SpvDecorationInvariant || wc != 4) {
                id->flags |= LINK_PAD_OTHER;
            }
            break;
        }
        case SpvOpTypeBool:
        case SpvOpTypeFloat:
        case SpvOpTypeInt:
        case SpvOpTypeVector:
        case SpvOpTypeArray:
        case SpvOpTypeStruct:
        case SpvOpTypePointer:
            if (function || wc < 2 || !q[1]) return 0;
            result = q[1];
            break;
        case SpvOpConstant:
            if (function || wc < 4 || !q[1] || q[1] >= bound || !q[2]) return 0;
            result = q[2];
            break;
        case SpvOpVariable:
            if (wc < 4 || wc > 5 || !q[1] || q[1] >= bound || !q[2] ||
                (!!function != (q[3] == SpvStorageClassFunction)) ||
                (function && function == entry && (need_label || m->store_at))) return 0;
            result = q[2];
            break;
        case SpvOpFunction:
            if (wc != 5 || function || !q[2] || q[2] >= bound) return 0;
            if (!m->functions_at) m->functions_at = at;
            function = q[2];
            if (function == entry) {
                if (m->store_at) return 0;
                need_label = 1;
            }
            break;
        case SpvOpFunctionEnd:
            if (wc != 1 || !function || (function == entry && !m->store_at)) return 0;
            function = 0;
            break;
        default: break;
        }
        if (result) {
            if (result >= bound || ids[result].def) return 0;
            ids[result].def = q;
        }
        at += wc;
    }
    return entry && !function && m->store_at && m->types_at && m->types_at < m->functions_at;
}

static const uint32_t *link_pad_def(const struct link_pad_id *ids, uint32_t bound, uint32_t id) {
    return id && id < bound ? ids[id].def : NULL;
}

static uint32_t link_pad_components(const struct link_pad_id *ids, uint32_t bound,
                                    uint32_t id, int *is_float) {
    const uint32_t *t = link_pad_def(ids, bound, id);
    uint32_t n = 1;
    if (!t) return 0;
    if (t[0] == ((4u << 16) | SpvOpTypeVector)) {
        n = t[3];
        if (n < 2 || n > 4) return 0;
        t = link_pad_def(ids, bound, t[2]);
        if (!t) return 0;
    }
    *is_float = t[0] == ((3u << 16) | SpvOpTypeFloat) && t[2] == 32;
    if (!*is_float && (t[0] != ((4u << 16) | SpvOpTypeInt) || t[2] != 32 || t[3] > 1)) return 0;
    return n;
}

static uint32_t link_pad_builtin_block(const struct link_pad_id *ids, uint32_t bound, uint32_t type) {
    const struct link_pad_id *id = &ids[type];
    const uint32_t *t = id->def;
    const uint32_t members = (t[0] >> 16) - 2;
    if (id->flags != LINK_PAD_BLOCK || !members || members > 4 || id->member_builtins >> (4 * members))
        return 0;
    uint32_t total = 0, seen = 0;
    for (uint32_t i = 0; i < members; ++i) {
        const uint32_t tag = id->member_builtins >> (4 * i) & 15u;
        if (!tag || (seen & (1u << tag))) return 0;
        seen |= 1u << tag;
        int is_float;
        if (tag == SpvBuiltInPosition + 1 || tag == SpvBuiltInPointSize + 1) {
            uint32_t n = tag == SpvBuiltInPosition + 1 ? 4 : 1;
            if (link_pad_components(ids, bound, t[2 + i], &is_float) != n || !is_float) return 0;
            total += n;
        } else if (tag == SpvBuiltInClipDistance + 1 || tag == SpvBuiltInCullDistance + 1) {
            const uint32_t *array = link_pad_def(ids, bound, t[2 + i]);
            if (!array || array[0] != ((4u << 16) | SpvOpTypeArray) ||
                link_pad_components(ids, bound, array[2], &is_float) != 1 || !is_float) return 0;
            const uint32_t *len = link_pad_def(ids, bound, array[3]);
            if (!len || len[0] != ((4u << 16) | SpvOpConstant) || !len[3] || len[3] > 8 ||
                link_pad_components(ids, bound, len[1], &is_float) != 1 || is_float) return 0;
            total += len[3];
        } else return 0;
    }
    return total;
}

static int link_pad_interface(const uint32_t *w, size_t bytes, uint32_t miss, int vertex,
                              uint32_t limit, struct link_pad_module *m,
                              struct link_pad_slot slots[LINK_PAD_LOCATIONS], uint32_t *total, int *oom) {
    if (!w || bytes < 20 || bytes > LINK_PAD_MAX_BYTES || bytes % 4 || w[0] != 0x07230203u ||
        w[1] < 0x00010000u || w[1] > 0x00010300u || (w[1] & 0xffu) ||
        w[3] < 2 || w[3] > bytes / 4 || w[4]) return 0;
    struct link_pad_id *ids = calloc(w[3], sizeof *ids);
    if (!ids) { *oom = 1; return 0; }
    int ok = 0;
    const uint32_t bound = w[3], storage = vertex ? SpvStorageClassOutput : SpvStorageClassInput;
    if (!link_pad_read(w, bytes / 4, vertex, ids, m)) goto done;
    // Reuse existing scalar/vector/pointer types. SPIR-V disallows duplicate non-aggregate types.
    for (uint32_t i = 1; vertex && i < bound; ++i) {
        const uint32_t *q = ids[i].def;
        if (q && q[0] == ((3u << 16) | SpvOpTypeFloat) && q[2] == 32) m->f32 = i;
    }
    m->vectors[1] = m->f32;
    uint32_t used = 0;
    for (uint32_t i = 1; i < bound; ++i) {
        const uint32_t *v = ids[i].def;
        if (!v) {
            if (ids[i].flags & LINK_PAD_ENTRY) goto done;
            continue;
        }
        if (vertex && m->f32 && v[0] == ((4u << 16) | SpvOpTypeVector) &&
            v[2] == m->f32 && v[3] >= 2 && v[3] <= 4) m->vectors[v[3]] = i;
        if ((v[0] & 0xffff) != SpvOpVariable) {
            if (ids[i].flags & LINK_PAD_ENTRY) goto done;
            continue;
        }
        if (ids[i].flags & LINK_PAD_ENTRY) {
            if ((v[3] != SpvStorageClassInput && v[3] != SpvStorageClassOutput) || v[0] >> 16 != 4)
                goto done;
        } else if (v[3] == storage) goto done;

        if (v[3] != storage) continue;
        const uint32_t *p = link_pad_def(ids, bound, v[1]);
        if (!p || p[0] != ((4u << 16) | SpvOpTypePointer) || p[2] != storage) goto done;
        const uint32_t type = p[3];
        const uint32_t *t = link_pad_def(ids, bound, type);
        if (!t) goto done;
        const uint16_t flags = ids[i].flags & ~LINK_PAD_ENTRY;
        uint32_t n;
        int is_float;
        if (flags & LINK_PAD_BUILTIN) {
            if (flags & LINK_PAD_LOCATION) goto done;
            if (!vertex) continue;
            n = link_pad_components(ids, bound, type, &is_float);
            if (!n) goto done;
        } else if (vertex && !flags && (t[0] & 0xffff) == SpvOpTypeStruct) {
            n = link_pad_builtin_block(ids, bound, type);
            if (!n) goto done;
        } else {
            const uint32_t loc = ids[i].location;
            if (!(flags & LINK_PAD_LOCATION) || loc >= LINK_PAD_LOCATIONS ||
                (vertex && loc >= limit / 4)) goto done;
            const uint32_t bit = UINT32_C(1) << loc;
            if ((used & bit) || (vertex && (miss & bit))) goto done;
            used |= bit;
            n = link_pad_components(ids, bound, type, &is_float);
            if (!n) goto done;
            // User arrays/structs/matrices cannot alias any location in a successful proof.
            if (!vertex && (miss & bit)) {
                const uint16_t allowed = LINK_PAD_LOCATION | LINK_PAD_FLAT | LINK_PAD_NOPERSPECTIVE |
                                         LINK_PAD_CENTROID | LINK_PAD_SAMPLE;
                if (!is_float || (flags & ~allowed) ||
                    ((flags & LINK_PAD_FLAT) && (flags & LINK_PAD_NOPERSPECTIVE))) goto done;
                slots[loc] = (struct link_pad_slot){flags, n};
                *total += n;
            } else if (flags & LINK_PAD_OTHER) {
                // Other qualifiers (e.g. Component) can change slot occupancy.
                goto done;
            }
        }
        if (vertex) *total += n;
    }
    if (!vertex && (used & miss) != miss) goto done;
    for (uint32_t i = 1; vertex && i < bound; ++i) {
        const uint32_t *q = ids[i].def;
        if (!q || q[0] != ((4u << 16) | SpvOpTypePointer) || q[2] != SpvStorageClassOutput) continue;
        for (unsigned n = 1; n <= 4; ++n)
            if (m->vectors[n] && q[3] == m->vectors[n]) m->pointers[n] = i;
    }
    ok = 1;
done:
    free(ids);
    return ok;
}

// Only LibPack's standalone VS/FS use identical guest-to-host locations. Match linked Ryujinx:
// initialize the FS-read user components to (0, 0, 0, 1) before the producer body.
// Built-in gl_PerVertex is counted, including its fixed clip/cull distance arrays.
// On success the caller owns a new VS, and neither input module has been changed.
static int s2a_spirv_vs_link_pad(const uint32_t *vs, size_t vs_bytes, const uint32_t *fs, size_t fs_bytes,
                               uint64_t missing, uint32_t limit, uint32_t **out, size_t *out_bytes, int *oom) {
    *oom = 0;
    *out = NULL;
    *out_bytes = 0;
    if (!missing || missing > UINT32_MAX || !limit) return 0;

    struct link_pad_slot slots[LINK_PAD_LOCATIONS] = {{0}};
    struct link_pad_module vm = {0}, fm = {0};
    uint32_t vs_components = 0, add_components = 0, count = 0;
    const uint32_t miss = (uint32_t)missing;
    if (!link_pad_interface(fs, fs_bytes, miss, 0, limit, &fm, slots, &add_components, oom) ||
        !link_pad_interface(vs, vs_bytes, miss, 1, limit, &vm, slots, &vs_components, oom) ||
        vs_components + add_components > limit) return 0;

    for (unsigned i = 0; i < LINK_PAD_LOCATIONS; ++i) {
        if (!slots[i].components) continue;
        if (i >= limit / 4) return 0;
        ++count;
    }
    const uint32_t entry_wc = vs[vm.entry_at] >> 16;
    if (entry_wc + count > UINT16_MAX) return 0;
    const size_t words = vs_bytes / 4, entry_end = vm.entry_at + entry_wc;
    // Per slot: interface ID, 3 decorations, vector/pointer/value/global/store.
    uint32_t *patched = malloc((words + 11u + 34u * count) * sizeof *patched);
    if (!patched) { *oom = 1; return 0; }

    uint32_t bound = vs[3], var[LINK_PAD_LOCATIONS] = {0}, values[5] = {0};
    uint32_t *dst = patched;
#define LINK_PAD_COPY(first, last) do { \
    const size_t span = (last) - (first); \
    memcpy(dst, vs + (first), span * sizeof *dst); dst += span; \
} while (0)
#define LINK_PAD_EMIT(op, ...) do { \
    const uint32_t operands[] = {__VA_ARGS__}; \
    *dst++ = ((sizeof operands / sizeof *dst + 1u) << 16) | (op); \
    memcpy(dst, operands, sizeof operands); dst += sizeof operands / sizeof *dst; \
} while (0)

    LINK_PAD_COPY(0, entry_end);
    patched[vm.entry_at] = ((entry_wc + count) << 16) | SpvOpEntryPoint;
    for (unsigned i = 0; i < LINK_PAD_LOCATIONS; ++i)
        if (slots[i].components) *dst++ = var[i] = bound++;
    LINK_PAD_COPY(entry_end, vm.types_at);
    for (unsigned i = 0; i < LINK_PAD_LOCATIONS; ++i) {
        if (!var[i]) continue;
        LINK_PAD_EMIT(SpvOpDecorate, var[i], SpvDecorationLocation, i);
        if (slots[i].flags & LINK_PAD_FLAT) LINK_PAD_EMIT(SpvOpDecorate, var[i], SpvDecorationFlat);
        if (slots[i].flags & LINK_PAD_NOPERSPECTIVE) LINK_PAD_EMIT(SpvOpDecorate, var[i], SpvDecorationNoPerspective);
    }
    LINK_PAD_COPY(vm.types_at, vm.functions_at);
    if (!vm.f32) {
        vm.vectors[1] = vm.f32 = bound++;
        LINK_PAD_EMIT(SpvOpTypeFloat, vm.f32, 32);
    }
    const uint32_t zero = bound++, one = bound++;
    values[1] = zero;
    LINK_PAD_EMIT(SpvOpConstant, vm.f32, zero, 0);
    LINK_PAD_EMIT(SpvOpConstant, vm.f32, one, 0x3f800000u);
    for (unsigned i = 0; i < LINK_PAD_LOCATIONS; ++i) {
        if (!var[i]) continue;
        const unsigned n = slots[i].components;
        if (!vm.vectors[n]) {
            vm.vectors[n] = bound++;
            LINK_PAD_EMIT(SpvOpTypeVector, vm.vectors[n], vm.f32, n);
        }
        if (!vm.pointers[n]) {
            vm.pointers[n] = bound++;
            LINK_PAD_EMIT(SpvOpTypePointer, vm.pointers[n], SpvStorageClassOutput, vm.vectors[n]);
        }
        if (!values[n]) {
            values[n] = bound++;
            if (n == 2) LINK_PAD_EMIT(SpvOpConstantComposite, vm.vectors[n], values[n], zero, zero);
            if (n == 3) LINK_PAD_EMIT(SpvOpConstantComposite, vm.vectors[n], values[n], zero, zero, zero);
            if (n == 4) LINK_PAD_EMIT(SpvOpConstantComposite, vm.vectors[n], values[n], zero, zero, zero, one);
        }
        LINK_PAD_EMIT(SpvOpVariable, vm.pointers[n], var[i], SpvStorageClassOutput);
    }
    LINK_PAD_COPY(vm.functions_at, vm.store_at);
    for (unsigned i = 0; i < LINK_PAD_LOCATIONS; ++i)
        if (var[i]) LINK_PAD_EMIT(SpvOpStore, var[i], values[slots[i].components]);
    LINK_PAD_COPY(vm.store_at, words);
#undef LINK_PAD_EMIT
#undef LINK_PAD_COPY

    patched[3] = bound;
    *out = patched;
    *out_bytes = (dst - patched) * sizeof *patched;
    return 1;
}
