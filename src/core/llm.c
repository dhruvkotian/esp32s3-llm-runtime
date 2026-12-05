// SPDX-License-Identifier: GPL-3.0-only
// Minimal llama2.c (legacy v0) inference for the ESP32-S3.
//
// Two paths run from the same model buffer:
//   - fp32 reference: same math as run.c, used to prove the port is correct
//   - int8: per-row quantized weights + quantized activations, matmuls go
//     through the 128-bit SIMD dot product in dot_s8.S
//
// The whole model file is held in PSRAM. The int8 copies prefer internal SRAM
// because that is where the SIMD loop actually benefits from low latency.

#include "llm.h"
#include "bench_cfg.h"
#include "dot_s8_backend.h"
#include "rt_tile_matmul.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "platform/rt_platform.h"
#if DMA_PREFETCH
#include "esp_async_memcpy.h"
#endif

static const char *TAG = "llm";

#ifdef RT_TEST_ATTN
// Host-only knobs used by the worker protocol stress test. They are not
// compiled into a shipped build. A delay is busy-waited so it is deterministic
// on the single-core host and does not depend on scheduler tick resolution.
int llm_test_dc_start_delay_us = 0;
int llm_test_dc_head_delay_us = 0;
#endif

#if DUAL_CORE
// Defined with the attention worker. The model teardown paths use it to stop
// the task only after the worker acknowledges that it is idle.
static int dc_release_worker(llm_t *m);
#endif

static void *al(size_t n, bool internal, bool align16)
{
    uint32_t caps = (internal ? RT_MEM_INTERNAL : RT_MEM_SPIRAM) | RT_MEM_8BIT;
    void *p = align16 ? rt_alloc_aligned(16, n, caps) : rt_alloc(n, caps);
    if (!p && internal) {
        uint32_t alt = RT_MEM_SPIRAM | RT_MEM_8BIT;
        p = align16 ? rt_alloc_aligned(16, n, alt) : rt_alloc(n, alt);
    }
    return p;
}

// ---- avoiding libm calls ---------------------------------------------------
// The S3 has a single-precision FPU (add.s/mul.s/madd.s), but expf/sqrtf/powf
// and cosf/sinf are library routines costing hundreds of cycles each. The
// forward pass calls expf about 1500 times per token, which costs more than all
// the vector MACs together. A pair of interpolated tables replaces them with
// two loads and a multiply-add.

#define LUT_N     1024
#define SILU_MIN  (-16.0f)
#define SILU_STEP 32.0f      // 1024 entries over [-16, 16]
#define EXP_STEP  64.0f      // 1024 entries over [-16, 0]

// Two extra entries: t can clamp to exactly LUT_N, and the interpolation reads
// i + 1. Static storage zero-fills the sentinel, and f is 0 at i == LUT_N, so
// the result is unchanged while the read stays in bounds.
static float s_silu[LUT_N + 2];
static float s_exp[LUT_N + 2];

static void build_luts(void)
{
    for (int i = 0; i <= LUT_N; i++) {
        float x = SILU_MIN + (float)i / SILU_STEP;
        s_silu[i] = x / (1.0f + expf(-x));
    }
    for (int i = 0; i <= LUT_N; i++) {
        s_exp[i] = expf(-(float)i / EXP_STEP);
    }
}

// lrintf is an external libcall on this target and the int8 quantise loops
// call it once per element, which is tens of thousands of calls per token.
// Round half away from zero instead; that differs from lrintf only on exact
// ties, a 1-LSB change the accuracy check covers.
static inline int round_to_int(float x)
{
    return (int)(x + (x >= 0.0f ? 0.5f : -0.5f));
}

// Clamp without branching: this core has no min.s/max.s, but a pair of
// float selects lowers to olt.s + movf.s/movt.s, which is what we want inside
// a hardware loop where a taken branch costs more than the arithmetic.
static inline float clampf(float t, float lo, float hi)
{
    t = t < lo ? lo : t;
    t = t > hi ? hi : t;
    return t;
}

// x * sigmoid(x), the SwiGLU gate. Interpolated, ~1e-3 relative error.
//
// The index is clamped rather than guarded by early returns: the branchy
// version was costing ~42 cycles per element because the two early exits sat
// inside the compiler's hardware loop. Only the x >= 16 select remains a
// branch, and it is a forward branch that is almost never taken.
static inline float silu_fast(float x)
{
    float t = clampf((x - SILU_MIN) * SILU_STEP, 0.0f, (float)LUT_N);
    int i = (int)t;
    float f = t - (float)i;
    float r = s_silu[i] + f * (s_silu[i + 1] - s_silu[i]);
    return x >= 16.0f ? x : r;
}

// exp(x) for x <= 0 (softmax after subtracting the max). Fully branchless.
static inline float exp_fast(float x)
{
    float t = clampf(-x * EXP_STEP, 0.0f, (float)LUT_N);
    int i = (int)t;
    float f = t - (float)i;
    return s_exp[i] + f * (s_exp[i + 1] - s_exp[i]);
}

// One Newton step from the bit-trick seed: ~0.17% error, no libm call.
static inline float rsqrt_fast(float x)
{
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    v.u = 0x5f3759dfu - (v.u >> 1);
    float y = v.f;
    return y * (1.5f - 0.5f * x * y * y);
}

// Same 16-lane MAC loop as dot_s8.S, but inlined so the compiler keeps the
// ACCX clear outside the row loop. Calling the out-of-line kernel once per row
// cost ~25 cycles per row, which is more than the dot itself at dim 64.
// Requires a 16-byte aligned pair and n a multiple of 16. The S3 is Xtensa;
// any other target (the host build) takes the portable scalar sum, which is
// exact, so only the speed differs. dot_s8_backend.h owns the selection and
// fails the build rather than falling back silently.
static inline int32_t dot_s8_i(const int8_t *a, const int8_t *b, int n)
{
#if RT_DOT_S8_BACKEND_IS_ASM
    int32_t acc;
    int32_t cnt = n >> 4;
    __asm__ volatile(
        "movi a14, 0\n\t"
        "wur.accx_0 a14\n\t"
        "wur.accx_1 a14\n\t"
        "1:\n\t"
        "ee.vld.128.ip q0, %1, 16\n\t"
        "ee.vld.128.ip q1, %2, 16\n\t"
        "ee.vmulas.s8.accx q0, q1\n\t"
        "addi %0, %0, -1\n\t"
        "bnez %0, 1b\n\t"
        "rur.accx_0 %3\n\t"
        : "+r"(cnt), "+r"(a), "+r"(b), "=r"(acc)
        :
        : "a14", "memory");
    return acc;
#else
    // Host/reference path: the integer sum is exact and independent of order.
    int32_t acc = 0;
    for (int i = 0; i < n; i++) {
        acc += (int32_t)a[i] * (int32_t)b[i];
    }
    return acc;
#endif
}

const char *llm_dot_s8_backend(void)
{
    return RT_DOT_S8_BACKEND;
}

int llm_set_worker_core(llm_t *m, int core)
{
    if (!m) {
        return -1;
    }
    if (core != LLM_WORKER_AUTO && core != LLM_WORKER_SAME &&
        core != 0 && core != 1) {
        RT_LOGE(TAG, "worker core %d: expected 0, 1, AUTO or SAME", core);
        return -1;
    }
    // Setting the policy it already has must not churn a healthy worker: the
    // model loader re-applies the config, and restarting there would move a
    // worker that is already on the right core. A retired split is different:
    // re-applying the same policy is the documented way to retry it.
    if (m->worker_core == core && !m->dc_disabled && !m->dc_stuck) {
        return 0;
    }
#if DUAL_CORE
    // Safe between forward passes: stop the worker and let the next pass
    // recreate it on the new core. A policy change is also the point at which
    // a previously timed-out worker may be retried.
    if (dc_release_worker(m) != 0) {
        return -1;
    }
    m->dc_disabled = false;
#endif
    m->worker_core = core;
    return 0;
}

int llm_worker_core(const llm_t *m)
{
    return m ? m->worker_core : LLM_WORKER_AUTO;
}

static bool take(size_t *off, size_t n, size_t size, size_t *out)
{
    if (*off + n * 4 > size) {
        return false;
    }
    *out = *off;
    *off += n * 4;
    return true;
}

static void rmsnorm(float *out, const float *x, const float *w, int n, bool fast)
{
    float ss = 0.0f;
    for (int i = 0; i < n; i++) {
        ss += x[i] * x[i];
    }
    ss /= n;
    float scale = fast ? rsqrt_fast(ss + 1e-5f) : 1.0f / sqrtf(ss + 1e-5f);
    for (int i = 0; i < n; i++) {
        out[i] = w[i] * (x[i] * scale);
    }
}

