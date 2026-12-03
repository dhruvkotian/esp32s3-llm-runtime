// SPDX-License-Identifier: GPL-3.0-only
// The documented shape envelope, exposed to applications.
//
// A model can be structurally valid and still outside what this build runs:
// too many layers for the arena policy, a head count that does not divide the
// embedding, a vocabulary too small for the byte tokenizer. The runtime
// enforces the envelope at load time (see docs/ENVELOPE.md); this header lets
// an application ask the same question before it stages a candidate, and lets
// inspect() report it alongside the other compatibility checks.
//
// The numbers live in src/core/llm.h so there is one source of truth. This
// module only re-exports them and converts the core's reason string into a
// runtime error code.

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "rt_errors.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int dim_min, dim_max;
    int hidden_min, hidden_max;
    int layers_min, layers_max;
    int heads_min, heads_max;
    int kv_heads_min, kv_heads_max;
    int head_size_min, head_size_max;
    int vocab_min, vocab_max;
    int seq_min, seq_max;
    bool dim_must_be_even;
    bool ctx_clamped_to_seq;
    int ctx_min, ctx_max;
} rt_envelope_t;

// Fill *e with the bounds this build enforces. Never fails.
void rt_envelope_get(rt_envelope_t *e);

// RT_OK when the shape is inside the envelope, RT_ERR_UNSUPPORTED otherwise.
// On failure `why` (may be NULL) receives the first violated rule, truncated
// to why_cap. `ctx` follows llm_init_config(): absent, zero or larger than
// `seq` means "use seq".
int rt_shape_check(int dim, int hidden, int layers, int heads, int kv_heads,
                   int vocab, int seq, int ctx, char *why, size_t why_cap);

// Which K/V cache kernel this shape selects: "int8" for head sizes 8, 16
// and 32, "fp32" for every other head size. The weights stay int8 in both
// cases. The envelope refuses head_size 8 with an odd kv_heads count above
// one, so this answer is exact for every accepted shape.
const char *rt_kv_kernel(int dim, int heads);

#ifdef __cplusplus
}
#endif
