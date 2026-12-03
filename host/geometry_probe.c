// SPDX-License-Identifier: GPL-3.0-only
// P2 attention geometry gate.
//
// One model per cell of the 8/16/32 head-size by 8/2/1 KV-head matrix is
// loaded and exercised end to end. The checks cover the parts a logits-only
// comparison can hide:
//
//   * the loaded geometry and every projection shape
//   * the rotary table against its formula
//   * the query-to-KV head ratio
//   * the attention probabilities of the last query head at the final position
//   * the fixture's known answer, the target token, at every position
//   * the int8 K/V cache against the fp32 K/V cache on identical weights,
//     including positions past the hot window and every four-at-a-time tail
//
// The candidate logits are written to a dump file. tools/geometry_check.py
// compares that dump with an independent fp32 numpy reference, so agreement is
// evidence about the attention path, not just one runtime path against another.
//
// Usage: geometry_probe <model.m8> <head_size> <kv_heads> <target> <dump.bin> <id>...

#include <math.h>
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

static bool near(float a, float b, float tol)
{
    return fabsf(a - b) <= tol;
}

static void check_rope(const llm_t *m)
{
    const kv_cache_t *kv = &m->kv;
    check(kv->rope_stride == m->dim / 2,
          "rotary stride is the full dimension over two");
    if (!kv->rope_cos || !kv->rope_sin || kv->rope_stride != m->dim / 2) {
        return;
    }
    const int sample_pos[] = {0, 1, 7, 17, 63, m->ctx - 1};
    bool ok = true;
    for (size_t s = 0; s < sizeof(sample_pos) / sizeof(sample_pos[0]); s++) {
        int pos = sample_pos[s];
        if (pos < 0 || pos >= m->ctx) {
            continue;
        }
        for (int j = 0; j < kv->rope_stride; j++) {
            int i = j * 2;
            int head_dim = i % m->head_size;
            double freq = 1.0 / pow(10000.0, (double)head_dim /
                                    (double)m->head_size);
            double val = (double)pos * freq;
            size_t idx = (size_t)pos * kv->rope_stride + (size_t)j;
            if (!near(kv->rope_cos[idx], (float)cos(val), 1e-5f) ||
                !near(kv->rope_sin[idx], (float)sin(val), 1e-5f)) {
                ok = false;
                printf("      rotary mismatch at pos %d pair %d\n", pos, j);
                break;
            }
        }
        if (!ok) {
            break;
        }
    }
    check(ok, "rotary table matches the adjacent-pair formula");
}