// Normalise the scores and, for the int8 V path, fold the V scale into the
// positions at or above tsplit in the same pass. Returns the largest absolute
// folded weight so the caller can pick a quantisation scale without a second
// pass over the weights. Positions below tsplit stay plain normalised scores
// because the hot window accumulates them in fp32.
static float softmax_fold(float *v, int n, bool fast, int tsplit,
                          const float *vs)
{
    float m = v[0];
    for (int i = 1; i < n; i++) {
        if (v[i] > m) {
            m = v[i];
        }
    }
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        v[i] = fast ? exp_fast(v[i] - m) : expf(v[i] - m);
        s += v[i];
    }
    float inv = 1.0f / s;
    float mx = 0.0f;
    int i = 0;
    for (; i < tsplit; i++) {
        v[i] *= inv;
    }
    for (; i < n; i++) {
        float a = (v[i] * inv) * vs[i];
        v[i] = a;
        float aa = fabsf(a);
        if (aa > mx) {
            mx = aa;
        }
    }
    return mx;
}

// One fp32 head dot. Four independent accumulators because a single serial
// chain costs one FPU add latency per element, which dominates at head_size 8.
static inline float dot_f32_head(const float *a, const float *b, int n)
{
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    int i = 0;
    for (; i + 3 < n; i += 4) {
        s0 += a[i] * b[i];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    float s = (s0 + s1) + (s2 + s3);
    for (; i < n; i++) {
        s += a[i] * b[i];
    }
    return s;
}

static void mm_f(float *out, const float *x, const float *w, int nrows, int ncols)
{
    for (int r = 0; r < nrows; r++) {
        const float *wr = w + (size_t)r * ncols;
        float s = 0.0f;
        for (int c = 0; c < ncols; c++) {
            s += wr[c] * x[c];
        }
        out[r] = s;
    }
}

static void quant_vec(const float *x, int8_t *qx, int n, int stride, float *scale)
{
    // Max |x| by comparing raw IEEE bit patterns as integers: for positive
    // floats the ordering is the same, and it avoids n soft-float compares.
    union {
        float f;
        uint32_t u;
    } v;
    uint32_t mbits = 0;
    for (int i = 0; i < n; i++) {
        v.f = x[i];
        uint32_t b = v.u & 0x7fffffffu;
        if (b > mbits) {
            mbits = b;
        }
    }
    v.u = mbits;
    float mx = v.f;
    float s = mx > 0.0f ? mx / 127.0f : 1.0f;
    *scale = s;
    float inv = 1.0f / s;
    for (int i = 0; i < n; i++) {
        float t = x[i] * inv;
        int q = (int)(t >= 0.0f ? t + 0.5f : t - 0.5f);
        if (q > 127) {
            q = 127;
        }
        if (q < -127) {
            q = -127;
        }
        qx[i] = (int8_t)q;
    }
    for (int i = n; i < stride; i++) {
        qx[i] = 0;
    }
}

// Matmul against an already-quantized activation (m->qx, scale xs).
static void mm_q_pre(llm_t *m, float *out, const qmat_t *W, int row0, int nrows, float xs)
{
    if (W->source) {
        int rc = rt_tile_matmul(m->qx, W->stride, W->source,
                                (uint32_t)row0, (uint32_t)nrows, xs, out);
        if (rc != 0) {
            m->stream_error = rc;
            for (int r = 0; r < nrows; r++) {
                out[r] = 0.0f;
            }
        }
        return;
    }
    const int8_t *w = W->q + (size_t)row0 * W->stride;
    const float *sc = W->scale + row0;
    if (W->stride == 64) {
        // Activation is exactly four vector registers; keep it resident and
        // let the weights stream through the fused load+MAC form.
        llm_mm_s8_64(m->qx, w, sc, &xs, out, nrows);
        return;
    }
    for (int r = 0; r < nrows; r++) {
        int32_t d = dot_s8_i(w + (size_t)r * W->stride, m->qx, W->stride);
        out[r] = (float)d * xs * sc[r];
    }
}

// Dequantize one embedding row straight from the authenticated tile into `x`.
// The tile is released before returning, so the raw int8 row never outlives
// the tile buffer. The dense path reads the resident row directly.
static int qmat_embed_row(const qmat_t *W, uint32_t row, float *x, int dim)
{
    if (!W->source) {
        if (!W->q || !W->scale || row >= (uint32_t)W->rows) {
            return -1;
        }
        const int8_t *r = W->q + (size_t)row * W->stride;
        float s = W->scale[row];
        for (int i = 0; i < dim; i++) {
            x[i] = (float)r[i] * s;
        }
        return 0;
    }
    uint32_t per = W->source->rows_per_tile;
    if (per == 0 || row >= W->source->rows) {
        return -1;
    }
    uint32_t tile = row / per;
    rt_tile_rows_t rows = {0};
    int rc = W->source->fetch((rt_tile_source_t *)W->source, tile, &rows);
    if (rc != 0) {
        return rc;
    }
    uint32_t from = row - tile * per;
    if (!rows.q || !rows.scale || from >= rows.rows) {
        W->source->release((rt_tile_source_t *)W->source);
        return -1;
    }
    const int8_t *r = rows.q + (size_t)from * W->stride;
    float s = rows.scale[from];
    for (int i = 0; i < dim; i++) {
        x[i] = (float)r[i] * s;
    }
    W->source->release((rt_tile_source_t *)W->source);
    return 0;
}

// Exported form of the generic row loop above. The expert-access benchmark
// calls this directly so modes A/B/C differ only in where the weight bytes
// come from, never in the arithmetic.
void llm_mm_s8_generic(const int8_t *act, const int8_t *w, const float *sc,
                       float xs, float *out, int nrows, int stride)
{
    for (int r = 0; r < nrows; r++) {
        int32_t d = dot_s8_i(w + (size_t)r * (size_t)stride, act, stride);
        out[r] = (float)d * xs * sc[r];
    }
}

static void mm_q(llm_t *m, float *out, const float *x, const qmat_t *W, int row0, int nrows)
{
    float xs;
    quant_vec(x, m->qx, W->cols, m->stride_max, &xs);
    mm_q_pre(m, out, W, row0, nrows, xs);
}

static void luts_init_once(void)
{
    static bool luts_ready;
    if (!luts_ready) {
        int64_t t0 = rt_now_us();
        build_luts();
        luts_ready = true;
        RT_LOGI(TAG, "exp/silu tables built in %d us", (int)(rt_now_us() - t0));
    }
}

#ifdef RT_TEST_FAULTS
// Test-only: exercise the interpolation edges (x >= 16 and x <= -16) so the
// host ASan run proves the sentinel entry is in bounds.
float llm_test_silu(float x)
{
    luts_init_once();
    return silu_fast(x);
}

float llm_test_exp(float x)
{
    luts_init_once();
    return exp_fast(x);
}
#endif

// Allocate the per-token scratch, the K/V caches and the rotary table. Split
// out of llm_parse so the .m8 loader can reuse it: the loader knows the
// dimensions from the blob header and does not have a legacy fp32 buffer.
static int llm_alloc_state(llm_t *m)
{
    const int dim = m->dim, hid = m->hidden_dim, nl = m->n_layers;
    const int kv = m->kv_dim, vocab = m->vocab_size;

    m->x = al(dim * sizeof(float), true, false);
    m->xb = al(dim * sizeof(float), true, false);
    m->xb2 = al(dim * sizeof(float), true, false);
    m->qbuf = al(dim * sizeof(float), true, false);
    m->hb = al(hid * sizeof(float), true, false);
    m->hb2 = al(hid * sizeof(float), true, false);
    m->logits = al(vocab * sizeof(float), true, false);
    if (!m->x || !m->xb || !m->xb2 || !m->qbuf || !m->hb || !m->hb2 ||
        !m->logits) {
        RT_LOGE(TAG, "state allocation failed");
        return -4;
    }

    // The context-sized state has one owner: kv_cache.c. It allocates the
    // fp32 and int8 K/V caches, the scales, the hot window, the rotary table
    // and the attention scratch, and tracks how many positions are valid.
    if (kv_cache_alloc(&m->kv, dim, nl, kv, m->n_heads, m->n_kv_heads,
                       m->head_size, m->ctx, HOT_POS) != 0) {
        RT_LOGE(TAG, "kv cache allocation failed");
        return -4;
    }
#if DMA_PREFETCH
    m->vbuf0 = al((size_t)m->head_size * V_TILE, true, true);
    m->vbuf1 = al((size_t)m->head_size * V_TILE, true, true);
    if (!m->vbuf0 || !m->vbuf1) {
        RT_LOGE(TAG, "dma prefetch allocation failed");
        return -4;
    }
#endif

    m->stride_max = (hid + 15) & ~15;
    if (m->stride_max < ((dim + 15) & ~15)) {
        m->stride_max = (dim + 15) & ~15;
    }
    m->qx = al(m->stride_max, true, true);
    if (!m->qx) {
        RT_LOGE(TAG, "activation buffer allocation failed");
        return -4;
    }
    return 0;
}

void llm_free_state(llm_t *m)
{
#if DUAL_CORE
    // No forward pass is in flight here. The helper asks the worker to leave
    // its loop and waits for the acknowledgement before deleting the task.
    // If the join bound expires the worker may still read this model, so the
    // storage is deliberately retained instead of being freed underneath it.
    if (dc_release_worker(m) != 0) {
        RT_LOGE(TAG, "model retained because the attn worker did not join");
        return;
    }
#endif
#if DMA_PREFETCH
    if (m->dma) {
        esp_async_memcpy_uninstall((async_memcpy_handle_t)m->dma);
        m->dma = NULL;
    }
#endif
    if (m->int8_slab) {
        // q and scale point inside the slab; freeing them individually would
        // be a double free.
        free(m->int8_slab);
        m->int8_slab = NULL;
    } else {
        qmat_t *all[] = { &m->tok_emb, &m->wq, &m->wk, &m->wv,
                          &m->wo, &m->w1, &m->w2, &m->w3 };
        for (int i = 0; i < 8; i++) {
            free(all[i]->q);
            free(all[i]->scale);
        }
    }
    free(m->x);
    free(m->xb);
    free(m->xb2);
    free(m->qbuf);
    free(m->hb);
    free(m->hb2);
    free(m->logits);
    kv_cache_free(&m->kv);
#if DMA_PREFETCH
    free(m->vbuf0);
    free(m->vbuf1);
#endif
    free(m->qx);
    free(m->rms_store);
    memset(m, 0, sizeof(*m));
}

int llm_check_shape(const llm_shape_t *s, const char **why)
{
    const char *r = NULL;
    if (!s) {
        r = "no shape";
    } else if (s->dim < LLM_ENV_DIM_MIN || s->dim > LLM_ENV_DIM_MAX) {
        r = "dim outside 8..4096";
    } else if ((s->dim & 1) != 0) {
        r = "dim must be even for the rotary pairs";
    } else if (s->hidden < LLM_ENV_HIDDEN_MIN ||
               s->hidden > LLM_ENV_HIDDEN_MAX) {
        r = "hidden outside 16..16384";
    } else if (s->layers < LLM_ENV_LAYERS_MIN ||
               s->layers > LLM_ENV_LAYERS_MAX) {
        r = "layers outside 1..32";
    } else if (s->heads < LLM_ENV_HEADS_MIN || s->heads > LLM_ENV_HEADS_MAX) {
        r = "heads outside 1..64";
    } else if (s->kv_heads < LLM_ENV_KV_HEADS_MIN ||
               s->kv_heads > LLM_ENV_KV_HEADS_MAX) {
        r = "kv_heads outside 1..64";
    } else if (s->heads % s->kv_heads != 0) {
        r = "heads must be a multiple of kv_heads";
    } else if (s->dim % s->heads != 0) {
        r = "dim must be a multiple of heads";
    } else if (s->dim / s->heads < LLM_ENV_HEAD_SIZE_MIN ||
               s->dim / s->heads > LLM_ENV_HEAD_SIZE_MAX) {
        r = "head_size outside 1..256";
    } else if ((s->dim / s->heads & 1) != 0) {
        r = "head_size must be even for the rotary pairs";
    } else if (s->dim / s->heads == 8 && s->kv_heads > 1 &&
               (s->kv_heads & 1) != 0) {
        // The packed 8-wide int8 K record holds two KV heads. An odd count
        // above one would leave the last record without its second half, so
        // the K row stride cannot address it safely.
        r = "head_size 8 needs one or an even number of kv_heads";
    } else if (s->vocab < LLM_ENV_VOCAB_MIN ||
               s->vocab > LLM_ENV_VOCAB_MAX) {
        r = "vocab outside 259..65535 (the tokenizer needs 259 byte tokens)";
    } else if (s->seq < LLM_ENV_SEQ_MIN || s->seq > LLM_ENV_SEQ_MAX) {
        r = "seq outside 1..8192";
    } else {
        // llm_init_config() clamps ctx to seq when it is absent or too large.
        int ctx = (s->ctx > 0 && s->ctx < s->seq) ? s->ctx : s->seq;
        if (ctx < 1) {
            r = "ctx must be positive";
#if DMA_PREFETCH
        } else if (ctx % V_TILE != 0) {
            r = "ctx must be a multiple of 64 with DMA prefetch";
#endif
        }
    }
    if (why) {
        *why = r;
    }
    return r ? -1 : 0;
}

int llm_init_config(llm_t *m, int dim, int hidden_dim, int n_layers,
                    int n_heads, int n_kv_heads, int vocab_size,
                    int seq_len, int ctx)
{
    if (m->dc_stuck) {
        RT_LOGE(TAG, "refusing to reuse a model with an unjoined worker");
        return -4;
    }
    luts_init_once();
    memset(m, 0, sizeof(*m));
    m->worker_core = LLM_WORKER_AUTO;
    llm_shape_t shape = { dim, hidden_dim, n_layers, n_heads, n_kv_heads,
                          vocab_size, seq_len, ctx };
    const char *why = NULL;
    if (llm_check_shape(&shape, &why) != 0) {
        RT_LOGE(TAG, "shape outside the supported envelope: %s", why);
        return -5;
    }
    if (n_heads % n_kv_heads != 0 || dim % n_heads != 0) {
        RT_LOGE(TAG, "invalid head geometry");
        return -2;
    }
    m->dim = dim;
    m->hidden_dim = hidden_dim;
    m->n_layers = n_layers;
    m->n_heads = n_heads;
    m->n_kv_heads = n_kv_heads;
    m->vocab_size = vocab_size;
    m->seq_len = seq_len;
    m->kv_dim = dim * n_kv_heads / n_heads;
    m->head_size = dim / n_heads;
    m->kv_mul = n_heads / n_kv_heads;
    m->ctx = (ctx > 0 && ctx < seq_len) ? ctx : seq_len;
    int rc = llm_alloc_state(m);
    if (rc != 0) {
        llm_free_state(m);
        return rc;
    }
    return 0;
}

int llm_parse(llm_t *m, uint8_t *raw, size_t size, int ctx)
{
    if (size < 28) {
        memset(m, 0, sizeof(*m));
        return -1;
    }
    int32_t hdr[7];
    memcpy(hdr, raw, sizeof(hdr));
    int rc = llm_init_config(m, hdr[0], hdr[1], hdr[2], hdr[3], hdr[4],
                             hdr[5], hdr[6], ctx);
    if (rc != 0) {
        return rc;
    }
    m->raw = raw;
    m->raw_size = size;

    const int dim = m->dim, hid = m->hidden_dim, nl = m->n_layers;
    const int kv = m->kv_dim, vocab = m->vocab_size;

    size_t off = 28, o;
    if (!take(&off, (size_t)vocab * dim, size, &o)) return -3;
    m->f_tok_emb = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * dim, size, &o)) return -3;
    m->f_rms_att = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * dim * dim, size, &o)) return -3;
    m->f_wq = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * kv * dim, size, &o)) return -3;
    m->f_wk = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * kv * dim, size, &o)) return -3;
    m->f_wv = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * dim * dim, size, &o)) return -3;
    m->f_wo = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * dim, size, &o)) return -3;
    m->f_rms_ffn = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * hid * dim, size, &o)) return -3;
    m->f_w1 = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * dim * hid, size, &o)) return -3;
    m->f_w2 = (const float *)(raw + o);
    if (!take(&off, (size_t)nl * hid * dim, size, &o)) return -3;
    m->f_w3 = (const float *)(raw + o);
    if (!take(&off, (size_t)dim, size, &o)) return -3;
    m->f_rms_final = (const float *)(raw + o);
    // RoPE tables written by the legacy exporter; run.c recomputes them.
    if (!take(&off, (size_t)m->seq_len * m->head_size / 2, size, &o)) return -3;
    if (!take(&off, (size_t)m->seq_len * m->head_size / 2, size, &o)) return -3;
    if (off != size) {
        RT_LOGW(TAG, "model layout consumed %u of %u bytes", (unsigned)off, (unsigned)size);
    }
    return 0;
}

