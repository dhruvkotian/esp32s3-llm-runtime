// SPDX-License-Identifier: GPL-3.0-only
// Public view of the shape envelope. See rt_envelope.h and docs/ENVELOPE.md.

#include "rt_envelope.h"

#include <stdio.h>
#include <string.h>

#include "core/llm.h"

void rt_envelope_get(rt_envelope_t *e)
{
    if (!e) {
        return;
    }
    memset(e, 0, sizeof(*e));
    e->dim_min = LLM_ENV_DIM_MIN;
    e->dim_max = LLM_ENV_DIM_MAX;
    e->hidden_min = LLM_ENV_HIDDEN_MIN;
    e->hidden_max = LLM_ENV_HIDDEN_MAX;
    e->layers_min = LLM_ENV_LAYERS_MIN;
    e->layers_max = LLM_ENV_LAYERS_MAX;
    e->heads_min = LLM_ENV_HEADS_MIN;
    e->heads_max = LLM_ENV_HEADS_MAX;
    e->kv_heads_min = LLM_ENV_KV_HEADS_MIN;
    e->kv_heads_max = LLM_ENV_KV_HEADS_MAX;
    e->head_size_min = LLM_ENV_HEAD_SIZE_MIN;
    e->head_size_max = LLM_ENV_HEAD_SIZE_MAX;
    e->vocab_min = LLM_ENV_VOCAB_MIN;
    e->vocab_max = LLM_ENV_VOCAB_MAX;
    e->seq_min = LLM_ENV_SEQ_MIN;
    e->seq_max = LLM_ENV_SEQ_MAX;
    e->dim_must_be_even = true;
    e->ctx_clamped_to_seq = true;
    e->ctx_min = 1;
    e->ctx_max = LLM_ENV_SEQ_MAX;
}

int rt_shape_check(int dim, int hidden, int layers, int heads, int kv_heads,
                   int vocab, int seq, int ctx, char *why, size_t why_cap)
{
    llm_shape_t s = { dim, hidden, layers, heads, kv_heads, vocab, seq, ctx };
    const char *r = NULL;
    int rc = llm_check_shape(&s, &r);
    if (why && why_cap) {
        if (rc == 0) {
            why[0] = '\0';
        } else {
            snprintf(why, why_cap, "%s", r ? r : "unsupported shape");
        }
    }
    return rc == 0 ? RT_OK : RT_ERR_UNSUPPORTED;
}

const char *rt_kv_kernel(int dim, int heads)
{
    if (dim <= 0 || heads <= 0) {
        return "fp32";
    }
    // The int8 K path addresses 16-byte records. Head sizes 8, 16 and 32
    // are supported; other sizes use the fp32 K/V cache. kv_cache_alloc()
    // applies the same rule, plus the even-kv-head requirement for the packed
    // 8-wide form.
    int head_size = dim / heads;
    return (head_size == 8 || head_size == 16 || head_size == 32)
               ? "int8" : "fp32";
}
