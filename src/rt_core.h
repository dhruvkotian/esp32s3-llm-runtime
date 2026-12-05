// SPDX-License-Identifier: GPL-3.0-only
// Layer 1 core facade over the validated ESP32-S3 int8 engine.
//
// This header is the only Layer 1 surface a host adapter should need. It does
// not change the arithmetic, the model format or the published defaults; it
// groups the existing calls in the order they must be made and owns the
// lifecycle of the engine objects.
//
// Layer 1 must not include Arduino.h, WiFi.h, HTTPClient.h, LittleFS.h or
// ParoClaw.h. It depends on the ESP-IDF through the engine sources only.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The engine headers are plain C and carry no extern "C" guards of their own.
// Wrap them here so C++ adapters link against the C symbols, without editing
// the byte-for-byte copies under src/core.
#ifdef __cplusplus
extern "C" {
#endif

#include "core/llm.h"
#include "core/model_lib.h"
#include "core/moe.h"
#include "core/tokenizer.h"
#include "rt_errors.h"

// One generation context. The engine has no per-model globals, so two cores do
// not corrupt each other; the SiLU/exp LUTs are initialised once per process.
//
// `active` keeps the validated blob of the loaded model in PSRAM. It is the
// rollback source: if a switch fails after the old arena has been freed, the
// old model is re-committed from these bytes. It costs one blob of PSRAM
// (290 KB for stories260K) and makes a failed switch recoverable without a
// second int8 arena, which does not fit on this board.
// The runtime retains the leading token ids of the last prompt so a later
// prompt with the same prefix can skip its prefill. The cap is deliberately
// fixed: a repeated system instruction is short, and a fixed array costs the
// same memory for every context length. A longer prompt still works; only its
// first RT_PREFIX_MAX tokens are eligible for reuse.
#define RT_PREFIX_MAX 256

// Expert source and hot-set selection. The default is the v0.3.0 resident
// sidecar with no hot set, so existing callers are unchanged.
typedef struct {
    int source;             // 0 resident, 1 streamed
    int policy;             // 0 disabled, 1 LRU, 2 order-aware, 3 static
    uint32_t capacity_bytes;  // 0 = two blocks, streamed only
    uint32_t static_mask;     // policy 3 only, bit e pins expert e
} rt_moe_config_t;

#define RT_MOE_CONFIG_DEFAULT { 0, 0, 0, 0 }

typedef struct {
    llm_t llm;
    tokenizer_t tok;
    model_stage_t active;
    char moe_path[64];      // last bound sidecar, for rollback
    char moe_partition[16]; // last bound partition label, for rollback
    bool moe_partition_mapped;  // the partition was bound through a mapping
    rt_moe_config_t moe_cfg;  // last bound source and policy, for rollback
    int ctx;                // effective context of the live model
    // Identity of the weights, so a retained prefix is never reused after a
    // model swap that happens to share the tokenizer.
    uint32_t weights_crc;
    // The retained prompt prefix. prefix_len == 0 means nothing is reusable.
    int prefix_len;
    uint32_t prefix_fp;     // identity of every input the prefix depends on
    uint16_t prefix_ids[RT_PREFIX_MAX];
    bool model_loaded;
    bool moe_bound;
} rt_core_t;

// The loader's sanity fingerprint walks up to 16 positions. A requested
// context below this cannot run it, so the loader refuses the request.
#define RT_CTX_MIN 16

// Zero the context. Safe to call on an already-zeroed struct.
void rt_core_init(rt_core_t *c);

// Load an .m8 model. A failed switch leaves the previous model loaded and
// usable: the old blob is retained and re-committed if the candidate fails.
// Only a failed rollback empties the context (RT_ERR_ROLLBACK).
int rt_core_load(rt_core_t *c, const char *m8_path);

// Load with an explicit context length. `ctx` is 0 for the model's own ctx,
// or a value in RT_CTX_MIN..seq. The KV caches and the rotary table are sized
// to it, so a shorter context needs less memory. A value outside that range
// is refused with RT_ERR_ARG before the live model is touched.
int rt_core_load_ctx(rt_core_t *c, const char *m8_path, int ctx);

// Load an already-owned .m8 blob, for example one reconstructed from an
// encrypted package. On success the context takes ownership of `blob`; on
// every failure the blob is freed. `identity` is the cache key and log label.
// The same atomicity contract as rt_core_load_ctx() applies.
int rt_core_load_blob(rt_core_t *c, uint8_t *blob, size_t bytes,
                      const char *identity, int ctx);

// Load by manifest id from a directory. The model is inspected first, so an
// incompatible or corrupt blob never disturbs a running model. On success the
// declared sidecar is bound and top-k is left at 1.
//
// A failed load leaves the previous model usable, as with rt_core_load().
int rt_core_load_id(rt_core_t *c, const char *dir, const char *id);

// As rt_core_load_id(), with the explicit context length from rt_core_load_ctx().
int rt_core_load_id_ctx(rt_core_t *c, const char *dir, const char *id, int ctx);

// Stage and bind an MOE1 sidecar. Requires a loaded model. moe_bind() consumes
// the stage, so this function never frees it twice.
int rt_core_bind_moe(rt_core_t *c, const char *moe_path);

// Drop a bound sidecar and leave the dense model loaded. The retained prefix is
// invalidated because it was computed with the sidecar active.
int rt_core_unbind_moe(rt_core_t *c);

// As rt_core_bind_moe(), with an explicit source and hot-set policy. A null
// config is the default: resident, disabled. Streamed reads require sidecar
// version 3. A resident source with a policy other than disabled is refused
// with RT_ERR_UNSUPPORTED rather than silently ignored.
int rt_core_bind_moe_ex(rt_core_t *c, const char *moe_path,
                        const rt_moe_config_t *cfg);

// As rt_core_bind_moe_ex(), with a 16-byte-prefixed sidecar image in a named
// partition. `mapped` maps the image read-only and copies blocks from the
// mapping; otherwise each block is read with rt_partition_read(). The source
// must be STREAMED (1). The mapping is read-only and every block is staged
// into the PSRAM hot set, so mapping alignment does not affect the kernels.
int rt_core_bind_moe_partition_ex(rt_core_t *c, const char *label,
                                  const rt_moe_config_t *cfg, bool mapped);

// Change the streamed hot-set policy without rebinding. The arena is resized
// and invalidated. Returns RT_ERR_UNSUPPORTED for a resident source and
// RT_ERR_ARG for a capacity smaller than one expert block.
int rt_core_set_moe_cache(rt_core_t *c, int policy, uint32_t capacity_bytes,
                          uint32_t static_mask);

// Router controls. k must be 1..expert_count; mode must be 1 (arena) or 2
// (direct PSRAM). Both require a bound sidecar.
int rt_core_set_top_k(rt_core_t *c, int k);
int rt_core_set_access(rt_core_t *c, int mode);
int rt_core_top_k(const rt_core_t *c);
int rt_core_access(const rt_core_t *c);
int rt_core_expert_count(const rt_core_t *c);
int rt_core_moe_source(const rt_core_t *c);
int rt_core_moe_policy(const rt_core_t *c);
uint32_t rt_core_moe_cache_capacity(const rt_core_t *c);

// Per-layer enablement. A disabled layer runs the dense int8 FFN from the
// backbone model. The sidecar supplies the initial mask (all layers for
// version 1); these calls override it after bind. Returns RT_ERR_ARG for a
// layer outside the model and RT_ERR_NOT_READY when no sidecar is bound.
int rt_core_set_layer_enabled(rt_core_t *c, int layer, bool on);
int rt_core_layer_enabled(const rt_core_t *c, int layer);

// Attention-worker affinity. core is 0, 1, LLM_WORKER_AUTO or LLM_WORKER_SAME;
// the published default is AUTO (the core the caller is not on). Safe between
// forward passes; a running worker is moved by the next pass.
int rt_core_set_worker_core(rt_core_t *c, int core);
int rt_core_worker_core(const rt_core_t *c);

// The int8 dot-product backend this build selected.
const char *rt_core_dot_s8_backend(void);

void rt_core_reset_cache(rt_core_t *c);

// Start a prompt. Returns the number of leading token ids already valid in the
// KV cache (0 when nothing can be reused), or a negative RT_ERR_* code.
//
// Reuse requires the same weights, tokenizer, geometry, context length, KV
// precision and attention configuration as when the prefix was retained. The
// comparison is on exact token ids, never on text. Only the longest common
// prefix is kept, and the final prompt token is always forwarded so its logits
// exist. The caller prefills ids[reuse..count-1] at positions reuse..count-1.
int rt_core_begin_prompt(rt_core_t *c, const int *ids, int count);

// Record the prompt that the cache now holds, so the next call can reuse its
// prefix. Call after a successful prefill. Retains at most RT_PREFIX_MAX ids.
void rt_core_end_prompt(rt_core_t *c, const int *ids, int count);

// Tokenizer wrappers.
int rt_core_encode(rt_core_t *c, const char *text, int bos, int *ids, int cap);

// As rt_core_encode(), with a cancellation flag. Returns TOK_ERR_CANCELLED
// (-2) when *cancel becomes non-zero and TOK_ERR_CAPACITY (-3) when the
// encoded prompt does not fit in `cap`. Both are defined in core/tokenizer.h.
int rt_core_encode_ex(rt_core_t *c, const char *text, int bos, int *ids,
                      int cap, const volatile bool *cancel);
int rt_core_decode(rt_core_t *c, int prev, int token, char *buf, int cap);

// One forward pass. logits may be NULL, in which case c->llm.logits is used.
int rt_core_forward(rt_core_t *c, int token, int pos, float *logits);

// Stable first-maximum scan, matching the device's greedy rule.
int rt_core_argmax(const float *logits, int n);

// Unbind the sidecar, free the run state and tokenizer, zero the context.
void rt_core_free(rt_core_t *c);

#ifdef __cplusplus
}
#endif