static int qmat_init(qmat_t *q, int rows, int cols, bool internal)
{
    q->rows = rows;
    q->cols = cols;
    q->stride = (cols + 15) & ~15;
    q->q = al((size_t)rows * q->stride, internal, true);
    q->scale = al((size_t)rows * sizeof(float), internal, false);
    return (q->q && q->scale) ? 0 : -1;
}

static void qmat_fill(qmat_t *q, const float *src)
{
    for (int r = 0; r < q->rows; r++) {
        const float *row = src + (size_t)r * q->cols;
        float mx = 0.0f;
        for (int c = 0; c < q->cols; c++) {
            float a = fabsf(row[c]);
            if (a > mx) {
                mx = a;
            }
        }
        float s = mx > 0.0f ? mx / 127.0f : 1.0f;
        q->scale[r] = s;
        float inv = 1.0f / s;
        int8_t *dst = q->q + (size_t)r * q->stride;
        for (int c = 0; c < q->cols; c++) {
            int v = round_to_int(row[c] * inv);
            if (v > 127) v = 127;
            if (v < -127) v = -127;
            dst[c] = (int8_t)v;
        }
        for (int c = q->cols; c < q->stride; c++) {
            dst[c] = 0;
        }
    }
}

typedef struct {
    qmat_t *q;
    int rows, cols;
    const float *src;
} qspec_t;

