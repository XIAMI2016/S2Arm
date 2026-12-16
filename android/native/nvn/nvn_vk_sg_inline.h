// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Vulkan module rewrite: inline helper functions that contain subgroup operations into their callers.
//
// The shader generator emits SHFL as a helper function (value / index / mask in, "in range" out through a Function
// pointer) that calls OpGroupNonUniformShuffle; every call site calls it. Qualcomm's Adreno 7xx compiler
// (libllvm-qgl.so, several driver builds on Adreno 732 / 750) dies with a null read at +0x48 while building pipelines
// whose module has a subgroup operation inside a called function; the same modules build on Adreno 830 and elsewhere.
// Inlining keeps the semantics exactly (same instructions, same order, per call site) and leaves no subgroup operation
// outside the entry point, so the device compiler never sees that shape. Done on the device for every module, so the
// offline library already shipped inside .s2arm packs is covered without re-packing.
//
// Handled callee shape (every such function the generator emits): not an entry point, exactly one block ending in
// OpReturnValue, no calls, and a body made only of OpVariable plus instructions whose operands are all ids (load / store
// without memory operands, access chain, conversions, arithmetic, logic, comparison, select, shifts, bit operations,
// Elect .. Ballot, Shuffle*). Its local variables move to the start of the caller's first block, its result ids are
// renumbered per call site, and the call's result becomes an OpCopyObject of the returned value; the callee and its
// debug names are then removed.
// A function with a subgroup operation that does not have this shape, or a decoration on anything inside it ->
// module unchanged, status NVK_SGI_UNSUPPORTED. No such function -> unchanged, status NVK_SGI_UNCHANGED.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NVK_SGI_UNCHANGED = 0, NVK_SGI_INLINED = 1, NVK_SGI_UNSUPPORTED = -1 };
enum { NVK_SGI_MAX_FN = 512 };

// Body opcodes whose every word after the opcode word is an id (result type, result, operands).
static int nvk_sgi_all_ids(uint32_t op, uint32_t wc) {
    if (op == 61) return wc == 4;                                   // OpLoad, no memory operands
    if (op == 62) return wc == 3;                                   // OpStore, no memory operands
    if (op == 65 || op == 80 || op == 83 || op == 124) return 1;    // AccessChain, CompositeConstruct, CopyObject, Bitcast
    if (op >= 109 && op <= 115) return 1;                           // ConvertFToU .. FConvert
    if (op >= 126 && op <= 141) return 1;                           // SNegate .. FMod
    if (op >= 164 && op <= 191) return 1;                           // LogicalEqual .. FUnordGreaterThanEqual (incl. Select)
    if (op >= 194 && op <= 205) return 1;                           // shifts, bitwise, bit field, BitReverse, BitCount
    if (op >= 333 && op <= 339) return 1;                           // GroupNonUniform Elect .. Ballot
    if (op >= 345 && op <= 348) return 1;                           // GroupNonUniform Shuffle / Xor / Up / Down
    return 0;
}

struct nvk_sgi_fn {
    uint32_t id, beg, end;       // OpFunction offset, OpFunctionEnd offset
    uint32_t body, ret;          // first instruction after the OpLabel, the OpReturnValue offset (candidates)
    uint32_t nparam, param0;     // parameter count, offset of the first OpFunctionParameter
    uint32_t nvar;               // OpVariable count in the body (candidates)
    int entry, cand, sg;
};

