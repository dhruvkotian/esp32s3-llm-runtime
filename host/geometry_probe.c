// SPDX-License-Identifier: GPL-3.0-only
// P2 attention geometry gate.
//
// One model per cell of the 8/16/32 head-size by 8/2/1 KV-head matrix is
// loaded, then the same token sequence is run twice through the int8 weight
// path: once with the int8 K/V cache and once with the fp32 K/V cache forced
// on. The int8 cache is the candidate; the fp32 cache is the reference for the
// identical weights and kernels.
//
// The hot window is exact by construction, so the first `hot` positions must
// match bit for bit. Past the hot window, the established runtime criterion is
// top-1 agreement. A 67-token sequence leaves positions 49..51 after the hot
// window, which covers all four-at-a-time tails (1, 2 and 3).
//
// Usage: geometry_probe <model.m8> <head_size> <kv_heads>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/kv_cache.h"
#include "rt_core.h"
#include "rt_envelope.h"

static int g_checks;
static int g_fails;

static void check(bool ok, const char *name)
{
    g_checks++;
    if (!ok) {
        g_fails++;
    }
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
}

static bool same_logits(const float *a, const float *b, int n)
{
    return memcmp(a, b, (size_t)n * sizeof(float)) == 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <model.m8> <head_size> <kv_heads>\n",
                argv[0]);
        return 2;
    }
    const char *path = argv[1];
    const int want_hs = atoi(argv[2]);
    const int want_kv = atoi(argv[3]);

    rt_core_t core;
    rt_core_init(&core);
    int rc = rt_core_load(&core, path);
    check(rc == RT_OK, "load the synthetic model");
    if (rc != RT_OK) {
        printf("geometry checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }
    llm_t *m = &core.llm;
    check(m->head_size == want_hs, "head size matches the matrix cell");
    check(m->n_kv_heads == want_kv, "KV-head count matches the matrix cell");
    check(m->n_heads == 8, "query-head count is eight");
    check(m->dim == 8 * want_hs, "dimension is query heads times head size");
    check(m->kv.int8_cache, "int8 K/V is active for this geometry");
    check(m->kv.q_stride == (want_hs == 32 ? 32 : 16),
          "packed query stride matches the head size");
    check(strcmp(rt_kv_kernel(m->dim, m->n_heads), "int8") == 0,
          "kernel selector reports int8");

    const int n = 67;
    check(n > m->kv.hot + 3, "sequence covers the int8 window and every tail");
    check(n <= m->ctx, "sequence fits the configured context");
    int ids[67];
    for (int i = 0; i < n; i++) {
        ids[i] = 1 + (i * 7 + want_kv) % (m->vocab_size - 1);
    }

    int *ref_ids = malloc((size_t)n * sizeof(int));
    int *got_ids = malloc((size_t)n * sizeof(int));
    float *ref_hot = malloc((size_t)m->kv.hot * (size_t)m->vocab_size *
                            sizeof(float));
    float *logits = malloc((size_t)m->vocab_size * sizeof(float));
    check(ref_ids && got_ids && ref_hot && logits,
          "allocate the comparison buffers");
    if (!ref_ids || !got_ids || !ref_hot || !logits) {
        return 1;
    }

    // Keep the arithmetic deterministic: no split, so both runs execute the
    // same heads in the same order on this thread.
    m->dc_disabled = true;

    // Reference: int8 weights, fp32 K/V cache.
    const bool saved = m->kv.int8_cache;
    m->kv.int8_cache = false;
    rt_core_reset_cache(&core);
    bool ok = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, logits) != 0) {
            ok = false;
            break;
        }
        ref_ids[i] = rt_core_argmax(logits, m->vocab_size);
        if (i < m->kv.hot) {
            memcpy(ref_hot + (size_t)i * m->vocab_size, logits,
                   (size_t)m->vocab_size * sizeof(float));
        }
    }
    check(ok, "reference run with the fp32 K/V cache");

    // Candidate: int8 weights and the int8 K/V cache.
    m->kv.int8_cache = saved;
    rt_core_reset_cache(&core);
    int first_bad = -1;
    int first_logit_bad = -1;
    ok = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, logits) != 0) {
            ok = false;
            break;
        }
        got_ids[i] = rt_core_argmax(logits, m->vocab_size);
        if (got_ids[i] != ref_ids[i] && first_bad < 0) {
            first_bad = i;
        }
        if (i < m->kv.hot &&
            !same_logits(logits, ref_hot + (size_t)i * m->vocab_size,
                         m->vocab_size) &&
            first_logit_bad < 0) {
            first_logit_bad = i;
        }
    }
    check(ok, "candidate run with the int8 K/V cache");
    check(first_logit_bad < 0,
          first_logit_bad < 0
              ? "hot window matches the fp32 reference bit for bit"
              : "hot window differs from the fp32 reference");
    check(first_bad < 0,
          first_bad < 0
              ? "top-1 agrees for every position, including the tails"
              : "top-1 differs from the fp32 reference");
    if (first_bad >= 0) {
        printf("      first top-1 difference at position %d: %d vs %d\n",
               first_bad, got_ids[first_bad], ref_ids[first_bad]);
    }

    free(ref_ids);
    free(got_ids);
    free(ref_hot);
    free(logits);
    rt_core_free(&core);
    printf("geometry hs=%d kv=%d checks=%d fails=%d\n", want_hs, want_kv,
           g_checks, g_fails);
    return g_fails ? 1 : 0;
}