static void build_qspecs(llm_t *m, qspec_t s[8])
{
    const int dim = m->dim, hid = m->hidden_dim, nl = m->n_layers;
    const int kv = m->kv_dim, vocab = m->vocab_size;
    s[0] = (qspec_t){ &m->tok_emb, vocab, dim, m->f_tok_emb };
    s[1] = (qspec_t){ &m->wq, nl * dim, dim, m->f_wq };
    s[2] = (qspec_t){ &m->wk, nl * kv, dim, m->f_wk };
    s[3] = (qspec_t){ &m->wv, nl * kv, dim, m->f_wv };
    s[4] = (qspec_t){ &m->wo, nl * dim, dim, m->f_wo };
    s[5] = (qspec_t){ &m->w1, nl * hid, dim, m->f_w1 };
    s[6] = (qspec_t){ &m->w2, nl * dim, hid, m->f_w2 };
    s[7] = (qspec_t){ &m->w3, nl * hid, dim, m->f_w3 };
}

int llm_int8_alloc(llm_t *m, bool prefer_internal)
{
    RT_LOGI(TAG, "dot_s8 backend: %s", llm_dot_s8_backend());
    qspec_t specs[8];
    build_qspecs(m, specs);

    // One slab for everything. Per-matrix allocations fragment the internal
    // heap badly enough that one 55 KB matrix ends up in PSRAM, which costs
    // more than the extra size of a single contiguous block.
    size_t total = 0;
    for (int i = 0; i < 8; i++) {
        specs[i].q->rows = specs[i].rows;
        specs[i].q->cols = specs[i].cols;
        specs[i].q->stride = (specs[i].cols + 15) & ~15;
        total += (size_t)specs[i].rows * specs[i].q->stride;
        total += (size_t)specs[i].rows * sizeof(float);
    }

    uint8_t *slab = prefer_internal ? al(total, true, true) : NULL;
    if (slab && !rt_ptr_internal(slab)) {
        free(slab);
        slab = NULL;
    }
    if (!slab) {
        // Measured on this board: no single free block is big enough for all
        // 274 KB (the largest is ~250 KB even with 345 KB free, because the
        // heap spans several regions). Allocate biggest-first so the small
        // matrices can use the smaller regions instead of one 55 KB matrix
        // being pushed into PSRAM.
        RT_LOGW(TAG, "no contiguous internal slab for %u B (largest block %u B), "
                      "allocating biggest-first",
                 (unsigned)total,
                 (unsigned)rt_largest_free(RT_MEM_INTERNAL));
    }
    m->int8_slab = slab;

    size_t off = 0;
    int order[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    for (int i = 0; i < 8; i++) {
        for (int j = i + 1; j < 8; j++) {
            size_t a = (size_t)specs[order[i]].rows * specs[order[i]].q->stride;
            size_t b = (size_t)specs[order[j]].rows * specs[order[j]].q->stride;
            if (b > a) {
                int t = order[i];
                order[i] = order[j];
                order[j] = t;
            }
        }
    }
    for (int k = 0; k < 8; k++) {
        int i = order[k];
        size_t n = (size_t)specs[i].rows * specs[i].q->stride;
        if (slab) {
            specs[i].q->q = (int8_t *)(slab + off);
            off += n;
        } else if (qmat_init(specs[i].q, specs[i].rows, specs[i].cols,
                             // Keep the tied embedding/output matrix (spec 0,
                             // tok_emb) in PSRAM when the single internal slab
                             // does not fit. It is read once per token for the
                             // gather and once for the output projection, while
                             // the 4 KB attention-worker stack needs contiguous
                             // internal SRAM. On this board that fixes the split
                             // at 227,840 B internal / 32,768 B PSRAM and keeps
                             // the worker alive; otherwise the whole 260,608 B
                             // fits internal and the worker cannot start.
                             prefer_internal && i != 0)) {
            RT_LOGE(TAG, "int8 allocation failed");
            return -1;
        }
    }
    for (int i = 0; i < 8; i++) {
        size_t n = (size_t)specs[i].rows * sizeof(float);
        if (slab) {
            specs[i].q->scale = (float *)(slab + off);
            off += n;
        } else if (!specs[i].q->scale) {
            specs[i].q->scale = al(n, prefer_internal, false);
            if (!specs[i].q->scale) {
                RT_LOGE(TAG, "int8 scale allocation failed");
                return -1;
            }
        }
    }
    return 0;
}

void llm_int8_report(const llm_t *m)
{
    size_t in_sram = 0, in_psram = 0;
    const qmat_t *all[] = { &m->tok_emb, &m->wq, &m->wk, &m->wv,
                            &m->wo, &m->w1, &m->w2, &m->w3 };
    for (int i = 0; i < 8; i++) {
        size_t n = (size_t)all[i]->rows * all[i]->stride;
        if (!all[i]->q) {
            continue;
        }
        if (rt_ptr_internal(all[i]->q)) {
            in_sram += n;
        } else {
            in_psram += n;
        }
    }
    RT_LOGI(TAG, "int8 weights placed: %u B internal SRAM, %u B PSRAM (slab %s)",
             (unsigned)in_sram, (unsigned)in_psram, m->int8_slab ? "yes" : "no");
}

int llm_int8_fill(llm_t *m)
{
    qspec_t specs[8];
    build_qspecs(m, specs);
    for (int i = 0; i < 8; i++) {
        if (!specs[i].q->q || !specs[i].q->scale) {
            RT_LOGE(TAG, "int8 arena incomplete");
            return -1;
        }
        qmat_fill(specs[i].q, specs[i].src);
    }
    m->int8_ready = true;
    llm_int8_report(m);
    return 0;
}

int llm_quantize(llm_t *m, bool prefer_internal)
{
    int rc = llm_int8_alloc(m, prefer_internal);
    if (rc != 0) {
        return rc;
    }
    return llm_int8_fill(m);
}

size_t llm_int8_bytes(const llm_t *m)
{
    size_t n = 0;
    const qmat_t *all[] = { &m->tok_emb, &m->wq, &m->wk, &m->wv, &m->wo, &m->w1, &m->w2, &m->w3 };
    for (int i = 0; i < 8; i++) {
        n += (size_t)all[i]->rows * all[i]->stride;
        n += (size_t)all[i]->rows * sizeof(float);
    }
    return n;
}

void llm_print_mem(const llm_t *m)
{
    size_t w = llm_int8_bytes(m);
    size_t kv = 2 * (size_t)m->n_layers * m->ctx * m->kv_dim * sizeof(float);
    RT_LOGI(TAG, "int8 weights %u B, fp32 kv cache %u B, model file %u B",
             (unsigned)w, (unsigned)kv, (unsigned)m->raw_size);
#if KV_INT8
    size_t kv8 = 2 * (size_t)m->n_layers * m->ctx * m->kv_dim;
    size_t kvs = 2 * (size_t)m->n_layers * m->ctx * m->n_kv_heads * sizeof(float);
    RT_LOGI(TAG, "int8 kv %u B + scales %u B (%u B total)",
             (unsigned)kv8, (unsigned)kvs, (unsigned)(kv8 + kvs));
#endif
}

// Quantise one head of K or V. The scale is stored per head per position, so
// the 8 values in a head share a range and the error stays local.
static void quant_head(const float *src, int8_t *dst, float *scale, int n)
{
    float mx = 0.0f;
    for (int i = 0; i < n; i++) {
        float a = fabsf(src[i]);
        if (a > mx) {
            mx = a;
        }
    }
    float s = mx > 0.0f ? mx / 127.0f : 1.0f;
    *scale = s;
    float inv = 1.0f / s;
    for (int i = 0; i < n; i++) {
        int v = round_to_int(src[i] * inv);
        if (v > 127) v = 127;
        if (v < -127) v = -127;
        dst[i] = (int8_t)v;
    }
}

#if KV_INT8
// Quantise the query per head and place each head's 8 values in the half of
// a 16-byte vector that lines up with its KV head inside the 32-byte K record.
// The other half stays zero, so one 16-lane VMULAS yields that head's score.
static void quant_query(const float *q, int8_t *qpad, float *scale,
                        int n_heads, int kv_mul, int hs, int q_stride,
                        bool packed8)
{
    memset(qpad, 0, (size_t)n_heads * (size_t)q_stride);
    for (int h = 0; h < n_heads; h++) {
        const float *src = q + h * hs;
        float mx = 0.0f;
        for (int i = 0; i < hs; i++) {
            float a = fabsf(src[i]);
            if (a > mx) {
                mx = a;
            }
        }
        float s = mx > 0.0f ? mx / 127.0f : 1.0f;
        scale[h] = s;
        float inv = 1.0f / s;
        int g = h / kv_mul;
        // With 8-wide heads and more than one KV head, two heads share a
        // 16-byte record, so the query goes in the half matching g. A
        // single-head model uses the full lane at offset 0. Head sizes 16
        // and 32 fill one and two full vectors respectively.
        int8_t *dst = qpad + (size_t)h * (size_t)q_stride +
                      (packed8 ? (size_t)(g & 1) * 8 : 0);
        for (int i = 0; i < hs; i++) {
            int v = round_to_int(src[i] * inv);
            if (v > 127) v = 127;
            if (v < -127) v = -127;
            dst[i] = (int8_t)v;
        }
    }
}
#endif

#if KV_INT8 && DMA_PREFETCH
// V is stored in position tiles: [layer][kv_head][tile][dim][tile_pos].
// A whole tile for one kv head is contiguous, so one DMA transaction brings
// all 8 dimension rows into internal SRAM at once.
static inline size_t v_idx(const llm_t *m, int l, int g, int i, int pos)
{
    const int nt = m->ctx / V_TILE;
    return ((((size_t)l * m->n_kv_heads + g) * nt + pos / V_TILE) *
            m->head_size + i) * V_TILE + pos % V_TILE;
}

static bool v_dma_cb(async_memcpy_handle_t h, async_memcpy_event_t *e, void *arg)
{
    (void)h;
    (void)e;
    *(volatile int *)arg = 1;
    return false;
}

static int dma_init(llm_t *m)
{
    if (m->dma) {
        return 0;
    }
    async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
    cfg.backlog = 4;
    if (esp_async_memcpy_install(&cfg, (async_memcpy_handle_t *)&m->dma) != ESP_OK) {
        RT_LOGE(TAG, "async memcpy install failed");
        m->dma = NULL;
        return -1;
    }
    return 0;
}

// Accumulate one head's V contribution from the tiled int8 cache. Tiles are
// double buffered so the DMA for tile t+1 runs while tile t is dotted.
static void v_accum_tiled(llm_t *m, int l, int g, int tsplit, int pos,
                          const int8_t *a8, float sa, float *xbh)
{
    const int hs = m->head_size;
    const int nt = m->ctx / V_TILE;
    const int ti0 = tsplit / V_TILE;
    const int ti1 = pos / V_TILE;
    const size_t tile_bytes = (size_t)hs * V_TILE;
    int8_t *buf[2] = { m->vbuf0, m->vbuf1 };
    volatile int *done[2] = { &m->vdone0, &m->vdone1 };
    const bool use_dma = m->dma != NULL;
    int cur = 0;

    if (use_dma) {
        *done[0] = 0;
        const int8_t *src = m->kv.vq +
            (((size_t)(l * m->n_kv_heads + g) * nt + ti0) * hs) * V_TILE;
        if (esp_async_memcpy((async_memcpy_handle_t)m->dma, buf[0], (void *)src,
                             tile_bytes, v_dma_cb, (void *)done[0]) != ESP_OK) {
            m->dma = NULL;
            return v_accum_tiled(m, l, g, tsplit, pos, a8, sa, xbh);
        }
    }

    for (int ti = ti0; ti <= ti1; ti++) {
        int nxt = cur ^ 1;
        if (use_dma && ti + 1 <= ti1) {
            *done[nxt] = 0;
            const int8_t *s2 = m->kv.vq +
                (((size_t)(l * m->n_kv_heads + g) * nt + (ti + 1)) * hs) * V_TILE;
            esp_async_memcpy((async_memcpy_handle_t)m->dma, buf[nxt], (void *)s2,
                             tile_bytes, v_dma_cb, (void *)done[nxt]);
        }
        int tile_start = ti * V_TILE;
        int start = tile_start > tsplit ? tile_start : tsplit;
        int end = (ti + 1) * V_TILE;
        if (end > pos + 1) {
            end = pos + 1;
        }
        int len = end - start;
        int boff = start - tile_start;
        int aoff = start - tsplit;
        if (use_dma) {
            while (!*done[cur]) {
            }
        }
        for (int i = 0; i < hs; i++) {
            const int8_t *src = use_dma
                ? buf[cur] + (size_t)i * V_TILE + boff
                : m->kv.vq +
                  (((size_t)(l * m->n_kv_heads + g) * nt + ti) * hs + i) * V_TILE + boff;
            int32_t acc = llm_dot_s8(a8 + aoff, src, len);
            xbh[i] += (float)acc * sa;
        }
        cur = nxt;
    }
}
#endif

// Attention for a contiguous range of heads [h0, h1). The caller supplies the
// softmax scratch and the folded-weight buffer, so two cores can run disjoint
// halves without touching each other's memory. The K/V cache is read-only here.
static void attn_heads(llm_t *m, int l, int pos, bool q8,
                       int h0, int h1, float *att, int8_t *a8,
                       uint64_t *aprof, const volatile bool *stop)
{
    const int kv = m->kv_dim, hs = m->head_size;
    // kv_cache_alloc() only enables the int8 cache for head sizes 8, 16 and
    // 32, which are the sizes the packed K path can address without reading
    // past a record. Everything else stays on the fp32 K/V cache even when
    // the weights are int8.
    const bool kv8 = q8 && m->kv.int8_cache;
    const float att_scale = 1.0f / sqrtf((float)hs);
    const int tsplit = (pos + 1 < m->kv.hot) ? pos + 1 : m->kv.hot;
    const size_t loff = (size_t)l * m->ctx * kv;

#define ACYC(idx) do { \
        if (aprof) { uint32_t now_ = rt_cycle_count(); \
                     aprof[idx] += (uint32_t)(now_ - pcyc); pcyc = now_; } \
    } while (0)

    for (int h = h0; h < h1; h++) {
        // The worker checks this between heads. A cancel request therefore
        // waits for at most one head, and the caller can join before it
        // recomputes every head from scratch.
        if (stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
            return;
        }
#ifdef RT_TEST_ATTN
        if (stop && llm_test_dc_head_delay_us > 0 && h == h0) {
            int64_t until = rt_now_us() + llm_test_dc_head_delay_us;
            while (rt_now_us() < until) {
            }
        }
#endif
        uint32_t pcyc = rt_cycle_count();
        float *qh = m->qbuf + h * hs;
        const int g = h / m->kv_mul;
        const size_t hoff = (size_t)(l * m->n_kv_heads + g) * m->kv.hot * hs;
        const float *khotb = m->kv.khot ? m->kv.khot + hoff : NULL;
        const float *vhotb = m->kv.vhot ? m->kv.vhot + hoff : NULL;
        const float *kb = m->kv.k
            ? m->kv.k + loff + (size_t)g * hs : NULL;
#if KV_INT8
        // With 8-wide heads and more than one KV head, two heads share each
        // 16-byte chunk: g/2 selects the chunk. With one KV head there is no
        // pair, so the narrow dot reads exactly eight bytes. Heads 16 and 32
        // are laid out contiguously per KV head and read one or two vectors.
        const bool narrow8 = kv8 && hs == 8 && m->n_kv_heads == 1;
        const int8_t *kqb = m->kv.kq + loff +
            (hs == 8 ? (size_t)(g / 2) * 16 : (size_t)g * hs);
        // Scales are [layer][kv_head][pos], so one head walks contiguous
        // floats over positions instead of every fourth float.
        const float *ksb = m->kv.ks + ((size_t)l * m->n_kv_heads + g) * m->ctx;
        const int8_t *qp = m->kv.qpad + (size_t)h * m->kv.q_stride;
        const float qs = m->kv.qscale[h];
#endif
#if KV_INT8
        if (kv8) {
            // Hot window in fp32.
            for (int t = 0; t < tsplit; t++) {
                att[t] = dot_f32_head(qh, khotb + (size_t)t * hs, hs) * att_scale;
            }
            int t = tsplit;
            if (narrow8) {
                // The scalar dot's eight-byte tail is exact and does not
                // require the 16-byte alignment of the vector record.
                const int8_t *q8p = qp + (size_t)(g & 1) * 8;
                for (; t <= pos; t++) {
                    int32_t acc = llm_dot_s8(q8p, kqb + (size_t)t * kv, hs);
                    att[t] = (float)acc * qs * ksb[t] * att_scale;
                }
            } else {
                // Int8 positions, four at a time. For an 8-wide head the
                // zero half of qp cancels the neighbouring KV head in the
                // same 16-byte chunk. A 32-wide head needs two vectors.
                for (; t + 3 <= pos; t += 4) {
                    int32_t acc[4];
                    llm_dot16x4_s8(qp, kqb + (size_t)t * kv, kv, acc);
                    if (hs == 32) {
                        int32_t hi[4];
                        llm_dot16x4_s8(qp + 16, kqb + (size_t)t * kv + 16,
                                       kv, hi);
                        for (int j = 0; j < 4; j++) {
                            acc[j] += hi[j];
                        }
                    }
                    for (int j = 0; j < 4; j++) {
                        att[t + j] = (float)acc[j] * qs * ksb[t + j] *
                                     att_scale;
                    }
                }
                for (; t <= pos; t++) {
                    int32_t acc = llm_dot16_s8(qp, kqb + (size_t)t * kv);
                    if (hs == 32) {
                        acc += llm_dot16_s8(qp + 16,
                                            kqb + (size_t)t * kv + 16);
                    }
                    att[t] = (float)acc * qs * ksb[t] * att_scale;
                }
            }
        } else
#endif
        {
            for (int t = 0; t <= pos; t++) {
                const float *kh = (t < tsplit) ? (khotb + (size_t)t * hs)
                                               : (kb + (size_t)t * kv);
                att[t] = dot_f32_head(qh, kh, hs) * att_scale;
            }
        }
        ACYC(0);
#if KV_INT8
        const float *vsb = m->kv.vs +
            ((size_t)l * m->n_kv_heads + g) * m->ctx;
#else
        const float *vsb = NULL;
#endif
        // Fold the V scale only on the int8 path; the fp32 path wants plain
        // normalised scores for the whole window.
        int fold_at = kv8 ? tsplit : pos + 1;
#if !KV_INT8
        // q8 selects int8 weights, not the int8 KV cache, so it can be true in
        // a build with no int8 V path at all. Never fold there, or the fold
        // loop would dereference vs, which is NULL.
        fold_at = pos + 1;
#endif
        float vmax = softmax_fold(att, pos + 1, kv8, fold_at, vsb);
#if !KV_INT8
        (void)vmax;
#endif
        float *xbh = m->xb + h * hs;
        memset(xbh, 0, (size_t)hs * sizeof(float));
        const float *vb = m->kv.v
            ? m->kv.v + loff + (size_t)g * hs : NULL;
        // Hot window first, fp32.
        for (int t = 0; t < tsplit; t++) {
            float a = att[t];
            const float *vh = vhotb + (size_t)t * hs;
            for (int i = 0; i < hs; i++) {
                xbh[i] += a * vh[i];
            }
        }
        ACYC(1);
#if KV_INT8
        if (kv8 && pos >= tsplit) {
            // Fold the V scale into the softmax weight, quantise the weights
            // per head, then accumulate each output element with one SIMD dot
            // over positions. The V rows are contiguous in t because the
            // layout is [layer][kv_head][dim][pos].
            int n = pos + 1 - tsplit;
            float sa = vmax > 0.0f ? vmax / 127.0f : 1.0f;
            float inv = 1.0f / sa;
            for (int j = 0; j < n; j++) {
                int v = round_to_int(att[tsplit + j] * inv);
                if (v > 127) v = 127;
                if (v < -127) v = -127;
                a8[j] = (int8_t)v;
            }
            ACYC(2);
#if DMA_PREFETCH
            if (DMA_ACTIVE && !m->dma) {
                dma_init(m);
            }
            v_accum_tiled(m, l, g, tsplit, pos, a8, sa, xbh);
#else
            for (int i = 0; i < hs; i++) {
                const int8_t *row = m->kv.vq +
                    (((size_t)(l * m->n_kv_heads + g) * hs + i) * m->ctx);
                int32_t acc = llm_dot_s8(a8, row + tsplit, n);
                xbh[i] += (float)acc * sa;
            }
#endif
        } else
#endif
        {
            // fp32 cache, t = tsplit..pos.
            for (int t = tsplit; t <= pos; t++) {
                float a = att[t];
                const float *vh = vb + (size_t)t * kv;
                for (int i = 0; i < hs; i++) {
                    xbh[i] += a * vh[i];
                }
            }
        }
        ACYC(3);
    }
#undef ACYC
}

