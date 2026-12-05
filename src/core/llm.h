// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kv_cache.h"
#include "rt_tile_source.h"

// Per-row int8 quantized matrix. Rows are padded to a 16-byte stride so the
// 128-bit loads in dot_s8.S are always aligned.
typedef struct {
    int8_t *q;
    float *scale;
    int rows;
    int cols;
    int stride;
    // When non-NULL, q/scale are not resident: rows come from this source one
    // authenticated tile at a time. The dense path leaves this NULL.
    const rt_tile_source_t *source;
} qmat_t;

typedef struct llm_t {
    // model config (legacy llama2.c header)
    int dim, hidden_dim, n_layers, n_heads, n_kv_heads, vocab_size, seq_len;
    int kv_dim, head_size, kv_mul;

    // whole model file, held in PSRAM
    uint8_t *raw;
    size_t raw_size;

    // fp32 views into raw (norms are kept in fp32; matrices are also kept
    // here so the fp32 reference path can run on the same buffer)
    const float *f_tok_emb, *f_rms_att, *f_wq, *f_wk, *f_wv, *f_wo;
    const float *f_rms_ffn, *f_w1, *f_w2, *f_w3, *f_rms_final;
    // Owned fp32 RMS norms when the model came from an .m8 blob instead of a
    // legacy fp32 checkpoint. The f_rms_* pointers above view this buffer.
    float *rms_store;

    // int8 copies of the 2D weight matrices
    qmat_t tok_emb, wq, wk, wv, wo, w1, w2, w3;
    bool int8_ready;
    // Single allocation backing q/scale when the arena fits in one block; NULL
    // when the biggest-first fallback allocated each matrix separately.
    void *int8_slab;

    // run state
    int ctx;
    float *x, *xb, *xb2, *qbuf, *hb, *hb2;
    // Context-sized state: fp32 K/V, their int8 copies and scales, the hot
    // window, the rotary table and the attention scratch. kv_cache.c owns the
    // allocation and the valid length; see kv_cache.h.
    kv_cache_t kv;
    // Dual-core attention split (DUAL_CORE in bench_cfg.h). The worker core
    // runs the upper half of the heads with its own scratch buffers.
    // worker_core is LLM_WORKER_AUTO by default; see llm_set_worker_core().
    int worker_core;
    int attn_core;           // core the live worker was created on
    void *attn_task;         // worker task handle (opaque here)
    void *attn_main;         // calling task handle, for the done notification
    int attn_l;
    int attn_pos;
    bool attn_q8;
    bool dc_ready;
    // Worker protocol. The worker owns halves of attention output only while
    // dc_state is DC_REQ; the caller never recomputes those rows until it has
    // seen DC_DONE or cancelled and joined the task.
    volatile int dc_state;
    volatile bool dc_quit;
    bool dc_disabled;        // a worker timeout retired the split for this model
    bool dc_stuck;           // a worker did not stop within the join bound
    uint32_t dc_timeouts;    // completed timeout fallbacks, for diagnostics
    // DMA V prefetch (DMA_PREFETCH in bench_cfg.h).
    void *dma;               // async memcpy handle
    int8_t *vbuf0;
    int8_t *vbuf1;
    volatile int vdone0;
    volatile int vdone1;
    float *logits;
    int8_t *qx;
    int stride_max;

    // Optional MoE FFN callback. Called after the FFN RMSNorm, in place of the
    // dense int8 FFN. It must compute the MoE contribution into `out` (dim
    // floats) and must not modify `xb` or add the residual; the caller keeps
    // the residual add and the surrounding transformer operations.
    // moe_bind() installs it; moe_unbind() clears both fields. When unset, the
    // published dense path runs unchanged.
    void (*moe_ffn)(struct llm_t *m, int layer, const float *xb, float *out);
    // Optional completion hook, called after the layer's FFN and residual add.
    // Instrumentation only; it never changes the weights or the arithmetic.
    void (*moe_ffn_done)(struct llm_t *m, int layer);
    void *moe;
    // Nonzero when the MoE hook could not supply valid weights, for example a
    // short streamed read or a per-expert CRC mismatch. forward_impl() stops
    // before the kernels see a partial block and returns an error.
    int moe_error;
    // Nonzero when a streaming weight source failed authentication or could
    // not supply a tile. The kernel never consumes the failed tile; the pass
    // returns an error before the position is committed.
    int stream_error;
    // Bit l set = layer l runs the MoE hook. Zero when no sidecar is bound.
    // moe_bind() sets the bits the sidecar declares and moe_set_layer_enabled()
    // changes one bit, so a model can mix dense and MoE layers. Layers with
    // the bit clear run the dense int8 FFN from the .m8 model.
    uint32_t moe_layer_mask;
    // Backbone FFN views, saved by moe_bind() before it points w1..w3 at the
    // MoE arena. A dense layer inside a bound sidecar uses these, so it reads
    // the .m8 weights even after an expert has been staged.
    qmat_t dense_w1, dense_w2, dense_w3;
    bool dense_saved;

    // Per-section timing, accumulated over int8 forward passes only.
    uint64_t prof[8];
    // Attention sub-profile in CPU cycles, one set per core.
    // [0] K score, [1] softmax, [2] V weight quant, [3] V accumulate.
    uint64_t aprof[4];
    uint64_t aprof2[4];
} llm_t;

