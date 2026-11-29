// SPDX-License-Identifier: GPL-3.0-only
// KV-cache manager gate.
//
// The manager owns the context-sized buffers and the valid length. This probe
// pins the parts that a later context-length change and prefix reuse depend on:
//
//   1. the reported byte counts match the allocation formulas;
//   2. a forward pass appends exactly one position and refuses a gap;
//   3. reset starts a new sequence and reproduces the same logits;
//   4. truncate plus replay reproduces the same logits as a full prefill;
//   5. free returns the struct to zero.
//
// It uses the committed synthetic fixture, so it needs no research weights.
//
// Usage: kv_probe [model.m8]

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/kv_cache.h"
#include "rt_core.h"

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

static void copy_logits(const rt_core_t *c, float *dst)
{
    memcpy(dst, c->llm.logits, (size_t)c->llm.vocab_size * sizeof(float));
}

static bool same_logits(const float *a, const float *b, int n)
{
    return memcmp(a, b, (size_t)n * sizeof(float)) == 0;
}

int main(int argc, char **argv)
{
    const char *model = argc > 1 ? argv[1] : "../models/synthetic48-q8.m8";

    rt_core_t core;
    rt_core_init(&core);
    int rc = rt_core_load(&core, model);
    check(rc == RT_OK, "load the fixture");
    if (rc != RT_OK) {
        printf("kv checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }

    llm_t *m = &core.llm;
    kv_cache_t *kv = &m->kv;

    // 1. Byte counts. The formulas are the ones docs/ALLOCATIONS.md lists.
    size_t pos = (size_t)m->n_layers * m->ctx;
    size_t fp32 = 2 * pos * (size_t)m->kv_dim * sizeof(float);
    size_t int8 = 2 * pos * (size_t)m->kv_dim +
                  2 * pos * (size_t)m->n_kv_heads * sizeof(float);
    size_t hot = 2 * (size_t)m->n_layers * m->n_kv_heads * kv->hot *
                 (size_t)m->head_size * sizeof(float);
    size_t rope = 2 * (size_t)m->ctx * (size_t)(m->dim / 2) * sizeof(float);
    check(kv->capacity == m->ctx, "capacity equals the configured context");
    check(kv->length == 0, "a freshly loaded cache is empty");
    check(kv_cache_fp32_bytes(kv) == fp32, "fp32 byte count matches");
    check(kv_cache_int8_bytes(kv) == int8, "int8 byte count matches");
    check(kv_cache_hot_bytes(kv) == hot, "hot window byte count matches");
    check(kv_cache_rope_bytes(kv) == rope, "rotary byte count matches");
    check(kv_cache_fast8(kv) == (m->head_size == 8),
          "fast-path flag follows the head size");

    // 2. A forward pass appends one position. The fixture is 12-wide, so it
    // uses the fp32 cache; the length rule is the same on both paths.
    int ids[64];
    int n = rt_core_encode(&core, "Once upon a time there was a small robot.",
                           1, ids, 64);
    check(n > 0, "encode a prompt");
    if (n <= 0) {
        printf("kv checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }

    float *ref = malloc((size_t)m->vocab_size * sizeof(float));
    float *tmp = malloc((size_t)m->vocab_size * sizeof(float));
    check(ref && tmp, "allocate the comparison buffers");
    if (!ref || !tmp) {
        return 1;
    }

    bool forwarded = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, m->logits) != 0) {
            forwarded = false;
            break;
        }
    }
    check(forwarded, "prefill the prompt");
    check(kv->length == n, "length equals the prefilled token count");
    copy_logits(&core, ref);

    // A gap is refused and does not move the length.
    int gap = rt_core_forward(&core, ids[0], n + 1, m->logits);
    check(gap != 0, "a forward with a gap is refused");
    check(kv->length == n, "a refused forward leaves the length unchanged");

    // A position at or beyond the capacity is refused for the same reason:
    // the cache has no slot, and the caller has to reset or use a longer
    // context.
    int over = rt_core_forward(&core, ids[0], m->ctx, m->logits);
    check(over != 0, "a forward past the capacity is refused");
    check(kv->length == n, "a refused overflow leaves the length unchanged");

    // 3. Reset starts a new sequence with identical arithmetic.
    rt_core_reset_cache(&core);
    check(kv->length == 0, "reset empties the cache");
    forwarded = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, m->logits) != 0) {
            forwarded = false;
            break;
        }
    }
    check(forwarded, "replay the prompt after reset");
    check(same_logits(ref, m->logits, m->vocab_size),
          "reset replay reproduces the logits bit for bit");

    // 4. Truncate to a prefix and replay the tail. This is the operation
    // prefix reuse performs; the result must be identical to a full prefill.
    int keep = n / 2;
    kv_cache_truncate(kv, keep);
    check(kv->length == keep, "truncate keeps the requested prefix");
    forwarded = true;
    for (int i = keep; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, m->logits) != 0) {
            forwarded = false;
            break;
        }
    }
    check(forwarded, "replay the tail after truncate");
    check(same_logits(ref, m->logits, m->vocab_size),
          "truncate plus replay reproduces the logits bit for bit");

    // 5. Prefix reuse. The generation path records the prompt it has in the
    // cache and starts the next call from the longest valid prefix.
    rt_core_reset_cache(&core);
    int start = rt_core_begin_prompt(&core, ids, n);
    check(start == 0, "a cleared cache reuses nothing");
    for (int i = 0; i < n; i++) {
        rt_core_forward(&core, ids[i], i, m->logits);
    }
    rt_core_end_prompt(&core, ids, n);
    check(core.prefix_len == n, "the prompt prefix is retained");

    start = rt_core_begin_prompt(&core, ids, n);
    check(start == n - 1, "an identical prompt reuses all but the last token");
    check(kv->length == n - 1, "reuse truncates to the common prefix");
    check(rt_core_forward(&core, ids[n - 1], n - 1, m->logits) == 0,
          "forward the final prompt token");
    rt_core_end_prompt(&core, ids, n);
    check(same_logits(ref, m->logits, m->vocab_size),
          "reuse plus one forward reproduces the logits bit for bit");

    // A prompt that differs near the end reuses exactly the common tokens.
    int mod[64];
    memcpy(mod, ids, (size_t)n * sizeof(int));
    mod[n - 2] ^= 1;
    start = rt_core_begin_prompt(&core, mod, n);
    check(start == n - 2, "a shared prefix reuses the common tokens");
    for (int i = start; i < n; i++) {
        rt_core_forward(&core, mod[i], i, m->logits);
    }
    rt_core_end_prompt(&core, mod, n);
    copy_logits(&core, tmp);

    // The same result from a cold cache proves the reused positions were
    // identical, not merely accepted.
    rt_core_reset_cache(&core);
    for (int i = 0; i < n; i++) {
        rt_core_forward(&core, mod[i], i, m->logits);
    }
    check(same_logits(tmp, m->logits, m->vocab_size),
          "reuse reproduces a cold prefill of the modified prompt");

    // A different first token cannot reuse anything.
    mod[0] = (ids[0] + 1) % m->vocab_size;
    start = rt_core_begin_prompt(&core, mod, n);
    check(start == 0, "a different first token reuses nothing");

    // A changed identity refuses reuse even when the ids match.
    rt_core_reset_cache(&core);
    start = rt_core_begin_prompt(&core, ids, n);
    for (int i = start; i < n; i++) {
        rt_core_forward(&core, ids[i], i, m->logits);
    }
    rt_core_end_prompt(&core, ids, n);
    core.prefix_fp ^= 1u;
    start = rt_core_begin_prompt(&core, ids, n);
    check(start == 0, "a changed identity refuses reuse");

    // resetContext() forgets the retained prefix along with the sequence.
    rt_core_reset_cache(&core);
    check(core.prefix_len == 0, "reset forgets the retained prefix");
    check(rt_core_begin_prompt(&core, ids, n) == 0,
          "no reuse after an explicit reset");

    // 6. A configured context sizes the caches and changes nothing else. The
    // arithmetic for the first n positions must be identical to the full
    // context run above.
    size_t full_fp32 = kv_cache_fp32_bytes(kv);
    rt_core_free(&core);
    rt_core_init(&core);
    rc = rt_core_load_ctx(&core, model, 64);
    check(rc == RT_OK, "load with a 64-position context");
    if (rc != RT_OK) {
        printf("kv checks=%d fails=%d\n", g_checks, g_fails);
        return 1;
    }
    m = &core.llm;
    kv = &m->kv;
    check(m->ctx == 64, "configured context is applied");
    check(kv->capacity == 64, "KV capacity follows the configured context");
    check(kv_cache_fp32_bytes(kv) < full_fp32,
          "a short context allocates fewer KV bytes");
    forwarded = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, m->logits) != 0) {
            forwarded = false;
            break;
        }
    }
    check(forwarded, "prefill inside the configured context");
    check(same_logits(ref, m->logits, m->vocab_size),
          "a short context reproduces the full-context logits");

    // A context below the sanity floor or above seq is refused, and the live
    // model is untouched.
    check(rt_core_load_ctx(&core, model, RT_CTX_MIN - 1) == RT_ERR_ARG,
          "a context below the sanity floor is refused");
    check(rt_core_load_ctx(&core, model, m->seq_len + 1) == RT_ERR_ARG,
          "a context above the model sequence is refused");
    check(core.model_loaded && core.llm.ctx == 64,
          "a refused context leaves the live model in place");
    rt_core_reset_cache(&core);
    forwarded = true;
    for (int i = 0; i < n; i++) {
        if (rt_core_forward(&core, ids[i], i, m->logits) != 0) {
            forwarded = false;
            break;
        }
    }
    check(forwarded && same_logits(ref, m->logits, m->vocab_size),
          "the live model still generates after a refused context");

    // 7. Commit order is enforced at the manager boundary too.
    check(kv_cache_commit(kv, n + 1) != 0, "commit refuses a gap");
    check(kv_cache_commit(kv, -1) != 0, "commit refuses a negative position");
    kv_cache_truncate(kv, 0);
    check(kv_cache_commit(kv, 0) == 0, "commit accepts the next position");
    check(kv->length == 1, "commit advances the length");

    // 8. Free zeroes the struct.
    kv_cache_free(kv);
    check(kv->k == NULL && kv->v == NULL && kv->capacity == 0 &&
              kv->length == 0,
          "free returns the manager to zero");

    free(ref);
    free(tmp);
    rt_core_free(&core);

    printf("kv checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