#if DUAL_CORE
// Worker protocol states. The caller only recomputes the worker's output rows
// after it has seen DC_DONE, or after it has cancelled and joined the task.
enum { DC_IDLE = 0, DC_REQ, DC_DONE, DC_GONE };

// The state and quit flag cross cores. A volatile qualifier alone does not
// order the non-volatile attention writes before the publish, so both sides
// use release/acquire atomics. This is what makes "state is authoritative"
// true on the Xtensa cores, not only on the strongly ordered host.
#define DC_GET() __atomic_load_n(&m->dc_state, __ATOMIC_ACQUIRE)
#define DC_SET(v) __atomic_store_n(&m->dc_state, (v), __ATOMIC_RELEASE)
#define DC_QUIT_SET() __atomic_store_n(&m->dc_quit, true, __ATOMIC_RELEASE)
#define DC_QUIT_CLEAR() __atomic_store_n(&m->dc_quit, false, __ATOMIC_RELEASE)
#define DC_QUIT_GET() __atomic_load_n(&m->dc_quit, __ATOMIC_ACQUIRE)

// A half layer is small even at the largest supported context. Two seconds is
// far beyond it, so expiry means the worker is not making progress and the
// split must be retired rather than trusted. The same bound covers the final
// join, so a stuck task cannot turn a bounded wait into an unbounded one.
#ifndef DC_TIMEOUT_MS
#define DC_TIMEOUT_MS 2000
#endif