// ---- Supported shape envelope ---------------------------------------------
//
// The runtime enforces this envelope instead of trusting the container header.
// A shape outside it is rejected with a named reason before any run state is
// allocated, so an unsupported model cannot crash or silently miscompute. The
// bounds describe what is structurally safe for the kernels in this build, not
// a performance promise; docs/ENVELOPE.md records the reasoning per rule.
//
// Context is clamped the same way llm_init_config() has always clamped it: a
// ctx that is missing, zero or larger than seq_len means "use seq_len".
#define LLM_ENV_DIM_MIN        8
#define LLM_ENV_DIM_MAX        4096
#define LLM_ENV_HIDDEN_MIN     16
#define LLM_ENV_HIDDEN_MAX     16384
#define LLM_ENV_LAYERS_MIN     1
#define LLM_ENV_LAYERS_MAX     32
#define LLM_ENV_HEADS_MIN      1
#define LLM_ENV_HEADS_MAX      64
#define LLM_ENV_KV_HEADS_MIN   1
#define LLM_ENV_KV_HEADS_MAX   64
#define LLM_ENV_HEAD_SIZE_MIN  1
#define LLM_ENV_HEAD_SIZE_MAX  256
#define LLM_ENV_VOCAB_MIN      259
#define LLM_ENV_VOCAB_MAX      65535
#define LLM_ENV_SEQ_MIN        1
#define LLM_ENV_SEQ_MAX        8192

typedef struct {
    int dim, hidden, layers, heads, kv_heads, vocab, seq, ctx;
} llm_shape_t;

// 0 when the shape is inside the envelope. Otherwise -1 and *why points at a
// static string naming the first violated rule. `why` may be NULL.
int llm_check_shape(const llm_shape_t *s, const char **why);

// Parse a llama2.c v0 model already resident in memory.
int llm_parse(llm_t *m, uint8_t *raw, size_t size, int ctx);

// Which int8 dot-product backend this build selected: "XTENSA_PIE_ASM",
// "HOST_PORTABLE" or "SCALAR_FALLBACK". Also emitted as a compile-time
// DOT_S8_BACKEND= diagnostic by dot_s8_backend.h.
const char *llm_dot_s8_backend(void);

// Attention-worker affinity for the dual-core split. The published default is
// LLM_WORKER_AUTO (the core the caller is not on). Pin 0 or 1 when the
// application already owns a core, and benchmark before assuming the default
// is best under a real workload. LLM_WORKER_SAME keeps the worker on the
// caller's core; the two halves then time-slice, which is useful for testing
// but is not a throughput win. Safe between forward passes: an already-running
// worker is stopped and recreated on the new core by the next pass.
#define LLM_WORKER_AUTO (-1)
#define LLM_WORKER_SAME (-2)
// Returns 0, or -1 if the core is not 0, 1, LLM_WORKER_AUTO or
// LLM_WORKER_SAME. Must not be called while a forward pass is running.
int llm_set_worker_core(llm_t *m, int core);
// The configured policy, not the resolved core.
int llm_worker_core(const llm_t *m);

// Initialise the config and allocate the run state (scratch, KV caches,
// rotary table) without a legacy fp32 buffer. The struct is zeroed first, so
// *m must not hold live allocations. Used by llm_parse() and the .m8 loader.
int llm_init_config(llm_t *m, int dim, int hidden_dim, int n_layers,
                    int n_heads, int n_kv_heads, int vocab_size,
                    int seq_len, int ctx);

// Build the int8 copies from the fp32 tensors.
int llm_quantize(llm_t *m, bool prefer_internal);
// Split form: allocate the arena, then fill it. The .m8 loader uses the
// allocator and copies prequantized bytes itself, so it never calls fill.
int llm_int8_alloc(llm_t *m, bool prefer_internal);
int llm_int8_fill(llm_t *m);
// Log where the int8 q data landed (internal SRAM vs PSRAM).
void llm_int8_report(const llm_t *m);

// Free every allocation owned by *m: run state, int8 arena, .m8 norm buffer,
// worker task and DMA handle. Safe on a zeroed struct. Must not be called
// while a forward pass or the attention worker is running.
void llm_free_state(llm_t *m);

int llm_forward_f32(llm_t *m, int token, int pos, float *logits);
int llm_forward_int8(llm_t *m, int token, int pos, float *logits);

// Dense int8 FFN for one layer: h = silu(w1*x) * (w3*x); out = w2*h.
// `xb` is read-only; `out` receives the dim-wide FFN contribution and does not
// include the residual. Requires an int8-ready model. Used by the dense path
// and by the MoE callback, so both share one arithmetic implementation.
void llm_ffn_int8(llm_t *m, int layer, const float *xb, float *out);
// Free the fp32 K/V caches after the last fp32 reference pass. Only safe when
// no further fp32 forward will run; the int8 path never reads them.
void llm_drop_fp32_cache(llm_t *m);

size_t llm_int8_bytes(const llm_t *m);
void llm_print_mem(const llm_t *m);

// SIMD kernels (dot_s8.S)
int32_t llm_dot_s8(const int8_t *a, const int8_t *b, int n);
int32_t llm_dot_s8_scalar(const int8_t *a, const int8_t *b, int n);
int32_t llm_dot_s8_fused64(const int8_t *a, const int8_t *b);
int32_t llm_dot16_s8(const int8_t *a, const int8_t *b);
void llm_dot16x4_s8(const int8_t *a, const int8_t *b, int stride, int32_t out[4]);
void llm_mm_s8_64(const int8_t *act, const int8_t *w, const float *scale,
                  const float *xs, float *out, int nrows);

// The same per-row loop mm_q_pre() uses when stride != 64, exported so the
// v1.4.0 expert-access benchmark measures the real generic path rather than a
// copy of it. act and w must be 16-byte aligned and stride a multiple of 16.
void llm_mm_s8_generic(const int8_t *act, const int8_t *w, const float *scale,
                       float xs, float *out, int nrows, int stride);