// Returns a malloc'd rewritten module and sets *out_words / *sites / *status = NVK_SGI_INLINED, or NULL with *status
// NVK_SGI_UNCHANGED / NVK_SGI_UNSUPPORTED (bad input counts as unsupported).
static uint32_t *nvn_vk_sg_inline(const uint32_t *w, uint32_t n, uint32_t *out_words, uint32_t *sites, int *status) {
    *status = NVK_SGI_UNSUPPORTED; *out_words = 0; *sites = 0;
    if (!w || n < 5 || w[0] != 0x07230203u || w[3] == 0 || w[3] > (1u << 22)) return NULL;
    const uint32_t bound = w[3];
    struct nvk_sgi_fn *fn = calloc(NVK_SGI_MAX_FN, sizeof *fn);
    uint32_t *entries = calloc(64, sizeof *entries);
    uint8_t *owned = calloc(bound, 1);            // id -> 1 + index of the candidate defining it (0: not in a candidate)
    uint32_t *map = calloc(bound, sizeof *map);   // per call site: candidate-defined id -> id in the caller
    uint32_t *out = NULL, *site_var0 = NULL;      // site_var0: per call site of one caller, the first id of its hoisted variables
    uint32_t nfn = 0, nentry = 0, first_fn = 0, ncand = 0, nsite = 0, extra = 0;
    int ok = fn && entries && owned && map;
    // Pass 1: functions, entry points, shape of each function that holds a subgroup operation.
    struct nvk_sgi_fn *cur = NULL;
    for (uint32_t i = 5; ok && i < n;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > n) { ok = 0; break; }
        if (op == 15 && wc >= 3) { if (nentry < 64) entries[nentry++] = w[i + 2]; else ok = 0; }
        else if (op == 54 && wc == 5) {
            if (cur || nfn == NVK_SGI_MAX_FN) { ok = 0; break; }
            if (!first_fn) first_fn = i;
            cur = &fn[nfn++]; memset(cur, 0, sizeof *cur); cur->id = w[i + 2]; cur->beg = i; cur->cand = 1;
        } else if (op == 56) {
            if (!cur) { ok = 0; break; }
            cur->end = i;
            const uint32_t last = cur->ret ? cur->ret + (w[cur->ret] >> 16) : 0;
            if (cur->ret == 0 || last != i || cur->body == 0) cur->cand = 0;
            cur = NULL;
        } else if (cur) {
            if (op == 55) { if (!cur->nparam++) cur->param0 = i; if (cur->body) cur->cand = 0; }
            else if (op == 248) { if (cur->body) cur->cand = 0; else cur->body = i + wc; }
            else if (op == 254 && wc == 2) { if (cur->ret) cur->cand = 0; cur->ret = i; }
            else if (op == 59 && (wc == 4 || wc == 5) && w[i + 3] == 7) cur->nvar++;   // StorageClass Function
            else {
                if (op >= 333 && op <= 366) cur->sg = 1;
                if (!nvk_sgi_all_ids(op, wc) || cur->ret) cur->cand = 0;
            }
        }
        i += wc;
    }
    if (ok && cur) ok = 0;
    if (!ok) goto done;
    for (uint32_t f = 0; f < nfn; f++) {
        for (uint32_t e = 0; e < nentry; e++) if (entries[e] == fn[f].id) fn[f].entry = 1;
        if (!fn[f].sg || fn[f].entry) { fn[f].cand = 0; continue; }
        if (!fn[f].cand || ncand == 254) { *status = NVK_SGI_UNSUPPORTED; ok = 0; goto done; }
        fn[f].cand = 1 + (int)ncand++;
    }
    if (!ncand) { *status = NVK_SGI_UNCHANGED; ok = 0; goto done; }
    // Ids defined inside candidates (function, parameters, body results).
    for (uint32_t f = 0; f < nfn; f++) {
        if (!fn[f].cand) continue;
        const uint8_t tag = (uint8_t)fn[f].cand;
        owned[fn[f].id] = tag;
        for (uint32_t i = fn[f].beg + (w[fn[f].beg] >> 16); i < fn[f].end; i += w[i] >> 16) {
            const uint32_t op = w[i] & 0xffff;
            if (op == 248 || op == 254 || op == 62) continue;
            if (w[i + 2] >= bound) { ok = 0; goto done; }
            owned[w[i + 2]] = tag;
        }
    }
    // Decorations on candidate ids are not carried over; calls to candidates must match their parameter count.
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if ((op == 71 || op == 72 || op == 332 || op == 5632 || op == 5633) && wc >= 2 && w[i + 1] < bound && owned[w[i + 1]]) {
            ok = 0; goto done;
        }
        if (op == 74) for (uint32_t k = 2; k < wc; k++) if (w[i + k] < bound && owned[w[i + k]]) { ok = 0; goto done; }
        if (op == 57 && wc >= 4 && w[i + 3] < bound && owned[w[i + 3]]) {
            const struct nvk_sgi_fn *c = NULL;
            for (uint32_t f = 0; f < nfn; f++) if (fn[f].cand && fn[f].id == w[i + 3]) c = &fn[f];
            if (!c) { ok = 0; goto done; }   // a call into a candidate's body id: malformed
            if (wc != 4 + c->nparam) { ok = 0; goto done; }
            for (uint32_t f = 0; f < nfn; f++) if (fn[f].cand && i > fn[f].beg && i < fn[f].end) { ok = 0; goto done; }
            nsite++;
            extra += (c->ret - c->body) + 4;
        }
    }
    if (!nsite) { *status = NVK_SGI_UNCHANGED; ok = 0; goto done; }   // helpers nobody calls: leave the module as it is
    // Sized by the module's own call count: a fixed bound left shaders with more sites un-inlined, and those still crashed.
    site_var0 = malloc((size_t)nsite * sizeof *site_var0);
    out = malloc(((size_t)n + extra) * sizeof *out);
    if (!out || !site_var0) { ok = 0; goto done; }
    uint32_t o = 0, next = bound;
    memcpy(out, w, 5 * sizeof *w); o = 5;
    // Module section: drop OpName / OpMemberName of candidate ids.
    for (uint32_t i = 5; i < first_fn; i += w[i] >> 16) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if ((op == 5 || op == 6) && wc >= 2 && w[i + 1] < bound && owned[w[i + 1]]) continue;
        memcpy(out + o, w + i, wc * sizeof *w); o += wc;
    }
    for (uint32_t f = 0; f < nfn; f++) {
        if (fn[f].cand) continue;
        // Call sites in this function, in order: their callee variables are declared at the top of the first block.
        int in_vars = 0, vars_done = 0;
        uint32_t nsf = 0;
        for (uint32_t i = fn[f].beg; i <= fn[f].end; i += w[i] >> 16)
            if ((w[i] & 0xffff) == 57 && (w[i] >> 16) >= 4 && w[i + 3] < bound && owned[w[i + 3]]) {
                const struct nvk_sgi_fn *c = NULL;
                for (uint32_t g = 0; g < nfn; g++) if (fn[g].cand && fn[g].id == w[i + 3]) c = &fn[g];
                site_var0[nsf++] = next; next += c->nvar;
            }
        uint32_t si = 0;
        for (uint32_t i = fn[f].beg; i <= fn[f].end;) {
            const uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
            if (in_vars && !vars_done && op != 59 && op != 8 && op != 317) {   // after the block's OpVariable run (OpLine / OpNoLine may sit in it)
                // Hoisted variables: one set per call site, same type / initializer as the callee's.
                uint32_t s = 0;
                for (uint32_t j = fn[f].beg; j <= fn[f].end; j += w[j] >> 16) {
                    if ((w[j] & 0xffff) != 57 || (w[j] >> 16) < 4 || w[j + 3] >= bound || !owned[w[j + 3]]) continue;
                    const struct nvk_sgi_fn *c = NULL;
                    for (uint32_t g = 0; g < nfn; g++) if (fn[g].cand && fn[g].id == w[j + 3]) c = &fn[g];
                    uint32_t v = site_var0[s++];
                    for (uint32_t k = c->body; k < c->ret; k += w[k] >> 16)
                        if ((w[k] & 0xffff) == 59) {
                            const uint32_t kc = w[k] >> 16;
                            if (kc == 5 && w[k + 4] < bound && owned[w[k + 4]]) { ok = 0; goto done; }
                            out[o] = w[k]; out[o + 1] = w[k + 1]; out[o + 2] = v++; out[o + 3] = 7;
                            if (kc == 5) out[o + 4] = w[k + 4];
                            o += kc;
                        }
                }
                vars_done = 1;
            }
            if (op == 248 && !in_vars) in_vars = 1;
            if (op == 57 && wc >= 4 && w[i + 3] < bound && owned[w[i + 3]]) {
                const struct nvk_sgi_fn *c = NULL;
                for (uint32_t g = 0; g < nfn; g++) if (fn[g].cand && fn[g].id == w[i + 3]) c = &fn[g];
                // Map: parameters -> arguments, variables -> hoisted ids, results -> fresh ids.
                uint32_t p = c->param0, v = site_var0[si++];
                for (uint32_t k = 0; k < c->nparam; k++, p += w[p] >> 16) map[w[p + 2]] = w[i + 4 + k];
                for (uint32_t k = c->body; k < c->ret; k += w[k] >> 16) {
                    const uint32_t kop = w[k] & 0xffff;
                    if (kop == 59) map[w[k + 2]] = v++;
                    else if (kop != 62) map[w[k + 2]] = next++;
                }
                for (uint32_t k = c->body; k < c->ret; k += w[k] >> 16) {
                    const uint32_t kc = w[k] >> 16, kop = w[k] & 0xffff;
                    if (kop == 59) continue;
                    out[o] = w[k];
                    for (uint32_t m = 1; m < kc; m++) out[o + m] = w[k + m] < bound && owned[w[k + m]] ? map[w[k + m]] : w[k + m];
                    o += kc;
                }
                const uint32_t rv = w[c->ret + 1];
                out[o] = 4u << 16 | 83; out[o + 1] = w[i + 1]; out[o + 2] = w[i + 2];
                out[o + 3] = rv < bound && owned[rv] ? map[rv] : rv;
                o += 4;
                i += wc;
                continue;
            }
            memcpy(out + o, w + i, wc * sizeof *w); o += wc;
            i += wc;
        }
    }
    // Anything after the last function (nothing is legal there, but keep it byte-for-byte if present).
    {
        uint32_t tail = 0;
        for (uint32_t f = 0; f < nfn; f++) if (fn[f].end + 1 > tail) tail = fn[f].end + 1;
        if (tail && tail < n) { memcpy(out + o, w + tail, (n - tail) * sizeof *w); o += n - tail; }
    }
    out[3] = next;
    *out_words = o; *sites = nsite; *status = NVK_SGI_INLINED;
done:
    if (!ok) { free(out); out = NULL; }
    free(fn); free(entries); free(owned); free(map); free(site_var0);
    return out;
}