// Worker core: wait for a layer, run the upper half of the heads, signal back.
static void attn_worker(void *arg)
{
    llm_t *m = (llm_t *)arg;
    const int half = m->n_heads / 2;
#ifdef RT_TEST_ATTN
    if (llm_test_dc_start_delay_us > 0) {
        int64_t until = rt_now_us() + llm_test_dc_start_delay_us;
        while (rt_now_us() < until) {
        }
    }
#endif
    for (;;) {
        // Bound the idle wait so a quit request is noticed even if the
        // notification is lost. A spurious wake with no request is ignored.
        if (rt_task_wait_ms(1000) != 0) {
            if (DC_QUIT_GET()) {
                break;
            }
            continue;
        }
        if (DC_QUIT_GET()) {
            break;
        }
        if (DC_GET() != DC_REQ) {
            continue;
        }
        attn_heads(m, m->attn_l, m->attn_pos, m->attn_q8,
                   half, m->n_heads, m->kv.att2, m->kv.a8_2, m->aprof2,
                   &m->dc_quit);
        DC_SET(DC_DONE);
        rt_task_notify(m->attn_main);
    }
    DC_SET(DC_GONE);
    rt_task_notify(m->attn_main);
    // The owner deletes this task after seeing DC_GONE. Returning from a
    // FreeRTOS task entry point is not allowed, so park here in the meantime.
    for (;;) {
        rt_task_wait_ms(UINT32_MAX);
    }
}

// Cancel and join the worker, then clear the handle. Callers must not have a
// forward pass in flight. The worker checks the quit flag between heads, so
// the acknowledgement normally lands after at most one head. rt_task_stop()
// is bounded by its own deadline; it returns non-zero rather than blocking
// forever. On that failure the model is marked stuck: the caller must not
// touch the worker's scratch rows and no further forward may run.
static int dc_release_worker(llm_t *m)
{
    if (m->dc_stuck) {
        return -1;
    }
    if (!m->dc_ready || !m->attn_task) {
        m->attn_task = NULL;
        m->dc_ready = false;
        DC_SET(DC_IDLE);
        DC_QUIT_CLEAR();
        return 0;
    }
    DC_QUIT_SET();
    rt_task_notify(m->attn_task);
    int64_t deadline = rt_now_us() + (int64_t)DC_TIMEOUT_MS * 1000;
    while (DC_GET() != DC_GONE) {
        int64_t left = deadline - rt_now_us();
        if (left <= 0) {
            break;
        }
        uint32_t slice = left > 50000 ? 50u : (uint32_t)(left / 1000);
        rt_task_wait_ms(slice ? slice : 1u);
    }
    if (DC_GET() != DC_GONE) {
        RT_LOGW(TAG, "attn worker did not acknowledge quit in %d ms",
                DC_TIMEOUT_MS);
#if !RT_TASK_STOP_IS_JOIN
        // vTaskDelete is not a join. Deleting the task here could leave its
        // body running on the other core while this caller frees or reuses
        // the rows it writes. Refuse instead: the model is unusable and its
        // storage stays allocated for the lifetime of the process.
        RT_LOGE(TAG, "attn worker is not joinable; model unusable");
        m->attn_task = NULL;
        m->dc_ready = false;
        m->dc_stuck = true;
        return -1;
#endif
    }
    if (rt_task_stop(m->attn_task) != 0) {
        RT_LOGE(TAG, "attn worker did not join within %d ms; model unusable",
                DC_TIMEOUT_MS);
        m->attn_task = NULL;
        m->dc_ready = false;
        m->dc_stuck = true;
        return -1;
    }
    m->attn_task = NULL;
    m->dc_ready = false;
    DC_SET(DC_IDLE);
    DC_QUIT_CLEAR();
    return 0;
}