int main(int argc, char **argv)
{
    if (argc < 7) {
        fprintf(stderr,
                "usage: %s <model.m8> <head_size> <kv_heads> <target> "
                "<dump.bin> <id>...\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    const int want_hs = atoi(argv[2]);
    const int want_kv = atoi(argv[3]);
    const int target = atoi(argv[4]);
    const char *dump_path = argv[5];
    const int n = argc - 6;

    rt_core_t core;
    rt_core_init(&core);
    int rc = rt_core_load(&core, path);
    check(rc == RT_OK, "load the deterministic checkpoint");
    if (rc != RT_OK) {
        printf("geometry hs=%d kv=%d checks=%d fails=%d\n", want_hs, want_kv,
               g_checks, g_fails);
        return 1;
    }
    llm_t *m = &core.llm;

    // Geometry and projection shapes. These are read from the loaded model,
    // not from the command line, so a fixture that silently packs the wrong
    // shape fails before any arithmetic runs.
    check(m->head_size == want_hs, "head size matches the matrix cell");
    check(m->n_kv_heads == want_kv, "KV-head count matches the matrix cell");
    check(m->n_heads == 8, "query-head count is eight");
    check(m->dim == 8 * want_hs, "dimension is query heads times head size");
    check(m->kv_dim == m->dim * m->n_kv_heads / m->n_heads,
          "KV dimension follows the head ratio");
    check(m->kv_mul == m->n_heads / m->n_kv_heads,
          "each KV head serves kv_mul query heads");
    check(m->wq.rows == m->n_layers * m->dim && m->wq.cols == m->dim,
          "Q projection is [layers*dim, dim]");
    check(m->wk.rows == m->n_layers * m->kv_dim && m->wk.cols == m->dim,
          "K projection is [layers*kv_dim, dim]");
    check(m->wv.rows == m->n_layers * m->kv_dim && m->wv.cols == m->dim,
          "V projection is [layers*kv_dim, dim]");
    check(m->wo.rows == m->n_layers * m->dim && m->wo.cols == m->dim,
          "output projection is [layers*dim, dim]");
    check(m->w1.rows == m->n_layers * m->hidden_dim &&
              m->w1.cols == m->dim,
          "FFN gate is [layers*hidden, dim]");
    check(m->w2.rows == m->n_layers * m->dim &&
              m->w2.cols == m->hidden_dim,
          "FFN down is [layers*dim, hidden]");
    check(m->w3.rows == m->n_layers * m->hidden_dim &&
              m->w3.cols == m->dim,
          "FFN up is [layers*hidden, dim]");
    check(m->tok_emb.rows == m->vocab_size && m->tok_emb.cols == m->dim,
          "tied token embedding is [vocab, dim]");

    check(m->kv.capacity == m->ctx, "K/V capacity matches the context");
    check(m->kv.head_size == m->head_size && m->kv.kv_heads == m->n_kv_heads,
          "cache geometry matches the model");
    check(m->kv.int8_cache, "int8 K/V is active for this head size");
    check(m->kv.q_stride == (want_hs == 32 ? 32 : 16),
          "packed query stride matches the head size");
    check(strcmp(rt_kv_kernel(m->dim, m->n_heads), "int8") == 0,
          "kernel selector reports int8");
    check_rope(m);

    check(n > m->kv.hot + 3, "sequence covers the int8 window and every tail");
    check(n <= m->ctx, "sequence fits the configured context");

    check(target >= 0 && target < m->vocab_size,
          "fixture target is in the vocabulary");

    int key_pos = -1;
    bool target_in_prompt = false;
    for (int i = 0; i < n; i++) {
        int id = atoi(argv[6 + i]);
        if (id == 7 && key_pos < 0) {
            key_pos = i;
        }
        if (id == target) {
            target_in_prompt = true;
        }
    }
    check(key_pos >= 0, "prompt contains the fixture key token");
    check(!target_in_prompt, "prompt does not contain the fixture target");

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

    // Reference: int8 weights, fp32 K/V cache. The K/V cache is a different
    // layout, not different weights. The hot window uses the same fp32 mirror,
    // but the candidate selects the LUT softmax while this run uses expf, so
    // the comparison below reports the float residual instead of requiring bit
    // identity.
    const bool saved = m->kv.int8_cache;
    m->kv.int8_cache = false;
    rt_core_reset_cache(&core);
    bool ok = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, atoi(argv[6 + i]), i, logits) != 0) {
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

    // The last query head's probabilities are the ones left in kv.att after
    // the final position. The fixture is built so that head attends to the
    // key; a wrong query-to-KV mapping changes the value it reads even when
    // the score peak stays on the key.
    if (ok && key_pos >= 0) {
        const float *att = m->kv.att;
        int peak = 0;
        for (int t = 1; t <= n - 1; t++) {
            if (att[t] > att[peak]) {
                peak = t;
            }
        }
        check(peak == key_pos, "last query head attends to the key position");
        check(att[key_pos] > 0.9f,
              "last query head puts most weight on the key");
        printf("      attention peak=%d weight=%.6f\n", peak,
               (double)att[key_pos]);
    }

    // Candidate: int8 weights and the int8 K/V cache.
    m->kv.int8_cache = saved;
    rt_core_reset_cache(&core);
    int first_bad = -1;
    int first_target_bad = -1;
    float hot_delta = 0.0f;
    ok = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, atoi(argv[6 + i]), i, logits) != 0) {
            ok = false;
            break;
        }
        got_ids[i] = rt_core_argmax(logits, m->vocab_size);
        if (got_ids[i] != ref_ids[i] && first_bad < 0) {
            first_bad = i;
        }
        if (got_ids[i] != target && first_target_bad < 0) {
            first_target_bad = i;
        }
        if (i < m->kv.hot) {
            for (int j = 0; j < m->vocab_size; j++) {
                float d = fabsf(logits[j] - ref_hot[(size_t)i *
                                  m->vocab_size + j]);
                if (d > hot_delta) {
                    hot_delta = d;
                }
            }
        }
    }
    check(ok, "candidate run with the int8 K/V cache");
    // The hot window uses the same fp32 K/V mirror, but the int8 path selects
    // the LUT softmax (fast=kv8) while the fp32 path uses expf. The residual
    // difference is float32 noise, so report it rather than requiring bit
    // identity; the top-1 check below covers the layout claim.
    printf("      hot-window max logit delta %.9g\n", (double)hot_delta);
    check(first_bad < 0,
          first_bad < 0
              ? "top-1 agrees for every position, including the tails"
              : "top-1 differs from the fp32 reference");
    if (first_bad >= 0) {
        printf("      first top-1 difference at position %d: %d vs %d\n",
               first_bad, got_ids[first_bad], ref_ids[first_bad]);
    }
    check(first_target_bad < 0,
          first_target_bad < 0
              ? "runtime predicts the fixture target at every position"
              : "runtime misses the fixture target");
    if (first_target_bad >= 0) {
        printf("      first target miss at position %d: %d not %d\n",
               first_target_bad, got_ids[first_target_bad], target);
    }

    if (ok) {
        m->kv.int8_cache = saved;
        rt_core_reset_cache(&core);
        FILE *f = fopen(dump_path, "wb");
        bool dump_ok = f != NULL;
        if (f) {
            const int32_t hdr[3] = {0x31444741, m->vocab_size, n};
            dump_ok = fwrite(hdr, sizeof(hdr), 1, f) == 1;
            for (int i = 0; i < n && dump_ok; i++) {
                if (rt_core_forward(&core, atoi(argv[6 + i]), i, logits) != 0) {
                    dump_ok = false;
                    break;
                }
                dump_ok = fwrite(logits, sizeof(float), m->vocab_size, f) ==
                          (size_t)m->vocab_size;
            }
            fclose(f);
        }
        check(dump_ok, "write the candidate logits dump");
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
