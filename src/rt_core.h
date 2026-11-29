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
typedef struct {
    llm_t llm;
    tokenizer_t tok;
    model_stage_t active;
    char moe_path[64];      // last bound sidecar, for rollback
    int ctx;                // effective context of the live model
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

// Router controls. k must be 1..expert_count; mode must be 1 (arena) or 2
// (direct PSRAM). Both require a bound sidecar.
int rt_core_set_top_k(rt_core_t *c, int k);
int rt_core_set_access(rt_core_t *c, int mode);
int rt_core_top_k(const rt_core_t *c);
int rt_core_access(const rt_core_t *c);
int rt_core_expert_count(const rt_core_t *c);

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

// Tokenizer wrappers.
int rt_core_encode(rt_core_t *c, const char *text, int bos, int *ids, int cap);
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