#ifdef RT_TEST_ATTN
// Host-only: retire the split so a probe can capture the single-core result.
// The normal path has no reason to turn the split off, so this is not part of
// the public surface.
void llm_test_dc_disable(llm_t *m)
{
    if (dc_release_worker(m) != 0) {
        m->dc_stuck = true;
    }
    m->dc_disabled = true;
}
#endif

// Match the attention worker to the calling task and core. Called from
// llm_forward_int8 for each layer: the first call creates the worker, a later
// call from a different task or core refreshes the notification target and
// moves the worker.
static int dc_start(llm_t *m)
{
    if (m->dc_stuck) {
        return -2;
    }
    if (m->dc_disabled) {
        return -1;
    }
    const int caller_core = rt_task_core();
    // The loader's sanity forward runs on the task that called loadModel(),
    // which is not necessarily the task that later serves requests. Refresh
    // the notification target on every pass, otherwise a second caller waits
    // for a notification that was delivered to the loader's task.
    m->attn_main = rt_task_current();

    // The published default is the core the caller is not on. The ESP-IDF
    // firmware runs app_main on core 0, so that is core 1 there; the Arduino
    // loop task runs on core 1, so the worker moves to core 0. Creating it on
    // the caller's core would only time-slice the two halves. Applications
    // that already own a core can pin 0 or 1 with llm_set_worker_core().
    int core = m->worker_core;
    if (core == LLM_WORKER_AUTO) {
        core = (caller_core == 0) ? 1 : 0;
    } else if (core == LLM_WORKER_SAME) {
        core = caller_core;
    }
    if (m->dc_ready && core == m->attn_core) {
        return 0;
    }
    if (m->dc_ready) {
        // The caller moved to another core. Stop and join the old worker
        // before starting the replacement on the new core.
        if (dc_release_worker(m) != 0) {
            return -2;
        }
    }
    DC_SET(DC_IDLE);
    DC_QUIT_CLEAR();
    if (rt_task_start(attn_worker, m, "attn1", core, 4096, 1,
                      &m->attn_task) != 0) {
        RT_LOGE(TAG, "attn worker create failed");
        return -1;
    }
    m->attn_core = core;
    m->dc_ready = true;
    RT_LOGI(TAG, "attn worker ready on core %d (caller %d, policy %s)", core,
            caller_core,
            m->worker_core == LLM_WORKER_AUTO ? "auto"
            : m->worker_core == LLM_WORKER_SAME ? "same"
                                                : "pinned");
    return 0;
}

// Run one layer's attention: request the upper half from the worker, compute
// the lower half here, then wait with a bound. Returns 0 when the layer is
// complete, including the single-core fallback after a timeout. A negative
// return means no split was possible and the caller should compute all heads.
static int dc_run(llm_t *m, int l, int pos, bool q8)
{
    int started = dc_start(m);
    if (started != 0) {
        return started == -2 ? -2 : -1;
    }
    m->attn_l = l;
    m->attn_pos = pos;
    m->attn_q8 = q8;
    DC_SET(DC_REQ);
    rt_task_notify(m->attn_task);
    attn_heads(m, l, pos, q8, 0, m->n_heads / 2, m->kv.att, m->kv.a8,
               m->aprof, NULL);
    // Poll the completion state between notifications. A stale notification
    // only wakes the loop early; the state is authoritative, so a completion
    // that lands exactly on the deadline is not mistaken for a timeout.
    int64_t deadline = rt_now_us() + (int64_t)DC_TIMEOUT_MS * 1000;
    while (DC_GET() != DC_DONE) {
        int64_t left = deadline - rt_now_us();
        if (left <= 0) {
            break;
        }
        uint32_t slice = left > 50000 ? 50u : (uint32_t)(left / 1000);
        rt_task_wait_ms(slice ? slice : 1u);
    }
    if (DC_GET() == DC_DONE) {
        DC_SET(DC_IDLE);
        return 0;
    }
    // The worker may still be writing the upper rows. Cancel and join it
    // before touching those rows, then compute every head here. The split is
    // retired for the rest of this model so a slow core cannot stall requests.
    RT_LOGW(TAG, "attn worker timeout at layer %d pos %d; single core", l,
            pos);
    if (dc_release_worker(m) != 0) {
        return -2;
    }
    m->dc_disabled = true;
    m->dc_timeouts++;
    attn_heads(m, l, pos, q8, 0, m->n_heads, m->kv.att, m->kv.a8, m->aprof,
               NULL);
    return 0;
}
#endif

static void ffn_int8_with(llm_t *m, int layer, const float *xb, float *out,
                          const qmat_t *w1, const qmat_t *w2,
                          const qmat_t *w3)
{
    const int dim = m->dim, hid = m->hidden_dim;
    int64_t t0 = rt_now_us();
    float xs;
    quant_vec(xb, m->qx, dim, m->stride_max, &xs);
    mm_q_pre(m, m->hb, w1, layer * hid, hid, xs);
    mm_q_pre(m, m->hb2, w3, layer * hid, hid, xs);
    m->prof[4] += (uint64_t)(rt_now_us() - t0);
    t0 = rt_now_us();
    for (int i = 0; i < hid; i++) {
        m->hb[i] = silu_fast(m->hb[i]) * m->hb2[i];
    }
    m->prof[5] += (uint64_t)(rt_now_us() - t0);
    t0 = rt_now_us();
    mm_q(m, out, m->hb, w2, layer * dim, dim);
    m->prof[6] += (uint64_t)(rt_now_us() - t0);
}

void llm_ffn_int8(llm_t *m, int layer, const float *xb, float *out)
{
    ffn_int8_with(m, layer, xb, out, &m->w1, &m->w2, &m->w3);
}

static int forward_impl(llm_t *m, int token, int pos, float *logits, bool q8)
{
    const int dim = m->dim, kv = m->kv_dim, hid = m->hidden_dim, hs = m->head_size;
    // kv_cache_alloc() enables the int8 cache only for the head sizes the
    // packed K path can address: 8, 16 and 32.
    const bool kv8 = q8 && m->kv.int8_cache;

    if (m->dc_stuck) {
        // A worker that could not be joined may still read the model. No
        // forward is safe until the model is discarded and reloaded.
        return -4;
    }
    if (token < 0 || token >= m->vocab_size) {
        return -1;
    }
    // The KV cache is indexed by position and has exactly ctx slots. Without
    // this guard a caller that forwards past the context writes beyond the
    // cache; the synthetic fixture with a short ctx found it under ASan.
    if (pos < 0 || pos >= m->ctx) {
        return -3;
    }
    // A forward pass appends exactly one position. Position 0 starts a new
    // sequence; any other position must be the current length. A caller that
    // wants to reuse a shorter prefix calls kv_cache_truncate() first.
    if (pos == 0) {
        kv_cache_reset(&m->kv);
    } else if (pos != m->kv.length) {
        return -3;
    }
    if (q8 && !m->int8_ready) {
        return -2;
    }
    // A previous pass may have reported a failed expert fetch. Each pass starts
    // with a clean error; the hook sets it again if the source fails.
    m->moe_error = 0;
    m->stream_error = 0;

    if (q8) {
        if (m->tok_emb.source) {
            if (qmat_embed_row(&m->tok_emb, (uint32_t)token, m->x, dim) != 0) {
                m->stream_error = -1;
                return -4;
            }
        } else {
            const int8_t *row = m->tok_emb.q + (size_t)token * m->tok_emb.stride;
            float s = m->tok_emb.scale[token];
            for (int i = 0; i < dim; i++) {
                m->x[i] = (float)row[i] * s;
            }
        }
    } else {
        memcpy(m->x, m->f_tok_emb + (size_t)token * dim, (size_t)dim * sizeof(float));
    }

    // Section timing: only accumulated on the int8 path.
    int64_t pt = rt_now_us();
#define PROF(idx) do { \
        if (q8) { int64_t now_ = rt_now_us(); \
                  m->prof[idx] += (uint64_t)(now_ - pt); pt = now_; } \
    } while (0)

    for (int l = 0; l < m->n_layers; l++) {
        rmsnorm(m->xb, m->x, m->f_rms_att + (size_t)l * dim, dim, q8);

        const int loff = l * m->ctx * kv;
        float *k;
        float *v;
#if KV_INT8
        if (kv8) {
            k = m->kv.ktmp;
            v = m->kv.vtmp;
        } else {
            k = m->kv.k + loff + (size_t)pos * kv;
            v = m->kv.v + loff + (size_t)pos * kv;
        }
#else
        k = m->kv.k + loff + (size_t)pos * kv;
        v = m->kv.v + loff + (size_t)pos * kv;
#endif

        if (q8) {
            // One quantization of the attention input, three matmuls.
            float xs;
            quant_vec(m->xb, m->qx, dim, m->stride_max, &xs);
            mm_q_pre(m, m->qbuf, &m->wq, l * dim, dim, xs);
            mm_q_pre(m, k, &m->wk, l * kv, kv, xs);
            mm_q_pre(m, v, &m->wv, l * kv, kv, xs);
        } else {
            mm_f(m->qbuf, m->xb, m->f_wq + (size_t)l * dim * dim, dim, dim);
            mm_f(k, m->xb, m->f_wk + (size_t)l * dim * kv, kv, dim);
            mm_f(v, m->xb, m->f_wv + (size_t)l * dim * kv, kv, dim);
        }
        PROF(0);

        for (int i = 0; i < dim; i += 2) {
            float fcr, fci;
            if (m->kv.rope_stride) {
                size_t idx = (size_t)pos * m->kv.rope_stride + (i >> 1);
                fcr = m->kv.rope_cos[idx];
                fci = m->kv.rope_sin[idx];
            } else {
                int head_dim = i % hs;
                float freq = 1.0f / powf(10000.0f, (float)head_dim / (float)hs);
                float val = (float)pos * freq;
                fcr = cosf(val);
                fci = sinf(val);
            }
            int rotn = i < kv ? 2 : 1;
            for (int r = 0; r < rotn; r++) {
                float *vec = r == 0 ? m->qbuf : k;
                float v0 = vec[i];
                float v1 = vec[i + 1];
                vec[i] = v0 * fcr - v1 * fci;
                vec[i + 1] = v0 * fci + v1 * fcr;
            }
        }
        // Mirror the recent positions into internal SRAM. Written once per
        // position and never modified, so this is just a 32-byte copy per head.
        if (pos < m->kv.hot) {
            for (int g = 0; g < m->n_kv_heads; g++) {
                size_t d = ((size_t)(l * m->n_kv_heads + g) * m->kv.hot + pos) * hs;
                const float *ks = k + g * hs;
                const float *vs = v + g * hs;
                float *kd = m->kv.khot + d;
                float *vd = m->kv.vhot + d;
                for (int i = 0; i < hs; i++) {
                    kd[i] = ks[i];
                    vd[i] = vs[i];
                }
            }
        }
#if KV_INT8
        if (kv8 && pos >= m->kv.hot) {
            // Quantise the freshly written K/V for this position. One scale
            // per head per position keeps the error local to 8 values, and the
            // hot window above still holds the exact fp32 copy for t < tsplit.
            // Positions below `hot` are never read from this cache, so skip
            // them and pay nothing at short context.
            int8_t *kq = m->kv.kq + loff + (size_t)pos * kv;
            float *ksc = m->kv.ks + ((size_t)l * m->n_kv_heads) * m->ctx + pos;
            float *vsc = m->kv.vs + ((size_t)l * m->n_kv_heads) * m->ctx + pos;
            for (int g = 0; g < m->n_kv_heads; g++) {
                quant_head(k + g * hs, kq + g * hs, ksc + (size_t)g * m->ctx, hs);
                // V is stored transposed, [layer][kv_head][dim][pos], so the
                // read side can accumulate each output element with one SIMD
                // dot over positions.
                int8_t vtmp8[32];
                quant_head(v + g * hs, vtmp8, vsc + (size_t)g * m->ctx, hs);
                for (int i = 0; i < hs; i++) {
#if DMA_PREFETCH
                    m->kv.vq[v_idx(m, l, g, i, pos)] = vtmp8[i];
#else
                    size_t idx = (((size_t)(l * m->n_kv_heads + g) * hs + i)
                                  * m->ctx) + pos;
                    m->kv.vq[idx] = vtmp8[i];
#endif
                }
            }
        }
#endif
        PROF(1);

#if KV_INT8
        if (kv8 && pos >= m->kv.hot) {
            // One quantisation of the query per position. The integer dot
            // below consumes this instead of dequantising K to fp32. Below
            // `hot` every position is served from the fp32 mirror, so skip it.
            quant_query(m->qbuf, m->kv.qpad, m->kv.qscale, m->n_heads,
                        m->kv_mul, hs, m->kv.q_stride,
                        hs == 8 && m->n_kv_heads > 1);
        }
#endif

#if DUAL_CORE
        // Upper half of the heads on the worker core, lower half here. The
        // helper owns the request/acknowledge protocol and the timeout fallback.
        int drc = dc_run(m, l, pos, q8);
        if (drc == -2) {
            return -4;
        }
        if (drc != 0) {
            attn_heads(m, l, pos, q8, 0, m->n_heads, m->kv.att, m->kv.a8,
                       m->aprof, NULL);
        }
#else
        attn_heads(m, l, pos, q8, 0, m->n_heads, m->kv.att, m->kv.a8, m->aprof,
                   NULL);
#endif
        PROF(2);

        if (q8) {
            mm_q(m, m->xb2, m->xb, &m->wo, l * dim, dim);
        } else {
            mm_f(m->xb2, m->xb, m->f_wo + (size_t)l * dim * dim, dim, dim);
        }
        for (int i = 0; i < dim; i++) {
            m->x[i] += m->xb2[i];
        }
        PROF(3);

        rmsnorm(m->xb, m->x, m->f_rms_ffn + (size_t)l * dim, dim, q8);
        // A sidecar can leave individual layers dense. The mask is zero when
        // no sidecar is bound, so the published path is unchanged.
        const bool moe_here = m->moe_ffn && ((m->moe_layer_mask >> l) & 1u);
        if (q8) {
            if (moe_here) {
                // MoE callback: routing, expert access and (for top-k) the
                // selected-logit weighted combination. It writes the FFN
                // contribution to xb2; the residual add stays here.
                m->moe_ffn(m, l, m->xb, m->xb2);
                if (m->moe_error) {
                    return -4;
                }
            } else if (m->dense_saved) {
                // A sidecar is bound, so w1..w3 point at the MoE arena. A
                // disabled layer must still read the backbone weights.
                ffn_int8_with(m, l, m->xb, m->xb2, &m->dense_w1,
                              &m->dense_w2, &m->dense_w3);
            } else {
                llm_ffn_int8(m, l, m->xb, m->xb2);
            }
        } else {
            mm_f(m->hb, m->xb, m->f_w1 + (size_t)l * dim * hid, hid, dim);
            mm_f(m->hb2, m->xb, m->f_w3 + (size_t)l * dim * hid, hid, dim);
            PROF(4);
            for (int i = 0; i < hid; i++) {
                float val = m->hb[i];
                float sig = 1.0f / (1.0f + expf(-val));
                m->hb[i] = val * sig * m->hb2[i];
            }
            PROF(5);
            mm_f(m->xb2, m->hb, m->f_w2 + (size_t)l * hid * dim, dim, hid);
        }
        int64_t t_resid = q8 ? rt_now_us() : 0;
        for (int i = 0; i < dim; i++) {
            m->x[i] += m->xb2[i];
        }
        if (q8) {
            // llm_ffn_int8 / moe_ffn recorded prof[4..6] for the FFN compute.
            // The residual add used to sit inside that window, so charge it
            // here to keep prof[6]'s published "w2 + residual" meaning. Then
            // reset the section timer so PROF(7) is only norm + logits.
            m->prof[6] += (uint64_t)(rt_now_us() - t_resid);
            pt = rt_now_us();
            if (moe_here && m->moe_ffn_done) {
                m->moe_ffn_done(m, l);
            }
        } else {
            PROF(6);
        }
    }

    rmsnorm(m->xb, m->x, m->f_rms_final, dim, q8);
    if (q8) {
        mm_q(m, logits, m->xb, &m->tok_emb, 0, m->vocab_size);
    } else {
        mm_f(logits, m->xb, m->f_tok_emb, m->vocab_size, dim);
    }
    PROF(7);
#undef PROF
    // The position is fully written: every layer's K/V, the hot mirror and the
    // int8 copies. Publish it only now, so a failed pass cannot leave a
    // half-written position visible as valid.
    if (m->stream_error != 0) {
        return -4;
    }
    if (kv_cache_commit(&m->kv, pos) != 0) {
        return -3;
    }
    return 0;
}

int llm_forward_f32(llm_t *m, int token, int pos, float *logits)
{
    return forward_impl(m, token, pos, logits, false);
}

int llm_forward_int8(llm_t *m, int token, int pos, float *logits)
{
    return forward_impl(m, token, pos, logits, true);
}

void llm_drop_fp32_cache(llm_t *m)
{
    if (m) {
        kv_cache_drop_fp32(&m->kv);
    }
}
